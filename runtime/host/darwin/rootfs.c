// The launcher's side of the guest's host directories (rootfs.h).

#include "rootfs.h"
#include "host/posix/errno_map.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failure(void) { return -linux_errno_from_posix(errno); }

static unsigned mount_flags(const RunMount *mount) {
    if (mount->immutable) return ROOTFS_IMMUTABLE;
    return mount->read_only ? 0 : ROOTFS_WRITABLE;
}

static int add_source(RootfsConfig *config, const char *host, const char *guest, unsigned flags, char *message,
                      size_t capacity) {
    if (config->count == sizeof(config->mounts) / sizeof(config->mounts[0])) {
        snprintf(message, capacity, "a Darwin instance takes at most %zu host directories",
                 sizeof(config->mounts) / sizeof(config->mounts[0]));
        return EINVAL;
    }
    if (guest[0] != '/' || strlen(guest) >= ROOTFS_PREFIX_MAX) {
        snprintf(message, capacity, "%.200s: the guest path is not absolute, or longer than %d bytes", guest,
                 ROOTFS_PREFIX_MAX - 1);
        return EINVAL;
    }
    config->mounts[config->count++] = (__typeof__(config->mounts[0])){host, guest, flags};
    return 0;
}

int rootfs_config_from_spec(const RunSpec *spec, RootfsConfig *config, char *message, size_t capacity) {
    int empty = run_spec_empty_root(spec);
    if (!empty && ((spec->root_kind != RUN_ROOT_DIRECTORY && spec->root_kind != RUN_ROOT_PACK) || !spec->root.host)) {
        snprintf(message, capacity, "a Darwin instance's root is a host directory, rootfs pack, or empty (--root)");
        return EINVAL;
    }
    *config = (RootfsConfig){0};
    int error;
    if (empty) {
        error = add_source(config, "", "/", ROOTFS_EMPTY, message, capacity);
    } else {
        unsigned root_flags = mount_flags(&spec->root);
        if (spec->root_kind == RUN_ROOT_PACK) {
            root_flags |= ROOTFS_PACK;
            if (!strncmp(spec->root.host, "http://", 7) || !strncmp(spec->root.host, "https://", 8))
                root_flags |= ROOTFS_PACK_URL;
        }
        error = add_source(config, spec->root.host, "/", root_flags, message, capacity);
    }
    if (!error && spec->upper)
        error = add_source(config, spec->upper, "/", ROOTFS_WRITABLE | ROOTFS_UPPER, message, capacity);
    for (size_t i = 0; !error && i < spec->mount_count; ++i)
        error = add_source(config, spec->mounts[i].host, spec->mounts[i].guest, mount_flags(&spec->mounts[i]),
                           message, capacity);
    return error;
}

static int add_mount(Rootfs *fs, const char *host, const char *guest, unsigned flags) {
    // The user selects the directories, which may themselves be host symbolic links.
    RootfsMount *mount = &fs->mounts[fs->count];
    *mount = (RootfsMount){.flags = flags, .pack_fd = -1};
    strcpy(mount->prefix, guest);
    if (flags & ROOTFS_EMPTY) {
        ++fs->count;
        return 0;
    }
    if (flags & ROOTFS_PACK) {
        if (flags & ROOTFS_PACK_URL) {
            ++fs->count;
            return 0;
        }
        int fd = open(host, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return errno;
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
            int err = fd >= 0 && !fstat(fd, &st) ? EINVAL : errno;
            close(fd);
            return err;
        }
        mount->pack_fd = fd;
        ++fs->count;
        return 0;
    }
    int error = dir_fs_init(&mount->dir, host, NULL);
    if (error) return rootfs_host_error(error);
    ++fs->count;
    return 0;
}

// A /tmp of the launcher's own: the host directory stays private, while every guest UID can use it.
static int make_scratch(Rootfs *fs, char *guest_tmp, size_t capacity) {
    strcpy(fs->scratch, "/private/tmp/vmia-tmp.XXXXXX");
    if (!mkdtemp(fs->scratch)) {
        fs->scratch[0] = 0;
        return errno;
    }
    snprintf(guest_tmp, capacity, "%s/tmp", fs->scratch);
    return mkdir(guest_tmp, 0700) || chmod(guest_tmp, 01777) ? errno : 0;
}

int rootfs_init(Rootfs *fs, const RootfsConfig *config, const char *scratch_directory) {
    *fs = (Rootfs){0};
    if (!config->count || config->count >= ROOTFS_MOUNT_MAX || strcmp(config->mounts[0].guest, "/") ||
        (config->mounts[0].flags & ROOTFS_UPPER)) {
        errno = EINVAL;
        return -1;
    }
    // /tmp is the guest's own unless a host directory is there.
    int tmp = 1;
    for (unsigned i = 0; i < config->count; ++i) tmp &= strcmp(config->mounts[i].guest, "/tmp") != 0;
    char guest_tmp[sizeof(fs->scratch) + sizeof("/tmp")];
    int error = 0;
    if (tmp && (!scratch_directory || !*scratch_directory)) {
        error = make_scratch(fs, guest_tmp, sizeof(guest_tmp));
        scratch_directory = guest_tmp;
    }
    for (unsigned i = 0; !error && i < config->count; ++i) {
        unsigned flags = config->mounts[i].flags;
        // An upper layer goes over the mount before it, at its place.
        if ((flags & ROOTFS_UPPER) && strcmp(config->mounts[i].guest, fs->mounts[fs->count - 1].prefix)) error = EINVAL;
        if (!error) error = add_mount(fs, config->mounts[i].host, config->mounts[i].guest, flags);
        // /tmp after the root and its upper layer.
        int root_done = i + 1 == config->count || !(config->mounts[i + 1].flags & ROOTFS_UPPER);
        if (!error && i <= 1 && tmp && root_done) {
            error = add_mount(fs, scratch_directory, "/tmp", ROOTFS_WRITABLE | ROOTFS_SCRATCH);
            tmp = 0;
        }
    }
    if (error) {
        rootfs_destroy(fs);
        errno = error;
        return -1;
    }
    return 0;
}

void rootfs_destroy(Rootfs *fs) {
    for (unsigned mount = 0; mount < fs->count; ++mount) {
        if (fs->mounts[mount].flags & ROOTFS_EMPTY) {
            continue;
        } else if (fs->mounts[mount].flags & ROOTFS_PACK) {
            if (fs->mounts[mount].pack_fd >= 0) close(fs->mounts[mount].pack_fd);
            fs->mounts[mount].pack_fd = -1;
        } else {
            dir_fs_destroy(&fs->mounts[mount].dir);
        }
    }
    fs->count = 0;
    if (fs->scratch[0]) removefile(fs->scratch, NULL, REMOVEFILE_RECURSIVE);
    fs->scratch[0] = 0;
}

static void *mount_fs(const Rootfs *fs, RootfsNode node) { return (void *)&fs->mounts[node.mount].dir; }

static KernelFsNode fs_node(const Rootfs *fs, RootfsNode node) {
    return node.fd < 0 ? dir_fs_root(&fs->mounts[node.mount].dir) : (KernelFsNode){.handle = (uintptr_t)node.fd};
}

int rootfs_check_node(const Rootfs *fs, RootfsNode node) {
    if (node.mount < 0 || (unsigned)node.mount >= fs->count) return -LINUX_EINVAL;
    if (fs->mounts[node.mount].flags & (ROOTFS_PACK | ROOTFS_EMPTY)) return -LINUX_EINVAL;
    if (node.fd < 0) return 0;
    // The descriptor's path is below the mount's directory: describe says ENOENT otherwise.
    char inside[ROOTFS_PATH_MAX];
    return dir_fs_ops.describe(mount_fs(fs, node), fs_node(fs, node), inside, sizeof(inside));
}

// A whole path's result (KernelFsOps.open_whole, stat_whole) as the reply carries it.
static int whole_reply(int result, const KernelFsLink *link, RootfsReply *reply) {
    if (result != KERNEL_FS_WALK && result != KERNEL_FS_LINK) return result;
    reply->outcome = result;
    if (result == KERNEL_FS_LINK) memcpy(reply->path, link->target, link->length + 1);
    return 0;
}

// Opens `path` below `node` for the worker (ROOTFS_OPEN, or ROOTFS_OPEN_WHOLE in one call). The
// launcher answers one request at a time, so a FIFO opens without waiting for its other end; the
// worker sets the open file's flags as the guest asked. Devices and sockets in a guest's directory
// are not the host's to hand out.
static int open_entry(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    uint64_t kflags = request->flags;
    RootfsNode node = request->nodes[0];
    if (!(fs->mounts[node.mount].flags & ROOTFS_WRITABLE) &&
        ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & (KOPEN_CREAT | KOPEN_TRUNC))))
        return -LINUX_EROFS;
    KernelOpened opened;
    int error;
    if (request->query == ROOTFS_OPEN_WHOLE) {
        KernelFsLink link;
        error = !dir_fs_ops.open_whole ? KERNEL_FS_WALK
                                       : dir_fs_ops.open_whole(mount_fs(fs, node), fs_node(fs, node), request->paths[0],
                                                               kflags | KOPEN_NONBLOCK, &opened, &link);
        if (error == KERNEL_FS_WALK || error == KERNEL_FS_LINK) return whole_reply(error, &link, reply);
    } else {
        error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), request->paths[0], kflags | KOPEN_NONBLOCK,
                                request->mode, NULL, &opened);
    }
    if (error) return error;
    int fd = host_file_fd(&opened.resource);
    struct stat status;
    if (fstat(fd, &status)) error = failure();
    else if (!S_ISREG(status.st_mode) && !S_ISDIR(status.st_mode) && !S_ISFIFO(status.st_mode)) error = -LINUX_EACCES;
    else if ((*file = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) error = failure();
    guest_resource_close(opened.resource);
    return error;
}

// A snapshot of the entries of directory `node`, as getdents64 records in a temporary file whose
// offsets are the records' positions in it: the sandbox keeps the worker from listing a directory.
static int list_entries(const Rootfs *fs, RootfsNode node, int *file) {
    KernelOpened opened;
    int error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), "", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, NULL, &opened);
    if (error) return error;
    FILE *output = tmpfile();
    if (!output) error = failure();
    unsigned char records[16384];
    uint64_t position = 0;
    while (!error) {
        int64_t size = opened.resource.ops->getdents(opened.resource.metadata, records, sizeof(records));
        if (size <= 0) {
            error = (int)size;
            break;
        }
        for (int64_t at = 0; at < size;) {
            uint16_t length;
            memcpy(&length, records + at + 16, sizeof(length));
            position += length;
            memcpy(records + at + 8, &position, sizeof(position));
            at += length;
        }
        if (fwrite(records, 1, (size_t)size, output) != (size_t)size) error = -LINUX_EIO;
    }
    if (!error && (fflush(output) || (*file = fcntl(fileno(output), F_DUPFD_CLOEXEC, 0)) < 0)) error = failure();
    if (!error && lseek(*file, 0, SEEK_SET) < 0) {
        error = failure();
        close(*file);
    }
    if (output) fclose(output);
    guest_resource_close(opened.resource);
    return error;
}

static int answer(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    RootfsNode node = request->nodes[0];
    void *dir = mount_fs(fs, node);
    KernelFsNode at = fs_node(fs, node);
    const char *path = request->paths[0];
    int nonzero = request->flags != 0;
    switch (request->query) {
    case ROOTFS_OPEN:
    case ROOTFS_OPEN_WHOLE: return open_entry(fs, request, reply, file);
    case ROOTFS_STAT: return dir_fs_ops.stat(dir, at, path, nonzero, &reply->stat);
    case ROOTFS_STAT_WHOLE: {
        KernelFsLink link;
        int result = !dir_fs_ops.stat_whole ? KERNEL_FS_WALK
                                            : dir_fs_ops.stat_whole(dir, at, path, nonzero, &reply->stat, &link);
        return whole_reply(result, &link, reply);
    }
    case ROOTFS_LOOKUP: {
        // One name of the directory, which cannot leave the mount.
        if (!*path || strchr(path, '/') || !strcmp(path, ".") || !strcmp(path, "..")) return -LINUX_EINVAL;
        KernelFsNode child = {.handle = (uintptr_t)(intptr_t)-1};
        int error = dir_fs_ops.lookup(dir, at, path, &reply->stat, nonzero ? &child : NULL);
        if (!error && (intptr_t)child.handle >= 0) *file = (int)(intptr_t)child.handle;
        return error;
    }
    case ROOTFS_STATFS: return dir_fs_ops.statfs(dir, at, path, &reply->statfs);
    case ROOTFS_READLINK: {
        int64_t length = dir_fs_ops.readlink(dir, at, path, reply->path, sizeof(reply->path) - 1);
        if (length < 0) return (int)length;
        reply->path[length] = 0;
        return 0;
    }
    case ROOTFS_DESCRIBE: return dir_fs_ops.describe(dir, at, reply->path, sizeof(reply->path));
    case ROOTFS_RECORD_READ:
    case ROOTFS_RECORD_FD: {
        int has = request->query == ROOTFS_RECORD_FD
                      ? (node.fd < 0 ? -LINUX_EBADF : host_owner_read_at(node.fd, ".", &reply->record.owner))
                      : dir_fs_hostfs.read_record(dir, at, path, &reply->record.owner);
        if (has < 0) return has;
        reply->record.has = has;
        return 0;
    }
    case ROOTFS_LIST: return list_entries(fs, node, file);
    default: break;
    }
    // The rest change the mount.
    if (!(fs->mounts[node.mount].flags & ROOTFS_WRITABLE)) return -LINUX_EROFS;
    switch (request->query) {
    case ROOTFS_MKDIR: return dir_fs_ops.mkdir(dir, at, path, request->mode, NULL);
    case ROOTFS_MKNOD: return dir_fs_ops.mknod(dir, at, path, request->mode, 0, NULL);
    case ROOTFS_UNLINK: return dir_fs_ops.unlink(dir, at, path, nonzero);
    case ROOTFS_RENAME:
    case ROOTFS_LINK: {
        RootfsNode to = request->nodes[1];
        if (to.mount != node.mount) return -LINUX_EXDEV;
        return request->query == ROOTFS_RENAME
            ? dir_fs_ops.rename(dir, at, path, fs_node(fs, to), request->paths[1], (unsigned)request->flags)
            : dir_fs_ops.link(dir, at, path, fs_node(fs, to), request->paths[1], nonzero);
    }
    case ROOTFS_SYMLINK: return dir_fs_ops.symlink(dir, request->paths[1], at, path, NULL);
    case ROOTFS_CHMOD: return dir_fs_ops.chmod(dir, at, path, request->mode, nonzero);
    case ROOTFS_CHOWN:
        return dir_fs_ops.chown(dir, at, path, request->owner.uid, request->owner.gid, request->mode, nonzero);
    case ROOTFS_RECORD_WRITE: return dir_fs_hostfs.write_record(dir, at, path, nonzero ? NULL : &request->owner);
    case ROOTFS_CREATE: {
        int directory = (request->mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
        KernelOpened opened = {0};
        int result = dir_fs_hostfs.create(dir, at, path, request->mode, request->flags | KOPEN_NONBLOCK, &request->owner,
                                          directory ? NULL : &opened, request->stage);
        if (result == KERNEL_HOSTFS_STAGES) {
            reply->outcome = result;
            return 0;
        }
        if (result || directory) return result;
        int fd = host_file_fd(&opened.resource);
        if ((*file = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) result = failure();
        guest_resource_close(opened.resource);
        return result;
    }
    case ROOTFS_TIMES: return dir_fs_ops.utimens(dir, at, path, request->times, nonzero);
    case ROOTFS_CHMOD_FD:
        if (node.fd < 0) return -LINUX_EBADF;
        return fchmod(node.fd, (mode_t)(request->mode & 07777)) ? failure() : 0;
    default: return -LINUX_EINVAL;
    }
}

int rootfs_answer(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    // A DirFs creates with the modes it is given: the worker's core/ applied the guest's umask.
    mode_t mask = umask(0);
    int error = answer(fs, request, reply, file);
    umask(mask);
    return error;
}


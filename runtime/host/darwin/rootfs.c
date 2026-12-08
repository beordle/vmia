// The launcher's side of the guest's host directories (rootfs.h).

#include "rootfs.h"
#include "../../core/errno_map.h"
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

int rootfs_config_from_spec(const RunSpec *spec, RootfsConfig *config, char *message, size_t capacity) {
    if (spec->root_kind != RUN_ROOT_DIRECTORY || !spec->root.host) {
        snprintf(message, capacity, "a Darwin instance's root is a host directory (--root): no image yet");
        return EINVAL;
    }
    *config = (RootfsConfig){.root = spec->root.host, .writable_root = !spec->root.read_only,
                             .immutable_root = spec->root.immutable};
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const RunMount *mount = &spec->mounts[i];
        if (!strcmp(mount->guest, "/root") && !config->home && !mount->read_only && !mount->immutable) {
            config->home = mount->host;
        } else if (!config->volume) {
            config->volume = mount->host;
            config->volume_guest = mount->guest;
            config->volume_writable = !mount->read_only && !mount->immutable;
        } else {
            snprintf(message, capacity, "a Darwin instance takes a writable /root and one more host directory (-v)");
            return EINVAL;
        }
    }
    return 0;
}

int rootfs_init(Rootfs *fs, const RootfsConfig *config, const char *scratch_directory) {
    int writable = config->writable_root && !config->immutable_root;
    *fs = (Rootfs){.mounts = {
        [ROOT_MOUNT] = {.prefix = "/", .writable = writable, .immutable = config->immutable_root},
        [HOME_MOUNT] = {.prefix = "/root", .writable = 1},
        [TMP_MOUNT] = {.prefix = "/tmp", .writable = 1},
        [VOLUME_MOUNT] = {.prefix = fs->volume, .writable = config->volume_writable},
    }};
    const char *sources[ROOTFS_MOUNT_COUNT] = {config->root, config->home, NULL, config->volume};
    if (config->volume) {
        size_t length = config->volume_guest ? strlen(config->volume_guest) : 0;
        if (length < 2 || length >= sizeof(fs->volume) || config->volume_guest[0] != '/') {
            errno = EINVAL;
            return -1;
        }
        memcpy(fs->volume, config->volume_guest, length + 1);
    }
    char guest_tmp[sizeof(fs->scratch) + sizeof("/tmp")];
    if (!scratch_directory || !*scratch_directory) {
        strcpy(fs->scratch, "/private/tmp/vmia-tmp.XXXXXX");
        if (!mkdtemp(fs->scratch)) {
            fs->scratch[0] = 0;
            return -1;
        }
        // The host directory stays private, while every guest UID can use /tmp.
        snprintf(guest_tmp, sizeof(guest_tmp), "%s/tmp", fs->scratch);
        if (mkdir(guest_tmp, 0700) || chmod(guest_tmp, 01777)) {
            int error = errno;
            rootfs_destroy(fs);
            errno = error;
            return -1;
        }
        scratch_directory = guest_tmp;
    }
    sources[TMP_MOUNT] = scratch_directory;
    for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount) {
        if (!sources[mount]) continue;
        // The user selects the directories, which may themselves be host symbolic links.
        int error = dir_fs_init(&fs->mounts[mount].dir, sources[mount], NULL);
        if (error) {
            rootfs_destroy(fs);
            errno = rootfs_host_error(error);
            return -1;
        }
        fs->mounts[mount].present = 1;
    }
    return 0;
}

void rootfs_destroy(Rootfs *fs) {
    for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount)
        if (fs->mounts[mount].present) dir_fs_destroy(&fs->mounts[mount].dir);
    if (fs->scratch[0]) removefile(fs->scratch, NULL, REMOVEFILE_RECURSIVE);
    fs->scratch[0] = 0;
}

static void *mount_fs(const Rootfs *fs, RootfsNode node) { return (void *)&fs->mounts[node.mount].dir; }

static KernelFsNode fs_node(const Rootfs *fs, RootfsNode node) {
    return node.fd < 0 ? dir_fs_root(&fs->mounts[node.mount].dir) : (KernelFsNode){.handle = (uintptr_t)node.fd};
}

int rootfs_check_node(const Rootfs *fs, RootfsNode node) {
    if (node.mount < 0 || node.mount >= ROOTFS_MOUNT_COUNT || !fs->mounts[node.mount].present) return -LINUX_EINVAL;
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
    if (!fs->mounts[node.mount].writable &&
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
    if (!fs->mounts[node.mount].writable) return -LINUX_EROFS;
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

int rootfs_socket_key(const Rootfs *fs, RootfsNode node, const char *path, char key[ROOTFS_PATH_MAX]) {
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return EINVAL;
    char parent[ROOTFS_PATH_MAX];
    size_t length = slash ? (size_t)(slash - path) : 0;
    memcpy(parent, path, length);
    parent[length] = 0;
    KernelOpened opened;
    const RootfsMount *mount = &fs->mounts[node.mount];
    int error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), parent, KOPEN_RDONLY | KOPEN_DIRECTORY, 0,
                                NULL, &opened);
    if (error) return rootfs_host_error(error);
    char inside[ROOTFS_PATH_MAX];
    error = dir_fs_ops.describe_file((void *)&mount->dir, &opened.resource, inside, sizeof(inside));
    guest_resource_close(opened.resource);
    if (error) return rootfs_host_error(error);
    const char *head = strcmp(mount->prefix, "/") ? mount->prefix : "";
    const char *middle = strcmp(inside, "/") ? inside : "";
    int size = snprintf(key, ROOTFS_PATH_MAX, "%s%s/%s", head, middle, name);
    return size < 0 || size >= ROOTFS_PATH_MAX ? ENAMETOOLONG : 0;
}

int rootfs_exists(const Rootfs *fs, RootfsNode node, const char *path) {
    KernelStat status;
    int error = dir_fs_ops.stat(mount_fs(fs, node), fs_node(fs, node), path, 1, &status);
    return error ? rootfs_host_error(error) : 0;
}

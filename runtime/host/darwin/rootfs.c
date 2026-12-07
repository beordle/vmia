// The launcher's side of the guest's host directories (rootfs.h).

#include "rootfs.h"
#include "abi/darwin/wire.h"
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

static int prepare_darwin_upper(const Rootfs *fs, int upper) {
    const RootfsNode lower = {.fd = -1, .mount = ROOT_MOUNT};
    const char cache[] = "System/Library/dyld";
    const char cryptex[] = "/System/Cryptexes/OS/System/Library/dyld";
    if (rootfs_exists(fs, lower, cache) == ENOENT && !rootfs_exists(fs, lower, cryptex + 1)) {
        if (mkdirat(upper, "System", 0755) || mkdirat(upper, "System/Library", 0755) ||
            symlinkat(cryptex, upper, cache)) return -1;
    }
    // tzinit needs an upper directory from which to replace its data-volume links.
    const char *directories[] = {"private", "private/var", "private/var/db", "private/var/db/timezone",
                                 "private/var/folders"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i)
        if (mkdirat(upper, directories[i], 0755)) return -1;
    // Apple userspace recreates the instance's temporary and cache directories here.
    int marker = openat(upper, "private/var/folders/.wh..wh..opq", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    return marker < 0 ? -1 : close(marker);
}

static int rootfs_open(Rootfs *fs, const char *root, const char *home, int instance,
                       const char *scratch_directory, int boot_darwin) {
    const char *writable_root = getenv("ELFRUN_WRITABLE_ROOT"), *root_cache = getenv("ELFRUN_ROOT_CACHE");
    const char *upper = boot_darwin ? NULL : getenv("ELFRUN_ROOT_UPPER");
    int writable = !boot_darwin && (!upper || !*upper) && writable_root && !strcmp(writable_root, "1");
    *fs = (Rootfs){.mounts = {
        [ROOT_MOUNT] = {.prefix = "/", .writable = writable,
                        .immutable = !writable && root_cache && !strcmp(root_cache, "immutable")},
        [HOME_MOUNT] = {.prefix = "/root", .writable = 1},
        [TMP_MOUNT] = {.prefix = "/tmp", .writable = 1},
        [ROOT_UPPER_MOUNT] = {.prefix = "/", .writable = 1},
    }};
    const char *sources[ROOTFS_MOUNT_COUNT] = {root, home, NULL, upper && *upper ? upper : NULL};
    char guest_tmp[sizeof(fs->scratch) + sizeof("/tmp")];
    char guest_upper[sizeof(fs->scratch) + sizeof("/upper")];
    if (instance) {
        if (!scratch_directory || !*scratch_directory) {
            strcpy(fs->scratch, "/private/tmp/elfrun-tmp.XXXXXX");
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
            if (boot_darwin) {
                snprintf(guest_upper, sizeof(guest_upper), "%s/upper", fs->scratch);
                if (mkdir(guest_upper, 0755)) goto failed;
                sources[ROOT_UPPER_MOUNT] = guest_upper;
            }
        }
        sources[TMP_MOUNT] = scratch_directory;
    }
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
    if (boot_darwin) {
        int fd = open(guest_upper, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) goto failed;
        int error = prepare_darwin_upper(fs, fd) ? errno : 0;
        close(fd);
        if (error) { errno = error; goto failed; }
    }
    return 0;
failed: {
    int error = errno;
    rootfs_destroy(fs);
    errno = error;
    return -1;
}
}

int rootfs_init(Rootfs *fs, const char *root, const char *home, int instance, const char *scratch_directory) {
    return rootfs_open(fs, root, home, instance, scratch_directory, 0);
}

int rootfs_boot_darwin(Rootfs *fs, const char *root) {
    return rootfs_open(fs, root, NULL, 1, NULL, 1);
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

// Opens `path` below `node` for the worker. The launcher answers one request at a time, so a FIFO
// opens without waiting for its other end; the worker sets the open file's flags as the guest
// asked. Devices and sockets in a guest's directory are not the host's to hand out.
static int open_entry(const Rootfs *fs, const RootfsRequest *request, int *file) {
    uint64_t kflags = request->flags;
    if (!fs->mounts[request->nodes[0].mount].writable &&
        ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & (KOPEN_CREAT | KOPEN_TRUNC))))
        return -LINUX_EROFS;
    KernelOpened opened;
    int error = dir_fs_ops.open(mount_fs(fs, request->nodes[0]), fs_node(fs, request->nodes[0]), request->paths[0],
                                kflags | KOPEN_NONBLOCK, request->mode, &opened);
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
    int error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), "", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, &opened);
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
    case ROOTFS_OPEN: return open_entry(fs, request, file);
    case ROOTFS_STAT: return dir_fs_ops.stat(dir, at, path, nonzero, &reply->stat);
    case ROOTFS_LOOKUP: {
        if (!*path || strchr(path, '/') || !strcmp(path, ".") || !strcmp(path, "..")) return -LINUX_EINVAL;
        KernelFsNode child = {0};
        int error = dir_fs_ops.lookup(dir, at, path, &reply->stat, nonzero ? &child : NULL);
        if (!error && nonzero && S_ISDIR(reply->stat.mode)) *file = (int)child.handle;
        return error;
    }
    case ROOTFS_STATFS: return dir_fs_ops.statfs(dir, at, path, &reply->statfs);
    case ROOTFS_ROOT_DEVICE_STATUS:
        if (node.mount != ROOT_MOUNT || node.fd >= 0 || *path || nonzero) return -LINUX_EINVAL;
        return ffsctl((int)at.handle, DARWIN_FSCTL_ROOT_DEVICE_STATUS,
                      &reply->root_device_status, 0) < 0 ? failure() : 0;
    case ROOTFS_READLINK: {
        int64_t length = dir_fs_ops.readlink(dir, at, path, reply->path, sizeof(reply->path) - 1);
        if (length < 0) return (int)length;
        reply->path[length] = 0;
        return 0;
    }
    case ROOTFS_DESCRIBE: return dir_fs_ops.describe(dir, at, reply->path, sizeof(reply->path));
    case ROOTFS_LIST: return list_entries(fs, node, file);
    default: break;
    }
    // The rest change the mount.
    if (!fs->mounts[node.mount].writable) return -LINUX_EROFS;
    switch (request->query) {
    case ROOTFS_MKDIR: return dir_fs_ops.mkdir(dir, at, path, request->mode);
    case ROOTFS_MKNOD: return dir_fs_ops.mknod(dir, at, path, request->mode, 0);
    case ROOTFS_UNLINK: return dir_fs_ops.unlink(dir, at, path, nonzero);
    case ROOTFS_RENAME:
    case ROOTFS_LINK: {
        RootfsNode to = request->nodes[1];
        if (to.mount != node.mount) return -LINUX_EXDEV;
        return request->query == ROOTFS_RENAME
            ? dir_fs_ops.rename(dir, at, path, fs_node(fs, to), request->paths[1], (unsigned)request->flags)
            : dir_fs_ops.link(dir, at, path, fs_node(fs, to), request->paths[1], nonzero);
    }
    case ROOTFS_SYMLINK: return dir_fs_ops.symlink(dir, request->paths[1], at, path);
    case ROOTFS_CHMOD: return dir_fs_ops.chmod(dir, at, path, request->mode, nonzero);
    case ROOTFS_CHOWN: return dir_fs_ops.chown(dir, at, path, request->uid, request->gid, request->mode, nonzero);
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
                                &opened);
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

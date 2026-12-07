// The launcher's host directories as file systems of the worker's mount table (proxy_fs.h).

#include "proxy_fs.h"
#include "darwin_file.h"
#include "../../core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static RootfsNode node_at(const ProxyFs *fs, KernelFsNode node) {
    return (RootfsNode){.fd = (int)(intptr_t)node.handle, .mount = fs->mount};
}

// One request about `path` below `dir`; the reply's descriptor, if any, in *file.
static int call(const ProxyFs *fs, enum RootfsQuery query, KernelFsNode dir, const char *path, uint64_t flags,
                uint32_t mode, RootfsReply *reply, int *file) {
    RootfsRequest request = {.query = query, .nodes = {node_at(fs, dir), {-1, fs->mount}}, .paths = {path, ""},
                             .flags = flags, .mode = mode, .socket = -1};
    int unused;
    return -rootfs_call(fs->channel, &request, reply, file ? file : &unused);
}

static int fs_open(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                   KernelOpened *out) {
    const ProxyFs *fs = opaque;
    *out = (KernelOpened){0};
    RootfsReply reply;
    int fd;
    int error = call(fs, ROOTFS_OPEN, dir, path, kflags & ~(uint64_t)KOPEN_CLOEXEC, mode, &reply, &fd);
    if (error) return error;
    if (fd < 0) return -LINUX_EIO;
    if (kflags & KOPEN_PATH) return darwin_proxy_file(fd, fs, kflags, &out->resource);
    // The launcher opened it without waiting; the open file is shared with it, and takes the
    // guest's flag now.
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, kflags & KOPEN_NONBLOCK ? flags | O_NONBLOCK : flags & ~O_NONBLOCK)) {
        error = -linux_errno_from_posix(errno);
        close(fd);
        return error;
    }
    return darwin_proxy_file(fd, fs, kflags, &out->resource);
}

static int fs_stat(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    RootfsReply reply;
    int error = call(opaque, ROOTFS_STAT, dir, path, nofollow != 0, 0, &reply, NULL);
    if (!error) *out = reply.stat;
    return error;
}

static int fs_statfs(void *opaque, KernelFsNode dir, const char *path, KernelStatfs *out) {
    RootfsReply reply;
    int error = call(opaque, ROOTFS_STATFS, dir, path, 0, 0, &reply, NULL);
    if (!error) *out = reply.statfs;
    return error;
}

static int64_t fs_readlink(void *opaque, KernelFsNode dir, const char *path, char *out, size_t cap) {
    RootfsReply reply;
    int error = call(opaque, ROOTFS_READLINK, dir, path, 0, 0, &reply, NULL);
    if (error) return error;
    size_t length = strnlen(reply.path, sizeof(reply.path));
    if (length > cap) length = cap;
    memcpy(out, reply.path, length);
    return (int64_t)length;
}

static int fs_mkdir(void *opaque, KernelFsNode dir, const char *path, uint32_t mode) {
    RootfsReply reply;
    return call(opaque, ROOTFS_MKDIR, dir, path, 0, mode, &reply, NULL);
}

static int fs_set_dir_attribute(void *opaque, KernelFsNode dir, unsigned attribute, uint32_t value) {
    RootfsReply reply;
    return call(opaque, ROOTFS_SET_DIR_ATTRIBUTE, dir, "", value, attribute, &reply, NULL);
}

static int fs_mknod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device) {
    (void)device;
    RootfsReply reply;
    return call(opaque, ROOTFS_MKNOD, dir, path, 0, mode, &reply, NULL);
}

static int fs_unlink(void *opaque, KernelFsNode dir, const char *path, int remove_directory) {
    RootfsReply reply;
    return call(opaque, ROOTFS_UNLINK, dir, path, remove_directory != 0, 0, &reply, NULL);
}

static int two_paths(const ProxyFs *fs, enum RootfsQuery query, KernelFsNode from, const char *from_path,
                     KernelFsNode to, const char *to_path, uint64_t flags) {
    RootfsRequest request = {.query = query, .nodes = {node_at(fs, from), node_at(fs, to)},
                             .paths = {from_path, to_path}, .flags = flags, .socket = -1};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

static int fs_rename(void *opaque, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                     unsigned flags) {
    return two_paths(opaque, ROOTFS_RENAME, from, from_path, to, to_path, flags);
}

static int fs_link(void *opaque, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                   int follow) {
    return two_paths(opaque, ROOTFS_LINK, from, from_path, to, to_path, follow != 0);
}

static int fs_symlink(void *opaque, const char *target, KernelFsNode dir, const char *path) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_SYMLINK, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, target}, .socket = -1};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

static int fs_chmod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    RootfsReply reply;
    return call(opaque, ROOTFS_CHMOD, dir, path, nofollow != 0, mode, &reply, NULL);
}

static int fs_chown(void *opaque, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode, int nofollow) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_CHOWN, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, ""}, .flags = nofollow != 0, .mode = mode, .uid = uid, .gid = gid,
                             .socket = -1};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

static int fs_utimens(void *opaque, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                      int nofollow) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_TIMES, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, ""}, .flags = nofollow != 0, .times = {times[0], times[1]},
                             .socket = -1};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

static int fs_describe(void *opaque, KernelFsNode node, char *out, size_t cap) {
    if ((int)(intptr_t)node.handle < 0) {
        if (cap < 2) return -LINUX_ENAMETOOLONG;
        strcpy(out, "/");
        return 0;
    }
    RootfsReply reply;
    int error = call(opaque, ROOTFS_DESCRIBE, node, "", 0, 0, &reply, NULL);
    if (error) return error;
    if (strnlen(reply.path, sizeof(reply.path)) >= cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, reply.path);
    return 0;
}

static int fs_node_of(void *opaque, const GuestFdResource *file, KernelFsNode *out) {
    if (darwin_file_owner(file) != opaque || file->kind != GUEST_FILE_DIRECTORY) return -LINUX_ENOTDIR;
    int copy = fcntl((int)file->handle, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return -linux_errno_from_posix(errno);
    *out = (KernelFsNode){.handle = (uintptr_t)(intptr_t)copy};
    return 0;
}

static void fs_node_release(void *opaque, KernelFsNode node) {
    (void)opaque;
    int fd = (int)(intptr_t)node.handle;
    if (fd >= 0) close(fd);
}

static const KernelFsNode ROOT_NODE = {.handle = (uintptr_t)(intptr_t)-1};

int proxy_fs_measure_platform_code(const ProxyFs *fs, const GuestFdResource *file,
                                   uint8_t digest[SHA256_DIGEST_BYTES]) {
    if (darwin_file_owner(file) != fs || file->kind != GUEST_FILE_NATIVE) return -LINUX_EACCES;
    RootfsReply reply;
    KernelFsNode node = {.handle = file->handle};
    int error = call(fs, ROOTFS_MEASURE_PLATFORM_CODE, node, "", 0, 0, &reply, NULL);
    if (!error) memcpy(digest, reply.code_digest, SHA256_DIGEST_BYTES);
    return error;
}

int proxy_fs_verify_platform_text(const ProxyFs *fs, const GuestFdResource *file, uint64_t offset, uint64_t length) {
    if (darwin_file_owner(file) != fs || file->kind != GUEST_FILE_NATIVE) return -LINUX_EACCES;
    if (!length || length > UINT32_MAX) return -LINUX_EINVAL;
    RootfsReply reply;
    return call(fs, ROOTFS_VERIFY_PLATFORM_TEXT, (KernelFsNode){.handle = file->handle},
                "", offset, (uint32_t)length, &reply, NULL);
}

static int fs_lookup(void *opaque, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    RootfsReply reply;
    int fd = -1;
    int error = call(opaque, ROOTFS_LOOKUP, dir, name, child != NULL, 0, &reply, &fd);
    if (error) return error;
    if (child && S_ISDIR(reply.stat.mode)) {
        if (fd < 0) return -LINUX_EIO;
        *child = (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd};
    } else if (fd >= 0) {
        close(fd);
    }
    *out = reply.stat;
    return 0;
}

static int fs_describe_file(void *opaque, const GuestFdResource *file, char *out, size_t cap) {
    if (darwin_file_owner(file) != opaque) return -LINUX_ENOENT;
    return fs_describe(opaque, (KernelFsNode){.handle = file->handle}, out, cap);
}

static int fs_snapshot(void *opaque, KernelFsSnapshot *out) {
    const ProxyFs *fs = opaque;
    KernelStat status;
    int error = fs_stat(opaque, ROOT_NODE, "", 0, &status);
    if (error) return error;
    strcpy(out->kind, "darwin-dir");
    snprintf(out->identity, sizeof(out->identity), "%llu:%llu",
             (unsigned long long)status.dev, (unsigned long long)status.ino);
    out->rebind = fs->mount == TMP_MOUNT;
    return 0;
}

const KernelFsOps proxy_fs_ops = {
    .open = fs_open,
    .open_exclusive = fs_open,
    .stat = fs_stat,
    .statfs = fs_statfs,
    .readlink = fs_readlink,
    .mkdir = fs_mkdir,
    .mknod = fs_mknod,
    .unlink = fs_unlink,
    .rename = fs_rename,
    .link = fs_link,
    .symlink = fs_symlink,
    .chmod = fs_chmod,
    .chown = fs_chown,
    .utimens = fs_utimens,
    .set_dir_attribute = fs_set_dir_attribute,
    .describe = fs_describe,
    .describe_file = fs_describe_file,
    .node_of = fs_node_of,
    .node_release = fs_node_release,
    .snapshot = fs_snapshot,
};

int proxy_fs_mount(ProxyFs fs[ROOTFS_MOUNT_COUNT], int channel, KernelFiles *files, KernelOverlayFs *overlay,
                   DarwinBootCode *boot_code) {
    static const char *const prefixes[ROOTFS_MOUNT_COUNT] = {"/", "/root", "/tmp", "/"};
    static KernelFsOps layer_ops;
    RootfsReply reply = {0};
    int unused;
    RootfsRequest request = {.query = ROOTFS_MOUNTS, .nodes = {{-1, 0}, {-1, 0}}, .socket = -1};
    if (channel < 0) reply.mounts.present = 1u << ROOT_MOUNT;
    else if (rootfs_call(channel, &request, &reply, &unused)) return -LINUX_EIO;
    *boot_code = reply.mounts.boot_code;
    int layered = (reply.mounts.present & (1u << ROOT_UPPER_MOUNT)) != 0;
    if (layered) {
        if (!(reply.mounts.present & (1u << ROOT_MOUNT)) ||
            !(reply.mounts.writable & (1u << ROOT_UPPER_MOUNT))) return -LINUX_EINVAL;
        fs[ROOT_UPPER_MOUNT] = (ProxyFs){.channel = channel, .mount = ROOT_UPPER_MOUNT, .prefix = "/"};
        layer_ops = proxy_fs_ops;
        layer_ops.lookup = fs_lookup;
    }
    for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount) {
        if (mount == ROOT_UPPER_MOUNT || !(reply.mounts.present & (1u << mount))) continue;
        fs[mount] = (ProxyFs){.channel = channel, .mount = mount};
        strcpy(fs[mount].prefix, prefixes[mount]);
        unsigned flags = reply.mounts.writable & (1u << mount) ? 0 : KERNEL_MOUNT_READ_ONLY;
        if (mount == ROOT_MOUNT && (flags & KERNEL_MOUNT_READ_ONLY)) {
            KernelStat status;
            if (!fs_stat(&fs[mount], ROOT_NODE, "", 0, &status)) {
                fs[mount].has_root_device = 1;
                fs[mount].root_device = status.dev;
            }
        }
        KernelFsLayer layer = {&proxy_fs_ops, &fs[mount], ROOT_NODE};
        if (mount == ROOT_MOUNT && layered) layer.ops = &layer_ops;
        if (reply.mounts.immutable & (1u << mount)) {
            int error = kernel_indexfs_init_layer(&fs[mount].index, layer);
            if (error) return error;
            layer = (KernelFsLayer){&kernel_indexfs_ops, &fs[mount].index, kernel_indexfs_root(&fs[mount].index)};
            flags = KERNEL_MOUNT_READ_ONLY;
        }
        if (mount == ROOT_MOUNT && layered) {
            KernelFsLayer upper = {&layer_ops, &fs[ROOT_UPPER_MOUNT], ROOT_NODE};
            int error = kernel_overlayfs_init(overlay, upper, &layer, 1);
            if (error) return error;
            layer = (KernelFsLayer){&kernel_overlayfs_ops, overlay, kernel_overlayfs_root(overlay)};
            flags = 0;
        }
        if (!kernel_files_mount(files, prefixes[mount], layer.ops, layer.fs, layer.root, flags))
            return -LINUX_ENOMEM;
    }
    return 0;
}

int proxy_fs_file_path(const ProxyFs *fs, int fd, char *out, size_t cap) {
    char inside[ROOTFS_PATH_MAX];
    int error = fs_describe((void *)fs, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, inside, sizeof(inside));
    if (error) return error;
    const char *head = strcmp(fs->prefix, "/") ? fs->prefix : "";
    const char *tail = strcmp(inside, "/") || !*head ? inside : "";
    if (strlen(head) + strlen(tail) >= cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, head);
    strcat(out, tail);
    return 0;
}

int proxy_fs_file_list(const ProxyFs *fs, int fd, int *listing) {
    RootfsReply reply;
    int error = call(fs, ROOTFS_LIST, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, "", 0, 0, &reply, listing);
    if (!error && *listing < 0) error = -LINUX_EIO;
    return error;
}

int proxy_fs_file_chmod(const ProxyFs *fs, int fd, uint32_t mode) {
    RootfsReply reply;
    return call(fs, ROOTFS_CHMOD_FD, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, "", 0, mode, &reply, NULL);
}

int proxy_fs_file_chown(const ProxyFs *fs, int fd, uint32_t uid, uint32_t gid, uint32_t mode) {
    RootfsRequest request = {.query = ROOTFS_CHOWN_FD, .nodes = {{fd, fs->mount}, {-1, fs->mount}},
                              .paths = {"", ""}, .uid = uid, .gid = gid, .mode = mode, .socket = -1};
    RootfsReply reply;
    int unused;
    return -rootfs_call(fs->channel, &request, &reply, &unused);
}

int proxy_fs_file_utimens(const ProxyFs *fs, int fd, const KernelTimespec times[2]) {
    RootfsRequest request = {.query = ROOTFS_TIMES_FD, .nodes = {{fd, fs->mount}, {-1, fs->mount}},
                             .paths = {"", ""}, .times = {times[0], times[1]}, .socket = -1};
    RootfsReply reply;
    int unused;
    return -rootfs_call(fs->channel, &request, &reply, &unused);
}

int64_t proxy_fs_file_getxattr(const ProxyFs *fs, int fd, const char *name, void *out, size_t capacity) {
    RootfsReply reply;
    int value;
    int error = call(fs, ROOTFS_GETXATTR_FD, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, name,
                     capacity, 0, &reply, &value);
    if (error) return error;
    if (!capacity || !reply.xattr_size) {
        if (value >= 0) close(value);
        return (int64_t)reply.xattr_size;
    }
    if (value < 0) return -LINUX_EIO;
    if (reply.xattr_size > capacity) {
        close(value);
        return -LINUX_EIO;
    }
    ssize_t size;
    do { size = pread(value, out, (size_t)reply.xattr_size, 0); } while (size < 0 && errno == EINTR);
    close(value);
    return size == (ssize_t)reply.xattr_size ? size : -LINUX_EIO;
}

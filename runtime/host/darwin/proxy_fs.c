// The launcher's host directories as file systems of the worker's mount table (proxy_fs.h).

#include "proxy_fs.h"
#include "core/task/sys_cred.h"
#include "core/fs/dcache.h"
#include "core/fs/dir_lock.h"
#include "darwin_file.h"
#include "../../core/event/kernel_lock.h"
#include "../posix/host_file.h"
#include "host/posix/errno_map.h"
#include "personality/darwin/program.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static RootfsNode node_at(const ProxyFs *fs, KernelFsNode node) {
    return (RootfsNode){.fd = (int)(intptr_t)node.handle, .mount = fs->mount};
}

static int proxy_rootfs_call(int channel, const RootfsRequest *request, RootfsReply *reply, int *file) {
    // Only drop locks around blocking supervisor IPC when the caller holds shared
    // (read-only) locks; never drop an exclusive KSYS_LOCK_FD write lock mid-mutation.
    // Nor under a directory's lock: who holds the process's locks then may be waiting for it
    // (core/fs/dir_lock.h).
    int shared = kernel_lock_files_shared(kernel_current) && !kernel_dir_locks_held(kernel_dir_locks_current());
    if (shared) kernel_block_begin_current();
    int error = rootfs_call(channel, request, reply, file);
    if (shared) kernel_block_end_current();
    return error;
}

// One request about `path` below `dir`; the reply's descriptor, if any, in *file.
static int call(const ProxyFs *fs, enum RootfsQuery query, KernelFsNode dir, const char *path, uint64_t flags,
                uint32_t mode, RootfsReply *reply, int *file) {
    RootfsRequest request = {.query = query, .nodes = {node_at(fs, dir), {-1, fs->mount}}, .paths = {path, ""},
                             .flags = flags, .mode = mode};
    int unused;
    return -proxy_rootfs_call(fs->channel, &request, reply, file ? file : &unused);
}

static int opened_file(const ProxyFs *fs, int fd, uint64_t kflags, KernelOpened *out);

static int fs_open(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                   const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    const ProxyFs *fs = opaque;
    *out = (KernelOpened){0};
    RootfsReply reply;
    int fd;
    int error = call(fs, ROOTFS_OPEN, dir, path, kflags & ~(uint64_t)KOPEN_CLOEXEC, mode, &reply, &fd);
    if (error) return error;
    if (fd < 0) return -LINUX_EIO;
    return opened_file(fs, fd, kflags, out);
}

static int opened_regular_file(const ProxyFs *fs, int fd, uint64_t kflags, int flags_exact, KernelOpened *out) {
    if (!flags_exact && !(kflags & KOPEN_PATH)) {
        int error, flags = fcntl(fd, F_GETFL);
        if (flags < 0) {
            error = -linux_errno_from_posix(errno);
            close(fd);
            return error;
        }
        int want = (kflags & KOPEN_NONBLOCK) ? O_NONBLOCK : 0;
        if ((flags & O_NONBLOCK) != want && fcntl(fd, F_SETFL, want ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK))) {
            error = -linux_errno_from_posix(errno);
            close(fd);
            return error;
        }
    }
    return darwin_proxy_regular_file(fd, fs, kflags, &out->resource);
}

// The open file of `fd`, which the launcher opened for `kflags`.
static int opened_file(const ProxyFs *fs, int fd, uint64_t kflags, KernelOpened *out) {
    if (kflags & KOPEN_PATH) return darwin_proxy_file(fd, fs, kflags, &out->resource);
    // The launcher opened it without waiting; the open file is shared with it, and takes the
    // guest's flag now.
    int error, flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        error = -linux_errno_from_posix(errno);
        close(fd);
        return error;
    }
    int want = (kflags & KOPEN_NONBLOCK) ? O_NONBLOCK : 0;
    if ((flags & O_NONBLOCK) != want && fcntl(fd, F_SETFL, want ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK))) {
        error = -linux_errno_from_posix(errno);
        close(fd);
        return error;
    }
    return darwin_proxy_file(fd, fs, kflags, &out->resource);
}

// A whole path's reply (KernelFsOps.open_whole, stat_whole): the call's result.
static int whole_result(int error, const RootfsReply *reply, KernelFsLink *link) {
    if (error || !reply->outcome) return error;
    if (reply->outcome != KERNEL_FS_LINK || !link) return KERNEL_FS_WALK;
    link->length = strnlen(reply->path, sizeof(reply->path) - 1);
    memcpy(link->target, reply->path, link->length);
    link->target[link->length] = 0;
    return KERNEL_FS_LINK;
}

static int fs_open_whole(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out,
                         KernelFsLink *link) {
    const ProxyFs *fs = opaque;
    *out = (KernelOpened){0};
    RootfsReply reply;
    int fd;
    int error = whole_result(call(fs, ROOTFS_OPEN_WHOLE, dir, path, kflags & ~(uint64_t)KOPEN_CLOEXEC, 0, &reply, &fd),
                             &reply, link);
    if (error || fd < 0) {
        if (fd >= 0) close(fd);
        return error ? error : -LINUX_EIO;
    }
    return opened_file(fs, fd, kflags, out);
}

static int fs_stat_whole(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out,
                         KernelFsLink *link) {
    RootfsReply reply;
    int error = whole_result(call(opaque, ROOTFS_STAT_WHOLE, dir, path, nofollow != 0, 0, &reply, NULL), &reply, link);
    if (!error) *out = reply.stat;
    return error;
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

static int fs_mkdir(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    RootfsReply reply;
    return call(opaque, ROOTFS_MKDIR, dir, path, 0, mode, &reply, NULL);
}

static int fs_set_dir_attribute(void *opaque, KernelFsNode dir, unsigned attribute, uint32_t value,
                                const char *label) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {
        .query = ROOTFS_SET_DIR_ATTRIBUTE,
        .nodes = {node_at(fs, dir), {-1, fs->mount}},
        .paths = {"", label ? label : ""},
        .flags = value,
        .mode = attribute,
    };
    RootfsReply reply;
    int unused;
    return -proxy_rootfs_call(fs->channel, &request, &reply, &unused);
}

static int fs_set_file_flags(void *opaque, KernelFsNode dir, const char *path, uint32_t value, int nofollow) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {
        .query = ROOTFS_SET_DIR_ATTRIBUTE,
        .nodes = {node_at(fs, dir), {-1, fs->mount}},
        .paths = {path, ""},
        .flags = value,
        .mode = KERNEL_DIR_FILE_FLAGS,
        .uid = nofollow ? 1u : 0u,
    };
    RootfsReply reply;
    int unused;
    return -proxy_rootfs_call(fs->channel, &request, &reply, &unused);
}

static int fs_mknod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                 const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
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
                             .paths = {from_path, to_path}, .flags = flags};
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

static int fs_symlink(void *opaque, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_SYMLINK, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, target}};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

static int fs_chmod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    RootfsReply reply;
    return call(opaque, ROOTFS_CHMOD, dir, path, nofollow != 0, mode, &reply, NULL);
}

static int fs_chown(void *opaque, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                    int nofollow) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_CHOWN, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, ""}, .flags = nofollow != 0, .mode = mode,
                             .owner = {.uid = uid, .gid = gid}};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

static int fs_utimens(void *opaque, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                      int nofollow) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_TIMES, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, ""}, .flags = nofollow != 0, .times = {times[0], times[1]}};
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

static int tree_redirect(const RootfsReply *reply, char *out) {
    size_t n = strnlen(reply->path, sizeof(reply->path));
    if (!out || !n || n >= sizeof(reply->path)) return KERNEL_FS_WALK;
    if (reply->outcome == KERNEL_FS_LINK && reply->path[0] != '/') return KERNEL_FS_WALK;
    memcpy(out, reply->path, n + 1);
    return reply->outcome;
}

// The launcher answers for a whole path of an overlay in one request, but not at one moment, and it
// cannot wait for a member's directory lock. Its answer stands when no call was removing, moving or
// copying up a directory from before it was asked until it was heard: noted before, compared after.
// Otherwise the path is walked.
typedef struct {
    uint64_t generation;
    uint32_t taken_away;
} TreeMoment;

static int tree_settled(TreeMoment *now) {
    int unsettled = kernel_dcache_unsettled(&now->generation);
    now->taken_away = kernel_dir_taken_away_count(kernel_dir_locks_current());
    return !unsettled;
}

static int tree_stood(const TreeMoment *before) {
    TreeMoment now;
    return tree_settled(&now) && now.generation == before->generation && now.taken_away == before->taken_away;
}

static int proxy_overlay_open_tree(void *opaque, const char *path, uint64_t kflags, KernelOpened *out, char *redirect) {
    KernelOverlayFs *overlay = opaque;
    const KernelHostfs *lower = overlay->layers[1].fs;
    const ProxyFs *lower_fs = lower->fs;
    TreeMoment before;
    if (!tree_settled(&before)) return KERNEL_FS_WALK;
    RootfsReply reply;
    int fd = -1;
    enum RootfsQuery query = kflags & KOPEN_DIRECTORY ? ROOTFS_OVERLAY_OPEN_DIR : ROOTFS_OVERLAY_OPEN_READ;
    unsigned mode = KERNEL_TREE_SEARCH_ALL | (redirect ? ROOTFS_TREE_REDIRECT : 0);
    if (kflags & KOPEN_NOFOLLOW) mode |= KERNEL_TREE_NOFOLLOW;
    uint32_t open_flags = 0;
    if (query == ROOTFS_OVERLAY_OPEN_READ && !(kflags & (KOPEN_CREAT | KOPEN_TRUNC | KOPEN_PATH | KOPEN_DIRECTORY))) {
        mode |= ROOTFS_TREE_OPEN_DIRECT;
        open_flags = (uint32_t)(kflags & (KOPEN_ACCMODE | KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_SYNC | KOPEN_DSYNC));
    }
    RootfsRequest request = {.query = query, .nodes = {node_at(lower_fs, ROOT_NODE), {-1, lower_fs->mount}},
                             .paths = {path, ""}, .flags = overlay->device, .mode = mode, .uid = open_flags};
    if (proxy_rootfs_call(lower_fs->channel, &request, &reply, &fd))
        return KERNEL_FS_WALK;
    if (!tree_stood(&before)) {
        if (fd >= 0) close(fd);
        return KERNEL_FS_WALK;
    }
    if (reply.outcome || fd < 0) {
        if (fd >= 0) close(fd);
        if (reply.outcome == KERNEL_FS_LINK) return tree_redirect(&reply, redirect);
        return reply.outcome < 0 ? reply.outcome : KERNEL_FS_WALK;
    }
    if (reply.layer & ROOTFS_LAYER_OPENED) {
        int flags_exact = (reply.layer & ROOTFS_LAYER_FLAGS_EXACT) != 0;
        unsigned layer = reply.layer & ~(ROOTFS_LAYER_OPENED | ROOTFS_LAYER_FLAGS_EXACT);
        if (layer > 1u) {
            close(fd);
            return KERNEL_FS_WALK;
        }
        KernelHostfs *hfs = overlay->layers[layer].fs;
        *out = (KernelOpened){0};
        int error = opened_regular_file(hfs->fs, fd, kflags, flags_exact, out);
        return error ? error : kernel_hostfs_open_marker(hfs, kflags, out);
    }
    if (reply.layer > 1u) {
        close(fd);
        return KERNEL_FS_WALK;
    }
    return kernel_overlayfs_open_layer(overlay, reply.layer, path, before.generation, (KernelFsNode){.handle = (uintptr_t)fd},
                                       &reply.stat, kflags, out);
}

static int proxy_stat_crossing(void *opaque, const char *parent, const KernelMount *mounted,
                               const char *suffix, KernelStat *out) {
    const KernelOverlayFs *overlay = opaque;
    const KernelHostfs *lower = overlay->layers[1].fs;
    const ProxyFs *root = lower->fs;
    const ProxyFs *fs = kernel_hostfs_lower_of(mounted->ops, mounted->fs, &proxy_fs_hostfs);
    if (!fs || fs->channel != root->channel || fs->mount < 2 || mounted->root.handle != ROOT_NODE.handle)
        return KERNEL_FS_WALK;
    RootfsRequest request = {.query = ROOTFS_STAT_WHOLE, .nodes = {node_at(fs, ROOT_NODE), {-1, fs->mount}},
                             .paths = {suffix, parent}, .mode = ROOTFS_TREE_PARENT};
    RootfsReply reply;
    int unused;
    if (proxy_rootfs_call(fs->channel, &request, &reply, &unused)) return KERNEL_FS_WALK;
    if (reply.outcome) return reply.outcome == -LINUX_ENOENT ? -LINUX_ENOENT : KERNEL_FS_WALK;
    *out = reply.stat;
    return 0;
}

static int proxy_overlay_volume_tree(void *opaque, const char *path, uint64_t *device, size_t *prefix) {
    const KernelOverlayFs *overlay = opaque;
    const KernelHostfs *lower = overlay->layers[1].fs;
    RootfsReply reply;
    unsigned mode = ROOTFS_TREE_VOLUME;
    if (kernel_cred_overrides(kernel_cred_current())) mode |= KERNEL_TREE_SEARCH_ALL;
    TreeMoment before;
    if (!tree_settled(&before) ||
        call(lower->fs, ROOTFS_OVERLAY_STAT, ROOT_NODE, path, overlay->device, mode, &reply, NULL) ||
        !tree_stood(&before) || reply.outcome) return KERNEL_FS_WALK;
    *device = reply.volume.device;
    *prefix = reply.volume.prefix;
    return 0;
}

static int proxy_overlay_stat_tree(void *opaque, const char *path, unsigned flags, KernelStat *out,
                                   char *redirect) {
    const KernelOverlayFs *overlay = opaque;
    const KernelHostfs *lower = overlay->layers[1].fs;
    RootfsReply reply;
    unsigned mode = kernel_cred_overrides(kernel_cred_current()) ? KERNEL_TREE_SEARCH_ALL : 0;
    mode |= flags & (KERNEL_TREE_NOFOLLOW | KERNEL_TREE_READLINK);
    if (redirect) mode |= ROOTFS_TREE_REDIRECT;
    TreeMoment before;
    if (!tree_settled(&before) ||
        call(lower->fs, ROOTFS_OVERLAY_STAT, ROOT_NODE, path, overlay->device, mode, &reply, NULL) ||
        !tree_stood(&before))
        return KERNEL_FS_WALK;
    if (reply.outcome == KERNEL_FS_LINK || reply.outcome == KERNEL_FS_RAW_LINK)
        return tree_redirect(&reply, redirect);
    if (reply.outcome) return reply.outcome;
    *out = reply.stat;
    return 0;
}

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
    *out = reply.stat;
    if (child && (out->mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) {
        if (fd < 0) return -LINUX_EIO;
        *child = (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd};
    } else if (fd >= 0) {
        close(fd);
    }
    return 0;
}

static int64_t fs_list_small(void *opaque, KernelFsNode dir, void *buffer, size_t capacity) {
    RootfsReply reply;
    int fd = -1;
    int error = call(opaque, ROOTFS_LIST_SMALL, dir, "", capacity, 0, &reply, &fd);
    if (error) return error;
    if (fd >= 0) {
        int valid = reply.outcome > (int)sizeof(reply.records) && (size_t)reply.outcome <= capacity &&
                    !rootfs_read_payload(fd, buffer, (size_t)reply.outcome);
        close(fd);
        return valid ? reply.outcome : -LINUX_EIO;
    }
    if ((size_t)reply.outcome > sizeof(reply.records) || (size_t)reply.outcome > capacity) return -LINUX_EIO;
    memcpy(buffer, reply.records, (size_t)reply.outcome);
    return reply.outcome;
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
    strcpy(out->kind, "dir");
    snprintf(out->identity, sizeof(out->identity), "%llu:%llu",
             (unsigned long long)status.dev, (unsigned long long)status.ino);
    out->rebind = (fs->flags & ROOTFS_SCRATCH) != 0;
    return 0;
}

static int64_t proxy_xattr(const ProxyFs *fs, enum RootfsQuery query, KernelFsNode dir, const char *path,
                           int nofollow, KernelXattrOperation op, const char *name, void *buf, size_t size,
                           unsigned flags) {
    if ((op == KXATTR_GET || op == KXATTR_LIST) && size > KXATTR_VALUE_MAX) size = KXATTR_VALUE_MAX;
    if (op == KXATTR_SET && size > KXATTR_VALUE_MAX) return -LINUX_E2BIG;
    RootfsRequest request = {
        .query = query,
        .nodes = {node_at(fs, dir), {-1, fs->mount}},
        .paths = {query == ROOTFS_XATTR_FD ? (name ? name : "") : (path ? path : ""),
                  query == ROOTFS_XATTR_FD ? "" : (name ? name : "")},
        .flags = op == KXATTR_SET ? (uint64_t)flags : (uint64_t)size,
        .mode = (uint32_t)op,
        .uid = (uint32_t)(nofollow != 0),
        .xattr_value = op == KXATTR_SET ? buf : NULL,
        .xattr_size = op == KXATTR_SET ? size : 0,
    };
    RootfsReply reply;
    int value = -1;
    int error = -proxy_rootfs_call(fs->channel, &request, &reply, &value);
    if (error) {
        if (value >= 0) close(value);
        return error;
    }
    if (op != KXATTR_GET && op != KXATTR_LIST) {
        if (value >= 0) close(value);
        return 0;
    }
    if (!size || !reply.xattr.size) {
        if (value >= 0) close(value);
        return (int64_t)reply.xattr.size;
    }
    if (reply.xattr.size > size) {
        if (value >= 0) close(value);
        return -LINUX_EIO;
    }
    if (reply.xattr.size <= sizeof(reply.xattr.data)) {
        if (value >= 0) close(value);
        memcpy(buf, reply.xattr.data, (size_t)reply.xattr.size);
        return (int64_t)reply.xattr.size;
    }
    if (value < 0) return -LINUX_EIO;
    ssize_t got = 0;
    while (got < (ssize_t)reply.xattr.size) {
        ssize_t n = pread(value, (char *)buf + got, (size_t)reply.xattr.size - (size_t)got, (off_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(value);
            return -LINUX_EIO;
        }
        got += n;
    }
    close(value);
    return got;
}

static int64_t fs_xattr_read(void *opaque, enum RootfsQuery query, KernelFsNode dir, const char *path,
                             int nofollow, const char *name, void *out, size_t cap) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {
        .query = query,
        .nodes = {node_at(fs, dir), {-1, fs->mount}},
        .paths = {path, name},
        .flags = (uint64_t)cap,
        .mode = nofollow ? 1u : 0u,
    };
    RootfsReply reply;
    int value = -1;
    int error = -rootfs_call(fs->channel, &request, &reply, &value);
    if (error) {
        if (value >= 0) close(value);
        return error;
    }
    if (value < 0 && reply.outcome > 0) {
        size_t n = (size_t)reply.outcome;
        if (n > cap || n > sizeof(reply.records)) return -LINUX_EIO;
        memcpy(out, reply.records, n);
        return (int64_t)n;
    }
    if (!cap || !reply.xattr_size) {
        if (value >= 0) close(value);
        return (int64_t)reply.xattr_size;
    }
    if (value < 0 || reply.xattr_size > cap) {
        if (value >= 0) close(value);
        return -LINUX_EIO;
    }
    int ok = !rootfs_read_payload(value, out, (size_t)reply.xattr_size);
    close(value);
    return ok ? (int64_t)reply.xattr_size : -LINUX_EIO;
}

static int64_t fs_getxattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                           const char *name, void *out, size_t cap) {
    return fs_xattr_read(opaque, ROOTFS_GETXATTR, dir, path, nofollow, name, out, cap);
}

static int64_t fs_listxattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                            char *out, size_t cap) {
    return fs_xattr_read(opaque, ROOTFS_LISTXATTR, dir, path, nofollow, "", out, cap);
}

static int fs_setxattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                       const char *name, const void *value, size_t size, int flags) {
    const ProxyFs *fs = opaque;
    int payload_fd = -1;
    if (size > 0) {
        payload_fd = rootfs_payload_pipe(value, size, NULL, 0);
        if (payload_fd < 0) return -LINUX_E2BIG;
    }
    RootfsRequest request = {
        .query = ROOTFS_SETXATTR,
        .nodes = {node_at(fs, dir), {payload_fd, fs->mount}},
        .paths = {path, name},
        .flags = (uint64_t)size,
        .mode = (nofollow ? 1u : 0u) | (((uint32_t)flags & 3u) << 1),
    };
    RootfsReply reply;
    int unused = -1;
    int error = -rootfs_call(fs->channel, &request, &reply, &unused);
    if (payload_fd >= 0) close(payload_fd);
    if (unused >= 0) close(unused);
    return error;
}

static int fs_removexattr(void *opaque, KernelFsNode dir, const char *path, int nofollow, const char *name) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {
        .query = ROOTFS_REMOVEXATTR,
        .nodes = {node_at(fs, dir), {-1, fs->mount}},
        .paths = {path, name},
        .mode = nofollow ? 1u : 0u,
    };
    RootfsReply reply;
    int unused = -1;
    int error = -rootfs_call(fs->channel, &request, &reply, &unused);
    if (unused >= 0) close(unused);
    return error;
}

static int fs_cache_policy(void *opaque) {
    const ProxyFs *fs = opaque;
    if (fs->flags & ROOTFS_IMMUTABLE) return KERNEL_FS_CACHE_IMMUTABLE;
    if (fs->flags & ROOTFS_CACHE_NONE) return KERNEL_FS_CACHE_NONE;
    if (fs->flags & (ROOTFS_CACHE_TRUST | ROOTFS_UPPER | ROOTFS_SCRATCH)) return KERNEL_FS_CACHE_TRUST;
    return KERNEL_FS_CACHE_REVALIDATE;
}

static int fs_revalidate(void *opaque, KernelFsNode dir, const char *name, const KernelStat *cached) {
    KernelStat now;
    if (fs_stat(opaque, dir, name, 1, &now)) return 0;
    return now.dev == cached->dev && now.ino == cached->ino && now.ctime.sec == cached->ctime.sec &&
           now.ctime.nsec == cached->ctime.nsec && (now.mode & KERNEL_S_IFMT) == (cached->mode & KERNEL_S_IFMT);
}

const KernelFsOps proxy_fs_ops = {
    .open = fs_open,
    .open_exclusive = fs_open,
    .open_whole = fs_open_whole,
    .lookup = fs_lookup,
    .cache_policy = fs_cache_policy,
    .revalidate = fs_revalidate,
    .list_small = fs_list_small,
    .stat = fs_stat,
    .stat_whole = fs_stat_whole,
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
    .getxattr = fs_getxattr,
    .setxattr = fs_setxattr,
    .listxattr = fs_listxattr,
    .removexattr = fs_removexattr,
    .set_dir_attribute = fs_set_dir_attribute,
    .set_file_flags = fs_set_file_flags,
    .describe = fs_describe,
    .describe_file = fs_describe_file,
    .node_of = fs_node_of,
    .node_release = fs_node_release,
    .snapshot = fs_snapshot,
    // Each request has a reply channel of its own, and the broker channel takes whole datagrams:
    // the threads of a process ask at once, and the launcher answers in turn.
    .concurrent = 1,
};

// ---- What hostfs needs (core/fs/hostfs.h) ------------------------------------------------------

static int record_read(void *opaque, KernelFsNode dir, const char *path, KernelOwner *out) {
    RootfsReply reply;
    int error = call(opaque, ROOTFS_RECORD_READ, dir, path, 0, 0, &reply, NULL);
    if (error) return error;
    if (reply.record.has) *out = reply.record.owner;
    return reply.record.has;
}

static int record_write(void *opaque, KernelFsNode dir, const char *path, const KernelOwner *record) {
    const ProxyFs *fs = opaque;
    RootfsRequest request = {.query = ROOTFS_RECORD_WRITE, .nodes = {node_at(fs, dir), {-1, fs->mount}},
                             .paths = {path, ""}, .flags = !record, .owner = record ? *record : (KernelOwner){0}};
    RootfsReply reply;
    int file;
    return -rootfs_call(fs->channel, &request, &reply, &file);
}

// A marker is an empty plain file: only such a file costs the launcher a request.
static uint32_t record_marker(void *opaque, const GuestFdResource *file, KernelStat *status) {
    const ProxyFs *fs = opaque;
    int fd = darwin_file_owner(file) == opaque ? (int)file->handle : -1;
    struct stat host;
    if (fd < 0 || fstat(fd, &host) || !S_ISREG(host.st_mode) || host.st_size) return 0;
    RootfsReply reply;
    if (call(fs, ROOTFS_RECORD_FD, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, "", 0, 0, &reply, NULL) ||
        !reply.record.has)
        return 0;
    uint32_t type = reply.record.owner.type;
    if (type != KERNEL_S_IFIFO && type != KERNEL_S_IFSOCK) return 0;
    host_stat_to_kernel(&host, status);
    kernel_owner_apply(status, &reply.record.owner);
    return type;
}

static int record_create(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, uint64_t kflags,
                         const KernelOwner *record, KernelOpened *out, int stage) {
    const ProxyFs *fs = opaque;
    if (out) *out = (KernelOpened){0};
    RootfsRequest request = {.query = ROOTFS_CREATE, .nodes = {node_at(fs, dir), {-1, fs->mount}}, .paths = {path, ""},
                             .flags = kflags & ~(uint64_t)KOPEN_CLOEXEC, .mode = mode, .owner = *record,
                             .stage = stage};
    RootfsReply reply;
    int fd;
    int error = -rootfs_call(fs->channel, &request, &reply, &fd);
    if (!error && reply.outcome) error = reply.outcome;
    if (error || fd < 0) {
        if (fd >= 0) close(fd);
        return error;
    }
    if (!out) {
        close(fd);
        return 0;
    }
    return opened_file(fs, fd, kflags, out);
}

const KernelHostfsLower proxy_fs_hostfs = {
    .create = record_create,
    .ops = &proxy_fs_ops,
    .read_record = record_read,
    .write_record = record_write,
    .marker = record_marker,
    .native_fifo = 1,
};

_Static_assert(ROOTFS_PREFIX_MAX == sizeof(((KernelMount *)0)->prefix), "a launcher mount's prefix is a mount table's");

int proxy_fs_open(ProxyFs fs[ROOTFS_MOUNT_MAX], int channel, struct Instance *instance, const KernelBlockHooks *block,
                  const char *root_url, KernelMountPlan *plan, KernelMountPlanDir dirs[ROOTFS_MOUNT_MAX],
                  DarwinBootCode *boot_code) {
    *plan = (KernelMountPlan){.dirs = dirs};
    int direct = getenv("ELFRUN_UNSANDBOXED") != NULL;
    if (direct) umask(0);
    unsigned count = 1;
    for (unsigned mount = 0; mount < count; ++mount) {
        RootfsReply reply = {0};
        int received_fd = -1;
        RootfsRequest request = {.query = ROOTFS_MOUNTS, .nodes = {{-1, 0}, {-1, 0}}, .flags = mount};
        if (rootfs_call(channel, &request, &reply, &received_fd)) return -LINUX_EIO;
        if (mount == 0 && boot_code) *boot_code = reply.mounts.boot_code;
        count = reply.mounts.count;
        if (!count || count > ROOTFS_MOUNT_MAX) {
            if (received_fd >= 0) close(received_fd);
            return -LINUX_EIO;
        }
        unsigned given = reply.mounts.flags;
        // The first mount is the root; an upper layer is the root's, the mount after it.
        int upper = (given & ROOTFS_UPPER) != 0;
        if (reply.mounts.prefix[0] != '/' || !memchr(reply.mounts.prefix, 0, sizeof(reply.mounts.prefix)) ||
            (mount == 0 || upper) != !strcmp(reply.mounts.prefix, "/")) {
            if (received_fd >= 0) close(received_fd);
            return -LINUX_EIO;
        }
        if (upper && (mount != 1 || !(given & ROOTFS_WRITABLE))) {
            if (received_fd >= 0) close(received_fd);
            return -LINUX_EIO;
        }
        fs[mount] = (ProxyFs){.channel = channel, .mount = (int)mount, .flags = given, .pack_fd = -1};
        strcpy(fs[mount].prefix, reply.mounts.prefix);
        if (mount == 0 && (given & ROOTFS_EMPTY)) {
            if (received_fd >= 0) close(received_fd);
            plan->root = (KernelFsLayer){0};
            plan->root_flags = 0;
            plan->root_is_host = 0;
            continue;
        }
        if (given & ROOTFS_PACK) {
            if (given & ROOTFS_PACK_URL) {
                if (received_fd >= 0) close(received_fd);
                if (mount != 0 || !root_url) return -LINUX_EIO;
                SnapshotHttpImageFs *himg = calloc(1, sizeof(*himg));
                if (!himg) return -LINUX_ENOMEM;
                char err[256] = {0};
                int error = snapshot_http_imagefs_open(himg, root_url, err, sizeof(err));
                if (error) {
                    fprintf(stderr, "vmia: %s: %s\n", root_url, err[0] ? err : "cannot open remote rootfs pack");
                    free(himg);
                    return error;
                }
                fs[mount].http_image = himg;
                plan->root = (KernelFsLayer){kernel_indexfs_ops_of(&himg->image.index), &himg->image.index,
                                             kernel_imagefs_root(&himg->image)};
                plan->root_flags = KERNEL_MOUNT_READ_ONLY;
                plan->root_is_host = 0;
                if (given & ROOTFS_WRITABLE) plan->upper = KERNEL_MOUNT_UPPER_TMPFS;
                continue;
            }
            if (mount != 0 || received_fd < 0) {
                if (received_fd >= 0) close(received_fd);
                return -LINUX_EIO;
            }
            struct stat st;
            if (fstat(received_fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
                close(received_fd);
                return -LINUX_EIO;
            }
            size_t pack_size = (size_t)st.st_size;
            void *pack_bytes = mmap(NULL, pack_size, PROT_READ, MAP_PRIVATE, received_fd, 0);
            if (pack_bytes == MAP_FAILED) {
                close(received_fd);
                return -LINUX_EIO;
            }
            if (kernel_imagefs_init(&fs[mount].image, pack_bytes, pack_size)) {
                munmap(pack_bytes, pack_size);
                close(received_fd);
                return -LINUX_EINVAL;
            }
            fs[mount].pack_fd = received_fd;
            fs[mount].pack_bytes = pack_bytes;
            fs[mount].pack_size = pack_size;
            fs[mount].image.pinned = (given & ROOTFS_PINNED) != 0;
            fs[mount].image.host_file = received_fd;
            plan->root = (KernelFsLayer){kernel_indexfs_ops_of(&fs[mount].image.index), &fs[mount].image.index,
                                         kernel_imagefs_root(&fs[mount].image)};
            plan->root_flags = KERNEL_MOUNT_READ_ONLY;
            plan->root_is_host = 0;
            if (given & ROOTFS_WRITABLE) plan->upper = KERNEL_MOUNT_UPPER_TMPFS;
            continue;
        }
        if (received_fd >= 0) close(received_fd);
        unsigned flags = given & ROOTFS_WRITABLE ? 0 : KERNEL_MOUNT_READ_ONLY;
        KernelFsLayer layer;
        if (direct && reply.mounts.host_path[0] &&
            !dir_fs_init(&fs[mount].direct, reply.mounts.host_path, block)) {
            fs[mount].is_direct = 1;
            fs[mount].direct.cache = fs_cache_policy(&fs[mount]);
            KernelFsNode root = dir_fs_root(&fs[mount].direct);
            if (mount == 0 && (flags & KERNEL_MOUNT_READ_ONLY)) {
                KernelStat status;
                if (!dir_fs_ops.stat(&fs[mount].direct, root, "", 0, &status)) {
                    fs[mount].has_root_device = 1;
                    fs[mount].root_device = status.dev;
                }
            }
            kernel_hostfs_init(&fs[mount].host, &dir_fs_hostfs, &fs[mount].direct, root, instance, block);
            fs[mount].direct.hostfs = &fs[mount].host;
            layer = (KernelFsLayer){kernel_hostfs_ops(&fs[mount].host), &fs[mount].host, root};
        } else {
            if (mount == 0 && (flags & KERNEL_MOUNT_READ_ONLY)) {
                KernelStat status;
                if (!fs_stat(&fs[mount], ROOT_NODE, "", 0, &status)) {
                    fs[mount].has_root_device = 1;
                    fs[mount].root_device = status.dev;
                }
            }
            kernel_hostfs_init(&fs[mount].host, &proxy_fs_hostfs, &fs[mount], ROOT_NODE, instance, block);
            layer = (KernelFsLayer){kernel_hostfs_ops(&fs[mount].host), &fs[mount].host, ROOT_NODE};
        }
        if (given & ROOTFS_IMMUTABLE) {
            int error = kernel_indexfs_init_layer(&fs[mount].index, layer);
            if (error) return error;
            layer = (KernelFsLayer){kernel_indexfs_ops_of(&fs[mount].index), &fs[mount].index,
                                    kernel_indexfs_root(&fs[mount].index)};
            flags = KERNEL_MOUNT_READ_ONLY;
        }
        if (mount == 0) {
            plan->root = layer;
            plan->root_flags = flags;
            plan->root_is_host = 1;
        } else if (upper) {
            plan->upper = KERNEL_MOUNT_UPPER_DIR;
            plan->upper_dir = layer;
        } else {
            dirs[plan->dir_count++] = (KernelMountPlanDir){fs[mount].prefix, layer, flags};
        }
    }
    if (plan->root_is_host && plan->upper == KERNEL_MOUNT_UPPER_DIR &&
        !((fs[0].flags | fs[1].flags) & ROOTFS_IMMUTABLE) && !fs[0].is_direct && !fs[1].is_direct) {
        plan->overlay_stat_tree = proxy_overlay_stat_tree;
        plan->overlay_volume_tree = proxy_overlay_volume_tree;
        plan->overlay_stat_crossing = proxy_stat_crossing;
        plan->overlay_open_tree = proxy_overlay_open_tree;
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

int proxy_fs_file_owner(const void *fs, int fd, KernelOwner *owner) {
    RootfsReply reply;
    int error = call(fs, ROOTFS_RECORD_FD, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, "", 0, 0, &reply, NULL);
    if (error) return error;
    if (reply.record.has) *owner = reply.record.owner;
    return reply.record.has;
}

int proxy_fs_file_chown(const ProxyFs *fs, int fd, uint32_t uid, uint32_t gid, uint32_t mode) {
    RootfsRequest request = {.query = ROOTFS_CHOWN_FD, .nodes = {{fd, fs->mount}, {-1, fs->mount}},
                              .paths = {"", ""}, .uid = uid, .gid = gid, .mode = mode};
    RootfsReply reply;
    int unused;
    return -rootfs_call(fs->channel, &request, &reply, &unused);
}

int proxy_fs_file_utimens(const ProxyFs *fs, int fd, const KernelTimespec times[2]) {
    RootfsRequest request = {.query = ROOTFS_TIMES_FD, .nodes = {{fd, fs->mount}, {-1, fs->mount}},
                             .paths = {"", ""}, .times = {times[0], times[1]}};
    RootfsReply reply;
    int unused;
    return -rootfs_call(fs->channel, &request, &reply, &unused);
}

int64_t proxy_fs_file_xattr(const ProxyFs *fs, int fd, KernelXattrOperation op, const char *name, void *out,
                            size_t size, unsigned flags) {
    return proxy_xattr(fs, ROOTFS_XATTR_FD, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, "", 0, op, name,
                       out, size, flags);
}

int64_t proxy_fs_file_getxattr(const ProxyFs *fs, int fd, const char *name, void *out, size_t capacity) {
    RootfsReply reply;
    int value;
    int error = call(fs, ROOTFS_GETXATTR_FD, (KernelFsNode){.handle = (uintptr_t)(intptr_t)fd}, name,
                     capacity, 0, &reply, &value);
    if (error) return error;
    if (value < 0 && reply.outcome > 0) {
        size_t n = (size_t)reply.outcome;
        if (n > capacity || n > sizeof(reply.records)) return -LINUX_EIO;
        memcpy(out, reply.records, n);
        return (int64_t)n;
    }
    if (!capacity || !reply.xattr_size) {
        if (value >= 0) close(value);
        return (int64_t)reply.xattr_size;
    }
    if (value < 0) return -LINUX_EIO;
    if (reply.xattr_size > capacity) {
        close(value);
        return -LINUX_EIO;
    }
    int ok = !rootfs_read_payload(value, out, (size_t)reply.xattr_size);
    close(value);
    return ok ? (int64_t)reply.xattr_size : -LINUX_EIO;
}

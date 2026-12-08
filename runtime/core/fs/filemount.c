// One file mounted at a path (filemount.h).

#include "filemount.h"
#include "../linux_errno.h"

#include <string.h>

static int fm_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode, const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // a file system that keeps no owners of its own
    (void)dir, (void)mode;
    const KernelFileMount *mount = fs;
    *out = (KernelOpened){0};
    if (*path) return -LINUX_ENOTDIR;
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
    return mount->open(mount->source, kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL), &out->resource);
}

// What a question about the file itself is answered from: a fresh open file of it.
static int with_file(const KernelFileMount *mount, const char *path, GuestFdResource *file) {
    if (*path) return -LINUX_ENOTDIR;
    return mount->open(mount->source, KOPEN_RDONLY, file);
}

static int fm_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)dir, (void)nofollow;
    GuestFdResource file;
    int error = with_file(fs, path, &file);
    if (error) return error;
    error = file.ops && file.ops->stat ? file.ops->stat(file.metadata, out) : -LINUX_EIO;
    guest_resource_close(file);
    return error;
}

static int fm_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)dir;
    GuestFdResource file;
    int error = with_file(fs, path, &file);
    if (error) return error;
    error = file.ops && file.ops->statfs ? file.ops->statfs(file.metadata, out) : -LINUX_ENOSYS;
    guest_resource_close(file);
    return error;
}

static int fm_describe(void *fs, KernelFsNode node, char *out, size_t cap) {
    (void)fs, (void)node;
    if (cap < 2) return -LINUX_ENAMETOOLONG;
    strcpy(out, "/");
    return 0;
}

static int fm_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    (void)fs, (void)file, (void)out;
    return -LINUX_ENOTDIR;
}

static int fm_snapshot(void *fs, KernelFsSnapshot *out) {
    const KernelFileMount *mount = fs;
    return mount->snapshot ? mount->snapshot(mount->source, out) : -LINUX_ENOTSUP;
}

const KernelFsOps kernel_filemount_ops = {
    .concurrent = 1,
    .open = fm_open,
    .stat = fm_stat,
    .statfs = fm_statfs,
    .describe = fm_describe,
    .node_of = fm_node_of,
    .snapshot = fm_snapshot,
};

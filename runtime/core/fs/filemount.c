// One file mounted at a path (filemount.h).

#include "filemount.h"
#include "kernfs.h"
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
    int error = mount->open(mount->source, kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL), &out->resource);
    // A file the mount generates is its (kernel_blob_claim), so that it travels between processes
    // as a file of /proc or /sys does: SCM_RIGHTS passes any open file on Linux.
    if (!error) kernel_blob_claim(&out->resource, &kernel_filemount_ops, fs, NULL);
    return error;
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

// A file the mount made (fm_owns) is the mount's root, its one file: /proc/PID/fd names it by the
// mount's path (/etc/hosts), as Linux names the file a bind mount of one file shows.
static int fm_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    if (!kernel_generated_owns(&kernel_filemount_ops, fs, file)) return -LINUX_ENOENT;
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

static int fm_owns(void *fs, const GuestFdResource *file) {
    return kernel_generated_owns(&kernel_filemount_ops, fs, file);
}

// The generated file of shared description `id` (KernelFsOps.adopt_description): the text is the
// description's; what file system it is, a fresh open's.
static int fm_adopt_description(void *fs, struct Instance *instance, KernelObjectId id, uint64_t identity,
                                GuestFdResource *out) {
    GuestFdResource model;
    int error = with_file(fs, "", &model);
    if (error) return error;
    int64_t fs_magic = 0;
    int generated = kernel_blob_claim(&model, &kernel_filemount_ops, fs, &fs_magic);
    guest_resource_close(model);
    if (!generated) return -LINUX_ESTALE;
    return kernel_generated_adopt(&kernel_filemount_ops, fs, instance, id, identity, fs_magic, out);
}

const KernelFsOps kernel_filemount_ops = {
    .concurrent = 1,
    .open = fm_open,
    .stat = fm_stat,
    .statfs = fm_statfs,
    .describe = fm_describe,
    .describe_file = fm_describe_file,
    .node_of = fm_node_of,
    .snapshot = fm_snapshot,
    .owns = fm_owns,
    .adopt_description = fm_adopt_description,
};

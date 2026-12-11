#ifndef ELF_RUNTIME_CORE_FS_FUSE_FUSEFS_H
#define ELF_RUNTIME_CORE_FS_FUSE_FUSEFS_H

// A FUSE mount, as one more KernelFsOps (refactor/12-fuse.md, sections 3 and 6): every operation
// is a request to the daemon over the mount's connection (core/fs/fuse/conn.h). The mount itself
// is a record of the instance's mount namespace (core/fs/mount_space.h) whose key is the
// connection's channel; each process builds its own file system object from it, with its own
// caches, and the open files live in the instance (KernelFuseShared) so that fork shares them.

#include "core/fs/mount_space.h"

#include <stdint.h>

// What mount(2)'s options say, kept in KernelMountRecord.options.
typedef struct {
    uint32_t rootmode;
    uint32_t user_id, group_id;
    uint32_t max_read;  // 0: as INIT agrees
    uint32_t blksize;   // 0: 4096
    uint32_t default_permissions; // the kernel checks modes itself and never sends ACCESS
    uint32_t allow_other;         // others than user_id may use the mount
    uint32_t reserved;
    char subtype[32];   // "fuse.SUBTYPE", for /proc/mounts
} KernelFuseMountOptions;

_Static_assert(sizeof(KernelFuseMountOptions) <= KERNEL_MOUNT_OPTIONS, "fits KernelMountRecord.options");

// Parses mount(2)'s data for "fuse": fd=, rootmode=, user_id= and group_id= are required (EINVAL
// without them), default_permissions, allow_other, max_read= and blksize= are optional, and any
// other option is EINVAL, as Linux.
int kernel_fuse_mount_options(const char *data, KernelFuseMountOptions *out, int *fd);

extern const KernelFsType kernel_fuse_fs_type;
extern const KernelFsType kernel_fuse_bind_type;
int kernel_fuse_bind_record(const KernelMount *source, KernelMountRecord *record);

#endif

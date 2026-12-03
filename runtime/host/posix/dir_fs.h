#ifndef ELF_RUNTIME_HOST_POSIX_DIR_FS_H
#define ELF_RUNTIME_HOST_POSIX_DIR_FS_H

// A directory of a POSIX host as a guest file system (KernelFsOps, core/fs.h): the root file
// system of a guest, or a host directory mounted into it.
//
// The guest cannot leave the directory. Paths are walked one component at a time from directory
// descriptors, symbolic links are read and expanded here, an absolute link target starts again
// at the root, and ".." goes back down the walk instead of asking the host, so it stops at the
// root. A directory that is the host's own root needs none of this, and gives whole paths to the
// host. A directory node is a host directory descriptor; the root's belongs to the DirFs.
//
// Files opened here are host files (host_file.h) owned by the DirFs. The host process's umask
// must be 0: core/ applies the guest's.
//
// An absolute link target is resolved inside this file system, not through the guest's mount
// table (refactor/90-known-defects.md).

#include "../../core/fs.h"
#include "../../core/waiter.h"

#include <sys/types.h>

typedef struct {
    int root;            // host descriptor of the directory
    int confined;        // 0 when the directory is the host's root
    dev_t root_dev;
    ino_t root_ino;
    char host_path[KERNEL_PATH_MAX]; // where the directory is on the host, for describe
    const KernelBlockHooks *block;
} DirFs;

extern const KernelFsOps dir_fs_ops;

// Opens host directory `host_path`. Returns 0 or a negative Linux errno.
int dir_fs_init(DirFs *fs, const char *host_path, const KernelBlockHooks *block);
void dir_fs_destroy(DirFs *fs);
KernelFsNode dir_fs_root(const DirFs *fs);

// The path inside `fs` of an open host file of it, for readlink("/proc/self/fd/N"). Returns 0, or
// a negative errno when `file` is not one or has no path.
int dir_fs_describe_file(const DirFs *fs, const GuestFdResource *file, char *out, size_t cap);

#endif

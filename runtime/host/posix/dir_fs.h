#ifndef ELF_RUNTIME_HOST_POSIX_DIR_FS_H
#define ELF_RUNTIME_HOST_POSIX_DIR_FS_H

// A directory of a POSIX host as a guest file system (KernelFsOps, core/fs/fs.h): the root file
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
// core/ follows the links of the paths it resolves, through the guest's mount table (core/fs/fs.h);
// this walk is what keeps a path inside the directory whatever the host changes under it.

#include "../../core/dcache.h"
#include "../../core/fd/files.h"
#include "../../core/event/waiter.h"

#include <sys/types.h>

typedef struct {
    int root;            // host descriptor of the directory
    int confined;        // 0 when the directory is the host's root
    dev_t root_dev;
    ino_t root_ino;
    char host_path[KERNEL_PATH_MAX]; // where the directory is on the host, for describe
    const KernelBlockHooks *block;
    // What the directory entry cache keeps of its names (KernelFsCachePolicy, core/dcache.h):
    // KERNEL_FS_CACHE_REVALIDATE unless the worker says the instance owns the directory, and
    // nothing outside it changes it (KERNEL_FS_CACHE_TRUST).
    int cache;
} DirFs;

extern const KernelFsOps dir_fs_ops;

// Opens host directory `host_path`. Returns 0 or a negative Linux errno.
int dir_fs_init(DirFs *fs, const char *host_path, const KernelBlockHooks *block);
void dir_fs_destroy(DirFs *fs);
KernelFsNode dir_fs_root(const DirFs *fs);

#endif

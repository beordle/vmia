#ifndef ELF_RUNTIME_CORE_FS_FILEMOUNT_H
#define ELF_RUNTIME_CORE_FS_FILEMOUNT_H

// One file mounted at a path, as a Linux bind mount of a file puts it there: the mount's root is
// the file. A host uses it for the files it was handed rather than given a directory of, such as
// a sandboxed worker's program interpreter.
//
// Each open opens the file anew through the host (`open`), so every open has an open file
// description of its own. Below the file there is nothing: any longer path is ENOTDIR. A file the
// mount's `open` generates (kernel_blob_open, core/fs/kernfs.h: /etc/hosts and the other identity
// files, the GPU's manifests) is the mount's: its description travels to another process
// (SCM_RIGHTS, exec) as a generated file of /proc does (KernelFsOps.owns, .adopt_description).

#include "core/fs/fs.h"

typedef struct {
    // A new open file of the file, with open flags `kflags` (KOPEN_*). 0 or a negative Linux errno.
    int (*open)(void *source, uint64_t kflags, GuestFdResource *out);
    // Snapshots: what the file is (KernelFsOps.snapshot). NULL: no snapshot of a process that
    // mounts it.
    int (*snapshot)(void *source, KernelFsSnapshot *out);
    void *source;
} KernelFileMount;

extern const KernelFsOps kernel_filemount_ops;

#endif

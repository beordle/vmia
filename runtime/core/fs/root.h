#ifndef ELF_RUNTIME_CORE_FS_ROOT_H
#define ELF_RUNTIME_CORE_FS_ROOT_H

// The guest's root file system, put together the same way on every host (refactor/31-cli.md,
// "根"; refactor/03-files.md) from what the host opened of it. The host opens; this decides what
// is mounted at "/" and how the layers stack:
//
//   a host directory (--root DIR)   the directory as it is, read-only with :ro; with an upper
//                                   layer (--upper), an overlay of that layer on the directory,
//                                   which is then never written
//   a rootfs pack (--root FILE)     the pack (core/fs/imagefs.h), which is never written: an
//                                   overlay of the upper layer on it, or of a tmpfs that keeps the
//                                   changes in memory for the instance's life; with :ro and no
//                                   upper layer, the pack alone
//   nothing (scratch, a restore     an empty tmpfs
//   that names no root)
//
// A tmpfs here is the instance's tmpfs named "/" (kernel_tmpfs_attach), which every process of the
// instance sees, and which a snapshot keeps and a restore fills (core/snapshot/snapshot.h).

#include "fs.h"
#include "imagefs.h"
#include "overlayfs.h"
#include "tmpfs.h"
#include "core/fd/files.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct Instance;

typedef enum {
    KERNEL_ROOT_EMPTY,
    KERNEL_ROOT_DIRECTORY,
    KERNEL_ROOT_PACK,
} KernelRootKind;

// What the host opened of the root.
typedef struct {
    KernelRootKind kind;
    // KERNEL_ROOT_DIRECTORY: the directory as the guest sees it (core/fs/hostfs.h, or its index for
    // an immutable one, core/fs/indexfs.h), and whether it is read-only (:ro, :immutable).
    KernelFsLayer directory;
    bool directory_read_only;
    // KERNEL_ROOT_PACK: the pack's bytes, mapped while the root is mounted, and the host's handle
    // of the file (KernelImageFs.host_file), or -1.
    const void *pack;
    size_t pack_size;
    int64_t pack_file;
    bool pack_alone; // :ro without an upper layer: the pack is the root
    // The upper layer (--upper): a host directory, which takes what the guest changes; NULL for none.
    const KernelFsLayer *upper;
} KernelRootSource;

typedef struct {
    KernelRootKind kind;
    KernelImageFs image;
    KernelTmpFs memory; // the empty root, or a pack's changes; `memory_used` says which
    bool memory_used;
    KernelOverlayFs overlay;
    bool overlay_used;
} KernelRoot;

// Mounts the root `source` describes at "/" of `files`, with `root` holding what it is made of.
// A tmpfs is this process's own until kernel_root_join. Returns the mount, or NULL with *error a
// negative Linux errno: -LINUX_ENOEXEC or -LINUX_EINVAL for a pack that is not one.
KernelMount *kernel_root_mount(KernelRoot *root, const KernelRootSource *source, KernelFiles *files, int *error);
// Makes a tmpfs of the root the instance's (above). 0 or a negative Linux errno.
int kernel_root_join(KernelRoot *root, struct Instance *instance);
// The kernel's file systems (core/fs/builtin.h) the root leaves to them: a tmpfs on /tmp, but where a
// host directory is the root, which has a /tmp of its own.
unsigned kernel_root_builtins(KernelRootKind kind);

#endif

#ifndef ELF_RUNTIME_CORE_OVERLAYFS_H
#define ELF_RUNTIME_CORE_OVERLAYFS_H

// overlayfs: file systems stacked into one, as Linux's overlay file system stacks them
// (Documentation/filesystems/overlayfs.rst), as a KernelFsOps (core/fs.h).
//
// The layers are any file systems: one writable upper layer, tmpfs or a host directory, and one
// or more lower layers that are only read, such as a rootfs image (core/fs/imagefs.h). Every layer
// holds the overlay's tree at its own root: the overlay's "a/b" is "a/b" in each of them.
//
// ---- What the guest sees ----------------------------------------------------------------------
//
// A name is the topmost layer's that has it. A directory that several layers have merges them:
// it lists the names of all of them, the upper ones first, each once. Changing a file of a lower
// layer copies it up first: its data, mode and times go to the upper layer, with the directories
// above it, and the change is made there. Copy-up happens for open of a regular file with write
// access or O_TRUNC (which skips the data), truncate, chmod, utimens, link and rename; it writes
// the whole file at once, under a hidden name, and renames it into place, so no one sees half a
// copy. Devices and FIFOs open in their layer for writing too. Removing a name a lower
// layer has leaves a whiteout in the upper layer, which hides the name below; a directory made
// where a whiteout was is opaque: it hides what the lower layers have under its name.
//
// Renaming a directory that a lower layer has is EXDEV, as on Linux without redirect_dir, and so
// is exchanging one; programs such as mv then copy it. Hard links to lower files copy them up
// first, so links made before are not shared. Opening a lower file for writing asks its own
// permission, but ownership is not copied (the runtime has no chown): a copied-up file or directory
// belongs to the guest's user, and later calls ask the copy's permission. statfs is the upper
// layer's.
//
// Inode numbers: a directory has the overlay's device and the inode number of the bottom layer it
// merges, so it keeps both when it is copied up. Any other file has its
// layer's device and inode number, which fstat of an open file agrees with; they change when the
// file is copied up.
//
// An open file is the layer's own open file (a directory is the overlay's, for its merged
// listing), which a copy-up does not move: a file opened for reading before another open copies
// it up keeps reading the lower layer's data, as Linux before 4.19 did.
//
// ---- How layers hold it -----------------------------------------------------------------------
//
// Whiteouts and opaque directories are files with reserved names, which any file system can hold
// (the format of OCI image layers): ".wh.NAME" in a directory hides NAME of the layers below, and
// ".wh..wh..opq" makes its directory opaque. A character device 0:0 named NAME is a whiteout too,
// as Linux's overlayfs writes it. Names starting with ".wh." are not shown, and cannot be made
// (EINVAL). Lower layers may hold whiteouts of their own, for the layers under them. A copy in
// progress is named ".wh..wh..copy.N", which hides nothing; several processes may share an upper
// layer (a host directory).
//
// ---- Walking and caching ------------------------------------------------------------------------
//
// Every layer must have a lookup (KernelFsOps.lookup): the overlay is walked node by node, as Linux's
// ovl_lookup. A directory node holds the directory's node in each layer it merges; looking a name up
// asks each of those layers once, top down, and stops at a file, a whiteout or an opaque directory.
// A layer that lacks the name is asked for its whiteout only when a layer below has the name, and a
// directory found above a lower layer is asked whether it is opaque: a name only a lower layer has,
// in a directory the upper layer has too, costs the upper layer two lookups.
//
// What the directory entry cache keeps of it (KernelFsOps.cache_policy, core/dcache.h) is what every
// layer allows: an image (IMMUTABLE) under a tmpfs or a host directory the instance owns (TRUST) is
// TRUST; a layer that someone outside may change (REVALIDATE) makes it REVALIDATE, and the overlay
// then looks the name up again to revalidate it; a layer whose names are not kept makes it NONE.
// Changes made through the overlay are reported as any file system's are (kernel_path_changed),
// and what the overlay changes beyond the name a call gives is reported by the overlay: a copy-up
// of a file (its name), a copy-up of a directory and a directory renamed (the directory: its nodes
// are no longer what they were, kernel_files_node_changed), and a whiteout taken away for a new
// name. A node held outside the cache (a working directory, an open directory, a walk in progress)
// checks itself again when such a change came since it last did: a node without an upper layer
// looks for one, a node with one asks the upper layer where the directory is now.
//
// Every call is serialized by the caller (core/'s file system calls hold the process's FD lock,
// core/kernel_lock.h); the overlay keeps no lock of its own across the layers' calls, as a layer
// that blocks drops that lock. Nodes, which the cache shares between threads, change only by
// atomic steps.

#include "../fs.h"

typedef struct {
    const KernelFsOps *ops;
    void *fs;
    KernelFsNode root;
} KernelFsLayer;

enum { KERNEL_OVERLAY_LAYERS_MAX = 8 }; // the upper layer and the lower ones

typedef struct OverlayNode OverlayNode; // a directory: its node in each layer (overlayfs.c)

typedef struct {
    KernelFsLayer layers[KERNEL_OVERLAY_LAYERS_MAX]; // [0] is the upper layer, then the lower ones, top first
    unsigned count;
    uint32_t device;    // st_dev of directories (an anonymous device: major 0, this minor)
    uint64_t copies;    // copy-ups so far, which name their hidden files
    OverlayNode *root_node; // the root directory's, which handle 0 names
} KernelOverlayFs;

extern const KernelFsOps kernel_overlayfs_ops;

// Stacks `upper`, which must be writable, on `lowers` (top first). Returns 0, or -LINUX_EINVAL
// for no lower layer or more than KERNEL_OVERLAY_LAYERS_MAX layers. The layers must outlive it.
int kernel_overlayfs_init(KernelOverlayFs *fs, KernelFsLayer upper, const KernelFsLayer *lowers, unsigned lower_count);

// The root directory, for kernel_files_mount.
KernelFsNode kernel_overlayfs_root(const KernelOverlayFs *fs);

#endif

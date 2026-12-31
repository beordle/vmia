#ifndef ELF_RUNTIME_CORE_OVERLAYFS_H
#define ELF_RUNTIME_CORE_OVERLAYFS_H

// overlayfs: file systems stacked into one, as Linux's overlay file system stacks them
// (Documentation/filesystems/overlayfs.rst), as a KernelFsOps (core/fs/fs.h).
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
// layer has leaves a whiteout in the upper layer, which hides the name below from then on: a file
// or directory made there again is the upper layer's alone.
//
// Renaming a directory that a lower layer has is EXDEV, as on Linux without redirect_dir, and so
// is exchanging one; programs such as mv then copy it. Hard links to lower files copy them up
// first, so links made before are not shared. Opening a lower file for writing asks its own
// permission. A copy keeps the owner, group and mode (copy_attributes; on an upper layer that
// keeps no owner records, the standard user's), so later calls ask the same permission. statfs is
// the upper layer's.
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
// (the format of OCI image layers): ".wh.NAME" in a directory hides NAME of the layers below,
// whether or not its own layer has NAME, and ".wh..wh..opq" makes its directory opaque.
// Every call has one step in the upper layer that decides (refactor/63-overlay-objects.md, section
// 4): a name is whited out while it is still there, and a whiteout is never taken away for a new
// name, so a process that ends in the middle of a call never leaves a removed file back.
// A character device 0:0 named NAME is a whiteout too,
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
// A layer is asked for its whiteout only when a layer below has the name, and a directory found
// above a lower layer is asked whether it is opaque: a name only a lower layer has, in a directory
// the upper layer has too, costs the upper layer two lookups, and a directory both have three.
//
// What the directory entry cache keeps of it (KernelFsOps.cache_policy, core/fs/dcache.h) is what every
// layer allows: an image (IMMUTABLE) under a tmpfs or a host directory the instance owns (TRUST) is
// TRUST; a layer that someone outside may change (REVALIDATE) makes it REVALIDATE, and the overlay
// then looks the name up again to revalidate it; a layer whose names are not kept makes it NONE.
// Changes made through the overlay are reported as any file system's are (kernel_path_changed),
// and what the overlay changes beyond the name a call gives is reported by the overlay: a copy-up
// of a file (its name), a copy-up of a directory and a directory renamed (the directory: its nodes
// are no longer what they were, kernel_files_node_changed). A node held outside the cache (a working directory, an open directory, a walk in progress)
// checks itself again when such a change came since it last did: a node without an upper layer
// looks for one, a node with one asks the upper layer where the directory is now.
//
// ---- Threads ------------------------------------------------------------------------------------
//
// The threads of a process use an overlay at once (KernelFsOps.concurrent): the path calls, opening
// and creating included, run beside each other under the process's tables held for reading
// (core/event/kernel_lock.h); the other calls that change names hold them alone. Every layer must
// allow the same (KernelFsOps.concurrent; kernel_overlayfs_init refuses one that does not).
//
// What the overlay shares between threads changes by atomic steps: a node's merged layers, path and
// generation (installed once or swapped whole), the root's layers when they are first found, and the
// count that names copies. A call that changes a name locks the name's directory, for the whole
// instance (core/fs/dir_lock.h; refactor/63-overlay-objects.md, section 5.5), from when it makes sure
// what the name is until the upper layer has the change. No layer's call that may sleep, and no copy
// of a file's data, is made under a lock: a copy is made under a hidden name first, and thrown away
// when the name is no longer the file it was made of.
//
// Another instance over the same upper directory shares no lock. There, as before, a copy never
// replaces what is there (the second copy-up of a file gives way to the first), a directory copied
// up that is there already is the one wanted, and the upper layer's own rmdir decides whether a
// directory was still empty.

#include "core/fd/files.h"

enum { KERNEL_OVERLAY_LAYERS_MAX = 8 }; // the upper layer and the lower ones

typedef struct OverlayNode OverlayNode; // a directory: its node in each layer (overlayfs.c)

typedef struct {
    KernelFsLayer layers[KERNEL_OVERLAY_LAYERS_MAX]; // [0] is the upper layer, then the lower ones, top first
    unsigned count;
    uint32_t device;    // st_dev of directories (an anonymous device: major 0, this minor)
    _Atomic uint64_t copies; // copy-ups so far, which name their hidden files
    OverlayNode *root_node; // the root directory's, which handle 0 names
    // The locks of its directories (core/fs/dir_lock.h): NULL for the instance's, which every overlay
    // of the instance's processes over one upper layer must share. (Tests: another instance's.)
    struct KernelDirLocks *locks;
} KernelOverlayFs;

extern const KernelFsOps kernel_overlayfs_ops;

// Read a relative path locally on the server holding two directory layers.
// No host link following, dot components or cross-request node cache. Private ancestors
// require KERNEL_TREE_SEARCH_ALL. KERNEL_TREE_NOFOLLOW requests the link's own
// status or a normal walk for open. KERNEL_TREE_READLINK returns
// KERNEL_FS_RAW_LINK and the original target in redirect. Both apply only to the last component.
// With lower_dir, transfer a lower-only directory or the retained lower
// parent of a regular file, plus the original status of the final entry.
// A file directly under the root has no owned parent and falls back.
// With redirect (KERNEL_PATH_MAX bytes), return KERNEL_FS_LINK and the
// absolute guest path after expanding one link, including the unwalked suffix.
// Otherwise 0, -LINUX_ENOENT for a known miss, or KERNEL_FS_WALK for normal resolution.
int kernel_overlayfs_stat_tree(KernelFsLayer upper, KernelFsLayer lower, uint32_t device,
                               const char *path, unsigned flags, KernelStat *out, KernelFsNode *lower_dir,
                               char *redirect);

// Like stat_tree with open_dir, but may also transfer an upper-only directory or upper parent
// of a regular file (writing 0 for upper or 1 for lower into *out_layer).
int kernel_overlayfs_open_tree_probe(KernelFsLayer upper, KernelFsLayer lower, uint32_t device,
                                     const char *path, unsigned flags, KernelStat *out,
                                     KernelFsNode *open_dir, unsigned *out_layer, char *redirect);

// Like stat_tree for a directory. Inspect every component and return the
// top of the final run of equal backing devices, excluding the mount root.
// No symlink following and no cached result across requests.
int kernel_overlayfs_volume_tree(KernelFsLayer upper, KernelFsLayer lower, const char *path,
                                 unsigned flags, uint64_t *device, size_t *prefix);

// Consume the node from the tree lookup, even on failure.
int kernel_overlayfs_open_lower(KernelOverlayFs *fs, const char *path, uint64_t generation, KernelFsNode node,
                                const KernelStat *status, uint64_t kflags, KernelOpened *out);
int kernel_overlayfs_open_layer(KernelOverlayFs *fs, unsigned layer, const char *path, uint64_t generation,
                                KernelFsNode node, const KernelStat *status, uint64_t kflags, KernelOpened *out);

// The caller has already established existence with a fresh stat in
// this syscall. The volume counters still come from the upper layer.
int kernel_overlayfs_statfs_known(const KernelOverlayFs *fs, KernelStatfs *out);

// The volume backing the root after the first successful lookup, or zero.
uint64_t kernel_overlayfs_root_device(const KernelOverlayFs *fs);

// Whether `file` is an open directory of an overlay, and where its bottom layer has it (st_dev, st_ino),
// which never changes.
int kernel_overlayfs_directory_backing(const GuestFdResource *file, uint64_t *dev, uint64_t *ino);
// Whether directory `node` of overlay `fs` (a KernelFsOps instance) merges a lower layer's, and so
// keeps its path for as long as it is there: such a directory cannot be renamed (EXDEV, as above).
// A bind mount of it may be recorded by that path (core/fs/mount_space.h, kernel_mount_bind_record).
int kernel_overlayfs_directory_fixed(void *fs, KernelFsNode node);

// For the restore of a snapshot whose record of an open merged directory has a position of the
// form before positions were names' cookies (its FILE record's version 0, refactor/11-snapshot.md):
// 0 ".", 1 "..", 2 + i the i-th of the merged names in the order of the names. The position in
// `file`, such a directory as it is now, from which the names after that one come, and no other:
// -LINUX_ERANGE where there is none (the names before it and those after it interleave by cookie);
// -LINUX_ENOTDIR for a file that is not such a directory.
int64_t kernel_overlayfs_position_of_entry(const GuestFdResource *file, int64_t entry);

// As getdents, with the original volume inode numbers for merged directories.
// The caller holds the file position lock and has checked for getdents.
int64_t kernel_overlayfs_volume_dirents(const GuestFdResource *file, void *buffer, size_t capacity);

// Stacks `upper`, which must be writable, on `lowers` (top first). Returns 0, or -LINUX_EINVAL
// for no lower layer, more than KERNEL_OVERLAY_LAYERS_MAX layers, or a layer without lookup, stat or
// open or that is not KernelFsOps.concurrent. The layers must outlive it.
int kernel_overlayfs_init(KernelOverlayFs *fs, KernelFsLayer upper, const KernelFsLayer *lowers, unsigned lower_count);
// Lets go of what kernel_overlayfs_init made and what the overlay has looked up since; not of its
// layers, which belong to whoever gave them. Nothing may use the overlay any more: no mount, open
// file or working directory of it. The directory entry cache forgets its names.
void kernel_overlayfs_destroy(KernelOverlayFs *fs);

// The root directory, for kernel_files_mount.
KernelFsNode kernel_overlayfs_root(const KernelOverlayFs *fs);

#endif

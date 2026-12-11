#ifndef ELF_RUNTIME_CORE_INDEXFS_H
#define ELF_RUNTIME_CORE_INDEXFS_H

// indexfs: an immutable layer whose names, stats and symbolic link targets core/ keeps, as a
// KernelFsOps (core/fs/fs.h; refactor/18-path-resolution.md, section 9).
//
// An immutable layer is one that nothing changes while the instance that mounts it runs, the
// instance included: a rootfs pack (core/fs/imagefs.h), or a host directory the worker is told is
// immutable (`--root DIR:immutable` or `-v HOST:GUEST:immutable` on Linux, `--mount /GUEST=DIR:immutable` on Windows, the
// launcher's immutable root on macOS). Its metadata never has to be asked again, so this file
// system answers every call about names from memory: lookup, stat, readlink, access (by the mode
// stat gives), opening a name that does not exist, and opening and listing a directory make no
// call of the layer once the directory was looked into. Only opening a file that is not a
// directory asks the layer: its data, which a host may need a descriptor of (the Linux worker maps
// host files).
//
// The index is filled one directory at a time, the first time anything looks into it: the layer
// lists the directory, gives the stat of each entry and the target of each symbolic link, and the
// index keeps all of it. Nothing is read ahead of use, so mounting costs nothing and a process
// pays for the directories it touches, each once. A filled directory is never changed: readers
// need no lock, and two threads that fill the same directory at once both build it and the first
// to publish wins (the other frees its copy). The index belongs to the host process: a host fork
// copies it, a Windows fork child and a restored process start empty.
//
// Threads. The index's own state is only those published blocks and the counters below (atomic),
// so the threads of a process may use it at once (KernelFsOps.concurrent) as far as its source
// allows: the source is asked beside itself, to fill a directory, to open a file or for statfs.
// An index of a source that does not allow that (KernelIndexSource.concurrent; a layer's
// KernelFsOps.concurrent) is mounted with kernel_indexfs_serial_ops, its calls then run holding
// the process's tables alone, and so do the calls on its open directories (which fill them).
// kernel_indexfs_ops_of says which.
//
// The contract is the caller's: nothing may change the layer while it is mounted. The file system
// cannot see a change (there is no watching: no inotify, fanotify or the like), and where it does
// see one, at open, it refuses: a file whose device, inode, size, change or modification time is
// no longer what the index says fails to open with ESTALE, once reported on the host's stderr.
// Everything else the index answers stays as it was when its directory was filled.
//
// Writing is refused: opening a regular file for writing, O_TRUNC or creating is EROFS, and the
// calls that change names have no slot (a mount of it is read-only; an overlay changes only its
// upper layer).

#include "core/fd/files.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct KernelIndexFill KernelIndexFill; // a directory being filled (kernel_index_add)

// Where the index gets what it keeps. `path` is relative to the layer's root, "" for the root,
// "a/b" below it; `cookie` is what the source gave kernel_index_add for that entry (0 for the root).
typedef struct {
    // The root directory's stat.
    int (*root)(void *source, KernelStat *out);
    // Every entry of directory `path`, "." and ".." left out: kernel_index_add once for each.
    int (*fill)(void *source, const char *path, uint64_t cookie, KernelIndexFill *fill);
    // Opens entry `path`, which the index says is not a directory and has stat `status`, for its
    // data, with `kflags` (KOPEN_NOFOLLOW is among them unless it is a link opened with O_PATH).
    int (*open)(void *source, const char *path, uint64_t cookie, const KernelStat *status, uint64_t kflags,
                KernelOpened *out);
    int (*statfs)(void *source, KernelStatfs *out);
    // KernelFsOps.describe_file for a file `open` made. NULL: none of them can be described.
    int (*describe_file)(void *source, const GuestFdResource *file, char *out, size_t cap);
    // KernelFsOps.snapshot: what the layer is.
    int (*snapshot)(void *source, KernelFsSnapshot *out);
    // Optional: reads a symlink's target on demand when fill() passed target=NULL for MODE_LINK.
    int64_t (*readlink)(void *source, uint64_t cookie, char *out, size_t cap);
    // Nonzero: threads may ask all of the above at once (see "Threads").
    uint8_t concurrent;
} KernelIndexSource;

// One entry of the directory being filled: its name (one component), its stat and, for a symbolic
// link, its target (`target_length` bytes). `cookie` is the source's, given back to it with the
// entry. Returns 0, -LINUX_ENOMEM, or -LINUX_EINVAL for a name that is not one component.
int kernel_index_add(KernelIndexFill *fill, const char *name, const KernelStat *status, const char *target,
                     size_t target_length, uint64_t cookie);

typedef struct IndexDir IndexDir;

typedef struct {
    const KernelIndexSource *source;
    void *object;       // the source's own
    KernelFsLayer layer; // kernel_indexfs_init_layer's
    IndexDir *root;
    // What the index holds so far: directories filled, their entries, and the bytes they take.
    _Atomic uint64_t directories, entries, bytes;
    int concurrent; // its source allows threads at once (see "Threads")
} KernelIndexFs;

// The operations of an index (`fs` of KernelFsOps is a KernelIndexFs): kernel_indexfs_ops is
// KernelFsOps.concurrent, kernel_indexfs_serial_ops is the same without it.
extern const KernelFsOps kernel_indexfs_ops, kernel_indexfs_serial_ops;
// Which of them `fs` is mounted or stacked with: the concurrent ones when its source allows it.
const KernelFsOps *kernel_indexfs_ops_of(const KernelIndexFs *fs);

// An index over `source`. Asks the source for the root's stat, nothing else. Returns 0 or a
// negative errno.
int kernel_indexfs_init(KernelIndexFs *fs, const KernelIndexSource *source, void *object);
// An index over `layer`, any file system with open, getdents of its directories, stat or lookup,
// and readlink: a host directory. The layer's own cache policy no longer matters; it must outlive
// the index.
int kernel_indexfs_init_layer(KernelIndexFs *fs, KernelFsLayer layer);
void kernel_indexfs_destroy(KernelIndexFs *fs);

// The root directory, for kernel_files_mount or as an overlay's layer.
KernelFsNode kernel_indexfs_root(const KernelIndexFs *fs);

#endif

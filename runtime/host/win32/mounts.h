#ifndef ELF_RUNTIME_WINDOWS_MOUNTS_H
#define ELF_RUNTIME_WINDOWS_MOUNTS_H

// What a Windows worker mounts on core's mount table (core/fs.h), whatever its guest
// architecture: the read-only rootfs pack at "/" (core/fs/imagefs.h), or with rootfs_writable an
// overlay of a tmpfs on the pack (core/fs/overlayfs.h), or with rootfs_upper an overlay of that
// host directory on the pack, which keeps the changes and can be snapshotted as the Linux worker's
// ELFRUN_ROOT_UPPER overlay can, or an empty tmpfs without a pack, with
// the default /etc files below it; the kernel's file systems (core/fs/builtin.h), with a tmpfs at /tmp;
// the host directory the launcher opened (host/win32/dir_fs.h), which is the root itself when its
// guest path is "/" (then /tmp is the directory's, as on Linux, and the process can be
// snapshotted: refactor/11-snapshot.md); and each file the worker was handed, at its guest path
// (core/fs/filemount.h).
//
// Every source is a handle the worker owns, never a host path: a sandboxed worker cannot open
// paths. A fork child inherits the handles and mounts the same (WindowsMountsRecord); a tmpfs is
// the parent's memory, which the child does not inherit: it starts from an empty one.

#include "dir_fs.h"
#include "fork.h"
#include "worker.h"
#include "../../core/fs.h"
#include "../../core/fs/filemount.h"
#include "../../core/fs/imagefs.h"
#include "../../core/fs/indexfs.h"
#include "../../core/fs/overlayfs.h"
#include "../../core/fs/builtin.h"

#include <stdint.h>

enum { WINDOWS_MOUNTS_BOUND = 2, WINDOWS_MOUNTS_PATH = sizeof(((KernelMount *)0)->prefix) };

typedef struct {
    void *handle; // the file, read-only
    char path[WINDOWS_MOUNTS_PATH];
    // Set when mounted: the mount, and the locks its open files drop while they wait.
    KernelFileMount mount;
    const KernelBlockHooks *block;
} WindowsBoundFile;

typedef struct {
    // The sources: handles that belong to the mounts, NULL when absent.
    void *rootfs;
    int rootfs_writable;
    void *rootfs_upper; // the overlay's upper layer in place of a tmpfs, or NULL
    WindowsBoundFile bound[WINDOWS_MOUNTS_BOUND];
    size_t bound_count;
    void *host_root;
    char host_path[WINDOWS_MOUNTS_PATH];
    int host_read_only;
    int host_immutable; // nothing changes it while the instance runs: mounted through host_index
    // Mounted from them (windows_mounts_mount).
    const KernelBlockHooks *block;
    const unsigned char *rootfs_view;
    KernelImageFs image;
    KernelTmpFs empty_root; // the root without a pack; the overlay's upper layer with rootfs_writable
    KernelOverlayFs overlay;
    WindowsDirFs upper; // rootfs_upper's
    WindowsDirFs host;
    KernelIndexFs host_index; // host's, with host_immutable
    KernelBuiltinMounts vfs;
} WindowsMounts;

// Sources. Each takes `handle`; `path` is UTF-8 and, when relative, taken from "/". NULL, or what
// is wrong.
const char *windows_mounts_bind_file(WindowsMounts *mounts, void *handle, const char *path);
// `immutable` (read-only too): nothing changes the directory while the instance runs.
const char *windows_mounts_host_directory(WindowsMounts *mounts, void *root, const char *path, int read_only,
                                          int immutable);
// Every source the launcher hands a worker in `options`: the rootfs pack, the interpreter and the
// replacement program at their guest paths, and the host directory.
const char *windows_mounts_from_options(WindowsMounts *mounts, const WindowsWorkerOptions *options);

// The process has joined `instance`: its tmpfs mounts (/dev/shm, /tmp, and the root's tmpfs or
// the overlay's tmpfs upper layer, named "/") become the instance's, which every process of it
// shares (kernel_builtin_join). 0 or a negative Linux errno.
int windows_mounts_join(WindowsMounts *mounts, struct Instance *instance);
// The process's tmpfs attached by `name` (kernel_tmpfs_attach), or NULL.
KernelTmpFs *windows_mounts_tmpfs(WindowsMounts *mounts, const char *name);

// Initializes `files` over `table` and mounts every source on it. The kernel's file systems show
// `memory` and `table`, and the process with `get_pid` and `get_ppid`. NULL, or what failed.
const char *windows_mounts_mount(WindowsMounts *mounts, KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                                 const GuestMemory *memory, int64_t (*get_pid)(void), int64_t (*get_ppid)(void),
                                 const KernelBlockHooks *block);

// ---- Across processes ---------------------------------------------------------------------------

typedef struct {
    uint64_t rootfs, host_root, rootfs_upper; // inherited handles, or 0
    uint64_t bound_count;
    struct { uint64_t handle; char path[WINDOWS_MOUNTS_PATH]; } bound[WINDOWS_MOUNTS_BOUND];
    char host_path[WINDOWS_MOUNTS_PATH];
    uint32_t host_read_only, rootfs_writable, host_immutable;
} WindowsMountsRecord;

// Fills `record` and lists the sources' handles in `snapshot` for a fork child. 0 or a negative
// Linux errno.
int windows_mounts_inherit(const WindowsMounts *mounts, WindowsSnapshot *snapshot, WindowsMountsRecord *record);
// In the child: the sources a record names, to mount with windows_mounts_mount.
void windows_mounts_adopt(WindowsMounts *mounts, const WindowsMountsRecord *record);

#endif

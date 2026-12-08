#ifndef ELF_RUNTIME_WINDOWS_MOUNTS_H
#define ELF_RUNTIME_WINDOWS_MOUNTS_H

// What a Windows worker mounts on core's mount table (core/fd/files.h), whatever its guest
// architecture. The root is put together by core (core/fs/root.h) from what the launcher opened:
// a host directory (--root DIR, handed over as the host directory at "/"; then /tmp is the
// directory's, as on Linux), the rootfs pack (--root FILE, core/fs/imagefs.h), or nothing (an empty
// tmpfs, with the default /etc files below it); and --upper's host directory, which takes what the
// guest changes of the root. Then the kernel's file systems (core/fs/builtin.h), with a tmpfs at
// /tmp unless the root is a host directory, and each other host directory the launcher opened (-v,
// host/win32/dir_fs.h).
//
// Every source is a handle the worker owns, never a host path: a sandboxed worker cannot open
// paths. A fork child inherits the handles and mounts the same (WindowsMountsRecord); a tmpfs is
// the parent's memory, which the child does not inherit: it starts from an empty one.

#include "dir_fs.h"
#include "fork.h"
#include "worker.h"
#include "core/fd/files.h"
#include "../../core/fs/imagefs.h"
#include "../../core/fs/indexfs.h"
#include "../../core/fs/overlayfs.h"
#include "../../core/fs/root.h"
#include "../../core/fs/builtin.h"

#include <stdint.h>

enum { WINDOWS_MOUNTS_PATH = sizeof(((KernelMount *)0)->prefix) };

// A host directory in the guest.
typedef struct {
    void *root; // the directory's handle
    char path[WINDOWS_MOUNTS_PATH];
    int read_only;
    int immutable; // nothing changes it while the instance runs: mounted through `index`
    // Set when mounted.
    WindowsDirFs fs;
    KernelHostfs hostfs; // `fs` as the guest sees it (core/fs/hostfs.h)
    KernelIndexFs index;
} WindowsHostMount;

typedef struct {
    // The sources: handles that belong to the mounts, NULL when absent.
    void *rootfs;        // the pack
    int rootfs_writable; // what the guest changes of the pack stays in memory, without rootfs_upper
    void *rootfs_upper;  // --upper: the host directory that takes what the guest changes of the root
    WindowsHostMount host[WINDOWS_WORKER_MOUNTS];
    size_t host_count;
    // Mounted from them (windows_mounts_mount).
    const KernelBlockHooks *block;
    const unsigned char *rootfs_view;
    KernelRoot root;
    WindowsDirFs upper; // rootfs_upper's
    KernelHostfs upper_host; // `upper` as the guest sees it (core/fs/hostfs.h)
    KernelBuiltinMounts vfs;
} WindowsMounts;

// A source: the host directory `root`, which the mounts take, at the guest path `path` (UTF-8;
// when relative, taken from "/"). `immutable` (read-only too): nothing changes the directory
// while the instance runs. NULL, or what is wrong.
const char *windows_mounts_host_directory(WindowsMounts *mounts, void *root, const char *path, int read_only,
                                          int immutable);
// Every source the launcher hands a worker in `options`: the rootfs pack and the host directories.
const char *windows_mounts_from_options(WindowsMounts *mounts, const WindowsWorkerOptions *options);

// The process has joined `instance`: its tmpfs mounts (/dev/shm, /tmp, and the root's tmpfs or
// the overlay's tmpfs upper layer, named "/") become the instance's, which every process of it
// shares (kernel_builtin_join). 0 or a negative Linux errno.
int windows_mounts_join(WindowsMounts *mounts, struct Instance *instance);

// Initializes `files` over `table` and mounts every source on it. The kernel's file systems show
// `memory` and `table`, and the process with `get_pid` and `get_ppid`. NULL, or what failed.
const char *windows_mounts_mount(WindowsMounts *mounts, KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                                 const GuestMemory *memory, int64_t (*get_pid)(void), int64_t (*get_ppid)(void),
                                 const KernelBlockHooks *block);

// ---- Across processes ---------------------------------------------------------------------------

typedef struct {
    uint64_t rootfs, rootfs_upper; // inherited handles, or 0
    uint64_t host_count;
    struct {
        uint64_t root;
        char path[WINDOWS_MOUNTS_PATH];
        uint32_t read_only, immutable;
    } host[WINDOWS_WORKER_MOUNTS];
    uint32_t rootfs_writable;
} WindowsMountsRecord;

// Fills `record` and lists the sources' handles in `snapshot` for a fork child. 0 or a negative
// Linux errno.
int windows_mounts_inherit(const WindowsMounts *mounts, WindowsSnapshot *snapshot, WindowsMountsRecord *record);
// In the child: the sources a record names, to mount with windows_mounts_mount.
void windows_mounts_adopt(WindowsMounts *mounts, const WindowsMountsRecord *record);

#endif

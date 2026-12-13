#ifndef ELF_RUNTIME_WINDOWS_MOUNTS_H
#define ELF_RUNTIME_WINDOWS_MOUNTS_H

// The sources a Windows worker mounts, whatever its guest architecture, and how it hands them to
// core's mount table (core/fs/mount_plan.h), which says what is around them. The root is one of: a
// host directory (--root); the read-only rootfs pack (core/fs/imagefs.h), with rootfs_writable under
// a tmpfs upper layer, or with rootfs_upper under that host directory, which keeps the changes; or
// nothing, an empty tmpfs. Then each other host directory the launcher opened (-v,
// host/win32/dir_fs.h).
//
// Every source is a handle the worker owns, never a host path: a sandboxed worker cannot open
// paths. A fork child inherits the handles and mounts the same (WindowsMountsRecord); a tmpfs is
// the parent's memory, which the child does not inherit: it starts from an empty one.

#include "dir_fs.h"
#include "fork.h"
#include "worker.h"
#include "mount_io.h"
#include "core/fd/files.h"
#include "../../core/fs/imagefs.h"
#include "../../core/fs/indexfs.h"
#include "../../core/fs/mount_plan.h"
#include "../../core/snapshot/http_source.h"

#include <stdint.h>

enum { WINDOWS_MOUNTS_PATH = sizeof(((KernelMount *)0)->prefix) };

// A host directory in the guest.
typedef struct {
    void *root; // the directory's handle
    char path[WINDOWS_MOUNTS_PATH];
    int read_only;
    int immutable; // nothing changes it while the instance runs: mounted through `index`
    // Set when mounted.
    int project;
    unsigned slot;
    WindowsMountProxy proxy;
    WindowsDirFs fs;
    KernelHostfs hostfs; // `fs` as the guest sees it (core/fs/hostfs.h)
    KernelIndexFs index;
} WindowsHostMount;

typedef struct {
    // The sources: handles that belong to the mounts, NULL when absent.
    void *rootfs;
    const char *rootfs_url; // optional http(s):// URL for remote ELFROOT3 rootfs pack
    int rootfs_writable, pinned_pack;
    char pack_hash[65];
    void *rootfs_upper; // the overlay's upper layer in place of a tmpfs, or NULL
    WindowsHostMount host[WINDOWS_WORKER_MOUNTS];
    size_t host_count;
    // Mounted from them (windows_mounts_mount).
    const KernelBlockHooks *block;
    const unsigned char *rootfs_view;
    KernelImageFs image;
    SnapshotHttpImageFs *http_image;
    WindowsDirFs upper; // rootfs_upper's
    KernelHostfs upper_host; // `upper` as the guest sees it (core/fs/hostfs.h)
    KernelMountTable table; // the guest's mount table, core's (core/fs/mount_plan.h)
} WindowsMounts;

// A source: the host directory `root`, which the mounts take, at the guest path `path` (UTF-8;
// when relative, taken from "/"). `immutable` (read-only too): nothing changes the directory
// while the instance runs. NULL, or what is wrong.
const char *windows_mounts_host_directory(WindowsMounts *mounts, void *root, const char *path, int read_only,
                                          int immutable);
// Every source the launcher hands a worker in `options`: the rootfs pack and the host directories.
const char *windows_mounts_from_options(WindowsMounts *mounts, const WindowsWorkerOptions *options);

// The process has joined `instance`: its tmpfs mounts become the instance's, which every process of
// it shares (kernel_mount_table_join), and its host directories' FIFO markers the instance's FIFOs.
// 0 or a negative Linux errno.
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
        uint32_t read_only, immutable, slot, project;
    } host[WINDOWS_WORKER_MOUNTS];
    uint32_t rootfs_writable, pinned_pack;
} WindowsMountsRecord;

// Fills `record` and lists the sources' handles in `snapshot` for a fork child. 0 or a negative
// Linux errno.
int windows_mounts_inherit(const WindowsMounts *mounts, WindowsSnapshot *snapshot, WindowsMountsRecord *record);
// In the child: the sources a record names, to mount with windows_mounts_mount.
void windows_mounts_adopt(WindowsMounts *mounts, const WindowsMountsRecord *record);

#endif

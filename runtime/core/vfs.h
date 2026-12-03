#ifndef ELF_RUNTIME_CORE_VFS_H
#define ELF_RUNTIME_CORE_VFS_H

// The kernel's own file systems of one process (core/kernfs.h), and the path-based entry points
// that hosts not yet on the mount table (refactor/03-files.md) use to reach them.
//
// A host on the mount table mounts them with kernel_vfs_mount and does not use kernel_vfs_try_*.
// The entry points serve the other hosts from a table of just these mounts: each returns
// KERNEL_VFS_PASSTHROUGH for a path none of them holds, which the host then resolves itself.
// They go away once every host is on the mount table.

#include "fd_table.h"
#include "fs.h"
#include "guest.h"
#include "fs/filemount.h"
#include "fs/kernfs.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define KERNEL_VFS_PASSTHROUGH INT64_MIN

enum {
    KERNEL_VFS_PATH_MAX       = KERNEL_PATH_MAX,
    KERNEL_VFS_MOUNT_PROC     = 1u << 0,
    KERNEL_VFS_MOUNT_DEV      = 1u << 1,
    KERNEL_VFS_MOUNT_SYS      = 1u << 2,
    KERNEL_VFS_MOUNT_TMP      = 1u << 3, // tmpfs on /tmp and /dev/shm
    KERNEL_VFS_ETC_FALLBACK   = 1u << 4, // default /etc/resolv.conf, /etc/hosts and /etc/hostname
    // /etc/hosts, /etc/hostname and /etc/resolv.conf are the guest's network identity
    // (core/net/identity.h), mounted over the root file system's, as a container runtime does.
    KERNEL_VFS_MOUNT_IDENTITY = 1u << 5,
};

typedef struct {
    unsigned mount_flags;
    KernelProcFs proc;
    KernelDevFs dev;
    KernelTmpFs tmp;
    KernelTmpFs shm;
    // The default /etc files, as the fallback of a root file system (KernelMount.fallback).
    KernelMount etc;
    // The identity files, each a file mount (KERNEL_VFS_MOUNT_IDENTITY).
    KernelFileMount identity[3];
    // The mounts above, for kernel_vfs_try_*.
    KernelFiles mounts;
} KernelVfs;

void kernel_vfs_init(KernelVfs *vfs, GuestMachine machine, unsigned mount_flags,
                     const GuestMemory *memory, GuestFdTable *files,
                     int (*get_random)(void *buf, size_t len),
                     int64_t (*get_pid)(void), int64_t (*get_ppid)(void));

void kernel_vfs_set_process_info(KernelVfs *vfs, const char *exe_path,
                                 size_t argc, char *const argv[]);
// The executable as it is open, for /proc/self/exe (kernel_procfs_set_executable).
void kernel_vfs_set_executable(KernelVfs *vfs, GuestFileDescription *file);

// Mounts the file systems mount_flags selects into `files`, which /proc/self/fd then describes
// open files by and whose block hooks tmpfs sleeps with. Returns 0, or -LINUX_ENOMEM when the
// mount table is full.
int kernel_vfs_mount(KernelVfs *vfs, KernelFiles *files);

// Path-based entry points; `abs_path` is absolute and normalized (kernel_path_normalize).
int64_t kernel_vfs_try_open(KernelVfs *vfs, const char *abs_path, int dir_required,
                            uint64_t kflags, uint32_t mode);
int64_t kernel_vfs_try_stat(KernelVfs *vfs, const char *abs_path, int nofollow, KernelStat *out);
int64_t kernel_vfs_try_readlink(KernelVfs *vfs, const char *abs_path, char *out, size_t cap);
int64_t kernel_vfs_try_mkdir(KernelVfs *vfs, const char *abs_path, uint32_t mode);
int64_t kernel_vfs_try_unlink(KernelVfs *vfs, const char *abs_path, int rmdir_only);
int64_t kernel_vfs_try_rename(KernelVfs *vfs, const char *old_abs, const char *new_abs);
int64_t kernel_vfs_try_symlink(KernelVfs *vfs, const char *target, const char *link_abs);
int64_t kernel_vfs_try_access(KernelVfs *vfs, const char *abs_path, uint32_t mode);
int64_t kernel_vfs_try_statfs(KernelVfs *vfs, const char *abs_path, KernelStatfs *out);

// The default /etc files, asked after the host's root file system answered ENOENT.
int64_t kernel_vfs_try_etc_fallback_open(KernelVfs *vfs, const char *abs_path, uint64_t kflags);
int64_t kernel_vfs_try_etc_fallback_stat(KernelVfs *vfs, const char *abs_path, KernelStat *out);

// If descriptor `fd` is a directory of one of these file systems, copies its absolute path into
// `out` and returns 0; otherwise returns a negative errno.
int kernel_vfs_dir_path(KernelVfs *vfs, int fd, char *out, size_t cap);

#endif

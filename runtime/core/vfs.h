#ifndef ELF_RUNTIME_CORE_VFS_H
#define ELF_RUNTIME_CORE_VFS_H

// The kernel's own file systems of one process (core/fs/kernfs.h), which a host mounts on its
// mount table (core/fs.h) with kernel_vfs_mount.

#include "fd_table.h"
#include "fs.h"
#include "guest.h"
#include "fs/filemount.h"
#include "fs/kernfs.h"

#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_VFS_MOUNT_PROC     = 1u << 0,
    KERNEL_VFS_MOUNT_DEV      = 1u << 1,
    KERNEL_VFS_MOUNT_SYS      = 1u << 2,
    KERNEL_VFS_MOUNT_TMP      = 1u << 3, // tmpfs on /tmp and /dev/shm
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

#endif

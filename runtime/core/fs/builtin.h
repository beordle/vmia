#ifndef ELF_RUNTIME_CORE_FS_BUILTIN_H
#define ELF_RUNTIME_CORE_FS_BUILTIN_H

// The kernel's own file systems of one process (core/fs/kernfs.h), which a host mounts on its
// mount table (core/fd/files.h) with kernel_builtin_mount.

#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "../guest.h"
#include "filemount.h"
#include "kernfs.h"

#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_BUILTIN_PROC     = 1u << 0,
    KERNEL_BUILTIN_DEV      = 1u << 1, // devfs on /dev, and a tmpfs on /dev/shm
    KERNEL_BUILTIN_SYS      = 1u << 2,
    KERNEL_BUILTIN_TMP      = 1u << 3, // tmpfs on /tmp
    // /etc/hosts, /etc/hostname and /etc/resolv.conf are the guest's network identity
    // (core/net/identity.h), mounted over the root file system's, as a container runtime does.
    KERNEL_BUILTIN_IDENTITY = 1u << 5,
    // Use the guest's generated /etc/hosts when the image omits it or leaves an empty placeholder.
    KERNEL_BUILTIN_DEFAULT_HOSTS = 1u << 6,
    KERNEL_BUILTIN_TRACE = 1u << 8,
    KERNEL_BUILTIN_UDEV = 1u << 7, // instance-local /run/udev state
    // devpts in devfs: /dev/ptmx and /dev/pts/N are the instance's pseudo-terminals (core/tty/pty.h)
    // and /dev/tty opens one that is the caller's controlling terminal, not the host's.
    KERNEL_BUILTIN_PTS = 1u << 9,
    KERNEL_BUILTIN_SHM_OBJECTS = 1u << 10, // named objects, outside the pathname namespace
};

typedef struct {
    unsigned mount_flags;
    int shm_mounted;
    KernelProcFs proc;
    KernelDevFs dev;
    KernelTmpFs dev_storage; // writable entries in /dev
    KernelTmpFs tmp; // /tmp (KERNEL_BUILTIN_TMP)
    KernelTmpFs shm; // /dev/shm (KERNEL_BUILTIN_DEV)
    KernelTmpFs shm_objects;
    KernelTmpFs udev; // /run/udev (KERNEL_BUILTIN_UDEV)
    struct KernelBinfmtMisc *binfmt; // /proc/sys/fs/binfmt_misc (instance-wide, KERNEL_BUILTIN_PROC)
    // The default /etc files, as the fallback of a root file system (KernelMount.fallback).
    KernelMount etc;
    // The identity files, each a file mount (KERNEL_BUILTIN_IDENTITY).
    KernelFileMount identity[3];
} KernelBuiltinMounts;

// The file systems of a process of `instance`: its tmpfs mounts are the instance's from the start
// (kernel_builtin_join). NULL: a process that joins one later, whose tmpfs mounts are its own until
// then.
void kernel_builtin_init(KernelBuiltinMounts *vfs, GuestMachine machine, unsigned mount_flags,
                         struct Instance *instance, const GuestMemory *memory, GuestFdTable *files,
                         int64_t (*get_pid)(void), int64_t (*get_ppid)(void));

// The machine of the process the mounts are of (kernel_files_set_machine): what /proc shows of it.
void kernel_builtin_set_machine(KernelBuiltinMounts *vfs, GuestMachine machine);
void kernel_builtin_set_process_info(KernelBuiltinMounts *vfs, const char *exe_path,
                                     size_t argc, char *const argv[]);
// The executable as it is open, for /proc/self/exe (kernel_procfs_set_executable).
void kernel_builtin_set_executable(KernelBuiltinMounts *vfs, GuestFileDescription *file);

// Mounts the file systems mount_flags selects into `files`, which /proc/self/fd then describes
// open files by and whose block hooks tmpfs sleeps with. Returns 0, or -LINUX_ENOMEM when the
// mount table is full.
int kernel_builtin_mount(KernelBuiltinMounts *vfs, KernelFiles *files);

// The process has joined `instance`: its tmpfs mounts become the instance's of the same name
// (kernel_tmpfs_attach), which every process of the instance shares, as Linux's /dev/shm is one
// file system for all. Until then each is a tmpfs of the process's own, empty. Before the process
// opens anything on them. A deferred instance also supplies its binfmt_misc mount before
// snapshot restore. Nothing to do where they are the instance's already. 0 or a negative Linux
// errno.
int kernel_builtin_join(KernelBuiltinMounts *vfs, struct Instance *instance, KernelFiles *files);
// The process ends: its open tmpfs files let go of what they hold (kernel_tmpfs_process_exit). For
// a worker that ends without closing its descriptors.
void kernel_builtin_exit(KernelBuiltinMounts *vfs);

#endif

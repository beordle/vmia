#ifndef ELF_RUNTIME_CORE_VFS_H
#define ELF_RUNTIME_CORE_VFS_H

#include "fd_table.h"
#include "guest.h"
#include "waiter.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define KERNEL_VFS_PASSTHROUGH INT64_MIN

enum {
    KERNEL_VFS_PATH_MAX       = 4096,
    KERNEL_VFS_MOUNT_PROC     = 1u << 0,
    KERNEL_VFS_MOUNT_DEV      = 1u << 1,
    KERNEL_VFS_MOUNT_SYS      = 1u << 2,
    KERNEL_VFS_MOUNT_TMP      = 1u << 3, // In-memory MemTmpfs for /tmp and /dev/shm
    KERNEL_VFS_ETC_FALLBACK   = 1u << 4, // Synthetic /etc/resolv.conf & /etc/hosts if absent
};

typedef struct KernelTmpNode KernelTmpNode;

typedef struct {
    KernelMutex lock; // Level 3 / Level 5
    unsigned mount_flags;
    GuestMachine machine;
    const GuestMemory *memory;
    GuestFdTable *files;
    int (*get_random)(void *buf, size_t len);
    int64_t (*get_pid)(void);
    int64_t (*get_ppid)(void);
    int (*describe_host_fd)(GuestFdResource res, char *out, size_t cap);
    char exe_path[KERNEL_VFS_PATH_MAX];
    char cmdline[4096];
    size_t cmdline_len;
    uint64_t next_ino;
    KernelTmpNode *tmp_root;
    KernelTmpNode *shm_root;
} KernelVfs;

void kernel_vfs_init(KernelVfs *vfs, GuestMachine machine, unsigned mount_flags,
                     const GuestMemory *memory, GuestFdTable *files,
                     int (*get_random)(void *buf, size_t len),
                     int64_t (*get_pid)(void), int64_t (*get_ppid)(void));

void kernel_vfs_set_process_info(KernelVfs *vfs, const char *exe_path,
                                 size_t argc, char *const argv[]);

// Normalize path against cwd into absolute canonical Linux path.
// Sets *dir_required = 1 if path had a trailing '/'.
int kernel_vfs_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required);

// Virtual VFS dispatch entrypoints.
// Return KERNEL_VFS_PASSTHROUGH if path does not belong to an in-memory VFS mount.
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

// Fallback for /etc/resolv.conf and /etc/hosts when host rootfs returns ENOENT.
int64_t kernel_vfs_try_etc_fallback_open(KernelVfs *vfs, const char *abs_path, uint64_t kflags);
int64_t kernel_vfs_try_etc_fallback_stat(KernelVfs *vfs, const char *abs_path, KernelStat *out);

// If `res` is a virtual directory FD (/proc, /dev, /sys, /proc/self, ...), copy its path into `out`.
// Returns 0 on success, -1 if `res` is not a virtual directory.
int kernel_vfs_dir_path(GuestFdResource res, char *out, size_t cap);

#endif

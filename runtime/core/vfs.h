#ifndef ELF_RUNTIME_CORE_VFS_H
#define ELF_RUNTIME_CORE_VFS_H

#include "fd_table.h"
#include "guest.h"
#include "proc.h"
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
typedef struct KernelWhiteouts KernelWhiteouts;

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
    int64_t (*reopen_host_fd)(GuestFdResource res, int dir_required, uint64_t flags);
    int (*proc_summary)(KernelProcSummary *summary, int32_t **pids);
    int (*proc_task)(int32_t pid, KernelProcTask *task);
    const char *resolv_conf;
    unsigned strict_dns;
    const KernelWhiteouts *whiteouts;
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
void kernel_vfs_proc_identity(const KernelVfs *vfs, uint64_t virtual_bytes, KernelProcIdentity *identity);

// Normalize path against cwd into absolute canonical Linux path.
// Sets *dir_required = 1 if path had a trailing '/'.
int kernel_vfs_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required);
// Leading dots are relative to a known directory. Dots after a named component need lookup.
int kernel_vfs_needs_dot_lookup(const char *path);
// Zero for an ordinary leaf, one for "." and two for "..", ignoring trailing slashes.
int kernel_vfs_dot_leaf(const char *path);

typedef struct {
    void *context;
    int (*may_link)(void *context, const char *path, const char *name, size_t size);
    // Return the target length, -EINVAL for a non-link, or -ENOENT if absent.
    int64_t (*readlink)(void *context, const char *path, char *out, size_t cap);
    // Check that the resolved prefix is a directory before processing "." or "..".
    int (*check_directory)(void *context, const char *path);
} KernelLinkResolver;

int kernel_vfs_resolve_links(const KernelLinkResolver *resolver, const char *cwd,
                             const char *path, int nofollow, char *out, size_t cap, int *dir_required);

// Visit proper ancestors of a normalized absolute path, starting closest to the root.
int kernel_vfs_ensure_parents(const char *path, int (*ensure)(void *context, const char *parent), void *context);

typedef enum {
    KERNEL_WHITEOUT_PROBE,
    KERNEL_WHITEOUT_RECORD,
    KERNEL_WHITEOUT_CANCEL
} KernelWhiteoutAction;

struct KernelWhiteouts {
    void *context;
    // Encoded paths are relative to a private state directory. PROBE and
    // RECORD return 1 for an existing or newly created marker, respectively.
    int (*access)(void *context, const char *key, KernelWhiteoutAction action);
    // Optional in-memory filter. A zero from PROBE rules out a marker.
    // RECORD must publish a possible hit before the finite backing store changes.
    int (*filter)(void *context, const char *path, size_t length, KernelWhiteoutAction action);
};

enum { KERNEL_WHITEOUT_CHUNK = 120, KERNEL_WHITEOUT_NAME = 2 * KERNEL_WHITEOUT_CHUNK + 2 };
int kernel_vfs_whiteout(const KernelWhiteouts *whiteouts, const char *path, KernelWhiteoutAction action);
int kernel_vfs_whiteout_hidden(const KernelWhiteouts *whiteouts, const char *path);

enum { KERNEL_RENAME_NOREPLACE = 1, KERNEL_RENAME_EXCHANGE = 2 };

static inline int kernel_vfs_valid_rename_flags(uint64_t flags) {
    return flags == 0 || flags == KERNEL_RENAME_NOREPLACE || flags == KERNEL_RENAME_EXCHANGE;
}

typedef struct {
    uint64_t flags;
    // Directory requirements from the original paths.
    int source_directory, target_directory;
} KernelRename;

// Modes describe the final entries without following links. Zero means absent.
int kernel_vfs_check_rename(KernelRename request, uint32_t source_mode, uint32_t target_mode);
int kernel_vfs_unlink_dot(int leaf, int directory);

// Virtual VFS dispatch entrypoints.
// Return KERNEL_VFS_PASSTHROUGH if path does not belong to an in-memory VFS mount.
int64_t kernel_vfs_try_open(KernelVfs *vfs, const char *abs_path, int dir_required,
                            uint64_t kflags, uint32_t mode);
int64_t kernel_vfs_try_stat(KernelVfs *vfs, const char *abs_path, int nofollow, KernelStat *out);
int64_t kernel_vfs_try_readlink(KernelVfs *vfs, const char *abs_path, char *out, size_t cap);
int64_t kernel_vfs_try_readlink_fd(GuestFdResource resource, char *out, size_t cap);
int64_t kernel_vfs_try_mkdir(KernelVfs *vfs, const char *abs_path, uint32_t mode);
int64_t kernel_vfs_try_unlink(KernelVfs *vfs, const char *abs_path, int rmdir_only, int dir_required);
int64_t kernel_vfs_try_rename(KernelVfs *vfs, const char *old_abs, const char *new_abs, KernelRename request);
int64_t kernel_vfs_try_symlink(KernelVfs *vfs, const char *target, const char *link_abs, int dir_required);
int64_t kernel_vfs_try_link(KernelVfs *vfs, const char *source, const char *destination,
                            int source_directory, int target_directory);
int kernel_vfs_check_access(const KernelStat *stat, unsigned mode);
int64_t kernel_vfs_try_access(KernelVfs *vfs, const char *abs_path, uint32_t mode,
                               int nofollow, int dir_required);
int64_t kernel_vfs_try_statfs(KernelVfs *vfs, const char *abs_path, KernelStatfs *out);

// Reconstruct a stateless virtual device in a host-spawned guest child.
const char *kernel_vfs_device_path(GuestFdResource resource, unsigned *flags);
int kernel_vfs_device_resource(const KernelVfs *vfs, const char *path, unsigned flags,
                               GuestFdResource *out);

// Fallback for /etc/resolv.conf and /etc/hosts when host rootfs returns ENOENT.
int64_t kernel_vfs_try_etc_fallback_open(KernelVfs *vfs, const char *abs_path, uint64_t kflags);
int64_t kernel_vfs_try_etc_fallback_stat(KernelVfs *vfs, const char *abs_path, KernelStat *out);

// If `res` is a virtual directory FD (/proc, /dev, /sys, /proc/self, ...), copy its path into `out`.
// Returns 0 on success, -1 if `res` is not a virtual directory.
int kernel_vfs_dir_path(GuestFdResource res, char *out, size_t cap);

// Give an immutable VFS snapshot a transferable backing. Both descriptors
// then use the same open-file position. The VFS file owns the backing.
int kernel_vfs_export_blob(GuestFdResource res,
                          int (*create)(const void *, size_t, int64_t, unsigned, GuestFdResource *),
                          uintptr_t *handle);

#endif

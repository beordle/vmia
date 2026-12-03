#ifndef ELF_RUNTIME_CORE_KERNFS_H
#define ELF_RUNTIME_CORE_KERNFS_H

// The file systems the kernel itself provides, as KernelFsOps (core/fs.h): procfs, devfs, sysfs,
// tmpfs and the default /etc files. Each instance is plain state that a process mounts into its
// KernelFiles; none of them touches the host file system.
//
// procfs, devfs, sysfs and the /etc defaults generate their contents from a path. Their
// directory nodes are paths inside the file system (handle 0 is the root, otherwise an owned
// string), so one set of node operations serves all of them. tmpfs keeps a tree of nodes in
// memory and its directory nodes are those nodes.

#include "../fs.h"
#include "../guest.h"
#include "../waiter.h"

#include <stddef.h>
#include <stdint.h>

// ---- Building blocks for generated file systems ----------------------------------------------

enum { KERNEL_DT_CHR = 2, KERNEL_DT_DIR = 4, KERNEL_DT_REG = 8, KERNEL_DT_LNK = 10 };

// Writes one linux_dirent64 record; returns its length, or 0 when it does not fit in `cap`.
size_t kernel_dirent64(void *buffer, size_t cap, uint64_t ino, int64_t next_offset, uint8_t type,
                       const char *name);
// The d_type (KERNEL_DT_*) of a file whose st_mode is `mode`.
uint8_t kernel_dirent_type(uint32_t mode);

// A read-only file whose contents were generated at open. Takes `data` (malloc'd) in every case.
int kernel_blob_open(char *data, size_t size, uint64_t ino, int64_t fs_magic, uint64_t kflags,
                     KernelOpened *out);
// Its snapshot kind (core/snapshot.h): the text as it was opened, read as far as it was.
extern const struct KernelSnapshotFileKind kernel_generated_snapshot_kind;

typedef struct {
    char name[64];
    uint64_t ino;
    uint8_t type; // KERNEL_DT_*
} KernelDirEntry;

// A directory of a generated file system, listing `entries` (malloc'd, taken in every case).
// `fs` and `path` (the directory's path inside fs, "" for its root) make it usable as a dirfd.
int kernel_listing_open(const void *fs, const char *path, KernelDirEntry *entries, size_t count, uint64_t ino,
                        int64_t fs_magic, uint64_t kflags, KernelOpened *out);

// Node operations of generated file systems, and the path inside fs that (dir, path) names.
int kernel_generated_path(KernelFsNode dir, const char *path, char *out, size_t cap);
int kernel_generated_describe(void *fs, KernelFsNode node, char *out, size_t cap);
int kernel_generated_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out);
void kernel_generated_node_release(void *fs, KernelFsNode node);

// ---- procfs -----------------------------------------------------------------------------------

// What /proc shows about the process. Stage 2 takes these from KernelProcess.
typedef struct KernelProcFs {
    GuestMachine machine;
    const GuestMemory *memory;
    GuestFdTable *files;
    int64_t (*get_pid)(void);
    int64_t (*get_ppid)(void);
    // The mount table the process's files are opened from: readlink("/proc/self/fd/N") of a file
    // a mount's file system describes (KernelFsOps.describe_file). kernel_vfs_mount sets it.
    const KernelFiles *mounts;
    // The path an open host file has, for readlink("/proc/self/fd/N") of the files that neither
    // a mount (KernelFsOps.describe_file) nor the file itself (KernelFileOps.describe) names.
    // Only the macOS worker, whose files are not on the mount table yet, sets it; it goes away
    // when that worker's files are. Optional.
    int (*describe_host_fd)(GuestFdResource resource, char *out, size_t cap);
    // The instance whose loopback network /proc/net/tcp, tcp6, udp and udp6 list
    // (core/net/loopback.h); optional, without it they list nothing.
    struct Instance *instance;
    // The guest CPU's features as /proc/cpuinfo lists them (abi/cpu_model.h,
    // guest_cpu_features_text); NULL for a fixed list. Lives as long as the process.
    const char *cpu_features;
    char exe_path[KERNEL_PATH_MAX];
    // The executable, open: what opening the magic link exe yields; optional.
    GuestFileDescription *exe_file;
    char cmdline[4096];
    size_t cmdline_len;
} KernelProcFs;

extern const KernelFsOps kernel_procfs_ops;

void kernel_procfs_init(KernelProcFs *fs, GuestMachine machine, const GuestMemory *memory, GuestFdTable *files,
                        int64_t (*get_pid)(void), int64_t (*get_ppid)(void));
void kernel_procfs_set_process(KernelProcFs *fs, const char *exe_path, size_t argc, char *const argv[]);
// Takes a reference to `file`, the executable as it is open, and gives up the previous one.
void kernel_procfs_set_executable(KernelProcFs *fs, GuestFileDescription *file);

// ---- devfs ------------------------------------------------------------------------------------

typedef struct {
    GuestFdTable *files;
    int (*get_random)(void *buffer, size_t length);
} KernelDevFs;

extern const KernelFsOps kernel_devfs_ops;

// Whether devfs defines `name` (a path below /dev) itself. The rest of /dev, terminals among
// them, are the host's devices.
int kernel_devfs_defines(const char *name);

// ---- sysfs and the default /etc files ---------------------------------------------------------

// Neither has state: mount them with a NULL instance.
extern const KernelFsOps kernel_sysfs_ops;
// resolv.conf and hosts, for a root file system that lacks them (KernelMount.fallback).
// The default /etc files that make up the guest's network identity (core/net/identity.h): their
// names, NULL-terminated, and the open of one of them as the source of a file mount
// (core/fs/filemount.h), whose `source` is the name.
extern const char *const kernel_etc_identity_files[];
int kernel_etc_identity_open(void *source, uint64_t kflags, GuestFdResource *out);
int kernel_etc_identity_snapshot(void *source, KernelFsSnapshot *out);
extern const KernelFsOps kernel_etc_defaults_ops;

// ---- tmpfs ------------------------------------------------------------------------------------

typedef struct KernelTmpNode KernelTmpNode;

// One tmpfs instance. Everything in it is guarded by `lock`.
typedef struct {
    KernelMutex lock;
    KernelTmpNode *root;
    uint64_t next_ino;
    uint64_t inodes; // nodes that exist, for statfs
    uint64_t bytes;  // memory file contents take, for statfs
    uint32_t device; // st_dev (an anonymous device: major 0, this minor)
    // Where the instance is mounted, "/" unless kernel_tmpfs_set_mount_point says otherwise: an
    // absolute symbolic link target, or ".." above the root, goes through it, and leads back in
    // or out of the file system (which, as tmpfs cannot follow a link elsewhere, is ENOENT).
    char mount_point[64];
    // How a blocking open of a FIFO drops and retakes the process's locks; optional.
    const KernelBlockHooks *block;
} KernelTmpFs;

extern const KernelFsOps kernel_tmpfs_ops;

int kernel_tmpfs_init(KernelTmpFs *fs);
// Tells the instance where it is mounted (a normalized absolute path). Returns 0 or -LINUX_EINVAL.
int kernel_tmpfs_set_mount_point(KernelTmpFs *fs, const char *prefix);

#endif

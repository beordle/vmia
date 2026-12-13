#ifndef ELF_RUNTIME_CORE_FS_MOUNT_PLAN_H
#define ELF_RUNTIME_CORE_FS_MOUNT_PLAN_H

// The guest's mount table, built once here for every host (refactor/29-host-files.md section 5.1).
// A host opens what only it can open (its directories, an image it was handed) as file system
// layers and says where they go: a KernelMountPlan. What the guest sees around them is core's, the
// same on every host:
//
// - "/": the root layer; over it an overlay whose upper layer is a host directory or a tmpfs of the
//   instance's ("/"), which starts with the root's owner, mode and times, as an upper made for a
//   lower does. Without a root layer, the root is that tmpfs alone.
// - the host's other directories at their guest paths.
// - the kernel's file systems (core/fs/builtin.h): /proc, /dev with /dev/shm and the instance's
//   pseudo-terminals, /sys, /sys/kernel/tracing, and /etc/hosts, hostname and resolv.conf, which are
//   the guest's network identity (core/net/identity.h) over the root's;
// - /tmp: the root's own when the root is a host directory (read-only too, as a bind mount of it), or
//   a directory the host mounts there; below an image or an empty root, a tmpfs of the instance's;
// - /run/udev: a tmpfs of the instance's when the root has that directory (the instance's own
//   device events, core/fs/camera.c), never the host's;
// - the fallbacks (KernelMount.fallback): the default /etc files under the root, and below /dev the
//   host's lower layer of devices when it has one.
//
// Its processes' tmpfs mounts are the instance's (kernel_tmpfs_attach) once the table joins it,
// at kernel_mount_table_build or later with kernel_mount_table_join.

#include "core/fd/files.h"
#include "core/fs/builtin.h"
#include "core/fs/gpu_driver.h"
#include "core/fs/overlayfs.h"
#include "core/fs/tmpfs.h"

#include <stddef.h>

struct Instance;

// A host directory at a guest path other than "/".
typedef struct {
    const char *path; // a normalized absolute path
    KernelFsLayer layer;
    unsigned flags; // KERNEL_MOUNT_READ_ONLY
} KernelMountPlanDir;

typedef enum {
    KERNEL_MOUNT_UPPER_NONE,
    KERNEL_MOUNT_UPPER_DIR,   // KernelMountPlan.upper_dir, a host directory
    KERNEL_MOUNT_UPPER_TMPFS, // a tmpfs of the instance's
} KernelMountUpper;

typedef struct {
    // The root's layer: a host directory, or an image (core/fs/imagefs.h); ops NULL for none.
    KernelFsLayer root;
    unsigned root_flags;  // KERNEL_MOUNT_READ_ONLY; with an upper layer the root is writable
    int root_is_host;     // `root` is a host directory, which holds its own /tmp
    int defer_page_index; // host builds the optional snapshot index after restore
    KernelMountUpper upper;
    KernelFsLayer upper_dir;
    KernelTreeOpen overlay_open_tree;
    KernelTreeCross overlay_stat_crossing;
    KernelTreeVolume overlay_volume_tree;
    KernelTreeStat overlay_stat_tree; // optional probe on the assembled overlay
    const KernelMountPlanDir *dirs;
    size_t dir_count;
    // The host's devices below the kernel's /dev, or NULL. A lower layer whose `fs` is NULL reads the
    // root's own dev/: its fs becomes the root's mount (KernelMount) once the table is complete.
    KernelMount *devices;
    // Optional guest GLES/EGL driver blobs to mount read-only at /usr/lib/vmia + libglvnd ICD JSON
    // when --gpu is active (core/fs/gpu_driver.h). NULL when unused.
    const KernelGpuDriverBlobs *gpu_driver;
} KernelMountPlan;

// What core keeps of a process's mount table.
typedef struct {
    struct KernelImageFs *root_image;
    KernelBuiltinMounts vfs;
    KernelGpuDriverMount gpu_driver;
    KernelOverlayFs overlay;
    KernelTmpFs upper; // KERNEL_MOUNT_UPPER_TMPFS, or the root itself without a root layer
    KernelStat root_status; // the root layer's, which a new upper tmpfs starts with
    int has_root_status;
    int overlaid;
} KernelMountTable;

// What kernel_builtin_init takes of the process.
typedef struct {
    GuestMachine machine;
    const GuestMemory *memory;
    GuestFdTable *files;
    int64_t (*get_pid)(void);
    int64_t (*get_ppid)(void);
} KernelMountProcess;

// Fills `files` (kernel_files_init's) as `plan` says, joined to `instance` when it is not NULL.
// NULL, or what could not be done, for the host's message. A host sets its hooks of table->vfs
// (KernelDevFs.open_terminal and the like) after the table joined its instance, which remakes the
// tmpfs mounts.
const char *kernel_mount_table_build(KernelMountTable *table, const KernelMountPlan *plan, KernelFiles *files,
                                     const KernelMountProcess *process, struct Instance *instance);
// The process joined `instance` after the table was built. 0 or a negative Linux errno.
int kernel_mount_table_join(KernelMountTable *table, struct Instance *instance, KernelFiles *files);

#endif

#ifndef VMIA_SNAPSHOT_PREFLIGHT_H
#define VMIA_SNAPSHOT_PREFLIGHT_H

#include "snapshot.h"

// Decode one complete mount record with the same checks in the inspector and the worker.
int snapshot_read_mount(SnapshotReader *in, unsigned version, char *prefix, size_t capacity,
                        unsigned *flags, KernelFsSnapshot *fs);

// Read-only inventory. Nothing in this interface can open guest paths or launch a worker.
typedef struct SnapshotUse {
    struct SnapshotUse *next;
    const char *kind;
    unsigned pid, locks, object;
    int image;
    int fd;
    uint64_t dev, ino;
    char path[];
} SnapshotUse;

typedef struct {
    char prefix[sizeof(((KernelMount *)0)->prefix)];
    unsigned flags;
    KernelFsSnapshot fs;
    SnapshotUse *uses;
} SnapshotMount;

typedef struct {
    unsigned count, members;
    size_t bytes;
    int external_pages;
    SnapshotMount mounts[KERNEL_MOUNT_MAX];
    char root_source[1024]; // SNAPSHOT_ROOT_SOURCE of "/": where its pack can be fetched, or ""
} SnapshotInventory;

// Caller frees the inventory with snapshot_inventory_free. NULL for malformed, unsupported
// or over-budget input. This inspects mount dependencies, not page data or restore eligibility.
SnapshotInventory *snapshot_inventory(const struct SnapshotSource *source);
void snapshot_inventory_free(SnapshotInventory *inventory);

// pack_sha256 must come from snapshot_pack_digest on the actual pinned handle.
// Both inputs must remain pinned through execution, including all lazy reads.
// Returns a static explanation on refusal, NULL if the complete session can bind this pack.
const char *snapshot_handoff_check(const struct SnapshotSource *snapshot, const char pack_sha256[65],
                                   int read_only, const char *expected_sha256);
int snapshot_internal_fs(const char *kind);
// Whether the snapshot's root is a rootfs pack, alone (read-only) or under the private tmpfs, that
// its full SHA-256 names: 1 with the digest (lowercase hex) and *read_only, else 0 (a host
// directory, or a pack recorded only by its index). `vmia restore` finds such a root itself.
int snapshot_root_pack(const SnapshotInventory *inventory, char sha256[65], int *read_only);
int snapshot_pack_digest(const struct SnapshotSource *source, char hex[65]);

// Detect distinct recorded files that would alias as direct children under ASCII folding.
// Returns 1 with an example pair, 0 for no evidence, -1 if the check could not complete.
int snapshot_case_collision(const SnapshotMount *mount, const SnapshotUse **a, const SnapshotUse **b);

#endif

#ifndef VMIA_SNAPSHOT_PREFLIGHT_H
#define VMIA_SNAPSHOT_PREFLIGHT_H

#include "snapshot.h"

// Read-only inventory. Nothing in this interface can open guest paths or launch a worker.
typedef struct SnapshotUse {
    struct SnapshotUse *next;
    const char *kind;
    unsigned pid, locks, object;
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
    SnapshotMount mounts[KERNEL_MOUNT_MAX];
} SnapshotInventory;

// Caller frees the inventory with snapshot_inventory_free. NULL for malformed, unsupported
// or over-budget input. This inspects mount dependencies, not page data or restore eligibility.
SnapshotInventory *snapshot_inventory(const struct SnapshotSource *source);
void snapshot_inventory_free(SnapshotInventory *inventory);

// Detect distinct recorded files that would alias as direct children under ASCII folding.
// Returns 1 with an example pair, 0 for no evidence, -1 if the check could not complete.
int snapshot_case_collision(const SnapshotMount *mount, const SnapshotUse **a, const SnapshotUse **b);

#endif

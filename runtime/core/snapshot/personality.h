#ifndef VMIA_CORE_SNAPSHOT_PERSONALITY_H
#define VMIA_CORE_SNAPSHOT_PERSONALITY_H

// What a personality (core/personality.h) saves of a process and an instance beyond what core knows.
// A worker that can save its programs gives KernelSnapshotSave and KernelSnapshotRestore its table;
// without one, a program of a personality other than Linux is refused. The section and region
// numbers are the format's (snapshot.h, format.h), and what is in them the personality's.

#include "core/snapshot/snapshot.h"

// A run of a mapping, from an address asked about to `end`.
typedef struct KernelSnapshotPiece {
    uint64_t end;
    uint64_t offset;     // these two are the personality's own
    const void *backing;
    uint8_t kind;        // REGION_*: REGION_MEMORY for ordinary memory
    uint8_t has_pages;   // its pages follow: all that differ from what the restore maps
} KernelSnapshotPiece;

typedef struct KernelSnapshotPersonality {
    const struct KernelPtableSnapshot *table; // its parts of the process table (snapshot_process_table.h)

    // A loose process is saved although the format has no record for something of it: a descriptor
    // then as closed, a shared mapping as memory. A loose instance may have PID namespaces, and its
    // restore takes what a path gives now and does not hold it to the snapshot's CPU baseline.
    int (*loose_process)(const KernelProcess *process);
    int (*loose_instance)(const KernelProcess *process);

    // Whether `region` is its own to write, and then the piece of it at `from`: 1 or 0, the same
    // for every `from` in it. put_piece writes the record after its kind.
    int (*piece)(const KernelSnapshotSave *save, GuestRegion region, uint64_t from, KernelSnapshotPiece *out);
    void (*put_piece)(SnapshotWriter *out, GuestRegion region, const KernelSnapshotPiece *piece);
    // What the restore maps at the pages of a piece with pages; NULL when that cannot be said, and
    // the page is then saved whatever it holds.
    void *(*clean_open)(const KernelSnapshotSave *save, const KernelSnapshotPiece *piece, size_t page);
    const void *(*clean_page)(void *clean, uint64_t address);
    void (*clean_close)(void *clean);

    int (*save_objects)(KernelSnapshotSave *save, SnapshotWriter *out); // the instance's, before memory
    int (*save_process)(KernelSnapshotSave *save, SnapshotWriter *out); // the process's, after its threads

    int (*restore_region)(KernelSnapshotRestore *restore, SnapshotReader *in, uint8_t kind, GuestRegion *region);
    int (*restore_section)(KernelSnapshotRestore *restore, uint32_t type, unsigned version, SnapshotReader *in,
                           KernelTask *const *tasks, size_t task_count);
    // Every process that may name a restored object has done so.
    void (*restored)(struct Instance *instance, struct GuestMemory *memory);
} KernelSnapshotPersonality;

#endif

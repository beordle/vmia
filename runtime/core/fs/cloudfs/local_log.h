#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_LOCAL_LOG_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_LOCAL_LOG_H

// The write log of one machine (CloudfsLog, backend.h): a ring of records in memory that the instance's
// processes share and that a file beside the working files holds, so it is there after the last
// of them is killed, as the page cache has both. It survives no more than that, and says so.
//
// It keeps where the files changed, not the bytes, which are in the files. When the ring is full
// (the store has been away for long, or changes are many and scattered) it stops telling them apart: the
// next replay says CLOUDFS_CHANGE_ANY, and the reader compares the files with the version. So an append
// never waits, and never fails.

#include "core/fs/cloudfs/backend.h"

#include <stdatomic.h>

typedef struct {
    uint64_t position; // 0: never written
    uint64_t file, offset, length;
    uint32_t kind, unused;
} CloudfsLogSlot;

typedef struct {
    uint64_t magic, slots;
    _Atomic uint64_t head;     // the last position given
    _Atomic uint64_t tail;     // truncated up to here
    _Atomic uint64_t cut;      // no record at or before it changes
    _Atomic uint64_t lost;     // the last position that found no slot
    _Atomic uint64_t names_at; // the last CLOUDFS_CHANGE_NAMES
    CloudfsLogSlot ring[];
} CloudfsLocalLog;

enum { CLOUDFS_LOG_SLOTS = 8192 };
#define CLOUDFS_LOG_BYTES (sizeof(CloudfsLocalLog) + CLOUDFS_LOG_SLOTS * sizeof(CloudfsLogSlot))

// `memory`: CLOUDFS_LOG_BYTES of it, all zeros for a new log, or as a log left it. 0, or -LINUX_EIO for
// memory that holds no such log. Its appends are made one at a time (the caller's lock).
int cloudfs_local_log_init(CloudfsLog *log, void *memory);

#endif

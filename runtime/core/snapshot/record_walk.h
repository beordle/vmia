#ifndef ELF_RUNTIME_CORE_SNAPSHOT_RECORD_WALK_H
#define ELF_RUNTIME_CORE_SNAPSHOT_RECORD_WALK_H

// One description of a record's fields for both directions: a walk names each field once, and
// writes it (`out`) or reads it (`in`), so that what a snapshot saves and what a restore reads
// cannot drift apart. Exactly one of the two is set.

#include "core/snapshot/snapshot.h"

typedef struct SnapshotWalk {
    SnapshotWriter *out;
    SnapshotReader *in;
} SnapshotWalk;

static inline int snapshot_walk_error(const SnapshotWalk *walk) { return walk->out ? walk->out->error : walk->in->error; }

static inline void snapshot_walk_u8(SnapshotWalk *walk, uint8_t *value) {
    if (walk->out) snapshot_put_u8(walk->out, *value);
    else *value = snapshot_get_u8(walk->in);
}
static inline void snapshot_walk_u16(SnapshotWalk *walk, uint16_t *value) {
    if (walk->out) snapshot_put_u16(walk->out, *value);
    else *value = snapshot_get_u16(walk->in);
}
static inline void snapshot_walk_i16(SnapshotWalk *walk, int16_t *value) {
    if (walk->out) snapshot_put_u16(walk->out, (uint16_t)*value);
    else *value = (int16_t)snapshot_get_u16(walk->in);
}
static inline void snapshot_walk_u32(SnapshotWalk *walk, uint32_t *value) {
    if (walk->out) snapshot_put_u32(walk->out, *value);
    else *value = snapshot_get_u32(walk->in);
}
static inline void snapshot_walk_i32(SnapshotWalk *walk, int32_t *value) {
    if (walk->out) snapshot_put_u32(walk->out, (uint32_t)*value);
    else *value = (int32_t)snapshot_get_u32(walk->in);
}
static inline void snapshot_walk_i64(SnapshotWalk *walk, int64_t *value) {
    if (walk->out) snapshot_put_u64(walk->out, (uint64_t)*value);
    else *value = (int64_t)snapshot_get_u64(walk->in);
}
static inline void snapshot_walk_bytes(SnapshotWalk *walk, void *data, size_t size) {
    if (walk->out) snapshot_put_bytes(walk->out, data, size);
    else snapshot_get_bytes(walk->in, data, size);
}

#endif

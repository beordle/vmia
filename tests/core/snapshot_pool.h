#ifndef VMIA_TESTS_CORE_SNAPSHOT_POOL_H
#define VMIA_TESTS_CORE_SNAPSHOT_POOL_H

// A snapshot's memory (core/snapshot/pool.h) as a test needs it: written by a SnapshotPool, read back by a reader.

#include "core/snapshot/pool.h"
#include "core/snapshot/snapshot.h"

#include <stdlib.h>

enum { POOL_SECTION = 32 }; // where the payload of a stream's first section is: after the stream's header and its own

// The bytes of a pool, in a stream that holds only its section.
typedef struct {
    SnapshotBuffer stream;
    SnapshotMemorySource memory;
    SnapshotSource file; // the stream
    uint64_t size;       // of the section's payload
} PoolFile;

// Writes the pool and is done with it.
static inline int pool_file_write(PoolFile *file, SnapshotPool *pool) {
    *file = (PoolFile){0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &file->stream);
    int error = snapshot_pool_emit(pool, &writer);
    snapshot_writer_release(&writer);
    snapshot_pool_destroy(pool);
    if (error) return error;
    file->size = file->stream.size - POOL_SECTION;
    snapshot_source_memory_init(&file->file, &file->memory, file->stream.data, file->stream.size);
    return 0;
}

// `size` bytes, a group at a time from offset 0 on, and a reader of them. NULL when something fails.
static inline SnapshotPoolReader *pool_file_of(PoolFile *file, const unsigned char *bytes, size_t size) {
    *file = (PoolFile){0};
    SnapshotPool *pool = snapshot_pool_create(NULL);
    if (!pool) return NULL;
    for (size_t at = 0; at < size;) {
        size_t part = size - at < SNAPSHOT_POOL_GROUP ? size - at : SNAPSHOT_POOL_GROUP;
        uint64_t offset;
        if (snapshot_pool_put(pool, bytes + at, part, &offset) || offset != at) {
            snapshot_pool_destroy(pool);
            return NULL;
        }
        at += part;
    }
    SnapshotPoolReader *reader;
    if (pool_file_write(file, pool) || snapshot_pool_open(&file->file, POOL_SECTION, file->size, &reader)) return NULL;
    return reader;
}

// Bytes that do not compress, the same for the same `seed`.
static inline void pool_noise(unsigned char *bytes, size_t size, uint32_t seed) {
    uint32_t x = seed * 2654435761u | 1;
    for (size_t i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        bytes[i] = (unsigned char)(x >> 11);
    }
}

#endif

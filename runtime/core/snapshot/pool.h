#ifndef ELF_RUNTIME_CORE_SNAPSHOT_POOL_H
#define ELF_RUNTIME_CORE_SNAPSHOT_POOL_H

// The memory of a snapshot (refactor/43-lazy-snapshot-cos.md, section 5.3): one run of bytes, which the tables of
// the processes' cold pages (SNAPSHOT_COLD_PAGES) name by offset, stored in groups of one size, each compressed on
// its own. A group is what a reader decodes at once: large enough to compress well, small enough to be brought for
// one page of it.
//
// The section (SNAPSHOT_POOL): u32 bytes of a group, u32 number of groups; a u32 for each group, its stored length
// with its codec (codec.h) in the top 2 bits; then what is stored of them, one after another. The codec
// SNAPSHOT_POOL_SAME stores nothing: the group is the earlier one whose number stands in the length's place.

#include "core/snapshot/codec.h"
#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>

struct SnapshotWriter;
struct SnapshotSpool;

enum {
    SNAPSHOT_POOL_SAME = 3,
    SNAPSHOT_POOL_LENGTH = (1 << 30) - 1, // of the index's u32
    // A worker's group: one run of pages of a save, and what LZ4 looks back over.
    SNAPSHOT_POOL_GROUP = 1 << 16,
    SNAPSHOT_POOL_GROUP_MOST = 1 << 22,
};

// ---- Taking a snapshot. One thread at a time. ----------------------------------------------------

typedef struct SnapshotPool SnapshotPool;

// With a spool (snapshot.h), what is stored waits there, but the last 64 KiB. NULL without memory.
SnapshotPool *snapshot_pool_create(const struct SnapshotSpool *spool);
void snapshot_pool_destroy(SnapshotPool *pool);
// Adds up to a group of pages: where they are, into *offset. They lie in one group.
int snapshot_pool_put(SnapshotPool *pool, const void *pages, size_t size, uint64_t *offset);
// Ends the group begun, so that what comes next is grouped as it would be in a pool of its own: two processes
// with the same memory then have the same groups, which are stored once.
int snapshot_pool_align(SnapshotPool *pool);
// Takes over the groups of another pool, `section` its section's payload: what was at offset 0 there is at *base.
int snapshot_pool_adopt(SnapshotPool *pool, const void *section, size_t size, uint64_t *base);
// Whether anything was put.
int snapshot_pool_empty(const SnapshotPool *pool);
// Writes the section. Nothing can be put afterwards.
int snapshot_pool_emit(SnapshotPool *pool, struct SnapshotWriter *out);

// ---- Reading one. Any thread. --------------------------------------------------------------------

typedef struct SnapshotPoolReader SnapshotPoolReader;

// The pool whose section's payload is [offset, offset + size) of `file`, which must stay readable as long as the
// pool is. The caller has the first reference. 0 or a negative Linux errno.
int snapshot_pool_open(const SnapshotSource *file, uint64_t offset, uint64_t size, SnapshotPoolReader **pool);
SnapshotPoolReader *snapshot_pool_retain(SnapshotPoolReader *pool);
void snapshot_pool_release(SnapshotPoolReader *pool);
// Its bytes, decoded: a source as long as the pool.
const SnapshotSource *snapshot_pool_source(const SnapshotPoolReader *pool);
// Where its section's payload is in the file.
void snapshot_pool_place(const SnapshotPoolReader *pool, uint64_t *offset, uint64_t *size);
// Lets go of the groups it keeps decoded for the next read of them.
void snapshot_pool_trim(SnapshotPoolReader *pool);
// Has every read from now on noted in `trace` (lazy.h), which must live as long as the pool.
void snapshot_pool_trace(SnapshotPoolReader *pool, SnapshotSourceTrace *trace);

#endif

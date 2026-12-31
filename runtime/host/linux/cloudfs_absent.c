// The map of absent pieces (cloudfs_absent.h): a table of spans, each in one of the PROBES places its key
// leads to. A span whose pieces are all present is free.

#include "host/linux/cloudfs_absent.h"
#include "core/linux_errno.h"

enum { PROBES = 32, BLOCK = 4096 };

static CloudfsSpan *place(CloudfsAbsent *map, uint64_t inode, uint64_t index, unsigned probe) {
    uint64_t key = (inode * UINT64_C(0x9e3779b97f4a7c15)) ^ (index * UINT64_C(0xc2b2ae3d27d4eb4f));
    return &map->spans[((key ^ key >> 29) + probe) % CLOUDFS_SPANS];
}

static int empty(CloudfsSpan *span) {
    for (unsigned i = 0; i < CLOUDFS_SPAN_WORDS; ++i)
        if (atomic_load_explicit(&span->absent[i], memory_order_relaxed)) return 0;
    return 1;
}

static CloudfsSpan *find(CloudfsAbsent *map, uint64_t inode, uint64_t index) {
    for (unsigned probe = 0; probe < PROBES; ++probe) {
        CloudfsSpan *span = place(map, inode, index, probe);
        if (atomic_load_explicit(&span->inode, memory_order_acquire) == inode &&
            atomic_load_explicit(&span->index, memory_order_relaxed) == index)
            return span;
    }
    return NULL;
}

uint64_t cloudfs_absent_next(CloudfsAbsent *map, uint64_t inode, uint64_t first, uint64_t last, CloudfsSpan **out) {
    if (!atomic_load_explicit(&map->count, memory_order_acquire)) return CLOUDFS_NO_PIECE;
    for (uint64_t index = first / CLOUDFS_SPAN_PIECES; index <= last / CLOUDFS_SPAN_PIECES; ++index) {
        CloudfsSpan *span = find(map, inode, index);
        const uint64_t start = index * CLOUDFS_SPAN_PIECES;
        for (uint64_t piece = first > start ? first : start; span && piece <= last && piece < start + CLOUDFS_SPAN_PIECES; ++piece)
            if (cloudfs_piece_get(span->absent, piece)) {
                if (out) *out = span;
                return piece;
            }
    }
    return CLOUDFS_NO_PIECE;
}

uint64_t cloudfs_absent_bytes(CloudfsAbsent *map, uint64_t inode, uint64_t size) {
    uint64_t sum = 0;
    if (!size || !atomic_load(&map->count)) return 0;
    for (uint64_t piece = 0, last = cloudfs_piece(size - 1);
         piece <= last && (piece = cloudfs_absent_next(map, inode, piece, last, NULL)) != CLOUDFS_NO_PIECE; ++piece) {
        const uint64_t left = size - piece * CLOUDFS_PIECE;
        sum += left < CLOUDFS_PIECE ? (left + BLOCK - 1) / BLOCK * BLOCK : CLOUDFS_PIECE;
    }
    return sum;
}

uint64_t cloudfs_absent_id(CloudfsAbsent *map, uint64_t inode, uint64_t size) {
    CloudfsSpan *span;
    return size && cloudfs_absent_next(map, inode, 0, cloudfs_piece(size - 1), &span) != CLOUDFS_NO_PIECE ? atomic_load(&span->id) : 0;
}

int cloudfs_absent_mark(CloudfsAbsent *map, uint64_t inode, uint64_t id, uint64_t piece) {
    const uint64_t index = piece / CLOUDFS_SPAN_PIECES;
    CloudfsSpan *span = find(map, inode, index);
    // One of this key without an absent piece may be of another file that had the number.
    if (!span || empty(span)) {
        for (unsigned probe = 0; !span && probe < PROBES; ++probe)
            if (empty(place(map, inode, index, probe))) span = place(map, inode, index, probe);
        if (!span) return -LINUX_ENOSPC;
        for (unsigned i = 0; i < CLOUDFS_SPAN_WORDS; ++i) {
            atomic_store(&span->wanted[i], 0);
            atomic_store(&span->failed[i], 0);
        }
        atomic_store(&span->index, index);
        atomic_store(&span->id, id);
        atomic_store(&span->inode, inode);
    }
    if (cloudfs_piece_get(span->absent, piece)) return 0;
    cloudfs_piece_set(span->absent, piece, 1);
    atomic_fetch_add(&map->count, 1);
    return 0;
}

void cloudfs_absent_clear(CloudfsAbsent *map, uint64_t inode, uint64_t piece) {
    CloudfsSpan *span = find(map, inode, piece / CLOUDFS_SPAN_PIECES);
    if (!span) return;
    cloudfs_piece_set(span->wanted, piece, 0);
    cloudfs_piece_set(span->failed, piece, 0);
    if (!cloudfs_piece_get(span->absent, piece)) return;
    cloudfs_piece_set(span->absent, piece, 0);
    atomic_fetch_sub(&map->count, 1);
}

void cloudfs_absent_forget(CloudfsAbsent *map, uint64_t inode, uint64_t first) {
    if (!atomic_load(&map->count)) return;
    for (size_t i = 0; i < CLOUDFS_SPANS; ++i) {
        CloudfsSpan *span = &map->spans[i];
        if (atomic_load_explicit(&span->inode, memory_order_relaxed) != inode || empty(span)) continue;
        const uint64_t start = atomic_load(&span->index) * CLOUDFS_SPAN_PIECES;
        for (uint64_t piece = first > start ? first : start; piece < start + CLOUDFS_SPAN_PIECES; ++piece)
            cloudfs_absent_clear(map, inode, piece);
    }
}

void cloudfs_absent_adopt(CloudfsAbsent *map) {
    uint64_t count = 0;
    for (size_t i = 0; i < CLOUDFS_SPANS; ++i)
        for (unsigned word = 0; word < CLOUDFS_SPAN_WORDS; ++word) {
            count += (uint64_t)__builtin_popcountll(atomic_load_explicit(&map->spans[i].absent[word], memory_order_relaxed));
            // Written only where there is something, so that an unused table takes no memory.
            if (atomic_load_explicit(&map->spans[i].wanted[word], memory_order_relaxed)) atomic_store(&map->spans[i].wanted[word], 0);
            if (atomic_load_explicit(&map->spans[i].failed[word], memory_order_relaxed)) atomic_store(&map->spans[i].failed[word], 0);
        }
    atomic_store(&map->count, count);
}

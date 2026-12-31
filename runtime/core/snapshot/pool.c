#include "core/snapshot/pool.h"

#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { HEAD = 8 }; // of the section: the size of a group and their number

static uint32_t get32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(unsigned char *p, uint32_t value) {
    for (int i = 0; i < 4; ++i) p[i] = (unsigned char)(value >> (8 * i));
}

static uint32_t group_word(unsigned codec, uint32_t length) { return (uint32_t)codec << 30 | length; }
static unsigned word_codec(uint32_t word) { return word >> 30; }
static uint32_t word_length(uint32_t word) { return word & SNAPSHOT_POOL_LENGTH; }

// ---- Taking a snapshot ---------------------------------------------------------------------------

enum { BLOCK = SNAPSHOT_POOL_GROUP }; // what is stored waits in blocks, so that no buffer of a large snapshot is ever grown

// A group that is stored: `hash` finds one with the same bytes.
typedef struct {
    uint64_t hash; // 0: no group
    uint32_t group, block, offset;
} Stored;

struct SnapshotPool {
    const SnapshotSpool *spool;
    unsigned char *open; // the group begun, `used` of it; NULL until there is one
    uint32_t used;
    unsigned char *packed; // room for a compressed group
    uint32_t *words;       // of the ended groups: the index
    size_t count, capacity;
    unsigned char **blocks; // NULL: in the spool, as the part of the same number
    uint32_t *block_used;
    size_t block_count, block_capacity;
    unsigned char *back; // room for a block that is read back
    uint64_t stored;     // in all blocks
    Stored *slots;
    size_t slot_mask, slot_count;
};

SnapshotPool *snapshot_pool_create(const SnapshotSpool *spool) {
    SnapshotPool *pool = calloc(1, sizeof(*pool));
    if (pool) pool->spool = spool;
    return pool;
}

void snapshot_pool_destroy(SnapshotPool *pool) {
    if (!pool) return;
    for (size_t i = 0; i < pool->block_count; ++i) free(pool->blocks[i]);
    free(pool->blocks);
    free(pool->block_used);
    free(pool->back);
    free(pool->words);
    free(pool->slots);
    free(pool->packed);
    free(pool->open);
    free(pool);
}

int snapshot_pool_empty(const SnapshotPool *pool) { return !pool->count && !pool->used; }

// `size` bytes of a block, until the next call. NULL, and why in *error.
static const unsigned char *block_bytes(SnapshotPool *pool, size_t block, uint32_t offset, uint32_t size, int *error) {
    if (pool->blocks[block]) return pool->blocks[block] + offset;
    if (!pool->back && !(pool->back = malloc(BLOCK))) {
        *error = -LINUX_ENOMEM;
        return NULL;
    }
    *error = pool->spool->read(pool->spool->context, (uint32_t)block, offset, pool->back, size);
    return *error ? NULL : pool->back;
}

// Begins a block. The last one goes to the spool, where there is one, and its room to the new one.
static int block_begin(SnapshotPool *pool) {
    if (pool->block_count == pool->block_capacity) {
        size_t capacity = pool->block_capacity ? pool->block_capacity * 2 : 64;
        unsigned char **blocks = realloc(pool->blocks, capacity * sizeof(*blocks));
        if (!blocks) return -LINUX_ENOMEM;
        pool->blocks = blocks;
        uint32_t *used = realloc(pool->block_used, capacity * sizeof(*used));
        if (!used) return -LINUX_ENOMEM;
        pool->block_used = used;
        pool->block_capacity = capacity;
    }
    unsigned char *room = NULL;
    size_t last = pool->block_count - 1;
    if (!pool->spool && pool->block_count) {
        unsigned char *fits = realloc(pool->blocks[last], pool->block_used[last]);
        if (fits) pool->blocks[last] = fits;
    } else if (pool->block_count) {
        int error = pool->spool->keep(pool->spool->context, pool->blocks[last], pool->block_used[last]);
        if (error) return error;
        room = pool->blocks[last];
        pool->blocks[last] = NULL;
    }
    if (!room && !(room = malloc(BLOCK))) return -LINUX_ENOMEM;
    pool->blocks[pool->block_count] = room;
    pool->block_used[pool->block_count++] = 0;
    return 0;
}

static uint64_t hash_of(const unsigned char *bytes, uint32_t size) {
    uint64_t hash = UINT64_C(0x9e3779b97f4a7c15) ^ size;
    uint32_t i = 0;
    for (uint64_t word; i + 8 <= size; i += 8) {
        memcpy(&word, bytes + i, 8);
        hash = (hash ^ word) * UINT64_C(0xff51afd7ed558ccd);
        hash ^= hash >> 32;
    }
    for (; i < size; ++i) hash = (hash ^ bytes[i]) * UINT64_C(0x100000001b3);
    return hash ? hash : 1;
}

static int slots_grow(SnapshotPool *pool) {
    size_t capacity = pool->slots ? (pool->slot_mask + 1) * 2 : 1024;
    Stored *slots = calloc(capacity, sizeof(*slots));
    if (!slots) return -LINUX_ENOMEM;
    for (size_t i = 0; pool->slots && i <= pool->slot_mask; ++i) {
        if (!pool->slots[i].hash) continue;
        size_t at = (size_t)pool->slots[i].hash & (capacity - 1);
        while (slots[at].hash) at = (at + 1) & (capacity - 1);
        slots[at] = pool->slots[i];
    }
    free(pool->slots);
    pool->slots = slots;
    pool->slot_mask = capacity - 1;
    return 0;
}

// Adds a whole group, compressed as `word` says.
static int group_add(SnapshotPool *pool, uint32_t word, const unsigned char *bytes) {
    int error = 0;
    if (pool->count == pool->capacity) {
        size_t capacity = pool->capacity ? pool->capacity * 2 : 256;
        uint32_t *words = realloc(pool->words, capacity * sizeof(*words));
        if (!words) return -LINUX_ENOMEM;
        pool->words = words;
        pool->capacity = capacity;
    }
    if (pool->count >= SNAPSHOT_POOL_LENGTH) return -LINUX_EFBIG;
    if ((!pool->slots || (pool->slot_count + 1) * 2 > pool->slot_mask + 1) && (error = slots_grow(pool))) return error;
    uint32_t size = word_length(word);
    uint64_t hash = hash_of(bytes, size);
    size_t at = (size_t)hash & pool->slot_mask;
    for (; pool->slots[at].hash; at = (at + 1) & pool->slot_mask) {
        const Stored *had = &pool->slots[at];
        if (had->hash != hash || pool->words[had->group] != word) continue;
        const unsigned char *same = block_bytes(pool, had->block, had->offset, size, &error);
        if (!same) return error;
        if (memcmp(same, bytes, size)) continue;
        pool->words[pool->count++] = group_word(SNAPSHOT_POOL_SAME, had->group);
        return 0;
    }
    if ((!pool->block_count || BLOCK - pool->block_used[pool->block_count - 1] < size) && (error = block_begin(pool)))
        return error;
    uint32_t block = (uint32_t)(pool->block_count - 1), offset = pool->block_used[block];
    memcpy(pool->blocks[block] + offset, bytes, size);
    pool->block_used[block] += size;
    pool->stored += size;
    pool->slots[at] = (Stored){.hash = hash, .group = (uint32_t)pool->count, .block = block, .offset = offset};
    ++pool->slot_count;
    pool->words[pool->count++] = word;
    return 0;
}

int snapshot_pool_align(SnapshotPool *pool) {
    if (!pool->used) return 0;
    memset(pool->open + pool->used, 0, SNAPSHOT_POOL_GROUP - pool->used);
    size_t size;
    int packed = !snapshot_lz4_compress(pool->open, SNAPSHOT_POOL_GROUP, pool->packed, SNAPSHOT_POOL_GROUP - 1, &size);
    int error = packed ? group_add(pool, group_word(SNAPSHOT_CODEC_LZ4, (uint32_t)size), pool->packed)
                       : group_add(pool, group_word(SNAPSHOT_CODEC_RAW, SNAPSHOT_POOL_GROUP), pool->open);
    if (!error) pool->used = 0;
    return error;
}

int snapshot_pool_put(SnapshotPool *pool, const void *pages, size_t size, uint64_t *offset) {
    if (!size || size > SNAPSHOT_POOL_GROUP) return -LINUX_EINVAL;
    if (size > SNAPSHOT_POOL_GROUP - pool->used) {
        int error = snapshot_pool_align(pool);
        if (error) return error;
    }
    if (!pool->open && !(pool->open = malloc(SNAPSHOT_POOL_GROUP))) return -LINUX_ENOMEM;
    if (!pool->packed && !(pool->packed = malloc(SNAPSHOT_POOL_GROUP))) return -LINUX_ENOMEM;
    memcpy(pool->open + pool->used, pages, size);
    *offset = (uint64_t)pool->count * SNAPSHOT_POOL_GROUP + pool->used;
    pool->used += (uint32_t)size;
    return 0;
}

int snapshot_pool_adopt(SnapshotPool *pool, const void *section, size_t size, uint64_t *base) {
    const unsigned char *head = section;
    int error = snapshot_pool_align(pool);
    if (error) return error;
    uint32_t first = (uint32_t)pool->count;
    *base = (uint64_t)first * SNAPSHOT_POOL_GROUP;
    if (size < HEAD || get32(head) != SNAPSHOT_POOL_GROUP) return -LINUX_EINVAL;
    uint32_t count = get32(head + 4);
    if (count > (size - HEAD) / 4) return -LINUX_EINVAL;
    const unsigned char *bytes = head + HEAD + (size_t)count * 4;
    size_t left = size - HEAD - (size_t)count * 4;
    for (uint32_t i = 0; i < count && !error; ++i) {
        uint32_t word = get32(head + HEAD + (size_t)i * 4), length = word_length(word);
        if (word_codec(word) == SNAPSHOT_POOL_SAME) {
            if (length >= i) return -LINUX_EINVAL;
            // The one it names may itself have been stored by an earlier process.
            word = pool->words[first + length];
            if (word_codec(word) != SNAPSHOT_POOL_SAME) word = group_word(SNAPSHOT_POOL_SAME, first + length);
            if (pool->count == pool->capacity) {
                uint32_t *words = realloc(pool->words, pool->capacity * 2 * sizeof(*words));
                if (!words) return -LINUX_ENOMEM;
                pool->words = words;
                pool->capacity *= 2;
            }
            pool->words[pool->count++] = word;
            continue;
        }
        if (!length || length > SNAPSHOT_POOL_GROUP || length > left ||
            (word_codec(word) == SNAPSHOT_CODEC_RAW && length != SNAPSHOT_POOL_GROUP))
            return -LINUX_EINVAL;
        error = group_add(pool, word, bytes);
        bytes += length;
        left -= length;
    }
    return error ? error : left ? -LINUX_EINVAL : 0;
}

int snapshot_pool_emit(SnapshotPool *pool, SnapshotWriter *out) {
    int error = snapshot_pool_align(pool);
    if (error) return error;
    unsigned char head[HEAD];
    put32(head, SNAPSHOT_POOL_GROUP);
    put32(head + 4, (uint32_t)pool->count);
    snapshot_section_header(out, SNAPSHOT_POOL, SNAPSHOT_REQUIRED, HEAD + (uint64_t)pool->count * 4 + pool->stored);
    snapshot_section_chunk(out, head, sizeof(head));
    unsigned char words[1024];
    for (size_t i = 0; i < pool->count;) {
        size_t n = 0;
        for (; n < sizeof(words) / 4 && i < pool->count; ++n, ++i) put32(words + n * 4, pool->words[i]);
        snapshot_section_chunk(out, words, n * 4);
    }
    for (size_t i = 0; i < pool->block_count && !out->error && !error; ++i) {
        const unsigned char *bytes = block_bytes(pool, i, 0, pool->block_used[i], &error);
        if (!bytes) break;
        if (!pool->blocks[i]) pool->spool->drop(pool->spool->context, (uint32_t)i);
        snapshot_section_chunk(out, bytes, pool->block_used[i]);
        free(pool->blocks[i]);
        pool->blocks[i] = NULL;
        pool->block_used[i] = 0;
    }
    return error ? error : out->error;
}

// ---- Reading one ---------------------------------------------------------------------------------

enum { DECODED = 8 }; // groups kept: several parts of one are wanted by turns, by several threads

typedef struct {
    uint64_t at; // in the section
    uint32_t word;
} Group;

struct SnapshotPoolReader {
    atomic_uint references;
    SnapshotSource file; // the pool's section, of what the snapshot is read from
    uint64_t file_offset, file_size;
    SnapshotSource source;
    Group *groups;
    uint32_t group, count;
    KernelMutex lock; // of what follows
    struct {
        unsigned char *bytes;
        uint32_t number;
        uint64_t used;
    } decoded[DECODED];
    uint64_t clock;
    SnapshotSourceTrace *trace;
};

static int section_read(const SnapshotPoolReader *pool, uint64_t offset, size_t size, void *out) {
    return pool->file.read(pool->file.context, pool->file_offset + offset, size, out);
}

// `stored`: what is stored of it, or NULL to read that.
static int group_decode(const SnapshotPoolReader *pool, uint32_t number, const unsigned char *stored, unsigned char *out) {
    const Group *group = &pool->groups[number];
    uint32_t size = word_length(group->word);
    if (!stored && word_codec(group->word) == SNAPSHOT_CODEC_RAW) return section_read(pool, group->at, size, out);
    unsigned char *read = NULL;
    if (!stored) {
        if (!(read = malloc(size))) return -LINUX_ENOMEM;
        int error = section_read(pool, group->at, size, read);
        if (error) {
            free(read);
            return error;
        }
        stored = read;
    }
    int error = snapshot_decode(word_codec(group->word), stored, size, out, pool->group);
    free(read);
    return error;
}

// Copies a part of a group that is kept decoded. 0 when it is not.
static int decoded_copy(SnapshotPoolReader *pool, uint32_t number, uint32_t from, size_t size, unsigned char *out) {
    for (int i = 0; i < DECODED; ++i) {
        if (!pool->decoded[i].bytes || pool->decoded[i].number != number) continue;
        memcpy(out, pool->decoded[i].bytes + from, size);
        pool->decoded[i].used = ++pool->clock;
        return 1;
    }
    return 0;
}

static int part_read(SnapshotPoolReader *pool, uint32_t number, const unsigned char *stored, uint32_t from, size_t size,
                     unsigned char *out) {
    kernel_mutex_lock(&pool->lock);
    int had = decoded_copy(pool, number, from, size, out);
    kernel_mutex_unlock(&pool->lock);
    if (had) return 0;
    if (size == pool->group) return group_decode(pool, number, stored, out); // all of it: nobody else needs it soon
    unsigned char *bytes = malloc(pool->group);
    if (!bytes) return -LINUX_ENOMEM;
    int error = group_decode(pool, number, stored, bytes);
    if (error) {
        free(bytes);
        return error;
    }
    memcpy(out, bytes + from, size);
    kernel_mutex_lock(&pool->lock);
    int oldest = 0;
    for (int i = 0; i < DECODED; ++i) {
        if (pool->decoded[i].bytes && pool->decoded[i].number == number) { // another thread was first
            oldest = i;
            break;
        }
        if (pool->decoded[i].used < pool->decoded[oldest].used) oldest = i;
    }
    unsigned char *old = pool->decoded[oldest].bytes;
    pool->decoded[oldest].bytes = bytes;
    pool->decoded[oldest].number = number;
    pool->decoded[oldest].used = ++pool->clock;
    kernel_mutex_unlock(&pool->lock);
    free(old);
    return 0;
}

// What is stored of groups that follow one another lies together: of a read of several, it is read at once.
enum { SPAN_MOST = SNAPSHOT_POOL_GROUP_MOST };
typedef struct {
    unsigned char *bytes; // from `at` of the section; NULL: each group is read on its own
    uint64_t at;
    uint32_t end; // the group it does not reach
} Span;

static int span_read(const SnapshotPoolReader *pool, uint32_t number, uint32_t last, Span *span) {
    free(span->bytes);
    *span = (Span){.end = last + 1};
    uint64_t end = 0;
    unsigned stored = 0;
    for (uint32_t i = number; i <= last; ++i) {
        const Group *group = &pool->groups[i];
        if (word_codec(group->word) == SNAPSHOT_POOL_SAME) continue;
        if (!stored) span->at = group->at;
        if (group->at + word_length(group->word) - span->at > SPAN_MOST) {
            span->end = i;
            break;
        }
        end = group->at + word_length(group->word);
        ++stored;
    }
    if (stored < 2 || !(span->bytes = malloc((size_t)(end - span->at)))) return 0;
    return section_read(pool, span->at, (size_t)(end - span->at), span->bytes);
}

static int pool_read(void *context, uint64_t offset, size_t size, void *out) {
    SnapshotPoolReader *pool = context;
    if (offset > pool->source.size || size > pool->source.size - offset) return -LINUX_EINVAL;
    if (pool->trace) snapshot_source_trace_note(pool->trace, offset, size);
    unsigned char *to = out;
    Span span = {0};
    int error = 0;
    while (size && !error) {
        uint32_t number = (uint32_t)(offset / pool->group), from = (uint32_t)(offset % pool->group);
        uint32_t last = (uint32_t)((offset + size - 1) / pool->group);
        size_t part = pool->group - from < size ? pool->group - from : size;
        if (number >= span.end && number < last && (error = span_read(pool, number, last, &span))) break;
        const Group *group = &pool->groups[number];
        const unsigned char *stored = NULL;
        if (word_codec(group->word) == SNAPSHOT_POOL_SAME) number = word_length(group->word);
        else if (span.bytes && number < span.end) stored = span.bytes + (group->at - span.at);
        error = part_read(pool, number, stored, from, part, to);
        offset += part;
        to += part;
        size -= part;
    }
    free(span.bytes);
    return error;
}

static int index_read(SnapshotPoolReader *pool) {
    unsigned char head[HEAD];
    if (pool->file_size < HEAD) return -LINUX_EINVAL;
    int error = section_read(pool, 0, HEAD, head);
    if (error) return error;
    pool->group = get32(head);
    pool->count = get32(head + 4);
    if (!pool->group || pool->group > SNAPSHOT_POOL_GROUP_MOST || pool->group & (pool->group - 1) ||
        pool->count > (pool->file_size - HEAD) / 4)
        return -LINUX_EINVAL;
    if (!pool->count) return 0;
    size_t size = (size_t)pool->count * 4;
    unsigned char *words = calloc(pool->count, 4);
    pool->groups = calloc(pool->count, sizeof(*pool->groups));
    if (!words || !pool->groups) {
        free(words);
        return -LINUX_ENOMEM;
    }
    error = section_read(pool, HEAD, size, words);
    uint64_t at = HEAD + (uint64_t)size;
    for (uint32_t i = 0; i < pool->count && !error; ++i) {
        uint32_t word = get32(words + (size_t)i * 4), length = word_length(word);
        pool->groups[i] = (Group){at, word};
        if (word_codec(word) == SNAPSHOT_POOL_SAME) {
            if (length >= i || word_codec(pool->groups[length].word) == SNAPSHOT_POOL_SAME) error = -LINUX_EINVAL;
            continue;
        }
        if (!length || length > pool->group || length > pool->file_size - at ||
            (word_codec(word) == SNAPSHOT_CODEC_RAW && length != pool->group))
            error = -LINUX_EINVAL;
        at += length;
    }
    free(words);
    return error;
}

int snapshot_pool_open(const SnapshotSource *file, uint64_t offset, uint64_t size, SnapshotPoolReader **out) {
    *out = NULL;
    if (!file || !file->read || offset > file->size || size > file->size - offset) return -LINUX_EINVAL;
    SnapshotPoolReader *pool = calloc(1, sizeof(*pool));
    if (!pool) return -LINUX_ENOMEM;
    pool->file = *file;
    pool->file_offset = offset;
    pool->file_size = size;
    int error = index_read(pool);
    if (error) {
        free(pool->groups);
        free(pool);
        return error;
    }
    atomic_init(&pool->references, 1);
    kernel_mutex_init(&pool->lock);
    pool->source = (SnapshotSource){.size = (uint64_t)pool->count * pool->group, .read = pool_read, .context = pool};
    *out = pool;
    return 0;
}

SnapshotPoolReader *snapshot_pool_retain(SnapshotPoolReader *pool) {
    if (pool) atomic_fetch_add_explicit(&pool->references, 1, memory_order_relaxed);
    return pool;
}

void snapshot_pool_release(SnapshotPoolReader *pool) {
    if (!pool || atomic_fetch_sub_explicit(&pool->references, 1, memory_order_acq_rel) != 1) return;
    for (int i = 0; i < DECODED; ++i) free(pool->decoded[i].bytes);
    kernel_mutex_destroy(&pool->lock);
    free(pool->groups);
    free(pool);
}

void snapshot_pool_trim(SnapshotPoolReader *pool) {
    if (!pool) return;
    kernel_mutex_lock(&pool->lock);
    for (int i = 0; i < DECODED; ++i) {
        free(pool->decoded[i].bytes);
        pool->decoded[i].bytes = NULL;
        pool->decoded[i].used = 0;
    }
    kernel_mutex_unlock(&pool->lock);
}

const SnapshotSource *snapshot_pool_source(const SnapshotPoolReader *pool) { return &pool->source; }

void snapshot_pool_place(const SnapshotPoolReader *pool, uint64_t *offset, uint64_t *size) {
    *offset = pool->file_offset;
    *size = pool->file_size;
}

void snapshot_pool_trace(SnapshotPoolReader *pool, SnapshotSourceTrace *trace) { pool->trace = trace; }

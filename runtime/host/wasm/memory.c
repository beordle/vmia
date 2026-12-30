// WebAssembly linear-memory 64 KiB chunk pool and table recycler backing host/nommu/paged_space.h.
//
// One pool for the whole module, and in vmia-mt.wasm several workers reach it at once (each runs
// other guest processes; after a fork two of them hold the same chunks). pool_lock owns the free
// stack and the recycled tables; holders and chunk_bits change by atomics, as a chunk's count is
// two processes' and eight chunks share a byte of bits. dirty[] needs neither: a chunk is written
// only while one process holds it alone (a shared one is copied first).

#include "host/wasm/memory.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "host/nommu/memory_object.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    PAGE = 4096,
    PAGES = WASM_CHUNK_BYTES / PAGE,
    GROW_CHUNKS = 16,                             // 1 MiB
    MEMORY_CHUNKS = 1 << (32 - WASM_CHUNK_SHIFT), // max chunks in wasm32 linear memory
    WASM_HIGH_BAND_SHIFT = 26,                    // 64 MiB sparse high bands
    RO_DEDUP_SLOTS = 16384,                       // 256 KiB open-addressing table for 64 KiB RO chunks
};
_Static_assert(PAGES <= 16, "a chunk's dirty bits are 16");
_Static_assert((RO_DEDUP_SLOTS & (RO_DEDUP_SLOTS - 1)) == 0, "RO_DEDUP_SLOTS must be power of two");

typedef struct {
    uint64_t hash;
    uintptr_t chunk;
} RoDedupEntry;

static uint16_t dirty[MEMORY_CHUNKS];
static uint32_t holders[MEMORY_CHUNKS];
static uint8_t chunk_bits[MEMORY_CHUNKS / 8];
#ifdef __wasm_atomics__
static uint8_t dedup_quarantine_bits[MEMORY_CHUNKS / 8];
#endif
static uint16_t ro_slot[MEMORY_CHUNKS]; // 0 = not indexed; else (slot + 1) in ro_table
static RoDedupEntry ro_table[RO_DEDUP_SLOTS];
static KernelMutex ro_lock;
static uint64_t stat_total_chunks;
static uint64_t stat_table_bytes;
static uint64_t stat_dedup_hits;
static uint64_t stat_dedup_indexed;
static uint64_t stat_dedup_gen;
static uintptr_t *free_chunks;
static size_t free_count, free_capacity;
static uintptr_t *quarantine_chunks;
static size_t quarantine_count;
#ifdef __wasm_atomics__
static size_t quarantine_capacity;
#endif
static KernelMutex pool_lock; // free_chunks, quarantine_chunks and pooled_tables

static size_t number(uintptr_t chunk) { return chunk >> WASM_CHUNK_SHIFT; }

static int lent(uintptr_t slot) {
    uint8_t bits = __atomic_load_n(&chunk_bits[number(slot) / 8], __ATOMIC_ACQUIRE);
    return (slot & (WASM_CHUNK_BYTES - 1)) || !(bits >> (number(slot) % 8) & 1);
}

// With pool_lock held.
static int pool_chunk_locked(uintptr_t chunk) {
    if (free_count == free_capacity) {
        size_t capacity = free_capacity ? 2 * free_capacity : 256;
        uintptr_t *grown = realloc(free_chunks, capacity * sizeof *grown);
        if (!grown) return -1;
        free_chunks = grown, free_capacity = capacity;
    }
    free_chunks[free_count++] = chunk;
    return 0;
}

enum { WASM_PAGE = 65536 };

extern unsigned char __heap_end; // the linker's: the end of the memory the module asks for itself
static size_t made_with;         // the pages beyond that end that the memory was made with
static _Atomic size_t made_used; // of those beyond the module's own, how many are given out

// Before every other constructor, and before the C library's allocator can grow the memory.
__attribute__((constructor(1))) static void see_what_memory_was_made_with(void) {
    size_t own = ((uintptr_t)&__heap_end + WASM_PAGE - 1) / WASM_PAGE;
    made_with = __builtin_wasm_memory_size(0) - own;
}

void *wasm_memory_fresh(size_t bytes) {
    size_t pages = bytes / WASM_PAGE + (bytes % WASM_PAGE != 0);
    size_t used = atomic_load_explicit(&made_used, memory_order_relaxed);
    while (pages <= made_with - used)
        if (atomic_compare_exchange_weak_explicit(&made_used, &used, used + pages, memory_order_relaxed,
                                                  memory_order_relaxed))
            return (void *)((((uintptr_t)&__heap_end + WASM_PAGE - 1) / WASM_PAGE + used) * WASM_PAGE);
    size_t old = __builtin_wasm_memory_grow(0, pages);
    return old == (size_t)-1 ? NULL : (void *)(old * WASM_PAGE);
}

static int pool_chunk(uintptr_t chunk) {
    kernel_mutex_lock(&pool_lock);
    int result = pool_chunk_locked(chunk);
    kernel_mutex_unlock(&pool_lock);
    return result;
}

static uintptr_t fresh_chunk_locked(void) {
    if (!free_count) {
        int count = GROW_CHUNKS;
        unsigned char *fresh = wasm_memory_fresh((size_t)count * WASM_CHUNK_BYTES);
        if (!fresh) fresh = wasm_memory_fresh(WASM_CHUNK_BYTES), count = 1;
        if (!fresh) return 0;
        stat_total_chunks += (uint64_t)count;
        for (int i = 0; i < count; ++i) {
            size_t n = number((uintptr_t)fresh) + (size_t)i;
            __atomic_fetch_or(&chunk_bits[n / 8], (uint8_t)(1u << (n % 8)), __ATOMIC_RELEASE);
        }
        for (int i = count - 1; i > 0; --i)
            if (pool_chunk_locked((uintptr_t)fresh + (uintptr_t)i * WASM_CHUNK_BYTES)) break;
        return (uintptr_t)fresh;
    }
    return free_chunks[--free_count];
}

static uintptr_t fresh_chunk(void) {
    kernel_mutex_lock(&pool_lock);
    uintptr_t chunk = fresh_chunk_locked();
    kernel_mutex_unlock(&pool_lock);
    return chunk;
}

static void clear_pages(uintptr_t chunk, unsigned mask) {
    for (unsigned page = 0; page < PAGES; ++page)
        if (mask >> page & 1) memset((void *)(chunk + page * PAGE), 0, PAGE);
    dirty[number(chunk)] &= (uint16_t)~mask;
}

static GuestPagedHost chunks;

static uintptr_t copy_chunk(void *context, uintptr_t from) {
    (void)context;
    uintptr_t chunk = fresh_chunk();
    if (!chunk) return 0;
    uint16_t theirs = from == chunks.zero ? 0 : lent(from) ? (uint16_t)((1u << PAGES) - 1) : dirty[number(from)];
    uint16_t ours = dirty[number(chunk)];
    clear_pages(chunk, ours & (uint16_t)~theirs);
    for (unsigned page = 0; page < PAGES; ++page)
        if (theirs >> page & 1) memcpy((void *)(chunk + page * PAGE), (const void *)(from + page * PAGE), PAGE);
    dirty[number(chunk)] = theirs;
    __atomic_store_n(&holders[number(chunk)], 1, __ATOMIC_RELEASE);
    return chunk;
}

static void hold_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (!lent(chunk)) {
        __atomic_fetch_add(&holders[number(chunk)], 1, __ATOMIC_RELAXED);
        return;
    }
    WasmObject *object = wasm_object_at(chunk);
    if (object) wasm_object_hold(object);
}

static uint64_t hash_chunk(uintptr_t chunk) {
    const uint64_t *p = (const uint64_t *)chunk;
    uint64_t h1 = UINT64_C(0x9e3779b97f4a7c15);
    uint64_t h2 = UINT64_C(0xbf58476d1ce4e5b9);
    for (size_t i = 0; i < WASM_CHUNK_BYTES / 16; ++i) {
        h1 = (h1 ^ p[2 * i]) * UINT64_C(0x94d049bb133111eb);
        h2 = (h2 ^ p[2 * i + 1]) * UINT64_C(0x9e3779b97f4a7c15);
    }
    uint64_t h = h1 ^ (h2 >> 17) ^ (h2 << 47);
    h ^= h >> 30;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    h *= UINT64_C(0x94d049bb133111eb);
    h ^= h >> 31;
    return h ? h : 1u;
}

// O(1) eviction when a previously read-only chunk becomes writable, cleared, or freed.
static void ro_dedup_evict(uintptr_t chunk) {
    size_t n = number(chunk);
    if (__atomic_load_n(&ro_slot[n], __ATOMIC_ACQUIRE) == 0) return;
    kernel_mutex_lock(&ro_lock);
    uint16_t s = __atomic_load_n(&ro_slot[n], __ATOMIC_RELAXED);
    if (s) {
        size_t idx = (size_t)(s - 1u);
        if (ro_table[idx].chunk == chunk) {
            ro_table[idx].chunk = 0;
            ro_table[idx].hash = 0;
            if (stat_dedup_indexed) --stat_dedup_indexed;
        }
        __atomic_store_n(&ro_slot[n], 0, __ATOMIC_RELEASE);
    }
    kernel_mutex_unlock(&ro_lock);
}

static int try_hold_live_chunk(uintptr_t chunk) {
    size_t n = number(chunk);
    uint32_t h = __atomic_load_n(&holders[n], __ATOMIC_ACQUIRE);
    while (h > 0) {
        if (__atomic_compare_exchange_n(&holders[n], &h, h + 1, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
    return 0;
}

static void give_chunk(void *context, uintptr_t chunk);

static uintptr_t dedup_ro_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (!chunk || lent(chunk)) return 0;
    size_t n = number(chunk);
    // Already indexed (or shared via an earlier dedup): nothing more to do.
    if (__atomic_load_n(&ro_slot[n], __ATOMIC_ACQUIRE) != 0) return 0;
    uint64_t h = hash_chunk(chunk);
    size_t mask = RO_DEDUP_SLOTS - 1u;
    size_t base = (size_t)(h & mask);
    uintptr_t candidate = 0;
    kernel_mutex_lock(&ro_lock);
    // Re-check under lock in case another thread indexed `chunk` concurrently.
    if (__atomic_load_n(&ro_slot[n], __ATOMIC_RELAXED) != 0) {
        kernel_mutex_unlock(&ro_lock);
        return 0;
    }
    size_t empty_slot = RO_DEDUP_SLOTS;
    for (size_t probe = 0; probe < 8; ++probe) {
        size_t idx = (base + probe) & mask;
        uintptr_t peer = ro_table[idx].chunk;
        if (!peer) {
            if (empty_slot == RO_DEDUP_SLOTS) empty_slot = idx;
            continue;
        }
        if (peer == chunk) {
            kernel_mutex_unlock(&ro_lock);
            return 0;
        }
        if (ro_table[idx].hash == h && try_hold_live_chunk(peer)) {
            candidate = peer;
            break;
        }
    }
    if (!candidate) {
        size_t dst = empty_slot < RO_DEDUP_SLOTS ? empty_slot : base;
        uintptr_t old = ro_table[dst].chunk;
        if (old) __atomic_store_n(&ro_slot[number(old)], 0, __ATOMIC_RELEASE);
        else ++stat_dedup_indexed;
        ro_table[dst] = (RoDedupEntry){.hash = h, .chunk = chunk};
        __atomic_store_n(&ro_slot[n], (uint16_t)(dst + 1u), __ATOMIC_RELEASE);
        kernel_mutex_unlock(&ro_lock);
        return 0;
    }
    kernel_mutex_unlock(&ro_lock);
    // Verify full 64 KiB byte equality outside ro_lock while holding a live ref on `candidate`.
    if (memcmp((const void *)candidate, (const void *)chunk, WASM_CHUNK_BYTES) == 0) {
        __atomic_fetch_add(&stat_dedup_hits, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stat_dedup_gen, 1, __ATOMIC_RELEASE);
#ifdef __wasm_atomics__
        size_t cn = number(chunk);
        __atomic_fetch_or(&dedup_quarantine_bits[cn / 8], (uint8_t)(1u << (cn % 8)), __ATOMIC_RELEASE);
#endif
        return candidate;
    }
    give_chunk(NULL, candidate);
    return 0;
}

#ifdef __wasm_atomics__
static int quarantine_chunk(uintptr_t chunk) {
    kernel_mutex_lock(&pool_lock);
    if (quarantine_count == quarantine_capacity) {
        size_t capacity = quarantine_capacity ? 2 * quarantine_capacity : 256;
        uintptr_t *grown = realloc(quarantine_chunks, capacity * sizeof *grown);
        if (!grown) {
            kernel_mutex_unlock(&pool_lock);
            return -1;
        }
        quarantine_chunks = grown, quarantine_capacity = capacity;
    }
    quarantine_chunks[quarantine_count++] = chunk;
    kernel_mutex_unlock(&pool_lock);
    return 0;
}
#endif

uint64_t wasm_memory_dedup_gen(void) {
    return __atomic_load_n(&stat_dedup_gen, __ATOMIC_ACQUIRE);
}

size_t wasm_memory_quarantine_count(void) {
    return __atomic_load_n(&quarantine_count, __ATOMIC_RELAXED);
}

void wasm_memory_drain_quarantine(void) {
    kernel_mutex_lock(&pool_lock);
    while (quarantine_count) {
        uintptr_t chunk = quarantine_chunks[--quarantine_count];
        if (pool_chunk_locked(chunk)) break;
    }
    kernel_mutex_unlock(&pool_lock);
}

static void give_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (lent(chunk)) {
        WasmObject *object = wasm_object_at(chunk);
        if (object) wasm_object_give(object);
        return;
    }
    if (__atomic_sub_fetch(&holders[number(chunk)], 1, __ATOMIC_ACQ_REL)) return;
    ro_dedup_evict(chunk);
#ifdef __wasm_atomics__
    size_t n = number(chunk);
    uint8_t mask = (uint8_t)(1u << (n % 8));
    if (__atomic_fetch_and(&dedup_quarantine_bits[n / 8], (uint8_t)~mask, __ATOMIC_ACQ_REL) & mask) {
        quarantine_chunk(chunk);
        return;
    }
#endif
    pool_chunk(chunk);
}

static int shared_chunk(void *context, uintptr_t chunk) {
    (void)context;
    return lent(chunk) || __atomic_load_n(&holders[number(chunk)], __ATOMIC_ACQUIRE) > 1;
}

static unsigned pages_of(uintptr_t at, size_t size) {
    unsigned first = (unsigned)((at & (WASM_CHUNK_BYTES - 1)) / PAGE), count = (unsigned)((size + PAGE - 1) / PAGE);
    return ((1u << count) - 1) << first;
}

static void clear_range(void *context, uintptr_t at, size_t size) {
    (void)context;
    uintptr_t chunk = at & ~(uintptr_t)(WASM_CHUNK_BYTES - 1);
    if (!lent(chunk)) ro_dedup_evict(chunk);
    clear_pages(chunk, pages_of(at, size) & dirty[number(at)]);
}

static void dirty_range(void *context, uintptr_t at, size_t size) {
    (void)context;
    uintptr_t chunk = at & ~(uintptr_t)(WASM_CHUNK_BYTES - 1);
    if (!lent(chunk)) {
        ro_dedup_evict(chunk);
        dirty[number(at)] |= (uint16_t)pages_of(at, size);
    }
}

// Once, by the first space; under pool_lock, as two workers may make their first space at once.
static int zero_chunk(void) {
    kernel_mutex_lock(&pool_lock);
    int result = 0;
    if (!chunks.zero) {
        uintptr_t zero = fresh_chunk_locked();
        if (!zero) {
            result = -LINUX_ENOMEM;
        } else {
            clear_pages(zero, dirty[number(zero)]);
            chunks = (GuestPagedHost){.zero = zero, .copy = copy_chunk, .hold = hold_chunk, .give = give_chunk,
                                      .shared = shared_chunk, .clear = clear_range, .dirty = dirty_range,
                                      .dedup_ro = dedup_ro_chunk};
        }
    }
    kernel_mutex_unlock(&pool_lock);
    return result;
}

typedef struct PooledTables {
    struct PooledTables *next;
} PooledTables;
static PooledTables *pooled_tables;

static void *wasm_alloc_tables(size_t bytes) {
    kernel_mutex_lock(&pool_lock);
    PooledTables *tables = pooled_tables;
    if (tables) pooled_tables = tables->next;
    kernel_mutex_unlock(&pool_lock);
    if (tables) {
        memset(tables, 0, sizeof(PooledTables));
        return tables;
    }
    void *fresh = wasm_memory_fresh(bytes);
    if (fresh) __atomic_fetch_add(&stat_table_bytes, (uint64_t)bytes, __ATOMIC_RELAXED);
    return fresh;
}

void wasm_memory_stats(WasmMemoryStats *out) {
    if (!out) return;
    kernel_mutex_lock(&pool_lock);
    uint64_t total = stat_total_chunks;
    uint64_t free_n = (uint64_t)free_count + (uint64_t)quarantine_count;
    kernel_mutex_unlock(&pool_lock);
    kernel_mutex_lock(&ro_lock);
    uint64_t indexed = stat_dedup_indexed;
    kernel_mutex_unlock(&ro_lock);
    out->total_chunks = total;
    out->free_chunks = free_n;
    out->live_chunks = total > free_n ? total - free_n : 0;
    out->dedup_hits = __atomic_load_n(&stat_dedup_hits, __ATOMIC_RELAXED);
    out->dedup_indexed = indexed;
    out->table_bytes = __atomic_load_n(&stat_table_bytes, __ATOMIC_RELAXED);
    out->untaken_bytes = (uint64_t)(made_with - atomic_load_explicit(&made_used, memory_order_relaxed)) * WASM_PAGE;
}

static void wasm_free_tables(void *tables, size_t bytes) {
    (void)bytes;
    if (!tables) return;
    PooledTables *node = (PooledTables *)tables;
    kernel_mutex_lock(&pool_lock);
    node->next = pooled_tables;
    pooled_tables = node;
    kernel_mutex_unlock(&pool_lock);
}

static const NommuSpaceConfig wasm_space_config = {
    .chunks = &chunks,
    .chunk_shift = WASM_CHUNK_SHIFT,
    .low_addr = WASM_SPACE_LOW,
    .low_bytes = WASM_SPACE_BYTES,
    .high_band_shift = WASM_HIGH_BAND_SHIFT,
    .alloc_tables = wasm_alloc_tables,
    .free_tables = wasm_free_tables,
};

int wasm_space_init(WasmSpace *space, size_t page_size) {
    if (zero_chunk()) return -LINUX_ENOMEM;
    return nommu_space_init(space, &wasm_space_config, page_size);
}

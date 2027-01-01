// WebAssembly linear-memory 64 KiB chunk pool and table recycler backing host/nommu/paged_space.h.
//
// One pool for the whole module, and in vmia-mt.wasm several workers reach it at once (each runs
// other guest processes; after a fork two of them hold the same chunks). pool_lock owns the free
// chunks, those that wait to be, the runs that memory objects left and the recycled tables; holders
// and chunk_bits change by atomics, as a chunk's count is two processes' and eight chunks share a byte
// of bits. dirty[] needs neither: a chunk is written only while one process holds it alone (a shared
// one is copied first).

#include "host/wasm/memory.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "host/nommu/chunk_runs.h"
#include "host/nommu/memory_object.h"
#include "host/wasm/home.h"
#include "host/wasm/linear_memory.h"
#include "host/wasm/slices.h"

#include <stddef.h>
#include <string.h>

#define WASM_EXPORT(name) __attribute__((export_name(name)))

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
static uint8_t replaced_bits[MEMORY_CHUNKS / 8]; // a window has another chunk in its place (dedup_ro_chunk)
#endif
static uint16_t ro_slot[MEMORY_CHUNKS]; // 0 = not indexed; else (slot + 1) in ro_table
static RoDedupEntry ro_table[RO_DEDUP_SLOTS];
static KernelMutex ro_lock;
static uint64_t stat_total_chunks;
static uint64_t stat_table_bytes;
static uint64_t stat_dedup_hits;
static uint64_t stat_dedup_indexed;
static uint64_t stat_dedup_gen;
// The chunks nobody holds: those free, the last to come first, and those that were replaced while
// slices ran that may still read them (host/wasm/slices.h). A chunk is in one list at most, which goes
// on at chunk_next, by number: 0, where the module's own data is, is no chunk of the pool's.
static uint16_t chunk_next[MEMORY_CHUNKS];
static size_t free_first, free_count;
static size_t replaced_count; // that wait
#ifdef __wasm_atomics__
static WasmGrace replaced = {.loose = 1};
// The chunks a window left by a first write while slices ran that may still read them for it
// (leave_chunk): held on for each such window. One is in this list once, and in no other, being held;
// what an object lent may be in it too.
static WasmGrace left = {.loose = 1};
static struct {
    uint32_t holds, first; // all of them; and those there were when it was put in the list
} left_of[MEMORY_CHUNKS];
static size_t left_count; // the holds of all
#endif
static KernelMutex pool_lock; // all of these, object_runs and pooled_tables

static ChunkRuns object_runs = {.shift = WASM_CHUNK_SHIFT}; // free, and of no chunk of the pool's

static size_t number(uintptr_t chunk) { return chunk >> WASM_CHUNK_SHIFT; }

static int lent(uintptr_t slot) {
    uint8_t bits = __atomic_load_n(&chunk_bits[number(slot) / 8], __ATOMIC_ACQUIRE);
    return (slot & (WASM_CHUNK_BYTES - 1)) || !(bits >> (number(slot) % 8) & 1);
}

// With pool_lock held.
static void pool_chunk_locked(uintptr_t chunk) {
    chunk_next[number(chunk)] = (uint16_t)free_first;
    free_first = number(chunk);
    ++free_count;
}

static void pool_chunk(uintptr_t chunk) {
    kernel_mutex_lock(&pool_lock);
    pool_chunk_locked(chunk);
    kernel_mutex_unlock(&pool_lock);
}

static uintptr_t fresh_chunk_locked(void) {
    if (!free_count) {
        int count = 1;
        unsigned char *fresh = (unsigned char *)chunk_runs_take(&object_runs, 1); // what an object left first
        if (fresh) dirty[number((uintptr_t)fresh)] = (uint16_t)((1u << PAGES) - 1);
        else fresh = wasm_linear_fresh((size_t)GROW_CHUNKS * WASM_CHUNK_BYTES), count = GROW_CHUNKS;
        if (!fresh) fresh = wasm_linear_fresh(WASM_CHUNK_BYTES), count = 1;
        if (!fresh) return 0;
        stat_total_chunks += (uint64_t)count;
        for (int i = 0; i < count; ++i) {
            size_t n = number((uintptr_t)fresh) + (size_t)i;
            __atomic_fetch_or(&chunk_bits[n / 8], (uint8_t)(1u << (n % 8)), __ATOMIC_RELEASE);
        }
        for (int i = count - 1; i > 0; --i)
            pool_chunk_locked((uintptr_t)fresh + (uintptr_t)i * WASM_CHUNK_BYTES);
        return (uintptr_t)fresh;
    }
    uintptr_t chunk = (uintptr_t)free_first << WASM_CHUNK_SHIFT;
    free_first = chunk_next[free_first];
    --free_count;
    return chunk;
}

static uintptr_t fresh_chunk(void) {
    kernel_mutex_lock(&pool_lock);
    uintptr_t chunk = fresh_chunk_locked();
    kernel_mutex_unlock(&pool_lock);
    return chunk;
}

void *wasm_object_bytes(size_t size) {
    kernel_mutex_lock(&pool_lock);
    void *bytes = (void *)chunk_runs_take(&object_runs, size >> WASM_CHUNK_SHIFT);
    kernel_mutex_unlock(&pool_lock);
    if (bytes) return memset(bytes, 0, size);
    return wasm_linear_fresh(size); // zeroes, which nothing has touched
}

void wasm_object_bytes_free(void *bytes, size_t size) {
    kernel_mutex_lock(&pool_lock);
    chunk_runs_put(&object_runs, (uintptr_t)bytes, size >> WASM_CHUNK_SHIFT);
    kernel_mutex_unlock(&pool_lock);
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
#ifdef __wasm_atomics__
    // Another process holds the chunk as well (fork): it keeps it, and nothing would wait before it is
    // the only one and writes in place, while a slice may read the chunk still for this window. No
    // window comes to hold it meanwhile: it is not in the table, and a fork is not under way.
    if (__atomic_load_n(&holders[n], __ATOMIC_ACQUIRE) > 1) {
        give_chunk(NULL, candidate);
        return 0;
    }
#endif
    // Verify full 64 KiB byte equality outside ro_lock while holding a live ref on `candidate`.
    if (memcmp((const void *)candidate, (const void *)chunk, WASM_CHUNK_BYTES) == 0) {
        __atomic_fetch_add(&stat_dedup_hits, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&stat_dedup_gen, 1, __ATOMIC_RELEASE);
#ifdef __wasm_atomics__
        size_t cn = number(chunk);
        __atomic_fetch_or(&replaced_bits[cn / 8], (uint8_t)(1u << (cn % 8)), __ATOMIC_RELEASE);
#endif
        return candidate;
    }
    give_chunk(NULL, candidate);
    return 0;
}

#ifdef __wasm_atomics__
// A chunk that was replaced, and that nobody holds any more: free once no slice may read it.
static void replaced_chunk(uintptr_t chunk) {
    enum { MANY = 64 }; // 4 MiB
    kernel_mutex_lock(&pool_lock);
    chunk_next[number(chunk)] = (uint16_t)wasm_grace_put(&replaced, number(chunk));
    int many = ++replaced_count % MANY == 0;
    kernel_mutex_unlock(&pool_lock);
    if (many) wasm_home_wanted(); // which takes them back, and may have nothing else to do
}
#endif

uint64_t wasm_memory_dedup_gen(void) {
    return __atomic_load_n(&stat_dedup_gen, __ATOMIC_ACQUIRE);
}

#ifdef __wasm_atomics__
static void leave_chunk(void *context, uintptr_t chunk) {
    enum { MANY = 64 }; // 4 MiB
    (void)context;
    size_t n = number(chunk);
    kernel_mutex_lock(&pool_lock);
    if (!left_of[n].holds++) {
        left_of[n].first = 1;
        chunk_next[n] = (uint16_t)wasm_grace_put(&left, n);
    }
    int many = ++left_count % MANY == 0;
    kernel_mutex_unlock(&pool_lock);
    if (many) wasm_home_wanted();
}

// Gives up the holds that waited long enough. Those a chunk in the list was left with after it was put
// there may not have: it goes in again with them.
static void give_left(void) {
    if (!wasm_grace_waits(&left)) return;
    kernel_mutex_lock(&pool_lock);
    size_t first = wasm_grace_take(&left);
    kernel_mutex_unlock(&pool_lock);
    for (size_t n = first, after; n; n = after) {
        kernel_mutex_lock(&pool_lock);
        after = chunk_next[n];
        uint32_t over = left_of[n].first;
        left_count -= over;
        left_of[n].first = left_of[n].holds -= over;
        if (left_of[n].holds) chunk_next[n] = (uint16_t)wasm_grace_put(&left, n);
        kernel_mutex_unlock(&pool_lock);
        while (over--) give_chunk(NULL, (uintptr_t)n << WASM_CHUNK_SHIFT);
    }
}
#endif

void wasm_memory_take_back(void) {
#ifdef __wasm_atomics__
    give_left();
    if (!wasm_grace_waits(&replaced)) return;
    kernel_mutex_lock(&pool_lock);
    for (size_t n, after; (n = wasm_grace_take(&replaced));)
        for (; n; n = after) {
            after = chunk_next[n];
            pool_chunk_locked((uintptr_t)n << WASM_CHUNK_SHIFT);
            --replaced_count;
        }
    kernel_mutex_unlock(&pool_lock);
#endif
}

static void give_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (lent(chunk)) {
        WasmObject *object = wasm_object_at(chunk);
        if (object) wasm_object_give(object);
        return;
    }
    size_t n = number(chunk);
#ifdef __wasm_atomics__
    uint8_t mask = (uint8_t)(1u << (n % 8));
    // The window that had it replaced names the other one by now, so the generation changes again: a
    // thread that read it after dedup_ro_chunk's change may have found this chunk in the window still.
    // It drops the address before its next slice, by when the chunk may be free or another's to write.
    if (__atomic_load_n(&replaced_bits[n / 8], __ATOMIC_ACQUIRE) & mask)
        __atomic_fetch_add(&stat_dedup_gen, 1, __ATOMIC_SEQ_CST);
#endif
    if (__atomic_sub_fetch(&holders[n], 1, __ATOMIC_ACQ_REL)) return;
    ro_dedup_evict(chunk);
#ifdef __wasm_atomics__
    if (__atomic_fetch_and(&replaced_bits[n / 8], (uint8_t)~mask, __ATOMIC_ACQ_REL) & mask) {
        replaced_chunk(chunk);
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
#ifdef __wasm_atomics__
            chunks.leave = leave_chunk;
#endif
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
    void *fresh = wasm_linear_fresh(bytes);
    if (fresh) __atomic_fetch_add(&stat_table_bytes, (uint64_t)bytes, __ATOMIC_RELAXED);
    return fresh;
}

// Of the pool, for the embedder: how many chunks linear memory gave, how many of them a window holds,
// are free, wait (replaced_chunk); how many were replaced by an equal one so far, how many equal ones
// can be found; the bytes of the windows' tables; those the memory was made with that nobody took yet.
WASM_EXPORT("vmia_memory_stats") void vmia_memory_stats(uint64_t *out) {
    kernel_mutex_lock(&pool_lock);
    out[0] = stat_total_chunks;
    out[2] = free_count;
    out[6] = replaced_count;
    kernel_mutex_unlock(&pool_lock);
    out[1] = out[0] - out[2] - out[6];
    kernel_mutex_lock(&ro_lock);
    out[4] = stat_dedup_indexed;
    kernel_mutex_unlock(&ro_lock);
    out[3] = __atomic_load_n(&stat_dedup_hits, __ATOMIC_RELAXED);
    out[5] = __atomic_load_n(&stat_table_bytes, __ATOMIC_RELAXED);
    out[7] = wasm_linear_untaken();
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

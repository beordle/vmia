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
};
_Static_assert(PAGES <= 16, "a chunk's dirty bits are 16");

static uint16_t dirty[MEMORY_CHUNKS];
static uint32_t holders[MEMORY_CHUNKS];
static uint8_t chunk_bits[MEMORY_CHUNKS / 8];
static uintptr_t *free_chunks;
static size_t free_count, free_capacity;
static KernelMutex pool_lock; // free_chunks and pooled_tables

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

void *wasm_memory_fresh(size_t bytes) {
    enum { WASM_PAGE = 65536 };
    size_t pages = bytes / WASM_PAGE + (bytes % WASM_PAGE != 0);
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

static void give_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (lent(chunk)) {
        WasmObject *object = wasm_object_at(chunk);
        if (object) wasm_object_give(object);
        return;
    }
    if (__atomic_sub_fetch(&holders[number(chunk)], 1, __ATOMIC_ACQ_REL)) return;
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
    clear_pages(at & ~(uintptr_t)(WASM_CHUNK_BYTES - 1), pages_of(at, size) & dirty[number(at)]);
}

static void dirty_range(void *context, uintptr_t at, size_t size) {
    (void)context;
    if (!lent(at & ~(uintptr_t)(WASM_CHUNK_BYTES - 1))) dirty[number(at)] |= (uint16_t)pages_of(at, size);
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
                                      .shared = shared_chunk, .clear = clear_range, .dirty = dirty_range};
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
    return wasm_memory_fresh(bytes);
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

#ifdef __wasm_atomics__
// Zig's wasm32-wasi emmalloc only enables internal locking under __EMSCRIPTEN_PTHREADS__,
// leaving malloc/free/realloc completely unsynchronized in -pthread -matomics builds.
// Override the standard libc heap entrypoints (resolved before libc.a via --allow-multiple-definition)
// and serialize all calls into emmalloc_* across M:N workers with a reentrant mutex.
extern void *emmalloc_malloc(size_t size);
extern void *emmalloc_calloc(size_t nmemb, size_t size);
extern void *emmalloc_realloc(void *ptr, size_t size);
extern void emmalloc_free(void *ptr);
extern void *emmalloc_memalign(size_t alignment, size_t size);

static KernelMutex heap_lock;
static _Thread_local int heap_lock_depth;

static inline void heap_enter(void) {
    if (heap_lock_depth++ == 0) kernel_mutex_lock(&heap_lock);
}
static inline void heap_leave(void) {
    if (--heap_lock_depth == 0) kernel_mutex_unlock(&heap_lock);
}

void *malloc(size_t size) {
    heap_enter();
    void *p = emmalloc_malloc(size);
    heap_leave();
    return p;
}
void *calloc(size_t nmemb, size_t size) {
    heap_enter();
    void *p = emmalloc_calloc(nmemb, size);
    heap_leave();
    return p;
}
void *realloc(void *ptr, size_t size) {
    heap_enter();
    void *p = emmalloc_realloc(ptr, size);
    heap_leave();
    return p;
}
void free(void *ptr) {
    if (!ptr) return;
    heap_enter();
    emmalloc_free(ptr);
    heap_leave();
}
void *aligned_alloc(size_t alignment, size_t size) {
    heap_enter();
    void *p = emmalloc_memalign(alignment, size);
    heap_leave();
    return p;
}
int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1))) return LINUX_EINVAL;
    heap_enter();
    void *p = emmalloc_memalign(alignment, size);
    heap_leave();
    if (!p && size) return LINUX_ENOMEM;
    *memptr = p;
    return 0;
}
void *__libc_malloc(size_t size) { return malloc(size); }
void *__libc_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); }
void __libc_free(void *ptr) { free(ptr); }
#endif

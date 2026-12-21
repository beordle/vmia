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
// Provide a self-contained thread-safe segregated free-list allocator on top of
// wasm_memory_fresh() so libc.a's emmalloc.o is never pulled in.
enum {
    HEAP_HDR_BYTES = 16,
    HEAP_MAGIC_DIRECT = 0x564D4850u,
    HEAP_MAGIC_ALIGNED = 0x564D414Cu,
    HEAP_LARGE_BIN = 0xFFFFFFFFu,
    HEAP_SLAB_BYTES = 1u << 20,
};

typedef struct HeapBlock {
    uint32_t size;
    uint32_t bin;
    struct HeapBlock *next;
    uint32_t magic;
} HeapBlock;
_Static_assert(sizeof(HeapBlock) == HEAP_HDR_BYTES, "HeapBlock must be 16 bytes for max_align_t");

static const uint32_t heap_bin_sizes[] = {
    16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096,
    6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 98304, 131072, 196608, 262144,
};
enum { HEAP_NUM_BINS = (int)(sizeof(heap_bin_sizes) / sizeof(heap_bin_sizes[0])) };

static KernelMutex heap_lock;
static HeapBlock *heap_bins[HEAP_NUM_BINS];
static HeapBlock *heap_large_free;
static unsigned char *heap_slab_cur;
static size_t heap_slab_rem;

static int heap_find_bin(size_t size) {
    for (int i = 0; i < HEAP_NUM_BINS; ++i)
        if (size <= heap_bin_sizes[i]) return i;
    return -1;
}

static void *heap_alloc_locked(size_t size) {
    if (size == 0) size = 16;
    int b = heap_find_bin(size);
    if (b >= 0) {
        HeapBlock *blk = heap_bins[b];
        if (blk) {
            heap_bins[b] = blk->next;
            blk->next = NULL;
            return (unsigned char *)blk + HEAP_HDR_BYTES;
        }
        size_t need = HEAP_HDR_BYTES + (size_t)heap_bin_sizes[b];
        if (heap_slab_rem < need) {
            size_t slab = need > HEAP_SLAB_BYTES ? need : HEAP_SLAB_BYTES;
            unsigned char *fresh = wasm_memory_fresh(slab);
            if (!fresh) {
                fresh = wasm_memory_fresh(need);
                if (!fresh) return NULL;
                slab = need;
            }
            heap_slab_cur = fresh;
            heap_slab_rem = slab;
        }
        blk = (HeapBlock *)heap_slab_cur;
        heap_slab_cur += need;
        heap_slab_rem -= need;
        blk->size = heap_bin_sizes[b];
        blk->bin = (uint32_t)b;
        blk->next = NULL;
        blk->magic = HEAP_MAGIC_DIRECT;
        return (unsigned char *)blk + HEAP_HDR_BYTES;
    }

    // Large allocation (> 256 KiB): first-fit within 2x size from recycled large blocks.
    size_t want = (size + 15u) & ~(size_t)15u;
    if (want < size) return NULL;
    HeapBlock **pp = &heap_large_free;
    while (*pp) {
        HeapBlock *blk = *pp;
        if (blk->size >= want && blk->size <= want * 2u) {
            *pp = blk->next;
            blk->next = NULL;
            return (unsigned char *)blk + HEAP_HDR_BYTES;
        }
        pp = &blk->next;
    }
    size_t total = HEAP_HDR_BYTES + want;
    if (total < want) return NULL;
    unsigned char *fresh = wasm_memory_fresh(total);
    if (!fresh) return NULL;
    size_t actual = ((total + 65535u) & ~(size_t)65535u) - HEAP_HDR_BYTES;
    HeapBlock *blk = (HeapBlock *)fresh;
    blk->size = (uint32_t)actual;
    blk->bin = HEAP_LARGE_BIN;
    blk->next = NULL;
    blk->magic = HEAP_MAGIC_DIRECT;
    return fresh + HEAP_HDR_BYTES;
}

static HeapBlock *heap_block_of(void *ptr) {
    unsigned char *p = (unsigned char *)ptr;
    uint32_t tag = *(uint32_t *)(p - 4);
    if (tag == HEAP_MAGIC_DIRECT) return (HeapBlock *)(p - HEAP_HDR_BYTES);
    if (tag == HEAP_MAGIC_ALIGNED) {
        uint32_t off = *(uint32_t *)(p - 8);
        return (HeapBlock *)(p - off);
    }
    return NULL;
}

static void heap_free_locked(void *ptr) {
    if (!ptr) return;
    HeapBlock *blk = heap_block_of(ptr);
    if (!blk || blk->magic != HEAP_MAGIC_DIRECT) return;
    if (blk->bin < (uint32_t)HEAP_NUM_BINS) {
        blk->next = heap_bins[blk->bin];
        heap_bins[blk->bin] = blk;
    } else if (blk->bin == HEAP_LARGE_BIN) {
        blk->next = heap_large_free;
        heap_large_free = blk;
    }
}

void *malloc(size_t size) {
    kernel_mutex_lock(&heap_lock);
    void *p = heap_alloc_locked(size);
    kernel_mutex_unlock(&heap_lock);
    return p;
}

void *calloc(size_t nmemb, size_t size) {
    if (nmemb && size > (size_t)-1 / nmemb) return NULL;
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void free(void *ptr) {
    if (!ptr) return;
    kernel_mutex_lock(&heap_lock);
    heap_free_locked(ptr);
    kernel_mutex_unlock(&heap_lock);
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    kernel_mutex_lock(&heap_lock);
    HeapBlock *blk = heap_block_of(ptr);
    if (!blk) {
        kernel_mutex_unlock(&heap_lock);
        return NULL;
    }
    size_t avail = blk->size - (size_t)((unsigned char *)ptr - ((unsigned char *)blk + HEAP_HDR_BYTES));
    if (size <= avail) {
        kernel_mutex_unlock(&heap_lock);
        return ptr;
    }
    void *fresh = heap_alloc_locked(size);
    if (fresh) {
        memcpy(fresh, ptr, avail);
        heap_free_locked(ptr);
    }
    kernel_mutex_unlock(&heap_lock);
    return fresh;
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment <= 16) return malloc(size);
    if ((alignment & (alignment - 1)) != 0) return NULL;
    size_t extra = alignment + 16u;
    if (size > (size_t)-1 - extra) return NULL;
    unsigned char *raw = malloc(size + extra);
    if (!raw) return NULL;
    uintptr_t base = (uintptr_t)raw;
    uintptr_t aligned = (base + 16u + alignment - 1u) & ~(uintptr_t)(alignment - 1u);
    unsigned char *out = (unsigned char *)aligned;
    uint32_t off = (uint32_t)(aligned - (base - HEAP_HDR_BYTES));
    *(uint32_t *)(out - 8) = off;
    *(uint32_t *)(out - 4) = HEAP_MAGIC_ALIGNED;
    return out;
}

int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) return LINUX_EINVAL;
    void *p = aligned_alloc(alignment, size);
    if (!p && size) return LINUX_ENOMEM;
    *memptr = p;
    return 0;
}

void *__libc_malloc(size_t size) { return malloc(size); }
void *__libc_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); }
void __libc_free(void *ptr) { free(ptr); }
#endif

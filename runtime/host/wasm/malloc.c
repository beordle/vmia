// Thread-safe segregated-freelist allocator for vmia-mt.wasm (wasi-libc's emmalloc is unlocked).
// Strong malloc/calloc/realloc/free/aligned_alloc/posix_memalign override emmalloc's weak exports.
// Magic tags guard against freeing pointers from libc's internal __libc_malloc (atexit/__tz/locale).

#include "core/host_sync.h"
#include "host/wasm/memory.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __wasm_atomics__
enum {
    HEAP_HDR_BYTES = 16,
    HEAP_MAGIC_DIRECT = 0x564D4850u,
    HEAP_MAGIC_ALIGNED = 0x564D414Cu,
    HEAP_LARGE_BIN = 0xFFFFFFFFu,
    HEAP_SLAB_BYTES = 1u << 20, // 1 MiB slab covers every bin size (up to 256 KiB) without 64 KiB rounding waste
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

static KernelMutex wasm_alloc_lock;
static HeapBlock *heap_bins[HEAP_NUM_BINS];
static HeapBlock *heap_large_free;
static unsigned char *heap_slab_cur;
static size_t heap_slab_rem;

static int heap_find_bin(size_t size) {
    for (int i = 0; i < HEAP_NUM_BINS; ++i)
        if (size <= heap_bin_sizes[i]) return i;
    return -1;
}

// Return leftover bytes from a slab or split large block into the largest fitting segregated bins
// so linear-memory tails are never abandoned. Caller holds wasm_alloc_lock.
static void heap_retire_range_locked(unsigned char *at, size_t rem) {
    for (int b = HEAP_NUM_BINS - 1; b >= 0 && rem >= HEAP_HDR_BYTES + 16u; --b) {
        size_t need = HEAP_HDR_BYTES + (size_t)heap_bin_sizes[b];
        while (rem >= need) {
            HeapBlock *blk = (HeapBlock *)at;
            blk->size = heap_bin_sizes[b];
            blk->bin = (uint32_t)b;
            blk->next = heap_bins[b];
            blk->magic = HEAP_MAGIC_DIRECT;
            heap_bins[b] = blk;
            at += need;
            rem -= need;
        }
    }
}

// Refill the slab from heap_large_free first (reclaiming freed large buffers across size classes)
// before growing WebAssembly linear memory. Caller holds wasm_alloc_lock.
static int heap_refill_slab_locked(size_t need) {
    if (heap_slab_rem) {
        heap_retire_range_locked(heap_slab_cur, heap_slab_rem);
        heap_slab_cur = NULL;
        heap_slab_rem = 0;
    }
    size_t want_slab = need > HEAP_SLAB_BYTES ? ((need + 65535u) & ~(size_t)65535u) : HEAP_SLAB_BYTES;
    size_t min_large = HEAP_HDR_BYTES + (size_t)heap_bin_sizes[HEAP_NUM_BINS - 1];
    HeapBlock **best_pp = NULL;
    for (HeapBlock **pp = &heap_large_free; *pp; pp = &(*pp)->next) {
        size_t span = HEAP_HDR_BYTES + (size_t)(*pp)->size;
        if (span >= need && (!best_pp || (*pp)->size < (*best_pp)->size)) best_pp = pp;
    }
    if (best_pp) {
        HeapBlock *blk = *best_pp;
        size_t span = HEAP_HDR_BYTES + (size_t)blk->size;
        if (span >= want_slab + min_large) {
            // Carve `want_slab` off the tail while keeping `blk` valid on heap_large_free.
            blk->size -= (uint32_t)want_slab;
            heap_slab_cur = (unsigned char *)blk + HEAP_HDR_BYTES + blk->size;
            heap_slab_rem = want_slab;
        } else {
            *best_pp = blk->next;
            heap_slab_cur = (unsigned char *)blk;
            heap_slab_rem = span;
        }
        return 0;
    }
    unsigned char *fresh = (unsigned char *)wasm_memory_fresh(want_slab);
    size_t slab = want_slab;
    if (!fresh) {
        fresh = (unsigned char *)wasm_memory_fresh(need);
        if (!fresh) return -1;
        slab = ((need + 65535u) & ~(size_t)65535u);
    }
    heap_slab_cur = fresh;
    heap_slab_rem = slab;
    return 0;
}

// `*zeroed` is set where the block is fresh memory, which holds zeroes (a large one only).
static void *wasm_alloc_locked(size_t size, int *zeroed) {
    if (!size) size = 16;
    int b = heap_find_bin(size);
    if (b >= 0) {
        HeapBlock *blk = heap_bins[b];
        if (blk) {
            heap_bins[b] = blk->next;
            blk->next = NULL;
            return (unsigned char *)blk + HEAP_HDR_BYTES;
        }
        size_t need = HEAP_HDR_BYTES + (size_t)heap_bin_sizes[b];
        if (heap_slab_rem < need && heap_refill_slab_locked(need) != 0) return NULL;
        blk = (HeapBlock *)heap_slab_cur;
        heap_slab_cur += need;
        heap_slab_rem -= need;
        blk->size = heap_bin_sizes[b];
        blk->bin = (uint32_t)b;
        blk->next = NULL;
        blk->magic = HEAP_MAGIC_DIRECT;
        return (unsigned char *)blk + HEAP_HDR_BYTES;
    }

    // Large allocation (> 256 KiB): best-fit on heap_large_free with splitting of excess tail.
    size_t want = (size + 15u) & ~(size_t)15u;
    if (want < size) return NULL;
    HeapBlock **best_pp = NULL;
    for (HeapBlock **pp = &heap_large_free; *pp; pp = &(*pp)->next) {
        HeapBlock *blk = *pp;
        if (blk->size >= want && (!best_pp || blk->size < (*best_pp)->size)) best_pp = pp;
    }
    if (best_pp) {
        HeapBlock *blk = *best_pp;
        *best_pp = blk->next;
        blk->next = NULL;
        size_t excess = (size_t)blk->size - want;
        size_t min_large = HEAP_HDR_BYTES + (size_t)heap_bin_sizes[HEAP_NUM_BINS - 1];
        if (excess >= min_large) {
            HeapBlock *tail = (HeapBlock *)((unsigned char *)blk + HEAP_HDR_BYTES + want);
            tail->size = (uint32_t)(excess - HEAP_HDR_BYTES);
            tail->bin = HEAP_LARGE_BIN;
            tail->next = heap_large_free;
            tail->magic = HEAP_MAGIC_DIRECT;
            heap_large_free = tail;
            blk->size = (uint32_t)want;
        } else if (excess >= HEAP_HDR_BYTES + 4096u) {
            heap_retire_range_locked((unsigned char *)blk + HEAP_HDR_BYTES + want, excess);
            blk->size = (uint32_t)want;
        }
        return (unsigned char *)blk + HEAP_HDR_BYTES;
    }
    size_t total = HEAP_HDR_BYTES + want;
    if (total < want) return NULL;
    unsigned char *fresh = (unsigned char *)wasm_memory_fresh(total);
    if (!fresh) return NULL;
    size_t actual = ((total + 65535u) & ~(size_t)65535u) - HEAP_HDR_BYTES;
    HeapBlock *blk = (HeapBlock *)fresh;
    blk->size = (uint32_t)actual;
    blk->bin = HEAP_LARGE_BIN;
    blk->next = NULL;
    blk->magic = HEAP_MAGIC_DIRECT;
    *zeroed = 1;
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

static void wasm_free_locked(void *ptr) {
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

static void *wasm_alloc(size_t size, int *zeroed) {
    kernel_mutex_lock(&wasm_alloc_lock);
    void *p = wasm_alloc_locked(size, zeroed);
    kernel_mutex_unlock(&wasm_alloc_lock);
    return p;
}

void *malloc(size_t size) {
    int zeroed = 0;
    return wasm_alloc(size, &zeroed);
}

void *calloc(size_t nmemb, size_t size) {
    if (nmemb && size > SIZE_MAX / nmemb) return NULL;
    size_t total = nmemb * size;
    int zeroed = 0;
    void *p = wasm_alloc(total, &zeroed);
    if (p && !zeroed) memset(p, 0, total); // a large table that is mostly never used stays untouched
    return p;
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (!size) {
        free(ptr);
        return NULL;
    }
    kernel_mutex_lock(&wasm_alloc_lock);
    HeapBlock *blk = heap_block_of(ptr);
    if (!blk) {
        kernel_mutex_unlock(&wasm_alloc_lock);
        return NULL;
    }
    size_t avail = blk->size - (size_t)((unsigned char *)ptr - ((unsigned char *)blk + HEAP_HDR_BYTES));
    if (size <= avail) {
        kernel_mutex_unlock(&wasm_alloc_lock);
        return ptr;
    }
    int zeroed = 0;
    void *next = wasm_alloc_locked(size, &zeroed);
    if (next) {
        memcpy(next, ptr, avail);
        wasm_free_locked(ptr);
    }
    kernel_mutex_unlock(&wasm_alloc_lock);
    return next;
}

void free(void *ptr) {
    if (!ptr) return;
    kernel_mutex_lock(&wasm_alloc_lock);
    wasm_free_locked(ptr);
    kernel_mutex_unlock(&wasm_alloc_lock);
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment <= 16) return malloc(size);
    if ((alignment & (alignment - 1)) != 0) return NULL;
    size_t extra = alignment + 16u;
    if (size > SIZE_MAX - extra) return NULL;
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
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) return 22;
    void *p = aligned_alloc(alignment, size);
    if (!p && size) return 12;
    *memptr = p;
    return 0;
}
#endif

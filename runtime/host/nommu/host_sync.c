// Locks and clocks of the WebAssembly host (core/host_sync.h, host_sync_host.h).
//
// Under M:1 no thread sleeps in the host: a system call that has to wait stops and is made again
// later ("park and redo", refactor/34-wasm.md section 7). Until core/ is converted, any wait that
// reaches a condition variable here stops the instance with the reason, never returns early.

#include "host_sync_host.h"

#include "core/host_sync.h"
#include "core/linux_errno.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static _Atomic int wasm_online_cpus = 1;

void host_wasm_set_online_cpus(int cpus) {
    if (cpus < 1) cpus = 1;
    atomic_store_explicit(&wasm_online_cpus, cpus, memory_order_relaxed);
}

_Noreturn void host_wasm_sync_broken(const char *what) {
    fprintf(stderr, "vmia: %s (wasm host, M:1)\n", what);
    abort();
}

_Noreturn void host_wasm_sync_broken_at(const char *what, const char *held_file, int held_line,
                                        const char *at_file, int at_line) {
    fprintf(stderr, "vmia: %s (wasm host, M:1) [held at %s:%d, retaken at %s:%d]\n",
            what, held_file ? held_file : "?", held_line, at_file ? at_file : "?", at_line);
    abort();
}

void kernel_mutex_init_fair(KernelMutex *m) { kernel_mutex_init(m); }
void kernel_cond_init(KernelCond *c) {
#ifdef __wasm_atomics__
    atomic_init(&c->seq, 0);
#else
    (void)c;
#endif
}
void kernel_cond_destroy(KernelCond *c) { (void)c; }

int kernel_cond_wait(KernelCond *c, KernelMutex *m) {
#ifdef __wasm_atomics__
    uint32_t seen = atomic_load_explicit(&c->seq, memory_order_acquire);
    kernel_mutex_unlock(m);
    __builtin_wasm_memory_atomic_wait32((int *)&c->seq, (int)seen, -1);
    kernel_mutex_lock(m);
    return 0;
#else
    (void)c, (void)m;
    host_wasm_sync_broken("a wait on a condition variable, not yet park-and-redo");
#endif
}

int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns) {
    if (timeout_ns <= 0) return -LINUX_ETIMEDOUT;
#ifdef __wasm_atomics__
    uint32_t seen = atomic_load_explicit(&c->seq, memory_order_acquire);
    kernel_mutex_unlock(m);
    int r = __builtin_wasm_memory_atomic_wait32((int *)&c->seq, (int)seen, timeout_ns);
    kernel_mutex_lock(m);
    return r == 2 ? -LINUX_ETIMEDOUT : 0;
#else
    (void)c, (void)m;
    host_wasm_sync_broken("a timed wait on a condition variable, not yet park-and-redo");
#endif
}

int kernel_cond_wait_guest(KernelCond *c, KernelMutex *m, struct KernelTask *task, int64_t timeout_ns) {
    (void)task;
    if (timeout_ns == 0) return -LINUX_ETIMEDOUT;
#ifdef __wasm_atomics__
    return timeout_ns < 0 ? kernel_cond_wait(c, m) : kernel_cond_wait_ns(c, m, timeout_ns);
#else
    (void)c, (void)m;
    host_wasm_sync_broken("a guest wait on a condition variable, not yet park-and-redo");
#endif
}

static int64_t clock_ns(clockid_t id) {
    struct timespec t;
    if (clock_gettime(id, &t)) return 0;
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int64_t host_clock_monotonic_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
int64_t host_clock_coarse_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
int64_t host_clock_realtime_ns(void) { return clock_ns(CLOCK_REALTIME); }

// One wasm thread runs every guest thread, so the host knows only the instance's CPU time; a guest
// thread's own share is the M:1 execution context's to count (34-wasm.md section 6).
// Standard C's clock(); wasi-libc keeps it behind _WASI_EMULATED_PROCESS_CLOCKS (build_wasm.sh).
int64_t host_thread_cpu_ns(void) {
    clock_t used = clock();
    return used == (clock_t)-1 ? 0 : (int64_t)((double)used * 1e9 / CLOCKS_PER_SEC);
}

int host_online_cpus(void) { return atomic_load_explicit(&wasm_online_cpus, memory_order_relaxed); }

// Linux clock `clock`, from the host's (core/task/clock.h): realtime, the monotonic ones and
// boottime; the CPU clocks are core's (kernel_cpu_clock).
int host_clock_sample(uint32_t clock, int resolution, int64_t value[2]) {
    int64_t ns;
    switch (clock) {
    case 0: case 5: // REALTIME, REALTIME_COARSE
        ns = host_clock_realtime_ns();
        break;
    case 1: case 4: case 6: case 7: // MONOTONIC, _RAW, _COARSE, BOOTTIME
        ns = host_clock_monotonic_ns();
        break;
    default: return -LINUX_EINVAL;
    }
    if (resolution) ns = 1000; // performance.now()'s, at its finest
    value[0] = ns / 1000000000;
    value[1] = ns % 1000000000;
    return 0;
}

// The embedder's random bytes (WASI random_get: crypto.getRandomValues), 256 at a time as
// getentropy takes them.
int host_random_bytes(void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        size_t part = size - done < 256 ? size - done : 256;
        if (getentropy((unsigned char *)buffer + done, part)) return -LINUX_EIO;
        done += part;
    }
    return 0;
}

// One wasm thread runs every guest thread: the scheduler, not the host, gives the others a turn.
void host_thread_yield(void) {}

// No pages fault in a wasm memory.
void host_thread_faults(uint64_t *minor, uint64_t *major) { *minor = 0, *major = 0; }

#ifdef __wasm_atomics__
#include <stdarg.h>

// wasi-libc's stdio is built for one thread: its fprintf lends an unbuffered stream (stderr) a
// buffer of its own stack meanwhile, and another worker's write then took the memory between the
// two for the stream's. This one, which vmia-mt.wasm's sources get by that name
// (tools/build_wasm.sh), formats first and writes the text at once, which leaves the stream as it was.
int wasm_fprintf(FILE *restrict stream, const char *restrict format, ...) {
    char line[1024], *text = line;
    va_list arguments;
    va_start(arguments, format);
    int size = vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    if (size < 0) return size;
    if ((size_t)size >= sizeof line) {
        if (!(text = malloc((size_t)size + 1))) return -1;
        va_start(arguments, format);
        vsnprintf(text, (size_t)size + 1, format, arguments);
        va_end(arguments);
    }
    size_t written = fwrite(text, 1, (size_t)size, stream);
    if (text != line) free(text);
    return written == (size_t)size ? size : -1;
}

// Thread-safe segregated-freelist allocator for vmia-mt.wasm (wasi-libc's emmalloc is unlocked).
// Strong malloc/calloc/realloc/free/aligned_alloc/posix_memalign override emmalloc's weak exports.
// Magic tags guard against freeing pointers from libc's internal __libc_malloc (atexit/__tz/locale).
#include <string.h>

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

static unsigned char *wasm_pages_grow(size_t bytes) {
    size_t pages = (bytes >> 16) + ((bytes & 65535u) != 0);
    if (!pages) pages = 1;
    size_t prev = __builtin_wasm_memory_grow(0, pages);
    return prev == (size_t)-1 ? NULL : (unsigned char *)(prev << 16);
}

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
    unsigned char *fresh = wasm_pages_grow(want_slab);
    size_t slab = want_slab;
    if (!fresh) {
        fresh = wasm_pages_grow(need);
        if (!fresh) return -1;
        slab = ((need + 65535u) & ~(size_t)65535u);
    }
    heap_slab_cur = fresh;
    heap_slab_rem = slab;
    return 0;
}

static void *wasm_alloc_locked(size_t size) {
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
    unsigned char *fresh = wasm_pages_grow(total);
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

void *malloc(size_t size) {
    kernel_mutex_lock(&wasm_alloc_lock);
    void *p = wasm_alloc_locked(size);
    kernel_mutex_unlock(&wasm_alloc_lock);
    return p;
}

void *calloc(size_t nmemb, size_t size) {
    if (nmemb && size > SIZE_MAX / nmemb) return NULL;
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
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
    void *next = wasm_alloc_locked(size);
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

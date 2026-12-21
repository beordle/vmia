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
// Thread-safe segregated-freelist allocator for vmia-mt.wasm (wasi-libc's emmalloc is unlocked).
#include <string.h>

enum { WASM_ALLOC_CLASSES = 20, WASM_ALLOC_MIN_SHIFT = 5 }; // 32B .. 16MiB

typedef struct WasmFreeNode {
    struct WasmFreeNode *next;
} WasmFreeNode;

typedef struct {
    uint32_t cap;     // usable payload bytes
    uint32_t cls;     // size class index, or 0xFFFFFFFF for large/unpooled
    uint32_t base;    // original allocation start (for over-aligned blocks)
    uint32_t _pad;
} WasmAllocHdr;

static KernelMutex wasm_alloc_lock;
static WasmFreeNode *wasm_free_lists[WASM_ALLOC_CLASSES];
static uintptr_t wasm_bump_cur, wasm_bump_end;

static void *wasm_grow_locked(size_t bytes) {
    if (bytes > SIZE_MAX - 15u) return NULL;
    size_t aligned = (bytes + 15u) & ~(size_t)15u;
    if (aligned <= (size_t)(wasm_bump_end - wasm_bump_cur)) {
        void *p = (void *)wasm_bump_cur;
        wasm_bump_cur += aligned;
        return p;
    }
    size_t want = aligned < (256u << 10) ? (256u << 10) : aligned;
    if (want > SIZE_MAX - 65535u) return NULL;
    size_t pages = (want + 65535u) >> 16;
    size_t prev = __builtin_wasm_memory_grow(0, pages);
    if (prev == (size_t)-1) return NULL;
    uint64_t start64 = (uint64_t)prev << 16;
    uint64_t end64 = start64 + ((uint64_t)pages << 16);
    // Keep bump end strictly below 4 GiB wraparound in wasm32 linear memory.
    if (end64 > UINT32_MAX) end64 = UINT32_MAX & ~(uint64_t)15u;
    if (start64 + aligned <= end64) {
        wasm_bump_cur = (uintptr_t)(start64 + aligned);
        wasm_bump_end = (uintptr_t)end64;
        return (void *)(uintptr_t)start64;
    }
    return NULL;
}

static uint32_t wasm_size_class(size_t size, size_t *cap_out) {
    size_t cap = 1u << WASM_ALLOC_MIN_SHIFT;
    for (uint32_t c = 0; c < WASM_ALLOC_CLASSES; ++c, cap <<= 1) {
        if (size <= cap) {
            *cap_out = cap;
            return c;
        }
    }
    *cap_out = (size + 15u) & ~(size_t)15u;
    return 0xFFFFFFFFu;
}

static void *wasm_alloc_locked(size_t alignment, size_t size) {
    if (!size) size = 1;
    if (alignment < 16) alignment = 16;
    if (alignment == 16) {
        size_t cap = 0;
        uint32_t cls = wasm_size_class(size, &cap);
        if (cls < WASM_ALLOC_CLASSES && wasm_free_lists[cls]) {
            WasmFreeNode *node = wasm_free_lists[cls];
            wasm_free_lists[cls] = node->next;
            return node;
        }
        unsigned char *raw = wasm_grow_locked(sizeof(WasmAllocHdr) + cap);
        if (!raw) return NULL;
        WasmAllocHdr *h = (WasmAllocHdr *)raw;
        *h = (WasmAllocHdr){.cap = (uint32_t)cap, .cls = cls, .base = (uint32_t)(uintptr_t)raw};
        return raw + sizeof(WasmAllocHdr);
    }
    size_t total = sizeof(WasmAllocHdr) + alignment + size;
    unsigned char *raw = wasm_grow_locked(total);
    if (!raw) return NULL;
    uintptr_t payload = ((uintptr_t)raw + sizeof(WasmAllocHdr) + alignment - 1u) & ~(alignment - 1u);
    WasmAllocHdr *h = (WasmAllocHdr *)(payload - sizeof(WasmAllocHdr));
    *h = (WasmAllocHdr){.cap = (uint32_t)size, .cls = 0xFFFFFFFFu, .base = (uint32_t)(uintptr_t)raw};
    return (void *)payload;
}

static void wasm_free_locked(void *ptr) {
    if (!ptr) return;
    WasmAllocHdr *h = ((WasmAllocHdr *)ptr) - 1;
    if (h->cls < WASM_ALLOC_CLASSES) {
        WasmFreeNode *node = ptr;
        node->next = wasm_free_lists[h->cls];
        wasm_free_lists[h->cls] = node;
    }
}

void *malloc(size_t size) {
    kernel_mutex_lock(&wasm_alloc_lock);
    void *p = wasm_alloc_locked(16, size);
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
    WasmAllocHdr *h = ((WasmAllocHdr *)ptr) - 1;
    if (size <= h->cap) {
        kernel_mutex_unlock(&wasm_alloc_lock);
        return ptr;
    }
    size_t old_cap = h->cap;
    void *next = wasm_alloc_locked(16, size);
    if (next) {
        memcpy(next, ptr, old_cap);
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
    kernel_mutex_lock(&wasm_alloc_lock);
    void *p = wasm_alloc_locked(alignment, size);
    kernel_mutex_unlock(&wasm_alloc_lock);
    return p;
}

int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1))) return 22;
    void *p = aligned_alloc(alignment, size);
    if (!p) return 12;
    *memptr = p;
    return 0;
}
#endif

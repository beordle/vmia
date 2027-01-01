#ifndef ELF_RUNTIME_HOST_WASM_SYNC_H
#define ELF_RUNTIME_HOST_WASM_SYNC_H

// Lock and condition-variable types for the WebAssembly host. See core/host_sync.h.
//
// Two build modes from the same C source:
//   - Without __wasm_atomics__ (vmia.wasm, M:1, no SharedArrayBuffer): one wasm thread runs every
//     guest thread, so no kernel lock is ever contended; finding one held is a loud failure.
//   - With __wasm_atomics__ (vmia-mt.wasm, M:N, SharedArrayBuffer): multiple Web Workers / Node
//     worker_threads share linear memory and synchronize via memory.atomic.wait32 / notify.

#include <stdatomic.h>
#include <stdint.h>

// Stops the instance: a lock was found held, or a wait that cannot happen under M:1 happened.
_Noreturn void host_wasm_sync_broken(const char *what);
_Noreturn void host_wasm_sync_broken_at(const char *what, const char *held_file, int held_line,
                                        const char *at_file, int at_line);
void host_wasm_set_online_cpus(int cpus);

// How many pages the module's memory has grown to at least, whichever thread grew it, 0 before: raised
// before the new memory is used (host/wasm/linear_memory.c).
extern _Atomic uint32_t host_wasm_pages;

#ifdef __wasm_atomics__
typedef struct {
    _Atomic uint32_t word; // 0 = unlocked, 1 = locked (no waiters), 2 = locked (with waiters)
} KernelMutex;

typedef struct {
    _Atomic uint32_t word; // low 29 bits = readers, bit 29 = waiting writer, bit 30 = writer, bit 31 = sleepers
} KernelRwLock;

typedef struct {
    _Atomic uint32_t seq;
} KernelCond;

enum {
    WASM_RWLOCK_READERS = (1u << 29) - 1,
    WASM_RWLOCK_WAITING = 1u << 29,
    WASM_RWLOCK_WRITER = 1u << 30,
    WASM_RWLOCK_SLEEPERS = 1u << 31,
};

// Another thread grows the shared memory, and V8 tells this one at its next stack check. Until then
// memory.fill and memory.copy, waits and notifies, and in code its first compiler made every atomic
// access compare with the size from before, and trap at an address in the new part; an ordinary load or
// store does not. An address made on another thread comes here through a lock: whoever takes one learns
// the size first. Growing by nothing asks for it (embed/js/shared_memory.mjs does the same).
static inline void host_wasm_see_memory(void) {
    if (__builtin_expect(atomic_load_explicit(&host_wasm_pages, memory_order_acquire) >
                             (uint32_t)__builtin_wasm_memory_size(0), 0))
        (void)__builtin_wasm_memory_grow(0, 0);
}

static inline void kernel_mutex_init(KernelMutex *m) { atomic_init(&m->word, 0); }
static inline void kernel_mutex_destroy(KernelMutex *m) { (void)m; }

static inline int kernel_mutex_trylock(KernelMutex *m) {
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&m->word, &expected, 1, memory_order_acquire, memory_order_relaxed))
        return 0;
    host_wasm_see_memory();
    return 1;
}

static inline void kernel_mutex_lock(KernelMutex *m) {
    uint32_t c = 0;
    if (atomic_compare_exchange_strong_explicit(&m->word, &c, 1, memory_order_acquire, memory_order_relaxed)) {
        host_wasm_see_memory();
        return;
    }
    do {
        if (c == 2 || atomic_compare_exchange_strong_explicit(&m->word, &c, 2, memory_order_relaxed, memory_order_relaxed))
            __builtin_wasm_memory_atomic_wait32((int *)&m->word, 2, -1);
        c = 0;
    } while (!atomic_compare_exchange_strong_explicit(&m->word, &c, 2, memory_order_acquire, memory_order_relaxed));
    host_wasm_see_memory();
}

static inline void kernel_mutex_unlock(KernelMutex *m) {
    if (atomic_fetch_sub_explicit(&m->word, 1, memory_order_release) != 1) {
        atomic_store_explicit(&m->word, 0, memory_order_release);
        __builtin_wasm_memory_atomic_notify((int *)&m->word, 1);
    }
}

static inline void kernel_rwlock_init(KernelRwLock *l) { atomic_init(&l->word, 0); }
static inline void kernel_rwlock_destroy(KernelRwLock *l) { (void)l; }

static inline int kernel_rwlock_try_read_lock(KernelRwLock *l) {
    uint32_t cur = atomic_load_explicit(&l->word, memory_order_relaxed);
    for (;;) {
        if (cur & (WASM_RWLOCK_WRITER | WASM_RWLOCK_WAITING)) return 0;
        if (atomic_compare_exchange_weak_explicit(&l->word, &cur, cur + 1, memory_order_acquire, memory_order_relaxed)) {
            host_wasm_see_memory();
            return 1;
        }
    }
}

static inline void kernel_rwlock_read_lock(KernelRwLock *l) {
    for (;;) {
        uint32_t cur = atomic_load_explicit(&l->word, memory_order_relaxed);
        if (!(cur & (WASM_RWLOCK_WRITER | WASM_RWLOCK_WAITING))) {
            if (atomic_compare_exchange_weak_explicit(&l->word, &cur, cur + 1, memory_order_acquire, memory_order_relaxed)) {
                host_wasm_see_memory();
                return;
            }
            continue;
        }
        if (!(cur & WASM_RWLOCK_SLEEPERS)) {
            if (!atomic_compare_exchange_weak_explicit(&l->word, &cur, cur | WASM_RWLOCK_SLEEPERS, memory_order_relaxed,
                                                       memory_order_relaxed))
                continue;
            cur |= WASM_RWLOCK_SLEEPERS;
        }
        __builtin_wasm_memory_atomic_wait32((int *)&l->word, (int)cur, -1);
    }
}

static inline void kernel_rwlock_read_unlock(KernelRwLock *l) {
    uint32_t before = atomic_fetch_sub_explicit(&l->word, 1, memory_order_release);
    if ((before & WASM_RWLOCK_READERS) == 1 && (before & WASM_RWLOCK_SLEEPERS)) {
        // Only clear SLEEPERS if no writer/reader has already acquired the lock;
        // unconditional fetch_and(~SLEEPERS) can wipe a new writer's SLEEPERS bit and lose its wakeup.
        uint32_t cur = atomic_load_explicit(&l->word, memory_order_relaxed);
        while ((cur & (WASM_RWLOCK_READERS | WASM_RWLOCK_WRITER)) == 0 && (cur & WASM_RWLOCK_SLEEPERS)) {
            if (atomic_compare_exchange_weak_explicit(&l->word, &cur, cur & ~WASM_RWLOCK_SLEEPERS,
                                                      memory_order_relaxed, memory_order_relaxed))
                break;
        }
        __builtin_wasm_memory_atomic_notify((int *)&l->word, INT32_MAX);
    }
}

static inline void kernel_rwlock_write_lock(KernelRwLock *l) {
    for (;;) {
        uint32_t cur = atomic_load_explicit(&l->word, memory_order_relaxed);
        if (!(cur & (WASM_RWLOCK_WRITER | WASM_RWLOCK_READERS))) {
            uint32_t next = (cur & ~WASM_RWLOCK_WAITING) | WASM_RWLOCK_WRITER;
            if (atomic_compare_exchange_weak_explicit(&l->word, &cur, next, memory_order_acquire, memory_order_relaxed)) {
                host_wasm_see_memory();
                return;
            }
            continue;
        }
        uint32_t want = cur | WASM_RWLOCK_WAITING | WASM_RWLOCK_SLEEPERS;
        if (want != cur) {
            if (!atomic_compare_exchange_weak_explicit(&l->word, &cur, want, memory_order_relaxed, memory_order_relaxed))
                continue;
            cur = want;
        }
        __builtin_wasm_memory_atomic_wait32((int *)&l->word, (int)cur, -1);
    }
}

static inline void kernel_rwlock_write_unlock(KernelRwLock *l) {
    uint32_t before = atomic_fetch_and_explicit(&l->word, ~(uint32_t)(WASM_RWLOCK_WRITER | WASM_RWLOCK_SLEEPERS),
                                                memory_order_release);
    if (before & WASM_RWLOCK_SLEEPERS) __builtin_wasm_memory_atomic_notify((int *)&l->word, INT32_MAX);
}

static inline void kernel_cond_signal(KernelCond *c) {
    atomic_fetch_add_explicit(&c->seq, 1, memory_order_release);
    __builtin_wasm_memory_atomic_notify((int *)&c->seq, 1);
}

static inline void kernel_cond_broadcast(KernelCond *c) {
    atomic_fetch_add_explicit(&c->seq, 1, memory_order_release);
    __builtin_wasm_memory_atomic_notify((int *)&c->seq, INT32_MAX);
}

#else

typedef struct {
    uint8_t held;
    const char *held_file;
    int held_line;
} KernelMutex;

typedef struct {
    uint32_t readers;
    uint8_t writer;
} KernelRwLock;

// No thread can wait, so a condition variable has nothing to remember.
typedef struct {
    uint8_t unused;
} KernelCond;

static inline void kernel_mutex_init(KernelMutex *m) { m->held = 0; m->held_file = 0; m->held_line = 0; }
static inline void kernel_mutex_destroy(KernelMutex *m) { (void)m; }
static inline void kernel_mutex_lock_at(KernelMutex *m, const char *file, int line) {
    if (m->held) host_wasm_sync_broken_at("kernel mutex taken twice", m->held_file, m->held_line, file, line);
    m->held = 1;
    m->held_file = file;
    m->held_line = line;
}
static inline void kernel_mutex_unlock(KernelMutex *m) { m->held = 0; m->held_file = 0; m->held_line = 0; }
static inline int kernel_mutex_trylock_at(KernelMutex *m, const char *file, int line) {
    if (m->held) return 0;
    m->held = 1;
    m->held_file = file;
    m->held_line = line;
    return 1;
}
#define kernel_mutex_lock(m) kernel_mutex_lock_at((m), __func__, __LINE__)
#define kernel_mutex_trylock(m) kernel_mutex_trylock_at((m), __func__, __LINE__)

static inline void kernel_rwlock_init(KernelRwLock *l) { l->readers = 0, l->writer = 0; }
static inline void kernel_rwlock_destroy(KernelRwLock *l) { (void)l; }
static inline void kernel_rwlock_read_lock(KernelRwLock *l) {
    if (l->writer) host_wasm_sync_broken("kernel rwlock read while written");
    l->readers++;
}
// One thread: the lock is free unless this thread writes it.
static inline int kernel_rwlock_try_read_lock(KernelRwLock *l) {
    if (l->writer) return 0;
    l->readers++;
    return 1;
}
static inline void kernel_rwlock_read_unlock(KernelRwLock *l) { l->readers--; }
static inline void kernel_rwlock_write_lock(KernelRwLock *l) {
    if (l->writer || l->readers) host_wasm_sync_broken("kernel rwlock written while held");
    l->writer = 1;
}
static inline void kernel_rwlock_write_unlock(KernelRwLock *l) { l->writer = 0; }

static inline void kernel_cond_signal(KernelCond *c) { (void)c; }
static inline void kernel_cond_broadcast(KernelCond *c) { (void)c; }

#endif

#endif

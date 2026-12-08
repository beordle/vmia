#ifndef ELF_RUNTIME_HOST_WASM_SYNC_H
#define ELF_RUNTIME_HOST_WASM_SYNC_H

// Lock and condition-variable types for the WebAssembly host. See core/host_sync.h.
//
// The wasm host runs every guest thread of an instance on one wasm thread (M:1,
// refactor/34-wasm.md section 6), and a guest thread is only ever switched away from in guest
// code, never inside the kernel. So no kernel lock is ever contended: a lock records that it is
// held, and finding it held is a bug in the kernel, which stops the instance at once rather than
// deadlocking the only thread there is.

#include <stdint.h>

// Stops the instance: a lock was found held, or a wait that cannot happen under M:1 happened.
_Noreturn void host_wasm_sync_broken(const char *what);

typedef struct {
    uint8_t held;
} KernelMutex;

typedef struct {
    uint32_t readers;
    uint8_t writer;
} KernelRwLock;

// No thread can wait, so a condition variable has nothing to remember.
typedef struct {
    uint8_t unused;
} KernelCond;

static inline void kernel_mutex_init(KernelMutex *m) { m->held = 0; }
static inline void kernel_mutex_destroy(KernelMutex *m) { (void)m; }
static inline void kernel_mutex_lock(KernelMutex *m) {
    if (m->held) host_wasm_sync_broken("kernel mutex taken twice");
    m->held = 1;
}
static inline void kernel_mutex_unlock(KernelMutex *m) { m->held = 0; }
static inline int kernel_mutex_trylock(KernelMutex *m) {
    if (m->held) return 0;
    m->held = 1;
    return 1;
}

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

#ifndef ELF_RUNTIME_CORE_WAITER_H
#define ELF_RUNTIME_CORE_WAITER_H

#include "types.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK KernelMutex;
typedef CONDITION_VARIABLE KernelCond;
#else
#include <pthread.h>
typedef pthread_mutex_t KernelMutex;
typedef pthread_cond_t KernelCond;
#endif

// ============================================================================
// Global 8-Level Monotonic Lock Hierarchy (strictly Level i -> Level j, i < j)
//   Level 1: ProcessLock      (VMA / process table / exec / signal)
//   Level 2: MemoryLock       (GuestMemory / shadow code translation)
//   Level 3: VfsMountLock     (VFS mount table)
//   Level 4: FdTableLock      (GuestFdTable)
//   Level 5: FileObjLock      (KernelPipe / Eventfd / Timerfd / Epoll / Socket)
//   Level 6: FutexBucketLock  (KernelFutexBucket[64])
//   Level 7: WaiterQueueLock  (KernelWaiterQueue)
//   Level 8: ThreadBlockerLock(KernelThreadBlocker)
// Rule: NEVER acquire a lower-numbered lock while holding a higher-numbered one.
// ============================================================================

static inline void kernel_mutex_init(KernelMutex *m) {
#ifdef _WIN32
    InitializeSRWLock(m);
#else
    pthread_mutex_init(m, NULL);
#endif
}

static inline void kernel_mutex_destroy(KernelMutex *m) {
#ifdef _WIN32
    (void)m;
#else
    pthread_mutex_destroy(m);
#endif
}

static inline void kernel_mutex_lock(KernelMutex *m) {
#ifdef _WIN32
    AcquireSRWLockExclusive(m);
#else
    pthread_mutex_lock(m);
#endif
}

static inline void kernel_mutex_unlock(KernelMutex *m) {
#ifdef _WIN32
    ReleaseSRWLockExclusive(m);
#else
    pthread_mutex_unlock(m);
#endif
}

// Monotonic & realtime clocks in nanoseconds (consistent across futex, timerfd, epoll, ppoll).
int64_t kernel_clock_monotonic_ns(void);
int64_t kernel_clock_realtime_ns(void);

// Optional callback for waking an external poller (e.g. Windows WSAPoll self-wake socket or kqueue).
typedef void (*KernelWakeCallback)(void *ctx, uint32_t events);

// Level 8: Per-thread blocking primitive (stack-allocated for blocking syscalls).
typedef struct KernelThreadBlocker {
    KernelMutex lock;
    KernelCond cond;
    int signaled;
    uint32_t events;
    KernelWakeCallback wake_cb;
    void *wake_ctx;
} KernelThreadBlocker;

void kernel_blocker_init(KernelThreadBlocker *b);
void kernel_blocker_init_callback(KernelThreadBlocker *b, KernelWakeCallback cb, void *ctx);
void kernel_blocker_destroy(KernelThreadBlocker *b);
void kernel_blocker_reset(KernelThreadBlocker *b);
void kernel_blocker_signal(KernelThreadBlocker *b, uint32_t events);
// Waits until signaled or monotonic deadline_ns (< 0 means infinite).
// Returns 0 if signaled, -LINUX_ETIMEDOUT on timeout.
int kernel_blocker_wait_until(KernelThreadBlocker *b, int64_t deadline_ns);

typedef struct KernelWaiter {
    struct KernelWaiter *prev;
    struct KernelWaiter *next;
    struct KernelWaiterQueue *queue;
    KernelThreadBlocker *blocker;
    KernelWakeCallback wake_cb;
    void *wake_ctx;
    uint32_t interest_mask;
    int linked;
} KernelWaiter;

// Level 7: Intrusive subscriber list attached to any waitable kernel object.
typedef struct KernelWaiterQueue {
    KernelMutex lock;
    KernelWaiter *head;
    KernelWaiter *tail;
    _Atomic uint64_t rd_edge_gen;
    _Atomic uint64_t wr_edge_gen;
} KernelWaiterQueue;

void kernel_wq_init(KernelWaiterQueue *q);
void kernel_wq_destroy(KernelWaiterQueue *q);
void kernel_wq_add(KernelWaiterQueue *q, KernelWaiter *w);
void kernel_wq_remove(KernelWaiterQueue *q, KernelWaiter *w);
void kernel_wq_notify(KernelWaiterQueue *q, uint32_t events);
uint64_t kernel_wq_gen(const KernelWaiterQueue *q, int for_write);

// Optional hooks for releasing outer locks (Level 1..4) while sleeping on a ThreadBlocker.
typedef struct KernelBlockHooks {
    void (*unlock_before_sleep)(void *ctx);
    void (*lock_after_sleep)(void *ctx);
    void *ctx;
} KernelBlockHooks;

#endif

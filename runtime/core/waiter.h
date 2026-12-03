#ifndef ELF_RUNTIME_CORE_WAITER_H
#define ELF_RUNTIME_CORE_WAITER_H

#include "types.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "host_sync.h"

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

// kernel_clock_monotonic_ns and kernel_clock_realtime_ns (host_sync.h) are the clocks used
// consistently across futex, timerfd, epoll and ppoll.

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
typedef struct {
    void (*unlock_before_sleep)(void *ctx);
    void (*lock_after_sleep)(void *ctx);
    void *ctx;
} KernelBlockHooks;

#endif

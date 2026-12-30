#ifndef ELF_RUNTIME_CORE_WAITER_H
#define ELF_RUNTIME_CORE_WAITER_H

#include "core/types.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "core/host_sync.h"
#include "core/instance/record.h"

// ============================================================================
// Global 8-Level Monotonic Lock Hierarchy (strictly Level i -> Level j, i < j)
//   Level 1: (none: the host's own process lock, which no worker has any more)
//   Level 2: MemoryLock       (KernelLocks.mm: GuestMemory / shadow code translation)
//   Level 3: VfsMountLock     (VFS mount table)
//   Level 4: FdTableLock      (KernelLocks.files, read or write: GuestFdTable, mounts, cwd; then
//                              KernelLocks.signals: dispositions, thread list; then
//                              GuestFdTable.lock and a directory's position lock)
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
    RecordProducer producer; // first publisher, immutable until reset
    uint64_t published_ns;
    _Atomic int signaled; // scheduler observes readiness without taking every blocker lock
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

// Interruptible sleep, as Linux's TASK_INTERRUPTIBLE: like kernel_blocker_wait_until, but a
// signal the calling thread (kernel_current) can take ends the wait with -LINUX_EINTR, whether
// it was there before or arrives meanwhile. Without a current thread, the same as
// kernel_blocker_wait_until.
int kernel_blocker_wait_interruptible(KernelThreadBlocker *b, int64_t deadline_ns);
// For waits that retry ordinary signals: leave those pending, but still publish the
// blocker so exit, SIGKILL and SIGSTOP (including a snapshot freeze) can wake it.
int kernel_blocker_wait_control(KernelThreadBlocker *b, int64_t deadline_ns);
// For a wait that sleeps elsewhere (a host poll) and that b's wake callback ends: between these,
// a signal for the current thread calls the callback. The caller looks for signals itself.
void kernel_blocker_enter_interruptible(KernelThreadBlocker *b);
void kernel_blocker_leave_interruptible(void);

// A signal was posted that `task` may take: an interruptible wait it sleeps in looks again.
// Hosts that post signals from ordinary threads call it after kernel_signal_post; it takes
// locks, so not from a signal handler (where the host's own signal interrupts the sleep).
struct KernelTask;
void kernel_task_interrupt(struct KernelTask *task);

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
    _Atomic uint32_t waiter_count;
    _Atomic uint64_t rd_edge_gen;
    _Atomic uint64_t wr_edge_gen;
    // The queue of a watch of a point of the instance (core/event/wake.h): that point, which a
    // thread that sleeps on this queue alone may sleep for directly (kernel_wake_direct_wait).
    // NULL for any other queue.
    void *wake_point;
} KernelWaiterQueue;

void kernel_wq_init(KernelWaiterQueue *q);
// An inherited process-local queue keeps its edge generations and loses the parent's waiters.
void kernel_wq_forked(KernelWaiterQueue *q);
void kernel_wq_destroy(KernelWaiterQueue *q);
void kernel_wq_add(KernelWaiterQueue *q, KernelWaiter *w);
void kernel_wq_remove(KernelWaiterQueue *q, KernelWaiter *w);
// Returns how many subscribed waiters were signaled.
uint32_t kernel_wq_notify(KernelWaiterQueue *q, uint32_t events);
uint64_t kernel_wq_gen(const KernelWaiterQueue *q, int for_write);

// Optional hooks for releasing outer locks (Level 1..4) while sleeping on a ThreadBlocker.
typedef struct {
    void (*unlock_before_sleep)(void *ctx);
    void (*lock_after_sleep)(void *ctx);
    void *ctx;
} KernelBlockHooks;

#endif

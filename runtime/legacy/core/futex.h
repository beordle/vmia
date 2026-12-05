#ifndef ELF_RUNTIME_CORE_FUTEX_H
#define ELF_RUNTIME_CORE_FUTEX_H

#include "guest.h"
#include "waiter.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef SRWLOCK KernelFutexMutex;
typedef CONDITION_VARIABLE KernelFutexCond;
#else
#include <pthread.h>
typedef pthread_mutex_t KernelFutexMutex;
typedef pthread_cond_t KernelFutexCond;
#endif

enum {
    KERNEL_FUTEX_BUCKETS = 64,
    KERNEL_FUTEX_WAIT        = 0,
    KERNEL_FUTEX_WAKE        = 1,
    KERNEL_FUTEX_REQUEUE     = 3,
    KERNEL_FUTEX_CMP_REQUEUE = 4,
    KERNEL_FUTEX_WAKE_OP     = 5,
    KERNEL_FUTEX_LOCK_PI     = 6,
    KERNEL_FUTEX_UNLOCK_PI   = 7,
    KERNEL_FUTEX_TRYLOCK_PI  = 8,
    KERNEL_FUTEX_WAIT_BITSET = 9,
    KERNEL_FUTEX_WAKE_BITSET = 10,
    KERNEL_FUTEX_LOCK_PI2    = 13,
    KERNEL_FUTEX_PRIVATE_FLAG   = 128,
    KERNEL_FUTEX_CLOCK_REALTIME = 256,
    KERNEL_FUTEX_WAITERS        = 0x80000000u,
    KERNEL_FUTEX_OWNER_DIED     = 0x40000000u,
    KERNEL_FUTEX_TID_MASK       = 0x3fffffffu,
};

typedef struct KernelFutexWaiter KernelFutexWaiter;

typedef struct {
    KernelFutexMutex lock;
    KernelFutexWaiter *head;
    KernelFutexWaiter *tail;
} KernelFutexBucket;

typedef struct {
    KernelFutexBucket buckets[KERNEL_FUTEX_BUCKETS];
    _Atomic uint64_t interrupt_gen;
    int initialized;
} KernelFutexTable;

// Optional hooks for callers that hold an outer lock (e.g. process/memory lock)
// during syscall entry and must release it while sleeping in FUTEX_WAIT*.
// Release happens after enqueuing the waiter; re-acquire happens after dequeuing
// and releasing the bucket lock (strictly preserving outer -> bucket lock order).
typedef KernelBlockHooks KernelFutexHooks;

void kernel_futex_init(KernelFutexTable *table);
void kernel_futex_reset_after_fork(KernelFutexTable *table);

int64_t kernel_futex_op_tid(KernelFutexTable *table, const GuestMemory *memory,
                            const uint64_t args[6], const KernelFutexHooks *hooks, uint32_t tid);

int64_t kernel_futex_op(KernelFutexTable *table, const GuestMemory *memory,
                        const uint64_t args[6], const KernelFutexHooks *hooks);

// private_key is 1 for FUTEX_PRIVATE_FLAG and 0 for shared wakes such as clear_child_tid.
int kernel_futex_wake(KernelFutexTable *table, uint64_t address, int count,
                      unsigned private_key, uint32_t mask);

// Perform the encoded FUTEX_WAKE_OP update on a validated, aligned guest word.
int kernel_futex_apply_wake_op(uint32_t *word, uint32_t operation, int *comparison);

// Returns 1 if any thread is currently waiting on a futex word in [start, start + size).
int kernel_futex_has_waiter_in_range(KernelFutexTable *table, uint64_t start, uint64_t size);

// Bumps interrupt_gen and wakes all waiting threads with -EINTR (for signals / STW).
void kernel_futex_interrupt_all(KernelFutexTable *table);

// Interrupts only waiters belonging to `tid` with -EINTR (targeted tkill/tgkill).
void kernel_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid);

// Walks a thread's Linux robust_list_head on thread exit, marking FUTEX_OWNER_DIED and waking waiters.
void kernel_futex_exit_robust_list(KernelFutexTable *table, const GuestMemory *memory,
                                   uint64_t head_addr, uint32_t tid);

#endif

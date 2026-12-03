#ifndef ELF_RUNTIME_CORE_FUTEX_H
#define ELF_RUNTIME_CORE_FUTEX_H

#include "guest.h"
#include "types.h"
#include "waiter.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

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
    KERNEL_FUTEX_WAIT_REQUEUE_PI = 11,
    KERNEL_FUTEX_CMP_REQUEUE_PI  = 12,
    KERNEL_FUTEX_LOCK_PI2    = 13,
    KERNEL_FUTEX_PRIVATE_FLAG   = 128,
    KERNEL_FUTEX_CLOCK_REALTIME = 256,
    KERNEL_FUTEX_WAITERS        = 0x80000000u,
    KERNEL_FUTEX_OWNER_DIED     = 0x40000000u,
    KERNEL_FUTEX_TID_MASK       = 0x3fffffffu,
};

typedef struct KernelFutexWaiter KernelFutexWaiter;

typedef struct {
    KernelMutex lock;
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

struct KernelTask;
struct KernelProcessTable;

// Where the waiters of futex words sleep, for the futexes whose words hold a thread's tid, which
// core/ builds on plain waits and wakes: PI futexes and robust lists. A process's own table
// (kernel_futex_table_words), which reaches its own threads, or the host's futexes, which every
// process that maps a word shares (the Linux worker).
typedef struct KernelFutexWords {
    // Sleeps while the word at `address` holds `expected`, until a wake on it, `deadline` passes
    // (NULL: no limit; an absolute time on the realtime clock when `realtime`, else on the
    // monotonic one) or, when the words are interruptible, a signal `task` can take arrives.
    // Lets go of what the system call holds meanwhile. 0 (woken, the word changed, or woken
    // spuriously: the caller looks again), -ETIMEDOUT or -EINTR.
    int (*wait)(struct KernelFutexWords *words, struct KernelTask *task, const GuestMemory *memory,
                uint64_t address, uint32_t expected, const KernelTimespec *deadline, int realtime);
    // Wakes up to `count` waiters of the word at `address`; returns how many woke. Callable from a
    // host signal handler where the host's own futexes carry the words (a fatal signal walks the
    // robust lists).
    int (*wake)(struct KernelFutexWords *words, uint64_t address, int count);
    // Whether a signal ends a wait: FUTEX_LOCK_PI then returns -LINUX_ERESTARTNOINTR, which the
    // dispatcher starts again after the handler (kernel_syscall_exit), as Linux does.
    int interruptible;
    // kernel_futex_table_words's: the table, and what its waits let go of.
    KernelFutexTable *table;
    const KernelFutexHooks *hooks;
} KernelFutexWords;

void kernel_futex_init(KernelFutexTable *table);
void kernel_futex_reset_after_fork(KernelFutexTable *table);

// Words whose waiters sleep in `table`, letting go of `hooks` while they do.
void kernel_futex_table_words(KernelFutexWords *words, KernelFutexTable *table, const KernelFutexHooks *hooks,
                              int interruptible);

// futex(2) for thread `tid`. FUTEX_WAIT and FUTEX_WAIT_BITSET sleep interruptibly: a signal the
// calling thread (kernel_current) can take ends them with -LINUX_EINTR, also one that
// kernel_task_interrupt announces from another thread. The PI commands are kernel_futex_pi's over
// the table, which signals do not interrupt, with no process table to look owners up in.
int64_t kernel_futex_op_tid(KernelFutexTable *table, const GuestMemory *memory,
                            const uint64_t args[6], const KernelFutexHooks *hooks, uint32_t tid);

int64_t kernel_futex_op(KernelFutexTable *table, const GuestMemory *memory,
                        const uint64_t args[6], const KernelFutexHooks *hooks);

// Whether futex's operation `op` is a PI command: FUTEX_LOCK_PI, FUTEX_LOCK_PI2,
// FUTEX_TRYLOCK_PI, FUTEX_UNLOCK_PI, FUTEX_WAIT_REQUEUE_PI or FUTEX_CMP_REQUEUE_PI.
int kernel_futex_is_pi(uint64_t op);

// A PI command (kernel_futex_is_pi) of thread `tid` (`task`), over `words`. The word holds its
// owner's tid as the guest knows it (gettid): `tid` is the caller's, and an owner is looked up in
// `processes`, the instance's process table (NULL: owners are not looked up). As Linux,
// FUTEX_LOCK_PI fails with ESRCH when the word names no thread of the instance and EDEADLK when it
// names the caller, FUTEX_TRYLOCK_PI with EAGAIN on an owned word, FUTEX_UNLOCK_PI with EPERM on a
// word the caller does not own. A free word with FUTEX_OWNER_DIED is taken with the bit kept,
// which libc reports as EOWNERDEAD. An unlock frees the word and wakes its waiters, which take it
// in turn: no priority is inherited. FUTEX_WAIT_REQUEUE_PI waits on the first word and then takes
// the second; FUTEX_CMP_REQUEUE_PI wakes the waiters of the first, which then do.
int64_t kernel_futex_pi(KernelFutexWords *words, struct KernelTask *task, const GuestMemory *memory,
                        const uint64_t args[6], uint32_t tid, struct KernelProcessTable *processes);

int kernel_futex_wake(KernelFutexTable *table, uint64_t address, int count,
                      unsigned private_key, uint32_t mask);

// Returns 1 if any thread is currently waiting on a futex word in [start, start + size).
int kernel_futex_has_waiter_in_range(KernelFutexTable *table, uint64_t start, uint64_t size);

// Bumps interrupt_gen and wakes all waiting threads with -EINTR (for signals / STW).
void kernel_futex_interrupt_all(KernelFutexTable *table);

// Interrupts only waiters belonging to `tid` with -EINTR (targeted tkill/tgkill).
void kernel_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid);

// The robust list (set_robust_list) at `head_addr` of thread `tid`, which ends: each futex on it,
// and the one it was taking or freeing (list_op_pending), whose word still names `tid` (the
// guest's tid, as libc wrote it) gets FUTEX_OWNER_DIED in place of its owner, and a waiter wakes
// (every waiter of a PI futex). Callable from a host signal handler where `words` are.
void kernel_futex_exit_robust_list(KernelFutexWords *words, const GuestMemory *memory, uint64_t head_addr,
                                   uint32_t tid);

#endif

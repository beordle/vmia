#ifndef ELF_RUNTIME_CORE_FUTEX_H
#define ELF_RUNTIME_CORE_FUTEX_H

// futex(2) (refactor/04-kernel.md, "futex"; refactor/21-object-scope.md, sections 4 and 5.1).
//
// Keys. A futex is known by its key, as Linux's get_futex_key has it. A local key
// uses the word's address in the process and distinguishes operations with FUTEX_PRIVATE_FLAG
// from those without it. An unflagged operation on a word of a shared mapping (MAP_SHARED of
// anonymous memory, of a tmpfs file, of a host file) has a shared key, the mapping's object
// (core/instance/object.h) and the word's offset in it, the same in every process that maps it, wherever
// it does.
//
// Tables. A process's private keys wait in its own table (KernelFutexTable), which takes no lock
// but its buckets' and makes no host call. Shared keys wait in the instance's shared table
// (KernelSharedFutexTable), in the memory every process of the instance maps: a bounded array of
// waiter records queued in buckets, each bucket under a lock word, each record with a wake point
// that the waking process notifies through the waiting process's doorbell (core/event/wake.h), whose
// relay wakes the waiting thread. A table that shares none (KernelFutexTable.shared: the macOS
// workers', whose futexes are host/darwin/guest_futex.c's) keeps every key in its process's table.
// The Linux worker leaves all
// of this to the host's futexes, whose keys are its kernel's, the same ones.
//
// Across the two tables: FUTEX_WAKE_OP wakes each key in its own table; FUTEX_REQUEUE and
// FUTEX_CMP_REQUEUE from a private key to a shared one or back wake the waiters they would have
// moved (a spurious wake-up, which every caller of FUTEX_WAIT handles), since a waiter cannot
// change tables while it sleeps.
//
// Waiters are transient: a snapshot saves neither table. Freezing interrupts every wait, and the
// call starts again on restore (core/task/signal.h), so a restored instance starts with both tables
// empty and the waits come back as the calls start again.

#include "core/guest.h"
#include "core/instance/instance_limits.h"
#include "core/instance/object.h"
#include "core/types.h"
#include "core/event/waiter.h"
#include "core/event/wake.h"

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

// A futex's key (above): a shared one names an object and the word's offset in it; a private one
// names no object, and its offset encodes the word's address and the operation's namespace.
typedef struct {
    KernelObjectId object;
    uint64_t offset;
} KernelFutexKey;

static inline int kernel_futex_key_shared(KernelFutexKey key) { return kernel_object_valid(key.object); }

// The key of the word at `address` of `memory` for an operation with FUTEX_PRIVATE_FLAG
// (`private_op`) or without: a private one with the flag, when no shared mapping holds the word,
// or when `memory` has no objects (GuestMemory.objects).
KernelFutexKey kernel_futex_key(const GuestMemory *memory, uint64_t address, int private_op);

// ---- The instance's table of shared keys --------------------------------------------------------

enum { KERNEL_SHARED_FUTEX_BUCKETS = 64 };

// One waiting thread. Free while `pid` is 0; its process claims it, fills it and queues it under
// its bucket's lock, and frees it once it took it off the queue, or the process is gone.
typedef struct {
    _Atomic int32_t pid; // the host process it waits in (KernelProcessTable.self); 0: free
    uint32_t tid;        // the waiting thread
    // Under the lock of the bucket it is queued in.
    KernelFutexKey key;
    uint32_t mask;            // FUTEX_WAIT_BITSET's
    uint32_t next, prev;      // its bucket's queue (index + 1)
    _Atomic uint32_t state;   // queued, or woken (a waker took it off the queue)
    _Atomic uint32_t bucket;  // the bucket it is queued in: a requeue moves it, under both locks
    KernelWakePoint wake;     // what its waker notifies (core/event/wake.h)
} KernelSharedFutexWaiter;

typedef struct {
    _Atomic uint32_t lock;    // kernel_ptable_lock_word
    _Atomic uint32_t waiters; // Dekker-ordered count of queued/entering waiters for lock-free wake
    uint32_t head, tail;      // index + 1
} KernelSharedFutexBucket;

// In the instance's shared memory (core/instance/instance.h). Zeroed is formatted.
typedef struct {
    _Atomic uint32_t claimed_slots;      // currently claimed waiter records
    _Atomic uint32_t waiters_high_water; // max waiter index + 1 ever claimed
    KernelSharedFutexBucket buckets[KERNEL_SHARED_FUTEX_BUCKETS];
    KernelSharedFutexWaiter waiters[KERNEL_SHARED_FUTEX_WAITERS];
} KernelSharedFutexTable;

// A process's view of it: whose lock words it takes, and how it wakes another process.
typedef struct KernelFutexShared {
    KernelSharedFutexTable *table;
    KernelProcessTable *processes;
    KernelWake *wake;
} KernelFutexShared;

void kernel_futex_shared_attach(KernelFutexShared *view, KernelSharedFutexTable *table, KernelProcessTable *processes,
                                KernelWake *wake);
// Process `pid` (the host process of that guest pid) is gone: its waiters leave their queues, and
// their records are free. Until then a wake may still go to a waiter of a process that is ending,
// as on Linux, where a thread that is being killed may take a wake as it leaves its wait.
void kernel_futex_shared_process_gone(KernelFutexShared *view, int32_t pid);

// ---- A process's table ----------------------------------------------------------------------------

typedef struct KernelFutexWaiter KernelFutexWaiter;

typedef struct {
    KernelMutex lock;
    KernelFutexWaiter *head;
    KernelFutexWaiter *tail;
    _Atomic uint32_t waiters; // Dekker-ordered count of queued/entering waiters for lock-free wake
} KernelFutexBucket;

typedef struct {
    KernelFutexBucket buckets[KERNEL_FUTEX_BUCKETS];
    _Atomic uint64_t interrupt_gen;
    _Atomic uint64_t active_buckets; // bit i set iff buckets[i].waiters > 0
    _Atomic uint32_t total_waiters;
    int initialized;
    // Where its shared keys wait (kernel_futex_share); NULL: every key is private.
    KernelFutexShared *shared;
    // Counts the forks this table was reset after: a parked waiter of the parent's
    // (core/event/park.h) that its child's copy releases is on no queue of the child's.
    uint32_t epoch;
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
    // Wakes up to `count` waiters of the word at `address` of `memory`; returns how many woke.
    // Callable from a host signal handler where the host's own futexes carry the words (a fatal
    // signal walks the robust lists).
    int (*wake)(struct KernelFutexWords *words, const GuestMemory *memory, uint64_t address, int count);
    // Whether a signal ends a wait: FUTEX_LOCK_PI then returns -LINUX_ERESTARTNOINTR, which the
    // dispatcher starts again after the handler (kernel_syscall_exit), as Linux does.
    int interruptible;
    // kernel_futex_table_words's: the table, and what its waits let go of.
    KernelFutexTable *table;
    const KernelFutexHooks *hooks;
} KernelFutexWords;

void kernel_futex_init(KernelFutexTable *table);
// In a fork child whose memory the host's fork copied: empty again, its shared table kept.
void kernel_futex_reset_after_fork(KernelFutexTable *table);
// The shared keys of `table` wait in the instance's table `shared` views (NULL: none).
void kernel_futex_share(KernelFutexTable *table, KernelFutexShared *shared);

// Words whose waiters sleep in `table` (or its shared table: their keys are those of operations
// without FUTEX_PRIVATE_FLAG, as Linux's), letting go of `hooks` while they do.
void kernel_futex_table_words(KernelFutexWords *words, KernelFutexTable *table, const KernelFutexHooks *hooks,
                              int interruptible);

// A native thread with saved registers can finish an unobserved private wait
// without leaving guest execution if the word already differs. Zero: dispatch normally.
int kernel_futex_try_mismatch(const KernelFutexTable *table, struct KernelTask *task,
                              const uint64_t args[6], int64_t *value);

// futex(2) for thread `tid`. FUTEX_WAIT and FUTEX_WAIT_BITSET sleep interruptibly: a signal the
// calling thread (kernel_current) can take ends them with -LINUX_EINTR, also one that
// kernel_task_interrupt announces from another thread. The PI commands are kernel_futex_pi's over
// the table, which signals do not interrupt, with no process table to look owners up in.
int64_t kernel_futex_op_tid(KernelFutexTable *table, const GuestMemory *memory,
                            const uint64_t args[6], const KernelFutexHooks *hooks, uint32_t tid);

int64_t kernel_futex_op(KernelFutexTable *table, const GuestMemory *memory,
                        const uint64_t args[6], const KernelFutexHooks *hooks);

int kernel_futex_wait_private(KernelFutexTable *table, const GuestMemory *memory, uint64_t address,
                              uint32_t expected, const KernelTimespec *deadline,
                              const KernelFutexHooks *hooks, uint32_t tid);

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

// Wakes up to `count` waiters of the private key `address` whose bitset meets `mask`.
int kernel_futex_wake(KernelFutexTable *table, uint64_t address, int count, uint32_t mask);
// Wakes up to `count` waiters of the word at `address` of `memory`, by its key without
// FUTEX_PRIVATE_FLAG: the kernel's own wakes, as Linux's (CLONE_CHILD_CLEARTID's word).
int kernel_futex_wake_word(KernelFutexTable *table, const GuestMemory *memory, uint64_t address, int count);

// Returns 1 if any thread is currently waiting on a futex word in [start, start + size).
int kernel_futex_has_waiter_in_range(KernelFutexTable *table, uint64_t start, uint64_t size);

// Bumps interrupt_gen and wakes all waiting threads with -EINTR (for signals / STW). Both reach
// the waiters of private keys: what a table without a shared one has (macOS).
void kernel_futex_interrupt_all(KernelFutexTable *table);

// Interrupts only waiters belonging to `tid` with -EINTR (targeted tkill/tgkill).
void kernel_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid);

// The robust list (set_robust_list) at `head_addr` of thread `tid`, which ends: each futex on it,
// and the one it was taking or freeing (list_op_pending), whose word still names `tid` (the
// guest's tid, as libc wrote it) gets FUTEX_OWNER_DIED in place of its owner, and a waiter wakes
// (every waiter of a PI futex). `pointer_bytes` is the list's pointer width: 8, or 4 for IA-32's
// struct compat_robust_list_head. Callable from a host signal handler where `words` are.
void kernel_futex_exit_robust_list(KernelFutexWords *words, const GuestMemory *memory, uint64_t head_addr,
                                   uint32_t tid, size_t pointer_bytes);

#endif

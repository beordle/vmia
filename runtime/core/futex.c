#include "futex.h"
#include "errno_map.h"
#include "process_table.h"
#include "task.h"

#include <limits.h>
#include <string.h>

enum {
    FUTEX_NSEC_PER_SEC = 1000000000LL,
    FUTEX_OP_SET       = 0,
    FUTEX_OP_ADD       = 1,
    FUTEX_OP_OR        = 2,
    FUTEX_OP_ANDN      = 3,
    FUTEX_OP_XOR       = 4,
    FUTEX_OP_SHIFT     = 8,
    FUTEX_CMP_EQ       = 0,
    FUTEX_CMP_NE       = 1,
    FUTEX_CMP_LT       = 2,
    FUTEX_CMP_LE       = 3,
    FUTEX_CMP_GT       = 4,
    FUTEX_CMP_GE       = 5,
};

struct KernelFutexWaiter {
    struct KernelFutexWaiter *prev;
    struct KernelFutexWaiter *next;
    uint64_t address;
    unsigned private_key;
    uint32_t mask;
    uint32_t tid;
    _Atomic uint32_t bucket_idx;
    int linked;
    int woken;
    int interrupted;
    // What the waiting thread sleeps on. Wakers signal it with the waiter's bucket locked, which
    // the waiter also holds when it looks at `woken` and resets the blocker, so no wake-up is lost.
    KernelThreadBlocker blocker;
};

static inline uint32_t futex_hash(uint64_t address) {
    uint64_t mixed = (address >> 2) * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(mixed >> 58) & (KERNEL_FUTEX_BUCKETS - 1);
}

static inline void bucket_lock(KernelFutexBucket *b) { kernel_mutex_lock(&b->lock); }
static inline void bucket_unlock(KernelFutexBucket *b) { kernel_mutex_unlock(&b->lock); }

static void lock_two_buckets(KernelFutexTable *table, uint32_t b1, uint32_t b2) {
    if (b1 == b2) {
        bucket_lock(&table->buckets[b1]);
    } else if (b1 < b2) {
        bucket_lock(&table->buckets[b1]);
        bucket_lock(&table->buckets[b2]);
    } else {
        bucket_lock(&table->buckets[b2]);
        bucket_lock(&table->buckets[b1]);
    }
}

static void unlock_two_buckets(KernelFutexTable *table, uint32_t b1, uint32_t b2) {
    if (b1 == b2) {
        bucket_unlock(&table->buckets[b1]);
    } else if (b1 < b2) {
        bucket_unlock(&table->buckets[b2]);
        bucket_unlock(&table->buckets[b1]);
    } else {
        bucket_unlock(&table->buckets[b1]);
        bucket_unlock(&table->buckets[b2]);
    }
}

static void bucket_append(KernelFutexBucket *b, KernelFutexWaiter *w) {
    w->prev = b->tail;
    w->next = NULL;
    if (b->tail) b->tail->next = w;
    else b->head = w;
    b->tail = w;
    w->linked = 1;
}

static void bucket_unlink(KernelFutexBucket *b, KernelFutexWaiter *w) {
    if (!w->linked) return;
    if (w->prev) w->prev->next = w->next;
    else b->head = w->next;
    if (w->next) w->next->prev = w->prev;
    else b->tail = w->prev;
    w->prev = NULL;
    w->next = NULL;
    w->linked = 0;
}

void kernel_futex_init(KernelFutexTable *table) {
    memset(table, 0, sizeof(*table));
    for (size_t i = 0; i < KERNEL_FUTEX_BUCKETS; ++i) {
        kernel_mutex_init(&table->buckets[i].lock);
    }
    atomic_store_explicit(&table->interrupt_gen, 0, memory_order_relaxed);
    table->initialized = 1;
}

void kernel_futex_reset_after_fork(KernelFutexTable *table) {
    kernel_futex_init(table);
}

static int now_timespec(int realtime, KernelTimespec *out) {
    int64_t ns = realtime ? kernel_clock_realtime_ns() : kernel_clock_monotonic_ns();
    if (ns <= 0) return -LINUX_EIO;
    out->sec  = ns / FUTEX_NSEC_PER_SEC;
    out->nsec = ns % FUTEX_NSEC_PER_SEC;
    return 0;
}

static int parse_deadline(const GuestMemory *memory, uint64_t timeout_addr, int absolute,
                          int realtime, KernelTimespec *deadline) {
    int64_t raw[2];
    if (guest_memory_prefix(memory, (GuestAddress){timeout_addr}, sizeof(raw), GUEST_READ) != sizeof(raw))
        return -LINUX_EFAULT;
    memcpy(raw, guest_memory_data(memory, timeout_addr), sizeof(raw));
    if (raw[0] < 0 || raw[1] < 0 || raw[1] >= FUTEX_NSEC_PER_SEC)
        return -LINUX_EINVAL;
    deadline->sec  = raw[0];
    deadline->nsec = raw[1];
    if (absolute) return 0;

    KernelTimespec now;
    int err = now_timespec(realtime, &now);
    if (err) return err;
    if (__builtin_add_overflow(deadline->sec, now.sec, &deadline->sec))
        return -LINUX_EINVAL;
    deadline->nsec += now.nsec;
    if (deadline->nsec >= FUTEX_NSEC_PER_SEC) {
        deadline->nsec -= FUTEX_NSEC_PER_SEC;
        if (__builtin_add_overflow(deadline->sec, 1, &deadline->sec))
            return -LINUX_EINVAL;
    }
    return 0;
}

// Converts `deadline`, on the realtime or the monotonic clock, to a monotonic deadline as of now.
// Returns -LINUX_ETIMEDOUT when it has passed.
static int monotonic_deadline(const KernelTimespec *deadline, int realtime, int64_t *out) {
    KernelTimespec now;
    int err = now_timespec(realtime, &now);
    if (err) return err;
    int64_t rem_sec  = deadline->sec - now.sec;
    int64_t rem_nsec = deadline->nsec - now.nsec;
    if (rem_nsec < 0) {
        --rem_sec;
        rem_nsec += FUTEX_NSEC_PER_SEC;
    }
    if (rem_sec < 0 || (rem_sec == 0 && rem_nsec <= 0))
        return -LINUX_ETIMEDOUT;
    int64_t base = realtime ? kernel_clock_monotonic_ns() : now.sec * FUTEX_NSEC_PER_SEC + now.nsec;
    if (rem_sec > (INT64_MAX - base) / FUTEX_NSEC_PER_SEC - 1) {
        *out = -1; // too far away to tell from forever
        return 0;
    }
    *out = base + rem_sec * FUTEX_NSEC_PER_SEC + rem_nsec;
    return 0;
}

// Sleeps until `waiter`, queued in the bucket *bucket_index names and with that bucket locked, is
// woken (0), `deadline` passes on its own clock (-LINUX_ETIMEDOUT), or, when `interruptible`, the
// waiter is interrupted (kernel_futex_interrupt_*) or the calling thread can take a signal
// (-LINUX_EINTR, as kernel_blocker_wait_interruptible). The bucket is unlocked while it sleeps.
// FUTEX_REQUEUE may move the waiter to another bucket meanwhile: on return *bucket_index names the
// bucket that held it, still locked, and the waiter is no longer queued. A realtime deadline is
// converted again after every wake-up, so a change of the realtime clock moves it.
static int sleep_waiter(KernelFutexTable *table, KernelFutexWaiter *waiter, uint32_t *bucket_index,
                        const KernelTimespec *deadline, int realtime, int interruptible) {
    uint64_t start_gen = atomic_load_explicit(&table->interrupt_gen, memory_order_acquire);
    uint32_t cur = *bucket_index;
    int result = 0;
    for (;;) {
        for (;;) {
            uint32_t owner = atomic_load_explicit(&waiter->bucket_idx, memory_order_acquire);
            if (owner == cur) break;
            bucket_unlock(&table->buckets[cur]);
            cur = owner;
            bucket_lock(&table->buckets[cur]);
        }
        if (waiter->woken) {
            result = 0;
            break;
        }
        if (result) break;
        if (interruptible && (waiter->interrupted ||
                              atomic_load_explicit(&table->interrupt_gen, memory_order_acquire) != start_gen)) {
            result = -LINUX_EINTR;
            break;
        }
        int64_t until = -1;
        if (deadline && (result = monotonic_deadline(deadline, realtime, &until))) break;
        kernel_blocker_reset(&waiter->blocker);
        bucket_unlock(&table->buckets[cur]);
        result = interruptible ? kernel_blocker_wait_interruptible(&waiter->blocker, until)
                               : kernel_blocker_wait_until(&waiter->blocker, until);
        // The deadline's own clock decides whether it has passed, on the next round.
        if (result == -LINUX_ETIMEDOUT) result = 0;
        bucket_lock(&table->buckets[cur]);
    }
    bucket_unlink(&table->buckets[cur], waiter);
    *bucket_index = cur;
    return result;
}

static int wake_bucket_locked(KernelFutexBucket *bucket, uint64_t address, int count,
                              unsigned private_key, uint32_t mask) {
    int woken = 0;
    KernelFutexWaiter *cur = bucket->head;
    while (cur && woken < count) {
        KernelFutexWaiter *next = cur->next;
        if (!cur->woken && cur->address == address && cur->private_key == private_key &&
            (cur->mask & mask)) {
            cur->woken = 1;
            bucket_unlink(bucket, cur);
            kernel_blocker_signal(&cur->blocker, 0);
            ++woken;
        }
        cur = next;
    }
    return woken;
}

int kernel_futex_wake(KernelFutexTable *table, uint64_t address, int count,
                      unsigned private_key, uint32_t mask) {
    if (!table->initialized || count <= 0 || !mask) return 0;
    uint32_t bidx = futex_hash(address);
    KernelFutexBucket *bucket = &table->buckets[bidx];
    bucket_lock(bucket);
    int woken = wake_bucket_locked(bucket, address, count, private_key, mask);
    bucket_unlock(bucket);
    return woken;
}

int kernel_futex_has_waiter_in_range(KernelFutexTable *table, uint64_t start, uint64_t size) {
    if (!table->initialized || !size) return 0;
    for (size_t i = 0; i < KERNEL_FUTEX_BUCKETS; ++i) {
        KernelFutexBucket *b = &table->buckets[i];
        bucket_lock(b);
        for (KernelFutexWaiter *w = b->head; w; w = w->next) {
            if (w->address >= start && w->address - start < size) {
                bucket_unlock(b);
                return 1;
            }
        }
        bucket_unlock(b);
    }
    return 0;
}

void kernel_futex_interrupt_all(KernelFutexTable *table) {
    if (!table->initialized) return;
    atomic_fetch_add_explicit(&table->interrupt_gen, 1, memory_order_acq_rel);
    for (size_t i = 0; i < KERNEL_FUTEX_BUCKETS; ++i) {
        KernelFutexBucket *b = &table->buckets[i];
        bucket_lock(b);
        for (KernelFutexWaiter *w = b->head; w; w = w->next)
            kernel_blocker_signal(&w->blocker, 0);
        bucket_unlock(b);
    }
}

void kernel_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid) {
    if (!table->initialized || !tid) return;
    for (size_t i = 0; i < KERNEL_FUTEX_BUCKETS; ++i) {
        KernelFutexBucket *b = &table->buckets[i];
        bucket_lock(b);
        for (KernelFutexWaiter *w = b->head; w; w = w->next) {
            if (w->tid == tid) {
                w->interrupted = 1;
                kernel_blocker_signal(&w->blocker, 0);
            }
        }
        bucket_unlock(b);
    }
}

static inline int32_t sign_extend_12(uint32_t v) {
    v &= 0xfffu;
    if (v & 0x800u) v |= 0xfffff000u;
    return (int32_t)v;
}

static int apply_wake_op(uint32_t *word, uint32_t val3, int *cmp_passed) {
    uint32_t raw_op = (val3 >> 28) & 0xfu;
    uint32_t cmp    = (val3 >> 24) & 0xfu;
    int32_t oparg   = sign_extend_12((val3 >> 12) & 0xfffu);
    int32_t cmparg  = sign_extend_12(val3 & 0xfffu);
    if (raw_op & FUTEX_OP_SHIFT) oparg = (int32_t)(1u << (oparg & 31));
    uint32_t op = raw_op & 7u;
    if (op > FUTEX_OP_XOR || cmp > FUTEX_CMP_GE) return -LINUX_ENOSYS;

    uint32_t oldval = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    for (;;) {
        uint32_t newval = oldval;
        switch (op) {
        case FUTEX_OP_SET:  newval = (uint32_t)oparg; break;
        case FUTEX_OP_ADD:  newval = oldval + (uint32_t)oparg; break;
        case FUTEX_OP_OR:   newval = oldval | (uint32_t)oparg; break;
        case FUTEX_OP_ANDN: newval = oldval & ~(uint32_t)oparg; break;
        case FUTEX_OP_XOR:  newval = oldval ^ (uint32_t)oparg; break;
        }
        if (__atomic_compare_exchange_n(word, &oldval, newval, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            break;
    }

    int32_t s_old = (int32_t)oldval;
    switch (cmp) {
    case FUTEX_CMP_EQ: *cmp_passed = (s_old == cmparg); break;
    case FUTEX_CMP_NE: *cmp_passed = (s_old != cmparg); break;
    case FUTEX_CMP_LT: *cmp_passed = (s_old <  cmparg); break;
    case FUTEX_CMP_LE: *cmp_passed = (s_old <= cmparg); break;
    case FUTEX_CMP_GT: *cmp_passed = (s_old >  cmparg); break;
    case FUTEX_CMP_GE: *cmp_passed = (s_old >= cmparg); break;
    default:           *cmp_passed = 0; break;
    }
    return 0;
}

// Sleeps on the word at `address` (`word` in this process) while it holds `expected`, as thread
// `tid` with bitset `mask`: FUTEX_WAIT. 0, -EAGAIN when the word holds something else, -ETIMEDOUT,
// or -EINTR when `interruptible` (sleep_waiter).
static int wait_word(KernelFutexTable *table, const uint32_t *word, uint64_t address, uint32_t expected,
                     uint32_t mask, uint32_t tid, const KernelTimespec *deadline, int realtime,
                     const KernelFutexHooks *hooks, int interruptible) {
    uint32_t cur_b = futex_hash(address);
    bucket_lock(&table->buckets[cur_b]);
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
        bucket_unlock(&table->buckets[cur_b]);
        return -LINUX_EAGAIN;
    }

    KernelFutexWaiter waiter = {
        .address     = address,
        .private_key = 0,
        .mask        = mask,
        .tid         = tid,
        .linked      = 0,
        .woken       = 0,
        .interrupted = 0,
    };
    atomic_init(&waiter.bucket_idx, cur_b);
    kernel_blocker_init(&waiter.blocker);
    bucket_append(&table->buckets[cur_b], &waiter);

    // Release outer lock AFTER enqueuing waiter under bucket lock (strictly outer -> bucket order).
    if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);

    // A signal the thread can take ends the wait with EINTR, as in Linux. Linux restarts an
    // untimed wait after a handler with SA_RESTART (ERESTARTSYS) and a timed one never
    // (ERESTART_RESTARTBLOCK); restart_kind gives futex the former for both, so a relative
    // timeout can start again from its full length: a late wake-up, which callers tolerate.
    int wait_err = sleep_waiter(table, &waiter, &cur_b, deadline, realtime, interruptible);
    bucket_unlock(&table->buckets[cur_b]);
    kernel_blocker_destroy(&waiter.blocker);

    // Re-acquire outer lock ONLY AFTER releasing bucket lock (no lock-order inversion).
    if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
    return wait_err;
}

// ---- Words that hold a tid: PI futexes and robust lists ------------------------------------------

static int table_wait(KernelFutexWords *words, KernelTask *task, const GuestMemory *memory, uint64_t address,
                      uint32_t expected, const KernelTimespec *deadline, int realtime) {
    const uint32_t *word = (const uint32_t *)guest_memory_data(memory, address);
    int error = wait_word(words->table, word, address, expected, UINT32_MAX, task ? (uint32_t)task->tid : 0,
                          deadline, realtime, words->hooks, words->interruptible);
    return error == -LINUX_EAGAIN ? 0 : error;
}

static int table_wake(KernelFutexWords *words, uint64_t address, int count) {
    return kernel_futex_wake(words->table, address, count, 0, UINT32_MAX);
}

void kernel_futex_table_words(KernelFutexWords *words, KernelFutexTable *table, const KernelFutexHooks *hooks,
                              int interruptible) {
    *words = (KernelFutexWords){.wait = table_wait, .wake = table_wake, .interruptible = interruptible,
                                .table = table, .hooks = hooks};
}

int kernel_futex_is_pi(uint64_t op) {
    switch ((uint32_t)op & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME)) {
    case KERNEL_FUTEX_LOCK_PI: case KERNEL_FUTEX_LOCK_PI2: case KERNEL_FUTEX_TRYLOCK_PI: case KERNEL_FUTEX_UNLOCK_PI:
    case KERNEL_FUTEX_WAIT_REQUEUE_PI: case KERNEL_FUTEX_CMP_REQUEUE_PI:
        return 1;
    default:
        return 0;
    }
}

// A word the kernel writes: aligned, readable and writable. NULL otherwise.
static uint32_t *writable_word(const GuestMemory *memory, uint64_t address) {
    if ((address & 3u) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_READ | GUEST_WRITE) !=
            sizeof(uint32_t))
        return NULL;
    return (uint32_t *)guest_memory_data(memory, address);
}

// Whether no thread of the instance has tid `owner`: it ended, or never was.
static int owner_gone(KernelProcessTable *processes, uint32_t owner) {
    KernelPidRecord record;
    if (!processes) return 0;
    return kernel_ptable_get(processes, (int32_t)owner, &record) || record.state == KERNEL_PID_ZOMBIE ||
           (record.flags & KERNEL_PID_HOST_GONE);
}

// FUTEX_LOCK_PI and FUTEX_TRYLOCK_PI (`trying`) on the word at `address`.
static int64_t lock_pi(KernelFutexWords *words, KernelTask *task, const GuestMemory *memory, uint64_t address,
                       uint32_t tid, const KernelTimespec *deadline, int realtime, int trying,
                       KernelProcessTable *processes) {
    uint32_t *word = writable_word(memory, address);
    if (!word) return -LINUX_EFAULT;
    for (;;) {
        uint32_t value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        uint32_t owner = value & KERNEL_FUTEX_TID_MASK;
        if (!owner) {
            // Free, perhaps after its owner died: taken, with FUTEX_OWNER_DIED kept. The waiters,
            // which an unlock or the robust list woke, mark it again as they go back to sleep.
            if (__atomic_compare_exchange_n(word, &value, tid | (value & KERNEL_FUTEX_OWNER_DIED), 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return 0;
            continue;
        }
        if (owner == tid) return -LINUX_EDEADLK;
        // An owner that is no thread of the instance: one that died without a robust list to
        // free the word, or a tid that never was.
        if (owner_gone(processes, owner)) {
            if (__atomic_load_n(word, __ATOMIC_SEQ_CST) == value) return -LINUX_ESRCH;
            continue;
        }
        if (trying) return -LINUX_EAGAIN;
        if (!(value & KERNEL_FUTEX_WAITERS)) {
            if (!__atomic_compare_exchange_n(word, &value, value | KERNEL_FUTEX_WAITERS, 0, __ATOMIC_SEQ_CST,
                                            __ATOMIC_SEQ_CST))
                continue;
            value |= KERNEL_FUTEX_WAITERS;
        }
        int error = words->wait(words, task, memory, address, value, deadline, realtime);
        // A signal: the call starts again after the handler (Linux's ERESTARTNOINTR).
        if (error == -LINUX_EINTR) return -LINUX_ERESTARTNOINTR;
        if (error) return error;
    }
}

static int64_t unlock_pi(KernelFutexWords *words, const GuestMemory *memory, uint64_t address, uint32_t tid) {
    uint32_t *word = writable_word(memory, address);
    if (!word) return -LINUX_EFAULT;
    for (;;) {
        uint32_t value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        if ((value & KERNEL_FUTEX_TID_MASK) != tid) return -LINUX_EPERM;
        if (!__atomic_compare_exchange_n(word, &value, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
        if (value & KERNEL_FUTEX_WAITERS) words->wake(words, address, INT_MAX);
        return 0;
    }
}

int64_t kernel_futex_pi(KernelFutexWords *words, KernelTask *task, const GuestMemory *memory,
                        const uint64_t args[6], uint32_t tid, KernelProcessTable *processes) {
    uint64_t address = args[0];
    uint32_t op = (uint32_t)args[1];
    int realtime = (op & KERNEL_FUTEX_CLOCK_REALTIME) != 0;
    uint32_t cmd = op & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);
    if (realtime && cmd != KERNEL_FUTEX_LOCK_PI && cmd != KERNEL_FUTEX_LOCK_PI2 && cmd != KERNEL_FUTEX_WAIT_REQUEUE_PI)
        return -LINUX_ENOSYS;
    if (address & 3u) return -LINUX_EINVAL;
    tid &= KERNEL_FUTEX_TID_MASK;
    if (!tid) return -LINUX_EPERM; // a thread the kernel has no tid for cannot own a PI futex
    // Timeouts are absolute: FUTEX_LOCK_PI's on the realtime clock, the others' on the monotonic one
    // unless FUTEX_CLOCK_REALTIME.
    KernelTimespec deadline;
    int timed = cmd != KERNEL_FUTEX_TRYLOCK_PI && cmd != KERNEL_FUTEX_UNLOCK_PI &&
                cmd != KERNEL_FUTEX_CMP_REQUEUE_PI && args[3];
    if (cmd == KERNEL_FUTEX_LOCK_PI) realtime = 1;
    if (timed) {
        int error = parse_deadline(memory, args[3], 1, realtime, &deadline);
        if (error) return error;
    }
    switch (cmd) {
    case KERNEL_FUTEX_LOCK_PI: case KERNEL_FUTEX_LOCK_PI2: case KERNEL_FUTEX_TRYLOCK_PI:
        return lock_pi(words, task, memory, address, tid, timed ? &deadline : NULL, realtime,
                       cmd == KERNEL_FUTEX_TRYLOCK_PI, processes);
    case KERNEL_FUTEX_UNLOCK_PI:
        return unlock_pi(words, memory, address, tid);
    case KERNEL_FUTEX_WAIT_REQUEUE_PI: {
        // Waits on the condition's word, then takes the PI futex the requeue would have moved it to.
        uint64_t target = args[4];
        if (target == address || (target & 3u)) return -LINUX_EINVAL;
        if (!writable_word(memory, target)) return -LINUX_EFAULT;
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        const uint32_t *word = (const uint32_t *)guest_memory_data(memory, address);
        if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != (uint32_t)args[2]) return -LINUX_EAGAIN;
        int error = words->wait(words, task, memory, address, (uint32_t)args[2], timed ? &deadline : NULL, realtime);
        if (error == -LINUX_EINTR) return -LINUX_ERESTARTNOINTR;
        if (error) return error;
        return lock_pi(words, task, memory, target, tid, timed ? &deadline : NULL, realtime, 0, processes);
    }
    case KERNEL_FUTEX_CMP_REQUEUE_PI: {
        // Wakes the condition's waiters (FUTEX_WAIT_REQUEUE_PI), each of which takes the PI futex.
        uint64_t target = args[4];
        uint32_t moved = (uint32_t)args[3];
        if ((uint32_t)args[2] != 1 || target == address || (target & 3u) || (int32_t)moved < 0) return -LINUX_EINVAL;
        if (!writable_word(memory, target)) return -LINUX_EFAULT;
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        if (__atomic_load_n((const uint32_t *)guest_memory_data(memory, address), __ATOMIC_SEQ_CST) != (uint32_t)args[5])
            return -LINUX_EAGAIN;
        return words->wake(words, address, moved >= INT_MAX - 1 ? INT_MAX : (int)moved + 1);
    }
    default:
        return -LINUX_ENOSYS;
    }
}

// One futex of a robust list whose owner, thread `tid`, ended (Linux's handle_futex_death).
static void robust_futex_died(KernelFutexWords *words, const GuestMemory *memory, uint64_t address, uint32_t tid,
                              int pi, int pending) {
    uint32_t *word = writable_word(memory, address);
    if (!word) return;
    for (;;) {
        uint32_t value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        // The owner was freeing it and died before it woke a waiter: wake one now.
        if (pending && !pi && !value) {
            words->wake(words, address, 1);
            return;
        }
        if ((value & KERNEL_FUTEX_TID_MASK) != tid) return;
        uint32_t died = (value & KERNEL_FUTEX_WAITERS) | KERNEL_FUTEX_OWNER_DIED;
        if (!__atomic_compare_exchange_n(word, &value, died, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
        // A PI futex's waiters all wake and take it in turn (lock_pi).
        if (value & KERNEL_FUTEX_WAITERS) words->wake(words, address, pi ? INT_MAX : 1);
        return;
    }
}

void kernel_futex_exit_robust_list(KernelFutexWords *words, const GuestMemory *memory, uint64_t head_addr,
                                   uint32_t tid) {
    enum { ROBUST_LIST_LIMIT = 2048 };
    struct {
        uint64_t list_next;
        int64_t futex_offset;
        uint64_t list_op_pending;
    } head;
    tid &= KERNEL_FUTEX_TID_MASK;
    if (!head_addr || !tid || (head_addr & 7u) || guest_copy_in(memory, head_addr, &head, sizeof(head))) return;
    // Each entry's low bit says whether its futex is a PI one.
    uint64_t pending = head.list_op_pending & ~UINT64_C(1);
    uint64_t entry_raw = head.list_next;
    for (int count = 0; count < ROBUST_LIST_LIMIT; ++count) {
        uint64_t entry = entry_raw & ~UINT64_C(1);
        if (!entry || entry == head_addr) break;
        uint64_t next_raw;
        if (guest_copy_in(memory, entry, &next_raw, sizeof(next_raw))) break;
        // The pending entry, which may or may not be on the list yet, is handled last.
        if (entry != pending)
            robust_futex_died(words, memory, (uint64_t)((int64_t)entry + head.futex_offset), tid, (int)(entry_raw & 1u), 0);
        entry_raw = next_raw;
    }
    if (pending)
        robust_futex_died(words, memory, (uint64_t)((int64_t)pending + head.futex_offset), tid,
                          (int)(head.list_op_pending & 1u), 1);
}

int64_t kernel_futex_op_tid(KernelFutexTable *table, const GuestMemory *memory,
                            const uint64_t args[6], const KernelFutexHooks *hooks, uint32_t tid) {
    if (!table->initialized) return -LINUX_ENOSYS;
    uint64_t address = args[0];
    uint32_t op = (uint32_t)args[1];
    unsigned private_key = 0; // All futexes in this process share one address space.
    int realtime = (op & KERNEL_FUTEX_CLOCK_REALTIME) != 0;
    uint32_t cmd = op & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);

    int is_wait    = (cmd == KERNEL_FUTEX_WAIT || cmd == KERNEL_FUTEX_WAIT_BITSET);
    int is_wake    = (cmd == KERNEL_FUTEX_WAKE || cmd == KERNEL_FUTEX_WAKE_BITSET);
    int is_requeue = (cmd == KERNEL_FUTEX_REQUEUE || cmd == KERNEL_FUTEX_CMP_REQUEUE);
    int is_wake_op = (cmd == KERNEL_FUTEX_WAKE_OP);
    if (kernel_futex_is_pi(op)) {
        KernelFutexWords words;
        kernel_futex_table_words(&words, table, hooks, 0);
        return kernel_futex_pi(&words, NULL, memory, args, tid, NULL);
    }
    if (!is_wait && !is_wake && !is_requeue && !is_wake_op) return -LINUX_ENOSYS;
    if (realtime && cmd != KERNEL_FUTEX_WAIT_BITSET) return -LINUX_ENOSYS;

    uint32_t mask = (cmd == KERNEL_FUTEX_WAIT_BITSET || cmd == KERNEL_FUTEX_WAKE_BITSET)
                        ? (uint32_t)args[5]
                        : UINT32_MAX;
    if ((address & 3u) || !mask) return -LINUX_EINVAL;
    const uint32_t *word = NULL;
    if (!is_wake && !is_wake_op) {
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        word = (const uint32_t *)guest_memory_data(memory, address);
    }

    if (is_wake) {
        int count = (int)(uint32_t)args[2];
        if (count < 0) return -LINUX_EINVAL;
        return kernel_futex_wake(table, address, count, private_key, mask);
    }

    if (is_requeue) {
        uint64_t target = args[4];
        int wake_limit = (int)(uint32_t)args[2];
        int move_limit = (int)(uint32_t)args[3];
        if ((target & 3u) || wake_limit < 0 || move_limit < 0) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory, (GuestAddress){target}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -LINUX_EFAULT;

        uint32_t b1 = futex_hash(address);
        uint32_t b2 = futex_hash(target);
        lock_two_buckets(table, b1, b2);
        if (cmd == KERNEL_FUTEX_CMP_REQUEUE &&
            __atomic_load_n(word, __ATOMIC_SEQ_CST) != (uint32_t)args[5]) {
            unlock_two_buckets(table, b1, b2);
            return -LINUX_EAGAIN;
        }
        KernelFutexBucket *src = &table->buckets[b1];
        KernelFutexBucket *dst = &table->buckets[b2];
        int woken = wake_bucket_locked(src, address, wake_limit, private_key, UINT32_MAX);
        int moved = 0;
        if (address != target && move_limit > 0) {
            KernelFutexWaiter *cur = src->head;
            while (cur && moved < move_limit) {
                KernelFutexWaiter *next = cur->next;
                if (!cur->woken && cur->address == address && cur->private_key == private_key) {
                    cur->address = target;
                    if (b1 != b2) {
                        bucket_unlink(src, cur);
                        bucket_append(dst, cur);
                        // The waiter follows bucket_idx when it next wakes (sleep_waiter).
                        atomic_store_explicit(&cur->bucket_idx, b2, memory_order_release);
                    }
                    ++moved;
                }
                cur = next;
            }
        }
        unlock_two_buckets(table, b1, b2);
        return cmd == KERNEL_FUTEX_CMP_REQUEUE ? (int64_t)woken + moved : (int64_t)woken;
    }

    if (is_wake_op) {
        uint64_t target = args[4];
        int wake1 = (int)(uint32_t)args[2];
        int wake2 = (int)(uint32_t)args[3];
        if ((target & 3u) || wake1 < 0 || wake2 < 0) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory, (GuestAddress){target}, sizeof(uint32_t),
                                GUEST_READ | GUEST_WRITE) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        uint32_t *word2 = (uint32_t *)guest_memory_data(memory, target);
        uint32_t b1 = futex_hash(address);
        uint32_t b2 = futex_hash(target);
        lock_two_buckets(table, b1, b2);
        int cmp_passed = 0;
        int op_err = apply_wake_op(word2, (uint32_t)args[5], &cmp_passed);
        int woken = 0;
        if (!op_err) {
            woken = wake_bucket_locked(&table->buckets[b1], address, wake1, private_key, UINT32_MAX);
            if (cmp_passed)
                woken += wake_bucket_locked(&table->buckets[b2], target, wake2, private_key, UINT32_MAX);
        }
        unlock_two_buckets(table, b1, b2);
        return op_err ? op_err : (int64_t)woken;
    }

    // FUTEX_WAIT / FUTEX_WAIT_BITSET
    KernelTimespec deadline = {0, 0};
    int has_timeout = (args[3] != 0);
    if (has_timeout) {
        int err = parse_deadline(memory, args[3], cmd == KERNEL_FUTEX_WAIT_BITSET, realtime, &deadline);
        if (err) return err;
    }

    return wait_word(table, word, address, (uint32_t)args[2], mask, tid, has_timeout ? &deadline : NULL, realtime,
                     hooks, 1);
}

int64_t kernel_futex_op(KernelFutexTable *table, const GuestMemory *memory,
                        const uint64_t args[6], const KernelFutexHooks *hooks) {
    return kernel_futex_op_tid(table, memory, args, hooks, 0);
}

#include "futex.h"
#include "errno_map.h"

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
    int pi;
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

static void handle_robust_futex_death(KernelFutexTable *table, const GuestMemory *memory,
                                      uint64_t futex_addr, uint32_t tid, int is_pi) {
    if ((futex_addr & 3u) ||
        guest_memory_prefix(memory, (GuestAddress){futex_addr}, sizeof(uint32_t),
                            GUEST_READ | GUEST_WRITE) != sizeof(uint32_t))
        return;
    uint32_t *word = (uint32_t *)guest_memory_data(memory, futex_addr);
    uint32_t bidx = futex_hash(futex_addr);
    KernelFutexBucket *bucket = &table->buckets[bidx];
    bucket_lock(bucket);
    for (;;) {
        uint32_t uval = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        if ((uval & KERNEL_FUTEX_TID_MASK) != tid) break;
        uint32_t nval = (uval & KERNEL_FUTEX_WAITERS) | KERNEL_FUTEX_OWNER_DIED;
        if (is_pi) {
            // Find first PI waiter and hand off ownership with OWNER_DIED set.
            KernelFutexWaiter *first = NULL;
            int more = 0;
            for (KernelFutexWaiter *w = bucket->head; w; w = w->next) {
                if (!w->woken && w->address == futex_addr && w->pi) {
                    if (!first) first = w;
                    else { more = 1; break; }
                }
            }
            if (first) {
                nval = (first->tid & KERNEL_FUTEX_TID_MASK) | KERNEL_FUTEX_OWNER_DIED |
                       (more ? KERNEL_FUTEX_WAITERS : 0u);
                if (!__atomic_compare_exchange_n(word, &uval, nval, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                    continue;
                first->woken = 1;
                bucket_unlink(bucket, first);
                kernel_blocker_signal(&first->blocker, 0);
                break;
            }
        }
        if (!__atomic_compare_exchange_n(word, &uval, nval, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        if (uval & KERNEL_FUTEX_WAITERS)
            wake_bucket_locked(bucket, futex_addr, 1, 0, UINT32_MAX);
        break;
    }
    bucket_unlock(bucket);
}

void kernel_futex_exit_robust_list(KernelFutexTable *table, const GuestMemory *memory,
                                   uint64_t head_addr, uint32_t tid) {
    if (!table->initialized || !head_addr || !tid || (head_addr & 7u)) return;
    struct {
        uint64_t list_next;
        int64_t  futex_offset;
        uint64_t list_op_pending;
    } head;
    if (guest_memory_prefix(memory, (GuestAddress){head_addr}, sizeof(head), GUEST_READ) != sizeof(head))
        return;
    memcpy(&head, guest_memory_data(memory, head_addr), sizeof(head));

    uint64_t pending_raw = head.list_op_pending;
    uint64_t pending_ptr = pending_raw & ~UINT64_C(1);
    int pending_pi = (int)(pending_raw & 1u);

    uint64_t entry_raw = head.list_next;
    for (int count = 0; count < 2048; ++count) {
        uint64_t entry = entry_raw & ~UINT64_C(1);
        int is_pi = (int)(entry_raw & 1u);
        if (!entry || entry == head_addr) break;
        uint64_t next_raw = 0;
        if (guest_memory_prefix(memory, (GuestAddress){entry}, sizeof(next_raw), GUEST_READ) != sizeof(next_raw))
            break;
        memcpy(&next_raw, guest_memory_data(memory, entry), sizeof(next_raw));
        if (entry != pending_ptr) {
            uint64_t faddr = (uint64_t)((int64_t)entry + head.futex_offset);
            handle_robust_futex_death(table, memory, faddr, tid, is_pi);
        }
        if (next_raw == entry_raw) break;
        entry_raw = next_raw;
    }
    if (pending_ptr) {
        uint64_t faddr = (uint64_t)((int64_t)pending_ptr + head.futex_offset);
        handle_robust_futex_death(table, memory, faddr, tid, pending_pi);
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
    int is_lock_pi = (cmd == KERNEL_FUTEX_LOCK_PI || cmd == KERNEL_FUTEX_LOCK_PI2 || cmd == KERNEL_FUTEX_TRYLOCK_PI);
    int is_unlock_pi = (cmd == KERNEL_FUTEX_UNLOCK_PI);
    if (!is_wait && !is_wake && !is_requeue && !is_wake_op && !is_lock_pi && !is_unlock_pi)
        return -LINUX_ENOSYS;
    if (realtime && cmd != KERNEL_FUTEX_WAIT_BITSET && cmd != KERNEL_FUTEX_LOCK_PI && cmd != KERNEL_FUTEX_LOCK_PI2)
        return -LINUX_ENOSYS;

    uint32_t mask = (cmd == KERNEL_FUTEX_WAIT_BITSET || cmd == KERNEL_FUTEX_WAKE_BITSET)
                        ? (uint32_t)args[5]
                        : UINT32_MAX;
    if ((address & 3u) || !mask) return -LINUX_EINVAL;
    const uint32_t *word = NULL;
    if (!is_wake && !is_wake_op) {
        unsigned req_access = (is_lock_pi || is_unlock_pi) ? (GUEST_READ | GUEST_WRITE) : GUEST_READ;
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), req_access) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        word = (const uint32_t *)guest_memory_data(memory, address);
    }

    if (is_unlock_pi) {
        uint32_t *mword = (uint32_t *)guest_memory_data(memory, address);
        uint32_t cur_b = futex_hash(address);
        KernelFutexBucket *bucket = &table->buckets[cur_b];
        bucket_lock(bucket);
        uint32_t uval = __atomic_load_n(mword, __ATOMIC_SEQ_CST);
        if ((uval & KERNEL_FUTEX_TID_MASK) != (tid & KERNEL_FUTEX_TID_MASK)) {
            bucket_unlock(bucket);
            return -LINUX_EPERM;
        }
        KernelFutexWaiter *first = NULL;
        int more = 0;
        for (KernelFutexWaiter *w = bucket->head; w; w = w->next) {
            if (!w->woken && w->address == address && w->pi) {
                if (!first) first = w;
                else { more = 1; break; }
            }
        }
        if (first) {
            uint32_t nval = (first->tid & KERNEL_FUTEX_TID_MASK) | (more ? KERNEL_FUTEX_WAITERS : 0u);
            __atomic_store_n(mword, nval, __ATOMIC_SEQ_CST);
            first->woken = 1;
            bucket_unlink(bucket, first);
            kernel_blocker_signal(&first->blocker, 0);
        } else {
            __atomic_store_n(mword, 0u, __ATOMIC_SEQ_CST);
        }
        bucket_unlock(bucket);
        return 0;
    }

    if (is_lock_pi) {
        uint32_t *mword = (uint32_t *)guest_memory_data(memory, address);
        uint32_t my_tid = tid & KERNEL_FUTEX_TID_MASK;
        if (!my_tid) my_tid = 1;
        int pi_realtime = (cmd == KERNEL_FUTEX_LOCK_PI) ? 1 : realtime;
        KernelTimespec deadline = {0, 0};
        int has_timeout = (cmd != KERNEL_FUTEX_TRYLOCK_PI && args[3] != 0);
        if (has_timeout) {
            int err = parse_deadline(memory, args[3], 1, pi_realtime, &deadline);
            if (err) return err;
        }
        uint32_t cur_b = futex_hash(address);
        KernelFutexBucket *bucket = &table->buckets[cur_b];
        bucket_lock(bucket);
        for (;;) {
            uint32_t uval = __atomic_load_n(mword, __ATOMIC_SEQ_CST);
            uint32_t owner = uval & KERNEL_FUTEX_TID_MASK;
            if (owner == my_tid) {
                bucket_unlock(bucket);
                return -LINUX_EDEADLK;
            }
            if (owner == 0) {
                int has_other = 0;
                for (KernelFutexWaiter *w = bucket->head; w; w = w->next)
                    if (!w->woken && w->address == address && w->pi) { has_other = 1; break; }
                uint32_t nval = my_tid | (uval & KERNEL_FUTEX_OWNER_DIED) |
                                (has_other ? KERNEL_FUTEX_WAITERS : 0u);
                if (__atomic_compare_exchange_n(mword, &uval, nval, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                    bucket_unlock(bucket);
                    return 0;
                }
                continue;
            }
            if (cmd == KERNEL_FUTEX_TRYLOCK_PI) {
                bucket_unlock(bucket);
                return -LINUX_EAGAIN;
            }
            if (!(uval & KERNEL_FUTEX_WAITERS)) {
                if (!__atomic_compare_exchange_n(mword, &uval, uval | KERNEL_FUTEX_WAITERS, 0,
                                                 __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                    continue;
            }
            break;
        }
        KernelFutexWaiter waiter = {
            .address = address, .private_key = private_key, .mask = UINT32_MAX,
            .tid = my_tid, .linked = 0, .woken = 0, .interrupted = 0, .pi = 1,
        };
        atomic_init(&waiter.bucket_idx, cur_b);
        kernel_blocker_init(&waiter.blocker);
        bucket_append(bucket, &waiter);
        if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
        // Signals do not end this wait. Linux interrupts FUTEX_LOCK_PI but restarts it after the
        // handler whatever the handler's flags (ERESTARTNOINTR), so the caller never sees EINTR;
        // GuestAbi.restart_kind cannot say that for one futex command, and libc takes an EINTR
        // here for having the lock. Signals for this thread wait until it has the lock or the
        // timeout passes.
        int wait_err = sleep_waiter(table, &waiter, &cur_b, has_timeout ? &deadline : NULL, pi_realtime, 0);
        int got_lock = waiter.woken;
        if (!got_lock) {
            // If no more PI waiters remain, clear FUTEX_WAITERS if still held by someone else.
            int any = 0;
            for (KernelFutexWaiter *w = bucket->head; w; w = w->next)
                if (!w->woken && w->address == address && w->pi) { any = 1; break; }
            if (!any) {
                uint32_t uval = __atomic_load_n(mword, __ATOMIC_SEQ_CST);
                if ((uval & KERNEL_FUTEX_WAITERS) && (uval & KERNEL_FUTEX_TID_MASK) != my_tid)
                    __atomic_compare_exchange_n(mword, &uval, uval & ~KERNEL_FUTEX_WAITERS, 0,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            }
        }
        bucket_unlock(bucket);
        kernel_blocker_destroy(&waiter.blocker);
        if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
        return got_lock ? 0 : wait_err;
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

    uint32_t cur_b = futex_hash(address);
    bucket_lock(&table->buckets[cur_b]);
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != (uint32_t)args[2]) {
        bucket_unlock(&table->buckets[cur_b]);
        return -LINUX_EAGAIN;
    }

    KernelFutexWaiter waiter = {
        .address     = address,
        .private_key = private_key,
        .mask        = mask,
        .tid         = tid,
        .linked      = 0,
        .woken       = 0,
        .interrupted = 0,
        .pi          = 0,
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
    int wait_err = sleep_waiter(table, &waiter, &cur_b, has_timeout ? &deadline : NULL, realtime, 1);
    bucket_unlock(&table->buckets[cur_b]);
    kernel_blocker_destroy(&waiter.blocker);

    // Re-acquire outer lock ONLY AFTER releasing bucket lock (no lock-order inversion).
    if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);

    return wait_err;
}

int64_t kernel_futex_op(KernelFutexTable *table, const GuestMemory *memory,
                        const uint64_t args[6], const KernelFutexHooks *hooks) {
    return kernel_futex_op_tid(table, memory, args, hooks, 0);
}

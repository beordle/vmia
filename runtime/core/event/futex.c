#include "core/event/futex.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/instance/process_table.h"
#include "core/event/park.h"
#include "core/task/task.h"

#include <limits.h>
#include <stdlib.h>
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


// ---- Keys ---------------------------------------------------------------------------------------

static KernelFutexKey local_key(uint64_t address, int private_op) {
    // Futex words are four-byte aligned. An unflagged operation on a private mapping stays in
    // this process's table, in a different namespace from FUTEX_PRIVATE_FLAG.
    return (KernelFutexKey){.offset = private_op ? address : address | UINT64_C(1)};
}

KernelFutexKey kernel_futex_key(const GuestMemory *memory, uint64_t address, int private_op) {
    KernelFutexKey key = local_key(address, private_op);
    size_t index;
    if (private_op || !memory->objects || !mm_find_region(memory, address, &index)) return key;
    const GuestRegion *region = guest_region_at(memory, index);
    if (!(region->permissions & GUEST_SHARED) || !kernel_object_valid(region->object)) return key;
    return (KernelFutexKey){.object = region->object, .offset = region->offset + (address - region->start.value)};
}

static int same_key(KernelFutexKey a, KernelFutexKey b) {
    return a.offset == b.offset && kernel_object_same(a.object, b.object);
}

// Tables without a shared view still distinguish flagged and unflagged operations locally.
static KernelFutexKey key_of(const KernelFutexTable *table, const GuestMemory *memory, uint64_t address,
                             int private_op) {
    return table->shared ? kernel_futex_key(memory, address, private_op) : local_key(address, private_op);
}

// ---- Time ---------------------------------------------------------------------------------------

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
    guest_memory_read(memory, timeout_addr, raw, sizeof(raw));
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

// Sleeps on `blocker` until it is signaled, `until` (monotonic; < 0: never) or, when
// `interruptible`, a signal the calling thread can take (-LINUX_EINTR). Passing `until` is 0: the
// deadline's own clock decides whether it passed (monotonic_deadline).
static int sleep_once(KernelThreadBlocker *blocker, int64_t until, int interruptible) {
    int result = interruptible ? kernel_blocker_wait_interruptible(blocker, until)
                               : kernel_blocker_wait_until(blocker, until);
    return result == -LINUX_ETIMEDOUT ? 0 : result;
}

static void unlock_outer(const KernelFutexHooks *hooks) {
    if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
}

static void lock_outer(const KernelFutexHooks *hooks) {
    if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
}

// ---- A process's table: private keys ------------------------------------------------------------

struct KernelFutexWaiter {
    struct KernelFutexWaiter *prev;
    struct KernelFutexWaiter *next;
    uint64_t address;
    uint32_t mask;
    uint32_t tid;
    _Atomic uint32_t bucket_idx;
    int linked;
    int woken;
    int interrupted;
    // What the waiting thread sleeps on: its own, or its park's (core/event/park.h). Wakers
    // signal it with the waiter's bucket locked, which the waiter also holds when it looks at
    // `woken` and resets the blocker, so no wake-up is lost.
    KernelThreadBlocker *blocker;
    KernelThreadBlocker own;
    // What ends the wait besides a wake-up: its deadline, and the table's interrupts since it began.
    KernelTimespec deadline;
    int has_deadline, realtime;
    uint64_t start_gen;
    // A parked waiter's table, and its epoch then (KernelFutexTable.epoch).
    KernelFutexTable *table;
    uint32_t epoch;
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

static void bucket_link_tail(KernelFutexBucket *b, KernelFutexWaiter *w) {
    w->prev = b->tail;
    w->next = NULL;
    if (b->tail) b->tail->next = w;
    else b->head = w;
    b->tail = w;
    w->linked = 1;
}

static inline void bucket_waiters_inc(KernelFutexTable *table, KernelFutexBucket *b) {
    if (atomic_fetch_add_explicit(&b->waiters, 1u, memory_order_seq_cst) == 0u) {
        size_t idx = (size_t)(b - table->buckets);
        atomic_fetch_or_explicit(&table->active_buckets, UINT64_C(1) << idx, memory_order_seq_cst);
    }
}

static inline void bucket_waiters_dec(KernelFutexTable *table, KernelFutexBucket *b) {
    if (atomic_fetch_sub_explicit(&b->waiters, 1u, memory_order_relaxed) == 1u) {
        size_t idx = (size_t)(b - table->buckets);
        atomic_fetch_and_explicit(&table->active_buckets, ~(UINT64_C(1) << idx), memory_order_release);
    }
}

static void bucket_unlink(KernelFutexTable *table, KernelFutexBucket *b, KernelFutexWaiter *w) {
    if (!w->linked) return;
    if (w->prev) w->prev->next = w->next;
    else b->head = w->next;
    if (w->next) w->next->prev = w->prev;
    else b->tail = w->prev;
    w->prev = NULL;
    w->next = NULL;
    w->linked = 0;
    bucket_waiters_dec(table, b);
    atomic_fetch_sub_explicit(&table->total_waiters, 1u, memory_order_relaxed);
}

static void bucket_move(KernelFutexTable *table, KernelFutexBucket *src, KernelFutexBucket *dst, KernelFutexWaiter *w) {
    // Publish dst->waiters before unlinking from src so a lock-free private_wake(dst) cannot miss w.
    bucket_waiters_inc(table, dst);
    if (w->prev) w->prev->next = w->next;
    else src->head = w->next;
    if (w->next) w->next->prev = w->prev;
    else src->tail = w->prev;
    w->prev = dst->tail;
    w->next = NULL;
    if (dst->tail) dst->tail->next = w;
    else dst->head = w;
    dst->tail = w;
    bucket_waiters_dec(table, src);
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
    KernelFutexShared *shared = table->shared;
    uint32_t epoch = table->epoch + 1;
    kernel_futex_init(table);
    table->shared = shared;
    table->epoch = epoch;
}

void kernel_futex_share(KernelFutexTable *table, KernelFutexShared *shared) { table->shared = shared; }

// With the bucket *cur names locked: follows the waiter to the bucket that holds it now, which
// FUTEX_REQUEUE may have moved it to, and leaves that one locked in *cur.
static void follow_waiter(KernelFutexTable *table, KernelFutexWaiter *waiter, uint32_t *cur) {
    for (;;) {
        uint32_t owner = atomic_load_explicit(&waiter->bucket_idx, memory_order_acquire);
        if (owner == *cur) return;
        bucket_unlock(&table->buckets[*cur]);
        *cur = owner;
        bucket_lock(&table->buckets[*cur]);
    }
}

// What the wait of `waiter`, its bucket *cur locked (follow_waiter), comes to now: 0 when it was
// woken, -LINUX_ETIMEDOUT when its deadline passed on its own clock, -LINUX_EINTR when
// `interruptible` and it was interrupted (kernel_futex_interrupt_*), or 1 to wait on, until *until
// (monotonic; < 0: never). A realtime deadline is converted again each time, so a change of the
// realtime clock moves it.
static int waiter_state(KernelFutexTable *table, KernelFutexWaiter *waiter, uint32_t *cur, int interruptible,
                        int64_t *until) {
    follow_waiter(table, waiter, cur);
    if (waiter->woken) return 0;
    if (interruptible && (waiter->interrupted ||
                          atomic_load_explicit(&table->interrupt_gen, memory_order_acquire) != waiter->start_gen))
        return -LINUX_EINTR;
    *until = -1;
    if (waiter->has_deadline) {
        int result = monotonic_deadline(&waiter->deadline, waiter->realtime, until);
        if (result) return result;
    }
    return 1;
}

// Sleeps until `waiter`, queued in the bucket *bucket_index names and with that bucket locked, is
// woken (0), its deadline passes (-LINUX_ETIMEDOUT), or, when `interruptible`, it is interrupted or
// the calling thread can take a signal (-LINUX_EINTR, as kernel_blocker_wait_interruptible). The
// bucket is unlocked while it sleeps. On return *bucket_index names the bucket that held it
// (follow_waiter), still locked, and the waiter is no longer queued.
static int sleep_waiter(KernelFutexTable *table, KernelFutexWaiter *waiter, uint32_t *bucket_index,
                        int interruptible) {
    uint32_t cur = *bucket_index;
    int result;
    for (;;) {
        int64_t until;
        result = waiter_state(table, waiter, &cur, interruptible, &until);
        if (result != 1) break;
        kernel_blocker_reset(waiter->blocker);
        bucket_unlock(&table->buckets[cur]);
        int slept = sleep_once(waiter->blocker, until, interruptible);
        bucket_lock(&table->buckets[cur]);
        if (slept) {
            follow_waiter(table, waiter, &cur);
            result = waiter->woken ? 0 : slept; // a wake-up beside the signal wins
            break;
        }
    }
    bucket_unlink(table, &table->buckets[cur], waiter);
    *bucket_index = cur;
    return result;
}

static int wake_bucket_locked(KernelFutexTable *table, KernelFutexBucket *bucket, uint64_t address, int count,
                              uint32_t mask) {
    int woken = 0;
    KernelFutexWaiter *cur = bucket->head;
    while (cur && woken < count) {
        KernelFutexWaiter *next = cur->next;
        if (!cur->woken && cur->address == address && (cur->mask & mask)) {
            if (kernel_current && kernel_current->record.log)
                record_ipc(kernel_current, REC_FUTEX_WAKE, address, 0, 0,
                           kernel_current->process->pid, cur->tid, mask, 0, 0);
            cur->woken = 1;
            bucket_unlink(table, bucket, cur);
            kernel_blocker_signal(cur->blocker, 0);
            ++woken;
        }
        cur = next;
    }
    return woken;
}

// Wakes up to `count` waiters of private key `address` with `mask`: when `word` is not NULL, only
// while it holds `expected` as the bucket is locked (-EAGAIN otherwise).
static int private_wake(KernelFutexTable *table, uint64_t address, int count, uint32_t mask, const uint32_t *word,
                        uint32_t expected) {
    if (count <= 0 && !word) return 0;
    KernelFutexBucket *bucket = &table->buckets[futex_hash(address)];
    if (!word) {
        // Dekker-paired with private_wait's seq_cst waiters++ before reading *word.
        atomic_thread_fence(memory_order_seq_cst);
        if (!atomic_load_explicit(&bucket->waiters, memory_order_relaxed)) return 0;
    }
    bucket_lock(bucket);
    int woken = word && __atomic_load_n(word, __ATOMIC_SEQ_CST) != expected
                    ? -LINUX_EAGAIN
                    : wake_bucket_locked(table, bucket, address, count, mask);
    bucket_unlock(bucket);
    return woken;
}

int kernel_futex_wake(KernelFutexTable *table, uint64_t address, int count, uint32_t mask) {
    if (!table->initialized || count <= 0 || !mask) return 0;
    return private_wake(table, address, count, mask, NULL, 0);
}

int kernel_futex_has_waiter_in_range(KernelFutexTable *table, uint64_t start, uint64_t size) {
    if (!table->initialized || !size) return 0;
    uint64_t active = atomic_load_explicit(&table->active_buckets, memory_order_acquire);
    while (active) {
        size_t i = (size_t)__builtin_ctzll(active);
        active &= active - 1;
        KernelFutexBucket *b = &table->buckets[i];
        if (!atomic_load_explicit(&b->waiters, memory_order_acquire)) continue;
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
    atomic_fetch_add_explicit(&table->interrupt_gen, 1, memory_order_seq_cst);
    uint64_t active = atomic_load_explicit(&table->active_buckets, memory_order_acquire);
    while (active) {
        size_t i = (size_t)__builtin_ctzll(active);
        active &= active - 1;
        KernelFutexBucket *b = &table->buckets[i];
        if (!atomic_load_explicit(&b->waiters, memory_order_acquire)) continue;
        bucket_lock(b);
        for (KernelFutexWaiter *w = b->head; w; w = w->next)
            kernel_blocker_signal(w->blocker, 0);
        bucket_unlock(b);
    }
}

void kernel_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid) {
    if (!table->initialized || !tid) return;
    atomic_thread_fence(memory_order_seq_cst);
    uint64_t active = atomic_load_explicit(&table->active_buckets, memory_order_acquire);
    while (active) {
        size_t i = (size_t)__builtin_ctzll(active);
        active &= active - 1;
        KernelFutexBucket *b = &table->buckets[i];
        if (!atomic_load_explicit(&b->waiters, memory_order_acquire)) continue;
        bucket_lock(b);
        for (KernelFutexWaiter *w = b->head; w; w = w->next) {
            if (w->tid == tid) {
                w->interrupted = 1;
                kernel_blocker_signal(w->blocker, 0);
            }
        }
        bucket_unlock(b);
    }
}

// A parked waiter (core/event/park.h), taken off its queue unless it was woken, and freed: what the
// park releases when the call ends without running again (its thread ends, or its process forked
// and the child lets go of the other threads).
static const char park_tag = 0; // what kernel_park_keep keeps a waiter under: its address

static void release_waiter(void *object) {
    KernelFutexWaiter *waiter = object;
    KernelFutexTable *table = waiter->table;
    if (table->epoch == waiter->epoch) {
        uint32_t cur = atomic_load_explicit(&waiter->bucket_idx, memory_order_acquire);
        bucket_lock(&table->buckets[cur]);
        follow_waiter(table, waiter, &cur);
        bucket_unlink(table, &table->buckets[cur], waiter);
        bucket_unlock(&table->buckets[cur]);
    }
    free(waiter);
}

// The call parks with `waiter` queued, its bucket `cur` locked, until *until: the park keeps the
// waiter, and the run again takes it back and looks at it (private_wait). Unlocks the bucket.
static int park_waiter(KernelTask *task, KernelFutexTable *table, KernelFutexWaiter *waiter, uint32_t cur,
                       int64_t until) {
    kernel_blocker_reset(waiter->blocker); // a wake-up from here on signals it
    bucket_unlock(&table->buckets[cur]);
    int error = kernel_park_keep(task, waiter, release_waiter, &park_tag);
    if (error) return error;
    int64_t parked = kernel_park_hold(task, 0, 0, NULL, until);
    if (parked == KERNEL_PARK) return KERNEL_PARK;
    // A signal: unless a wake-up came first, which wins.
    kernel_park_reclaim(task, &park_tag);
    bucket_lock(&table->buckets[cur]);
    follow_waiter(table, waiter, &cur);
    int woken = waiter->woken;
    bucket_unlink(table, &table->buckets[cur], waiter);
    bucket_unlock(&table->buckets[cur]);
    free(waiter);
    return woken ? 0 : (int)parked;
}

// A wait that parked runs again: it does not look at the word again (a wake-up that came while the
// word still held the value would be lost), but at its waiter, which a wake-up marked woken.
static int private_wait_again(KernelTask *task, KernelFutexTable *table, KernelFutexWaiter *waiter) {
    uint32_t cur = atomic_load_explicit(&waiter->bucket_idx, memory_order_acquire);
    bucket_lock(&table->buckets[cur]);
    int64_t until;
    int result = waiter_state(table, waiter, &cur, 1, &until);
    if (result == 1) return park_waiter(task, table, waiter, cur, until);
    bucket_unlink(table, &table->buckets[cur], waiter);
    bucket_unlock(&table->buckets[cur]);
    free(waiter);
    return result;
}

// Sleeps on the word at `address` (`word` in this process) while it holds `expected`, as thread
// `tid` with bitset `mask`: FUTEX_WAIT. 0, -EAGAIN when the word holds something else, -ETIMEDOUT,
// or -EINTR when `interruptible` (sleep_waiter).
// Where the call may park, an interruptible wait parks instead of sleeping.
static int private_wait(KernelFutexTable *table, const uint32_t *word, uint64_t address, uint32_t expected,
                        uint32_t mask, uint32_t tid, const KernelTimespec *deadline, int realtime,
                        const KernelFutexHooks *hooks, int interruptible) {
    // Where the call may, an interruptible wait parks (core/event/park.h) with its waiter on the heap.
    KernelTask *task = kernel_current;
    int parking = interruptible && kernel_park_may(task);
    KernelFutexWaiter *again = parking ? kernel_park_reclaim(task, &park_tag) : NULL;
    if (again) return private_wait_again(task, table, again);

    if (__atomic_load_n(word, __ATOMIC_RELAXED) != expected) return -LINUX_EAGAIN;

    uint32_t cur_b = futex_hash(address);
    KernelFutexBucket *bucket = &table->buckets[cur_b];
    bucket_lock(bucket);
    atomic_fetch_add_explicit(&table->total_waiters, 1u, memory_order_relaxed);
    bucket_waiters_inc(table, bucket);
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
        bucket_waiters_dec(table, bucket);
        atomic_fetch_sub_explicit(&table->total_waiters, 1u, memory_order_relaxed);
        bucket_unlock(bucket);
        return -LINUX_EAGAIN;
    }

    KernelFutexWaiter stack_waiter;
    KernelFutexWaiter *waiter = parking ? malloc(sizeof(*waiter)) : &stack_waiter;
    if (!waiter) {
        bucket_waiters_dec(table, bucket);
        atomic_fetch_sub_explicit(&table->total_waiters, 1u, memory_order_relaxed);
        bucket_unlock(bucket);
        return -LINUX_ENOMEM;
    }
    *waiter = (KernelFutexWaiter){
        .address = address, .mask = mask, .tid = tid,
        .deadline = deadline ? *deadline : (KernelTimespec){0, 0}, .has_deadline = deadline != NULL,
        .realtime = realtime, .start_gen = atomic_load_explicit(&table->interrupt_gen, memory_order_acquire),
        .table = table, .epoch = table->epoch,
    };
    atomic_init(&waiter->bucket_idx, cur_b);
    if (parking) {
        waiter->blocker = kernel_park_blocker(task);
    } else {
        kernel_blocker_init(&waiter->own);
        waiter->blocker = &waiter->own;
    }
    bucket_link_tail(bucket, waiter);

    if (parking) {
        int64_t until;
        int result = waiter_state(table, waiter, &cur_b, 1, &until);
        if (result == 1) return park_waiter(task, table, waiter, cur_b, until);
        bucket_unlink(table, &table->buckets[cur_b], waiter);
        bucket_unlock(&table->buckets[cur_b]);
        free(waiter);
        return result;
    }

    // Release outer lock AFTER enqueuing waiter under bucket lock (strictly outer -> bucket order).
    unlock_outer(hooks);

    int wait_err = sleep_waiter(table, waiter, &cur_b, interruptible);
    bucket_unlock(&table->buckets[cur_b]);
    kernel_blocker_destroy(&waiter->own);

    // Re-acquire outer lock ONLY AFTER releasing bucket lock (no lock-order inversion).
    lock_outer(hooks);
    return wait_err;
}

// ---- The instance's table: shared keys ----------------------------------------------------------
//
// A waiter claims a free record, watches its wake point (core/event/wake.h) and arms it, and only then
// looks at its word and queues the record, under the bucket's lock: a waker takes it off the queue
// and marks it woken under that lock, and notifies its wake point once it let go of the lock (a
// lock word is held across no host call), so that either the waiter sees the mark or the
// notification reaches its doorbell, which it armed before. A record notified after its waiter
// left, and claimed again by another, only wakes that one spuriously: it looks at its mark again.
// The waiter takes its record off its queue itself unless it was woken, and frees it last.

enum { SHARED_QUEUED = 1, SHARED_WOKEN = 2 };

static uint32_t shared_hash(KernelFutexKey key) {
    uint64_t object = (uint64_t)key.object.index << 32 | key.object.generation;
    uint64_t mixed = ((key.offset >> 2) ^ object * UINT64_C(0xff51afd7ed558ccd)) * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(mixed >> 58) & (KERNEL_SHARED_FUTEX_BUCKETS - 1);
}

static void shared_lock(KernelFutexShared *view, uint32_t bucket) {
    kernel_ptable_lock_word(view->processes, &view->table->buckets[bucket].lock);
}

static void shared_unlock(KernelFutexShared *view, uint32_t bucket) {
    kernel_ptable_unlock_word(&view->table->buckets[bucket].lock);
}

static void shared_lock_two(KernelFutexShared *view, uint32_t b1, uint32_t b2) {
    shared_lock(view, b1 < b2 ? b1 : b2);
    if (b1 != b2) shared_lock(view, b1 < b2 ? b2 : b1);
}

static void shared_unlock_two(KernelFutexShared *view, uint32_t b1, uint32_t b2) {
    if (b1 != b2) shared_unlock(view, b1);
    shared_unlock(view, b2);
}

static void shared_append(KernelSharedFutexTable *table, uint32_t bucket, uint32_t index) {
    KernelSharedFutexBucket *b = &table->buckets[bucket];
    KernelSharedFutexWaiter *w = &table->waiters[index];
    w->prev = b->tail;
    w->next = 0;
    if (b->tail) table->waiters[b->tail - 1].next = index + 1;
    else b->head = index + 1;
    b->tail = index + 1;
}

static void shared_unlink(KernelSharedFutexTable *table, uint32_t bucket, uint32_t index) {
    KernelSharedFutexBucket *b = &table->buckets[bucket];
    KernelSharedFutexWaiter *w = &table->waiters[index];
    if (w->prev) table->waiters[w->prev - 1].next = w->next;
    else b->head = w->next;
    if (w->next) table->waiters[w->next - 1].prev = w->prev;
    else b->tail = w->prev;
    w->next = w->prev = 0;
    atomic_fetch_sub_explicit(&b->waiters, 1u, memory_order_relaxed);
}

static void shared_release(KernelSharedFutexTable *table, KernelSharedFutexWaiter *w) {
    if (atomic_exchange_explicit(&w->pid, 0, memory_order_release) != 0)
        atomic_fetch_sub_explicit(&table->claimed_slots, 1u, memory_order_release);
}

void kernel_futex_shared_attach(KernelFutexShared *view, KernelSharedFutexTable *table, KernelProcessTable *processes,
                                KernelWake *wake) {
    *view = (KernelFutexShared){.table = table, .processes = processes, .wake = wake};
}

void kernel_futex_shared_process_gone(KernelFutexShared *view, int32_t pid) {
    if (!view || pid <= 0) return;
    KernelSharedFutexTable *table = view->table;
    if (!atomic_load_explicit(&table->claimed_slots, memory_order_acquire)) return;
    for (uint32_t bucket = 0; bucket < KERNEL_SHARED_FUTEX_BUCKETS; ++bucket) {
        if (!atomic_load_explicit(&table->buckets[bucket].waiters, memory_order_acquire)) continue;
        shared_lock(view, bucket);
        for (uint32_t at = table->buckets[bucket].head; at;) {
            uint32_t next = table->waiters[at - 1].next;
            if (atomic_load(&table->waiters[at - 1].pid) == pid) shared_unlink(table, bucket, at - 1);
            at = next;
        }
        shared_unlock(view, bucket);
    }
    uint32_t limit = atomic_load_explicit(&table->waiters_high_water, memory_order_acquire);
    if (limit > KERNEL_SHARED_FUTEX_WAITERS) limit = KERNEL_SHARED_FUTEX_WAITERS;
    for (uint32_t index = 0; index < limit; ++index) {
        if (atomic_load_explicit(&table->waiters[index].pid, memory_order_relaxed) != pid) continue;
        int32_t expected = pid;
        if (atomic_compare_exchange_strong(&table->waiters[index].pid, &expected, 0))
            atomic_fetch_sub_explicit(&table->claimed_slots, 1u, memory_order_release);
    }
}

// Takes up to `count` waiters of `key` with `mask` off the queue of `bucket` (locked), marked
// woken, into `batch` from `taken` on. Returns how many it holds then.
static int shared_take(KernelSharedFutexTable *table, uint32_t bucket, KernelFutexKey key, int count, uint32_t mask,
                       uint16_t *batch, int taken) {
    for (uint32_t at = table->buckets[bucket].head; at && taken < count;) {
        KernelSharedFutexWaiter *w = &table->waiters[at - 1];
        uint32_t next = w->next;
        if (same_key(w->key, key) && (w->mask & mask)) {
            if (kernel_current && kernel_current->record.log)
                record_ipc(kernel_current, REC_FUTEX_WAKE, key.offset, 0,
                           ((uint64_t)key.object.index << 32) | key.object.generation,
                           atomic_load(&w->pid), w->tid, mask, 0, 0);
            atomic_store(&w->state, SHARED_WOKEN);
            shared_unlink(table, bucket, at - 1);
            batch[taken++] = (uint16_t)(at - 1);
        }
        at = next;
    }
    return taken;
}

// Notifies the waiters in `batch`, taken off their queues, with no bucket locked.
static void shared_notify(KernelFutexShared *view, const uint16_t *batch, int count) {
    for (int index = 0; index < count; ++index)
        kernel_wake_notify(view->wake, &view->table->waiters[batch[index]].wake, GUEST_EVENT_IN);
}

// private_wake's for shared key `key`.
static int shared_wake(KernelFutexShared *view, KernelFutexKey key, int count, uint32_t mask, const uint32_t *word,
                       uint32_t expected) {
    if (count <= 0 && !word) return 0;
    uint32_t bucket = shared_hash(key);
    if (!word) {
        // Dekker-paired with shared_wait's seq_cst waiters++ before reading *word.
        atomic_thread_fence(memory_order_seq_cst);
        if (!atomic_load_explicit(&view->table->buckets[bucket].waiters, memory_order_relaxed)) return 0;
    }
    uint16_t batch[KERNEL_SHARED_FUTEX_WAITERS];
    shared_lock(view, bucket);
    int woken = word && __atomic_load_n(word, __ATOMIC_SEQ_CST) != expected
                    ? -LINUX_EAGAIN
                    : shared_take(view->table, bucket, key, count, mask, batch, 0);
    shared_unlock(view, bucket);
    if (woken > 0) shared_notify(view, batch, woken);
    return woken;
}

// FUTEX_REQUEUE and FUTEX_CMP_REQUEUE (with `word`) between two shared keys.
static int64_t shared_requeue(KernelFutexShared *view, KernelFutexKey from, KernelFutexKey to, const uint32_t *word,
                              uint32_t expected, int wake_limit, int move_limit) {
    KernelSharedFutexTable *table = view->table;
    uint16_t batch[KERNEL_SHARED_FUTEX_WAITERS];
    uint32_t b1 = shared_hash(from), b2 = shared_hash(to);
    shared_lock_two(view, b1, b2);
    if (word && __atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
        shared_unlock_two(view, b1, b2);
        return -LINUX_EAGAIN;
    }
    int woken = shared_take(table, b1, from, wake_limit, UINT32_MAX, batch, 0);
    int moved = 0;
    for (uint32_t at = table->buckets[b1].head; at && moved < move_limit && !same_key(from, to);) {
        KernelSharedFutexWaiter *w = &table->waiters[at - 1];
        uint32_t next = w->next;
        if (same_key(w->key, from)) {
            w->key = to;
            if (b1 != b2) {
                atomic_fetch_add_explicit(&table->buckets[b2].waiters, 1u, memory_order_seq_cst);
                shared_unlink(table, b1, at - 1);
                shared_append(table, b2, at - 1);
                // The waiter follows `bucket` when it next looks (shared_sleep).
                atomic_store(&w->bucket, b2);
            }
            ++moved;
        }
        at = next;
    }
    shared_unlock_two(view, b1, b2);
    shared_notify(view, batch, woken);
    return word ? (int64_t)woken + moved : woken;
}

// A free record, claimed for this process: NULL when every one is taken.
static KernelSharedFutexWaiter *shared_claim(KernelFutexShared *view) {
    KernelSharedFutexTable *table = view->table;
    int32_t self = view->processes->self;
    atomic_fetch_add_explicit(&table->claimed_slots, 1u, memory_order_acq_rel);
    for (uint32_t index = 0; index < KERNEL_SHARED_FUTEX_WAITERS; ++index) {
        int32_t free = 0;
        KernelSharedFutexWaiter *w = &table->waiters[index];
        if (atomic_load_explicit(&w->pid, memory_order_relaxed) ||
            !atomic_compare_exchange_strong(&w->pid, &free, self))
            continue;
        uint32_t hw = atomic_load_explicit(&table->waiters_high_water, memory_order_relaxed);
        while (index + 1 > hw &&
               !atomic_compare_exchange_weak_explicit(&table->waiters_high_water, &hw, index + 1,
                                                      memory_order_release, memory_order_relaxed)) {}
        // Its last waiter's process may still be marked as a watcher: no more.
        for (size_t word = 0; word < KERNEL_WAKE_DOORBELLS / 64; ++word) atomic_store(&w->wake.watchers[word], 0);
        return w;
    }
    atomic_fetch_sub_explicit(&table->claimed_slots, 1u, memory_order_relaxed);
    return NULL;
}

// sleep_waiter's for record `w`, queued with no bucket locked.
static int shared_sleep(KernelFutexShared *view, KernelSharedFutexWaiter *w, KernelThreadBlocker *blocker,
                        const KernelTimespec *deadline, int realtime, int interruptible) {
    KernelSharedFutexTable *table = view->table;
    uint32_t bucket = atomic_load(&w->bucket);
    shared_lock(view, bucket);
    int result = 0;
    for (;;) {
        for (uint32_t owner; (owner = atomic_load(&w->bucket)) != bucket;) {
            shared_unlock(view, bucket);
            shared_lock(view, bucket = owner);
        }
        if (atomic_load(&w->state) == SHARED_WOKEN) {
            result = 0;
            break;
        }
        if (result) break;
        int64_t until = -1;
        if (deadline && (result = monotonic_deadline(deadline, realtime, &until))) break;
        kernel_blocker_reset(blocker);
        shared_unlock(view, bucket);
        result = sleep_once(blocker, until, interruptible);
        shared_lock(view, bucket);
    }
    if (atomic_load(&w->state) != SHARED_WOKEN) shared_unlink(table, bucket, (uint32_t)(w - table->waiters));
    shared_unlock(view, bucket);
    return result;
}

// A shared wait that parked (core/event/park.h): its record, the watch of its wake point its waiter
// waits on, and what ends it besides a wake-up. Without a record (the table was full), only when
// it stops looking. The record is the instance's: it goes in the process that claimed it
// (`process`), since the child of a fork lets go of the other threads' parked waits.
typedef struct {
    KernelFutexShared *view;
    KernelSharedFutexWaiter *w;
    KernelWakeWatch watch;
    KernelTimespec deadline;
    int has_deadline, realtime;
    int queued; // the record is on its bucket's queue (until a waker takes it off)
    int32_t process;
} ParkedShared;

static const char shared_park_tag = 0; // what kernel_park_keep keeps a ParkedShared under

// The parked wait ends: its record leaves its queue unless it was woken, and is free; 0 when it
// was woken, else `result`.
static int shared_unpark(ParkedShared *parked, int result) {
    KernelFutexShared *view = parked->view;
    KernelSharedFutexWaiter *w = parked->w;
    if (w && parked->process == view->processes->self) {
        uint32_t bucket = atomic_load(&w->bucket);
        shared_lock(view, bucket);
        for (uint32_t owner; (owner = atomic_load(&w->bucket)) != bucket;) {
            shared_unlock(view, bucket);
            shared_lock(view, bucket = owner);
        }
        if (atomic_load(&w->state) == SHARED_WOKEN) result = 0;
        else if (parked->queued) shared_unlink(view->table, bucket, (uint32_t)(w - view->table->waiters));
        shared_unlock(view, bucket);
        shared_release(view->table, w);
    }
    if (w) kernel_wake_unwatch(view->wake, &parked->watch);
    free(parked);
    return result;
}

static void release_parked_shared(void *object) { shared_unpark(object, 0); }

// The call parks on `parked`'s record until it is woken or its deadline passes, or it ends now:
// woken (0), timed out, or a signal (EINTR, unless a wake-up came first).
static int shared_park(KernelTask *task, ParkedShared *parked) {
    enum { CROWDED_NS = 1000000 };
    KernelFutexShared *view = parked->view;
    KernelSharedFutexWaiter *w = parked->w;
    int error = kernel_park_keep(task, parked, release_parked_shared, &shared_park_tag);
    if (error) return error; // the keep released it
    int64_t until = -1;
    int result = parked->has_deadline ? monotonic_deadline(&parked->deadline, parked->realtime, &until) : 0;
    // Reserved even without a record: it resets the blocker the crowded sleep waits on.
    KernelParkWait *wait = result ? NULL : kernel_park_reserve(task, w ? 1 : 0);
    if (!result && !wait) result = -LINUX_ENOMEM;
    if (!result && !w) {
        // No record: a millisecond at most, then as if woken.
        int64_t crowded = kernel_clock_monotonic_ns() + CROWDED_NS;
        if (until < 0 || crowded < until) until = crowded;
    } else if (!result) {
        wait->queue = &parked->watch.queue;
        wait->waiter.interest_mask = GUEST_EVENT_IN;
        kernel_wq_add(wait->queue, &wait->waiter);
        // A relay prunes watches with no local waiter, including between park
        // attempts. Subscribe after enqueue on every attempt. A wake before
        // subscription is visible in the shared record under its current bucket.
        kernel_wake_arm(view->wake, &w->wake);
        uint32_t bucket = atomic_load(&w->bucket);
        shared_lock(view, bucket);
        for (uint32_t owner; (owner = atomic_load(&w->bucket)) != bucket;) {
            shared_unlock(view, bucket);
            shared_lock(view, bucket = owner);
        }
        int woken = atomic_load(&w->state) == SHARED_WOKEN;
        shared_unlock(view, bucket);
        if (woken) kernel_park_drop(wait, 1);
        else result = 1;
    }
    if (result == 1) {
        int64_t parked_result = kernel_park_hold(task, 1, 0, NULL, until);
        if (parked_result == KERNEL_PARK) return KERNEL_PARK;
        result = (int)parked_result;
    } else if (!result && !w) {
        int64_t parked_result = kernel_park_hold(task, 0, 0, NULL, until);
        if (parked_result == KERNEL_PARK) return KERNEL_PARK;
        result = (int)parked_result;
    }
    kernel_park_reclaim(task, &shared_park_tag);
    return shared_unpark(parked, result);
}

// private_wait's for shared key `key`. Without a free record, the thread sleeps a millisecond at
// most and returns as if woken: its caller looks at its word again, and waits again. Where the call
// may, an interruptible wait parks instead (shared_park), and its run again looks at its record,
// not at the word.
static int shared_wait(KernelFutexShared *view, KernelFutexKey key, const uint32_t *word, uint32_t expected,
                       uint32_t mask, uint32_t tid, const KernelTimespec *deadline, int realtime,
                       const KernelFutexHooks *hooks, int interruptible) {
    enum { CROWDED_NS = 1000000 };
    KernelSharedFutexTable *table = view->table;
    KernelTask *task = kernel_current;
    int parking = interruptible && kernel_park_may(task);
    ParkedShared *again = parking ? kernel_park_reclaim(task, &shared_park_tag) : NULL;
    if (again) {
        // A crowded wait ends as if woken; a queued one waits on for its record.
        if (!again->w) return shared_unpark(again, 0);
        return shared_park(task, again);
    }
    KernelSharedFutexWaiter *w = shared_claim(view);
    if (parking) {
        if (!w && __atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) return -LINUX_EAGAIN;
        ParkedShared *parked = calloc(1, sizeof(*parked));
        if (!parked) {
            if (w) shared_release(table, w);
            return -LINUX_ENOMEM;
        }
        *parked = (ParkedShared){.view = view, .w = w, .deadline = deadline ? *deadline : (KernelTimespec){0, 0},
                                 .has_deadline = deadline != NULL, .realtime = realtime,
                                 .process = view->processes->self};
        if (!w) return shared_park(task, parked);
        uint32_t index = (uint32_t)(w - table->waiters);
        uint32_t bucket = shared_hash(key);
        w->tid = tid;
        w->key = key;
        w->mask = mask;
        w->next = w->prev = 0;
        atomic_store(&w->bucket, bucket);
        atomic_store(&w->state, SHARED_QUEUED);
        kernel_wake_watch(view->wake, &parked->watch, &w->wake);
        shared_lock(view, bucket);
        atomic_fetch_add_explicit(&table->buckets[bucket].waiters, 1u, memory_order_seq_cst);
        if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
            atomic_fetch_sub_explicit(&table->buckets[bucket].waiters, 1u, memory_order_relaxed);
            shared_unlock(view, bucket);
            return shared_unpark(parked, -LINUX_EAGAIN);
        }
        shared_append(table, bucket, index);
        parked->queued = 1;
        shared_unlock(view, bucket);
        return shared_park(task, parked);
    }
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    int result;
    if (!w) {
        int64_t until = kernel_clock_monotonic_ns() + CROWDED_NS, limit = -1;
        result = __atomic_load_n(word, __ATOMIC_SEQ_CST) != expected ? -LINUX_EAGAIN
                 : deadline ? monotonic_deadline(deadline, realtime, &limit)
                            : 0;
        if (!result) {
            unlock_outer(hooks);
            result = sleep_once(&blocker, limit >= 0 && limit < until ? limit : until, interruptible);
            lock_outer(hooks);
        }
        kernel_blocker_destroy(&blocker);
        return result;
    }
    uint32_t index = (uint32_t)(w - table->waiters);
    uint32_t bucket = shared_hash(key);
    w->tid = tid;
    w->key = key;
    w->mask = mask;
    w->next = w->prev = 0;
    atomic_store(&w->bucket, bucket);
    atomic_store(&w->state, SHARED_QUEUED);
    KernelWakeWatch watch;
    kernel_wake_watch_call(view->wake, &watch, &w->wake);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN};
    kernel_wq_add(&watch.queue, &waiter);
    kernel_wake_arm(view->wake, &w->wake);
    shared_lock(view, bucket);
    atomic_fetch_add_explicit(&table->buckets[bucket].waiters, 1u, memory_order_seq_cst);
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
        atomic_fetch_sub_explicit(&table->buckets[bucket].waiters, 1u, memory_order_relaxed);
        shared_unlock(view, bucket);
        result = -LINUX_EAGAIN;
    } else {
        shared_append(table, bucket, index);
        shared_unlock(view, bucket);
        unlock_outer(hooks);
        result = shared_sleep(view, w, &blocker, deadline, realtime, interruptible);
        lock_outer(hooks);
    }
    kernel_wq_remove(&watch.queue, &waiter);
    kernel_wake_unwatch(view->wake, &watch);
    kernel_blocker_destroy(&blocker);
    shared_release(table, w);
    return result;
}

// ---- Either table, by key -----------------------------------------------------------------------

static int wake_key(KernelFutexTable *table, KernelFutexKey key, int count, uint32_t mask, const uint32_t *word,
                    uint32_t expected) {
    return kernel_futex_key_shared(key) ? shared_wake(table->shared, key, count, mask, word, expected)
                                        : private_wake(table, key.offset, count, mask, word, expected);
}

static int wait_key(KernelFutexTable *table, KernelFutexKey key, const uint32_t *word, uint32_t expected,
                    uint32_t mask, uint32_t tid, const KernelTimespec *deadline, int realtime,
                    const KernelFutexHooks *hooks, int interruptible) {
    if (kernel_futex_key_shared(key))
        return shared_wait(table->shared, key, word, expected, mask, tid, deadline, realtime, hooks, interruptible);
    return private_wait(table, word, key.offset, expected, mask, tid, deadline, realtime, hooks, interruptible);
}

int kernel_futex_wait_private(KernelFutexTable *table, const GuestMemory *memory, uint64_t address,
                              uint32_t expected, const KernelTimespec *deadline,
                              const KernelFutexHooks *hooks, uint32_t tid) {
    if (address & 3) return -LINUX_EINVAL;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(expected), GUEST_READ) != sizeof(expected))
        return -LINUX_EFAULT;
    return wait_key(table, key_of(table, memory, address, 1), (const uint32_t *)guest_memory_data(memory, address),
                    expected, UINT32_MAX, tid, deadline, 0, hooks, 1);
}

int kernel_futex_wake_word(KernelFutexTable *table, const GuestMemory *memory, uint64_t address, int count) {
    if (!table->initialized || count <= 0) return 0;
    return wake_key(table, key_of(table, memory, address, 0), count, UINT32_MAX, NULL, 0);
}

// FUTEX_REQUEUE and FUTEX_CMP_REQUEUE (with `word`) from `from` to `to`. Within one table, the
// waiters move; between the two, they wake (above).
static int64_t requeue(KernelFutexTable *table, KernelFutexKey from, KernelFutexKey to, const uint32_t *word,
                       uint32_t expected, int wake_limit, int move_limit) {
    int shared = kernel_futex_key_shared(from);
    if (shared != kernel_futex_key_shared(to)) {
        int limit = move_limit > INT_MAX - wake_limit ? INT_MAX : wake_limit + move_limit;
        int woken = wake_key(table, from, limit, UINT32_MAX, word, expected);
        return woken < 0 || word || woken < wake_limit ? woken : wake_limit;
    }
    if (shared) return shared_requeue(table->shared, from, to, word, expected, wake_limit, move_limit);
    uint64_t address = from.offset, target = to.offset;
    uint32_t b1 = futex_hash(address);
    uint32_t b2 = futex_hash(target);
    lock_two_buckets(table, b1, b2);
    if (word && __atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
        unlock_two_buckets(table, b1, b2);
        return -LINUX_EAGAIN;
    }
    KernelFutexBucket *src = &table->buckets[b1];
    KernelFutexBucket *dst = &table->buckets[b2];
    int woken = wake_bucket_locked(table, src, address, wake_limit, UINT32_MAX);
    int moved = 0;
    if (address != target && move_limit > 0) {
        KernelFutexWaiter *cur = src->head;
        while (cur && moved < move_limit) {
            KernelFutexWaiter *next = cur->next;
            if (!cur->woken && cur->address == address) {
                cur->address = target;
                if (b1 != b2) {
                    bucket_move(table, src, dst, cur);
                    // The waiter follows bucket_idx when it next wakes (sleep_waiter).
                    atomic_store_explicit(&cur->bucket_idx, b2, memory_order_release);
                }
                ++moved;
            }
            cur = next;
        }
    }
    unlock_two_buckets(table, b1, b2);
    return word ? (int64_t)woken + moved : (int64_t)woken;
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

// ---- Words that hold a tid: PI futexes and robust lists ------------------------------------------

static int table_wait(KernelFutexWords *words, KernelTask *task, const GuestMemory *memory, uint64_t address,
                      uint32_t expected, const KernelTimespec *deadline, int realtime) {
    const uint32_t *word = (const uint32_t *)guest_memory_data(memory, address);
    int error = wait_key(words->table, key_of(words->table, memory, address, 0), word, expected, UINT32_MAX,
                         task ? (uint32_t)task->tid : 0, deadline, realtime, words->hooks, words->interruptible);
    return error == -LINUX_EAGAIN ? 0 : error;
}

static int table_wake(KernelFutexWords *words, const GuestMemory *memory, uint64_t address, int count) {
    return kernel_futex_wake_word(words->table, memory, address, count);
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
        if (value & KERNEL_FUTEX_WAITERS) words->wake(words, memory, address, INT_MAX);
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
        return words->wake(words, memory, address, moved >= INT_MAX - 1 ? INT_MAX : (int)moved + 1);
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
            words->wake(words, memory, address, 1);
            return;
        }
        if ((value & KERNEL_FUTEX_TID_MASK) != tid) return;
        uint32_t died = (value & KERNEL_FUTEX_WAITERS) | KERNEL_FUTEX_OWNER_DIED;
        if (!__atomic_compare_exchange_n(word, &value, died, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) continue;
        // A PI futex's waiters all wake and take it in turn (lock_pi).
        if (value & KERNEL_FUTEX_WAITERS) words->wake(words, memory, address, pi ? INT_MAX : 1);
        return;
    }
}

// A word of a robust list: a pointer, or futex_offset (signed), `bytes` wide. 0, or -1 (a fault).
static int robust_word(const GuestMemory *memory, uint64_t address, size_t bytes, int sign, uint64_t *out) {
    if (bytes == 8) return guest_copy_in(memory, address, out, 8) ? -1 : 0;
    uint32_t narrow;
    if (guest_copy_in(memory, address, &narrow, 4)) return -1;
    *out = sign ? (uint64_t)(int64_t)(int32_t)narrow : narrow;
    return 0;
}

void kernel_futex_exit_robust_list(KernelFutexWords *words, const GuestMemory *memory, uint64_t head_addr,
                                   uint32_t tid, size_t pointer_bytes) {
    enum { ROBUST_LIST_LIMIT = 2048 };
    struct {
        uint64_t list_next;
        int64_t futex_offset;
        uint64_t list_op_pending;
    } head;
    tid &= KERNEL_FUTEX_TID_MASK;
    size_t w = pointer_bytes == 4 ? 4 : 8;
    uint64_t offset;
    if (!head_addr || !tid || (head_addr & (w - 1)) || robust_word(memory, head_addr, w, 0, &head.list_next) ||
        robust_word(memory, head_addr + w, w, 1, &offset) ||
        robust_word(memory, head_addr + 2 * w, w, 0, &head.list_op_pending))
        return;
    head.futex_offset = (int64_t)offset;
    // Each entry's low bit says whether its futex is a PI one.
    uint64_t pending = head.list_op_pending & ~UINT64_C(1);
    uint64_t entry_raw = head.list_next;
    for (int count = 0; count < ROBUST_LIST_LIMIT; ++count) {
        uint64_t entry = entry_raw & ~UINT64_C(1);
        if (!entry || entry == head_addr) break;
        uint64_t next_raw;
        if (robust_word(memory, entry, w, 0, &next_raw)) break;
        // The pending entry, which may or may not be on the list yet, is handled last.
        if (entry != pending)
            robust_futex_died(words, memory, (uint64_t)((int64_t)entry + head.futex_offset), tid, (int)(entry_raw & 1u), 0);
        entry_raw = next_raw;
    }
    if (pending)
        robust_futex_died(words, memory, (uint64_t)((int64_t)pending + head.futex_offset), tid,
                          (int)(head.list_op_pending & 1u), 1);
}

int kernel_futex_try_mismatch(const KernelFutexTable *table, KernelTask *task,
                              const uint64_t args[6], int64_t *value) {
    uint32_t op = (uint32_t)args[1];
    if (op != (KERNEL_FUTEX_WAIT | KERNEL_FUTEX_PRIVATE_FLAG) &&
        (op != (KERNEL_FUTEX_WAIT_BITSET | KERNEL_FUTEX_PRIVATE_FLAG) || !(uint32_t)args[5])) return 0;
    uint64_t address = args[0];
    if (args[3] || (address & 3) || !table->initialized || task->sched || task->record.log ||
        kernel_signal_deliverable(task) || !kernel_lock_try_mm_read(task)) return 0;

    // The load linearizes a failed wait. A match proves nothing: the full
    // path must compare again under the bucket lock before enqueueing.
    const GuestMemory *memory = task->process->memory;
    int mismatch = memory && guest_memory_prefix(memory, (GuestAddress){address}, 4, GUEST_READ) == 4 &&
                   __atomic_load_n((const uint32_t *)guest_memory_data(memory, address), __ATOMIC_SEQ_CST) !=
                       (uint32_t)args[2];
    kernel_lock_release(task);
    if (mismatch) *value = -LINUX_EAGAIN;
    return mismatch;
}

int64_t kernel_futex_op_tid(KernelFutexTable *table, const GuestMemory *memory,
                            const uint64_t args[6], const KernelFutexHooks *hooks, uint32_t tid) {
    if (!table->initialized) return -LINUX_ENOSYS;
    // futex's class takes no lock (core/syscall_table.c): this table reads the word and looks its
    // key up in the mappings, so the call holds the address space for reading from here on.
    if (kernel_current) kernel_lock_acquire(kernel_current, KSYS_LOCK_MM_READ);
    uint64_t address = args[0];
    uint32_t op = (uint32_t)args[1];
    int private_op = (op & KERNEL_FUTEX_PRIVATE_FLAG) != 0;
    int realtime = (op & KERNEL_FUTEX_CLOCK_REALTIME) != 0;
    uint32_t cmd = op & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);

    int is_wait    = (cmd == KERNEL_FUTEX_WAIT || cmd == KERNEL_FUTEX_WAIT_BITSET);
    int is_wake    = (cmd == KERNEL_FUTEX_WAKE || cmd == KERNEL_FUTEX_WAKE_BITSET);
    int is_requeue = (cmd == KERNEL_FUTEX_REQUEUE || cmd == KERNEL_FUTEX_CMP_REQUEUE);
    int is_wake_op = (cmd == KERNEL_FUTEX_WAKE_OP);
    if (kernel_futex_is_pi(op)) {
        KernelFutexWords words;
        kernel_futex_table_words(&words, table, hooks, 1);
        return kernel_futex_pi(&words, kernel_current, memory, args, tid,
                               table->shared ? table->shared->processes : NULL);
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
    KernelFutexKey key = key_of(table, memory, address, private_op);
    if (is_wait && kernel_current && kernel_current->record.log)
        record_ipc(kernel_current, REC_FUTEX_WAIT, key.offset, 0,
                   ((uint64_t)key.object.index << 32) | key.object.generation, 0, 0, mask, 0, 0);

    if (is_wake) {
        int count = (int)(uint32_t)args[2];
        if (count < 0) return -LINUX_EINVAL;
        return count ? wake_key(table, key, count, mask, NULL, 0) : 0;
    }

    if (is_requeue) {
        uint64_t target = args[4];
        int wake_limit = (int)(uint32_t)args[2];
        int move_limit = (int)(uint32_t)args[3];
        if ((target & 3u) || wake_limit < 0 || move_limit < 0) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory, (GuestAddress){target}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        return requeue(table, key, key_of(table, memory, target, private_op),
                       cmd == KERNEL_FUTEX_CMP_REQUEUE ? word : NULL, (uint32_t)args[5], wake_limit, move_limit);
    }

    if (is_wake_op) {
        // The operation, then the wakes: a waiter of the second word looks at it under its
        // bucket's lock, so that it either saw the new value or is queued when its key's wake
        // looks.
        uint64_t target = args[4];
        int wake1 = (int)(uint32_t)args[2];
        int wake2 = (int)(uint32_t)args[3];
        if ((target & 3u) || wake1 < 0 || wake2 < 0) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory, (GuestAddress){target}, sizeof(uint32_t),
                                GUEST_READ | GUEST_WRITE) != sizeof(uint32_t))
            return -LINUX_EFAULT;
        uint32_t *word2 = (uint32_t *)guest_memory_data(memory, target);
        int cmp_passed = 0;
        int op_err = apply_wake_op(word2, (uint32_t)args[5], &cmp_passed);
        if (op_err) return op_err;
        int woken = wake_key(table, key, wake1, UINT32_MAX, NULL, 0);
        if (cmp_passed) woken += wake_key(table, key_of(table, memory, target, private_op), wake2, UINT32_MAX, NULL, 0);
        return woken;
    }

    // FUTEX_WAIT / FUTEX_WAIT_BITSET
    KernelTimespec deadline = {0, 0};
    int has_timeout = (args[3] != 0);
    if (has_timeout) {
        int err = parse_deadline(memory, args[3], cmd == KERNEL_FUTEX_WAIT_BITSET, realtime, &deadline);
        if (err) return err;
    }

    // A signal the thread can take ends the wait with EINTR, as in Linux. Linux restarts an
    // untimed wait after a handler with SA_RESTART (ERESTARTSYS) and a timed one never
    // (ERESTART_RESTARTBLOCK); restart_kind gives futex the former for both, so a relative
    // timeout can start again from its full length: a late wake-up, which callers tolerate.
    return wait_key(table, key, word, (uint32_t)args[2], mask, tid, has_timeout ? &deadline : NULL, realtime, hooks, 1);
}

int64_t kernel_futex_op(KernelFutexTable *table, const GuestMemory *memory,
                        const uint64_t args[6], const KernelFutexHooks *hooks) {
    return kernel_futex_op_tid(table, memory, args, hooks, 0);
}

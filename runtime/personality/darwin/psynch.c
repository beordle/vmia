// Darwin psynch_mutex, psynch_cv, psynch_rwlock, and ulock (__ulock_wait, __ulock_wake).
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "core/linux_errno.h"
#include "core/event/futex.h"
#include "core/event/kernel_lock.h"
#include "core/event/waiter.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum { PSYNCH_FIRST_FIT = 0x80, PSYNCH_FAIR_SHARE = 0x40, PSYNCH_TOMBSTONE = 1 };

static void mutex_slot_clear(DarwinMutexQueue *slots, size_t nslots, size_t idx) {
    size_t next = (idx + 1) & (nslots - 1);
    if (slots[next].address != 0) {
        slots[idx] = (DarwinMutexQueue){.address = PSYNCH_TOMBSTONE};
        return;
    }
    slots[idx] = (DarwinMutexQueue){0};
    for (size_t k = 1; k < nslots; ++k) {
        size_t prev = (idx - k) & (nslots - 1);
        if (slots[prev].address != PSYNCH_TOMBSTONE) break;
        slots[prev] = (DarwinMutexQueue){0};
    }
}

static void cond_slot_clear(DarwinCondQueue *slots, size_t nslots, size_t idx) {
    size_t next = (idx + 1) & (nslots - 1);
    if (slots[next].address != 0) {
        slots[idx] = (DarwinCondQueue){.address = PSYNCH_TOMBSTONE};
        return;
    }
    slots[idx] = (DarwinCondQueue){0};
    for (size_t k = 1; k < nslots; ++k) {
        size_t prev = (idx - k) & (nslots - 1);
        if (slots[prev].address != PSYNCH_TOMBSTONE) break;
        slots[prev] = (DarwinCondQueue){0};
    }
}

static unsigned darwin_mutex_policy(uint64_t flags) {
    enum { SHARED = 0x10, POLICY_MASK = 0x1c0 };
    unsigned policy = (unsigned)flags & POLICY_MASK;
    if ((flags & SHARED) || (policy != PSYNCH_FIRST_FIT && policy != PSYNCH_FAIR_SHARE)) return 0;
    return policy;
}

// The ABI lock protects the queues. Check the mapping of both words under
// one MM read lock before taking the ABI lock. The queues only use addresses
// as keys and never dereference them while dropping a mutex or going to sleep.
static int darwin_psynch_word(const GuestMemory *memory, uint64_t address) {
    return address && guest_memory_prefix(memory, (GuestAddress){address}, 8, GUEST_READ | GUEST_WRITE) == 8;
}

int darwin_psynch_validate(KernelTask *task, const DarwinHost *darwin, int64_t number, const uint64_t args[8]) {
    if ((number == 301 || number == 302) && !darwin_mutex_policy(args[4])) return -LINUX_EOPNOTSUPP;
    if ((number == 301 || number == 302 || number == 305) &&
        (!darwin->unlock_before_wait || !darwin->lock_after_wait)) return -LINUX_EOPNOTSUPP;
    const GuestMemory *memory = task->process->memory;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int valid = darwin_psynch_word(memory, args[0]) &&
                (number != 305 || !args[3] || darwin_psynch_word(memory, args[3]));
    kernel_lock_release(task);
    return valid ? 0 : -LINUX_EFAULT;
}

typedef struct DarwinMutexWait {
    struct DarwinMutexWait *next;
    KernelThreadBlocker *blocker;
    uint32_t generation, result;
} DarwinMutexWait;

static void darwin_psynch_wait_unlock(KernelTask *task, const DarwinHost *darwin) {
    if (task->record.log) record_step(task, REC_BLOCK, 0);
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (state->psynch_lock_ready) kernel_mutex_unlock(&state->psynch_lock);
    if (darwin && darwin->unlock_before_wait) darwin->unlock_before_wait();
}

static void darwin_psynch_wait_lock(KernelTask *task, const DarwinHost *darwin) {
    if (darwin && darwin->lock_after_wait) darwin->lock_after_wait();
    if (task->record.log) record_step(task, REC_UNBLOCK, 0);
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (state->psynch_lock_ready) kernel_mutex_lock(&state->psynch_lock);
}

int64_t darwin_mutex_wait_or_drop(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int drop) {
    enum { LOCKED = 3, TICKET = 0x100 };
    const uint32_t mask = UINT32_C(0xffffff00);
    unsigned policy = darwin_mutex_policy(args[4]);
    if (!policy) return -LINUX_EOPNOTSUPP;

    if (args[0] <= PSYNCH_TOMBSTONE) return -LINUX_EINVAL;
    DarwinMutexQueue *slots = kernel_darwin_state(task->process)->mutexes;
    const size_t nslots = sizeof(kernel_darwin_state(task->process)->mutexes) / sizeof(*slots);
    const size_t start = ((size_t)(args[0] >> 5) ^ (size_t)(args[0] >> 13)) & (nslots - 1);
    DarwinMutexQueue *queue = NULL, *empty = NULL;
    for (size_t k = 0; k < nslots; ++k) {
        size_t i = (start + k) & (nslots - 1);
        uint64_t addr = slots[i].address;
        if (addr == args[0]) { queue = &slots[i]; break; }
        if (addr == 0) { if (!empty) empty = &slots[i]; break; }
        if (addr == PSYNCH_TOMBSTONE && !empty) empty = &slots[i];
    }
    if (!queue) {
        if (!empty) return -LINUX_ENOMEM;
        queue = empty;
        *queue = (DarwinMutexQueue){.address = args[0]};
    }
    const size_t queue_idx = (size_t)(queue - slots);

    uint32_t generation = (uint32_t)args[1] & mask;
    if (drop) {
        uint32_t next = ((uint32_t)args[2] + TICKET) & mask;
        DarwinMutexWait **waiter = &queue->waiters;
        while (*waiter && policy == PSYNCH_FAIR_SHARE && (*waiter)->generation != next) waiter = &(*waiter)->next;
        if (*waiter) {
            DarwinMutexWait *ready = *waiter;
            *waiter = ready->next;
            ready->result = generation | LOCKED;
            kernel_blocker_signal(ready->blocker, 0);
        } else {
            // The unlock can reach the kernel before the userspace waiter enters it.
            // Preserve every pending fair-share ticket instead of overwriting a single
            // scalar grant, otherwise concurrent pre-drops strand the earlier waiter forever.
            if (queue->grant_count < DARWIN_MUTEX_GRANTS_MAX)
                queue->grant_tickets[queue->grant_count++] = next;
            else
                ++queue->extra_grants;
        }
        if (!queue->waiters && !queue->grant_count && !queue->extra_grants)
            mutex_slot_clear(slots, nslots, queue_idx);
        return 0;
    }

    if (queue->grant_count || queue->extra_grants) {
        int matched = 0;
        if (policy == PSYNCH_FIRST_FIT) {
            if (queue->grant_count) --queue->grant_count;
            else --queue->extra_grants;
            matched = 1;
        } else {
            for (uint32_t g = 0; g < queue->grant_count; ++g) {
                if (queue->grant_tickets[g] == generation) {
                    queue->grant_tickets[g] = queue->grant_tickets[--queue->grant_count];
                    matched = 1;
                    break;
                }
            }
            if (!matched && queue->extra_grants) {
                --queue->extra_grants;
                matched = 1;
            }
        }
        if (matched) {
            if (!queue->waiters && !queue->grant_count && !queue->extra_grants)
                mutex_slot_clear(slots, nslots, queue_idx);
            return generation | LOCKED;
        }
    }
    KernelThreadBlocker *mblocker = darwin_task_blocker(task);
    if (!mblocker) return -LINUX_ENOMEM;
    DarwinMutexWait wait = {.blocker = mblocker, .generation = generation};
    DarwinMutexWait **tail = &queue->waiters;
    while (*tail) tail = &(*tail)->next;
    *tail = &wait;
    darwin_psynch_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(mblocker, -1);
    darwin_psynch_wait_lock(kernel_current, darwin);
    if (!wait.result) {
        DarwinMutexWait **entry = &queue->waiters;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        if (!queue->waiters && !queue->grant_count && !queue->extra_grants)
            mutex_slot_clear(slots, nslots, queue_idx);
    }
    return wait.result ? (int64_t)wait.result : status;
}

typedef struct DarwinCondWait {
    struct DarwinCondWait *next;
    KernelThreadBlocker *blocker;
    uint32_t seq;
    int signaled;
} DarwinCondWait;

static DarwinCondQueue *darwin_cond_queue(DarwinAbiState *state, uint64_t address) {
    if (address <= PSYNCH_TOMBSTONE) return NULL;
    DarwinCondQueue *slots = state->conds, *empty = NULL, *reusable = NULL;
    const size_t nslots = sizeof(state->conds) / sizeof(*slots);
    const size_t start = ((size_t)(address >> 5) ^ (size_t)(address >> 13)) & (nslots - 1);
    for (size_t k = 0; k < nslots; ++k) {
        size_t i = (start + k) & (nslots - 1);
        uint64_t addr = slots[i].address;
        if (addr == address) return &slots[i];
        if (addr == 0) { if (!empty) empty = &slots[i]; break; }
        if (addr == PSYNCH_TOMBSTONE) { if (!empty) empty = &slots[i]; continue; }
        if (!slots[i].waiters && !slots[i].preposts && !reusable) reusable = &slots[i];
    }
    DarwinCondQueue *slot = empty ? empty : reusable;
    if (!slot) return NULL;
    *slot = (DarwinCondQueue){.address = address};
    return slot;
}

int64_t darwin_cond_wait(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum { INC = 0x100u, MASK = 0xffffff00u, CBIT = 0x1u };
    if (args[3]) {
        uint64_t margs[8] = {args[3], (uint32_t)args[4], (uint32_t)(args[4] >> 32), 0, args[5], 0, 0, 0};
        darwin_mutex_wait_or_drop(task, darwin, margs, 1);
    }
    DarwinCondQueue *queue = darwin_cond_queue(kernel_darwin_state(task->process), args[0]);
    if (!queue) return -LINUX_ENOMEM;
    uint32_t cgen = (uint32_t)args[1] & MASK;
    uint32_t csgen = (uint32_t)(args[1] >> 32) & MASK;
    if (!queue->waiters && !queue->preposts && (int32_t)(cgen - queue->lword) <= 0) {
        queue->lword = cgen;
        queue->sword = csgen;
    } else {
        if ((int32_t)(cgen - queue->lword) > 0) queue->lword = cgen;
        if ((int32_t)(csgen - queue->sword) > 0) queue->sword = csgen;
    }
    // Only consume a prepost posted for a signal at or after this waiter's sequence number
    // (cgen <= prepost_seq); a later waiter that started after the signal must not steal it.
    if (queue->preposts && (int32_t)(queue->prepost_seq - cgen) >= 0) {
        --queue->preposts;
        return 0;
    }
    int64_t deadline = -1;
    int64_t sec = (int64_t)args[6];
    uint32_t nsec = (uint32_t)args[7];
    if (sec > 0 || (sec == 0 && nsec > 0)) {
        if (nsec >= 1000000000u) return -LINUX_EINVAL;
        deadline = kernel_clock_monotonic_ns() + sec * 1000000000LL + (int64_t)nsec;
    }
    KernelThreadBlocker *cblocker = darwin_task_blocker(task);
    if (!cblocker) return -LINUX_ENOMEM;
    DarwinCondWait wait = {.blocker = cblocker, .seq = cgen};
    // Keep waiters ordered by ascending sequence number so signal wakes the earliest waiter first.
    DarwinCondWait **pos = &queue->waiters;
    while (*pos && (int32_t)((*pos)->seq - cgen) <= 0) pos = &(*pos)->next;
    wait.next = *pos;
    *pos = &wait;
    darwin_psynch_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(cblocker, deadline);
    darwin_psynch_wait_lock(kernel_current, darwin);
    if (!wait.signaled) {
        DarwinCondWait **entry = &queue->waiters;
        while (*entry && *entry != &wait) entry = &(*entry)->next;
        if (*entry == &wait) *entry = wait.next;
        return status == -LINUX_ETIMEDOUT ? -LINUX_ETIMEDOUT : -LINUX_EINTR;
    }
    return 0;
}

typedef struct DarwinRwlockWait {
    struct DarwinRwlockWait *next;
    KernelThreadBlocker *blocker;
    uint32_t lseq;
    int is_write;
    uint32_t result;
} DarwinRwlockWait;

static DarwinRwlockQueue *darwin_rwlock_queue(DarwinAbiState *state, uint64_t address) {
    if (address <= PSYNCH_TOMBSTONE) return NULL;
    DarwinRwlockQueue *slots = state->rwlocks, *empty = NULL, *reusable = NULL;
    const size_t nslots = sizeof(state->rwlocks) / sizeof(*slots);
    const size_t start = ((size_t)(address >> 5) ^ (size_t)(address >> 13)) & (nslots - 1);
    for (size_t k = 0; k < nslots; ++k) {
        size_t i = (start + k) & (nslots - 1);
        uint64_t addr = slots[i].address;
        if (addr == address) return &slots[i];
        if (addr == 0) { if (!empty) empty = &slots[i]; break; }
        if (!slots[i].waiters && !slots[i].writer_active && !reusable) reusable = &slots[i];
    }
    DarwinRwlockQueue *slot = empty ? empty : reusable;
    if (!slot) return NULL;
    *slot = (DarwinRwlockQueue){.address = address};
    return slot;
}

static void darwin_rwlock_advance_useq(DarwinRwlockQueue *queue, uint32_t useq) {
    if (!queue->has_useq || (int32_t)(useq - queue->useq) > 0) {
        queue->useq = useq;
        queue->has_useq = 1;
    }
    if (queue->writer_active && (int32_t)(queue->useq - queue->writer_lseq) >= 0) {
        queue->writer_active = 0;
    }
}

static uint32_t darwin_rwlock_dispatch(DarwinRwlockQueue *queue, int clear_s_busy) {
    enum { RWL_KBIT = 0x1u, RWL_EBIT = 0x2u, RWL_IBIT = 0x40u, RWL_INC = 0x100u };
    if (queue->writer_active || !queue->waiters) return 0;
    uint32_t n_waiters = 0;
    for (DarwinRwlockWait *w = queue->waiters; w; w = w->next) ++n_waiters;
    int32_t active_locks = queue->has_useq ? ((int32_t)(queue->max_lseq - queue->useq) >> 8) : (int32_t)n_waiters + 1;
    DarwinRwlockWait *head = queue->waiters;
    if (head->is_write) {
        if (queue->has_useq && (int32_t)n_waiters >= active_locks) {
            queue->waiters = head->next;
            head->next = NULL;
            queue->writer_active = 1;
            queue->read_mode = 0;
            queue->writer_lseq = queue->useq + RWL_INC;
            // Omit RWL_IBIT only when woken by an unlock that holds S_BUSY (0x2);
            // otherwise include RWL_IBIT so libpthread always advances S by RWL_INC.
            head->result = RWL_INC | RWL_KBIT | RWL_EBIT | (clear_s_busy ? 0u : RWL_IBIT);
            kernel_blocker_signal(head->blocker, 0);
            return RWL_INC;
        }
        return 0;
    } else {
        uint32_t woken = 0;
        int first = clear_s_busy;
        while (queue->waiters && !queue->waiters->is_write) {
            DarwinRwlockWait *r = queue->waiters;
            queue->waiters = r->next;
            r->next = NULL;
            queue->read_mode = 1;
            // At most one woken reader omits RWL_IBIT when clearing an unlocker's S_BUSY (0x2);
            // all other woken readers include RWL_IBIT so they always add RWL_INC to S.
            r->result = RWL_INC | RWL_KBIT | (first ? 0u : RWL_IBIT);
            first = 0;
            kernel_blocker_signal(r->blocker, 0);
            woken += RWL_INC;
        }
        return woken;
    }
}

int64_t darwin_rwlock_op(KernelTask *task, const DarwinHost *darwin,
                                int64_t number, const uint64_t args[8]) {
    enum { RWL_KBIT = 0x1u, RWL_EBIT = 0x2u, RWL_IBIT = 0x40u, RWL_SEQ_MASK = 0xffffff00u, RWL_INC = 0x100u };
    uint64_t address = args[0];
    if (!address) return -LINUX_EINVAL;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinRwlockQueue *queue = darwin_rwlock_queue(state, address);
    if (!queue) return -LINUX_ENOMEM;

    uint32_t lgen = (uint32_t)args[1];
    uint32_t ugen = (uint32_t)args[2];
    uint32_t lseq = lgen & RWL_SEQ_MASK;
    uint32_t useq = ugen & RWL_SEQ_MASK;
    uint32_t rw_words[11];
    int s_busy = 0;
    if (task->process->memory &&
        guest_copy_in(task->process->memory, address, rw_words, sizeof(rw_words)) == 0 &&
        (rw_words[0] == 0x52574c4bu || rw_words[0] == 0x2da8b3b4u)) {
        uint32_t mem_lseq = rw_words[8] & RWL_SEQ_MASK;
        uint32_t mem_useq = rw_words[10] & RWL_SEQ_MASK;
        s_busy = (rw_words[9] & 0x2u) != 0;
        if ((int32_t)(mem_useq - useq) > 0) useq = mem_useq;
        if ((int32_t)(mem_lseq - lseq) > 0) {
            if (!queue->has_useq || (int32_t)(mem_lseq - queue->max_lseq) > 0)
                queue->max_lseq = mem_lseq;
        }
    }
    if (!queue->waiters && !queue->writer_active && !queue->read_mode &&
        queue->has_useq && (int32_t)(lseq - queue->useq) < 0) {
        queue->has_useq = 0;
        queue->useq = 0;
        queue->max_lseq = 0;
    }
    if (!queue->has_useq || (int32_t)(lseq - queue->max_lseq) > 0) queue->max_lseq = lseq;
    darwin_rwlock_advance_useq(queue, useq);

    if (number == 308 || number == 309 || number == 299) { // unlock, unlock2, downgrade
        // Only clear writer_active on explicit downgrade (299) or when useq has reached
        // writer_lseq (handled in darwin_rwlock_advance_useq above); a delayed reader
        // unlock from before the writer took ownership must not clobber writer_active.
        if (number == 299) {
            queue->writer_active = 0;
            queue->read_mode = 1;
        } else if (queue->has_useq && (int32_t)(queue->useq - queue->max_lseq) >= 0) {
            queue->read_mode = 0;
        }
        uint32_t woken = darwin_rwlock_dispatch(queue, s_busy);
        return (int64_t)woken;
    }

    // Advancing useq from this caller's ugen may satisfy an already-queued writer.
    // Non-unlock callers do not own S_BUSY, so woken waiters must include RWL_IBIT.
    (void)darwin_rwlock_dispatch(queue, 0);

    int is_write = (number == 307 || number == 298 || number == 300);
    if (is_write) {
        uint32_t n_waiters = 0;
        for (DarwinRwlockWait *w = queue->waiters; w; w = w->next) ++n_waiters;
        int32_t active_locks = queue->has_useq ? ((int32_t)(queue->max_lseq - queue->useq) >> 8) : (int32_t)n_waiters + 2;
        if (!queue->writer_active && !queue->waiters && queue->has_useq && active_locks <= 1) {
            queue->writer_active = 1;
            queue->read_mode = 0;
            queue->writer_lseq = queue->useq + RWL_INC;
            return (int64_t)(RWL_INC | RWL_KBIT | RWL_EBIT | RWL_IBIT);
        }
    } else {
        int any_writer = 0;
        for (DarwinRwlockWait *w = queue->waiters; w; w = w->next) {
            if (w->is_write) { any_writer = 1; break; }
        }
        if (!queue->writer_active && !any_writer &&
            (queue->read_mode || !(lgen & RWL_EBIT))) {
            queue->read_mode = 1;
            return (int64_t)(RWL_INC | RWL_KBIT | RWL_IBIT);
        }
    }

    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EOPNOTSUPP;
    KernelThreadBlocker *rblocker = darwin_task_blocker(task);
    if (!rblocker) return -LINUX_ENOMEM;
    DarwinRwlockWait wait = {.blocker = rblocker, .lseq = lseq, .is_write = is_write};
    DarwinRwlockWait **pos = &queue->waiters;
    while (*pos && (int32_t)((*pos)->lseq - lseq) <= 0) pos = &(*pos)->next;
    wait.next = *pos;
    *pos = &wait;
    // Queueing this thread may bring n_waiters == active_locks (meaning zero holders remain),
    // which allows an already-queued head writer to proceed immediately.
    (void)darwin_rwlock_dispatch(queue, 0);
    if (wait.result) return (int64_t)wait.result;
    darwin_psynch_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(rblocker, -1);
    darwin_psynch_wait_lock(kernel_current, darwin);
    if (!wait.result) {
        DarwinRwlockWait **entry = &queue->waiters;
        while (*entry && *entry != &wait) entry = &(*entry)->next;
        if (*entry == &wait) *entry = wait.next;
        return status ? status : -LINUX_EINTR;
    }
    return (int64_t)wait.result;
}

int64_t darwin_cond_signal(KernelTask *task, const uint64_t args[8], int broadcast) {
    enum { INC = 0x100u, MASK = 0xffffff00u, CBIT = 0x1u, PBIT = 0x2u };
    DarwinCondQueue *queue = darwin_cond_queue(kernel_darwin_state(task->process), args[0]);
    if (!queue) return -LINUX_ENOMEM;
    uint32_t cgen = (uint32_t)args[1] & MASK;
    uint32_t csgen = (uint32_t)(args[1] >> 32) & MASK;
    if (!queue->waiters && !queue->preposts && (int32_t)(cgen - queue->lword) <= 0) {
        queue->lword = cgen;
        queue->sword = csgen;
    } else {
        if ((int32_t)(cgen - queue->lword) > 0) queue->lword = cgen;
        if ((int32_t)(csgen - queue->sword) > 0) queue->sword = csgen;
    }
    uint32_t updatebits = 0;
    if (broadcast) {
        DarwinCondWait **entry = &queue->waiters;
        while (*entry) {
            DarwinCondWait *ready = *entry;
            if ((int32_t)(cgen - ready->seq) >= 0) {
                *entry = ready->next;
                ready->next = NULL;
                ready->signaled = 1;
                kernel_blocker_signal(ready->blocker, 0);
                updatebits += INC;
            } else {
                entry = &ready->next;
            }
        }
        uint32_t remaining = (cgen - (queue->sword + updatebits)) & MASK;
        if ((int32_t)remaining > 0) {
            if (!queue->preposts || (int32_t)(cgen - queue->prepost_seq) > 0)
                queue->prepost_seq = cgen;
            queue->preposts += remaining >> 8;
            updatebits += remaining;
        }
    } else {
        DarwinCondWait **entry = &queue->waiters;
        DarwinCondWait *ready = NULL;
        while (*entry) {
            if ((int32_t)(cgen - (*entry)->seq) >= 0) {
                ready = *entry;
                *entry = ready->next;
                ready->next = NULL;
                break;
            }
            entry = &(*entry)->next;
        }
        if (ready) {
            ready->signaled = 1;
            kernel_blocker_signal(ready->blocker, 0);
            updatebits += INC;
        } else if ((int32_t)(cgen - queue->sword) > 0) {
            if (!queue->preposts || (int32_t)(cgen - queue->prepost_seq) > 0)
                queue->prepost_seq = cgen;
            ++queue->preposts;
            updatebits += INC;
        }
    }
    queue->sword += updatebits;
    if (queue->lword == queue->sword) {
        updatebits |= CBIT;
    } else if (!queue->waiters && queue->preposts) {
        updatebits |= PBIT;
    }
    return updatebits;
}

int64_t darwin_cond_clrprepost(KernelTask *task, const uint64_t args[8]) {
    if (args[0] <= PSYNCH_TOMBSTONE) return 0;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const size_t nslots = sizeof(state->conds) / sizeof(state->conds[0]);
    const size_t start = ((size_t)(args[0] >> 5) ^ (size_t)(args[0] >> 13)) & (nslots - 1);
    for (size_t k = 0; k < nslots; ++k) {
        size_t i = (start + k) & (nslots - 1);
        uint64_t addr = state->conds[i].address;
        if (addr == 0) break;
        if (addr == args[0]) {
            state->conds[i].preposts = 0;
            state->conds[i].prepost_seq = 0;
            if (!state->conds[i].waiters) cond_slot_clear(state->conds, nslots, i);
            break;
        }
    }
    return 0;
}

static int ulock_owner_check(KernelTask *task, uint64_t address, uint32_t expected, int *changed) {
    if (changed) *changed = 0;
    if (!expected) return 0;
    uint32_t word;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int bad = guest_copy_in(task->process->memory, address, &word, sizeof(word));
    kernel_lock_release(task);
    if (bad) return -LINUX_EFAULT;
    if (word != expected) {
        if (changed) *changed = 1;
        return 0;
    }
    // The low two bits of an unfair-lock word are user-space flags. Mach port
    // names use both bits, so reconstruct the owner with | 3 as XNU does.
    uint32_t owner = word | 3u;
    if (owner == UINT32_MAX) return -LINUX_ESRCH;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    // Lock-free fast path: avoid process-wide abi_lock on contended os_unfair_lock waits.
    uint32_t cache_slot = (owner >> 2) & 63u;
    if (__atomic_load_n(&state->live_thread_cache[cache_slot], __ATOMIC_ACQUIRE) == owner)
        return 0;
    if (owner == DARWIN_THREAD_SELF) {
        // The initial thread's reserved name is materialized as a port only
        // when mach_thread_self or task_threads first asks for a send right.
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        int alive = 0;
        for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task) {
            if (thread->tid == task->process->pid && !thread->exiting) {
                alive = 1;
                break;
            }
        }
        kernel_lock_release(task);
        if (alive) return 0;
    }
    int lock_abi = state->abi_lock_ready && !kernel_darwin_thread(task)->abi_lock_held;
    if (lock_abi) kernel_darwin_abi_lock(task->process);
    DarwinPort *port = darwin_port(state, owner);
    int dead = !port || port->kind != DARWIN_PORT_THREAD;
    if (!dead) __atomic_store_n(&state->live_thread_cache[cache_slot], owner, __ATOMIC_RELEASE);
    if (lock_abi) kernel_darwin_abi_unlock(task->process);
    return dead ? -LINUX_EOWNERDEAD : 0;
}

int darwin_ulock_owner_error(KernelTask *task, uint64_t address, uint32_t expected) {
    return ulock_owner_check(task, address, expected, NULL);
}

// __ulock_wait, __ulock_wake and __ulock_wait2, over the process's futexes (core/event/futex.h):
// every waiter, with a timeout or without, waits on the word's one queue, where one wake finds it.
int64_t darwin_ulock(KernelTask *task, int64_t number, const uint64_t args[8]) {
    enum {
        COMPARE_AND_WAIT = 1,
        UNFAIR_LOCK = 2,
        COMPARE_AND_WAIT_SHARED = 3,
        UNFAIR_LOCK64_SHARED = 4,
        COMPARE_AND_WAIT64 = 5,
        COMPARE_AND_WAIT64_SHARED = 6,
        WAKE_ALL = 0x100,
        WAKE_THREAD = 0x200,
    };
    const int64_t second = 1000000000;
    const unsigned operation = (uint32_t)args[0], opcode = operation & 255u;
    const uint64_t address = args[1];
    if (opcode < COMPARE_AND_WAIT || opcode > COMPARE_AND_WAIT64_SHARED) return -LINUX_EOPNOTSUPP;
    const int is_unfair = (opcode == UNFAIR_LOCK || opcode == UNFAIR_LOCK64_SHARED);
    const int is_shared = (opcode == COMPARE_AND_WAIT_SHARED || opcode == UNFAIR_LOCK64_SHARED ||
                           opcode == COMPARE_AND_WAIT64_SHARED);
    const int is_64 = (opcode == UNFAIR_LOCK64_SHARED || opcode == COMPARE_AND_WAIT64 ||
                       opcode == COMPARE_AND_WAIT64_SHARED);
    const uint64_t align_mask = is_64 ? 7u : 3u;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const uint32_t bucket = (uint32_t)(((address >> 2) ^ (address >> 11)) & 511u);
    const HostTask *tasks = task->process->host ? task->process->host->task : NULL;
    if (number == 516) {
        if (address & align_mask) return -LINUX_EINVAL;
        // Seq-cst zero-waiter fast path (private ulocks only): waiters increment
        // ulock_waiters[bucket] with seq_cst before reading *address, so 0 guarantees no waiter.
        if (!is_shared && !__atomic_load_n(&state->ulock_waiters[bucket], __ATOMIC_SEQ_CST))
            return -LINUX_ENOENT;
        // ulock_wait returns the remaining waiter count for UNFAIR_LOCK, so wake a single waiter
        // unless the caller asked for WAKE_ALL / WAKE_THREAD (avoiding thundering herd).
        const int all = (operation & (WAKE_ALL | WAKE_THREAD)) != 0;
        int64_t woken;
        if (!is_shared && tasks && tasks->futex_wake_private) {
            woken = tasks->futex_wake_private(task, address, all ? INT32_MAX : 1);
        } else {
            const uint64_t fop = KERNEL_FUTEX_WAKE | (is_shared ? 0u : KERNEL_FUTEX_PRIVATE_FLAG);
            const GuestSyscall wake = {.number = 98, .args = {address, fop, all ? INT32_MAX : 1}};
            woken = kernel_darwin_linux_syscall(task, &wake).value;
        }
        return woken < 0 ? woken : woken ? 0 : -LINUX_ENOENT;
    }
    if (address & align_mask) return -LINUX_EINVAL;
    if (!is_shared && (!tasks || !tasks->futex_wait_until)) return -LINUX_EOPNOTSUPP;
    const uint64_t expected64 = args[2];
    const uint32_t expected = (uint32_t)expected64;
    if (is_64) {
        uint64_t cur64 = 0;
        if (guest_copy_in(task->process->memory, address, &cur64, sizeof(cur64))) return -LINUX_EFAULT;
        if (cur64 != expected64)
            return is_unfair ? (int64_t)(is_shared ? 0u : __atomic_load_n(&state->ulock_waiters[bucket], __ATOMIC_ACQUIRE)) : 0;
    }
    int64_t until = INT64_MAX;
    if (args[3]) {
        uint64_t timeout = number == 515 ? (uint64_t)(uint32_t)args[3] * 1000 : args[3];
        int64_t now = kernel_clock_monotonic_ns();
        if (timeout < (uint64_t)(INT64_MAX - now)) until = now + (int64_t)timeout;
    }
    for (;;) {
        int64_t end = until;
        if (opcode == UNFAIR_LOCK) {
            uint32_t owner = expected ? (expected | 3u) : 0u;
            // Lock-free pre-check: if expected's owner is already cached as a live thread port,
            // skip ulock_owner_check's KSYS_LOCK_MM_READ; futex_wait_until checks *address == expected.
            int known_alive = !owner ||
                __atomic_load_n(&state->live_thread_cache[(owner >> 2) & 63u], __ATOMIC_ACQUIRE) == owner;
            if (!known_alive) {
                int changed = 0;
                int error = ulock_owner_check(task, address, expected, &changed);
                if (error) return error;
                if (changed) return (int64_t)__atomic_load_n(&state->ulock_waiters[bucket], __ATOMIC_ACQUIRE);
            }
            // A dead owner makes no ulock_wake: an untimed waiter that already slept when its owner's
            // thread ended looks again now and then.
            if (!args[3]) end = kernel_clock_monotonic_ns() + second;
        }
        const KernelTimespec deadline = {.sec = end / second, .nsec = end % second};
        int64_t result;
        uint32_t rem = 0;
        if (is_shared && end == INT64_MAX) {
            const GuestSyscall wait = {
                .number = 98,
                .args = {address, KERNEL_FUTEX_WAIT, expected, 0, 0, 0},
            };
            result = kernel_darwin_linux_syscall(task, &wait).value;
        } else {
            if (!tasks || !tasks->futex_wait_until) return -LINUX_EOPNOTSUPP;
            __atomic_fetch_add(&state->ulock_waiters[bucket], 1u, __ATOMIC_SEQ_CST);
            result = tasks->futex_wait_until(task, address, expected, end == INT64_MAX ? NULL : &deadline);
            rem = __atomic_fetch_sub(&state->ulock_waiters[bucket], 1u, __ATOMIC_SEQ_CST) - 1u;
        }
        if (result == -LINUX_ETIMEDOUT && !args[3]) continue;
        if (result == 0 || result == -LINUX_EAGAIN) return is_unfair ? (int64_t)rem : 0;
        return result;
    }
}

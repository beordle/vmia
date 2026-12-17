// Linux advisory file locks: lock sets, and the locks that core/ keeps (file_lock.h).

#include "core/fd/file_lock.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/instance/instance.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>

int kernel_lock_range(const LinuxFlock *request, int64_t base, int64_t *start, int64_t *end) {
    if (__builtin_add_overflow(base, request->start, start)) return -LINUX_EOVERFLOW;
    if (*start < 0) return -LINUX_EINVAL;
    if (request->len == 0) {
        *end = INT64_MAX;
    } else if (request->len > 0) {
        if (__builtin_add_overflow(*start, request->len - 1, end)) return -LINUX_EOVERFLOW;
    } else {
        if (request->len < -*start) return -LINUX_EINVAL;
        *end = *start - 1;
        *start += request->len;
    }
    return 0;
}

// ---- Lock sets ----------------------------------------------------------------------------------

static int same_file(const KernelLockRecord *a, const KernelLockRecord *b) {
    return a->lock_namespace == b->lock_namespace && a->file.dev == b->file.dev && a->file.ino == b->file.ino;
}

static int same_owner(const KernelLockRecord *a, const KernelLockRecord *b) {
    return a->kind == b->kind && a->owner == b->owner && same_file(a, b);
}

static int overlap(const KernelLockRecord *lock, int64_t start, int64_t end) {
    return lock->start <= end && start <= lock->end;
}

static const KernelLockRecord *find_conflict(const KernelLockRecord *records, size_t count,
                                             const KernelLockRecord *request, int write) {
    for (size_t index = 0; index < count; ++index) {
        const KernelLockRecord *lock = &records[index];
        if ((lock->kind == KERNEL_LOCK_FLOCK) != (request->kind == KERNEL_LOCK_FLOCK) || !same_file(lock, request) ||
            (lock->kind == request->kind && lock->owner == request->owner))
            continue;
        if (overlap(lock, request->start, request->end) && (lock->write || write)) return lock;
    }
    return NULL;
}

// Takes [request->start, request->end] out of the locks of the request's owner, splitting the one
// that reaches past both ends. A split needs one free record, which the caller has made sure of.
// Returns whether anything was taken.
static int carve(KernelLockRecord *records, size_t *count, const KernelLockRecord *request) {
    int64_t start = request->start, end = request->end;
    int changed = 0, split = 0;
    KernelLockRecord tail;
    size_t kept = 0;
    for (size_t index = 0; index < *count; ++index) {
        KernelLockRecord lock = records[index];
        if (!same_owner(&lock, request) || !overlap(&lock, start, end)) {
            records[kept++] = lock;
            continue;
        }
        changed = 1;
        if (lock.start < start && end < lock.end) {
            tail = lock;
            tail.start = end + 1;
            split = 1;
        }
        if (lock.start < start) {
            lock.end = start - 1;
            records[kept++] = lock;
        } else if (end < lock.end) {
            lock.start = end + 1;
            records[kept++] = lock;
        }
    }
    if (split) records[kept++] = tail;
    *count = kept;
    return changed;
}

// Sets the request's lock (`unlock`: takes it away) over its range. Returns whether the set
// changed, or -LINUX_ENOLCK without room (nothing changed).
static int apply(KernelLockRecord *records, size_t *count, size_t capacity, const KernelLockRecord *request,
                 int unlock) {
    int splits = 0;
    for (size_t index = 0; index < *count; ++index) {
        const KernelLockRecord *lock = &records[index];
        if (!same_owner(lock, request)) continue;
        if (!unlock && lock->write == request->write && lock->start <= request->start && request->end <= lock->end)
            return 0; // held already
        if (lock->start < request->start && request->end < lock->end) splits = 1;
    }
    if (*count + (size_t)splits + (size_t)!unlock > capacity) return -LINUX_ENOLCK;
    int changed = carve(records, count, request);
    if (unlock) return changed;
    // The new lock absorbs the owner's locks of its type that it touches.
    KernelLockRecord added = *request;
    size_t kept = 0;
    for (size_t index = 0; index < *count; ++index) {
        KernelLockRecord lock = records[index];
        if (same_owner(&lock, &added) && lock.write == added.write &&
            (lock.end == added.start - 1 || added.end == lock.start - 1)) {
            if (lock.start < added.start) added.start = lock.start;
            if (lock.end > added.end) added.end = lock.end;
            continue;
        }
        records[kept++] = lock;
    }
    records[kept++] = added;
    *count = kept;
    return 1;
}

int kernel_lock_set_try(KernelLockRecord *records, size_t *count, size_t capacity, KernelLockMode mode, int type,
                        const KernelLockRecord *request, KernelLockRecord *conflict, int *changed) {
    *changed = 0;
    KernelLockRecord wanted = *request;
    wanted.write = type == LINUX_F_WRLCK;
    // flock replaces the owner's lock: the old one goes first, even when the new one waits. A
    // flock lock covers the whole file, so taking it away splits nothing.
    if (wanted.kind == KERNEL_LOCK_FLOCK && mode != KERNEL_LOCK_TEST) *changed = carve(records, count, &wanted);
    const KernelLockRecord *found = type == LINUX_F_UNLCK ? NULL : find_conflict(records, *count, &wanted, wanted.write);
    if (found) {
        if (conflict) *conflict = *found;
        return -LINUX_EAGAIN;
    }
    if (mode == KERNEL_LOCK_TEST) return 0;
    int applied = apply(records, count, capacity, &wanted, type == LINUX_F_UNLCK);
    assert(applied != -LINUX_EAGAIN); // -EAGAIN says *conflict was written; apply fails with ENOLCK
    if (applied < 0) return applied;
    *changed |= applied;
    return 0;
}

int kernel_lock_set_drop(KernelLockRecord *records, size_t *count, int posix, uint64_t owner) {
    size_t kept = 0;
    for (size_t index = 0; index < *count; ++index) {
        if (records[index].owner == owner && (records[index].kind == KERNEL_LOCK_POSIX) == (posix != 0)) continue;
        records[kept++] = records[index];
    }
    int dropped = kept != *count;
    *count = kept;
    return dropped;
}

void kernel_lock_report(LinuxFlock *answer, const KernelLockRecord *conflict) {
    if (!conflict) {
        answer->type = LINUX_F_UNLCK;
        return;
    }
    *answer = (LinuxFlock){.type = conflict->write ? LINUX_F_WRLCK : LINUX_F_RDLCK, .whence = 0,
                           .start = conflict->start,
                           .len = conflict->end == INT64_MAX ? 0 : conflict->end - conflict->start + 1,
                           .pid = conflict->pid};
}

// ---- The locks core/ keeps ----------------------------------------------------------------------

// The locks of the open file descriptions of this host process (whatever guest processes it
// runs, which share descriptions as Linux's processes do, and so their locks), a lock set under
// one mutex (a level 5 object lock, waiter.h); waiters for a lock sleep on `waiters`, which every
// change notifies with the mutex held. `count` mirrors `used` for a look without the mutex.
static struct {
    _Atomic int state; // 0 before initialization, 1 during, 2 after
    _Atomic size_t count;
    KernelMutex lock;
    KernelWaiterQueue waiters;
    KernelLockRecord *records;
    size_t used, capacity;
} table;

static void ensure_initialized(void) {
    if (atomic_load_explicit(&table.state, memory_order_acquire) == 2) return;
    int expected = 0;
    if (atomic_compare_exchange_strong(&table.state, &expected, 1)) {
        kernel_mutex_init(&table.lock);
        kernel_wq_init(&table.waiters);
        atomic_store_explicit(&table.state, 2, memory_order_release);
        return;
    }
    while (atomic_load_explicit(&table.state, memory_order_acquire) != 2) {}
}

// Makes room for any one request (KERNEL_LOCK_SET_SLACK). 0 or -LINUX_ENOMEM.
static int make_room(void) {
    if (table.used + KERNEL_LOCK_SET_SLACK <= table.capacity) return 0;
    size_t capacity = table.capacity ? table.capacity * 2 : 16;
    KernelLockRecord *records = realloc(table.records, capacity * sizeof(*records));
    if (!records) return -LINUX_ENOMEM;
    table.records = records;
    table.capacity = capacity;
    return 0;
}

int kernel_file_lock(KernelFileId file, const void *owner, int is_flock, KernelLockMode mode, int *type,
                     int64_t *start, int64_t *end, const KernelBlockHooks *block) {
    ensure_initialized();
    KernelLockRecord request = {
        .file = file, .owner = (uint64_t)(uintptr_t)owner, .start = *start, .end = *end, .pid = -1,
        .kind = is_flock ? KERNEL_LOCK_FLOCK : owner ? KERNEL_LOCK_OFD : KERNEL_LOCK_POSIX};
    // The process's POSIX locks are not recorded (file_lock.h): they are only looked at.
    KernelLockMode look = owner ? mode : KERNEL_LOCK_TEST;
    KernelThreadBlocker blocker;
    int waiting = 0;
    int result;
    kernel_mutex_lock(&table.lock);
    for (;;) {
        if ((result = make_room())) break;
        KernelLockRecord conflict;
        int changed;
        result = kernel_lock_set_try(table.records, &table.used, table.capacity, look, *type, &request, &conflict,
                                     &changed);
        atomic_store(&table.count, table.used);
        if (changed) kernel_wq_notify(&table.waiters, GUEST_EVENT_IN);
        if (mode == KERNEL_LOCK_TEST) {
            if (result == -LINUX_EAGAIN) {
                *type = conflict.write ? LINUX_F_WRLCK : LINUX_F_RDLCK;
                *start = conflict.start;
                *end = conflict.end;
                result = 0;
            } else {
                *type = LINUX_F_UNLCK;
            }
            break;
        }
        if (result != -LINUX_EAGAIN || mode == KERNEL_LOCK_TRY) break;
        // Where the call may, it parks (core/event/park.h) on the table's queue, subscribed before
        // the table is let go so that no change is missed, and asks again when it runs again.
        KernelTask *task = kernel_current;
        if (kernel_park_may(task)) {
            KernelParkWait *wait = kernel_park_reserve(task, 1);
            if (!wait) {
                result = -LINUX_ENOMEM;
                break;
            }
            wait->queue = &table.waiters;
            kernel_wq_add(&table.waiters, &wait->waiter);
            result = (int)kernel_park_hold(task, 1, 0, NULL, -1);
            break;
        }
        // Wait for a change, subscribed before the table is let go so that none is missed.
        if (!waiting) kernel_blocker_init(&blocker);
        waiting = 1;
        kernel_blocker_reset(&blocker);
        KernelWaiter waiter = {.blocker = &blocker};
        kernel_wq_add(&table.waiters, &waiter);
        kernel_mutex_unlock(&table.lock);
        if (block && block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
        result = kernel_blocker_wait_interruptible(&blocker, -1);
        if (block && block->lock_after_sleep) block->lock_after_sleep(block->ctx);
        kernel_wq_remove(&table.waiters, &waiter);
        kernel_mutex_lock(&table.lock);
        if (result) break;
    }
    kernel_mutex_unlock(&table.lock);
    if (waiting) kernel_blocker_destroy(&blocker);
    return result;
}

void kernel_file_locks_release(const void *owner) {
    if (!atomic_load_explicit(&table.count, memory_order_acquire)) return;
    kernel_mutex_lock(&table.lock);
    if (kernel_lock_set_drop(table.records, &table.used, 0, (uint64_t)(uintptr_t)owner)) {
        atomic_store(&table.count, table.used);
        kernel_wq_notify(&table.waiters, GUEST_EVENT_IN);
    }
    kernel_mutex_unlock(&table.lock);
}

static size_t add_held(KernelHeldLock *held, size_t capacity, size_t count, const KernelLockRecord *record) {
    if (count < capacity)
        held[count] = (KernelHeldLock){.kind = record->kind, .write = record->write, .start = record->start,
                                       .end = record->end};
    return count + 1;
}

size_t kernel_file_locks_held(const void *owner, KernelHeldLock *held, size_t capacity) {
    if (!atomic_load_explicit(&table.count, memory_order_acquire)) return 0;
    size_t count = 0;
    kernel_mutex_lock(&table.lock);
    for (size_t i = 0; i < table.used; ++i)
        if (table.records[i].kind != KERNEL_LOCK_POSIX && table.records[i].owner == (uint64_t)(uintptr_t)owner)
            count = add_held(held, capacity, count, &table.records[i]);
    kernel_mutex_unlock(&table.lock);
    return count;
}

void kernel_file_locks_before_fork(void) {
    ensure_initialized();
    kernel_mutex_lock(&table.lock);
}

void kernel_file_locks_after_fork_parent(void) {
    if (atomic_load_explicit(&table.state, memory_order_acquire) == 2) kernel_mutex_unlock(&table.lock);
}

void kernel_file_locks_forked(void) {
    if (atomic_load_explicit(&table.state, memory_order_acquire) != 2) return;
    kernel_mutex_init(&table.lock);
    kernel_wq_forked(&table.waiters);
}

// Follow a bounded chain of POSIX owners, as Linux does. Resolve each wait against the current
// lock set so an unlock or range change cannot leave a stale dependency before the waiter wakes.
static int posix_lock_cycle(const KernelInstanceLocks *locks, size_t used, const KernelLockRecord *request,
                            const KernelLockRecord *blocker) {
    enum { MAX_LOCK_CHAIN = 10 };
    for (unsigned step = 0; step <= MAX_LOCK_CHAIN && blocker && blocker->kind == KERNEL_LOCK_POSIX; ++step) {
        if (blocker->owner == request->owner) return 1;
        uint64_t blocked_owner = blocker->owner;
        blocker = NULL;
        for (unsigned i = 0; i < locks->waiters_used && !blocker; ++i) {
            const KernelLockRecord *waiter = &locks->posix_waiters[i];
            if (waiter->pid && waiter->owner == blocked_owner)
                blocker = find_conflict(locks->records, used, waiter, waiter->write);
        }
    }
    return 0;
}

static KernelLockRecord *record_posix_wait(KernelInstanceLocks *locks, const KernelLockRecord *request, int type) {
    unsigned slot = 0;
    while (slot < locks->waiters_used && locks->posix_waiters[slot].pid) ++slot;
    if (slot == KERNEL_INSTANCE_POSIX_LOCK_WAITERS) return NULL;
    KernelLockRecord *wait = &locks->posix_waiters[slot];
    *wait = *request;
    wait->write = type == LINUX_F_WRLCK;
    if (slot == locks->waiters_used) ++locks->waiters_used;
    return wait;
}

// The parked wait of an instance's lock (core/event/park.h): the watch of the table's changes its
// waiter is on, and the record of a POSIX lock's wait that deadlock detection reads, both the
// park's until the wait ends. The record is the instance's, and goes in the process that made it
// (`process`): the child of a fork lets go of the other threads' parked waits, and one of them is
// still the parent's.
typedef struct {
    KernelWakeWatch watch;
    Instance *instance;
    KernelLockRecord *posix_wait;
    int32_t process;
} ParkedLock;

static void unpark_lock(void *object) {
    ParkedLock *parked = object;
    if (parked->posix_wait && parked->process == parked->instance->processes->self) {
        KernelInstanceLocks *locks = parked->instance->file_locks;
        kernel_ptable_lock_word(parked->instance->processes, &locks->lock);
        parked->posix_wait->pid = 0;
        kernel_ptable_unlock_word(&locks->lock);
    }
    kernel_wake_unwatch(parked->instance->wake, &parked->watch);
    free(parked);
}

int kernel_instance_file_lock(Instance *instance, const KernelLockRecord *request,
                              KernelLockMode mode, int type, KernelLockRecord *conflict,
                              const KernelBlockHooks *block) {
    KernelInstanceLocks *locks = instance->file_locks;
    KernelWakeWatch watch;
    KernelThreadBlocker blocker;
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN};
    KernelLockRecord first_conflict, *posix_wait = NULL;
    KernelLockRecord *observed = conflict ? conflict : &first_conflict;
    int track_posix = mode == KERNEL_LOCK_WAIT && request->kind == KERNEL_LOCK_POSIX;
    int waiting = 0;
    int result;
    KernelTask *task = kernel_current;
    KernelParkWait *parked = NULL;
    for (;;) {
        if (waiting) {
            kernel_blocker_reset(parked ? kernel_park_blocker(task) : &blocker);
            kernel_wake_arm(instance->wake, &locks->changed);
        }
        kernel_ptable_lock_word(instance->processes, &locks->lock);
        size_t used = atomic_load(&locks->used);
        int changed;
        result = kernel_lock_set_try(locks->records, &used, KERNEL_INSTANCE_FILE_LOCKS,
                                     mode, type, request, observed, &changed);
        if (track_posix && result == -LINUX_EAGAIN) {
            if (posix_lock_cycle(locks, used, request, observed)) result = -LINUX_EDEADLK;
            else if (!posix_wait && !(posix_wait = record_posix_wait(locks, request, type))) result = -LINUX_ENOLCK;
        }
        if (posix_wait && result != -LINUX_EAGAIN) {
            posix_wait->pid = 0;
            posix_wait = NULL;
        }
        atomic_store(&locks->used, (uint32_t)used);
        kernel_ptable_unlock_word(&locks->lock);
        if (changed) kernel_wake_notify(instance->wake, &locks->changed, GUEST_EVENT_IN);
        if (result != -LINUX_EAGAIN || mode != KERNEL_LOCK_WAIT) break;
        // Where the call may, it parks (core/event/park.h): subscribed, it looks once more, then
        // hands the watch and the record of its wait to the park.
        if (!waiting && kernel_park_may(task)) {
            ParkedLock *lock = calloc(1, sizeof(*lock));
            parked = lock ? kernel_park_reserve(task, 1) : NULL;
            if (!parked) {
                free(lock);
                result = -LINUX_ENOMEM;
                break;
            }
            lock->instance = instance;
            lock->process = instance->processes->self;
            kernel_wake_watch(instance->wake, &lock->watch, &locks->changed);
            *parked = (KernelParkWait){.waiter = parked->waiter, .queue = &lock->watch.queue, .kept = lock,
                                       .release = unpark_lock};
            parked->waiter.interest_mask = GUEST_EVENT_IN;
            kernel_wq_add(&lock->watch.queue, &parked->waiter);
            waiting = 1;
            continue;
        }
        if (parked) {
            result = (int)kernel_park_hold(task, 1, 0, NULL, -1);
            if (result == KERNEL_PARK) {
                ((ParkedLock *)parked->kept)->posix_wait = posix_wait;
                posix_wait = NULL;
                parked = NULL;
            }
            break;
        }
        if (!waiting) {
            kernel_blocker_init(&blocker);
            kernel_wake_watch_call(instance->wake, &watch, &locks->changed);
            kernel_wq_add(&watch.queue, &waiter);
            waiting = 1;
            continue;
        }
        if (block && block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
        result = kernel_blocker_wait_interruptible(&blocker, -1);
        if (block && block->lock_after_sleep) block->lock_after_sleep(block->ctx);
        if (result) break;
    }
    if (posix_wait) {
        kernel_ptable_lock_word(instance->processes, &locks->lock);
        posix_wait->pid = 0;
        kernel_ptable_unlock_word(&locks->lock);
    }
    // Not parked after all (ready, or an error): the watch goes as the wait's would.
    if (parked) kernel_park_drop(parked, 1);
    else if (waiting && result != KERNEL_PARK) {
        kernel_wq_remove(&watch.queue, &waiter);
        kernel_wake_unwatch(instance->wake, &watch);
        kernel_blocker_destroy(&blocker);
    }
    return result;
}

void kernel_instance_file_locks_close(Instance *instance, KernelFileId file, KernelLockNamespace lock_namespace,
                                      int32_t table_owner) {
    KernelInstanceLocks *locks = instance ? instance->file_locks : NULL;
    if (!locks || !atomic_load(&locks->used)) return;
    kernel_ptable_lock_word(instance->processes, &locks->lock);
    uint32_t used = atomic_load(&locks->used);
    uint32_t keep = 0;
    const KernelLockRecord closed = {.file = file, .lock_namespace = (uint16_t)lock_namespace};
    for (uint32_t i = 0; i < used; ++i) {
        KernelLockRecord *record = &locks->records[i];
        if (record->kind == KERNEL_LOCK_POSIX && record->owner == (uint64_t)table_owner && same_file(record, &closed))
            continue;
        locks->records[keep++] = *record;
    }
    atomic_store(&locks->used, keep);
    kernel_ptable_unlock_word(&locks->lock);
    if (keep != used) kernel_wake_notify(instance->wake, &locks->changed, GUEST_EVENT_IN);
}

void kernel_instance_file_locks_reap(Instance *instance, int32_t pid) {
    KernelInstanceLocks *locks = instance ? instance->file_locks : NULL;
    if (!locks || (!atomic_load_explicit(&locks->used, memory_order_acquire) &&
                   !__atomic_load_n(&locks->waiters_used, __ATOMIC_ACQUIRE)))
        return;
    kernel_ptable_lock_word(instance->processes, &locks->lock);
    if (pid)
        for (unsigned i = 0; i < locks->waiters_used; ++i)
            if (locks->posix_waiters[i].pid == pid) locks->posix_waiters[i].pid = 0;
    uint32_t used = atomic_load(&locks->used);
    uint32_t keep = 0;
    for (uint32_t i = 0; i < used; ++i) {
        KernelLockRecord *record = &locks->records[i];
        if (record->kind == KERNEL_LOCK_POSIX) {
            if (pid && record->owner == (uint64_t)pid) continue;
        } else if (!pid) {
            KernelObjectId id = {(uint32_t)record->owner, (uint32_t)(record->owner >> 32)};
            int live = record->lock_namespace == KERNEL_LOCK_NAMESPACE_UNIX
                ? kernel_unix_description_live(instance->unix_sockets, id) : kernel_object_live(instance->objects, id);
            if (!live) continue;
        }
        locks->records[keep++] = *record;
    }
    atomic_store(&locks->used, keep);
    kernel_ptable_unlock_word(&locks->lock);
    if (keep != used) kernel_wake_notify(instance->wake, &locks->changed, GUEST_EVENT_IN);
}

void kernel_file_locks_close_fd(GuestFdTable *table, const GuestFdResource *resource) {
    KernelProcess *process = kernel_current ? kernel_current->process : NULL;
    const KernelFileOps *ops = resource->ops;
    if (!process || !ops || (!ops->lock && !ops->lock_description)) return;
    int32_t owner = guest_fd_lock_owner(table, process->pid);
    if (table->posix_lock_pid != owner) return;
    int flags = guest_resource_open_flags(resource);
    if (flags >= 0 && (flags & KOPEN_PATH)) return;
    Instance *instance = process->instance;
    if (!instance || !ops->lock_description) {
        // Closing a guest FD can leave its backing host FD open through an alias or in-flight I/O.
        // A process unlock covers the inode and leaves the open description's own locks alone.
        if (ops->lock) {
            LinuxFlock unlock = {.type = LINUX_F_UNLCK};
            ops->lock(resource->metadata, LINUX_F_SETLK, &unlock);
        }
        return;
    }
    if (!atomic_load(&instance->file_locks->used) || !ops->stat ||
        ops->lock_description(resource->metadata, NULL) <= 0) return;
    KernelStat stat;
    if (!ops->stat(resource->metadata, &stat))
        kernel_instance_file_locks_close(instance, (KernelFileId){stat.dev, stat.ino}, ops->lock_namespace, owner);
}

size_t kernel_instance_file_locks_held(Instance *instance, KernelFileId file, KernelLockNamespace lock_namespace,
                                       uint64_t description, int32_t posix_owner, KernelHeldLock *held,
                                       size_t capacity) {
    KernelInstanceLocks *locks = instance ? instance->file_locks : NULL;
    if (!locks || !atomic_load(&locks->used)) return 0;
    const KernelLockRecord on = {.file = file, .lock_namespace = (uint16_t)lock_namespace};
    size_t count = 0;
    kernel_ptable_lock_word(instance->processes, &locks->lock);
    uint32_t used = atomic_load(&locks->used);
    for (uint32_t i = 0; i < used; ++i) {
        const KernelLockRecord *record = &locks->records[i];
        int mine = record->kind == KERNEL_LOCK_POSIX ? posix_owner && record->owner == (uint64_t)posix_owner
                                                     : record->owner == description;
        if (mine && same_file(record, &on)) count = add_held(held, capacity, count, record);
    }
    kernel_ptable_unlock_word(&locks->lock);
    return count;
}

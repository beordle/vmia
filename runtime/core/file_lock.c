// Advisory file locks that core/ keeps (file_lock.h).

#include "file_lock.h"
#include "errno_map.h"
#include "fd_events.h"

#include <stdatomic.h>
#include <stdlib.h>

typedef struct FileLock {
    struct FileLock *next;
    KernelFileId file;
    const void *owner;
    int is_flock;
    int write;
    int64_t start, end;
} FileLock;

// All of the process's locks, under one mutex (a level 5 object lock, waiter.h); waiters for a
// lock sleep on `waiters`, which every release notifies with the mutex held.
static struct {
    _Atomic int state; // 0 before initialization, 1 during, 2 after
    _Atomic size_t count;
    KernelMutex lock;
    KernelWaiterQueue waiters;
    FileLock *head;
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

static int same_file(KernelFileId a, KernelFileId b) { return a.dev == b.dev && a.ino == b.ino; }

static const FileLock *find_conflict(KernelFileId file, const void *owner, int is_flock, int write, int64_t start,
                                     int64_t end) {
    for (const FileLock *lock = table.head; lock; lock = lock->next) {
        if (lock->is_flock != is_flock || lock->owner == owner || !same_file(lock->file, file)) continue;
        if (lock->start < end && start < lock->end && (lock->write || write)) return lock;
    }
    return NULL;
}

static FileLock *new_lock(KernelFileId file, const void *owner, int is_flock, int write, int64_t start, int64_t end) {
    FileLock *lock = malloc(sizeof(*lock));
    if (!lock) return NULL;
    *lock = (FileLock){.file = file, .owner = owner, .is_flock = is_flock, .write = write, .start = start, .end = end};
    return lock;
}

// Takes [start, end) out of the owner's locks on `file`, splitting one that reaches past both
// ends, and wakes the waiters when anything was taken. Returns whether anything was, or
// -LINUX_ENOMEM (nothing changed).
static int carve(KernelFileId file, const void *owner, int is_flock, int64_t start, int64_t end) {
    // A lock split in two needs a new entry: allocate it first so that failing changes nothing.
    FileLock *spare = NULL;
    for (FileLock *lock = table.head; lock; lock = lock->next) {
        if (lock->owner == owner && lock->is_flock == is_flock && same_file(lock->file, file) &&
            lock->start < start && end < lock->end) {
            if (!(spare = new_lock(file, owner, is_flock, lock->write, end, lock->end))) return -LINUX_ENOMEM;
            break;
        }
    }
    int changed = 0;
    for (FileLock **link = &table.head; *link;) {
        FileLock *lock = *link;
        if (lock->owner != owner || lock->is_flock != is_flock || !same_file(lock->file, file) ||
            lock->end <= start || end <= lock->start) {
            link = &lock->next;
            continue;
        }
        changed = 1;
        if (lock->start < start && end < lock->end) {
            lock->end = start;
            spare->next = lock->next;
            lock->next = spare;
            atomic_fetch_add(&table.count, 1);
            link = &spare->next;
        } else if (lock->start < start) {
            lock->end = start;
            link = &lock->next;
        } else if (end < lock->end) {
            lock->start = end;
            link = &lock->next;
        } else {
            *link = lock->next;
            free(lock);
            atomic_fetch_sub(&table.count, 1);
        }
    }
    if (changed) kernel_wq_notify(&table.waiters, GUEST_EVENT_IN);
    return changed;
}

int kernel_file_lock(KernelFileId file, const void *owner, int is_flock, KernelLockMode mode, int *type,
                     int64_t *start, int64_t *end, const KernelBlockHooks *block) {
    ensure_initialized();
    int write = *type == LINUX_F_WRLCK;
    KernelThreadBlocker blocker;
    int waiting = 0;
    int result = 0;
    kernel_mutex_lock(&table.lock);
    if (owner && is_flock && mode != KERNEL_LOCK_TEST) {
        // flock replaces the owner's lock: the old one goes first, even when the new one waits.
        carve(file, owner, 1, *start, *end);
    }
    for (;;) {
        const FileLock *conflict =
            *type == LINUX_F_UNLCK ? NULL : find_conflict(file, owner, is_flock, write, *start, *end);
        if (mode == KERNEL_LOCK_TEST) {
            if (conflict) {
                *type = conflict->write ? LINUX_F_WRLCK : LINUX_F_RDLCK;
                *start = conflict->start;
                *end = conflict->end;
            } else {
                *type = LINUX_F_UNLCK;
            }
            break;
        }
        if (!conflict) {
            // The process's POSIX locks are not recorded (file_lock.h).
            if (!owner || (is_flock && *type == LINUX_F_UNLCK)) break;
            FileLock *added = NULL;
            if (*type != LINUX_F_UNLCK && !(added = new_lock(file, owner, is_flock, write, *start, *end))) {
                result = -LINUX_ENOMEM;
                break;
            }
            int carved = is_flock ? 0 : carve(file, owner, is_flock, *start, *end);
            if (carved < 0) {
                free(added);
                result = carved;
                break;
            }
            if (added) {
                added->next = table.head;
                table.head = added;
                atomic_fetch_add(&table.count, 1);
            }
            break;
        }
        if (mode == KERNEL_LOCK_TRY) {
            result = -LINUX_EAGAIN;
            break;
        }
        // Wait for a release, subscribed before the table is let go so that none is missed.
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
    int released = 0;
    kernel_mutex_lock(&table.lock);
    for (FileLock **link = &table.head; *link;) {
        FileLock *lock = *link;
        if (lock->owner != owner) {
            link = &lock->next;
            continue;
        }
        *link = lock->next;
        free(lock);
        atomic_fetch_sub(&table.count, 1);
        released = 1;
    }
    if (released) kernel_wq_notify(&table.waiters, GUEST_EVENT_IN);
    kernel_mutex_unlock(&table.lock);
}

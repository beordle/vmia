#include "core/event/kernel_lock.h"

#include <stdio.h>
#include <stdlib.h>

#include "core/instance/instance.h"
#include "core/task/exec_hooks.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

void kernel_locks_init(KernelLocks *locks, KernelLocksMode mode) {
    locks->mode = mode;
    kernel_rwlock_init(&locks->mm);
    kernel_rwlock_init(&locks->files);
    kernel_mutex_init(&locks->signals);
}

// The locks `cls` stands for in `mode`, as KERNEL_HELD_* bits.
static unsigned class_locks(KernelLocksMode mode, KernelLockClass cls) {
    switch (mode) {
    case KERNEL_LOCKS_FINE:
        switch (cls) {
        case KSYS_LOCK_NONE: return 0;
        case KSYS_LOCK_MM_READ: return KERNEL_HELD_MM_READ;
        // What changes the address space holds `files` too, so that `files` held either way keeps
        // the address space as it is: the classes that need both take that one lock only.
        case KSYS_LOCK_MM_WRITE: return KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES;
        case KSYS_LOCK_PATH: case KSYS_LOCK_FILE: return KERNEL_HELD_FILES_READ;
        case KSYS_LOCK_FD: return KERNEL_HELD_FILES;
        case KSYS_LOCK_SIGNAL: return KERNEL_HELD_MM_READ | KERNEL_HELD_SIGNALS;
        case KSYS_LOCK_ALL: return KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES | KERNEL_HELD_SIGNALS;
        }
        return 0;
    case KERNEL_LOCKS_HOST: return 0;
    }
    return 0;
}

// The position of each lock in the hierarchy; the read and write sides of a lock share one.
static unsigned rank(unsigned held) {
    if (held & KERNEL_HELD_SIGNALS) return 4;
    if (held & (KERNEL_HELD_FILES | KERNEL_HELD_FILES_READ)) return 3;
    if (held & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE)) return 2;
    if (held & KERNEL_HELD_HOST) return 1;
    return 0;
}

static unsigned lowest_rank(unsigned locks) {
    if (locks & KERNEL_HELD_HOST) return 1;
    if (locks & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE)) return 2;
    if (locks & (KERNEL_HELD_FILES | KERNEL_HELD_FILES_READ)) return 3;
    if (locks & KERNEL_HELD_SIGNALS) return 4;
    return 0;
}

static _Noreturn void lock_bug(const char *what, unsigned held, unsigned wanted) {
    fprintf(stderr, "vmia: kernel lock bug: %s (held %#x, wanted %#x)\n", what, held, wanted);
    abort();
}

// Takes `locks`, in the order of the hierarchy.
static void take(KernelLocks *locks, unsigned set) {
    if ((set & KERNEL_HELD_HOST) && locks->host->lock_after_sleep) locks->host->lock_after_sleep(locks->host->ctx);
    if (set & KERNEL_HELD_MM_READ) kernel_rwlock_read_lock(&locks->mm);
    if (set & KERNEL_HELD_MM_WRITE) kernel_rwlock_write_lock(&locks->mm);
    if (set & KERNEL_HELD_FILES_READ) kernel_rwlock_read_lock(&locks->files);
    if (set & KERNEL_HELD_FILES) kernel_rwlock_write_lock(&locks->files);
    if (set & KERNEL_HELD_SIGNALS) kernel_mutex_lock(&locks->signals);
}

// Lets go of `set`, in reverse order.
static void drop(KernelLocks *locks, unsigned set) {
    if (set & KERNEL_HELD_SIGNALS) kernel_mutex_unlock(&locks->signals);
    if (set & KERNEL_HELD_FILES) kernel_rwlock_write_unlock(&locks->files);
    if (set & KERNEL_HELD_FILES_READ) kernel_rwlock_read_unlock(&locks->files);
    if (set & KERNEL_HELD_MM_WRITE) kernel_rwlock_write_unlock(&locks->mm);
    if (set & KERNEL_HELD_MM_READ) kernel_rwlock_read_unlock(&locks->mm);
    if ((set & KERNEL_HELD_HOST) && locks->host->unlock_before_sleep) locks->host->unlock_before_sleep(locks->host->ctx);
}

// The locks a task's system calls take: its process's, or for a vfork child its parent's, whose
// memory it runs in (KernelProcess.shared_locks).
static KernelLocks *locks_of(const KernelTask *task) {
    KernelProcess *process = task->process;
    return process->shared_locks ? process->shared_locks : &process->locks;
}

void kernel_lock_acquire(KernelTask *task, KernelLockClass cls) {
    KernelLocks *locks = locks_of(task);
    unsigned held = task->locks_held;
    if (task->block_depth) lock_bug("acquire while blocked", held, cls);
    unsigned wanted = class_locks(locks->mode, cls);
    // The write side of a lock covers what its read side would; `files` either way covers the
    // read side of `mm` (class_locks).
    if (held & (KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES | KERNEL_HELD_FILES_READ)) wanted &= ~KERNEL_HELD_MM_READ;
    if (held & KERNEL_HELD_FILES) wanted &= ~KERNEL_HELD_FILES_READ;
    unsigned missing = wanted & ~held;
    if (!missing) return;
    if ((missing & KERNEL_HELD_MM_WRITE) && (held & KERNEL_HELD_MM_READ))
        lock_bug("read lock of mm cannot become a write lock", held, wanted);
    if ((missing & KERNEL_HELD_FILES) && (held & KERNEL_HELD_FILES_READ))
        lock_bug("read lock of files cannot become a write lock", held, wanted);
    if (rank(held) >= lowest_rank(missing)) lock_bug("lock order", held, wanted);
    take(locks, missing);
    task->locks_held = held | missing;
}

unsigned kernel_lock_widen(KernelTask *task, KernelLockClass cls) {
    KernelLocks *locks = locks_of(task);
    unsigned held = task->locks_held;
    if (task->block_depth) lock_bug("widen while blocked", held, cls);
    if (!(class_locks(locks->mode, cls) & ~held)) return held;
    task->locks_held = 0;
    drop(locks, held);
    kernel_lock_acquire(task, cls);
    return held;
}

void kernel_lock_narrow(KernelTask *task, unsigned held) {
    KernelLocks *locks = locks_of(task);
    if (task->block_depth) lock_bug("narrow while blocked", task->locks_held, held);
    if (task->locks_held == held) return;
    drop(locks, task->locks_held);
    take(locks, held);
    task->locks_held = held;
}

int kernel_lock_files_shared(const KernelTask *task) {
    return task && (task->locks_held & KERNEL_HELD_FILES_READ) && !(task->locks_held & KERNEL_HELD_FILES);
}

void kernel_lock_host(KernelTask *task) {
    KernelLocks *locks = locks_of(task);
    if (locks->mode != KERNEL_LOCKS_HOST || !locks->host || task->locks_held) return;
    if (task->block_depth) lock_bug("acquire while blocked", task->locks_held, KERNEL_HELD_HOST);
    take(locks, KERNEL_HELD_HOST);
    task->locks_held = KERNEL_HELD_HOST;
}

void kernel_locks_after_fork(KernelTask *task) {
    KernelLocks *locks = locks_of(task);
    if (task->block_depth) lock_bug("fork while blocked", task->locks_held, 0);
    kernel_locks_init(locks, locks->mode);
    take(locks, task->locks_held);
}

void kernel_lock_release(KernelTask *task) {
    kernel_lock_drop(kernel_lock_take_off(task));
}

KernelLockHold kernel_lock_take_off(KernelTask *task) {
    if (task->block_depth) lock_bug("release while blocked", task->locks_held, 0);
    KernelLockHold hold = {locks_of(task), task->locks_held};
    task->locks_held = 0;
    return hold;
}

void kernel_lock_drop(KernelLockHold hold) {
    drop(hold.locks, hold.held);
}

// The engine hears of the sleep while the task still holds its locks (ExecHooks.host_block), and
// of its end once it holds them again.
void kernel_block_begin(KernelTask *task) {
    if (!task || task->block_depth++) return;
    kernel_task_sleeping(task, 1);
    // A context switch, for perf's software counters (core/perf/perf.h).
    kernel_perf_block(kernel_process_perf(task->process), task);
    unsigned held = task->locks_held;
    task->locks_slept = held;
    if (!held) return;
    exec_host_block(task->process->memory);
    task->locks_held = 0;
    drop(locks_of(task), held);
}

void kernel_block_end(KernelTask *task) {
    if (!task || !task->block_depth || --task->block_depth) return;
    kernel_task_sleeping(task, 0);
    unsigned slept = task->locks_slept;
    task->locks_slept = 0;
    if (!slept) return;
    take(locks_of(task), slept);
    task->locks_held = slept;
    exec_host_unblock(task->process->memory);
}

int kernel_block_call_begin(KernelTask *task) {
    kernel_block_begin(task);
    if (!task || task->block_depth != 1) return 0;
    KernelLocks *locks = locks_of(task);
    if (locks->mode != KERNEL_LOCKS_HOST || !locks->host || !locks->host->unlock_before_sleep ||
        (task->locks_slept & KERNEL_HELD_HOST))
        return 0;
    exec_host_block(task->process->memory);
    locks->host->unlock_before_sleep(locks->host->ctx);
    return 1;
}

void kernel_block_call_end(KernelTask *task, int host_released) {
    if (host_released) {
        KernelLocks *locks = locks_of(task);
        if (locks->host->lock_after_sleep) locks->host->lock_after_sleep(locks->host->ctx);
        exec_host_unblock(task->process->memory);
    }
    kernel_block_end(task);
}

void kernel_block_begin_current(void) { kernel_block_begin(kernel_current); }
void kernel_block_end_current(void) { kernel_block_end(kernel_current); }

static void block_hook_begin(void *context) {
    (void)context;
    kernel_block_begin(kernel_current);
}

static void block_hook_end(void *context) {
    (void)context;
    kernel_block_end(kernel_current);
}

const KernelBlockHooks kernel_block_hooks = {
    .unlock_before_sleep = block_hook_begin,
    .lock_after_sleep = block_hook_end,
};

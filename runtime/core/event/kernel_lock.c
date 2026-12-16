#include "core/event/kernel_lock.h"

#include <stdio.h>
#include <stdlib.h>

#include "core/instance/instance.h"
#include "core/task/exec_hooks.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"
#include "core/instance/record_mm.h"

static KernelLocks *locks_of(const KernelTask *task);
static _Thread_local int mm_external_held;

void kernel_mm_external_held(int delta) { mm_external_held += delta; }

static int mm_read_guard_enter(const GuestMemory *memory) {
    if (mm_external_held > 0) return 0;
    KernelTask *task = kernel_current;
    if (!task || !task->process || task->process->memory != memory) return 0;
    if (task->locks_held & KERNEL_HELD_MEMORY) return 0;
    if (task->block_depth) return 0;
    kernel_rwlock_read_lock(&locks_of(task)->mm);
    return 1;
}

static void mm_read_guard_leave(int token) {
    if (!token) return;
    KernelTask *task = kernel_current;
    kernel_rwlock_read_unlock(&locks_of(task)->mm);
}

void kernel_locks_init(KernelLocks *locks) {
    kernel_rwlock_init(&locks->mm);
    kernel_rwlock_init(&locks->files);
    kernel_mutex_init(&locks->signals);
    guest_memory_set_read_guard(mm_read_guard_enter, mm_read_guard_leave);
}

// The locks `cls` stands for, as KERNEL_HELD_* bits.
static unsigned class_locks(KernelLockClass cls) {
    switch (cls) {
    case KSYS_LOCK_NONE: return 0;
    case KSYS_LOCK_MM_READ: return KERNEL_HELD_MM_READ;
    case KSYS_LOCK_MM_WRITE: return KERNEL_HELD_MM_WRITE;
    case KSYS_LOCK_MM_FILE: return KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES_READ;
    case KSYS_LOCK_PATH: case KSYS_LOCK_FILE: return KERNEL_HELD_MM_READ | KERNEL_HELD_FILES_READ;
    case KSYS_LOCK_FD: return KERNEL_HELD_MM_READ | KERNEL_HELD_FILES;
    case KSYS_LOCK_SIGNAL: return KERNEL_HELD_MM_READ | KERNEL_HELD_SIGNALS;
    case KSYS_LOCK_ALL: return KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES | KERNEL_HELD_SIGNALS;
    }
    return 0;
}

// The position of each lock in the hierarchy; the read and write sides of a lock share one.
static unsigned rank(unsigned held) {
    if (held & KERNEL_HELD_SIGNALS) return 4;
    if (held & (KERNEL_HELD_FILES | KERNEL_HELD_FILES_READ)) return 3;
    if (held & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE)) return 2;
    return 0;
}

static unsigned lowest_rank(unsigned locks) {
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
    if (set & (KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE)) {
        int64_t (*clock_ns)(void) = mm_metrics ? mm_metrics->clock_ns : NULL;
        int64_t begin = clock_ns ? clock_ns() : 0;
        if (set & KERNEL_HELD_MM_READ) kernel_rwlock_read_lock(&locks->mm);
        if (set & KERNEL_HELD_MM_WRITE) kernel_rwlock_write_lock(&locks->mm);
        if (clock_ns) mm_measure(set & KERNEL_HELD_MM_WRITE ? MM_WRITE_LOCK : MM_READ_LOCK,
                                 0, clock_ns() - begin, 0);
    }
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
}

// The locks a task's system calls take: its process's, or for a vfork child its parent's, whose
// memory it runs in (KernelProcess.shared_locks).
static KernelLocks *locks_of(const KernelTask *task) {
    KernelProcess *process = task->process;
    return process->shared_locks ? process->shared_locks : &process->locks;
}

int kernel_lock_try_mm_read(KernelTask *task) {
    if (task->locks_held || task->block_depth || !kernel_rwlock_try_read_lock(&locks_of(task)->mm)) return 0;
    task->locks_held = KERNEL_HELD_MM_READ;
    return 1;
}

void kernel_lock_acquire(KernelTask *task, KernelLockClass cls) {
    KernelLocks *locks = locks_of(task);
    unsigned held = task->locks_held;
    if (task->block_depth) lock_bug("acquire while blocked", held, cls);
    unsigned wanted = class_locks(cls);
    // The write side of a lock covers what its read side would.
    if (held & KERNEL_HELD_MM_WRITE) wanted &= ~KERNEL_HELD_MM_READ;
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
    if (!(class_locks(cls) & ~held)) return held;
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

void kernel_locks_after_fork(KernelTask *task) {
    mm_external_held = 0;
    KernelLocks *locks = locks_of(task);
    if (task->block_depth) lock_bug("fork while blocked", task->locks_held, 0);
    kernel_locks_init(locks);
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
    if (task->record.log) record_step(task, REC_BLOCK, 0);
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
    if (task->record.log) record_step(task, REC_UNBLOCK, 0);
    kernel_task_sleeping(task, 0);
    unsigned slept = task->locks_slept;
    task->locks_slept = 0;
    if (!slept) return;
    take(locks_of(task), slept);
    task->locks_held = slept;
    exec_host_unblock(task->process->memory);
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

// What a thread's system calls have to do (core/task/observe.h, refactor/33-task-observe.md).

#include "core/task/observe.h"

#include "core/fd/files.h"
#include "core/guest.h"
#include "core/instance/instance.h"
#include "core/perf/perf.h"
#include "core/task/ptrace.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"

void kernel_observe_bind(KernelTask *task) {
    KernelProcessTable *table = task->process ? kernel_process_table(task->process) : NULL;
    _Atomic uint32_t *word = table && task->tid > 0 ? kernel_ptable_work(table, task->tid) : NULL;
    task->work = word ? word : &task->own_work;
    if (task->process && task->process->instance && task->process->instance->record) {
        KernelPidRecord *record = word ? (KernelPidRecord *)((char *)word - offsetof(KernelPidRecord, work)) : NULL;
        record_bind(task, record ? record->identity : 0);
    }
    atomic_fetch_or_explicit(task->work, KERNEL_WORK_REFRESH, memory_order_release);
    // Its signals and its own state are looked at too: a restored, execve'd or new thread may have
    // signals pending, a vfork child's thread a parent to come back to.
    kernel_observe_exit(task, KERNEL_EXIT_SIGNAL | KERNEL_EXIT_STATE);
}

void kernel_observe_unbind(KernelTask *task) { task->work = &task->own_work; }

void kernel_observe_mark(KernelTask *task) {
    if (task->work) atomic_fetch_or_explicit(task->work, KERNEL_WORK_REFRESH, memory_order_release);
}

void kernel_observe_mark_process(KernelProcess *process) {
    KernelProcessTable *table = kernel_process_table(process);
    if (table && process->pid > 0) kernel_ptable_observe(table, process->pid);
    // Threads without a record of their own (no table) have their own words.
    for (KernelTask *task = process->tasks; task; task = task->next_task)
        if (task->work == &task->own_work) kernel_observe_mark(task);
}

uint32_t kernel_observe_refresh(KernelTask *task) {
    // Cleared before what decides the rest is read: a mark that comes meanwhile stays, and the next
    // call looks again.
    atomic_fetch_and_explicit(task->work, ~(uint32_t)KERNEL_WORK_REFRESH, memory_order_acq_rel);
    uint32_t work = 0;
    if (atomic_load_explicit(&task->seccomp, memory_order_acquire)) work |= KERNEL_WORK_SECCOMP;
    if (linux_trace_mask() || task->record.log || linux_syscall_stats_period()) work |= KERNEL_WORK_TRACE;
    if (kernel_perf_observes(task)) work |= KERNEL_WORK_PERF;
    if (kernel_ptrace_traced(task)) work |= KERNEL_WORK_PTRACE;
    if (task->sud_on) work |= KERNEL_WORK_SYSCALL_USER_DISPATCH;
    // RLIMIT_NOFILE, when another process changed it (prlimit): its descriptors take the soft limit
    // its record has before this call gives one. The first thread to look takes it for the table its
    // threads share; one that unshared its descriptors (unshare(CLONE_FILES)) may miss it.
    KernelFiles *files = task->process ? kernel_task_files(task) : NULL;
    if (files && files->table) kernel_process_take_nofile(task->process, files->table);
    const uint32_t mine = KERNEL_WORK_SECCOMP | KERNEL_WORK_PERF | KERNEL_WORK_TRACE | KERNEL_WORK_PTRACE |
                          KERNEL_WORK_SYSCALL_USER_DISPATCH;
    uint32_t old = atomic_load_explicit(task->work, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(task->work, &old, (old & ~mine) | work, memory_order_acq_rel,
                                                  memory_order_relaxed)) {}
    return (old & ~mine) | work;
}

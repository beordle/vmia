#ifndef ELF_RUNTIME_CORE_TASK_OBSERVE_H
#define ELF_RUNTIME_CORE_TASK_OBSERVE_H

// What a thread's system calls have to do besides running (refactor/33-task-observe.md), as Linux's
// generic entry keeps it in a task's syscall_work: one word the thread reads before each call, 0
// for nothing, so that a call nobody watches pays one load. The word is in the thread's process
// table record (KernelPidRecord.work), in memory every host process of the instance maps, so an
// observer in another process (a perf event that counts the thread; later, a tracer) reaches it at
// once, as Linux's sets the flag of the task it attaches to.
//
// Only the thread sets and clears the bits that say what to do. Anyone else adds
// KERNEL_WORK_REFRESH (kernel_ptable_observe, kernel_observe_mark), and the thread, at its next
// call, works the word out again from what it has (kernel_observe_refresh): its seccomp filter,
// --trace, the perf events that count it.

#include "core/instance/process_table.h"
#include "core/task/task.h"

#include <stdatomic.h>

enum {
    KERNEL_WORK_REFRESH = KERNEL_PID_WORK_NEW, // look again at everything below
    KERNEL_WORK_SECCOMP = 1u << 1,             // a seccomp filter sees each call (kernel_seccomp_check)
    KERNEL_WORK_PERF = 1u << 2,                // perf events count the thread, or its process maps rings
    KERNEL_WORK_TRACE = 1u << 3,               // --trace prints each call (linux_trace_syscall)
};

static inline uint32_t kernel_observe_work(const KernelTask *task) {
    return atomic_load_explicit(task->work, memory_order_relaxed);
}

// Binds the thread to the word of its record (of its tid as it is now), or to its own when it has
// none (no process table), and has it look again: what a thread does whenever its tid changes or it
// joins a process (kernel_task_set_tid, kernel_task_link).
void kernel_observe_bind(KernelTask *task);
// Something of the thread's own process changed what its calls have to do: it looks again.
void kernel_observe_mark(KernelTask *task);
// Each thread of the process looks again (its own threads and those of the vfork children it runs).
void kernel_observe_mark_process(KernelProcess *process);
// Works the thread's word out again, clearing KERNEL_WORK_REFRESH: returns what its call has to do.
uint32_t kernel_observe_refresh(KernelTask *task);

#endif

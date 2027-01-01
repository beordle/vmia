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
// --trace, the perf events that count it, its tracer. A sender of a signal adds KERNEL_WORK_QUEUED,
// which the thread clears as its call ends.

#include "core/instance/process_table.h"
#include "core/task/task.h"

#include <stdatomic.h>

enum {
    KERNEL_WORK_REFRESH = KERNEL_PID_WORK_NEW, // look again at everything below
    KERNEL_WORK_SECCOMP = 1u << 1,             // a seccomp filter sees each call (kernel_seccomp_check)
    KERNEL_WORK_PERF = 1u << 2,                // perf events count the thread, or its process maps rings
    KERNEL_WORK_TRACE = 1u << 3,               // --trace prints each call (linux_trace_syscall), syscall-stats counts it
    KERNEL_WORK_PTRACE = 1u << 4,              // a tracer traces the thread (kernel_ptrace_syscall_enter)
    KERNEL_WORK_SYSCALL_USER_DISPATCH = 1u << 5, // Syscall User Dispatch is on (kernel_syscall_user_dispatch_check)
    // Signals wait in the process table for the thread's process (kernel_ptable_queue_signal): the
    // thread takes them as its call ends (kernel_syscall_exit), so that what the sender did after
    // sending does not reach it first. Added by any sender, like KERNEL_WORK_REFRESH; cleared by the
    // thread. Nothing to do on the way in.
    KERNEL_WORK_QUEUED = KERNEL_PID_WORK_QUEUED,
};

// The way out (KernelTask.exit_work), as Linux's TIF_SIGPENDING and TIF_NOTIFY_RESUME: what a
// system call has to do besides returning its value. 0: it returns at once (kernel_syscall_exit),
// and nothing parks it (kernel_signal_park). The word is the thread's own, in its KernelTask: every
// writer runs in its host process (a signal's poster, a signal handler, the thread itself). Writers
// add bits; the thread takes them all as its return begins (kernel_syscall_exit), before it looks
// at what they stand for, so that one added meanwhile is seen at the next return.
enum {
    // Signals may want the thread: one it can take, one to pass on, a stop or freeze to park for.
    // Added wherever a thread is interrupted for its signals (core/task/sys_signal.c, interrupt) and
    // where it unblocks some (kernel_signal_swap_mask).
    KERNEL_EXIT_SIGNAL = 1u << 0,
    // The thread's own state: a mask to give back (sigsuspend, ppoll), a seccomp trap to raise, an
    // interrupted call not to start again, or a vfork child that it runs.
    KERNEL_EXIT_STATE = 1u << 1,
};

static inline void kernel_observe_exit(KernelTask *task, uint32_t bits) {
    atomic_fetch_or_explicit(&task->exit_work, bits, memory_order_release);
}

static inline uint32_t kernel_observe_work(const KernelTask *task) {
    return task && task->work ? atomic_load_explicit(task->work, memory_order_relaxed) : 0;
}

// Binds the thread to the word of its record (of its tid as it is now), or to its own when it has
// none (no process table), and has it look again: what a thread does whenever its tid changes or it
// joins a process (kernel_task_set_tid, kernel_task_link).
void kernel_observe_bind(KernelTask *task);
// The thread's record is about to go, and its slot to the next thread of any process: what is left of
// this one marks its own word.
void kernel_observe_unbind(KernelTask *task);
// Something of the thread's own process changed what its calls have to do: it looks again.
void kernel_observe_mark(KernelTask *task);
// Each thread of the process looks again (its own threads and those of the vfork children it runs).
void kernel_observe_mark_process(KernelProcess *process);
// Works the thread's word out again, clearing KERNEL_WORK_REFRESH: returns what its call has to do.
uint32_t kernel_observe_refresh(KernelTask *task);

#endif

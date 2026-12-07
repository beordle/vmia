#include "core/no_vector.h" // first: this file is in the no-vector zone

#include "core/syscall_fast.h"

#include "core/instance/instance.h"
#include "core/perf/perf.h"
#include "core/task/task.h"

#include <stdatomic.h>

// Whether the call's way in has nothing to do: no seccomp filter (kernel_seccomp_check), no perf
// event counting tasks (core/perf/perf.h), no ELFRUN_TRACE (linux_trace_syscall).
static int unwatched(const KernelTask *task) {
    return !atomic_load_explicit(&task->seccomp, memory_order_relaxed) &&
           !kernel_perf_tasks(kernel_process_perf(task->process)) &&
           atomic_load_explicit(&linux_trace_silent, memory_order_relaxed);
}

// Whether the call's end has nothing to do. kernel_syscall_exit: a seccomp trap to raise, the flag
// of a restart to clear, a signal to deliver (one the thread does not block, or a freeze or stop,
// which counts as one: kernel_signal_deliverable), a mask to restore, a process-directed signal to
// pass on; kernel_signal_park: a continue to report, a freeze or stop to park for. And the
// worker's: an execve that ends the thread, a vfork child, a debugger's stop.
static int quiet(const KernelTask *task) {
    const KernelProcess *process = task->process;
    if (task->exiting || task->has_saved_mask || task->syscall_no_restart || task->seccomp_trap.ssi_signo ||
        atomic_load_explicit(&task->debug_stop_requested, memory_order_relaxed))
        return 0;
    if (process->vfork || atomic_load_explicit(&process->forward_signals, memory_order_relaxed) ||
        atomic_load_explicit(&process->freezing, memory_order_relaxed) ||
        atomic_load_explicit(&process->job_stop, memory_order_relaxed) ||
        atomic_load_explicit(&process->job_continued, memory_order_relaxed))
        return 0;
    uint64_t pending = kernel_signal_queue_pending(&task->pending) | kernel_signal_queue_pending(&process->shared_pending);
    return !(pending & ~task->signal_mask);
}

// The instance's process table, which has the IDs the guest sees, when the guest sees them as
// they are: core/ keeps them (kernel_process_table) and no PID namespace maps them
// (kernel_ptable_pid_visible). NULL otherwise.
static const KernelProcessTable *plain_ids(const KernelProcess *process) {
    if (!process->instance) return NULL;
    const KernelProcessTable *table = process->instance->processes;
    if (!table || __atomic_load_n(&table->records->last_pid_namespace, __ATOMIC_ACQUIRE)) return NULL;
    return table;
}

int kernel_syscall_fast(KernelTask *task, GuestMachine machine, uint64_t number, int64_t *value) {
    enum { GETPID, GETTID, OTHER } call = OTHER;
    if (machine == GUEST_X86_64) call = number == 39 ? GETPID : number == 186 ? GETTID : OTHER;
    else if (machine == GUEST_AARCH64) call = number == 172 ? GETPID : number == 178 ? GETTID : OTHER;
    if (call == OTHER || !unwatched(task) || !quiet(task) || !plain_ids(task->process)) return 0;
    *value = call == GETPID ? task->process->pid : task->tid;
    return 1;
}

NO_VECTOR_END

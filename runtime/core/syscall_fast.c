#include "core/no_vector.h" // first: this file is in the no-vector zone

#include "core/syscall_fast.h"

#include "core/instance/instance.h"
#include "core/task/observe.h"
#include "core/task/task.h"

#include <stdatomic.h>

// Whether the call's way in has nothing to do: its thread's work word is 0 (core/task/observe.h).
static int unwatched(const KernelTask *task) { return !kernel_observe_work(task); }

// Whether the call's end has nothing to do: its thread's way out is clear (KernelTask.exit_work,
// core/task/observe.h), as kernel_syscall_exit's own quick return asks.
int kernel_syscall_quiet(const KernelTask *task) {
    return unwatched(task) &&
           !(atomic_load_explicit(&task->exit_work, memory_order_acquire) |
             atomic_load_explicit(&task->process->exit_work, memory_order_acquire));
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
    if (call == OTHER || !kernel_syscall_quiet(task) || !plain_ids(task->process)) return 0;
    *value = call == GETPID ? task->process->pid : task->tid;
    return 1;
}

NO_VECTOR_END

// A guest thread between its runs of guest code (core/task/guest_thread.h).

#include "core/task/guest_thread.h"

#include "abi/guest_abi.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "core/task/vfork.h"

int kernel_thread_ends_alone(const KernelThreadHost *host, const KernelProcess *process) {
    return kernel_inprocess_ends_alone(*host->inprocess, process);
}

// The host process ends of `signal`, as the guest process does: the table holds the kernel's verdict
// first (kernel_ptable_dying), so that the wait status is the signal's however the host lets the
// host process end.
static _Noreturn void host_process_dies(const KernelThreadHost *host, KernelTask *task, int signal) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table) kernel_ptable_dying(table, task->process->pid, signal);
    host->process_dies(task, signal);
}

_Noreturn void kernel_thread_die(const KernelThreadHost *host, KernelTask *task, int signal) {
    if (host->dying) host->dying(task->process, signal);
    if (!kernel_thread_ends_alone(host, task->process)) host_process_dies(host, task, signal);
    kernel_process_end_request(task->process, signal);
    kernel_process_end_apply(task->process);
    kernel_lock_release(task);
    host->thread_exit(task, 0);
}

// A signal's default action ended the vfork child the thread runs (kernel_vfork_killed), as the
// thread delivered it with the guest's registers at `regs`: the child ends of it, and the thread
// goes on as the parent, its clone returning, with its own signals delivered. Called with the
// delivery's locks held, which grow to all of them.
static void end_killed_vfork(const KernelThreadHost *host, KernelTask *task, GuestContext *regs) {
    int signal = kernel_vfork_killed(task->process);
    kernel_lock_release(task);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    task->regs = regs;
    int64_t result = host->vfork_end(task, signal);
    task->process->abi->syscall_return(regs, result);
    task->regs = regs;
    kernel_signal_deliver(task);
    kernel_signal_park(task, regs); // stopped for, as any of its signals
}

// A call ended the thread or the process (`result`.exited), and its locks are let go of: the host
// ends what it ended. Returns when it ended nothing.
static void end_exited(const KernelThreadHost *host, KernelTask *task, GuestSyscallResult result) {
    if (result.exited == GUEST_EXIT_PROCESS && kernel_thread_ends_alone(host, task->process)) {
        // exit_group of a guest process that ends alone: its other threads end as they reach the
        // kernel, and this one now.
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        kernel_process_end_request(task->process, (int32_t)(((uint32_t)result.value & 0xff) << 8));
        kernel_process_end_apply(task->process);
        kernel_lock_release(task);
        host->thread_exit(task, (int)result.value);
    }
    if (result.exited == GUEST_EXIT_PROCESS) host->process_exit(task, (int)result.value);
    if (result.exited == GUEST_EXIT_THREAD) host->thread_exit(task, (int)result.value);
}

void kernel_thread_syscall_end(const KernelThreadHost *host, KernelTask *task, const GuestSyscall *call,
                               GuestSyscallResult result) {
    // A vfork child's exit: it ends under every lock, and the thread is the parent's again, its
    // registers the call's.
    if (result.exited && kernel_vfork_active(task->process)) {
        kernel_lock_widen(task, KSYS_LOCK_ALL);
        task->regs = call->regs;
        result = (GuestSyscallResult){.value = host->vfork_end(task, (int32_t)(((uint32_t)result.value & 0xff) << 8))};
    }
    if (!result.exited) {
        task->regs = call->regs; // whoever answered the call: the dispatcher, or the engine itself
        // Still the call's thread, as Linux's until it returns to user mode: a stop its signals
        // begin shows the call in /proc/ID/syscall (kernel_task_sleeping).
        task->call = call;
        if (call->regs) task->call_pc = task->process->abi->program_counter(call->regs);
        if (kernel_syscall_exit(task, call->number, result.value)) {
            kernel_signal_park(task, call->regs); // a tracer's stop, a frozen process (kernel_signal_freeze)
            if (kernel_vfork_killed(task->process)) end_killed_vfork(host, task, call->regs);
        }
        task->call = NULL;
        task->call_pc = 0;
        task->regs = NULL;
        // A signal's default action ended this guest process alone (kernel_process_end_apply), or
        // another thread's execve ends the thread (kernel_exec_end_threads).
        if (task->exiting) result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
    }
    kernel_lock_release(task);
    end_exited(host, task, result);
}

void kernel_thread_syscall_end_bare(const KernelThreadHost *host, KernelTask *task, GuestSyscallResult result) {
    if (!result.exited && task->exiting) result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
    kernel_lock_release(task);
    end_exited(host, task, result);
}

void kernel_thread_safe_point(const KernelThreadHost *host, KernelTask *task, GuestContext *regs,
                              const KernelGuestFault *fault) {
    // A fault the guest cannot handle: the engine has no guest registers to give its handler. It
    // ends the process (alone, when it is not the host process's root), or a vfork child alone.
    int fatal = fault && !fault->precise;
    if (fatal && !kernel_vfork_active(task->process) && !kernel_thread_ends_alone(host, task->process))
        host_process_dies(host, task, fault->signal);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (task->exiting) { // another thread's execve ended it (kernel_exec_end_threads)
        kernel_lock_release(task);
        host->thread_exit(task, 0);
    }
    if (fatal && !kernel_vfork_active(task->process)) kernel_thread_die(host, task, fault->signal);
    task->regs = regs;
    if (fatal) kernel_vfork_kill(task->process, fault->signal);
    else if (fault) {
        task->fault_esr = fault->esr;
        kernel_signal_fault(task, fault->signal, fault->code, fault->address);
    } else kernel_signal_deliver(task);
    kernel_signal_park(task, regs); // a tracer's stop, a frozen process (kernel_signal_freeze)
    if (kernel_vfork_killed(task->process)) end_killed_vfork(host, task, regs);
    task->regs = NULL;
    if (task->exiting) { // a signal's default action ended its process alone (kernel_process_end_apply)
        kernel_lock_release(task);
        host->thread_exit(task, 0);
    }
    kernel_lock_release(task);
}

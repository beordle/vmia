#include "sys_signal.h"
#include "errno_map.h"
#include "../abi/guest_abi.h"

enum { SIG_BLOCK_, SIG_UNBLOCK_, SIG_SETMASK_ };
enum { SIGSEGV_ = 11, SIGCHLD_ = 17, SIGCONT_ = 18, SIGURG_ = 23, SIGWINCH_ = 28 };
enum { SS_AUTODISARM_ = (int32_t)(1u << 31) };

static uint64_t signal_bit(int signal) { return UINT64_C(1) << (signal - 1); }

// The signals whose default action is to do nothing.
static int ignored_by_default(int signal) {
    return signal == SIGCHLD_ || signal == SIGCONT_ || signal == SIGURG_ || signal == SIGWINCH_;
}

static HostSignalRoute route_of(const LinuxSigAction *action) {
    return action->handler == KERNEL_SIG_DFL ? HOST_SIGNAL_DEFAULT :
           action->handler == KERNEL_SIG_IGN ? HOST_SIGNAL_IGNORE : HOST_SIGNAL_CATCH;
}

static void route(KernelProcess *process, int signal) {
    const Host *host = process->host;
    if (host && host->proc && host->proc->route_signal)
        host->proc->route_signal(signal, route_of(kernel_signal_action(process, signal)));
}

void kernel_signal_route_all(KernelProcess *process) {
    for (int signal = 1; signal <= 64; ++signal)
        if (signal != KERNEL_SIGKILL && signal != KERNEL_SIGSTOP) route(process, signal);
}

int64_t kernel_sigaction(KernelTask *task, uint64_t signal, uint64_t act, uint64_t oldact, uint64_t sigsetsize) {
    const GuestMemory *memory = task->process->memory;
    if (sigsetsize != sizeof(uint64_t) || signal < 1 || signal > 64) return -LINUX_EINVAL;
    if (act && (signal == KERNEL_SIGKILL || signal == KERNEL_SIGSTOP)) return -LINUX_EINVAL;
    LinuxSigAction *action = kernel_signal_action(task->process, (int)signal), update;
    if (act && guest_copy_in(memory, act, &update, sizeof(update))) return -LINUX_EFAULT;
    if (oldact && guest_copy_out(memory, oldact, action, sizeof(*action))) return -LINUX_EFAULT;
    if (act) {
        update.mask &= ~KERNEL_SIGNAL_UNBLOCKABLE;
        *action = update;
        route(task->process, (int)signal);
    }
    return 0;
}

int64_t kernel_sigprocmask(KernelTask *task, uint64_t how, uint64_t set, uint64_t oldset, uint64_t sigsetsize) {
    const GuestMemory *memory = task->process->memory;
    if (sigsetsize != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t previous = task->signal_mask, change = 0;
    if (set) {
        if (how > SIG_SETMASK_) return -LINUX_EINVAL;
        if (guest_copy_in(memory, set, &change, sizeof(change))) return -LINUX_EFAULT;
    }
    if (oldset && guest_copy_out(memory, oldset, &previous, sizeof(previous))) return -LINUX_EFAULT;
    if (set)
        kernel_signal_swap_mask(task, how == SIG_BLOCK_ ? previous | change :
                                      how == SIG_UNBLOCK_ ? previous & ~change : change);
    return 0;
}

uint64_t kernel_signal_swap_mask(KernelTask *task, uint64_t mask) {
    uint64_t previous = task->signal_mask;
    task->signal_mask = mask & ~KERNEL_SIGNAL_UNBLOCKABLE;
    return previous;
}

void kernel_signal_on_exec(KernelTask *task) {
    KernelProcess *process = task->process;
    for (int signal = 1; signal <= 64; ++signal) {
        LinuxSigAction *action = kernel_signal_action(process, signal);
        if (action->handler == KERNEL_SIG_IGN) continue;
        int handled = action->handler != KERNEL_SIG_DFL;
        *action = (LinuxSigAction){0};
        if (handled) route(process, signal);
    }
    task->altstack = (LinuxStackT){0};
    task->has_saved_mask = 0;
}

void kernel_signal_on_fork(KernelTask *task) {
    kernel_signal_queue_clear(&task->pending);
    kernel_signal_queue_clear(&task->process->shared_pending);
}

// ---- Pending signals ----------------------------------------------------------------------------

void kernel_signal_post(KernelProcess *process, KernelTask *task, const LinuxSignalfdSiginfo *info) {
    if (info->ssi_signo < 1 || info->ssi_signo > 64) return;
    kernel_signal_queue_post(task ? &task->pending : &process->shared_pending, info);
    atomic_fetch_add_explicit(&process->signal_events, 1, memory_order_release);
    if (process->host && process->host->thread) process->host->thread->signal_posted(process);
}

uint64_t kernel_signal_deliverable(const KernelTask *task) {
    uint64_t pending = kernel_signal_queue_pending(&task->pending) |
                       kernel_signal_queue_pending(&task->process->shared_pending);
    return pending & ~task->signal_mask;
}

// The next signal to deliver: the thread's own before the process's, each the lowest-numbered
// first, as Linux takes them.
static int take_signal(KernelTask *task, LinuxSignalfdSiginfo *info) {
    uint64_t wanted = ~task->signal_mask;
    int signal = kernel_signal_queue_take(&task->pending, wanted, info);
    return signal ? signal : kernel_signal_queue_take(&task->process->shared_pending, wanted, info);
}

// ---- Delivery -----------------------------------------------------------------------------------

static int on_altstack(const KernelTask *task, uint64_t sp) {
    const LinuxStackT *stack = &task->altstack;
    return stack->ss_size && sp > stack->ss_sp && sp - stack->ss_sp <= stack->ss_size; // it grows down
}

// The host carries out the default action of `signal`, which ends the process unless it stops it.
static void default_action(KernelProcess *process, int signal) {
    if (!ignored_by_default(signal)) process->host->proc->default_action(signal);
}

// Enters the handler of `signal`: its frame on the guest's stack, the handler's mask in force.
// Returns 0, or -EFAULT when the frame does not fit.
static int enter_handler(KernelTask *task, GuestContext *regs, int signal, const LinuxSignalfdSiginfo *info) {
    KernelProcess *process = task->process;
    LinuxSigAction *action = kernel_signal_action(process, signal);
    KernelSignalDelivery delivery = {
        .signal = signal,
        .action = *action,
        .info = *info,
        .saved_mask = task->has_saved_mask ? task->saved_mask : task->signal_mask,
        .altstack = task->altstack,
    };
    if (!task->altstack.ss_size) delivery.altstack.ss_flags = LINUX_SS_DISABLE;
    else if (on_altstack(task, process->abi->stack_pointer(regs))) delivery.altstack.ss_flags = LINUX_SS_ONSTACK;
    if ((action->flags & LINUX_SA_ONSTACK) && task->altstack.ss_size &&
        !on_altstack(task, process->abi->stack_pointer(regs)))
        delivery.stack = task->altstack.ss_sp + task->altstack.ss_size;
    int error = process->abi->signal_frame_push(process->memory, regs, &delivery);
    if (error) return error;
    if (delivery.stack && (task->altstack.ss_flags & SS_AUTODISARM_)) task->altstack = (LinuxStackT){0};
    task->has_saved_mask = 0;
    uint64_t blocked = task->signal_mask | action->mask;
    if (!(action->flags & LINUX_SA_NODEFER)) blocked |= signal_bit(signal);
    kernel_signal_swap_mask(task, blocked);
    if (action->flags & LINUX_SA_RESETHAND) {
        *action = (LinuxSigAction){0};
        route(process, signal);
    }
    return 0;
}

// Whether the process has what core/'s signal delivery needs; the worker's operations answer
// the system calls otherwise.
static int delivers(const KernelProcess *process) {
    return process->abi && process->host && process->host->thread && process->host->proc;
}

void kernel_syscall_exit(KernelTask *task, uint64_t number, int64_t result) {
    KernelProcess *process = task->process;
    GuestContext *regs = task->regs;
    if (!regs || !delivers(process)) return;
    task->regs = NULL;
    const GuestAbi *abi = process->abi;
    abi->syscall_return(regs, result);
    GuestRestart restart = abi->restart_kind(number);
    int interrupted = result == -LINUX_EINTR && restart != GUEST_RESTART_NEVER;
    LinuxSignalfdSiginfo info;
    int signal;
    while ((signal = take_signal(task, &info))) {
        const LinuxSigAction *action = kernel_signal_action(process, signal);
        if (action->handler == KERNEL_SIG_IGN) continue;
        if (action->handler == KERNEL_SIG_DFL) {
            default_action(process, signal);
            continue;
        }
        if (interrupted) {
            // The handler returns into the call again, or into its EINTR.
            if (restart == GUEST_RESTART_SA_RESTART && (action->flags & LINUX_SA_RESTART))
                abi->syscall_restart(regs, number);
            interrupted = 0;
        }
        if (enter_handler(task, regs, signal, &info)) {
            // Linux's force_sigsegv: a thread that cannot take a signal ends with SIGSEGV.
            *kernel_signal_action(process, SIGSEGV_) = (LinuxSigAction){0};
            default_action(process, SIGSEGV_);
        }
    }
    // No handler ran: the interrupted call starts again, as if nothing had happened.
    if (interrupted) abi->syscall_restart(regs, number);
    if (task->has_saved_mask) {
        kernel_signal_swap_mask(task, task->saved_mask);
        task->has_saved_mask = 0;
    }
}

// ---- System calls -------------------------------------------------------------------------------

// Sets the alternate stack from `stack` as sigaltstack and sigreturn do, with the thread at `sp`.
static int64_t set_altstack(KernelTask *task, const LinuxStackT *stack, uint64_t sp) {
    if (on_altstack(task, sp)) return -LINUX_EPERM;
    int32_t mode = stack->ss_flags & ~SS_AUTODISARM_;
    if (mode != 0 && mode != LINUX_SS_ONSTACK && mode != LINUX_SS_DISABLE) return -LINUX_EINVAL;
    if (mode == LINUX_SS_DISABLE) {
        task->altstack = (LinuxStackT){0};
        return 0;
    }
    if (stack->ss_size < task->process->abi->min_signal_stack) return -LINUX_ENOMEM;
    task->altstack = (LinuxStackT){.ss_sp = stack->ss_sp, .ss_size = stack->ss_size,
                                   .ss_flags = stack->ss_flags & SS_AUTODISARM_};
    return 0;
}

int64_t kernel_sigaltstack(KernelTask *task, uint64_t ss, uint64_t old_ss) {
    const GuestMemory *memory = task->process->memory;
    if (!delivers(task->process) || !task->regs) return -LINUX_ENOSYS;
    uint64_t sp = task->process->abi->stack_pointer(task->regs);
    LinuxStackT update, old = task->altstack;
    old.ss_flags = !old.ss_size ? LINUX_SS_DISABLE : old.ss_flags | (on_altstack(task, sp) ? LINUX_SS_ONSTACK : 0);
    if (ss && guest_copy_in(memory, ss, &update, sizeof(update))) return -LINUX_EFAULT;
    if (ss) {
        int64_t error = set_altstack(task, &update, sp);
        if (error) return error;
    }
    if (old_ss && guest_copy_out(memory, old_ss, &old, sizeof(old))) return -LINUX_EFAULT;
    return 0;
}

int64_t kernel_sigreturn(KernelTask *task) {
    KernelProcess *process = task->process;
    GuestContext *regs = task->regs;
    if (!delivers(process) || !regs) return -LINUX_ENOSYS;
    uint64_t mask;
    LinuxStackT altstack;
    if (process->abi->signal_frame_pop(process->memory, regs, &mask, &altstack)) {
        *kernel_signal_action(process, SIGSEGV_) = (LinuxSigAction){0};
        default_action(process, SIGSEGV_);
    }
    kernel_signal_swap_mask(task, mask);
    set_altstack(task, &altstack, process->abi->stack_pointer(regs)); // as Linux: errors are ignored
    return process->abi->syscall_value(regs);
}

// Waits until a signal is deliverable; then the call is interrupted (kernel_syscall_exit).
static int64_t wait_deliverable(KernelTask *task) {
    KernelProcess *process = task->process;
    for (;;) {
        uint32_t seen = atomic_load_explicit(&process->signal_events, memory_order_acquire);
        if (kernel_signal_deliverable(task)) return -LINUX_EINTR;
        process->host->thread->wait_signal(process, seen, -1);
    }
}

int64_t kernel_sigsuspend(KernelTask *task, uint64_t mask, uint64_t sigsetsize) {
    KernelProcess *process = task->process;
    if (!delivers(process)) return -LINUX_ENOSYS;
    uint64_t wait_mask;
    if (sigsetsize != sizeof(uint64_t)) return -LINUX_EINVAL;
    if (guest_copy_in(process->memory, mask, &wait_mask, sizeof(wait_mask))) return -LINUX_EFAULT;
    task->saved_mask = kernel_signal_swap_mask(task, wait_mask);
    task->has_saved_mask = 1;
    return wait_deliverable(task);
}

int64_t kernel_pause(KernelTask *task) {
    return delivers(task->process) ? wait_deliverable(task) : -LINUX_ENOSYS;
}

int64_t kernel_sigpending(KernelTask *task, uint64_t set, uint64_t sigsetsize) {
    if (!delivers(task->process)) return -LINUX_ENOSYS;
    if (sigsetsize > sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t pending = (kernel_signal_queue_pending(&task->pending) |
                        kernel_signal_queue_pending(&task->process->shared_pending)) & task->signal_mask;
    return guest_copy_out(task->process->memory, set, &pending, sigsetsize) ? -LINUX_EFAULT : 0;
}

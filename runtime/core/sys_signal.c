#include "sys_signal.h"
#include "errno_map.h"

enum { SIG_BLOCK_, SIG_UNBLOCK_, SIG_SETMASK_ };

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

void kernel_signal_on_exec(KernelProcess *process) {
    for (size_t i = 0; i < 64; ++i)
        if (process->actions[i].handler != KERNEL_SIG_IGN) process->actions[i] = (LinuxSigAction){0};
}

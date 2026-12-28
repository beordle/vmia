// Syscall User Dispatch: Linux's PR_SET_SYSCALL_USER_DISPATCH (refactor/57-windows.md section 2).
// The check runs before each syscall is dispatched, beside seccomp (core/syscall.c), and when it
// blocks a call it raises SIGSYS exactly the way seccomp's SECCOMP_RET_TRAP does, differing only in
// si_code (SYS_USER_DISPATCH, not SYS_SECCOMP). The native Linux kernel is the oracle; tests/linux/
// sud.c checks this against it.

#include "core/task/syscall_user_dispatch.h"
#include "core/task/observe.h"
#include "core/task/sys_signal.h"
#include "abi/guest_abi.h"
#include "core/guest.h"
#include "core/linux_errno.h"

enum {
    PR_SYS_DISPATCH_OFF = 0,
    PR_SYS_DISPATCH_ON = 1,
    SYSCALL_DISPATCH_FILTER_ALLOW = 0,
    SYSCALL_DISPATCH_FILTER_BLOCK = 1,
    GUEST_SIGSYS = 31,
    GUEST_SIGSEGV = 11,
#undef SYS_USER_DISPATCH
    SYS_USER_DISPATCH = 2, // siginfo si_code for a SIGSYS raised by syscall user dispatch
    AUDIT_ARCH_X86_64 = 0xc000003e,
    AUDIT_ARCH_AARCH64 = 0xc00000b7,
    AUDIT_ARCH_ARM = 0x40000028,
};

int64_t kernel_syscall_user_dispatch_set(KernelTask *task, uint64_t mode, uint64_t offset,
                                         uint64_t length, uint64_t selector) {
    if (mode == PR_SYS_DISPATCH_OFF) {
        if (offset || length || selector) return -LINUX_EINVAL;
        task->sud_on = 0;
        task->sud_offset = task->sud_len = task->sud_selector = 0;
        kernel_observe_mark(task);
        return 0;
    }
    if (mode != PR_SYS_DISPATCH_ON) return -LINUX_EINVAL;
    if (offset + length < offset) return -LINUX_EINVAL; // the range must not wrap
    // A selector, when given, has to be a readable byte in the guest's memory; Linux checks it here
    // so that a bad pointer is EFAULT at the prctl rather than SIGSEGV at the first syscall.
    if (selector &&
        guest_memory_prefix(task->process->memory, (GuestAddress){selector}, 1, GUEST_READ) != 1)
        return -LINUX_EFAULT;
    task->sud_offset = offset;
    task->sud_len = length;
    task->sud_selector = selector;
    task->sud_on = 1;
    kernel_observe_mark(task);
    return 0;
}

void kernel_syscall_user_dispatch_reset(KernelTask *task) {
    // The kernel turns dispatch off on any fork or exec of the process, so the new image (and a fork
    // child) starts with no dispatcher armed. Wine relies on this: its loader arms dispatch, and a
    // guest the loader exec's must not inherit it. Only touch observe when it was actually on.
    if (!task->sud_on) return;
    task->sud_on = 0;
    task->sud_offset = task->sud_len = task->sud_selector = 0;
    kernel_observe_mark(task);
}

int kernel_syscall_user_dispatch_check(KernelTask *task, GuestMachine machine,
                                       const GuestSyscall *call, GuestSyscallResult *result) {
    if (!task->sud_on) return 0;
    uint64_t ip = 0;
    if (call->regs && task->process->abi && task->process->abi->program_counter)
        ip = task->process->abi->program_counter(call->regs);
    // A syscall from inside the exempt range (the dispatcher's own code) always runs. This is the
    // exact unsigned test the kernel uses: ip < offset wraps and fails, length 0 exempts nothing.
    if ((uint64_t)(ip - task->sud_offset) < task->sud_len) return 0;
    if (task->sud_selector) {
        uint8_t state;
        if (guest_memory_prefix(task->process->memory, (GuestAddress){task->sud_selector}, 1, GUEST_READ) != 1) {
            kernel_signal_fatal(task->process, GUEST_SIGSEGV); // the selector went away
            *result = (GuestSyscallResult){.value = -LINUX_ENOSYS};
            return 1;
        }
        guest_memory_read(task->process->memory, task->sud_selector, &state, 1);
        if (state == SYSCALL_DISPATCH_FILTER_ALLOW) return 0;
        if (state != SYSCALL_DISPATCH_FILTER_BLOCK) {
            kernel_signal_fatal(task->process, GUEST_SIGSEGV); // neither ALLOW nor BLOCK
            *result = (GuestSyscallResult){.value = -LINUX_ENOSYS};
            return 1;
        }
    }
    // Blocked: SIGSYS as the call returns, through the same slot seccomp's trap uses (only one of
    // the two fires on a call, since a blocked call never reaches seccomp).
    task->seccomp_trap = (LinuxSignalfdSiginfo){
        .ssi_signo = GUEST_SIGSYS,
        .ssi_code = SYS_USER_DISPATCH,
        .ssi_errno = 0,
        .ssi_syscall = (int32_t)call->number,
        .ssi_arch = machine == GUEST_AARCH64 ? AUDIT_ARCH_AARCH64
                    : machine == GUEST_AARCH32 ? AUDIT_ARCH_ARM
                                             : AUDIT_ARCH_X86_64,
        .ssi_call_addr = ip,
    };
    kernel_observe_exit(task, KERNEL_EXIT_STATE); // raised as the call returns (kernel_syscall_exit)
    // The result register is rolled back to its value at the syscall instruction, as the kernel
    // leaves it for the handler: the syscall number on x86-64, the first argument on AArch64 and
    // AArch32.
    *result = (GuestSyscallResult){.value = machine == GUEST_AARCH64 || machine == GUEST_AARCH32 ? (int64_t)call->args[0]
                                                                                             : (int64_t)call->number};
    return 1;
}

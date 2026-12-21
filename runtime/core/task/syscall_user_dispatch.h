#ifndef ELF_RUNTIME_CORE_TASK_SYSCALL_USER_DISPATCH_H
#define ELF_RUNTIME_CORE_TASK_SYSCALL_USER_DISPATCH_H

#include "core/task/task.h"

// Syscall User Dispatch (Linux's PR_SET_SYSCALL_USER_DISPATCH), refactor/57-windows.md section 2.
// A thread arms it to have the kernel redirect its own syscalls to a user handler: every syscall
// whose instruction pointer falls outside an exempt code range is blocked with SIGSYS unless a
// one-byte selector the thread keeps reads ALLOW. Wine's PE ntdll uses it so its Windows syscall
// stubs reach Wine's dispatcher instead of the Linux syscall table; glibc and some sandboxes use
// it too. State lives on KernelTask; this is per thread.

// prctl(PR_SET_SYSCALL_USER_DISPATCH, mode, offset, length, selector) on the calling thread.
// mode PR_SYS_DISPATCH_OFF turns it off (offset, length, selector must be zero); PR_SYS_DISPATCH_ON
// turns it on over [offset, offset+length) with the given selector (0 for none). Returns 0 or -errno.
int64_t kernel_syscall_user_dispatch_set(KernelTask *task, uint64_t mode, uint64_t offset,
                                         uint64_t length, uint64_t selector);

// Turns dispatch off on the task, as the kernel does on any fork or exec of the process. A no-op
// when it was already off. Called from the fork and exec task-transition hooks (sys_signal.c).
void kernel_syscall_user_dispatch_reset(KernelTask *task);

// Checked before each syscall is dispatched when KERNEL_WORK_SYSCALL_USER_DISPATCH is set. Returns
// 1 and fills *result (the syscall does not run) when the call is blocked (SIGSYS raised as it
// returns, like seccomp's SECCOMP_RET_TRAP) or the selector is unreadable or invalid (SIGSEGV);
// returns 0 to let the call run.
int kernel_syscall_user_dispatch_check(KernelTask *task, GuestMachine machine,
                                       const GuestSyscall *call, GuestSyscallResult *result);

#endif

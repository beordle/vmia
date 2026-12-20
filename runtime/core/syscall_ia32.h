// IA-32's system calls on an x86-64 process that runs IA-32 code (refactor/57-ia32.md): each
// number is the x86-64 call Linux's IA32_EMULATION makes of it, with its structures converted.
#ifndef VMIA_CORE_SYSCALL_IA32_H
#define VMIA_CORE_SYSCALL_IA32_H

#include "core/guest.h"

struct KernelTask;

// Answers IA-32's call `call` (its number IA-32's, its arguments the low 32 bits of each).
GuestSyscallResult kernel_ia32_dispatch(struct KernelTask *task, const GuestSyscall *call);
// The x86-64 call IA-32's `number` is (its lock class, its trace category), or UINT64_MAX.
uint64_t kernel_ia32_x86_number(uint64_t number);
// IA-32's name for `number`, or NULL.
const char *kernel_ia32_syscall_name(uint64_t number);

// core/syscall.c's x86-64 calls, without the locks, seccomp and tracing around them: the caller
// holds what the call's entry asks for.
GuestSyscallResult kernel_x86_64_dispatch(struct KernelTask *task, const GuestSyscall *call);

#endif

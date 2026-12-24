// IA-32's system calls on an x86-64 process that runs IA-32 code (refactor/57-ia32.md): each
// number is the x86-64 call Linux's IA32_EMULATION makes of it, with its structures converted
// (core/syscall_compat.h).
#ifndef VMIA_CORE_SYSCALL_IA32_H
#define VMIA_CORE_SYSCALL_IA32_H

#include "core/syscall_compat.h"

struct KernelTask;

// IA-32's table: its numbers as x86-64's calls.
extern const CompatAbi kernel_compat_ia32;

// Answers IA-32's call `call` (its number IA-32's, its arguments the low 32 bits of each).
GuestSyscallResult kernel_ia32_dispatch(struct KernelTask *task, const GuestSyscall *call);

#endif

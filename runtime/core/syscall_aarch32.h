// AArch32's system calls in an AArch64 process that runs AArch32 code (refactor/58-aarch32.md): each
// number of ARM's EABI is the AArch64 call arm64's CONFIG_COMPAT makes of it, with its structures
// converted (core/syscall_compat.h).
#ifndef VMIA_CORE_SYSCALL_AARCH32_H
#define VMIA_CORE_SYSCALL_AARCH32_H

#include "core/syscall_compat.h"

struct KernelTask;

// ARM's EABI table: its numbers (arch/arm/tools/syscall.tbl) and its private calls (from 0x0f0000)
// as AArch64's calls.
extern const CompatAbi kernel_compat_aarch32;

// Answers AArch32's call `call` (its number r7, its arguments the low 32 bits of r0..r5).
GuestSyscallResult kernel_aarch32_dispatch(struct KernelTask *task, const GuestSyscall *call);

#endif

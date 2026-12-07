#ifndef VMIA_ABI_AARCH64_PTRACE_H
#define VMIA_ABI_AARCH64_PTRACE_H

// AArch64's registers as ptrace shows them (abi/aarch64/ptrace.c); GuestAbi's ptrace_* members.

#include "abi/aarch64/context.h"

enum { LINUX_AARCH64_REGS_BYTES = 34 * 8, LINUX_AARCH64_FPREGS_BYTES = 32 * 16 + 16 };

void guest_aarch64_ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out);
int guest_aarch64_ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in);
void guest_aarch64_ptrace_fpregs_get(const GuestContext *regs, void *out);
int guest_aarch64_ptrace_fpregs_set(GuestContext *regs, const void *in);

#endif

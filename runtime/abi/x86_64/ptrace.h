#ifndef VMIA_ABI_X86_64_PTRACE_H
#define VMIA_ABI_X86_64_PTRACE_H

// x86-64's registers as ptrace shows them (core/task/ptrace.h): NT_PRSTATUS is struct
// user_regs_struct, NT_PRFPREG struct user_fpregs_struct (the FXSAVE image). GuestAbi's ptrace_*
// members (abi/guest_abi.h) are these.

#include "abi/x86_64/context.h"

typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi;
    uint64_t orig_rax, rip, cs, eflags, rsp, ss, fs_base, gs_base, ds, es, fs, gs;
} LinuxX86PtraceRegs;

// struct user_fpregs_struct; the kernel's struct user (asm/user_64.h: u_debugreg[8], then
// error_code and fault_address, which read 0), and where its u_debugreg are.
enum { LINUX_X86_FPREGS_BYTES = 512, LINUX_X86_USER_BYTES = 928, LINUX_X86_USER_DEBUGREG = 848 };

void guest_x86_ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out);
int guest_x86_ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in);
void guest_x86_ptrace_fpregs_get(const GuestContext *regs, void *out);
int guest_x86_ptrace_fpregs_set(GuestContext *regs, const void *in);
int guest_x86_ptrace_single_step(GuestContext *regs, int enable);
uint64_t guest_x86_ptrace_debugreg_get(const uint64_t debugreg[8], unsigned index);
int guest_x86_ptrace_debugreg_set(uint64_t debugreg[8], uint8_t slot[4], unsigned index, uint64_t value);

#endif

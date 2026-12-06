#ifndef VMIA_ABI_X86_64_PTRACE_H
#define VMIA_ABI_X86_64_PTRACE_H

#include "abi/x86_64/context.h"

// Linux x86-64 user_regs_struct, also the NT_PRSTATUS payload.
typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi;
    uint64_t orig_rax, rip, cs, eflags, rsp, ss, fs_base, gs_base, ds, es, fs, gs;
} LinuxX86PtraceRegs;

static inline LinuxX86PtraceRegs linux_x86_ptrace_regs(const GuestContext *regs, uint64_t fs_base,
                                                        uint64_t gs_base, uint64_t ds, uint64_t es) {
    return (LinuxX86PtraceRegs){
        .r15 = regs->r15, .r14 = regs->r14, .r13 = regs->r13, .r12 = regs->r12, .rbp = regs->rbp,
        .rbx = regs->rbx, .r11 = regs->r11, .r10 = regs->r10, .r9 = regs->r9, .r8 = regs->r8,
        .rax = regs->rax, .rcx = regs->rcx, .rdx = regs->rdx, .rsi = regs->rsi, .rdi = regs->rdi,
        .orig_rax = UINT64_MAX, .rip = regs->rip, .cs = regs->cs, .eflags = regs->rflags,
        .rsp = regs->rsp, .ss = regs->ss, .fs_base = fs_base, .gs_base = gs_base,
        .ds = ds, .es = es, .fs = regs->fs, .gs = regs->gs,
    };
}

#endif

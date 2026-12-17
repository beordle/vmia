// x86-64's registers as ptrace shows them (abi/x86_64/ptrace.h), as Linux's arch/x86/kernel/ptrace.c
// has them.

#include "abi/x86_64/ptrace.h"
#include "core/linux_errno.h"

#include <string.h>

enum {
    USER_CS = 0x33, USER_SS = 0x2b,
    TASK_SIZE_MAX = (int64_t)((UINT64_C(1) << 47) - 4096),
    XSTATE_BV = 512, X87_SSE = 3,
};
// The flags a tracer may change (Linux's FLAG_MASK): CF, PF, AF, ZF, SF, TF, DF, OF, RF, AC.
static const uint64_t FLAG_MASK = 0x1 | 0x4 | 0x10 | 0x40 | 0x80 | 0x100 | 0x400 | 0x800 | 0x10000 | 0x40000;

void guest_x86_ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out) {
    LinuxX86PtraceRegs view = {
        .r15 = regs->r15, .r14 = regs->r14, .r13 = regs->r13, .r12 = regs->r12, .rbp = regs->rbp,
        .rbx = regs->rbx, .r11 = regs->r11, .r10 = regs->r10, .r9 = regs->r9, .r8 = regs->r8,
        .rax = regs->rax, .rcx = regs->rcx, .rdx = regs->rdx, .rsi = regs->rsi, .rdi = regs->rdi,
        .orig_rax = (uint64_t)syscall, .rip = regs->rip, .cs = regs->cs ? regs->cs : USER_CS,
        .eflags = regs->rflags, .rsp = regs->rsp, .ss = regs->ss ? regs->ss : USER_SS,
        .fs_base = bases[0], .gs_base = bases[1], .fs = regs->fs, .gs = regs->gs,
    };
    memcpy(out, &view, sizeof(view));
}

int guest_x86_ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in) {
    LinuxX86PtraceRegs view;
    memcpy(&view, in, sizeof(view));
    // As Linux's putreg: the selectors a 64-bit user task runs with, and bases below TASK_SIZE_MAX.
    uint64_t cs = regs->cs ? regs->cs : USER_CS, ss = regs->ss ? regs->ss : USER_SS;
    if (view.cs != cs || view.ss != ss || view.ds != 0 || view.es != 0 || view.fs != regs->fs || view.gs != regs->gs ||
        view.fs_base >= (uint64_t)TASK_SIZE_MAX || view.gs_base >= (uint64_t)TASK_SIZE_MAX)
        return -LINUX_EIO;
    regs->r15 = view.r15, regs->r14 = view.r14, regs->r13 = view.r13, regs->r12 = view.r12, regs->rbp = view.rbp;
    regs->rbx = view.rbx, regs->r11 = view.r11, regs->r10 = view.r10, regs->r9 = view.r9, regs->r8 = view.r8;
    regs->rax = view.rax, regs->rcx = view.rcx, regs->rdx = view.rdx, regs->rsi = view.rsi, regs->rdi = view.rdi;
    regs->rip = view.rip;
    regs->rsp = view.rsp;
    regs->rflags = (regs->rflags & ~FLAG_MASK) | (view.eflags & FLAG_MASK);
    *syscall = (int64_t)view.orig_rax;
    bases[0] = view.fs_base;
    bases[1] = view.gs_base;
    return 0;
}

void guest_x86_ptrace_fpregs_get(const GuestContext *regs, void *out) {
    memset(out, 0, LINUX_X86_FPREGS_BYTES);
    if (regs->xsave && regs->xsave_size >= LINUX_X86_FPREGS_BYTES) memcpy(out, regs->xsave, LINUX_X86_FPREGS_BYTES);
}

int guest_x86_ptrace_fpregs_set(GuestContext *regs, const void *in) {
    if (!regs->xsave || regs->xsave_size < LINUX_X86_FPREGS_BYTES) return -LINUX_EIO;
    memcpy(regs->xsave, in, LINUX_X86_FPREGS_BYTES);
    // The x87 and SSE state is the area's now, whatever its header said (Linux's xfpregs_set).
    if (regs->xsave_size >= XSTATE_BV + sizeof(uint64_t)) {
        uint64_t present;
        memcpy(&present, regs->xsave + XSTATE_BV, sizeof(present));
        present |= X87_SSE;
        memcpy(regs->xsave + XSTATE_BV, &present, sizeof(present));
    }
    return 0;
}

int guest_x86_ptrace_single_step(GuestContext *regs, int enable) {
    enum { RFLAGS_TF = 0x100 };
    int was = (regs->rflags & RFLAGS_TF) != 0;
    if (enable) regs->rflags |= RFLAGS_TF;
    else regs->rflags &= ~(uint64_t)RFLAGS_TF;
    return was;
}

int guest_x86_ptrace_debugreg_set(uint64_t debugreg[8], unsigned index, uint64_t value) {
    if (index == 4 || index == 5 || index >= 8) return -LINUX_EIO;
    if (index <= 3) {
        if (value >= (uint64_t)TASK_SIZE_MAX) return -LINUX_EIO;
        debugreg[index] = value;
        return 0;
    }
    if (index == 6) {
        debugreg[6] = value;
        return 0;
    }
    // DR7: reject upper 32 bits, GD (bit 13), I/O breakpoints (rw == 2), non-1-byte exec breakpoints,
    // and any enabled slot whose address is not below TASK_SIZE_MAX.
    if ((value >> 32) || (value & (1u << 13))) return -LINUX_EIO;
    for (unsigned i = 0; i < 4; ++i) {
        if (!((value >> (i * 2)) & 3u)) continue;
        unsigned rw = (unsigned)((value >> (16 + i * 4)) & 3u);
        unsigned len = (unsigned)((value >> (18 + i * 4)) & 3u);
        if (rw == 2u || (rw == 0u && len != 0u)) return -LINUX_EIO;
        if (debugreg[i] >= (uint64_t)TASK_SIZE_MAX) return -LINUX_EIO;
    }
    debugreg[7] = value & UINT64_C(0xffffffff);
    return 0;
}

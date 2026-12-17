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

// The debug registers as Linux's arch/x86/kernel/ptrace.c and hw_breakpoint.c keep them for a
// traced thread. Each of DR0..DR3 has a breakpoint once its address was written or DR7 enabled it
// (thread.ptrace_bps), whose type and length are DR7's bits for it as last written (`slot`:
// DEBUG_SLOT | len << 2 | rw); a write to an address, or to DR7, that would give a breakpoint
// hw_breakpoint refuses fails with EINVAL and changes nothing (ptrace_write_dr7 puts the old one back).
enum {
    DEBUG_SLOT = 0x80, DEBUG_WRITE_1 = DEBUG_SLOT | 1, // a breakpoint made by writing its address
    DR7_RESERVED = 0xfc00,                              // DR_CONTROL_RESERVED: GD and the rest, ignored
    DR6_RESERVED = 0xffff0ff0,                          // what DR6 reads as with no event (virtual_dr6 0)
};

// Whether hw_breakpoint takes a breakpoint of DR7 bits `kind` at `address` (hw_breakpoint_arch_parse,
// arch_check_bp_in_kernelspace with exclude_kernel).
static int breakpoint_valid(uint64_t address, unsigned kind) {
    unsigned rw = kind & 3u, len = (kind >> 2) & 3u;
    if (rw == 2u) return 0;              // an I/O breakpoint
    if (rw == 0u && len != 0u) return 0; // an instruction breakpoint is one byte
    static const uint64_t bytes_of[4] = {1, 2, 8, 4};
    uint64_t bytes = rw == 0u ? 1 : bytes_of[len];
    if (address & (bytes - 1)) return 0;
    return address < (uint64_t)TASK_SIZE_MAX && address + bytes - 1 < (uint64_t)TASK_SIZE_MAX;
}

uint64_t guest_x86_ptrace_debugreg_get(const uint64_t debugreg[8], unsigned index) {
    if (index == 4 || index == 5 || index >= 8) return 0;
    return index == 6 ? debugreg[6] ^ DR6_RESERVED : debugreg[index];
}

int guest_x86_ptrace_debugreg_set(uint64_t debugreg[8], uint8_t slot[4], unsigned index, uint64_t value) {
    if (index == 4 || index == 5 || index >= 8) return -LINUX_EIO; // there are no DR4 and DR5
    if (index < 4) {
        unsigned kind = slot[index] ? slot[index] : DEBUG_WRITE_1;
        if (!breakpoint_valid(value, kind)) return -LINUX_EINVAL;
        debugreg[index] = value;
        slot[index] = (uint8_t)kind;
        return 0;
    }
    if (index == 6) {
        debugreg[6] = value ^ DR6_RESERVED;
        return 0;
    }
    // DR7: every breakpoint it enables, or that exists, takes its type and length; GD and the other
    // reserved bits are not acted on, but the value reads back as written.
    uint64_t control = value & ~(uint64_t)DR7_RESERVED;
    uint8_t next[4];
    for (unsigned i = 0; i < 4; ++i) {
        int enabled = ((control >> (i * 2)) & 3u) != 0;
        unsigned kind = DEBUG_SLOT | (unsigned)((control >> (16 + i * 4)) & 0xfu);
        next[i] = slot[i];
        if (!slot[i] && !enabled) continue;
        if (!breakpoint_valid(debugreg[i], kind)) return -LINUX_EINVAL;
        next[i] = (uint8_t)kind;
    }
    memcpy(slot, next, sizeof(next));
    debugreg[7] = value;
    return 0;
}

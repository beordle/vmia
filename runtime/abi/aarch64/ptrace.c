// AArch64's registers as ptrace shows them (core/task/ptrace.h), as Linux's arch/arm64/kernel/ptrace.c
// has them: NT_PRSTATUS is struct user_pt_regs, NT_PRFPREG struct user_fpsimd_state.

#include "abi/aarch64/ptrace.h"
#include "core/linux_errno.h"

#include <string.h>

typedef struct {
    uint64_t regs[31], sp, pc, pstate;
} UserPtRegs;

typedef struct {
    unsigned char vregs[32][16];
    uint32_t fpsr, fpcr, reserved[2];
} UserFpsimdState;

_Static_assert(sizeof(UserPtRegs) == LINUX_AARCH64_REGS_BYTES, "user_pt_regs");
_Static_assert(sizeof(UserFpsimdState) == LINUX_AARCH64_FPREGS_BYTES, "user_fpsimd_state");

// The PSTATE bits a tracer may set in EL0 state: NZCV (Linux's valid_user_regs keeps the rest at 0).
static const uint64_t NZCV = UINT64_C(0xf) << 28;

void guest_aarch64_ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out) {
    (void)bases, (void)syscall;
    UserPtRegs view;
    memcpy(view.regs, regs->x, sizeof(view.regs));
    view.sp = regs->sp;
    view.pc = regs->pc;
    view.pstate = regs->pstate & NZCV;
    memcpy(out, &view, sizeof(view));
}

int guest_aarch64_ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in) {
    (void)bases, (void)syscall;
    UserPtRegs view;
    memcpy(&view, in, sizeof(view));
    if (view.pstate & ~NZCV) return -LINUX_EINVAL;
    memcpy(regs->x, view.regs, sizeof(view.regs));
    regs->sp = view.sp;
    regs->pc = view.pc;
    regs->pstate = (regs->pstate & ~NZCV) | view.pstate;
    return 0;
}

void guest_aarch64_ptrace_fpregs_get(const GuestContext *regs, void *out) {
    UserFpsimdState view = {.fpsr = regs->fpsr, .fpcr = regs->fpcr};
    if (regs->v) memcpy(view.vregs, regs->v, sizeof(view.vregs));
    memcpy(out, &view, sizeof(view));
}

int guest_aarch64_ptrace_fpregs_set(GuestContext *regs, const void *in) {
    UserFpsimdState view;
    memcpy(&view, in, sizeof(view));
    if (!regs->v) return -LINUX_EIO;
    memcpy(regs->v, view.vregs, sizeof(view.vregs));
    regs->fpsr = view.fpsr;
    regs->fpcr = view.fpcr;
    return 0;
}

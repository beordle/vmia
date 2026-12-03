#ifndef ELF_RUNTIME_ENGINE_SHADOW_AARCH64_H
#define ELF_RUNTIME_ENGINE_SHADOW_AARCH64_H

// The AArch64 shadow engine's thread state (arch/aarch64/shadow_emit.h) as the guest's registers
// (abi/aarch64/context.h), and back: what a worker hands the kernel at a system call, so that
// kernel_syscall_exit can restart the call, push a signal frame or return from one.
//
// The engine keeps guest x18 and x26..x28 in virt_x (it uses those registers itself), and the
// guest's pc outside the state, where each worker tracks it.

#include "../../abi/aarch64/context.h"
#include "../../arch/aarch64/shadow_emit.h"

// regs->v points at state->saved_v: the vector registers are not copied.
static inline void aarch64_shadow_save_context(GuestContext *regs, AArch64ThreadState *state, uint64_t pc) {
    for (int index = 0; index < 31; ++index) regs->x[index] = state->saved_x[index];
    regs->x[18] = state->virt_x[0];
    regs->x[26] = state->virt_x[1];
    regs->x[27] = state->virt_x[2];
    regs->x[28] = state->virt_x[3];
    regs->sp = state->saved_sp;
    regs->pc = pc;
    regs->pstate = state->saved_nzcv & UINT64_C(0xf0000000);
    regs->orig_x0 = regs->x[0];
    regs->fpsr = (uint32_t)state->saved_fpsr;
    regs->fpcr = (uint32_t)state->saved_fpcr;
    regs->v = state->saved_v;
}

// Returns the guest's pc. The vector registers are copied only when regs->v is not saved_v.
static inline uint64_t aarch64_shadow_load_context(AArch64ThreadState *state, const GuestContext *regs) {
    for (int index = 0; index < 31; ++index) state->saved_x[index] = regs->x[index];
    state->virt_x[0] = regs->x[18];
    state->virt_x[1] = regs->x[26];
    state->virt_x[2] = regs->x[27];
    state->virt_x[3] = regs->x[28];
    state->saved_sp = regs->sp;
    state->saved_nzcv = regs->pstate & UINT64_C(0xf0000000);
    state->saved_fpsr = regs->fpsr;
    state->saved_fpcr = regs->fpcr;
    if (regs->v && regs->v != state->saved_v) memcpy(state->saved_v, regs->v, sizeof(state->saved_v));
    return regs->pc;
}

#endif

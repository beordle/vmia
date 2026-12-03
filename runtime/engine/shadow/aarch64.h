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
#include "../../core/kernel_lock.h"
#include "../../core/sys_signal.h"
#include "../../core/task.h"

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

// A trap of translated code (aarch64_shadow_handle_trap) that raises a signal in the guest: the
// instruction at `pc` is one the guest's CPU model lacks (FN_TRAP_ILLEGAL), so the thread takes
// SIGILL with ILL_ILLOPN and si_addr at it, its handler entered with the registers as they were
// before it, as Linux's force_sig_fault does for an undefined instruction. Called with the
// worker's lock held. Returns 0 and the pc to go on at in *next_pc, or -1 when the trap is of
// another kind or the worker delivers no signals: the guest cannot go on.
static inline int aarch64_shadow_trap_signal(KernelTask *task, AArch64ThreadState *state, uint64_t pc, uint64_t kind,
                                             uint64_t *next_pc) {
    enum { SIGILL_ = 4, ILL_ILLOPN_ = 2 };
    if (kind != FN_TRAP_ILLEGAL) return -1;
    GuestContext regs;
    aarch64_shadow_save_context(&regs, state, pc);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    task->regs = &regs;
    kernel_signal_fault(task, SIGILL_, ILL_ILLOPN_, pc);
    int delivered = task->regs == NULL; // kernel_signal_fault takes the registers when it delivers
    task->regs = NULL;
    kernel_lock_release(task);
    if (!delivered) return -1;
    *next_pc = aarch64_shadow_load_context(state, &regs);
    return 0;
}

#endif

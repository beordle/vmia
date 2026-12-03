#ifndef ELF_RUNTIME_ENGINE_SHADOW_AARCH64_H
#define ELF_RUNTIME_ENGINE_SHADOW_AARCH64_H

// The AArch64 shadow engine's thread state (arch/aarch64/shadow_emit.h) as the guest's registers
// (abi/aarch64/context.h), and back: what a worker hands the kernel at a system call, so that
// kernel_syscall_exit can restart the call, push a signal frame or return from one.
//
// The engine keeps guest x18 and x26..x28 in virt_x (it uses those registers itself), and the
// guest's pc outside the state: translated code has it in its own host pc, and the engine hands it
// to each entry into the worker (a system call's next_pc, a trap's guest_pc, the async signal
// trampoline's FN_TRAP_ARG). Whoever has the thread out of translated code owns it: a GuestContext
// while the kernel has the thread (a system call, a safe point, a park for a snapshot), and the
// worker's thread object (its start_pc) for a thread that has not entered translated code yet,
// which aarch64_shadow_thread_restore and aarch64_shadow_load_context return it for.
//
// Safe points. Every guest register is in AArch64ThreadState whenever translated code calls into
// the worker. A worker brings a thread that runs translated code there by interrupting it (a host
// signal on macOS, SuspendThread on Windows): where its host pc is the start of a guest
// instruction's translation (aarch64_shadow_guest_pc_exact), it points the thread at
// aarch64_shadow_async_signal_trampoline with the guest pc in FN_TRAP_ARG, which saves the guest's
// registers and calls the worker's aarch64_shadow_handle_async_signal; anywhere else it tries
// again (the thread soon reaches a block entry or the worker itself). There the worker calls
// aarch64_shadow_safe_point: the thread's signals are delivered and it parks while its process is
// frozen (kernel_signal_park), the one place both aarch64 workers stop a thread outside a system
// call.

#include "../../abi/aarch64/context.h"
#include "../../abi/guest_abi.h"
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

// A thread of a snapshot (core/snapshot.h): its registers from `record`, GuestAbi.context_encode's
// record of them, and its thread pointer (TPIDR_EL0) `tls`. The rest of the state (dispatch stack,
// table, fixed_bias) is the worker's, set before. Returns 0 and the guest pc to start at in *pc, or
// a negative Linux errno for a damaged record.
// Mirror: engine/shadow/x86_64.c:x86_shadow_thread_restore
static inline int aarch64_shadow_thread_restore(AArch64ThreadState *state, const unsigned char *record, size_t size,
                                                uint64_t tls, uint64_t *pc) {
    GuestContext regs = {.v = state->saved_v}; // decoded into the state's own vector registers
    int error = guest_abi_aarch64.context_decode(&regs, record, size);
    if (error) return error;
    *pc = aarch64_shadow_load_context(state, &regs);
    state->tls = tls;
    return 0;
}

// The safe point of a thread interrupted in translated code at guest pc `pc` (the async signal
// trampoline), with the worker's lock held: its signals are delivered as Linux delivers them
// between two instructions (kernel_signal_deliver), and it stays here while the process is frozen
// (kernel_signal_park). Returns the pc to go on at.
// Mirror: windows/worker.c:shadow_safe_point
static inline uint64_t aarch64_shadow_safe_point(KernelTask *task, AArch64ThreadState *state, uint64_t pc) {
    GuestContext regs;
    aarch64_shadow_save_context(&regs, state, pc);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    task->regs = &regs;
    kernel_signal_deliver(task);
    kernel_signal_park(task, &regs);
    task->regs = NULL;
    kernel_lock_release(task);
    return aarch64_shadow_load_context(state, &regs);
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

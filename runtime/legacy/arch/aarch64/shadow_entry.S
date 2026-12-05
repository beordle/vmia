#include "shadow_abi.h"

.text

// Save guest registers into AArch64ThreadState pointed to by x28.
// Expects guest x16 already saved in [x28, #FN_SCRATCH0] and guest x17 in [x28, #FN_SCRATCH1].
// Preserves x28 (state) and x27 (fixed_bias). Does not modify x26 (caller arg).
.macro fn_save_guest
    stp x0, x1, [x28, #(FN_SAVED_X + 0 * 8)]
    stp x2, x3, [x28, #(FN_SAVED_X + 2 * 8)]
    stp x4, x5, [x28, #(FN_SAVED_X + 4 * 8)]
    stp x6, x7, [x28, #(FN_SAVED_X + 6 * 8)]
    stp x8, x9, [x28, #(FN_SAVED_X + 8 * 8)]
    stp x10, x11, [x28, #(FN_SAVED_X + 10 * 8)]
    stp x12, x13, [x28, #(FN_SAVED_X + 12 * 8)]
    stp x14, x15, [x28, #(FN_SAVED_X + 14 * 8)]
    ldp x0, x1, [x28, #FN_SCRATCH0]
    stp x0, x1, [x28, #(FN_SAVED_X + 16 * 8)]
    str x19, [x28, #(FN_SAVED_X + 19 * 8)]
    stp x20, x21, [x28, #(FN_SAVED_X + 20 * 8)]
    stp x22, x23, [x28, #(FN_SAVED_X + 22 * 8)]
    stp x24, x25, [x28, #(FN_SAVED_X + 24 * 8)]
    stp x29, x30, [x28, #(FN_SAVED_X + 29 * 8)]
    mov x0, sp
    mrs x1, nzcv
    mrs x2, fpcr
    mrs x3, fpsr
    stp x0, x1, [x28, #FN_SAVED_SP]
    stp x2, x3, [x28, #FN_SAVED_FPCR]
    add x0, x28, #FN_SAVED_V
    stp q0, q1, [x0, #(0 * 16)]
    stp q2, q3, [x0, #(2 * 16)]
    stp q4, q5, [x0, #(4 * 16)]
    stp q6, q7, [x0, #(6 * 16)]
    stp q8, q9, [x0, #(8 * 16)]
    stp q10, q11, [x0, #(10 * 16)]
    stp q12, q13, [x0, #(12 * 16)]
    stp q14, q15, [x0, #(14 * 16)]
    stp q16, q17, [x0, #(16 * 16)]
    stp q18, q19, [x0, #(18 * 16)]
    stp q20, q21, [x0, #(20 * 16)]
    stp q22, q23, [x0, #(22 * 16)]
    stp q24, q25, [x0, #(24 * 16)]
    stp q26, q27, [x0, #(26 * 16)]
    stp q28, q29, [x0, #(28 * 16)]
    stp q30, q31, [x0, #(30 * 16)]
.endm

// Restore guest registers from x28 (AArch64ThreadState) and jump to shadow PC in x26.
.p2align 2
L_fn_restore_and_go:
    add x0, x28, #FN_SAVED_V
    ldp q0, q1, [x0, #(0 * 16)]
    ldp q2, q3, [x0, #(2 * 16)]
    ldp q4, q5, [x0, #(4 * 16)]
    ldp q6, q7, [x0, #(6 * 16)]
    ldp q8, q9, [x0, #(8 * 16)]
    ldp q10, q11, [x0, #(10 * 16)]
    ldp q12, q13, [x0, #(12 * 16)]
    ldp q14, q15, [x0, #(14 * 16)]
    ldp q16, q17, [x0, #(16 * 16)]
    ldp q18, q19, [x0, #(18 * 16)]
    ldp q20, q21, [x0, #(20 * 16)]
    ldp q22, q23, [x0, #(22 * 16)]
    ldp q24, q25, [x0, #(24 * 16)]
    ldp q26, q27, [x0, #(26 * 16)]
    ldp q28, q29, [x0, #(28 * 16)]
    ldp q30, q31, [x0, #(30 * 16)]
    ldp x0, x1, [x28, #FN_SAVED_SP]
    ldp x2, x3, [x28, #FN_SAVED_FPCR]
    mov sp, x0
    msr nzcv, x1
    msr fpcr, x2
    msr fpsr, x3
    ldr x27, [x28, #FN_FIXED_BIAS]
    ldp x0, x1, [x28, #(FN_SAVED_X + 0 * 8)]
    ldp x2, x3, [x28, #(FN_SAVED_X + 2 * 8)]
    ldp x4, x5, [x28, #(FN_SAVED_X + 4 * 8)]
    ldp x6, x7, [x28, #(FN_SAVED_X + 6 * 8)]
    ldp x8, x9, [x28, #(FN_SAVED_X + 8 * 8)]
    ldp x10, x11, [x28, #(FN_SAVED_X + 10 * 8)]
    ldp x12, x13, [x28, #(FN_SAVED_X + 12 * 8)]
    ldp x14, x15, [x28, #(FN_SAVED_X + 14 * 8)]
    ldp x16, x17, [x28, #(FN_SAVED_X + 16 * 8)]
    ldr x19, [x28, #(FN_SAVED_X + 19 * 8)]
    ldp x20, x21, [x28, #(FN_SAVED_X + 20 * 8)]
    ldp x22, x23, [x28, #(FN_SAVED_X + 22 * 8)]
    ldp x24, x25, [x28, #(FN_SAVED_X + 24 * 8)]
    ldp x29, x30, [x28, #(FN_SAVED_X + 29 * 8)]
    isb
    br x26

.p2align 2
.globl FN_SYM(aarch64_shadow_enter_asm)
FN_SYM(aarch64_shadow_enter_asm):
    mov x28, x0
    mov x26, x1
    b L_fn_restore_and_go

// Position-independent fast indirect dispatcher copied directly into each code bank header.
// Entry: x26 = guest target PC, x28 = AArch64ThreadState*, x27 = fixed_bias. Preserves NZCV!
.p2align 3
.globl FN_SYM(aarch64_shadow_bank_indirect), FN_SYM(aarch64_shadow_bank_indirect_end)
FN_SYM(aarch64_shadow_bank_indirect):
    str x16, [x28, #FN_SCRATCH0]
    str x17, [x28, #FN_SCRATCH1]
    tbnz x26, #0, L_bank_miss
    tbnz x26, #1, L_bank_miss
    ldr x16, [x28, #FN_TABLE_BASE]
    ubfx x17, x26, #FN_PAGE_SHIFT, #FN_TABLE_BITS
    add x16, x16, x17, lsl #3
    ldar x16, [x16]
    cbz x16, L_bank_miss
    ldr x17, [x16, #FN_PAGE_GUEST]
    eor x17, x17, x26
    lsr x17, x17, #FN_PAGE_SHIFT
    cbnz x17, L_bank_miss
    str x15, [x28, #FN_SCRATCH2]
    ldr x17, [x16, #FN_PAGE_GEN]
    ldr x15, [x28, #FN_SEEN_GEN]
    sub x15, x15, x17
    tbnz x15, #63, L_bank_isb
L_bank_go:
    ldr x15, [x16, #FN_PAGE_OFFSETS16]
    ubfx x17, x26, #2, #(FN_PAGE_SHIFT - 2)
    cbz x15, L_bank_wide_offsets
    ldrh w17, [x15, x17, lsl #1]
L_bank_offset_ready:
    ldr x16, [x16, #FN_PAGE_SHADOW]
    add x26, x16, x17, lsl #2
    ldr x15, [x28, #FN_SCRATCH2]
    ldr x16, [x28, #FN_SCRATCH0]
    ldr x17, [x28, #FN_SCRATCH1]
    br x26
L_bank_wide_offsets:
    ldr x15, [x16, #FN_PAGE_OFFSETS32]
    ldr w17, [x15, x17, lsl #2]
    b L_bank_offset_ready
L_bank_isb:
    str x17, [x28, #FN_SEEN_GEN]
    isb
    b L_bank_go
L_bank_miss:
    ldr x16, L_bank_miss_target
    br x16
    nop
.p2align 3
L_bank_miss_target:
    .quad 0
FN_SYM(aarch64_shadow_bank_indirect_end):

// Cold miss handler for aarch64_shadow_bank_indirect.
.p2align 2
.globl FN_SYM(aarch64_shadow_dispatch_indirect)
FN_SYM(aarch64_shadow_dispatch_indirect):
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    mov x1, x26
    bl FN_SYM(aarch64_shadow_resolve_indirect)
    mov x26, x0
    b L_fn_restore_and_go

// Entry: x26 = target guest PC, x16 = patch_site address,
// [x28, #FN_SCRATCH0] = guest x16, [x28, #FN_SCRATCH1] = guest x17,
// [x28, #FN_SCRATCH3] = dispatcher patch address.
.p2align 2
.globl FN_SYM(aarch64_shadow_direct_trampoline)
FN_SYM(aarch64_shadow_direct_trampoline):
    str x16, [x28, #FN_SCRATCH2]
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    ldr x1, [x28, #FN_SCRATCH2]
    mov x2, x26
    ldr x3, [x28, #FN_SCRATCH3]
    bl FN_SYM(aarch64_shadow_resolve_direct)
    mov x26, x0
    b L_fn_restore_and_go

// Entry: x26 = next guest PC (pc + 4), [x28, #FN_SCRATCH0] = guest x16.
.p2align 2
.globl FN_SYM(aarch64_shadow_syscall_trampoline)
FN_SYM(aarch64_shadow_syscall_trampoline):
    str x17, [x28, #FN_SCRATCH1]
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    mov x1, x26
    bl FN_SYM(aarch64_shadow_handle_syscall)
    mov x26, x0
    b L_fn_restore_and_go

// Entry: x26 = faulting guest PC, [x28, #FN_TRAP_ARG] = trap kind, [x28, #FN_SCRATCH0] = guest x16.
.p2align 2
.globl FN_SYM(aarch64_shadow_trap_trampoline)
FN_SYM(aarch64_shadow_trap_trampoline):
    str x17, [x28, #FN_SCRATCH1]
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    mov x1, x26
    ldr x2, [x28, #FN_TRAP_ARG]
    bl FN_SYM(aarch64_shadow_handle_trap)
    brk #1

// The Darwin host signal handler redirects PC here when
// interrupting a thread at an exact guest instruction boundary in shadow code.
// Entry: [x28, #FN_TRAP_ARG] = interrupted guest PC; all live guest regs intact.
#ifdef __APPLE__
.p2align 2
.globl FN_SYM(aarch64_shadow_async_signal_trampoline)
FN_SYM(aarch64_shadow_async_signal_trampoline):
    str x16, [x28, #FN_SCRATCH0]
    str x17, [x28, #FN_SCRATCH1]
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    ldr x1, [x28, #FN_TRAP_ARG]
    bl FN_SYM(aarch64_shadow_handle_async_signal)
    mov x26, x0
    b L_fn_restore_and_go
#endif

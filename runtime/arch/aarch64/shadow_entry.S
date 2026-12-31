#include "shadow_abi.h"

.text

// fn_save_guest: shadow_abi.h.

// Restore guest registers from x28 (AArch64ThreadState) and jump to shadow PC in x26.
.p2align 2
.globl FN_SYM(aarch64_shadow_restore_and_go)
FN_SYM(aarch64_shadow_restore_and_go):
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
    mrs x4, fpcr
    cmp x4, x2
    b.eq 1f
    msr fpcr, x2
1:
    mrs x4, fpsr
    cmp x4, x3
    b.eq 2f
    msr fpsr, x3
2:
    msr nzcv, x1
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

// Find the page for guest PC x26 with the acquire side of cache publication. Clobbers x16/x17.
.macro fn_bank_lookup miss
    tbnz x26, #0, \miss
    tbnz x26, #1, \miss
    ldr x16, [x28, #FN_TABLE_BASE]
    ubfx x17, x26, #FN_CODE_SHIFT, #FN_TABLE_BITS
    add x16, x16, x17, lsl #3
    ldar x16, [x16]
    cbz x16, \miss
    ldr x17, [x16, #FN_PAGE_GUEST]
    eor x17, x17, x26
    lsr x17, x17, #FN_CODE_SHIFT
    cbnz x17, \miss
.endm

// Read the translated word offset into x17. x15 is already saved.
.macro fn_bank_offset keep_target=0
    ldr x15, [x16, #FN_PAGE_COMPACT_OFFSETS]
    ubfx x17, x26, #2, #(FN_CODE_SHIFT - 2)
    cbz x15, 1f
.if \keep_target
    str x26, [x28, #FN_OFFSET_TARGET]
.endif
    lsr x26, x17, #FN_OFFSET_GROUP_SHIFT
    ldrh w26, [x15, x26, lsl #1]
    add x15, x15, #FN_OFFSET_DELTA_START
    ldrb w17, [x15, x17]
    add w17, w17, w26
.if \keep_target
    ldr x26, [x28, #FN_OFFSET_TARGET]
.endif
    b 3f
1:
    ldr x15, [x16, #FN_PAGE_OFFSETS16]
    cbz x15, 2f
    ldrh w17, [x15, x17, lsl #1]
    b 3f
2:
    ldr x15, [x16, #FN_PAGE_OFFSETS32]
    ldr w17, [x15, x17, lsl #2]
3:
.endm

// Position-independent code copied into each code bank header: what translated code's own lookups
// (shadow_emit.c, emit_lookup) leave to it, and the lookup of the direct branches that are not
// chained. Entry: x26 = guest target PC, x28 = AArch64ThreadState*, x27 = fixed_bias. Preserves
// NZCV.
.p2align 3
.globl FN_SYM(aarch64_shadow_bank_indirect), FN_SYM(aarch64_shadow_bank_direct)
.globl FN_SYM(aarch64_shadow_bank_hit), FN_SYM(aarch64_shadow_bank_miss)
.globl FN_SYM(aarch64_shadow_bank_fast_ret)
.globl FN_SYM(aarch64_shadow_bank_indirect_end)
FN_SYM(aarch64_shadow_bank_indirect):
    str x16, [x28, #FN_SCRATCH0]
    str x17, [x28, #FN_SCRATCH1]
    fn_bank_lookup L_bank_miss
// FN_BANK_HIT: x16 = the target's page, guest x16 and x17 saved. The thread synchronises with the
// page's code if it has not yet (an `isb` once it sees a newer generation), and goes on at the
// translation of x26 through whichever offset map the page has.
FN_SYM(aarch64_shadow_bank_hit):
L_bank_hit:
    str x15, [x28, #FN_SCRATCH2]
L_bank_hit_saved15:
    ldr x17, [x16, #FN_PAGE_GEN]
    ldr x15, [x28, #FN_SEEN_GEN]
    sub x15, x15, x17
    tbnz x15, #63, L_bank_isb
L_bank_go:
    fn_bank_offset
    ldr x16, [x16, #FN_PAGE_SHADOW]
    add x26, x16, x17, lsl #2
    ldr x15, [x28, #FN_SCRATCH2]
    ldr x16, [x28, #FN_SCRATCH0]
    ldr x17, [x28, #FN_SCRATCH1]
    br x26
L_bank_isb:
    str x17, [x28, #FN_SEEN_GEN]
    isb
    b L_bank_go
// FN_BANK_MISS: guest x16 and x17 saved, x26 has no translation the lookup can find.
FN_SYM(aarch64_shadow_bank_miss):
L_bank_miss:
    ldr x16, L_bank_miss_target
    br x16

// Shared fast RET-miss lookup in the bank header (ends with `ret x26` for RSB balance).
// Entry: x26 = guest target PC, x28 = AArch64ThreadState*. Preserves all guest regs and NZCV.
FN_SYM(aarch64_shadow_bank_fast_ret):
    stp x16, x17, [x28, #FN_SCRATCH0]
    ldr x16, [x28, #FN_TABLE_BASE]
    ubfx x17, x26, #FN_CODE_SHIFT, #FN_TABLE_BITS
    ldr x16, [x16, x17, lsl #3]
    cbz x16, L_bank_miss
    ldr x17, [x16, #FN_PAGE_GUEST]
    eor x17, x17, x26
    and x17, x17, #~(FN_CODE_SIZE - 4)
    cbnz x17, L_bank_miss
    str x15, [x28, #FN_SCRATCH2]
    ldr x17, [x16, #FN_PAGE_LOOKUP_GEN]
    ldr x15, [x28, #FN_SEEN_GEN]
    sub x15, x15, x17
    tbnz x15, #63, L_bank_hit_saved15
    ubfx x17, x26, #(2 + FN_OFFSET_GROUP_SHIFT), #(FN_CODE_SHIFT - 2 - FN_OFFSET_GROUP_SHIFT)
    ldrh w17, [x16, x17, lsl #1]
    ubfx x15, x26, #2, #(FN_CODE_SHIFT - 2)
    add x15, x16, x15
    ldrb w15, [x15, #FN_OFFSET_DELTA_START]
    add w17, w17, w15
    ldr x16, [x16, #FN_PAGE_SHADOW]
    add x26, x16, x17, lsl #2
    ldr x15, [x28, #FN_SCRATCH2]
    ldp x16, x17, [x28, #FN_SCRATCH0]
    ret x26

// A direct edge can be chained only to an immutable target within B's signed 28-bit byte range.
// Published targets that cannot be chained use the existing cache-hit path without the engine lock.
// The incoming x16 is the patch site; the source stub already saved the guest's x16.
FN_SYM(aarch64_shadow_bank_direct):
    str x17, [x28, #FN_SCRATCH1]
    str x16, [x28, #FN_SCRATCH3]
    fn_bank_lookup L_bank_direct_slow
    ldr w17, [x16, #FN_PAGE_IMMUTABLE]
    cbz w17, L_bank_hit
    str x15, [x28, #FN_SCRATCH2]
    fn_bank_offset 1
    ldr x15, [x16, #FN_PAGE_SHADOW]
    add x17, x15, x17, lsl #2
    ldr x15, [x28, #FN_SCRATCH3]
    sub x15, x17, x15
    asr x15, x15, #27
    add x15, x15, #1
    lsr x15, x15, #1
    cbnz x15, L_bank_direct_far
    ldr x15, [x28, #FN_SCRATCH2]
L_bank_direct_slow:
    ldr x16, [x28, #FN_SCRATCH3]
    ldr x17, L_bank_direct_target
    br x17
L_bank_direct_far:
    mov x26, x17
    ldr x17, [x16, #FN_PAGE_GEN]
    ldr x15, [x28, #FN_SEEN_GEN]
    sub x15, x15, x17
    tbnz x15, #63, L_bank_direct_isb
L_bank_direct_jump:
    ldr x15, [x28, #FN_SCRATCH2]
    ldr x16, [x28, #FN_SCRATCH0]
    ldr x17, [x28, #FN_SCRATCH1]
    br x26
L_bank_direct_isb:
    str x17, [x28, #FN_SEEN_GEN]
    isb
    b L_bank_direct_jump
.p2align 3
L_bank_miss_target:
    .quad 0
L_bank_direct_target:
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

// A way out of translated code that names a word of it to the engine: handler(state, x16, x26), the
// symbols as FN_SYM spells them.
// Entry: x26 = target guest PC, x16 = the word, [x28, #FN_SCRATCH0] = guest x16,
// [x28, #FN_SCRATCH1] = guest x17.
.macro fn_site_trampoline name, handler
.p2align 2
.globl \name
\name:
    str x16, [x28, #FN_SCRATCH2]
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    ldr x1, [x28, #FN_SCRATCH2]
    mov x2, x26
    bl \handler
    mov x26, x0
    b L_fn_restore_and_go
.endm

// x16 = the direct branch to link (FN_BANK_DIRECT).
fn_site_trampoline FN_SYM(aarch64_shadow_direct_trampoline), FN_SYM(aarch64_shadow_resolve_direct)
// x16 = the entry word of an inline target site whose compare missed (FN_BANK_LEARN).
fn_site_trampoline FN_SYM(aarch64_shadow_learn_trampoline), FN_SYM(aarch64_shadow_resolve_learn)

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
    mov x26, x0
    b L_fn_restore_and_go

// Async signal delivery trampoline: host signal handler redirects PC here when
// interrupting a thread at an exact guest instruction boundary in shadow code.
// Entry: [x28, #FN_TRAP_ARG] = interrupted guest PC; all live guest regs intact.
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

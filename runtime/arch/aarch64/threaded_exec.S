// The threaded tier's library (refactor/32-no-jit.md, section 4.4; threaded.c): the code that
// touches guest state and guest memory on behalf of an operation. Everything between
// aarch64_threaded_code_begin and aarch64_threaded_code_end runs with x28 = the thread's
// AArch64ThreadState, so that a fault in it (a guest load or store, an instruction the host CPU
// refuses) is taken as one of translated code is: the engine finds the guest pc it stands for
// (engine/shadow/aarch64.c, aarch64_shadow_find), and a worker steers the thread to the async
// trampoline as it would from a bank. Nothing here is written at run time: it is signed code on a
// host that forbids writing code.
//
// - aarch64_threaded_exec runs one member of a family (threaded_families.h): `instruction; ret`,
//   the guest's instruction with its registers the library's fixed ones, which it loads from and
//   stores to a frame (FN_TFRAME_*), the guest's NZCV, FPCR and FPSR the host's around it.
// - aarch64_threaded_exec_hint runs a hint (HINT #imm: PAC's, BTI, YIELD, ...) with the guest's
//   x16, x17, x30 and SP (the host address of its stack, as translated code has it).
// - aarch64_threaded_load_delta reads the guarded chunk delta table without a guest register frame.
// - aarch64_threaded_cas*, aarch64_threaded_load_pair64: compare-and-swap and a 16-byte atomic read,
//   which the tier's exclusives and its LSE emulation are made of (decision 3 of the document:
//   LDXR/STXR as a CAS).

#include "shadow_abi.h"

.text

// Where the engine sends a thread that runs in the tier (threaded.h): the guest's registers into
// the state as every way out of translated code saves them (shadow_entry.S), then the tier's loop
// on the dispatch stack, until it leaves for translated code at the address the loop returns.
.p2align 2
.globl FN_SYM(aarch64_threaded_entry)
FN_SYM(aarch64_threaded_entry):
    str x16, [x28, #FN_SCRATCH0]
    str x17, [x28, #FN_SCRATCH1]
    fn_save_guest
    ldr x0, [x28, #FN_DISPATCH_SP]
    mov sp, x0
    mov x0, x28
    bl FN_SYM(aarch64_threaded_run)
    mov x26, x0
    b FN_SYM(aarch64_shadow_restore_and_go)

.p2align 4
.globl FN_SYM(aarch64_threaded_code_begin)
FN_SYM(aarch64_threaded_code_begin):

// void aarch64_threaded_exec(AArch64ThreadedFrame *frame, const void *entry, AArch64ThreadState *state)
.p2align 3
.globl FN_SYM(aarch64_threaded_exec)
FN_SYM(aarch64_threaded_exec):
    stp x29, x30, [sp, #-48]!
    mov x29, sp
    stp x19, x28, [sp, #16]
    mrs x9, fpcr
    str x9, [sp, #32]
    mov x19, x0
    mov x8, x1
    mov x28, x2
    add x9, x19, #FN_TFRAME_V
    ldp q0, q1, [x9, #0]
    ldp q2, q3, [x9, #32]
    ldp q4, q5, [x9, #64]
    ldp q6, q7, [x9, #96]
    ldp x9, x10, [x19, #FN_TFRAME_NZCV]
    ldr x11, [x19, #FN_TFRAME_FPSR]
    msr nzcv, x9
    msr fpcr, x10
    msr fpsr, x11
    ldp x2, x3, [x19, #(FN_TFRAME_X + 16)]
    ldp x4, x5, [x19, #(FN_TFRAME_X + 32)]
    ldp x6, x7, [x19, #(FN_TFRAME_X + 48)]
    blr x8
    stp x2, x3, [x19, #(FN_TFRAME_X + 16)]
    stp x4, x5, [x19, #(FN_TFRAME_X + 32)]
    stp x6, x7, [x19, #(FN_TFRAME_X + 48)]
    mrs x9, nzcv
    mrs x10, fpcr
    mrs x11, fpsr
    stp x9, x10, [x19, #FN_TFRAME_NZCV]
    str x11, [x19, #FN_TFRAME_FPSR]
    add x9, x19, #FN_TFRAME_V
    stp q0, q1, [x9, #0]
    stp q2, q3, [x9, #32]
    stp q4, q5, [x9, #64]
    stp q6, q7, [x9, #96]
    ldr x9, [sp, #32]
    msr fpcr, x9
    ldp x19, x28, [sp, #16]
    ldp x29, x30, [sp], #48
    ret

// void aarch64_threaded_exec_general(AArch64ThreadedFrame *frame, const void *entry,
//                                    AArch64ThreadState *state): the same for a member that reads and
// writes no SIMD&FP register, FPCR or FPSR (integer data processing, loads and stores of general
// registers): NZCV only.
.p2align 3
.globl FN_SYM(aarch64_threaded_exec_general)
FN_SYM(aarch64_threaded_exec_general):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x28, [sp, #16]
    mov x19, x0
    mov x8, x1
    mov x28, x2
    ldr x9, [x19, #FN_TFRAME_NZCV]
    msr nzcv, x9
    ldp x2, x3, [x19, #(FN_TFRAME_X + 16)]
    ldp x4, x5, [x19, #(FN_TFRAME_X + 32)]
    ldp x6, x7, [x19, #(FN_TFRAME_X + 48)]
    blr x8
    stp x2, x3, [x19, #(FN_TFRAME_X + 16)]
    stp x4, x5, [x19, #(FN_TFRAME_X + 32)]
    stp x6, x7, [x19, #(FN_TFRAME_X + 48)]
    mrs x9, nzcv
    str x9, [x19, #FN_TFRAME_NZCV]
    ldp x19, x28, [sp, #16]
    ldp x29, x30, [sp], #32
    ret

// void aarch64_threaded_exec_hint(uint64_t regs[4], const void *entry, AArch64ThreadState *state):
// regs are x16, x17, x30 and SP; the entry is `hint; br x15`.
.p2align 3
.globl FN_SYM(aarch64_threaded_exec_hint)
FN_SYM(aarch64_threaded_exec_hint):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x28, [sp, #16]
    mov x19, x0
    mov x8, x1
    mov x28, x2
    mov x9, sp
    ldp x16, x17, [x19]
    ldp x30, x10, [x19, #16]
    mov sp, x10
    adr x15, 1f
    br x8
1:  mov sp, x9
    stp x16, x17, [x19]
    str x30, [x19, #16]
    ldp x19, x28, [sp, #16]
    ldp x29, x30, [sp], #32
    ret

// uint64_t aarch64_threaded_load_delta(uintptr_t table, uint32_t index,
//                                     AArch64ThreadState *state)
.p2align 3
.globl FN_SYM(aarch64_threaded_load_delta)
FN_SYM(aarch64_threaded_load_delta):
    mov x9, x28
    mov x28, x2
    ldr x0, [x0, w1, uxtw #3]
    mov x28, x9
    ret

// uint64_t aarch64_threaded_casN(uintptr_t host, uint64_t expected, uint64_t desired,
//                                AArch64ThreadState *state): the old value; it was replaced when it
// equals `expected` (of N bits). Acquire and release.
.macro cas_routine name, load, store, reg, cmp
.p2align 3
.globl FN_SYM(\name)
FN_SYM(\name):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x28, [sp, #16]
    mov x28, x3
1:  \load \reg\()9, [x0]
    \cmp
    b.ne 2f
    \store w10, \reg\()2, [x0]
    cbnz w10, 1b
    b 3f
2:  clrex
3:  mov x0, x9
    ldr x28, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
.endm
cas_routine aarch64_threaded_cas8, ldaxrb, stlxrb, w, "cmp w9, w1, uxtb"
cas_routine aarch64_threaded_cas16, ldaxrh, stlxrh, w, "cmp w9, w1, uxth"
cas_routine aarch64_threaded_cas32, ldaxr, stlxr, w, "cmp w9, w1"
cas_routine aarch64_threaded_cas64, ldaxr, stlxr, x, "cmp x9, x1"

// void aarch64_threaded_cas128(uintptr_t host, const uint64_t expected[2], const uint64_t desired[2],
//                              uint64_t old[2], AArch64ThreadState *state)
.p2align 3
.globl FN_SYM(aarch64_threaded_cas128)
FN_SYM(aarch64_threaded_cas128):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x28, [sp, #16]
    mov x28, x4
    ldp x11, x12, [x1]
    ldp x13, x14, [x2]
1:  ldaxp x9, x10, [x0]
    cmp x9, x11
    ccmp x10, x12, #0, eq
    b.ne 2f
    stlxp w15, x13, x14, [x0]
    cbnz w15, 1b
    b 3f
2:  stlxp w15, x9, x10, [x0] // the pair must have been read at once: store it back unchanged
    cbnz w15, 1b
3:  stp x9, x10, [x3]
    ldr x28, [sp, #16]
    ldp x29, x30, [sp], #32
    ret

// void aarch64_threaded_load_pair64(uintptr_t host, uint64_t out[2], AArch64ThreadState *state):
// LDXP's single-copy atomic read of 16 bytes.
.p2align 3
.globl FN_SYM(aarch64_threaded_load_pair64)
FN_SYM(aarch64_threaded_load_pair64):
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x28, [sp, #16]
    mov x28, x2
    ldaxp x9, x10, [x0]
    clrex
    stp x9, x10, [x1]
    ldr x28, [sp, #16]
    ldp x29, x30, [sp], #32
    ret

// ---- The families (threaded_families.h) -----------------------------------------------------------

.macro tf_family name, base, s0, w0, s1, w1, s2, w2, s3, w3
.p2align 3
.globl \name
\name:
.set tf_i, 0
.rept (1 << (\w0 + \w1 + \w2 + \w3))
    .inst (\base) | ((tf_i & ((1 << \w0) - 1)) << \s0) | (((tf_i >> \w0) & ((1 << \w1) - 1)) << \s1) | (((tf_i >> (\w0 + \w1)) & ((1 << \w2) - 1)) << \s2) | (((tf_i >> (\w0 + \w1 + \w2)) & ((1 << \w3) - 1)) << \s3)
    ret
.set tf_i, tf_i + 1
.endr
.endm

#define TF(name, base, k0, k5, k16, k10, out, s0, w0, s1, w1, s2, w2, s3, w3) \
    tf_family FN_SYM(aarch64_tf_##name), base, s0, w0, s1, w1, s2, w2, s3, w3
#include "threaded_families.h"
#undef TF

// HINT #0..#127, each `hint; br x15` (aarch64_threaded_exec_hint).
.p2align 3
.globl FN_SYM(aarch64_tf_hint)
FN_SYM(aarch64_tf_hint):
.set tf_i, 0
.rept 128
    .inst 0xd503201f | (tf_i << 5)
    br x15
.set tf_i, tf_i + 1
.endr

.globl FN_SYM(aarch64_threaded_code_end)
FN_SYM(aarch64_threaded_code_end):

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

// FP/LR stack pairs and other integer pairs. Only the guest access may fault. Keep the old pair
// intact until LDP succeeds. SP writeback is done by the calling gadget.
.p2align 3
.globl FN_SYM(aarch64_threaded_push_frame)
FN_SYM(aarch64_threaded_push_frame):
    ldp x10, x11, [x1]
    mov x9, x28
    mov x28, x2
    stp x10, x11, [x0]
    mov x28, x9
    ret

.p2align 3
.globl FN_SYM(aarch64_threaded_pop_frame)
FN_SYM(aarch64_threaded_pop_frame):
    mov x9, x28
    mov x28, x2
    ldp x10, x11, [x0]
    mov x28, x9
    stp x10, x11, [x1]
    ret

// Vector copies, one guest instruction at a time. Only a guest access
// runs with x28 set to the state. Update the vector after a successful load.
.p2align 3
.globl FN_SYM(aarch64_threaded_read_q)
FN_SYM(aarch64_threaded_read_q):
    mov x9, x28
    mov x28, x2
    ldr q0, [x0]
    mov x28, x9
    str q0, [x1]
    ret

// Compare full groups within both pages. C supplied the first vector
// and committed its first LDRB. x4 points to the guest registers for
// the bytes, index or first base, optional second base, PC and NZCV.
// Return 16 after complete groups or the stop lane in the final pair.
.p2align 3
.globl FN_SYM(aarch64_threaded_compare_run)
FN_SYM(aarch64_threaded_compare_run):
    ldp x7, x8, [x4]
    ldp x10, x11, [x4, #16]
    ldp x12, x13, [x4, #32]
    ldr x14, [x12]
    ldr q0, [x2]
    mov x9, x28
    mov x28, x6
    mov x15, #0
    mov w17, #0x60000000
1:
    ldr q1, [x1, x15]
    cmeq v2.16b, v0.16b, v1.16b
    and v2.16b, v2.16b, v0.16b
    uminv b3, v2.16b
    fmov w16, s3
    cbz w16, 5f

    // All 16 pairs were equal and nonzero. Commit before polling or
    // touching the next pair, including the last CMP's Z and C flags.
    umov w16, v0.b[15]
    str x16, [x7]
    str x16, [x8]
    str x17, [x13]
    ldr x16, [x10]
    add x16, x16, #16
    cbz x11, 2f
    sub x16, x16, #1
    ldr x4, [x11]
    add x4, x4, #16
    str x4, [x11]
2:
    str x16, [x10]
    add x15, x15, #16
    ldr w4, [x5]
    cbnz w4, 4f
    cmp x15, x3
    b.hs 4f

    sub x4, x14, #4
    str x4, [x12]
    ldr q0, [x0, x15]
    umov w4, v0.b[0]
    str x4, [x7]
    cbz x11, 3f
    add x16, x16, #1
    str x16, [x10]
3:
    str x14, [x12]
    b 1b
4:
    mov x28, x9
    mov w0, #16
    ret
5:
    // Snapshot once. SHRN packs one nibble per byte, lowest lane first.
    stp q0, q1, [x2]
    cmeq v2.16b, v2.16b, #0
    shrn v2.8b, v2.8h, #4
    fmov x0, d2
    rbit x0, x0
    clz x0, x0
    lsr x0, x0, #2
    mov x28, x9
    ret

.p2align 3
.globl FN_SYM(aarch64_threaded_write_q)
FN_SYM(aarch64_threaded_write_q):
    ldr q0, [x1]
    mov x9, x28
    mov x28, x2
    str q0, [x0]
    mov x28, x9
    ret

// Same load PC throughout. Publish all vector and scalar results before
// polling or issuing another load.
.p2align 3
.globl FN_SYM(aarch64_threaded_zero_run)
FN_SYM(aarch64_threaded_zero_run):
    mov x9, x28
    mov x28, x7
    ldr x8, [x2]
1:
    ldr q0, [x0], #16
    add x8, x8, #16
    str x8, [x2]
    cmeq v0.16b, v0.16b, #0
    umaxv b1, v0.16b
    str q0, [x3]
    str q1, [x4]
    fmov w10, s1
    str x10, [x5]
    cbnz w10, 2f
    ldr w10, [x6]
    cbnz w10, 2f
    subs x1, x1, #1
    b.ne 1b
2:
    mov x28, x9
    ret

// Word scans. x2 lists the base, result, temporary, NZCV, optional
// length, mask or original end, and aligned end. Leave the last test's
// flags for the original branch, including when an interrupt is pending.
.p2align 3
.globl FN_SYM(aarch64_threaded_word_run)
FN_SYM(aarch64_threaded_word_run):
    mov x9, x28
    mov x28, x7
    ldp x10, x11, [x2]
    ldp x12, x13, [x2, #16]
    ldp x14, x15, [x2, #32]
    ldr x16, [x2, #48]
    ldr x17, [x10]
    ldr x15, [x15]
    ldr x16, [x16]
1:
    ldr x7, [x0], #8
    eor x7, x7, x4
    cmp w5, #2
    b.eq 2f
    add x8, x7, x3
    bic x7, x8, x7
    tst x7, #0x8080808080808080
    b 3f
2:
    sub x8, x3, x7
    orr x7, x8, x7
    bics xzr, x15, x7
3:
    str x7, [x11]
    str x8, [x12]
    mrs x2, nzcv
    str x2, [x13]
    b.ne 6f
    ldr w7, [x6]
    cbnz w7, 6f
    subs x1, x1, #1
    b.eq 6f
    add x17, x17, #8
    str x17, [x10]
    cbz w5, 1b
    cmp w5, #2
    b.eq 4f
    sub x8, x15, x17
    cmp x17, x16
    b 5f
4:
    ldr x8, [x14]
    sub x8, x8, #8
    cmp x8, #7
5:
    str x8, [x14]
    mrs x2, nzcv
    str x2, [x13]
    b 1b
6:
    mov x28, x9
    ret

// Counted compare, x2 points to the bases, count, bytes, PC and NZCV.
// x4 selects SUBS before the pointer increments. C supplies the second
// load PC and has already checked the count and both page boundaries.
.p2align 3
.globl FN_SYM(aarch64_threaded_counted)
FN_SYM(aarch64_threaded_counted):
    mov x9, x28
    mov x28, x7
    ldp x10, x11, [x2]
    ldp x12, x13, [x2, #16]
    ldp x14, x15, [x2, #32]
    ldr x2, [x2, #48]
    ldr x16, [x15]
    sub x17, x16, #8
    cbz w4, 1f
    add x17, x17, #4
1:
    str x17, [x15]
    // An 8-byte final group zeroes the upper lanes of both vectors.
    cmp x3, #8
    b.eq 6f
    ldr q0, [x0], #16
    b 7f
6:
    ldr d0, [x0]
7:
    umov w7, v0.b[0]
    str x7, [x13]
    ldr x8, [x12]
    cbnz w4, 2f
    sub x7, x8, #1
    str x7, [x12]
2:
    str x16, [x15]
    cmp x3, #8
    b.eq 6f
    ldr q1, [x1], #16
    b 7f
6:
    ldr d1, [x1]
7:
    eor v2.16b, v0.16b, v1.16b
    umaxv b3, v2.16b
    fmov w7, s3
    cbnz w7, 5f
    cmp x3, #8
    b.ne 6f
    umov w7, v1.b[7]
    sub x8, x8, #7
    b 7f
6:
    umov w7, v1.b[15]
    sub x8, x8, #15
7:
    str x7, [x14]
    str x7, [x13]
    subs x8, x8, #1
    str x8, [x12]
    mov w7, #0x60000000
    cbz w4, 3f
    str xzr, [x13]
    mrs x7, nzcv
3:
    str x7, [x2]
    ldr x7, [x10]
    ldr x8, [x11]
    cmp x3, #8
    b.ne 6f
    add x7, x7, #8
    add x8, x8, #8
    b 7f
6:
    add x7, x7, #16
    add x8, x8, #16
7:
    str x7, [x10]
    str x8, [x11]
    ldr w7, [x6]
    cbnz w7, 4f
    subs x3, x3, #16
    b.hi 1b
4:
    mov w0, #16
    mov x28, x9
    ret
5:
    stp q0, q1, [x5]
    cmeq v2.16b, v2.16b, #0
    not v2.16b, v2.16b
    shrn v2.8b, v2.8h, #4
    fmov x0, d2
    rbit x0, x0
    clz x0, x0
    lsr x0, x0, #2
    mov x28, x9
    ret

// The first LDR, SUBS and STR completed before entering this leaf.
// The two biases are valid throughout the remainder of this span.
.p2align 3
.globl FN_SYM(aarch64_threaded_copy_q_run)
FN_SYM(aarch64_threaded_copy_q_run):
    mov x9, x28
    mov x28, x6
    ldr x10, [x5]
    sub x11, x10, #8
    ldp x12, x13, [x7]
    ldp x14, x15, [x7, #16]
    ldr x16, [x12]
1:
    str x11, [x5]
    ldr q0, [x1], #16
    str q0, [x2]
    ldr x8, [x4]
    add x8, x8, #16
    str x8, [x4]
    subs x16, x16, #1
    mrs x17, nzcv
    str x16, [x12]
    str x17, [x13]
    str x10, [x5]
    str q0, [x0], #16
    ldr x8, [x3]
    add x8, x8, #16
    str x8, [x3]
    b.eq 2f
    ldr w8, [x14]
    cbnz w8, 2f
    subs x15, x15, #1
    b.ne 1b
2:
    mov x28, x9
    ret

// x7 = optional LoopControl, x8 = remaining groups. Commit SUBS
// before the B.HI back edge. A single unfused group has no SUBS.
.macro bulk_advance
    cbz x7, 9f
    ldp x13, x14, [x7]
    ldr x15, [x13]
    subs x15, x15, #64
    mrs x16, nzcv
    str x15, [x13]
    str x16, [x14]
    b.ls 9f
    subs x8, x8, #1
    b.eq 9f
    ldr x17, [x7, #16]
    ldr w17, [x17]
    cbnz w17, 9f
.endm

// ADD; DC ZVA; SUBS; B.HI. C has advanced the first base. Keep the
// actual DC ZVA instruction and its alignment and fault semantics.
.p2align 3
.globl FN_SYM(aarch64_threaded_zva_run)
FN_SYM(aarch64_threaded_zva_run):
    mov x9, x28
    mov x28, x3
    mov x7, x2
    ldr x8, [x7, #24]
1:
    dc zva, x0
    bulk_advance
    ldr x10, [x1]
    add x10, x10, #64
    str x10, [x1]
    add x0, x0, #64
    b 1b
9:
    mov x28, x9
    ret

// Two consecutive STP Qn,Qn. Commit writeback only after both stores.
.p2align 3
.globl FN_SYM(aarch64_threaded_fill64)
FN_SYM(aarch64_threaded_fill64):
    ldr q0, [x1]
    ldr x10, [x2]
    mov x9, x28
    mov x28, x3
    mov x7, x5
    cbz x7, 1f
    ldr x8, [x7, #24]
1:
    str x10, [x2]
    stp q0, q0, [x0]
    add x11, x10, #4
    str x11, [x2]
    stp q0, q0, [x0, #32]
    ldr x11, [x4]
    add x11, x11, #64
    str x11, [x4]
    bulk_advance
    add x0, x0, #64
    b 1b
9:
    mov x28, x9
    ret

// Four interleaved STP/LDP X pairs. The first STP already succeeded
// before resolving the source. x0/x1 point at the first destination/source
// pair, x2 at the eight guest registers, x3/x4 at the base registers,
// x5 at the second guest PC. Preserve ordering even for overlapping spans.
.macro next_access
    add x10, x10, #4
    str x10, [x5]
.endm
.p2align 3
.globl FN_SYM(aarch64_threaded_copy_pairs)
FN_SYM(aarch64_threaded_copy_pairs):
    ldr x10, [x5]
    mov x9, x28
    mov x28, x6
    cbz x7, 1f
    ldr x8, [x7, #24]
1:
    ldp x11, x12, [x1]
    stp x11, x12, [x2]
    next_access
    ldp x11, x12, [x2, #16]
    stp x11, x12, [x0, #16]
    next_access
    ldp x11, x12, [x1, #16]
    stp x11, x12, [x2, #16]
    next_access
    ldp x11, x12, [x2, #32]
    stp x11, x12, [x0, #32]
    next_access
    ldp x11, x12, [x1, #32]
    stp x11, x12, [x2, #32]
    next_access
    ldp x11, x12, [x2, #48]
    stp x11, x12, [x0, #48]
    ldr x11, [x3]
    add x11, x11, #64
    str x11, [x3]
    next_access
    ldp x11, x12, [x1, #48]
    stp x11, x12, [x2, #48]
    ldr x11, [x4]
    add x11, x11, #64
    str x11, [x4]
    bulk_advance
    add x0, x0, #64
    add x1, x1, #64
    sub x10, x10, #28
    str x10, [x5]
    ldp x11, x12, [x2]
    stp x11, x12, [x0]
    next_access
    b 1b
9:
    mov x28, x9
    ret

// Like load_delta, keep the caller's x28 in a volatile register across
// the guest access. Each leaf returns the zero-extended value in x0.
.macro read_routine name, load, reg
.p2align 3
.globl FN_SYM(\name)
FN_SYM(\name):
    mov x9, x28
    mov x28, x1
    \load \reg\()0, [x0]
    mov x28, x9
    ret
.endm
read_routine aarch64_threaded_load8, ldarb, w
read_routine aarch64_threaded_load16, ldarh, w
read_routine aarch64_threaded_load32, ldar, w
read_routine aarch64_threaded_load64, ldar, x

// Plain integer accesses. Keep their width and ordering, and do not
// borrow the guest's NZCV, FPCR or FPSR for an instruction that ignores them.
read_routine aarch64_threaded_read8, ldrb, w
read_routine aarch64_threaded_read16, ldrh, w
read_routine aarch64_threaded_read32, ldr, w
read_routine aarch64_threaded_read64, ldr, x

.macro write_routine name, store, reg
.p2align 3
.globl FN_SYM(\name)
FN_SYM(\name):
    mov x9, x28
    mov x28, x2
    \store \reg\()1, [x0]
    mov x28, x9
    ret
.endm
write_routine aarch64_threaded_write8, strb, w
write_routine aarch64_threaded_write16, strh, w
write_routine aarch64_threaded_write32, str, w
write_routine aarch64_threaded_write64, str, x

// uint64_t aarch64_threaded_casN(uintptr_t host, uint64_t expected, uint64_t desired,
//                                AArch64ThreadState *state): the old value; it was replaced when it
// equals `expected` (of N bits). Acquire and release.
.macro cas_routine name, load, store, reg, cmp
.p2align 3
.globl FN_SYM(\name)
FN_SYM(\name):
    mov x11, x28
    mov x28, x3
1:  \load \reg\()9, [x0]
    \cmp
    b.ne 2f
    \store w10, \reg\()2, [x0]
    cbnz w10, 1b
    b 3f
2:  clrex
3:  mov x0, x9
    mov x28, x11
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

// CMEQ Vd.16B,Vn.16B,#0; UMAXV Bm,Vd.16B; FMOV Wt,Sm.
// Only register data here, never a speculative guest load.
.p2align 3
.globl FN_SYM(aarch64_threaded_zero_mask)
FN_SYM(aarch64_threaded_zero_mask):
    ldr q0, [x0]
    cmeq v0.16b, v0.16b, #0
    umaxv b1, v0.16b
    str q0, [x1]
    str q1, [x2]
    fmov w0, s1
    ret

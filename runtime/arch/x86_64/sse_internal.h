#ifndef ELF_RUNTIME_ARCH_X86_64_SSE_INTERNAL_H
#define ELF_RUNTIME_ARCH_X86_64_SSE_INTERNAL_H

// What sse.c shares with avx.c: one 128-bit lane of an SSE operation, which the VEX forms run on
// each lane of their operands (refactor/37-ir.md, "AVX"), and the floating point of the
// operations AVX adds (FMA, F16C, the 32 comparison predicates).

#include "cpu_state.h"
#include "sse.h"

#include <stdint.h>

// One instruction's floating point: MXCSR as it was, and the flags its operations raise.
typedef struct {
    uint32_t mx;
    uint32_t flags;
    uint32_t outer; // the flags of the instruction's earlier operations, while one is running
} X86SseFp;

// SSE operation desc & 0xffff (with sse.h's flags of desc) on one lane: a is the first source, b
// the second, r what the destination becomes (it starts as a); blend_mask the mask of BLENDVxx
// (XMM0, or VEX's fourth operand). Returns whether r is written; *ret is what goes to a general
// register or RFLAGS. Floating point raises its flags into *fp.
int x86_sse_lane(X86CpuState *s, uint32_t desc, unsigned imm, uint8_t a[16], uint8_t b[16], uint8_t r[16],
                 const uint8_t *blend_mask, X86SseFp *fp, uint64_t *ret);

// CMPPS's predicate 0..31 (VEX's; SSE's are 0..7) on a and b of n bytes: true or false.
int x86_sse_compare(X86SseFp *fp, unsigned predicate, uint64_t a, uint64_t b, unsigned n);

// a * b + c of n bytes (4, 8) rounded once, with x86's NaN rules, DAZ, FTZ and flags. `negate_product`
// and `negate_addend` are FNMADD's and FMSUB's sign changes, applied before the operation (to the
// product and to c), not to a NaN's result.
uint64_t x86_sse_fma(X86SseFp *fp, uint64_t a, uint64_t b, uint64_t c, unsigned n, int negate_product,
                     int negate_addend);

// F16C: a binary16 to binary32 (exact), a binary32 to binary16 rounded by `rc` (0..3, MXCSR's encoding).
uint32_t x86_sse_half_to_single(X86SseFp *fp, uint16_t h);
uint16_t x86_sse_single_to_half(X86SseFp *fp, uint32_t f, unsigned rc);

#endif

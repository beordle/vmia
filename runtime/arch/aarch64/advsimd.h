#ifndef ELF_RUNTIME_ARCH_AARCH64_ADVSIMD_H
#define ELF_RUNTIME_ARCH_AARCH64_ADVSIMD_H

// What the AArch64 floating-point and Advanced SIMD instructions compute, for the IR's AArch64 front
// end (lift.c), whose helpers AARCH64_HELPER_FP_OP and AARCH64_HELPER_SIMD_OP call this for every
// such instruction the lifter does not lower to IR itself (refactor/56-host-emit.md, section 7,
// "AArch64 前端的浮点和 AdvSIMD").
//
// Exact as the Arm ARM's pseudocode gives it: FPCR's rounding mode (RMode), flush-to-zero (FZ) and
// default NaN (DN); the cumulative FPSR flags (IOC, DZC, OFC, UFC, IXC, IDC, and QC of the
// saturating integer instructions); tininess before rounding; the NaN rules (FPProcessNaNs: a
// signaling NaN first, then the operands in order); the estimate tables of FRECPE, FRSQRTE, URECPE
// and URSQRTE. FPCR.FZ16 is taken as 0. What needs a feature the CPU model of Linux programs never
// advertises (RDM, FHM, FCMA, JSCVT, BF16, I8MM, SHA512, SM3, SM4) is refused; so are FEAT_FP16's
// arithmetic, FEAT_DotProd and FEAT_SHA3 but where the caller says that the guest has them. The arithmetic is Berkeley SoftFloat's (third_party/softfloat3).

#include "cpu_state.h"

#include <stdint.h>

// The extensions of the caller's guest: a program of macOS's is built for processors that have all
// three and does not ask (AArch64LiftOptions.darwin); a Linux program sees them absent in its HWCAPs
// and its ID registers, and gets SIGILL.
enum {
    AARCH64_FEATURE_FP16 = 1u << 0,    // arithmetic on half precision, scalar and vector
    AARCH64_FEATURE_DOTPROD = 1u << 1, // SDOT, UDOT
    AARCH64_FEATURE_SHA3 = 1u << 2,    // EOR3, BCAX, RAX1, XAR
};

// Executes `insn` (an instruction of the "Data processing - scalar floating-point and Advanced
// SIMD" group, including the cryptographic extensions) on `s`. Returns 0, or 1 when the encoding is
// not one it executes (unallocated, or of a feature it does not implement): `s` is then unchanged.
// Whether it returns 1 depends only on `insn`'s encoding and `features`.
int aarch64_advsimd_exec(AArch64CpuState *s, uint32_t insn, unsigned features);

// FPToFixed and FixedToFP on a value, for a front end with conversions no AArch64 instruction makes
// (AArch32's VCVT between floating point and 16-bit fixed point, VCVTR's rounding by FPSCR; see
// arch/aarch32/vfp.c): the same computation as FCVTZS, SCVTF and their kin, with s->fpcr's FZ (and
// its rounding where asked) and the flags they raise added to s->fpsr. `esz` is the float's bytes (4
// or 8), `bits` the integer's (16, 32 or 64), `fbits` its fraction bits; `rounding` is FPCR.RMode's
// encoding (0 nearest, 1 +inf, 2 -inf, 3 zero), 4 to nearest with ties away (to integers only), or
// 5 FPCR's own mode. The integer comes back zero-extended from `bits`.
enum { AARCH64_ROUND_TIEAWAY = 4, AARCH64_ROUND_FPCR = 5 };
uint64_t aarch64_fp_to_fixed(AArch64CpuState *s, uint64_t v, unsigned esz, unsigned bits, unsigned fbits,
                             int is_unsigned, unsigned rounding);
uint64_t aarch64_fixed_to_fp(AArch64CpuState *s, uint64_t v, unsigned bits, unsigned fbits, int is_unsigned,
                             unsigned esz, unsigned rounding);

#endif

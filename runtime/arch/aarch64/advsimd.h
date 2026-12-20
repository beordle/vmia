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
// and URSQRTE. FPCR.AHP and FPCR.FZ16 are taken as 0, and what needs a feature the CPU model never
// advertises here (FEAT_FP16's arithmetic, dot product, RDM, FHM, FCMA, JSCVT, BF16, I8MM, SHA3,
// SHA512, SM3, SM4) is refused. The arithmetic is Berkeley SoftFloat's (third_party/softfloat3).

#include "cpu_state.h"

#include <stdint.h>

// Executes `insn` (an instruction of the "Data processing - scalar floating-point and Advanced
// SIMD" group, including the cryptographic extensions) on `s`. Returns 0, or 1 when the encoding is
// not one it executes (unallocated, or of a feature it does not implement): `s` is then unchanged.
// Its result depends only on `insn`'s encoding as to whether it returns 1.
int aarch64_advsimd_exec(AArch64CpuState *s, uint32_t insn);

#endif

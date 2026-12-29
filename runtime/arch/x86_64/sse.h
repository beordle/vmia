#ifndef ELF_RUNTIME_ARCH_X86_64_SSE_H
#define ELF_RUNTIME_ARCH_X86_64_SSE_H

// What the SSE instructions of x86-64-v2 (SSE to SSE4.2) compute, in standard C, for every tier of
// the IR (refactor/37-ir.md): the front end (lift_sse.c) turns an instruction that is not IR
// operations into one call of x86_sse_helper (scalar floating point in the compiled tiers: into
// IR operations behind guards, and this behind a CALL_IF where they do not hold), whose arguments name the operation, the destination register and where in the
// state the source operand is (an XMM register, or X86CpuState.xtmp where the instruction put a
// memory or general-register operand). The results do not depend on the host: floating point is
// SoftFloat's (third_party/softfloat3), rounded by MXCSR.RC, with x86's NaN rules, DAZ, FTZ and
// MXCSR's sticky exception flags, as the CPU has them (tests/linux/sse_float.c).
//
// Not modeled (refactor/37-ir.md, "SSE"): unmasked floating-point exceptions (#XM, SIGFPE): the
// result is the masked one, and the flag is set; RCPPS, RCPSS, RSQRTPS and RSQRTSS give the exact
// quotient rounded, not a CPU's 12-bit approximation.

#include "../ir/ir.h"

#include <stdint.h>

#define X86_SSE_OPS(X)                                                                                         \
    X(MOV128) X(MOVSS_LOAD) X(MOVSS_REG) X(MOVSD_LOAD) X(MOVSD_REG) X(MOVD_ZX) X(MOVQ_ZX) X(MOVLO64) X(MOVHI64)  \
    X(MOVHLPS) X(MOVDDUP) X(MOVSHDUP) X(MOVSLDUP)                                                              \
    X(AND) X(ANDN) X(OR) X(XOR)                                                                                \
    X(PADDB) X(PADDW) X(PADDD) X(PADDQ) X(PSUBB) X(PSUBW) X(PSUBD) X(PSUBQ)                                    \
    X(PADDSB) X(PADDSW) X(PADDUSB) X(PADDUSW) X(PSUBSB) X(PSUBSW) X(PSUBUSB) X(PSUBUSW)                        \
    X(PCMPEQB) X(PCMPEQW) X(PCMPEQD) X(PCMPEQQ) X(PCMPGTB) X(PCMPGTW) X(PCMPGTD) X(PCMPGTQ)                    \
    X(PMINUB) X(PMINUW) X(PMINUD) X(PMINSB) X(PMINSW) X(PMINSD)                                                \
    X(PMAXUB) X(PMAXUW) X(PMAXUD) X(PMAXSB) X(PMAXSW) X(PMAXSD)                                                \
    X(PAVGB) X(PAVGW) X(PMULLW) X(PMULLD) X(PMULHW) X(PMULHUW) X(PMULUDQ) X(PMULDQ) X(PMADDWD)                 \
    X(PMADDUBSW) X(PMULHRSW) X(PSADBW) X(PABSB) X(PABSW) X(PABSD) X(PSIGNB) X(PSIGNW) X(PSIGND)                \
    X(PHADDW) X(PHADDD) X(PHADDSW) X(PHSUBW) X(PHSUBD) X(PHSUBSW) X(PHMINPOSUW)                                \
    X(PSLLW) X(PSLLD) X(PSLLQ) X(PSRLW) X(PSRLD) X(PSRLQ) X(PSRAW) X(PSRAD)                                    \
    X(PSLLWI) X(PSLLDI) X(PSLLQI) X(PSRLWI) X(PSRLDI) X(PSRLQI) X(PSRAWI) X(PSRADI) X(PSLLDQ) X(PSRLDQ)        \
    X(PUNPCKLBW) X(PUNPCKLWD) X(PUNPCKLDQ) X(PUNPCKLQDQ) X(PUNPCKHBW) X(PUNPCKHWD) X(PUNPCKHDQ) X(PUNPCKHQDQ)  \
    X(PACKSSWB) X(PACKSSDW) X(PACKUSWB) X(PACKUSDW)                                                            \
    X(PSHUFD) X(PSHUFLW) X(PSHUFHW) X(SHUFPS) X(SHUFPD) X(PSHUFB) X(PALIGNR) X(PBLENDW) X(BLENDPS) X(BLENDPD)  \
    X(PBLENDVB) X(BLENDVPS) X(BLENDVPD) X(INSERTPS) X(PINSRB) X(PINSRW) X(PINSRD) X(PINSRQ)                    \
    X(PMOVSXBW) X(PMOVSXBD) X(PMOVSXBQ) X(PMOVSXWD) X(PMOVSXWQ) X(PMOVSXDQ)                                    \
    X(PMOVZXBW) X(PMOVZXBD) X(PMOVZXBQ) X(PMOVZXWD) X(PMOVZXWQ) X(PMOVZXDQ) X(MPSADBW)                         \
    X(PEXTRB) X(PEXTRW) X(PEXTRD) X(PEXTRQ) X(EXTRACTPS) X(PMOVMSKB) X(MOVMSKPS) X(MOVMSKPD) X(MOVD_OUT)       \
    X(MOVQ_OUT) X(PTEST)                                                                                       \
    X(ADDPS) X(ADDPD) X(ADDSS) X(ADDSD) X(SUBPS) X(SUBPD) X(SUBSS) X(SUBSD) X(MULPS) X(MULPD) X(MULSS) X(MULSD) \
    X(DIVPS) X(DIVPD) X(DIVSS) X(DIVSD) X(MINPS) X(MINPD) X(MINSS) X(MINSD) X(MAXPS) X(MAXPD) X(MAXSS) X(MAXSD) \
    X(SQRTPS) X(SQRTPD) X(SQRTSS) X(SQRTSD) X(RCPPS) X(RCPSS) X(RSQRTPS) X(RSQRTSS)                            \
    X(CMPPS) X(CMPPD) X(CMPSS) X(CMPSD) X(ADDSUBPS) X(ADDSUBPD) X(HADDPS) X(HADDPD) X(HSUBPS) X(HSUBPD)        \
    X(ROUNDPS) X(ROUNDPD) X(ROUNDSS) X(ROUNDSD) X(DPPS) X(DPPD)                                                \
    X(CVTPS2PD) X(CVTPD2PS) X(CVTDQ2PS) X(CVTPS2DQ) X(CVTTPS2DQ) X(CVTDQ2PD) X(CVTPD2DQ) X(CVTTPD2DQ)          \
    X(CVTSS2SD) X(CVTSD2SS) X(CVTSI2SS) X(CVTSI2SD) X(CVTSS2SI) X(CVTTSS2SI) X(CVTSD2SI) X(CVTTSD2SI)          \
    X(UCOMISS) X(COMISS) X(UCOMISD) X(COMISD) X(CRC32) X(LDMXCSR)                                              \
    X(PCMPESTRM) X(PCMPESTRI) X(PCMPISTRM) X(PCMPISTRI)                                                        \
    X(AESENC) X(AESENCLAST) X(AESDEC) X(AESDECLAST) X(AESIMC) X(AESKEYGENASSIST) X(PCLMULQDQ)                  \
    X(PERMILPS) X(PERMILPD) X(PERMILPSI) X(PERMILPDI) X(PSLLVD) X(PSLLVQ) X(PSRLVD) X(PSRLVQ) X(PSRAVD)        \
    X(PBLENDD) X(CVTPH2PS) X(CVTPS2PH) X(FMA) X(MMX_ENTER)

typedef enum {
#define X86_SSE_ENUM(name) X86_SSE_##name,
    X86_SSE_OPS(X86_SSE_ENUM)
#undef X86_SSE_ENUM
    X86_SSE_OP_COUNT,
} X86SseOp;

// The helper's first argument: the operation, the destination register, and flags. The register
// is an XMM register (0..15), or for the VEX forms of 256 bits (lift_avx.c) a register of the
// state's 16-byte slots counted as XMM registers are (X86_SLOT_XMM: 22 + r the upper half of YMMr,
// X86_SSE_REG_XTMP xtmp).
enum {
    X86_SSE_DST_SHIFT = 16,
    X86_SSE_DST_MASK = 0xff,
    X86_SSE_W = 1u << 24,      // REX.W: a 64-bit integer operand (CVTSI2SD, CVTSD2SI, PEXTRQ, ...)
    X86_SSE_MEMORY = 1u << 25, // the source came from memory (INSERTPS ignores its source lane then)
    X86_SSE_MMX = 1u << 26,    // 64-bit MMX register (MM0..MM7 in X86_FX_ST)
    // A VEX form (lift_avx.c): CMPPS and the like take predicates 0..31, and the third operand
    // (BLENDVPS's mask, FMA's other source) is at X86_SLOT_VEX_THIRD, not XMM0.
    X86_SSE_VEX = 1u << 27,
    X86_SSE_HIGH = 1u << 28, // VEX: the upper 128 bits: the third operand is at X86_SLOT_VEX_THIRD + 16
};

// FMA's imm: which of the three forms (132, 213, 231), what it computes, the operands' size.
enum {
    X86_FMA_132 = 0, X86_FMA_213 = 1, X86_FMA_231 = 2, X86_FMA_ORDER = 3,
    X86_FMA_MADD = 0 << 2, X86_FMA_MSUB = 1 << 2, X86_FMA_NMADD = 2 << 2, X86_FMA_NMSUB = 3 << 2,
    X86_FMA_MADDSUB = 4 << 2, X86_FMA_MSUBADD = 5 << 2, X86_FMA_KIND = 7 << 2,
    X86_FMA_DOUBLE = 1 << 5, X86_FMA_SCALAR = 1 << 6,
};

// x86_sse_helper(state, op | dst << X86_SSE_DST_SHIFT | flags, source's offset in the state, imm8):
// writes the destination register where the operation has one, and returns what goes to a general
// register (PEXTRW, CVTSD2SI, ...), the flags as RFLAGS bits (COMISS, PTEST), or 0.
extern const IrHelper x86_sse_helper;
// x86_sse_helper(state, desc | imm8 << 32, source's offset): the exact path behind the front end's
// fast floating point (lift_sse.c, refactor/37-ir.md "SSE"), called by CALL_IF.
extern const IrHelper x86_sse_exact_helper;

const char *x86_sse_op_name(X86SseOp op);

#endif

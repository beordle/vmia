// The SSE and MMX instructions of x86-64-v2 (MMX, SSE to SSE4.2 including PCMPxSTRx) in the
// IR (lift_internal.h). Moves, logic, lane extractions and the lane operations the IR has are IR
// operations, scalar floating point is the IR's on a guarded fast path with SoftFloat behind it
// (below, "Without the helper"); everything else is one call of x86_sse_helper (sse.h), with the
// source in an XMM/MM register or put into X86CpuState.xtmp after its load. A legacy SSE instruction with a 16-byte memory operand faults
// on an unaligned one unless it is one of the unaligned moves (IR_MEM_ALIGNED). MMX (the forms
// without a 66 prefix) operates on the 64-bit MM0..MM7 slots in FXSAVE.

#include "lift_internal.h"
#include "sse.h"

#include <string.h>

enum {
    K_RM,        // XMM register (ModRM.reg) op= XMM register or memory (ModRM.rm)
    K_STORE,     // a move of XMM register (ModRM.reg) to memory, or between registers (regop)
    K_GPR_OUT,   // general register (ModRM.reg) = op of XMM register or memory
    K_GPR_IN,    // XMM register op= general register or memory
    K_FLAGS,     // RFLAGS = op of XMM register and XMM register or memory
    K_SHIFT_IMM, // 66 0F 71, 72, 73
};

enum {
    E_ALIGNED = 1,  // a 16-byte memory operand must be aligned
    E_MEM_ONLY = 2, // the register form is not this instruction
    E_REG_ONLY = 4,
    E_IMM = 8,
    E_HIGH = 16,   // K_STORE: the high 8 bytes
    E_W_SIZE = 32, // K_GPR_IN, K_GPR_OUT: 4 or 8 bytes by REX.W
    E_MMX = 64,    // 64-bit MMX register (MM0..MM7 in X86_FX_ST)
    E_VEX = 128,   // only in VEX encoding (AVX, AVX2, F16C)
};

typedef struct {
    uint8_t map, opcode, pp, kind, msize, flags;
    uint16_t op, regop; // regop: the operation of the register form, where it differs (0: op)
} Entry;

enum { N = X86_PP_NONE, P = X86_PP_66, S = X86_PP_F3, D = X86_PP_F2 };
#define O(name) X86_SSE_##name
#define A E_ALIGNED
#define RM(map, opc, pp, name, msize, flags) {map, opc, pp, K_RM, msize, flags, O(name), 0}
#define RM2(map, opc, pp, name, msize, flags, regname) {map, opc, pp, K_RM, msize, flags, O(name), O(regname)}
// The integer instructions of 66 0F, 66 0F 38: 16-byte aligned memory operands.
#define I1(opc, name) RM(1, opc, P, name, 16, A)
#define I2(opc, name) RM(2, opc, P, name, 16, A)
#define M1(opc, name) RM(1, opc, N, name, 8, E_MMX)
#define M2(opc, name) RM(2, opc, N, name, 8, E_MMX)
// ps, pd, ss, sd of one opcode.
#define FP(opc, base)                                                                                                \
    RM(1, opc, N, base##PS, 16, A), RM(1, opc, P, base##PD, 16, A), RM(1, opc, S, base##SS, 4, 0),                  \
        RM(1, opc, D, base##SD, 8, 0)

static const Entry entries[] = {
    RM(1, 0x10, N, MOV128, 16, 0), RM(1, 0x10, P, MOV128, 16, 0),
    RM2(1, 0x10, S, MOVSS_LOAD, 4, 0, MOVSS_REG), RM2(1, 0x10, D, MOVSD_LOAD, 8, 0, MOVSD_REG),
    {1, 0x11, N, K_STORE, 16, 0, O(MOV128), 0}, {1, 0x11, P, K_STORE, 16, 0, O(MOV128), 0},
    {1, 0x11, S, K_STORE, 4, 0, O(MOVSS_REG), 0}, {1, 0x11, D, K_STORE, 8, 0, O(MOVSD_REG), 0},
    RM2(1, 0x12, N, MOVLO64, 8, 0, MOVHLPS), RM(1, 0x12, P, MOVLO64, 8, E_MEM_ONLY),
    RM(1, 0x12, S, MOVSLDUP, 16, A), RM(1, 0x12, D, MOVDDUP, 8, 0),
    {1, 0x13, N, K_STORE, 8, E_MEM_ONLY, 0, 0}, {1, 0x13, P, K_STORE, 8, E_MEM_ONLY, 0, 0},
    RM(1, 0x14, N, PUNPCKLDQ, 16, A), RM(1, 0x14, P, PUNPCKLQDQ, 16, A),
    RM(1, 0x15, N, PUNPCKHDQ, 16, A), RM(1, 0x15, P, PUNPCKHQDQ, 16, A),
    RM(1, 0x16, N, MOVHI64, 8, 0), RM(1, 0x16, P, MOVHI64, 8, E_MEM_ONLY), RM(1, 0x16, S, MOVSHDUP, 16, A),
    {1, 0x17, N, K_STORE, 8, E_MEM_ONLY | E_HIGH, 0, 0}, {1, 0x17, P, K_STORE, 8, E_MEM_ONLY | E_HIGH, 0, 0},
    RM(1, 0x28, N, MOV128, 16, A), RM(1, 0x28, P, MOV128, 16, A),
    {1, 0x29, N, K_STORE, 16, A, O(MOV128), 0}, {1, 0x29, P, K_STORE, 16, A, O(MOV128), 0},
    {1, 0x2a, S, K_GPR_IN, 4, E_W_SIZE, O(CVTSI2SS), 0}, {1, 0x2a, D, K_GPR_IN, 4, E_W_SIZE, O(CVTSI2SD), 0},
    {1, 0x2b, N, K_STORE, 16, A | E_MEM_ONLY, 0, 0}, {1, 0x2b, P, K_STORE, 16, A | E_MEM_ONLY, 0, 0},
    {1, 0x2c, S, K_GPR_OUT, 4, E_W_SIZE, O(CVTTSS2SI), 0}, {1, 0x2c, D, K_GPR_OUT, 8, E_W_SIZE, O(CVTTSD2SI), 0},
    {1, 0x2d, S, K_GPR_OUT, 4, E_W_SIZE, O(CVTSS2SI), 0}, {1, 0x2d, D, K_GPR_OUT, 8, E_W_SIZE, O(CVTSD2SI), 0},
    {1, 0x2e, N, K_FLAGS, 4, 0, O(UCOMISS), 0}, {1, 0x2e, P, K_FLAGS, 8, 0, O(UCOMISD), 0},
    {1, 0x2f, N, K_FLAGS, 4, 0, O(COMISS), 0}, {1, 0x2f, P, K_FLAGS, 8, 0, O(COMISD), 0},
    {1, 0x50, N, K_GPR_OUT, 16, E_REG_ONLY, O(MOVMSKPS), 0}, {1, 0x50, P, K_GPR_OUT, 16, E_REG_ONLY, O(MOVMSKPD), 0},
    FP(0x51, SQRT),
    RM(1, 0x52, N, RSQRTPS, 16, A), RM(1, 0x52, S, RSQRTSS, 4, 0),
    RM(1, 0x53, N, RCPPS, 16, A), RM(1, 0x53, S, RCPSS, 4, 0),
    RM(1, 0x54, N, AND, 16, A), RM(1, 0x54, P, AND, 16, A), RM(1, 0x55, N, ANDN, 16, A), RM(1, 0x55, P, ANDN, 16, A),
    RM(1, 0x56, N, OR, 16, A), RM(1, 0x56, P, OR, 16, A), RM(1, 0x57, N, XOR, 16, A), RM(1, 0x57, P, XOR, 16, A),
    FP(0x58, ADD), FP(0x59, MUL), FP(0x5c, SUB), FP(0x5d, MIN), FP(0x5e, DIV), FP(0x5f, MAX),
    RM(1, 0x5a, N, CVTPS2PD, 8, 0), RM(1, 0x5a, P, CVTPD2PS, 16, A), RM(1, 0x5a, S, CVTSS2SD, 4, 0),
    RM(1, 0x5a, D, CVTSD2SS, 8, 0),
    RM(1, 0x5b, N, CVTDQ2PS, 16, A), RM(1, 0x5b, P, CVTPS2DQ, 16, A), RM(1, 0x5b, S, CVTTPS2DQ, 16, A),
    I1(0x60, PUNPCKLBW), I1(0x61, PUNPCKLWD), I1(0x62, PUNPCKLDQ), I1(0x63, PACKSSWB), I1(0x64, PCMPGTB),
    I1(0x65, PCMPGTW), I1(0x66, PCMPGTD), I1(0x67, PACKUSWB), I1(0x68, PUNPCKHBW), I1(0x69, PUNPCKHWD),
    I1(0x6a, PUNPCKHDQ), I1(0x6b, PACKSSDW), I1(0x6c, PUNPCKLQDQ), I1(0x6d, PUNPCKHQDQ),
    {1, 0x6e, P, K_GPR_IN, 4, E_W_SIZE, O(MOVD_ZX), 0},
    RM(1, 0x6f, P, MOV128, 16, A), RM(1, 0x6f, S, MOV128, 16, 0),
    RM(1, 0x70, P, PSHUFD, 16, A | E_IMM), RM(1, 0x70, D, PSHUFLW, 16, A | E_IMM), RM(1, 0x70, S, PSHUFHW, 16, A | E_IMM),
    {1, 0x71, P, K_SHIFT_IMM, 16, E_REG_ONLY | E_IMM, 0, 0}, {1, 0x72, P, K_SHIFT_IMM, 16, E_REG_ONLY | E_IMM, 0, 0},
    {1, 0x73, P, K_SHIFT_IMM, 16, E_REG_ONLY | E_IMM, 0, 0},
    I1(0x74, PCMPEQB), I1(0x75, PCMPEQW), I1(0x76, PCMPEQD),
    RM(1, 0x7c, P, HADDPD, 16, A), RM(1, 0x7c, D, HADDPS, 16, A), RM(1, 0x7d, P, HSUBPD, 16, A), RM(1, 0x7d, D, HSUBPS, 16, A),
    RM(1, 0x7e, S, MOVQ_ZX, 8, 0),
    {1, 0x7f, P, K_STORE, 16, A, O(MOV128), 0}, {1, 0x7f, S, K_STORE, 16, 0, O(MOV128), 0},
    RM(1, 0xc2, N, CMPPS, 16, A | E_IMM), RM(1, 0xc2, P, CMPPD, 16, A | E_IMM), RM(1, 0xc2, S, CMPSS, 4, E_IMM),
    RM(1, 0xc2, D, CMPSD, 8, E_IMM),
    {1, 0xc5, P, K_GPR_OUT, 16, E_REG_ONLY | E_IMM, O(PEXTRW), 0},
    RM(1, 0xc6, N, SHUFPS, 16, A | E_IMM), RM(1, 0xc6, P, SHUFPD, 16, A | E_IMM),
    RM(1, 0xd0, P, ADDSUBPD, 16, A), RM(1, 0xd0, D, ADDSUBPS, 16, A),
    I1(0xd1, PSRLW), I1(0xd2, PSRLD), I1(0xd3, PSRLQ), I1(0xd4, PADDQ), I1(0xd5, PMULLW),
    {1, 0xd6, P, K_STORE, 8, 0, O(MOVQ_ZX), 0},
    {1, 0xd7, P, K_GPR_OUT, 16, E_REG_ONLY, O(PMOVMSKB), 0},
    I1(0xd8, PSUBUSB), I1(0xd9, PSUBUSW), I1(0xda, PMINUB), I1(0xdb, AND), I1(0xdc, PADDUSB), I1(0xdd, PADDUSW),
    I1(0xde, PMAXUB), I1(0xdf, ANDN), I1(0xe0, PAVGB), I1(0xe1, PSRAW), I1(0xe2, PSRAD), I1(0xe3, PAVGW),
    I1(0xe4, PMULHUW), I1(0xe5, PMULHW),
    RM(1, 0xe6, P, CVTTPD2DQ, 16, A), RM(1, 0xe6, S, CVTDQ2PD, 8, 0), RM(1, 0xe6, D, CVTPD2DQ, 16, A),
    {1, 0xe7, P, K_STORE, 16, A | E_MEM_ONLY, 0, 0},
    I1(0xe8, PSUBSB), I1(0xe9, PSUBSW), I1(0xea, PMINSW), I1(0xeb, OR), I1(0xec, PADDSB), I1(0xed, PADDSW),
    I1(0xee, PMAXSW), I1(0xef, XOR),
    RM(1, 0xf0, D, MOV128, 16, E_MEM_ONLY),
    I1(0xf1, PSLLW), I1(0xf2, PSLLD), I1(0xf3, PSLLQ), I1(0xf4, PMULUDQ), I1(0xf5, PMADDWD), I1(0xf6, PSADBW),
    I1(0xf8, PSUBB), I1(0xf9, PSUBW), I1(0xfa, PSUBD), I1(0xfb, PSUBQ), I1(0xfc, PADDB), I1(0xfd, PADDW),
    I1(0xfe, PADDD),
    I2(0x00, PSHUFB), I2(0x01, PHADDW), I2(0x02, PHADDD), I2(0x03, PHADDSW), I2(0x04, PMADDUBSW), I2(0x05, PHSUBW),
    I2(0x06, PHSUBD), I2(0x07, PHSUBSW), I2(0x08, PSIGNB), I2(0x09, PSIGNW), I2(0x0a, PSIGND), I2(0x0b, PMULHRSW),
    I2(0x10, PBLENDVB), I2(0x14, BLENDVPS), I2(0x15, BLENDVPD),
    {2, 0x17, P, K_FLAGS, 16, A, O(PTEST), 0},
    I2(0x1c, PABSB), I2(0x1d, PABSW), I2(0x1e, PABSD),
    RM(2, 0x20, P, PMOVSXBW, 8, 0), RM(2, 0x21, P, PMOVSXBD, 4, 0), RM(2, 0x22, P, PMOVSXBQ, 2, 0),
    RM(2, 0x23, P, PMOVSXWD, 8, 0), RM(2, 0x24, P, PMOVSXWQ, 4, 0), RM(2, 0x25, P, PMOVSXDQ, 8, 0),
    I2(0x28, PMULDQ), I2(0x29, PCMPEQQ), RM(2, 0x2a, P, MOV128, 16, A | E_MEM_ONLY), I2(0x2b, PACKUSDW),
    RM(2, 0x30, P, PMOVZXBW, 8, 0), RM(2, 0x31, P, PMOVZXBD, 4, 0), RM(2, 0x32, P, PMOVZXBQ, 2, 0),
    RM(2, 0x33, P, PMOVZXWD, 8, 0), RM(2, 0x34, P, PMOVZXWQ, 4, 0), RM(2, 0x35, P, PMOVZXDQ, 8, 0),
    I2(0x37, PCMPGTQ), I2(0x38, PMINSB), I2(0x39, PMINSD), I2(0x3a, PMINUW), I2(0x3b, PMINUD), I2(0x3c, PMAXSB),
    I2(0x3d, PMAXSD), I2(0x3e, PMAXUW), I2(0x3f, PMAXUD), I2(0x40, PMULLD), I2(0x41, PHMINPOSUW),
    RM(3, 0x08, P, ROUNDPS, 16, A | E_IMM), RM(3, 0x09, P, ROUNDPD, 16, A | E_IMM), RM(3, 0x0a, P, ROUNDSS, 4, E_IMM),
    RM(3, 0x0b, P, ROUNDSD, 8, E_IMM), RM(3, 0x0c, P, BLENDPS, 16, A | E_IMM), RM(3, 0x0d, P, BLENDPD, 16, A | E_IMM),
    RM(3, 0x0e, P, PBLENDW, 16, A | E_IMM), RM(3, 0x0f, P, PALIGNR, 16, A | E_IMM),
    {3, 0x20, P, K_GPR_IN, 1, E_IMM, O(PINSRB), 0}, RM(3, 0x21, P, INSERTPS, 4, E_IMM),
    {3, 0x22, P, K_GPR_IN, 4, E_IMM | E_W_SIZE, O(PINSRD), 0},
    {1, 0xc4, P, K_GPR_IN, 2, E_IMM, O(PINSRW), 0},
    RM(3, 0x40, P, DPPS, 16, A | E_IMM), RM(3, 0x41, P, DPPD, 16, A | E_IMM), RM(3, 0x42, P, MPSADBW, 16, A | E_IMM),
    // SSE4.2 packed string instructions explicitly allow unaligned memory operands (no #GP on unaligned m128).
    {3, 0x60, P, K_FLAGS, 16, E_IMM, O(PCMPESTRM), 0}, {3, 0x61, P, K_FLAGS, 16, E_IMM, O(PCMPESTRI), 0},
    {3, 0x62, P, K_FLAGS, 16, E_IMM, O(PCMPISTRM), 0}, {3, 0x63, P, K_FLAGS, 16, E_IMM, O(PCMPISTRI), 0},
    // AES-NI, PCLMULQDQ
    I2(0xdb, AESIMC), I2(0xdc, AESENC), I2(0xdd, AESENCLAST), I2(0xde, AESDEC), I2(0xdf, AESDECLAST),
    RM(3, 0x44, P, PCLMULQDQ, 16, A | E_IMM), RM(3, 0xdf, P, AESKEYGENASSIST, 16, A | E_IMM),
    // VEX only: VPERMILPS/PD, the variable shifts (W1: of quadwords), VCVTPH2PS, VPBLENDD
    RM(2, 0x0c, P, PERMILPS, 16, E_VEX), RM(2, 0x0d, P, PERMILPD, 16, E_VEX), RM(2, 0x13, P, CVTPH2PS, 8, E_VEX),
    RM(2, 0x45, P, PSRLVD, 16, E_VEX), RM(2, 0x46, P, PSRAVD, 16, E_VEX), RM(2, 0x47, P, PSLLVD, 16, E_VEX),
    RM(3, 0x02, P, PBLENDD, 16, E_VEX | E_IMM), RM(3, 0x04, P, PERMILPSI, 16, E_VEX | E_IMM),
    RM(3, 0x05, P, PERMILPDI, 16, E_VEX | E_IMM),
    // MMX (without 66 prefix, 64-bit MM0..MM7)
    RM(1, 0x60, N, PUNPCKLBW, 4, E_MMX), RM(1, 0x61, N, PUNPCKLWD, 4, E_MMX), RM(1, 0x62, N, PUNPCKLDQ, 4, E_MMX),
    M1(0x63, PACKSSWB), M1(0x64, PCMPGTB), M1(0x65, PCMPGTW), M1(0x66, PCMPGTD), M1(0x67, PACKUSWB),
    M1(0x68, PUNPCKHBW), M1(0x69, PUNPCKHWD), M1(0x6a, PUNPCKHDQ), M1(0x6b, PACKSSDW),
    {1, 0x6e, N, K_GPR_IN, 4, E_W_SIZE | E_MMX, O(MOVD_ZX), 0},
    M1(0x6f, MOVQ_ZX),
    RM(1, 0x70, N, PSHUFLW, 8, E_MMX | E_IMM),
    {1, 0x71, N, K_SHIFT_IMM, 8, E_REG_ONLY | E_IMM | E_MMX, 0, 0},
    {1, 0x72, N, K_SHIFT_IMM, 8, E_REG_ONLY | E_IMM | E_MMX, 0, 0},
    {1, 0x73, N, K_SHIFT_IMM, 8, E_REG_ONLY | E_IMM | E_MMX, 0, 0},
    M1(0x74, PCMPEQB), M1(0x75, PCMPEQW), M1(0x76, PCMPEQD),
    {1, 0x7f, N, K_STORE, 8, E_MMX, O(MOVQ_ZX), 0},
    {1, 0xc4, N, K_GPR_IN, 2, E_IMM | E_MMX, O(PINSRW), 0},
    {1, 0xc5, N, K_GPR_OUT, 8, E_REG_ONLY | E_IMM | E_MMX, O(PEXTRW), 0},
    M1(0xd1, PSRLW), M1(0xd2, PSRLD), M1(0xd3, PSRLQ), M1(0xd4, PADDQ), M1(0xd5, PMULLW),
    {1, 0xd7, N, K_GPR_OUT, 8, E_REG_ONLY | E_MMX, O(PMOVMSKB), 0},
    M1(0xd8, PSUBUSB), M1(0xd9, PSUBUSW), M1(0xda, PMINUB), M1(0xdb, AND), M1(0xdc, PADDUSB), M1(0xdd, PADDUSW),
    M1(0xde, PMAXUB), M1(0xdf, ANDN), M1(0xe0, PAVGB), M1(0xe1, PSRAW), M1(0xe2, PSRAD), M1(0xe3, PAVGW),
    M1(0xe4, PMULHUW), M1(0xe5, PMULHW),
    {1, 0xe7, N, K_STORE, 8, E_MEM_ONLY | E_MMX, O(MOVQ_ZX), 0},
    M1(0xe8, PSUBSB), M1(0xe9, PSUBSW), M1(0xea, PMINSW), M1(0xeb, OR), M1(0xec, PADDSB), M1(0xed, PADDSW),
    M1(0xee, PMAXSW), M1(0xef, XOR),
    M1(0xf1, PSLLW), M1(0xf2, PSLLD), M1(0xf3, PSLLQ), M1(0xf4, PMULUDQ), M1(0xf5, PMADDWD), M1(0xf6, PSADBW),
    M1(0xf8, PSUBB), M1(0xf9, PSUBW), M1(0xfa, PSUBD), M1(0xfb, PSUBQ), M1(0xfc, PADDB), M1(0xfd, PADDW),
    M1(0xfe, PADDD),
    M2(0x00, PSHUFB), M2(0x01, PHADDW), M2(0x02, PHADDD), M2(0x03, PHADDSW), M2(0x04, PMADDUBSW), M2(0x05, PHSUBW),
    M2(0x06, PHSUBD), M2(0x07, PHSUBSW), M2(0x08, PSIGNB), M2(0x09, PSIGNW), M2(0x0a, PSIGND), M2(0x0b, PMULHRSW),
    M2(0x1c, PABSB), M2(0x1d, PABSW), M2(0x1e, PABSD),
    RM(3, 0x0f, N, PALIGNR, 8, E_MMX | E_IMM),
};

static const Entry *find(const X86Decoded *d) {
    unsigned not = d->has_vex ? E_MMX : E_VEX;
    for (size_t i = 0; i < sizeof entries / sizeof entries[0]; ++i)
        if (entries[i].map == d->map && entries[i].opcode == d->opcode && entries[i].pp == d->pp && !(entries[i].flags & not))
            return &entries[i];
    return NULL;
}

static unsigned xmm_reg(const Lift *l) { return lift_modrm_reg(l); }
static unsigned xmm_rm(const Lift *l) { return (l->d.modrm & 7u) | ((l->d.ext & 1u) << 3); }
static unsigned mmx_reg(const Lift *l) { return lift_modrm_reg(l) & 7u; }
static unsigned mmx_rm(const Lift *l) { return l->d.modrm & 7u; }
static int is_reg(const Lift *l) { return (l->d.modrm >> 6) == 3; }
static unsigned imm8(const Lift *l) { return l->code[l->d.imm_pos]; }
static int rex_w(const Lift *l) { return (l->d.ext & 8u) != 0; }

// The value v (an integer of up to 8 bytes, or v128) as a v128.
static IrValue as_v128(Lift *l, IrValue v) {
    IrType t = ir_value_type(l->b, v);
    if (t != IR_V128) {
        if (t == IR_I8 || t == IR_I16) v = lift_zext(l, v, IR_I32);
        v = ir_conv(l->b, IR_ZEXT, IR_V128, v);
    }
    return v;
}
// ... into a 16-byte slot of the state: xtmp, or one of the scratch's.
static void put_slot(Lift *l, uint32_t slot, IrValue v) { lift_put(l, slot, as_v128(l, v)); }
static void put_tmp(Lift *l, IrValue v) { put_slot(l, X86_SLOT_XTMP, v); }

static IrValue xmm_value(Lift *l, unsigned reg);

// The source operand's value: an XMM register's v128, or the memory operand loaded (msize bytes);
// *src where it is in the state, once `stage` has put a memory operand into xtmp.
static IrValue operand(Lift *l, unsigned msize, unsigned flags, uint32_t *src) {
    if (is_reg(l)) {
        *src = (flags & E_MMX) ? X86_SLOT_MM(mmx_rm(l)) : X86_SLOT_XMM(xmm_rm(l));
        return (flags & E_MMX) ? IR_NONE : xmm_value(l, xmm_rm(l));
    }
    LiftOperand m = lift_rm(l, msize);
    *src = X86_SLOT_XTMP;
    return lift_load(l, lift_type(msize), m.addr, msize == 16 && (flags & E_ALIGNED) ? IR_MEM_ALIGNED | m.flags : m.flags);
}
static void stage(Lift *l, IrValue v, uint32_t src) {
    if (src >= X86_SLOT_XTMP && src < X86_SLOT_XMM(X86_SSE_REG_SCRATCH + 4)) put_slot(l, src, v);
}

static IrValue call(Lift *l, unsigned op, unsigned dst, unsigned extra, uint32_t src, unsigned imm) {
    lift_sync(l);
    IrValue r = ir_call(l->b, &x86_sse_helper, IR_I64, lift_const(l, IR_I64, op | dst << X86_SSE_DST_SHIFT | extra),
                        lift_const(l, IR_I64, src), lift_const(l, IR_I64, imm));
    lift_sync(l);
    return r;
}

static IrValue xmm_value(Lift *l, unsigned reg) { return lift_get(l, IR_V128, X86_SLOT_XMM(reg)); }

// Bytes [offset, offset + size) of an XMM register, as an integer.
static IrValue xmm_part(Lift *l, unsigned reg, unsigned offset, unsigned size) {
    IrValue v = xmm_value(l, reg);
    if (offset) v = ir_vec_imm(l->b, IR_VBSHR, v, offset);
    return ir_conv(l->b, IR_TRUNC, lift_type(size), v);
}

// ---- Without the helper -------------------------------------------------------------------------
// Moves, logic and the lane operations the IR has are IR operations; scalar floating point is the
// IR's (FADD ..) on a fast path, guarded so that it gives what the exact path would, and the exact
// path (x86_sse_exact_helper, SoftFloat) behind a CALL_IF otherwise (refactor/37-ir.md, "SSE"),
// where the lift's options ask for it (X86LiftOptions.inline_float: the tiers that compile).

static IrValue K(Lift *l, IrType ty, uint64_t v) { return lift_const(l, ty, v); }
static IrValue bin(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_bin(l->b, op, x, y); }
static IrValue cmp(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_cmp(l->b, op, x, y); }
static IrValue all(Lift *l, IrValue x, IrValue y) { return bin(l, IR_AND, x, y); }
static IrValue any(Lift *l, IrValue x, IrValue y) { return bin(l, IR_OR, x, y); }
static IrValue sel(Lift *l, IrValue c, IrValue x, IrValue y) { return ir_select(l->b, c, x, y); }

// The low n bytes of s: an XMM register's value (v128), or a memory operand of n bytes.
static IrValue low_part(Lift *l, IrValue s, unsigned n) {
    return ir_value_type(l->b, s) == IR_V128 ? ir_conv(l->b, IR_TRUNC, lift_type(n), s) : s;
}

// v with its low bytes replaced by `low` (an i32 or i64).
static IrValue merge_low(Lift *l, IrValue v, IrValue low) {
    unsigned n = ir_type_bytes(ir_value_type(l->b, low));
    IrValue high = ir_vec_imm(l->b, IR_VBSHL, ir_vec_imm(l->b, IR_VBSHR, v, n), n);
    return bin(l, IR_OR, high, ir_conv(l->b, IR_ZEXT, IR_V128, low));
}

// XMM register dst = op of dst and s (the source: a register's v128, or the memory operand as the
// entry loads it), when op is a move, logic or lane operation the IR has: 0, else -1.
static int lanes(Lift *l, unsigned op, unsigned dst, IrValue s, unsigned imm) {
    IrBlock *b = l->b;
    IrValue d;
    switch (op) {
    case O(MOV128): d = s; break;
    case O(MOVSS_LOAD): case O(MOVD_ZX): d = ir_conv(b, IR_ZEXT, IR_V128, low_part(l, s, 4)); break;
    case O(MOVSD_LOAD): case O(MOVQ_ZX): d = ir_conv(b, IR_ZEXT, IR_V128, low_part(l, s, 8)); break;
    case O(MOVSS_REG): d = merge_low(l, xmm_value(l, dst), low_part(l, s, 4)); break;
    case O(MOVSD_REG): case O(MOVLO64): d = merge_low(l, xmm_value(l, dst), low_part(l, s, 8)); break;
    case O(MOVHLPS): d = merge_low(l, xmm_value(l, dst), low_part(l, ir_vec_imm(b, IR_VBSHR, s, 8), 8)); break;
    case O(MOVHI64): d = ir_vec(b, IR_VUNPCKL, 3, xmm_value(l, dst), ir_conv(b, IR_ZEXT, IR_V128, low_part(l, s, 8))); break;
    case O(AND): d = bin(l, IR_AND, xmm_value(l, dst), s); break;
    case O(ANDN): d = bin(l, IR_ANDN, xmm_value(l, dst), s); break;
    case O(OR): d = bin(l, IR_OR, xmm_value(l, dst), s); break;
    case O(XOR): d = bin(l, IR_XOR, xmm_value(l, dst), s); break;
    case O(PUNPCKLBW): case O(PUNPCKLWD): case O(PUNPCKLDQ): case O(PUNPCKLQDQ):
        d = ir_vec(b, IR_VUNPCKL, op - O(PUNPCKLBW), xmm_value(l, dst), s);
        break;
    case O(PUNPCKHBW): case O(PUNPCKHWD): case O(PUNPCKHDQ): case O(PUNPCKHQDQ):
        d = ir_vec(b, IR_VUNPCKH, op - O(PUNPCKHBW), xmm_value(l, dst), s);
        break;
    case O(PADDB): case O(PADDW): case O(PADDD): case O(PADDQ):
        d = ir_vec(b, IR_VADD, op - O(PADDB), xmm_value(l, dst), s);
        break;
    case O(PSUBB): case O(PSUBW): case O(PSUBD): case O(PSUBQ):
        d = ir_vec(b, IR_VSUB, op - O(PSUBB), xmm_value(l, dst), s);
        break;
    case O(PADDSB): case O(PADDSW):
        d = ir_vec(b, IR_VADDS, op - O(PADDSB), xmm_value(l, dst), s);
        break;
    case O(PSUBSB): case O(PSUBSW):
        d = ir_vec(b, IR_VSUBS, op - O(PSUBSB), xmm_value(l, dst), s);
        break;
    case O(PADDUSB): case O(PADDUSW):
        d = ir_vec(b, IR_VADDUS, op - O(PADDUSB), xmm_value(l, dst), s);
        break;
    case O(PSUBUSB): case O(PSUBUSW):
        d = ir_vec(b, IR_VSUBUS, op - O(PSUBUSB), xmm_value(l, dst), s);
        break;
    case O(PCMPEQB): case O(PCMPEQW): case O(PCMPEQD): case O(PCMPEQQ):
        d = ir_vec(b, IR_VCMPEQ, op - O(PCMPEQB), xmm_value(l, dst), s);
        break;
    case O(PCMPGTB): case O(PCMPGTW): case O(PCMPGTD): case O(PCMPGTQ):
        d = ir_vec(b, IR_VCMPGT, op - O(PCMPGTB), xmm_value(l, dst), s);
        break;
    case O(PMINUB): case O(PMINUW): case O(PMINUD):
        d = ir_vec(b, IR_VMINU, op - O(PMINUB), xmm_value(l, dst), s);
        break;
    case O(PMAXUB): case O(PMAXUW): case O(PMAXUD):
        d = ir_vec(b, IR_VMAXU, op - O(PMAXUB), xmm_value(l, dst), s);
        break;
    case O(PMINSB): case O(PMINSW): case O(PMINSD):
        d = ir_vec(b, IR_VMINS, op - O(PMINSB), xmm_value(l, dst), s);
        break;
    case O(PMAXSB): case O(PMAXSW): case O(PMAXSD):
        d = ir_vec(b, IR_VMAXS, op - O(PMAXSB), xmm_value(l, dst), s);
        break;
    case O(PMULLW): case O(PMULLD):
        d = ir_vec(b, IR_VMUL, op - O(PMULLW) + 1, xmm_value(l, dst), s);
        break;
    case O(PMULHW): case O(PMULHUW): {
        unsigned u = (op == O(PMULHUW)) ? 4u : 0u;
        IrValue a = xmm_value(l, dst);
        IrValue lo = ir_vec(b, IR_VSHRI, 2, ir_vec(b, IR_VEXTMUL, 1u | u, a, s), lift_const(l, IR_I64, 16));
        IrValue hi = ir_vec(b, IR_VSHRI, 2, ir_vec(b, IR_VEXTMUL, 1u | u | 8u, a, s), lift_const(l, IR_I64, 16));
        d = ir_vec(b, IR_VPACKUS, 2, lo, hi);
        break;
    }
    case O(PMADDWD):
        d = ir_vec(b, IR_VPMADDWD, 0, xmm_value(l, dst), s);
        break;
    case O(PMADDUBSW): {
        IrValue a = xmm_value(l, dst), mff = ir_vec(b, IR_VSPLAT, 1, lift_const(l, IR_I32, 0x00ffu), IR_NONE);
        IrValue c8 = lift_const(l, IR_I64, 8);
        IrValue ae = bin(l, IR_AND, a, mff), ao = ir_vec(b, IR_VSHRI, 1, a, c8);
        IrValue be = ir_vec(b, IR_VSARI, 1, ir_vec(b, IR_VSHLI, 1, s, c8), c8);
        IrValue bo = ir_vec(b, IR_VSARI, 1, s, c8);
        d = ir_vec(b, IR_VADDS, 1, ir_vec(b, IR_VMUL, 1, ae, be), ir_vec(b, IR_VMUL, 1, ao, bo));
        break;
    }
    case O(PSADBW):
        d = ir_vec(b, IR_VPSADBW, 0, xmm_value(l, dst), s);
        break;
    case O(PACKSSWB): case O(PACKSSDW):
        d = ir_vec(b, IR_VPACKSS, op == O(PACKSSWB) ? 1 : 2, xmm_value(l, dst), s);
        break;
    case O(PACKUSWB): case O(PACKUSDW):
        d = ir_vec(b, IR_VPACKUS, op == O(PACKUSWB) ? 1 : 2, xmm_value(l, dst), s);
        break;
    case O(PMULUDQ): case O(PMULDQ): {
        IrValue ae = ir_vec_imm(b, IR_VSHUF32, xmm_value(l, dst), 0x08);
        IrValue be = ir_vec_imm(b, IR_VSHUF32, s, 0x08);
        d = ir_vec(b, IR_VEXTMUL, 2u | (op == O(PMULUDQ) ? 4u : 0u), ae, be);
        break;
    }
    case O(PABSB): case O(PABSW): case O(PABSD): {
        unsigned sz = op - O(PABSB);
        IrValue z = ir_conv(b, IR_ZEXT, IR_V128, lift_const(l, IR_I64, 0));
        d = ir_vec(b, IR_VMINU, sz, s, ir_vec(b, IR_VSUB, sz, z, s));
        break;
    }
    case O(PAVGB): {
        IrValue a = xmm_value(l, dst), m7f = ir_vec(b, IR_VSPLAT, 0, lift_const(l, IR_I32, 0x7f), IR_NONE);
        IrValue half = bin(l, IR_AND, ir_vec(b, IR_VSHRI, 1, bin(l, IR_XOR, a, s), lift_const(l, IR_I64, 1)), m7f);
        d = ir_vec(b, IR_VSUB, 0, bin(l, IR_OR, a, s), half);
        break;
    }
    case O(PAVGW): {
        IrValue a = xmm_value(l, dst);
        d = ir_vec(b, IR_VSUB, 1, bin(l, IR_OR, a, s), ir_vec(b, IR_VSHRI, 1, bin(l, IR_XOR, a, s), lift_const(l, IR_I64, 1)));
        break;
    }
    case O(PMOVZXBW): case O(PMOVZXBD): case O(PMOVZXBQ):
    case O(PMOVZXWD): case O(PMOVZXWQ): case O(PMOVZXDQ): {
        IrValue z = ir_conv(b, IR_ZEXT, IR_V128, lift_const(l, IR_I64, 0)), v = as_v128(l, s);
        if (op <= O(PMOVZXBQ)) v = ir_vec(b, IR_VUNPCKL, 0, v, z);
        if (op == O(PMOVZXBD) || op == O(PMOVZXBQ) || op == O(PMOVZXWD) || op == O(PMOVZXWQ))
            v = ir_vec(b, IR_VUNPCKL, 1, v, z);
        if (op == O(PMOVZXBQ) || op == O(PMOVZXWQ) || op == O(PMOVZXDQ))
            v = ir_vec(b, IR_VUNPCKL, 2, v, z);
        d = v;
        break;
    }
    case O(PMOVSXBW): case O(PMOVSXBD): case O(PMOVSXBQ):
    case O(PMOVSXWD): case O(PMOVSXWQ): case O(PMOVSXDQ): {
        IrValue z = ir_conv(b, IR_ZEXT, IR_V128, lift_const(l, IR_I64, 0)), v = as_v128(l, s);
        if (op == O(PMOVSXBW)) {
            d = ir_vec(b, IR_VSARI, 1, ir_vec(b, IR_VUNPCKL, 0, z, v), lift_const(l, IR_I64, 8));
        } else if (op == O(PMOVSXBD)) {
            d = ir_vec(b, IR_VSARI, 2, ir_vec(b, IR_VUNPCKL, 1, z, ir_vec(b, IR_VUNPCKL, 0, z, v)), lift_const(l, IR_I64, 24));
        } else if (op == O(PMOVSXWD)) {
            d = ir_vec(b, IR_VSARI, 2, ir_vec(b, IR_VUNPCKL, 1, z, v), lift_const(l, IR_I64, 16));
        } else {
            if (op == O(PMOVSXBQ))
                v = ir_vec(b, IR_VSARI, 2, ir_vec(b, IR_VUNPCKL, 1, z, ir_vec(b, IR_VUNPCKL, 0, z, v)), lift_const(l, IR_I64, 24));
            else if (op == O(PMOVSXWQ))
                v = ir_vec(b, IR_VSARI, 2, ir_vec(b, IR_VUNPCKL, 1, z, v), lift_const(l, IR_I64, 16));
            d = ir_vec(b, IR_VUNPCKL, 2, v, ir_vec(b, IR_VSARI, 2, v, lift_const(l, IR_I64, 31)));
        }
        break;
    }
    case O(PSHUFD): case O(PERMILPSI): d = ir_vec_imm(b, IR_VSHUF32, s, imm); break;
    case O(PERMILPDI):
        d = ir_vec_imm(b, IR_VSHUF32, s, ((imm & 1u) ? 0x0eu : 0x04u) | (((imm >> 1) & 1u) ? 0xe0u : 0x40u));
        break;
    case O(PERMILPS): {
        IrValue idx = bin(l, IR_AND, s, ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 3u), IR_NONE));
        IrValue bidx = ir_vec(b, IR_VADD, 2,
                              ir_vec(b, IR_VMUL, 2, idx, ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 0x04040404u), IR_NONE)),
                              ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 0x03020100u), IR_NONE));
        d = ir_vec(b, IR_VSWIZZLE, 0, xmm_value(l, dst), bidx);
        break;
    }
    case O(PERMILPD): {
        IrValue idx = bin(l, IR_AND, ir_vec_imm(b, IR_VSHUF32, s, 0xa0u),
                          ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 2u), IR_NONE));
        IrValue base = ir_vec(b, IR_VMUL, 2, idx, ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 0x04040404u), IR_NONE));
        IrValue bidx = ir_vec(b, IR_VADD, 3, base,
                              ir_vec(b, IR_VSPLAT, 3, lift_const(l, IR_I64, UINT64_C(0x0706050403020100)), IR_NONE));
        d = ir_vec(b, IR_VSWIZZLE, 0, xmm_value(l, dst), bidx);
        break;
    }
    case O(PBLENDD): case O(BLENDPS): {
        unsigned m = imm & 0xfu;
        if (m == 0) d = xmm_value(l, dst);
        else if (m == 0xfu) d = s;
        else {
            uint64_t mlo = ((m & 1u) ? UINT64_C(0xffffffff) : 0) | ((m & 2u) ? (UINT64_C(0xffffffff) << 32) : 0);
            uint64_t mhi = ((m & 4u) ? UINT64_C(0xffffffff) : 0) | ((m & 8u) ? (UINT64_C(0xffffffff) << 32) : 0);
            IrValue mv = (mlo == mhi)
                             ? ir_vec(b, IR_VSPLAT, 3, lift_const(l, IR_I64, mlo), IR_NONE)
                             : bin(l, IR_OR, ir_conv(b, IR_ZEXT, IR_V128, lift_const(l, IR_I64, mlo)),
                                   ir_vec_imm(b, IR_VBSHL, ir_conv(b, IR_ZEXT, IR_V128, lift_const(l, IR_I64, mhi)), 8));
            d = bin(l, IR_OR, bin(l, IR_AND, mv, s), bin(l, IR_ANDN, mv, xmm_value(l, dst)));
        }
        break;
    }
    case O(PSHUFB): // an index with its top bit set gives 0, else its low four bits choose
        d = ir_vec(b, IR_VSWIZZLE, 0, xmm_value(l, dst),
                   bin(l, IR_AND, s, ir_vec(b, IR_VSPLAT, 0, lift_const(l, IR_I32, 0x8f), IR_NONE)));
        break;
    case O(PSLLWI): case O(PSLLDI): case O(PSLLQI):
        d = ir_vec(b, IR_VSHLI, op - O(PSLLWI) + 1, s, lift_const(l, IR_I64, imm));
        break;
    case O(PSRLWI): case O(PSRLDI): case O(PSRLQI):
        d = ir_vec(b, IR_VSHRI, op - O(PSRLWI) + 1, s, lift_const(l, IR_I64, imm));
        break;
    case O(PSRAWI): case O(PSRADI): d = ir_vec(b, IR_VSARI, op - O(PSRAWI) + 1, s, lift_const(l, IR_I64, imm)); break;
    case O(PSLLDQ): d = ir_vec_imm(b, IR_VBSHL, s, imm); break;
    case O(PSRLDQ): d = ir_vec_imm(b, IR_VBSHR, s, imm); break;
    case O(PSLLW): case O(PSLLD): case O(PSLLQ): // by the count in the source's low quadword
        d = ir_vec(b, IR_VSHLI, op - O(PSLLW) + 1, xmm_value(l, dst), low_part(l, s, 8));
        break;
    case O(PSRLW): case O(PSRLD): case O(PSRLQ):
        d = ir_vec(b, IR_VSHRI, op - O(PSRLW) + 1, xmm_value(l, dst), low_part(l, s, 8));
        break;
    case O(PSRAW): case O(PSRAD): d = ir_vec(b, IR_VSARI, op - O(PSRAW) + 1, xmm_value(l, dst), low_part(l, s, 8)); break;
    case O(PSLLVD): case O(PSLLVQ):
        d = ir_vec(b, IR_VSHLV, op == O(PSLLVQ) ? 3 : 2, xmm_value(l, dst), s);
        break;
    case O(PSRLVD): case O(PSRLVQ):
        d = ir_vec(b, IR_VSHRV, op == O(PSRLVQ) ? 3 : 2, xmm_value(l, dst), s);
        break;
    case O(PSRAVD):
        d = ir_vec(b, IR_VSARV, 2, xmm_value(l, dst), s);
        break;
    default: return -1;
    }
    lift_put(l, X86_SLOT_XMM(dst), d);
    return 0;
}

// A binary32 (n 4, an i32) or binary64 (n 8, an i64) by its bits.
typedef struct {
    IrType t;
    unsigned digits; // of the significand
    uint64_t sign, inf, least; // the sign bit, +inf, the least normal
} Format;

static Format format(unsigned n) {
    if (n == 4) return (Format){IR_I32, 24, 0x80000000u, 0x7f800000u, 0x00800000u};
    return (Format){IR_I64, 53, UINT64_C(1) << 63, UINT64_C(0x7ff0000000000000), UINT64_C(0x0010000000000000)};
}

static IrValue magnitude(Lift *l, Format f, IrValue x) { return bin(l, IR_AND, x, K(l, f.t, f.sign - 1)); }
static IrValue is_zero(Lift *l, Format f, IrValue x) { return cmp(l, IR_EQ, magnitude(l, f, x), K(l, f.t, 0)); }
// Normal (finite, not subnormal) or a zero.
static IrValue normal_or_zero(Lift *l, Format f, IrValue x) {
    IrValue m = magnitude(l, f, x);
    return any(l, cmp(l, IR_EQ, m, K(l, f.t, 0)),
               cmp(l, IR_LTU, bin(l, IR_SUB, m, K(l, f.t, f.least)), K(l, f.t, f.inf - f.least)));
}
// Normal and above the least normal: no result that rounded to it from below (an underflow), none
// that overflowed.
static IrValue big_normal(Lift *l, Format f, IrValue x) {
    return cmp(l, IR_LTU, bin(l, IR_SUB, magnitude(l, f, x), K(l, f.t, f.least + 1)), K(l, f.t, f.inf - f.least - 1));
}
// Neither a NaN nor subnormal (infinities and zeros are).
static IrValue ordinary(Lift *l, Format f, IrValue x) {
    IrValue m = magnitude(l, f, x);
    return all(l, cmp(l, IR_LEU, m, K(l, f.t, f.inf)),
               any(l, cmp(l, IR_EQ, m, K(l, f.t, 0)), cmp(l, IR_LEU, K(l, f.t, f.least), m)));
}
// MXCSR as it is by default for what rounds, with sticky PE already set: to nearest, no DAZ or
// FTZ, every exception masked, PE=1 (the other flags may be anything).
static IrValue default_inexact_control(Lift *l, IrValue mx) {
    return cmp(l, IR_EQ, bin(l, IR_AND, mx, K(l, IR_I32, 0xffe0)), K(l, IR_I32, 0x1fa0));
}
static IrValue inexact_set(Lift *l, IrValue mx) { return cmp(l, IR_NE, bin(l, IR_AND, mx, K(l, IR_I32, 0x20)), K(l, IR_I32, 0)); }

// The exact path where the fast one does not hold: x86_sse_exact_helper when `fast` is 0, which
// writes the destination register `dst` (or none: -1) and MXCSR; returns its result, and in *slow
// whether it ran.
static IrValue exact_path(Lift *l, IrValue fast, unsigned desc, uint32_t src, unsigned imm, int dst, IrValue *slow) {
    *slow = cmp(l, IR_EQ, fast, K(l, IR_I32, 0));
    lift_flush(l); // the helper reads the source, which may be xtmp
    IrValue r = ir_call_if(l->b, *slow, &x86_sse_exact_helper, IR_I64, K(l, IR_I64, desc | (uint64_t)imm << 32),
                           K(l, IR_I64, src));
    lift_forget(l, X86_SLOT_MXCSR);
    if (dst >= 0) lift_forget(l, X86_SLOT_XMM(dst));
    return r;
}

// XMM register dst's low n bytes = `value` where `fast` holds, else what the exact path writes.
static void scalar_result(Lift *l, unsigned dst, IrValue value, IrValue fast, unsigned desc, uint32_t src, unsigned imm) {
    IrValue slow;
    exact_path(l, fast, desc, src, imm, (int)dst, &slow);
    IrValue after = xmm_value(l, dst); // the exact path's, or as it was
    IrValue low = sel(l, slow, low_part(l, after, ir_type_bytes(ir_value_type(l->b, value))), value);
    lift_put(l, X86_SLOT_XMM(dst), merge_low(l, after, low));
}

// The scalar floating point of an SD or SS instruction (K_RM, K_FLAGS) of XMM register dst and the
// source s (n bytes, a register's v128 or the memory operand) at `src` in the state: 0, else -1.
// The fast path holds where the IR's result, rounded to nearest, is the instruction's and no flag
// would be raised that MXCSR does not have already: no operand is a NaN or subnormal, no result
// overflows or is tiny, and for operations that round MXCSR is the default with sticky PE already
// set ((MXCSR & 0xffe0) == 0x1fa0: once the first inexact operation sets PE via the exact path,
// every subsequent operation runs without per-instruction exactness checks; a program that clears
// PE pays the exact path only until its next inexact operation).
static int scalar_float(Lift *l, unsigned op, unsigned desc, unsigned dst, IrValue s, uint32_t src, unsigned imm) {
    unsigned n;
    if (!l->inline_float) return -1;
    switch (op) {
    case O(ADDSD): case O(SUBSD): case O(MULSD): case O(DIVSD): case O(SQRTSD): case O(MINSD): case O(MAXSD):
    case O(CMPSD): case O(UCOMISD): case O(COMISD): n = 8; break;
    case O(ADDSS): case O(SUBSS): case O(MULSS): case O(DIVSS): case O(SQRTSS): case O(MINSS): case O(MAXSS):
    case O(CMPSS): case O(UCOMISS): case O(COMISS): n = 4; break;
    default: return -1;
    }
    Format f = format(n);
    IrValue a = low_part(l, xmm_value(l, dst), n), b = low_part(l, s, n);
    IrValue r, fast;
    int rounds = 1;
    switch (op) {
    case O(ADDSD): case O(ADDSS): case O(SUBSD): case O(SUBSS): {
        int sub = op == O(SUBSD) || op == O(SUBSS);
        r = bin(l, sub ? IR_FSUB : IR_FADD, a, b);
        fast = all(l, all(l, normal_or_zero(l, f, a), normal_or_zero(l, f, b)), any(l, big_normal(l, f, r), is_zero(l, f, r)));
        break;
    }
    case O(MULSD): case O(MULSS): {
        r = bin(l, IR_FMUL, a, b);
        IrValue zero = any(l, is_zero(l, f, a), is_zero(l, f, b));
        fast = all(l, all(l, normal_or_zero(l, f, a), normal_or_zero(l, f, b)), any(l, big_normal(l, f, r), zero));
        break;
    }
    case O(DIVSD): case O(DIVSS): {
        r = bin(l, IR_FDIV, a, b);
        IrValue zero = is_zero(l, f, a);
        fast = all(l, all(l, normal_or_zero(l, f, a), normal_or_zero(l, f, b)),
                   all(l, cmp(l, IR_EQ, is_zero(l, f, b), K(l, IR_I32, 0)), any(l, big_normal(l, f, r), zero)));
        break;
    }
    case O(SQRTSD): case O(SQRTSS): {
        r = ir_un(l->b, IR_FSQRT, b);
        IrValue positive = cmp(l, IR_EQ, bin(l, IR_AND, b, K(l, f.t, f.sign)), K(l, f.t, 0));
        fast = all(l, normal_or_zero(l, f, b), any(l, positive, is_zero(l, f, b)));
        break;
    }
    default: { // no rounding, and no flag for operands that are neither NaNs nor subnormal
        rounds = 0;
        fast = all(l, ordinary(l, f, a), ordinary(l, f, b));
        IrValue lt = cmp(l, IR_FLT, a, b), eq = cmp(l, IR_FEQ, a, b);
        switch (op) {
        case O(MINSD): case O(MINSS): r = sel(l, lt, a, b); break; // equal: the second
        case O(MAXSD): case O(MAXSS): r = sel(l, cmp(l, IR_FLT, b, a), a, b); break;
        case O(CMPSD): case O(CMPSS): {
            IrValue c;
            switch (imm & 7) {
            case 0: c = eq; break;
            case 1: c = lt; break;
            case 2: c = cmp(l, IR_FLE, a, b); break;
            case 3: c = K(l, IR_I32, 0); break;
            case 4: c = cmp(l, IR_EQ, eq, K(l, IR_I32, 0)); break;
            case 5: c = cmp(l, IR_EQ, lt, K(l, IR_I32, 0)); break;
            case 6: c = cmp(l, IR_EQ, cmp(l, IR_FLE, a, b), K(l, IR_I32, 0)); break;
            default: c = K(l, IR_I32, 1); break;
            }
            r = sel(l, c, K(l, f.t, f.sign | (f.sign - 1)), K(l, f.t, 0));
            break;
        }
        default: { // UCOMISx, COMISx: CF for less, ZF for equal (as RFLAGS bits)
            IrValue slow;
            IrValue flags = sel(l, lt, K(l, IR_I64, 0x1), sel(l, eq, K(l, IR_I64, 0x40), K(l, IR_I64, 0)));
            IrValue exact_flags = exact_path(l, fast, desc, src, imm, -1, &slow);
            lift_set_flags_bits(l, sel(l, slow, exact_flags, flags));
            return 0;
        }
        }
        break;
    }
    }
    if (rounds) {
        IrValue mx = lift_get(l, IR_I32, X86_SLOT_MXCSR);
        fast = all(l, fast, default_inexact_control(l, mx));
    }
    scalar_result(l, dst, r, fast, desc, src, imm);
    return 0;
}

// CVTSI2SD and CVTSI2SS of integer v (i32, i64): 0, else -1. Exact where the integer has no more
// digits than the significand; else rounded to nearest with PE set.
static int from_integer(Lift *l, unsigned op, unsigned desc, unsigned dst, IrValue v) {
    if (!l->inline_float || (op != O(CVTSI2SD) && op != O(CVTSI2SS))) return -1;
    Format f = format(op == O(CVTSI2SD) ? 8 : 4);
    IrType it = ir_value_type(l->b, v);
    IrValue r = ir_conv(l->b, IR_SITOF, f.t, v);
    if (it == IR_I32 && f.t == IR_I64) {
        lift_put(l, X86_SLOT_XMM(dst), merge_low(l, xmm_value(l, dst), r));
        return 0;
    }
    IrValue mx = lift_get(l, IR_I32, X86_SLOT_MXCSR);
    IrValue exact = cmp(l, IR_LEU, bin(l, IR_ADD, v, K(l, it, UINT64_C(1) << f.digits)), K(l, it, UINT64_C(2) << f.digits));
    IrValue fast = any(l, exact, default_inexact_control(l, mx));
    scalar_result(l, dst, r, fast, desc, X86_SLOT_XTMP, 0);
    return 0;
}

// CVTTSD2SI and CVTTSS2SI of s (a register's v128 or the memory operand) into an integer of
// `bytes`, the exact path's source at `src`: the result, else IR_NONE. Toward zero no rounding
// mode matters; in range, of a normal operand or zero, sticky PE is the one flag.
static IrValue to_integer(Lift *l, unsigned op, unsigned desc, IrValue s, uint32_t src, unsigned bytes) {
    if (!l->inline_float || (op != O(CVTTSD2SI) && op != O(CVTTSS2SI))) return IR_NONE;
    Format f = format(op == O(CVTTSD2SI) ? 8 : 4);
    IrValue x = low_part(l, s, f.t == IR_I64 ? 8 : 4), mx = lift_get(l, IR_I32, X86_SLOT_MXCSR);
    IrType it = lift_type(bytes);
    IrValue r = ir_conv(l->b, IR_FTOSI, it, x);
    // -2^(bits-1) and 2^(bits-1) as the operand's format
    uint64_t low, high;
    if (f.t == IR_I64) low = bytes == 8 ? UINT64_C(0xc3e0000000000000) : UINT64_C(0xc1e0000000000000);
    else low = bytes == 8 ? 0xdf000000u : 0xcf000000u;
    high = low & (f.sign - 1);
    IrValue in_range = all(l, cmp(l, IR_FLE, K(l, f.t, low), x), cmp(l, IR_FLT, x, K(l, f.t, high)));
    IrValue fast = all(l, all(l, normal_or_zero(l, f, x), in_range), inexact_set(l, mx));
    IrValue slow, exact_r = exact_path(l, fast, desc, src, 0, -1, &slow);
    return sel(l, slow, exact_r, lift_zext(l, r, IR_I64));
}

// CVTSS2SD and CVTSD2SS: 0, else -1.
static int convert(Lift *l, unsigned op, unsigned desc, unsigned dst, IrValue s, uint32_t src) {
    IrValue fast, r;
    if (!l->inline_float) return -1;
    if (op == O(CVTSS2SD)) { // exact, no flags, for all but NaNs and subnormals
        Format from = format(4);
        IrValue x = low_part(l, s, 4);
        r = ir_conv(l->b, IR_FCVT, IR_I64, x);
        fast = ordinary(l, from, x);
    } else if (op == O(CVTSD2SS)) {
        Format from = format(8), to = format(4);
        IrValue x = low_part(l, s, 8), mx = lift_get(l, IR_I32, X86_SLOT_MXCSR);
        r = ir_conv(l->b, IR_FCVT, IR_I32, x);
        fast = all(l, all(l, normal_or_zero(l, from, x), default_inexact_control(l, mx)),
                   any(l, big_normal(l, to, r), is_zero(l, from, x)));
    } else {
        return -1;
    }
    scalar_result(l, dst, r, fast, desc, src, 0);
    return 0;
}

// XMM register dst (or a 16-byte slot counted as one, X86_SLOT_XMM) op= s, which the helper finds at
// `src` in the state once stage has put it there: IR operations where they do it, else the helper.
static void rm_op(Lift *l, unsigned op, unsigned dst, unsigned extra, IrValue s, uint32_t src, unsigned imm) {
    unsigned desc = op | dst << X86_SSE_DST_SHIFT | extra;
    int mmx = (extra & X86_SSE_MMX) != 0;
    if (!mmx && !lanes(l, op, dst, s, imm)) return;
    stage(l, s, src);
    // VEX's comparison predicates 8..31 have no fast path
    int predicate = (extra & X86_SSE_VEX) && imm > 7 && (op == O(CMPSS) || op == O(CMPSD));
    if (!mmx && ((!predicate && !scalar_float(l, op, desc, dst, s, src, imm)) || !convert(l, op, desc, dst, s, src))) return;
    call(l, op, dst, extra, src, imm);
}

// What an MMX instruction does to the x87 before its own work: #MF for a pending exception, and the
// switch to MMX state (sse.c, enter_mmx), which the helper does itself for an instruction that calls
// it (`helped`). Once an earlier one of the block has, there is nothing left to do. The switch comes
// before a store: where that faults, the registers shown have switched already.
static void enter_mmx(Lift *l, int helped) {
    if (!l->mmx) {
        lift_x87_pending(l);
        if (!helped) call(l, X86_SSE_MMX_ENTER, 0, X86_SSE_MMX, X86_SLOT_XTMP, 0);
    }
    l->mmx = 1;
}

// MOVD and MOVQ to a general register or memory (66 0F 7E), PEXTRx and EXTRACTPS (66 0F 3A 14..17),
// MOVNTI (0F C3), LDMXCSR and STMXCSR (0F AE /2, /3), CRC32 (F2 0F 38 F0, F1). -1: not one of them.
static int special(Lift *l) {
    const X86Decoded *d = &l->d;
    if (d->map == 1 && d->opcode == 0x7e && (d->pp == P || d->pp == N)) {
        unsigned size = rex_w(l) ? 8 : 4;
        if (d->pp == N) enter_mmx(l, 0);
        IrValue v = d->pp == P ? xmm_part(l, xmm_reg(l), 0, size)
                               : lift_get(l, size == 8 ? IR_I64 : IR_I32, X86_SLOT_MM(mmx_reg(l)));
        LiftOperand dst = lift_rm(l, size);
        if (!dst.mem) dst.reg = xmm_rm(l);
        lift_write(l, &dst, v);
        return 0;
    }
    if (d->map == 1 && d->opcode == 0xd6 && (d->pp == S || d->pp == D) && is_reg(l)) {
        enter_mmx(l, d->pp == D);
        if (d->pp == S) { // MOVQ2DQ xmm, mm
            IrValue v = lift_get(l, IR_I64, X86_SLOT_MM(mmx_rm(l)));
            lift_put(l, X86_SLOT_XMM(xmm_reg(l)), ir_conv(l->b, IR_ZEXT, IR_V128, v));
        } else { // MOVDQ2Q mm, xmm
            call(l, X86_SSE_MOVQ_ZX, mmx_reg(l), X86_SSE_MMX, X86_SLOT_XMM(xmm_rm(l)), 0);
        }
        return 0;
    }
    if (d->map == 3 && d->opcode >= 0x14 && d->opcode <= 0x17 && d->pp == P) {
        unsigned size = d->opcode == 0x14 ? 1 : d->opcode == 0x15 ? 2 : d->opcode == 0x16 && rex_w(l) ? 8 : 4;
        unsigned lanes = 16 / size, index = imm8(l) & (lanes - 1);
        IrValue v = xmm_part(l, xmm_reg(l), index * size, size);
        if (is_reg(l)) {
            lift_write_reg(l, xmm_rm(l), rex_w(l) ? 8 : 4, lift_zext(l, v, rex_w(l) ? IR_I64 : IR_I32));
        } else {
            LiftOperand dst = lift_rm(l, size);
            lift_write(l, &dst, v);
        }
        return 0;
    }
    if (d->map == 1 && d->opcode == 0xc3 && d->pp == N) {
        if (is_reg(l)) {
            lift_illegal(l);
            return 0;
        }
        unsigned size = rex_w(l) ? 8 : 4;
        LiftOperand dst = lift_rm(l, size);
        lift_write(l, &dst, lift_read_reg(l, lift_modrm_reg(l), size));
        return 0;
    }
    if (d->map == 1 && d->opcode == 0xae && !is_reg(l) && d->pp == N && ((d->modrm >> 3) & 7) >= 2 && ((d->modrm >> 3) & 7) <= 3) {
        LiftOperand m = lift_rm(l, 4);
        if (((d->modrm >> 3) & 7) == 3) {
            ir_store(l->b, m.addr, lift_get(l, IR_I32, X86_SLOT_MXCSR), m.flags);
            return 0;
        }
        IrValue v = lift_load(l, IR_I32, m.addr, m.flags);
        ir_exit_if(l->b, ir_cmp(l->b, IR_NE, ir_bin(l->b, IR_AND, v, lift_const(l, IR_I32, 0xffff0000u)), lift_const(l, IR_I32, 0)),
                   IR_TRAP_GENERAL, 0);
        lift_put(l, X86_SLOT_MXCSR, v);
        return 0;
    }
    if (d->map == 2 && (d->opcode == 0xf0 || d->opcode == 0xf1) && l->rep == 0xf2) {
        unsigned size = d->opcode == 0xf0 ? 1 : rex_w(l) ? 8 : d->has_66 ? 2 : 4;
        LiftOperand src = lift_rm(l, size);
        IrValue data = lift_zext(l, lift_read(l, &src), IR_I64);
        unsigned reg = lift_modrm_reg(l);
        IrValue crc = lift_zext(l, lift_read_reg(l, reg, 4), IR_I64);
        IrValue both = ir_bin(l->b, IR_OR, ir_conv(l->b, IR_ZEXT, IR_V128, data),
                              ir_vec_imm(l->b, IR_VBSHL, ir_conv(l->b, IR_ZEXT, IR_V128, crc), 8));
        lift_put(l, X86_SLOT_XTMP, both);
        IrValue r = call(l, X86_SSE_CRC32, 0, 0, X86_SLOT_XTMP, size);
        lift_write_reg(l, reg, rex_w(l) ? 8 : 4, lift_zext(l, r, IR_I32));
        return 0;
    }
    if (d->map == 1 && d->opcode == 0x77 && d->pp == N) {
        enter_mmx(l, 0);
        lift_put(l, X86_SLOT_FTW, lift_const(l, IR_I8, 0)); // EMMS
        l->mmx = 0;
        return 0;
    }
    return -1;
}

int lift_sse(Lift *l) {
    if (!special(l)) return 0;
    const Entry *e = find(&l->d);
    if (!e) return -1;
    if (((e->flags & E_MEM_ONLY) && is_reg(l)) || ((e->flags & E_REG_ONLY) && !is_reg(l))) {
        lift_illegal(l);
        return 0;
    }
    unsigned imm = e->flags & E_IMM ? imm8(l) : 0;
    unsigned w = rex_w(l) ? X86_SSE_W : 0;
    unsigned mmx = (e->flags & E_MMX) ? X86_SSE_MMX : 0;
    if (mmx) enter_mmx(l, e->kind != K_STORE || is_reg(l));
    switch (e->kind) {
    case K_RM: {
        unsigned op = is_reg(l) && e->regop ? e->regop : e->op,
                 extra = w | mmx | (is_reg(l) ? 0 : X86_SSE_MEMORY);
        unsigned reg = mmx ? mmx_reg(l) : xmm_reg(l);
        uint32_t src;
        IrValue s = operand(l, e->msize, e->flags, &src);
        rm_op(l, op, reg, extra, s, src, imm);
        return 0;
    }
    case K_STORE: {
        unsigned reg = mmx ? mmx_reg(l) : xmm_reg(l);
        if (is_reg(l)) { // a move between registers, the other way round
            unsigned rm = mmx ? mmx_rm(l) : xmm_rm(l);
            if (mmx || lanes(l, e->op, rm, xmm_value(l, reg), 0))
                call(l, e->op, rm, mmx, mmx ? X86_SLOT_MM(reg) : X86_SLOT_XMM(reg), 0);
            return 0;
        }
        LiftOperand m = lift_rm(l, e->msize);
        IrValue v = mmx           ? lift_get(l, IR_I64, X86_SLOT_MM(reg))
                  : e->msize == 16 ? xmm_value(l, reg)
                                   : xmm_part(l, reg, e->flags & E_HIGH ? 8 : 0, e->msize);
        ir_store(l->b, m.addr, v, e->msize == 16 && (e->flags & E_ALIGNED) ? IR_MEM_ALIGNED | m.flags : m.flags);
        return 0;
    }
    case K_GPR_OUT: {
        unsigned size = (e->flags & E_W_SIZE) && w ? 8 : 4;
        uint32_t src;
        IrValue s = operand(l, e->msize, e->flags, &src), r;
        if (!mmx && e->op == O(PMOVMSKB)) r = ir_vec_imm(l->b, IR_VMOVMSK8, s, 0);
        else {
            stage(l, s, src);
            if (mmx || (r = to_integer(l, e->op, e->op | w, s, src, size)) == IR_NONE)
                r = call(l, e->op, 0, w | mmx, src, imm);
        }
        lift_write_reg(l, lift_modrm_reg(l), size, lift_zext(l, r, lift_type(size)));
        return 0;
    }
    case K_GPR_IN: {
        unsigned size = (e->flags & E_W_SIZE) && w ? 8 : e->msize;
        unsigned op = e->op;
        if (op == X86_SSE_MOVD_ZX && size == 8) op = X86_SSE_MOVQ_ZX;
        if (op == X86_SSE_PINSRD && size == 8) op = X86_SSE_PINSRQ;
        IrValue v;
        if (is_reg(l)) v = lift_zext(l, lift_read_reg(l, xmm_rm(l), size < 4 ? 4 : size), lift_type(size));
        else {
            LiftOperand m = lift_rm(l, size);
            v = lift_read(l, &m);
        }
        unsigned reg = mmx ? mmx_reg(l) : xmm_reg(l);
        if (!mmx && !lanes(l, op, reg, v, 0)) return 0;
        put_tmp(l, v);
        if (!mmx && !from_integer(l, op, op | reg << X86_SSE_DST_SHIFT | w, reg, v)) return 0;
        call(l, op, reg, w | mmx, X86_SLOT_XTMP, imm);
        return 0;
    }
    case K_FLAGS: {
        uint32_t src;
        IrValue s = operand(l, e->msize, e->flags, &src);
        stage(l, s, src);
        if (!scalar_float(l, e->op, e->op | xmm_reg(l) << X86_SSE_DST_SHIFT, xmm_reg(l), s, src, 0)) return 0;
        IrValue r = call(l, e->op, xmm_reg(l), w, src, imm);
        lift_set_flags_bits(l, r);
        if (e->op == O(PCMPESTRI) || e->op == O(PCMPISTRI))
            lift_write_reg(l, X86_RCX, 4, ir_conv(l->b, IR_TRUNC, IR_I32, ir_bin(l->b, IR_SHR, r, lift_const(l, IR_I64, 32))));
        return 0;
    }
    default: { // K_SHIFT_IMM
        static const uint16_t ops[3][8] = {
            {0, 0, O(PSRLWI), 0, O(PSRAWI), 0, O(PSLLWI), 0},
            {0, 0, O(PSRLDI), 0, O(PSRADI), 0, O(PSLLDI), 0},
            {0, 0, O(PSRLQI), O(PSRLDQ), 0, 0, O(PSLLQI), O(PSLLDQ)},
        };
        unsigned op = ops[l->d.opcode - 0x71][(l->d.modrm >> 3) & 7];
        if (!op || (mmx && (op == O(PSRLDQ) || op == O(PSLLDQ)))) {
            lift_illegal(l);
            return 0;
        }
        unsigned rm = mmx ? mmx_rm(l) : xmm_rm(l);
        if (mmx || lanes(l, op, rm, xmm_value(l, rm), imm)) call(l, op, rm, mmx, mmx ? X86_SLOT_MM(rm) : X86_SLOT_XMM(rm), imm);
        return 0;
    }
    }
}

// ---- VEX ------------------------------------------------------------------------------------------
// The VEX forms of the instructions above (AVX, AVX2's 256-bit integer ones, refactor/37-ir.md
// "AVX"). The destination is ModRM.reg, the first source VEX.vvvv and the second ModRM.rm: a
// non-destructive form is the legacy one on a copy, the destination first set to vvvv's value (and
// the second source moved aside to the scratch where it is the destination). A 256-bit form is
// the 128-bit operation on each lane: the upper ones are the state's slots X86_SLOT_YMMH, which
// the helper and the IR's fast paths count as XMM registers 22 + r (X86_SSE_REG_YMMH). A VEX form
// of 128 bits zeroes the destination's upper half; a legacy SSE one keeps it.

enum { VF_PACKED, VF_LIG, VF_L0 }; // both lengths; the length ignored; 128 bits only

static int vex_shape(const Entry *e, unsigned op, int *nds) {
    *nds = 1;
    if (e->kind == K_STORE) {
        if (op == O(MOVSS_REG) || op == O(MOVSD_REG)) return VF_LIG;
        return e->msize == 16 ? VF_PACKED : VF_L0; // VMOVAPS and the like; VMOVLPS, VMOVHPS, VMOVQ
    }
    switch (op) {
    case O(ADDSS): case O(ADDSD): case O(SUBSS): case O(SUBSD): case O(MULSS): case O(MULSD): case O(DIVSS):
    case O(DIVSD): case O(MINSS): case O(MINSD): case O(MAXSS): case O(MAXSD): case O(SQRTSS): case O(SQRTSD):
    case O(RSQRTSS): case O(RCPSS): case O(CMPSS): case O(CMPSD): case O(ROUNDSS): case O(ROUNDSD): case O(CVTSS2SD):
    case O(CVTSD2SS): case O(CVTSI2SS): case O(CVTSI2SD): case O(MOVSS_REG): case O(MOVSD_REG):
        return VF_LIG;
    case O(MOVSS_LOAD): case O(MOVSD_LOAD): case O(CVTSS2SI): case O(CVTTSS2SI): case O(CVTSD2SI): case O(CVTTSD2SI):
    case O(UCOMISS): case O(COMISS): case O(UCOMISD): case O(COMISD):
        *nds = 0;
        return VF_LIG;
    case O(MOVLO64): case O(MOVHI64): case O(MOVHLPS): case O(INSERTPS): case O(PINSRB): case O(PINSRW): case O(PINSRD):
    case O(PINSRQ): case O(DPPD): case O(AESENC): case O(AESENCLAST): case O(AESDEC): case O(AESDECLAST): case O(PCLMULQDQ):
        return VF_L0;
    case O(MOVD_ZX): case O(MOVQ_ZX): case O(PHMINPOSUW): case O(PCMPESTRM): case O(PCMPESTRI): case O(PCMPISTRM):
    case O(PCMPISTRI): case O(PEXTRW): case O(AESIMC): case O(AESKEYGENASSIST):
        *nds = 0;
        return VF_L0;
    case O(MOV128): case O(MOVDDUP): case O(MOVSHDUP): case O(MOVSLDUP): case O(SQRTPS): case O(SQRTPD): case O(RSQRTPS):
    case O(RCPPS): case O(ROUNDPS): case O(ROUNDPD): case O(CVTDQ2PS): case O(CVTPS2DQ): case O(CVTTPS2DQ): case O(CVTPS2PD):
    case O(CVTDQ2PD): case O(CVTPD2PS): case O(CVTPD2DQ): case O(CVTTPD2DQ): case O(PSHUFD): case O(PSHUFLW): case O(PSHUFHW):
    case O(PABSB): case O(PABSW): case O(PABSD): case O(PMOVSXBW): case O(PMOVSXBD): case O(PMOVSXBQ): case O(PMOVSXWD):
    case O(PMOVSXWQ): case O(PMOVSXDQ): case O(PMOVZXBW): case O(PMOVZXBD): case O(PMOVZXBQ): case O(PMOVZXWD):
    case O(PMOVZXWQ): case O(PMOVZXDQ): case O(PTEST): case O(MOVMSKPS): case O(MOVMSKPD): case O(PMOVMSKB): case O(CVTPH2PS):
    case O(PERMILPSI): case O(PERMILPDI):
        *nds = 0;
        return VF_PACKED;
    default: return VF_PACKED;
    }
}

// The 256-bit forms whose upper lane reads the source's second 8 (or 4, 2) bytes: the source is
// half as wide as the destination.
static unsigned half_source(unsigned op) {
    switch (op) {
    case O(PMOVSXBW): case O(PMOVSXWD): case O(PMOVSXDQ): case O(PMOVZXBW): case O(PMOVZXWD): case O(PMOVZXDQ):
    case O(CVTPS2PD): case O(CVTDQ2PD): case O(CVTPH2PS):
        return 8;
    case O(PMOVSXBD): case O(PMOVSXWQ): case O(PMOVZXBD): case O(PMOVZXWQ): return 4;
    case O(PMOVSXBQ): case O(PMOVZXBQ): return 2;
    default: return 0;
    }
}
static int narrow(unsigned op) { return op == O(CVTPD2PS) || op == O(CVTPD2DQ) || op == O(CVTTPD2DQ); }
static int by_count(unsigned op) { return op >= O(PSLLW) && op <= O(PSRAD); }
// The upper lane's imm8 where each lane has its own bits.
static unsigned high_imm(unsigned op, unsigned imm) {
    switch (op) {
    case O(SHUFPD): case O(BLENDPD): case O(PERMILPDI): return imm >> 2;
    case O(BLENDPS): case O(PBLENDD): return imm >> 4;
    case O(MPSADBW): return imm >> 3;
    default: return imm;
    }
}

static IrValue zero128(Lift *l) { return ir_conv(l->b, IR_ZEXT, IR_V128, lift_const(l, IR_I64, 0)); }
static IrValue ymmh_value(Lift *l, unsigned reg) { return lift_get(l, IR_V128, X86_SLOT_YMMH(reg)); }
static void clear_upper(Lift *l, unsigned reg) { lift_put(l, X86_SLOT_YMMH(reg), zero128(l)); }

// One lane of a VEX operation: dst op= (first source v's value) and s, s at src in the state (a
// register's slot) or none yet (memory: IR_NONE), `tmp` where to move it.
void lift_vex_lane(Lift *l, unsigned op, unsigned dst, unsigned v, int nds, IrValue s, uint32_t src, uint32_t tmp,
                     unsigned extra, unsigned imm) {
    if (src == IR_NONE || (nds && dst != v && src == X86_SLOT_XMM(dst))) {
        src = tmp;
    }
    if (nds && dst != v) lift_put(l, X86_SLOT_XMM(dst), xmm_value(l, v));
    rm_op(l, op, dst, extra | X86_SSE_VEX, s, src, imm);
}

// A memory operand of 32 bytes, as two v128: the aligned moves fault (#GP) unless it is aligned.
void lift_load256(Lift *l, const LiftOperand *m, int aligned, IrValue *lo, IrValue *hi) {
    if (aligned)
        ir_exit_if(l->b, cmp(l, IR_NE, bin(l, IR_AND, m->addr, K(l, IR_I64, 31)), K(l, IR_I64, 0)), IR_TRAP_GENERAL, 0);
    *lo = lift_load(l, IR_V128, m->addr, m->flags);
    *hi = lift_load(l, IR_V128, bin(l, IR_ADD, m->addr, K(l, IR_I64, 16)), m->flags);
}

// The aligned moves (VMOVAPS, VMOVDQA, VMOVNTPS, VMOVNTDQA, ...): of the VEX forms only they fault
// on an unaligned operand.
static int vex_aligned(const Entry *e, unsigned op) { return (e->flags & E_ALIGNED) && (op == O(MOV128) || e->kind == K_STORE); }

static int vex_rm(Lift *l, const Entry *e, unsigned op, int wide, int nds, unsigned imm) {
    unsigned dst = xmm_reg(l), v = l->d.vvvv & 15, extra = (rex_w(l) ? X86_SSE_W : 0) | (is_reg(l) ? 0 : X86_SSE_MEMORY);
    int aligned = vex_aligned(e, op);
    if (!wide) {
        IrValue s;
        uint32_t src = IR_NONE;
        if (is_reg(l)) {
            src = X86_SLOT_XMM(xmm_rm(l));
            s = xmm_value(l, xmm_rm(l));
        } else {
            LiftOperand m = lift_rm(l, e->msize);
            s = lift_load(l, lift_type(e->msize), m.addr, e->msize == 16 && aligned ? IR_MEM_ALIGNED | m.flags : m.flags);
        }
        lift_vex_lane(l, op, dst, v, nds, s, src, X86_SLOT_XTMP, extra, imm);
        clear_upper(l, dst);
        return 0;
    }
    unsigned half = half_source(op);
    IrValue lo, hi;
    uint32_t src_lo = IR_NONE, src_hi = IR_NONE;
    if (is_reg(l)) {
        unsigned rm = xmm_rm(l);
        lo = xmm_value(l, rm);
        src_lo = X86_SLOT_XMM(rm);
        if (half) hi = ir_vec_imm(l->b, IR_VBSHR, lo, half);
        else if (by_count(op)) hi = lo, src_hi = src_lo;
        else hi = ymmh_value(l, rm), src_hi = X86_SLOT_YMMH(rm);
    } else if (half || by_count(op)) {
        unsigned bytes = by_count(op) ? 16 : 2 * half;
        LiftOperand m = lift_rm(l, bytes);
        lo = as_v128(l, lift_load(l, lift_type(bytes), m.addr, m.flags));
        hi = half ? ir_vec_imm(l->b, IR_VBSHR, lo, half) : lo;
    } else {
        LiftOperand m = lift_rm(l, 32);
        lift_load256(l, &m, aligned, &lo, &hi);
    }
    if (narrow(op)) { // 256 bits to the low 128: the upper lane's result through xtmp
        lift_vex_lane(l, op, dst, v, 0, lo, src_lo, X86_SLOT_XTMP, extra, imm);
        lift_vex_lane(l, op, X86_SSE_REG_XTMP, v, 0, hi, src_hi, X86_SLOT_SCRATCH, extra | X86_SSE_HIGH, imm);
        IrValue low = xmm_value(l, dst), up = lift_get(l, IR_V128, X86_SLOT_XTMP);
        lift_put(l, X86_SLOT_XMM(dst), ir_vec(l->b, IR_VUNPCKL, 3, low, up));
        clear_upper(l, dst);
        return 0;
    }
    lift_vex_lane(l, op, dst, v, nds, lo, src_lo, X86_SLOT_XTMP, extra, imm);
    lift_vex_lane(l, op, X86_SSE_REG_YMMH + dst, X86_SSE_REG_YMMH + v, nds, hi, src_hi, X86_SLOT_SCRATCH, extra | X86_SSE_HIGH,
             high_imm(op, imm));
    return 0;
}

// VPTEST, VTESTPS, VTESTPD (map 2, 0E, 0F, 17) of 128 or 256 bits: ZF when the sign bits (all bits
// for VPTEST) of reg AND r/m are zero, CF when those of r/m AND NOT reg are; AF, OF, PF, SF zero.
static void vex_test(Lift *l, unsigned opcode, int wide) {
    unsigned reg = xmm_reg(l);
    IrValue a[2], s[2];
    a[0] = xmm_value(l, reg);
    a[1] = wide ? ymmh_value(l, reg) : IR_NONE;
    if (is_reg(l)) {
        s[0] = xmm_value(l, xmm_rm(l));
        s[1] = wide ? ymmh_value(l, xmm_rm(l)) : IR_NONE;
    } else if (wide) {
        LiftOperand m = lift_rm(l, 32);
        lift_load256(l, &m, 0, &s[0], &s[1]);
    } else {
        LiftOperand m = lift_rm(l, 16);
        s[0] = lift_load(l, IR_V128, m.addr, m.flags);
    }
    IrValue signs = opcode == 0x17 ? IR_NONE
                    : ir_vec(l->b, IR_VSPLAT, opcode == 0x0e ? 2 : 3,
                             K(l, opcode == 0x0e ? IR_I32 : IR_I64, opcode == 0x0e ? 0x80000000u : UINT64_C(1) << 63), IR_NONE);
    IrValue and_ = IR_NONE, andn = IR_NONE;
    for (int i = 0; i < (wide ? 2 : 1); ++i) {
        IrValue x = bin(l, IR_AND, a[i], s[i]), y = bin(l, IR_ANDN, a[i], s[i]);
        if (signs != IR_NONE) x = bin(l, IR_AND, x, signs), y = bin(l, IR_AND, y, signs);
        and_ = and_ == IR_NONE ? x : bin(l, IR_OR, and_, x);
        andn = andn == IR_NONE ? y : bin(l, IR_OR, andn, y);
    }
    // a v128 is zero when its two quadwords are
    IrValue zf = cmp(l, IR_EQ, bin(l, IR_OR, low_part(l, and_, 8), low_part(l, ir_vec_imm(l->b, IR_VBSHR, and_, 8), 8)), K(l, IR_I64, 0));
    IrValue cf = cmp(l, IR_EQ, bin(l, IR_OR, low_part(l, andn, 8), low_part(l, ir_vec_imm(l->b, IR_VBSHR, andn, 8), 8)), K(l, IR_I64, 0));
    IrValue bits = bin(l, IR_OR, sel(l, zf, K(l, IR_I64, 0x40), K(l, IR_I64, 0)), sel(l, cf, K(l, IR_I64, 1), K(l, IR_I64, 0)));
    lift_set_flags_bits(l, bits);
}

int lift_sse_vex_test(Lift *l, int wide) {
    vex_test(l, l->d.opcode, wide);
    return 0;
}

// The VEX forms of the instructions of the table, and of special()'s that have one: 0, or -1 when
// the instruction is not one of them.
int lift_sse_vex(Lift *l) {
    const X86Decoded *d = &l->d;
    int wide = d->vl != 0;
    unsigned v = d->vvvv & 15;
    // VMOVD and VMOVQ to r/m, VPEXTRx and VEXTRACTPS, VLDMXCSR and VSTMXCSR: 128 bits, no vvvv
    if ((d->map == 1 && d->opcode == 0x7e && d->pp == P) || (d->map == 3 && d->opcode >= 0x14 && d->opcode <= 0x17 && d->pp == P) ||
        (d->map == 1 && d->opcode == 0xae && d->pp == N && !is_reg(l) && ((d->modrm >> 3) & 7) - 2u <= 1)) {
        if (wide || v) lift_illegal(l);
        else special(l);
        return 0;
    }
    const Entry *e = find(d);
    if (!e || (e->flags & E_MMX) || e->op == O(PBLENDVB) || e->op == O(BLENDVPS) || e->op == O(BLENDVPD)) return -1;
    if (((e->flags & E_MEM_ONLY) && is_reg(l)) || ((e->flags & E_REG_ONLY) && !is_reg(l))) {
        lift_illegal(l);
        return 0;
    }
    unsigned op = is_reg(l) && e->regop ? e->regop : e->op;
    if (op == O(PSRLVD) && rex_w(l)) op = O(PSRLVQ);
    if (op == O(PSLLVD) && rex_w(l)) op = O(PSLLVQ);
    int nds, shape = vex_shape(e, op, &nds);
    if (e->kind == K_SHIFT_IMM) nds = 0;
    // W0 only: VPERMILPS/PD, VCVTPH2PS, VPBLENDD, VPSRAVD
    int w0 = (e->flags & E_VEX) && op != O(PSRLVD) && op != O(PSRLVQ) && op != O(PSLLVD) && op != O(PSLLVQ);
    if ((shape == VF_L0 && wide) || (!nds && e->kind != K_SHIFT_IMM && e->kind != K_STORE && v) || (w0 && rex_w(l))) {
        lift_illegal(l);
        return 0;
    }
    if (shape != VF_PACKED) wide = 0;
    unsigned imm = e->flags & E_IMM ? imm8(l) : 0;
    unsigned w = rex_w(l) ? X86_SSE_W : 0;
    switch (e->kind) {
    case K_RM:
        if (e->op == O(MOVDDUP) && wide && !is_reg(l)) { // VMOVDDUP ymm, m256
            LiftOperand m = lift_rm(l, 32);
            IrValue lo, hi;
            lift_load256(l, &m, 0, &lo, &hi);
            lift_vex_lane(l, op, xmm_reg(l), 0, 0, lo, IR_NONE, X86_SLOT_XTMP, X86_SSE_MEMORY, 0);
            lift_vex_lane(l, op, X86_SSE_REG_YMMH + xmm_reg(l), 0, 0, hi, IR_NONE, X86_SLOT_SCRATCH, X86_SSE_MEMORY | X86_SSE_HIGH, 0);
            return 0;
        }
        return vex_rm(l, e, op, wide, nds, imm);
    case K_STORE: {
        unsigned reg = xmm_reg(l);
        if (is_reg(l)) { // a move between registers, the other way round
            unsigned rm = xmm_rm(l);
            if (op == O(MOVSS_REG) || op == O(MOVSD_REG)) { // VMOVSS xmm1(rm), xmm2(vvvv), xmm3(reg)
                IrValue s = xmm_value(l, reg);
                if (rm != v) lift_put(l, X86_SLOT_XMM(rm), xmm_value(l, v));
                lanes(l, op, rm, s, 0);
            } else if (op == O(MOVQ_ZX)) {
                if (v) {
                    lift_illegal(l);
                    return 0;
                }
                lanes(l, op, rm, xmm_value(l, reg), 0);
            } else {
                if (v) {
                    lift_illegal(l);
                    return 0;
                }
                IrValue hi = wide ? ymmh_value(l, reg) : zero128(l);
                lift_put(l, X86_SLOT_XMM(rm), xmm_value(l, reg));
                lift_put(l, X86_SLOT_YMMH(rm), hi);
                return 0;
            }
            clear_upper(l, rm);
            return 0;
        }
        if (v) {
            lift_illegal(l);
            return 0;
        }
        int aligned = vex_aligned(e, op);
        if (wide) { // 32 bytes as one store, from the scratch
            LiftOperand m = lift_rm(l, 32);
            if (aligned)
                ir_exit_if(l->b, cmp(l, IR_NE, bin(l, IR_AND, m.addr, K(l, IR_I64, 31)), K(l, IR_I64, 0)), IR_TRAP_GENERAL, 0);
            ir_put(l->b, X86_SLOT_XTMP, xmm_value(l, reg));
            ir_put(l->b, X86_SLOT_SCRATCH, ymmh_value(l, reg));
            lift_forget(l, X86_SLOT_XTMP);
            lift_forget(l, X86_SLOT_SCRATCH);
            ir_store_state(l->b, m.addr, X86_SLOT_XTMP, 32, IR_NONE, m.flags);
            return 0;
        }
        LiftOperand m = lift_rm(l, e->msize);
        IrValue val = e->msize == 16 ? xmm_value(l, reg) : xmm_part(l, reg, e->flags & E_HIGH ? 8 : 0, e->msize);
        ir_store(l->b, m.addr, val, e->msize == 16 && aligned ? IR_MEM_ALIGNED | m.flags : m.flags);
        return 0;
    }
    case K_GPR_OUT: {
        unsigned size = (e->flags & E_W_SIZE) && w ? 8 : 4;
        uint32_t src;
        IrValue s = operand(l, e->msize, 0, &src), r;
        if (e->op == O(PMOVMSKB)) {
            r = ir_vec_imm(l->b, IR_VMOVMSK8, s, 0);
            if (wide) r = bin(l, IR_OR, r, bin(l, IR_SHL, ir_vec_imm(l->b, IR_VMOVMSK8, ymmh_value(l, xmm_rm(l)), 0), K(l, IR_I32, 16)));
            r = lift_zext(l, r, IR_I64);
        } else {
            stage(l, s, src);
            if (wide) { // VMOVMSKPS, VMOVMSKPD ymm: each lane's, the upper one's above
                IrValue rl = call(l, e->op, 0, X86_SSE_VEX, src, 0), rh = call(l, e->op, 0, X86_SSE_VEX, X86_SLOT_YMMH(xmm_rm(l)), 0);
                r = bin(l, IR_OR, rl, bin(l, IR_SHL, rh, K(l, IR_I64, e->op == O(MOVMSKPS) ? 4 : 2)));
            } else if ((r = to_integer(l, e->op, e->op | w | X86_SSE_VEX, s, src, size)) == IR_NONE) {
                r = call(l, e->op, 0, w | X86_SSE_VEX, src, imm);
            }
        }
        lift_write_reg(l, lift_modrm_reg(l), size, lift_zext(l, r, lift_type(size)));
        return 0;
    }
    case K_GPR_IN: {
        unsigned size = (e->flags & E_W_SIZE) && w ? 8 : e->msize;
        if (op == X86_SSE_MOVD_ZX && size == 8) op = X86_SSE_MOVQ_ZX;
        if (op == X86_SSE_PINSRD && size == 8) op = X86_SSE_PINSRQ;
        IrValue x;
        if (is_reg(l)) x = lift_zext(l, lift_read_reg(l, xmm_rm(l), size < 4 ? 4 : size), lift_type(size));
        else {
            LiftOperand m = lift_rm(l, size);
            x = lift_read(l, &m);
        }
        unsigned reg = xmm_reg(l);
        if (nds && reg != v) lift_put(l, X86_SLOT_XMM(reg), xmm_value(l, v));
        if (lanes(l, op, reg, x, 0)) {
            put_tmp(l, x);
            if (from_integer(l, op, op | reg << X86_SSE_DST_SHIFT | w | X86_SSE_VEX, reg, x))
                call(l, op, reg, w | X86_SSE_VEX, X86_SLOT_XTMP, imm);
        }
        clear_upper(l, reg);
        return 0;
    }
    case K_FLAGS: {
        if (e->op == O(PTEST)) {
            vex_test(l, 0x17, wide);
            return 0;
        }
        uint32_t src;
        IrValue s = operand(l, e->msize, 0, &src);
        stage(l, s, src);
        if (!scalar_float(l, e->op, e->op | xmm_reg(l) << X86_SSE_DST_SHIFT | X86_SSE_VEX, xmm_reg(l), s, src, 0)) return 0;
        IrValue r = call(l, e->op, xmm_reg(l), w | X86_SSE_VEX, src, imm);
        lift_set_flags_bits(l, r);
        if (e->op == O(PCMPESTRI) || e->op == O(PCMPISTRI))
            lift_write_reg(l, X86_RCX, 4, ir_conv(l->b, IR_TRUNC, IR_I32, ir_bin(l->b, IR_SHR, r, lift_const(l, IR_I64, 32))));
        if (e->op == O(PCMPESTRM) || e->op == O(PCMPISTRM)) clear_upper(l, 0);
        return 0;
    }
    default: { // K_SHIFT_IMM: the destination is vvvv
        static const uint16_t ops[3][8] = {
            {0, 0, O(PSRLWI), 0, O(PSRAWI), 0, O(PSLLWI), 0},
            {0, 0, O(PSRLDI), 0, O(PSRADI), 0, O(PSLLDI), 0},
            {0, 0, O(PSRLQI), O(PSRLDQ), 0, 0, O(PSLLQI), O(PSLLDQ)},
        };
        op = ops[l->d.opcode - 0x71][(l->d.modrm >> 3) & 7];
        if (!op) {
            lift_illegal(l);
            return 0;
        }
        unsigned rm = xmm_rm(l);
        if (lanes(l, op, v, xmm_value(l, rm), imm)) call(l, op, v, X86_SSE_VEX, X86_SLOT_XMM(rm), imm);
        if (!wide) clear_upper(l, v);
        else if (lanes(l, op, X86_SSE_REG_YMMH + v, ymmh_value(l, rm), imm))
            call(l, op, X86_SSE_REG_YMMH + v, X86_SSE_VEX | X86_SSE_HIGH, X86_SLOT_YMMH(rm), imm);
        return 0;
    }
    }
}

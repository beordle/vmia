// The SSE instructions of x86-64-v2 (SSE to SSE4.2 but the string comparisons PCMPxSTRx) in the
// IR (lift_internal.h). Moves to memory and lane extractions are IR operations; everything that
// computes is one call of x86_sse_helper (sse.h), with the source in an XMM register or put into
// X86CpuState.xtmp after its load. A legacy SSE instruction with a 16-byte memory operand faults
// on an unaligned one unless it is one of the unaligned moves (IR_MEM_ALIGNED). MMX (the forms
// without a 66 prefix of the integer instructions) is not lifted.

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
    E_HIGH = 16,  // K_STORE: the high 8 bytes
    E_W_SIZE = 32, // K_GPR_IN, K_GPR_OUT: 4 or 8 bytes by REX.W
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
};

static const Entry *find(const X86Decoded *d) {
    for (size_t i = 0; i < sizeof entries / sizeof entries[0]; ++i)
        if (entries[i].map == d->map && entries[i].opcode == d->opcode && entries[i].pp == d->pp) return &entries[i];
    return NULL;
}

static unsigned xmm_reg(const Lift *l) { return lift_modrm_reg(l); }
static unsigned xmm_rm(const Lift *l) { return (l->d.modrm & 7u) | ((l->d.ext & 1u) << 3); }
static int is_reg(const Lift *l) { return (l->d.modrm >> 6) == 3; }
static unsigned imm8(const Lift *l) { return l->code[l->d.imm_pos]; }
static int rex_w(const Lift *l) { return (l->d.ext & 8u) != 0; }

// The value v (an integer of up to 8 bytes, or v128) into xtmp.
static void put_tmp(Lift *l, IrValue v) {
    IrType t = ir_value_type(l->b, v);
    if (t != IR_V128) {
        if (t == IR_I8 || t == IR_I16) v = lift_zext(l, v, IR_I32);
        v = ir_conv(l->b, IR_ZEXT, IR_V128, v);
    }
    lift_put(l, X86_SLOT_XTMP, v);
}

// The source operand, from ModRM.rm: its offset in the state, after its load into xtmp.
static uint32_t source(Lift *l, unsigned msize, unsigned flags) {
    if (is_reg(l)) return X86_SLOT_XMM(xmm_rm(l));
    LiftOperand m = lift_rm(l, msize);
    IrValue v = lift_load(l, lift_type(msize), m.addr, msize == 16 && (flags & E_ALIGNED) ? IR_MEM_ALIGNED | m.flags : m.flags);
    put_tmp(l, v);
    return X86_SLOT_XTMP;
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

// MOVD and MOVQ to a general register or memory (66 0F 7E), PEXTRx and EXTRACTPS (66 0F 3A 14..17),
// MOVNTI (0F C3), LDMXCSR and STMXCSR (0F AE /2, /3), CRC32 (F2 0F 38 F0, F1). -1: not one of them.
static int special(Lift *l) {
    const X86Decoded *d = &l->d;
    if (d->map == 1 && d->opcode == 0x7e && d->pp == P) {
        unsigned size = rex_w(l) ? 8 : 4;
        IrValue v = xmm_part(l, xmm_reg(l), 0, size);
        LiftOperand dst = lift_rm(l, size);
        if (!dst.mem) dst.reg = xmm_rm(l);
        lift_write(l, &dst, v);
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
    if (d->map == 1 && d->opcode == 0x77 && d->pp == N) return 0; // EMMS: no x87 state to tag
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
    switch (e->kind) {
    case K_RM: {
        unsigned op = is_reg(l) && e->regop ? e->regop : e->op;
        uint32_t src = source(l, e->msize, e->flags);
        call(l, op, xmm_reg(l), w | (is_reg(l) ? 0 : X86_SSE_MEMORY), src, imm);
        return 0;
    }
    case K_STORE: {
        if (is_reg(l)) { // a move between registers, the other way round
            call(l, e->op, xmm_rm(l), 0, X86_SLOT_XMM(xmm_reg(l)), 0);
            return 0;
        }
        LiftOperand m = lift_rm(l, e->msize);
        IrValue v = e->msize == 16 ? xmm_value(l, xmm_reg(l)) : xmm_part(l, xmm_reg(l), e->flags & E_HIGH ? 8 : 0, e->msize);
        ir_store(l->b, m.addr, v, e->msize == 16 && (e->flags & E_ALIGNED) ? IR_MEM_ALIGNED | m.flags : m.flags);
        return 0;
    }
    case K_GPR_OUT: {
        uint32_t src = source(l, e->msize, e->flags);
        IrValue r = call(l, e->op, 0, w, src, imm);
        unsigned size = (e->flags & E_W_SIZE) && w ? 8 : 4;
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
        put_tmp(l, v);
        call(l, op, xmm_reg(l), w, X86_SLOT_XTMP, imm);
        return 0;
    }
    case K_FLAGS: {
        uint32_t src = source(l, e->msize, e->flags);
        IrValue r = call(l, e->op, xmm_reg(l), 0, src, 0);
        lift_set_flags_bits(l, r);
        return 0;
    }
    default: { // K_SHIFT_IMM
        static const uint16_t ops[3][8] = {
            {0, 0, O(PSRLWI), 0, O(PSRAWI), 0, O(PSLLWI), 0},
            {0, 0, O(PSRLDI), 0, O(PSRADI), 0, O(PSLLDI), 0},
            {0, 0, O(PSRLQI), O(PSRLDQ), 0, 0, O(PSLLQI), O(PSLLDQ)},
        };
        unsigned op = ops[l->d.opcode - 0x71][(l->d.modrm >> 3) & 7];
        if (!op) {
            lift_illegal(l);
            return 0;
        }
        call(l, op, xmm_rm(l), 0, X86_SLOT_XMM(xmm_rm(l)), imm);
        return 0;
    }
    }
}

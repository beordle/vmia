// The instructions of x86-64-v3 beyond x86-64-v2 in the IR (lift_internal.h, refactor/37-ir.md
// "AVX"): every VEX instruction, and MOVBE, the XSAVE family and XGETBV. A VEX form of an SSE
// instruction is lift_sse's (lift_sse_vex); here are those only VEX has: broadcasts, the
// permutations and inserts of 128-bit halves, FMA, F16C's VCVTPS2PH, the blends of four operands,
// masked moves, gathers, VZEROUPPER and VZEROALL, BMI1 and BMI2. A 256-bit register is its two
// 16-byte slots (X86_SLOT_XMM and X86_SLOT_YMMH); a VEX instruction that writes 128 bits of one
// zeroes the upper slot.

#include "lift_internal.h"
#include "avx.h"
#include "sse.h"

enum { N = X86_PP_NONE, P = X86_PP_66, S = X86_PP_F3, D = X86_PP_F2 };

static IrValue K(Lift *l, IrType ty, uint64_t v) { return lift_const(l, ty, v); }
static IrValue K64(Lift *l, uint64_t v) { return lift_const(l, IR_I64, v); }
static IrValue K32(Lift *l, uint64_t v) { return lift_const(l, IR_I32, v); }
static IrValue bin(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_bin(l->b, op, x, y); }
static IrValue cmp(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_cmp(l->b, op, x, y); }
static IrValue sel(Lift *l, IrValue c, IrValue x, IrValue y) { return ir_select(l->b, c, x, y); }

static int is_reg(const Lift *l) { return (l->d.modrm >> 6) == 3; }
static unsigned reg_of(const Lift *l) { return lift_modrm_reg(l); }
static unsigned rm_of(const Lift *l) { return (l->d.modrm & 7u) | ((l->d.ext & 1u) << 3); }
static unsigned vvvv(const Lift *l) { return l->d.vvvv & 15u; }
static int w1(const Lift *l) { return (l->d.ext & 8u) != 0; }
static unsigned imm8(const Lift *l) { return l->code[l->d.imm_pos]; }

static IrValue zero128(Lift *l) { return ir_conv(l->b, IR_ZEXT, IR_V128, K64(l, 0)); }
static IrValue xmm(Lift *l, unsigned r) { return lift_get(l, IR_V128, X86_SLOT_XMM(r)); }
static IrValue ymmh(Lift *l, unsigned r) { return lift_get(l, IR_V128, X86_SLOT_YMMH(r)); }
static void set_ymm(Lift *l, unsigned r, IrValue lo, IrValue hi) {
    lift_put(l, X86_SLOT_XMM(r), lo);
    lift_put(l, X86_SLOT_YMMH(r), hi);
}

// A v128 of two i64, low first.
static IrValue pair64(Lift *l, IrValue lo, IrValue hi) {
    return bin(l, IR_OR, ir_conv(l->b, IR_ZEXT, IR_V128, lo), ir_vec_imm(l->b, IR_VBSHL, ir_conv(l->b, IR_ZEXT, IR_V128, hi), 8));
}
// Bytes [offset, offset + n) of v (a v128) as an integer of n bytes (4 or 8).
static IrValue part(Lift *l, IrValue v, unsigned offset, unsigned n) {
    if (offset) v = ir_vec_imm(l->b, IR_VBSHR, v, offset);
    return ir_conv(l->b, IR_TRUNC, n == 8 ? IR_I64 : IR_I32, v);
}

// The source operand of 32 (wide) or 16 bytes, r/m: its two halves (hi zero when not wide).
static void source(Lift *l, int wide, IrValue *lo, IrValue *hi) {
    if (is_reg(l)) {
        *lo = xmm(l, rm_of(l));
        *hi = wide ? ymmh(l, rm_of(l)) : zero128(l);
    } else if (wide) {
        LiftOperand m = lift_rm(l, 32);
        lift_load256(l, &m, 0, lo, hi);
    } else {
        LiftOperand m = lift_rm(l, 16);
        *lo = lift_load(l, IR_V128, m.addr, m.flags);
        *hi = zero128(l);
    }
}

static IrValue call(Lift *l, const IrHelper *h, uint64_t desc, IrValue x, IrValue y) {
    lift_sync(l);
    IrValue r = ir_call(l->b, h, IR_I64, K64(l, desc), x, y);
    lift_sync(l);
    return r;
}

static void flag(Lift *l, uint32_t slot, IrValue v) { lift_put(l, slot, lift_zext(l, v, IR_I32)); }

// ---- BMI1, BMI2 -----------------------------------------------------------------------------------

static void bmi(Lift *l) {
    const X86Decoded *d = &l->d;
    unsigned size = w1(l) ? 8 : 4, bits = 8 * size, op = d->opcode, pp = d->pp, group = (d->modrm >> 3) & 7;
    IrType t = size == 8 ? IR_I64 : IR_I32;
    if (d->vl || (d->map == 3 && vvvv(l))) { // VEX.LZ; RORX has no vvvv
        lift_illegal(l);
        return;
    }
    if (d->map == 3) { // RORX
        LiftOperand src = lift_rm(l, size);
        IrValue x = lift_read(l, &src);
        lift_write_reg(l, reg_of(l), size, bin(l, IR_ROR, x, K(l, t, imm8(l) & (bits - 1))));
        return;
    }
    IrValue zero = K(l, t, 0);
    switch (op) {
    case 0xf2: { // ANDN
        LiftOperand src = lift_rm(l, size);
        IrValue r = bin(l, IR_ANDN, lift_read_reg(l, vvvv(l), size), lift_read(l, &src));
        lift_write_reg(l, reg_of(l), size, r);
        flag(l, X86_SLOT_ZF, cmp(l, IR_EQ, r, zero));
        flag(l, X86_SLOT_SF, cmp(l, IR_LTS, r, zero));
        flag(l, X86_SLOT_CF, K32(l, 0));
        flag(l, X86_SLOT_OF, K32(l, 0));
        return;
    }
    case 0xf3: { // BLSR, BLSMSK, BLSI
        if (group < 1 || group > 3) {
            lift_illegal(l);
            return;
        }
        LiftOperand src = lift_rm(l, size);
        IrValue x = lift_read(l, &src), m1 = bin(l, IR_SUB, x, K(l, t, 1)), r;
        IrValue z = cmp(l, IR_EQ, x, zero);
        if (group == 1) r = bin(l, IR_AND, x, m1);
        else if (group == 2) r = bin(l, IR_XOR, x, m1);
        else r = bin(l, IR_AND, x, ir_un(l->b, IR_NEG, x));
        lift_write_reg(l, vvvv(l), size, r);
        flag(l, X86_SLOT_ZF, cmp(l, IR_EQ, r, zero));
        flag(l, X86_SLOT_SF, cmp(l, IR_LTS, r, zero));
        flag(l, X86_SLOT_CF, group == 3 ? cmp(l, IR_EQ, z, K32(l, 0)) : z);
        flag(l, X86_SLOT_OF, K32(l, 0));
        return;
    }
    case 0xf5:
        if (pp == N) { // BZHI
            LiftOperand src = lift_rm(l, size);
            IrValue x = lift_read(l, &src);
            IrValue n = bin(l, IR_AND, lift_read_reg(l, vvvv(l), size), K(l, t, 0xff));
            IrValue inside = cmp(l, IR_LTU, n, K(l, t, bits));
            IrValue r = sel(l, inside, bin(l, IR_AND, x, bin(l, IR_SUB, bin(l, IR_SHL, K(l, t, 1), n), K(l, t, 1))), x);
            lift_write_reg(l, reg_of(l), size, r);
            flag(l, X86_SLOT_ZF, cmp(l, IR_EQ, r, zero));
            flag(l, X86_SLOT_SF, cmp(l, IR_LTS, r, zero));
            flag(l, X86_SLOT_CF, cmp(l, IR_EQ, inside, K32(l, 0)));
            flag(l, X86_SLOT_OF, K32(l, 0));
            return;
        }
        if (pp == S || pp == D) { // PEXT, PDEP
            LiftOperand src = lift_rm(l, size);
            IrValue mask = lift_zext(l, lift_read(l, &src), IR_I64), x = lift_zext(l, lift_read_reg(l, vvvv(l), size), IR_I64);
            IrValue r = ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, pp == S ? X86_AVX_PEXT : X86_AVX_PDEP), x, mask);
            lift_write_reg(l, reg_of(l), size, lift_zext(l, r, t));
            return;
        }
        break;
    case 0xf6:
        if (pp == D) { // MULX: reg the high half, vvvv the low, of RDX times r/m (unsigned); no flags
            LiftOperand src = lift_rm(l, size);
            IrValue y = lift_read(l, &src), x = lift_read_reg(l, X86_RDX, size), hi, lo;
            if (size == 8) {
                hi = bin(l, IR_UMULH, x, y);
                lo = bin(l, IR_MUL, x, y);
            } else {
                IrValue p = bin(l, IR_MUL, lift_zext(l, x, IR_I64), lift_zext(l, y, IR_I64));
                lo = lift_zext(l, p, IR_I32);
                hi = lift_zext(l, bin(l, IR_SHR, p, K64(l, 32)), IR_I32);
            }
            lift_write_reg(l, vvvv(l), size, lo);
            lift_write_reg(l, reg_of(l), size, hi); // the high half when both are one register
            return;
        }
        break;
    case 0xf7: {
        LiftOperand src = lift_rm(l, size);
        IrValue x = lift_read(l, &src), c = lift_read_reg(l, vvvv(l), size), r;
        if (pp == N) { // BEXTR: c's bits 0..7 the start, 8..15 the length
            IrValue start = bin(l, IR_AND, c, K(l, t, 0xff)), len = bin(l, IR_AND, bin(l, IR_SHR, c, K(l, t, 8)), K(l, t, 0xff));
            r = sel(l, cmp(l, IR_LTU, start, K(l, t, bits)), bin(l, IR_SHR, x, start), zero);
            r = sel(l, cmp(l, IR_LTU, len, K(l, t, bits)), bin(l, IR_AND, r, bin(l, IR_SUB, bin(l, IR_SHL, K(l, t, 1), len), K(l, t, 1))), r);
            lift_write_reg(l, reg_of(l), size, r);
            flag(l, X86_SLOT_ZF, cmp(l, IR_EQ, r, zero));
            flag(l, X86_SLOT_CF, K32(l, 0));
            flag(l, X86_SLOT_OF, K32(l, 0));
            return;
        }
        IrValue n = bin(l, IR_AND, c, K(l, t, bits - 1)); // SHLX, SARX, SHRX: no flags
        r = bin(l, pp == P ? IR_SHL : pp == S ? IR_SAR : IR_SHR, x, n);
        lift_write_reg(l, reg_of(l), size, r);
        return;
    }
    default: break;
    }
    lift_illegal(l);
}

// ---- Moves of whole halves and elements ----------------------------------------------------------

// VBROADCASTSS, VBROADCASTSD, VBROADCASTF128, VPBROADCASTB/W/D/Q, VBROADCASTI128 (map 2).
static void broadcast(Lift *l, unsigned op, int wide) {
    unsigned n = op == 0x78 ? 1 : op == 0x79 ? 2 : op == 0x18 || op == 0x58 ? 4 : op == 0x19 || op == 0x59 ? 8 : 16;
    if (n == 16) { // a 128-bit memory operand to both halves
        if (is_reg(l) || !wide) {
            lift_illegal(l);
            return;
        }
        LiftOperand m = lift_rm(l, 16);
        IrValue v = lift_load(l, IR_V128, m.addr, m.flags);
        set_ymm(l, reg_of(l), v, v);
        return;
    }
    if (op == 0x19 && !wide) {
        lift_illegal(l);
        return;
    }
    IrValue x;
    if (is_reg(l)) {
        x = ir_conv(l->b, IR_TRUNC, n == 8 ? IR_I64 : IR_I32, xmm(l, rm_of(l)));
    } else {
        LiftOperand m = lift_rm(l, n);
        x = lift_load(l, lift_type(n), m.addr, m.flags);
        if (n < 4) x = lift_zext(l, x, IR_I32);
    }
    unsigned log2 = n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3;
    IrValue v = ir_vec(l->b, IR_VSPLAT, log2, x, IR_NONE);
    set_ymm(l, reg_of(l), v, wide ? v : zero128(l));
}

// VPERM2F128, VPERM2I128 (imm: each half from one of the four, or zero), VINSERTF128,
// VINSERTI128, VEXTRACTF128, VEXTRACTI128 (map 3).
static void halves(Lift *l, unsigned op) {
    unsigned imm = imm8(l), dst = reg_of(l), v = vvvv(l);
    if (op == 0x19 || op == 0x39) { // VEXTRACTx128 xmm/m128, ymm (reg), imm
        IrValue x = imm & 1 ? ymmh(l, dst) : xmm(l, dst);
        if (is_reg(l)) {
            set_ymm(l, rm_of(l), x, zero128(l));
        } else {
            LiftOperand m = lift_rm(l, 16);
            ir_store(l->b, m.addr, x, m.flags);
        }
        return;
    }
    IrValue lo = xmm(l, v), hi = ymmh(l, v);
    if (op == 0x18 || op == 0x38) { // VINSERTx128 ymm, ymm (vvvv), xmm/m128, imm
        IrValue x;
        if (is_reg(l)) x = xmm(l, rm_of(l));
        else {
            LiftOperand m = lift_rm(l, 16);
            x = lift_load(l, IR_V128, m.addr, m.flags);
        }
        if (imm & 1) hi = x;
        else lo = x;
        set_ymm(l, dst, lo, hi);
        return;
    }
    IrValue s_lo, s_hi; // VPERM2x128 ymm, ymm (vvvv), ymm/m256, imm
    source(l, 1, &s_lo, &s_hi);
    IrValue four[4] = {lo, hi, s_lo, s_hi}, r[2];
    for (unsigned h = 0; h < 2; ++h) {
        unsigned c = imm >> (4 * h);
        r[h] = c & 8 ? zero128(l) : four[c & 3];
    }
    set_ymm(l, dst, r[0], r[1]);
}

// ---- Through the helpers --------------------------------------------------------------------------

static IrValue permute_qpair(Lift *l, IrValue lo, IrValue hi, unsigned s0, unsigned s1) {
    IrValue h0 = (s0 & 2u) ? hi : lo;
    IrValue h1 = (s1 & 2u) ? hi : lo;
    if ((s0 & 2u) == (s1 & 2u)) {
        unsigned sh = ((s0 & 1u) ? 0x0eu : 0x04u) | (((s1 & 1u) ? 0x0eu : 0x04u) << 4);
        return sh == 0xe4u ? h0 : ir_vec_imm(l->b, IR_VSHUF32, h0, sh);
    }
    if ((s0 & 1u) == 0 && (s1 & 1u) == 0) return ir_vec(l->b, IR_VUNPCKL, 3, h0, h1);
    if ((s0 & 1u) == 1 && (s1 & 1u) == 1) return ir_vec(l->b, IR_VUNPCKH, 3, h0, h1);
    IrValue a0 = (s0 & 1u) ? ir_vec_imm(l->b, IR_VBSHR, h0, 8) : h0;
    IrValue a1 = (s1 & 1u) ? ir_vec_imm(l->b, IR_VBSHR, h1, 8) : h1;
    return ir_vec(l->b, IR_VUNPCKL, 3, a0, a1);
}

static IrValue permute_dwords128(Lift *l, IrValue lo, IrValue hi, IrValue idx,
                                 IrValue m7, IrValue mul4, IrValue add0123, IrValue x10) {
    IrBlock *b = l->b;
    IrValue k = ir_bin(b, IR_AND, idx, m7);
    IrValue bidx = ir_vec(b, IR_VADD, 2, ir_vec(b, IR_VMUL, 2, k, mul4), add0123);
    IrValue r0 = ir_vec(b, IR_VSWIZZLE, 0, lo, bidx);
    IrValue r1 = ir_vec(b, IR_VSWIZZLE, 0, hi, ir_bin(b, IR_XOR, bidx, x10));
    return ir_bin(b, IR_OR, r0, r1);
}

// VPERMD, VPERMPS (map 2 36, 16), VPERMQ, VPERMPD (map 3 00, 01): 256 bits only.
static void permute(Lift *l, int qwords) {
    IrValue lo, hi;
    source(l, 1, &lo, &hi);
    if (qwords) {
        unsigned imm = imm8(l);
        IrValue out_lo = permute_qpair(l, lo, hi, imm & 3u, (imm >> 2) & 3u);
        IrValue out_hi = permute_qpair(l, lo, hi, (imm >> 4) & 3u, (imm >> 6) & 3u);
        set_ymm(l, reg_of(l), out_lo, out_hi);
        return;
    }
    IrBlock *b = l->b;
    unsigned v = vvvv(l);
    IrValue m7 = ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 7u), IR_NONE);
    IrValue mul4 = ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 0x04040404u), IR_NONE);
    IrValue add0123 = ir_vec(b, IR_VSPLAT, 2, lift_const(l, IR_I32, 0x03020100u), IR_NONE);
    IrValue x10 = ir_vec(b, IR_VSPLAT, 0, lift_const(l, IR_I32, 0x10u), IR_NONE);
    IrValue out_lo = permute_dwords128(l, lo, hi, xmm(l, v), m7, mul4, add0123, x10);
    IrValue out_hi = permute_dwords128(l, lo, hi, ymmh(l, v), m7, mul4, add0123, x10);
    set_ymm(l, reg_of(l), out_lo, out_hi);
}

// VBLENDVPS, VBLENDVPD, VPBLENDVB (map 3 4A, 4B, 4C): the mask is the register in imm8's bits 4..7.
static void blendv(Lift *l, unsigned op, int wide) {
    static const uint16_t ops[3] = {X86_SSE_BLENDVPS, X86_SSE_BLENDVPD, X86_SSE_PBLENDVB};
    unsigned sse = ops[op - 0x4a], mask = imm8(l) >> 4 & 15, dst = reg_of(l), v = vvvv(l);
    lift_put(l, X86_SLOT_VEX_THIRD, xmm(l, mask));
    if (wide) lift_put(l, X86_SLOT_VEX_THIRD + 16, ymmh(l, mask));
    IrValue lo, hi;
    uint32_t src_lo = IR_NONE, src_hi = IR_NONE;
    if (is_reg(l)) {
        lo = xmm(l, rm_of(l)), src_lo = X86_SLOT_XMM(rm_of(l));
        hi = ymmh(l, rm_of(l)), src_hi = X86_SLOT_YMMH(rm_of(l));
    } else {
        source(l, wide, &lo, &hi);
    }
    lift_vex_lane(l, sse, dst, v, 1, lo, src_lo, X86_SLOT_XTMP, 0, 0);
    if (wide) {
        lift_vex_lane(l, sse, X86_SSE_REG_YMMH + dst, X86_SSE_REG_YMMH + v, 1, hi, src_hi, X86_SLOT_SCRATCH, X86_SSE_HIGH, 0);
    } else {
        lift_put(l, X86_SLOT_YMMH(dst), zero128(l));
    }
}

// FMA (map 2 96..9F, A6..AF, B6..BF): the destination is a source too, VEX.vvvv the third operand.
static void vex_fma(Lift *l, unsigned op, int wide) {
    static const uint8_t kinds[10] = {X86_FMA_MADDSUB, X86_FMA_MSUBADD, X86_FMA_MADD, X86_FMA_MADD, X86_FMA_MSUB,
                                      X86_FMA_MSUB, X86_FMA_NMADD, X86_FMA_NMADD, X86_FMA_NMSUB, X86_FMA_NMSUB};
    unsigned low = op & 15, scalar = low >= 8 && (low & 1);
    unsigned imm = (op >> 4 == 9 ? X86_FMA_132 : op >> 4 == 0xa ? X86_FMA_213 : X86_FMA_231) | kinds[low - 6] |
                   (w1(l) ? X86_FMA_DOUBLE : 0) | (scalar ? X86_FMA_SCALAR : 0);
    unsigned dst = reg_of(l), v = vvvv(l), n = w1(l) ? 8 : 4;
    if (scalar) wide = 0;
    lift_put(l, X86_SLOT_VEX_THIRD, xmm(l, v));
    if (wide) lift_put(l, X86_SLOT_VEX_THIRD + 16, ymmh(l, v));
    IrValue lo, hi = IR_NONE;
    uint32_t src_lo = IR_NONE, src_hi = IR_NONE;
    if (is_reg(l)) {
        lo = xmm(l, rm_of(l)), src_lo = X86_SLOT_XMM(rm_of(l));
        if (wide) hi = ymmh(l, rm_of(l)), src_hi = X86_SLOT_YMMH(rm_of(l));
    } else if (scalar) {
        LiftOperand m = lift_rm(l, n);
        lo = lift_load(l, lift_type(n), m.addr, m.flags);
    } else {
        source(l, wide, &lo, &hi);
    }
    lift_vex_lane(l, X86_SSE_FMA, dst, dst, 0, lo, src_lo, X86_SLOT_XTMP, 0, imm);
    if (wide) lift_vex_lane(l, X86_SSE_FMA, X86_SSE_REG_YMMH + dst, 0, 0, hi, src_hi, X86_SLOT_SCRATCH, X86_SSE_HIGH, imm);
    else lift_put(l, X86_SLOT_YMMH(dst), zero128(l));
}

// VCVTPS2PH xmm/m64 (m128), xmm (ymm) (reg), imm8 (map 3 1D).
static void cvtps2ph(Lift *l, int wide) {
    unsigned src = reg_of(l), imm = imm8(l);
    if (!is_reg(l)) { // the halves into the scratch, stored, and then MXCSR's flags
        LiftOperand m = lift_rm(l, wide ? 16 : 8);
        lift_flush(l);
        ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, X86_AVX_CVTPS2PH | src << 8 | imm << 16 | (unsigned)wide << 24),
                K64(l, 0), K64(l, 0));
        ir_store_state(l->b, m.addr, X86_AVX_SLOT_WINDOW, wide ? 16 : 8, IR_NONE, m.flags);
        lift_vex_lane(l, X86_SSE_CVTPS2PH, X86_SSE_REG_XTMP, 0, 0, IR_NONE, X86_SLOT_XMM(src), 0, 0, imm);
        if (wide) lift_vex_lane(l, X86_SSE_CVTPS2PH, X86_SSE_REG_XTMP, 0, 0, IR_NONE, X86_SLOT_YMMH(src), 0, 0, imm);
        return;
    }
    unsigned dst = rm_of(l);
    if (!wide) {
        lift_vex_lane(l, X86_SSE_CVTPS2PH, dst, 0, 0, IR_NONE, X86_SLOT_XMM(src), 0, 0, imm);
    } else { // the lower lane's to xtmp first: dst may be src
        lift_vex_lane(l, X86_SSE_CVTPS2PH, X86_SSE_REG_XTMP, 0, 0, IR_NONE, X86_SLOT_XMM(src), 0, 0, imm);
        lift_vex_lane(l, X86_SSE_CVTPS2PH, X86_SSE_REG_SCRATCH, 0, 0, IR_NONE, X86_SLOT_YMMH(src), 0, 0, imm);
        IrValue low = lift_get(l, IR_V128, X86_SLOT_XTMP), up = lift_get(l, IR_V128, X86_SLOT_SCRATCH);
        lift_put(l, X86_SLOT_XMM(dst), ir_vec(l->b, IR_VUNPCKL, 3, low, up));
    }
    lift_put(l, X86_SLOT_YMMH(dst), zero128(l));
}

// ---- Masked moves and gathers ---------------------------------------------------------------------

// Element j (of n bytes) of the 256-bit value lo:hi, as an integer of n bytes.
static IrValue element(Lift *l, IrValue lo, IrValue hi, unsigned j, unsigned n) {
    unsigned at = j * n;
    return part(l, at < 16 ? lo : hi, at % 16, n);
}
// Whether the element's top bit is set (an i32).
static IrValue top(Lift *l, IrValue x, unsigned n) { return cmp(l, IR_LTS, x, K(l, n == 8 ? IR_I64 : IR_I32, 0)); }

// Elements of n bytes (count of them, at most 8) into 16-byte halves, zero past them.
static void assemble(Lift *l, const IrValue *e, unsigned count, unsigned n, IrValue *lo, IrValue *hi) {
    IrValue q[4] = {0};
    unsigned nq = count * n / 8;
    for (unsigned i = 0; i < nq; ++i)
        q[i] = n == 8 ? e[i]
                      : bin(l, IR_OR, lift_zext(l, e[2 * i], IR_I64), bin(l, IR_SHL, lift_zext(l, e[2 * i + 1], IR_I64), K64(l, 32)));
    if (count * n == 8) {
        *lo = ir_conv(l->b, IR_ZEXT, IR_V128, q[0]);
        *hi = zero128(l);
        return;
    }
    *lo = pair64(l, q[0], q[1]);
    *hi = nq > 2 ? pair64(l, q[2], q[3]) : zero128(l);
}

// Readable bytes to load from where an element is not selected: the instruction's own (its page is
// mapped, readable, at least to the next 32-byte boundary).
static IrValue safe_address(Lift *l) { return K64(l, l->pc & ~(uint64_t)31); }

// VMASKMOVPS, VMASKMOVPD, VPMASKMOVD, VPMASKMOVQ (map 2 2C..2F, 8C, 8E): each element where the
// mask's (vvvv's) top bit is set; a load gives zero elsewhere, and neither touches memory there.
static void masked(Lift *l, unsigned op, int wide) {
    unsigned n = op == 0x2c || op == 0x2e ? 4 : op == 0x2d || op == 0x2f ? 8 : w1(l) ? 8 : 4;
    unsigned count = (wide ? 32 : 16) / n, v = vvvv(l), reg = reg_of(l);
    if (is_reg(l) || ((op == 0x2c || op == 0x2d || op == 0x2e || op == 0x2f) && w1(l))) {
        lift_illegal(l);
        return;
    }
    LiftOperand m = lift_rm(l, n);
    IrValue mlo = xmm(l, v), mhi = wide ? ymmh(l, v) : zero128(l);
    if (op == 0x2c || op == 0x2d || op == 0x8c) {
        IrValue e[8];
        for (unsigned j = 0; j < count; ++j) {
            IrValue on = top(l, element(l, mlo, mhi, j, n), n);
            IrValue a = sel(l, on, bin(l, IR_ADD, m.addr, K64(l, j * n)), safe_address(l));
            e[j] = sel(l, on, lift_load(l, lift_type(n), a, m.flags), K(l, lift_type(n), 0));
        }
        IrValue lo, hi;
        assemble(l, e, count, n, &lo, &hi);
        set_ymm(l, reg, lo, hi);
        return;
    }
    // A store reads the 32 bytes around its selected elements and writes them back (avx.h).
    uint64_t desc = reg << 8 | v << 12 | n << 16 | (unsigned)wide << 20;
    lift_flush(l);
    IrValue window = ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, desc | X86_AVX_MASK_WINDOW), m.addr, safe_address(l));
    ir_load_state(l->b, window, X86_AVX_SLOT_WINDOW, 32, m.flags);
    IrValue any = ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, desc | X86_AVX_MASK_MERGE), m.addr, window);
    ir_store_state(l->b, window, X86_AVX_SLOT_WINDOW, 32, lift_zext(l, any, IR_I32), m.flags);
}

// MASKMOVDQU, VMASKMOVDQU: the bytes of reg whose byte of rm has its top bit set, to DS:rDI. Unlike
// VMASKMOVPS, the CPU accesses all 16 bytes: a fault in any of them, selected or not, even with
// none selected (measured); the unselected bytes are read and written back (not atomic against
// another thread's store to them: refactor/37-ir.md, "AVX"). The non-temporal hint is nothing here.
void lift_maskmovdqu(Lift *l) {
    const X86Decoded *d = &l->d;
    if (!is_reg(l) || (d->has_vex && (d->vl || vvvv(l)))) {
        lift_illegal(l);
        return;
    }
    IrValue addr = lift_read_reg(l, X86_RDI, 8);
    if (l->asz == 4) addr = lift_zext(l, lift_zext(l, addr, IR_I32), IR_I64);
    if (d->has_fs || d->has_gs) addr = bin(l, IR_ADD, addr, lift_get(l, IR_I64, d->has_fs ? X86_SLOT_FS_BASE : X86_SLOT_GS_BASE));
    uint64_t desc = reg_of(l) << 8 | rm_of(l) << 12 | 1u << 16;
    lift_flush(l);
    ir_load_state(l->b, addr, X86_AVX_SLOT_WINDOW, 16, 0);
    ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, desc | X86_AVX_MASK_MERGE), addr, addr);
    ir_store_state(l->b, addr, X86_AVX_SLOT_WINDOW, 16, IR_NONE, 0);
}

// VPGATHERDD/DQ/QD/QQ, VGATHERDPS/DPD/QPS/QPD (map 2 90..93): VSIB addressing, a vector of
// indices. Elements whose mask element's top bit is set are loaded (in order); the mask becomes
// zero. A fault after some elements leaves the registers as they were, not with those elements
// done (refactor/37-ir.md, "AVX").
static void gather(Lift *l, unsigned op, int wide) {
    const X86Decoded *d = &l->d;
    unsigned ni = op & 1 ? 8 : 4, n = w1(l) ? 8 : 4, big = ni > n ? ni : n;
    unsigned count = (wide ? 32 : 16) / big, dst = reg_of(l), mask = vvvv(l);
    if (is_reg(l) || !d->has_sib) {
        lift_illegal(l);
        return;
    }
    unsigned index = ((d->sib >> 3) & 7) | ((d->ext & 2u) << 2), scale = d->sib >> 6, base = (d->sib & 7) | ((d->ext & 1u) << 3);
    if (dst == mask || dst == index || mask == index) {
        lift_illegal(l);
        return;
    }
    int64_t disp = 0;
    for (unsigned i = 0; i < d->disp_size; ++i) disp |= (int64_t)l->code[d->disp_pos + i] << (8 * i);
    if (d->disp_size == 1) disp = (int8_t)disp;
    if (d->disp_size == 4) disp = (int32_t)disp;
    IrValue at = K64(l, (uint64_t)disp);
    if (!((d->sib & 7) == 5 && (d->modrm >> 6) == 0)) at = bin(l, IR_ADD, at, lift_read_reg(l, base, 8));
    // In 64-bit code FS/GS's base is added to each element's offset after an address size of 32
    // bits cut it (x86_insn_operand_address).
    int segmented = d->has_fs || d->has_gs;
    IrValue seg = segmented ? lift_get(l, IR_I64, d->has_fs ? X86_SLOT_FS_BASE : X86_SLOT_GS_BASE) : IR_NONE;
    // The elements' segment is the base's, as for any SIB operand: SS with RSP or RBP, where a
    // non-canonical address is #SS, not #GP (Intel SDM vol. 2, exceptions of type 12; measured
    // on Intel and AMD).
    unsigned stack = lift_stack_segment(l) & IR_MEM_STACK;
    IrValue ilo = xmm(l, index), ihi = ymmh(l, index), mlo = xmm(l, mask), mhi = ymmh(l, mask);
    IrValue dlo = xmm(l, dst), dhi = ymmh(l, dst), e[8];
    for (unsigned j = 0; j < count; ++j) {
        IrValue i = lift_sext(l, element(l, ilo, ihi, j, ni), IR_I64);
        IrValue a = bin(l, IR_ADD, at, bin(l, IR_SHL, i, K64(l, scale)));
        if (segmented && l->compat) a = bin(l, IR_ADD, a, seg); // 32-bit code wraps the whole linear address
        if (l->asz == 4) a = lift_zext(l, lift_zext(l, a, IR_I32), IR_I64);
        if (segmented && !l->compat) a = bin(l, IR_ADD, a, seg);
        IrValue on = top(l, element(l, mlo, mhi, j, n), n);
        IrValue x = lift_load(l, lift_type(n), sel(l, on, a, safe_address(l)), stack);
        e[j] = sel(l, on, x, element(l, dlo, dhi, j, n));
    }
    IrValue lo, hi;
    assemble(l, e, count, n, &lo, &hi);
    set_ymm(l, dst, lo, hi);
    set_ymm(l, mask, zero128(l), zero128(l));
}

// ---- Dispatch -------------------------------------------------------------------------------------

void lift_vex(Lift *l) {
    const X86Decoded *d = &l->d;
    unsigned op = d->opcode;
    int wide = d->vl != 0;
    // XOP and EVEX are no instructions of the IR's CPUs; legacy prefixes before VEX are #UD
    if ((d->has_vex != 2 && d->has_vex != 3) || d->map < 1 || d->map > 3 || l->lock || l->rep || d->has_66 || d->has_rex) {
        lift_illegal(l);
        return;
    }
    if (d->map == 1 && op == 0x77 && d->pp == N) { // VZEROUPPER, VZEROALL
        if (vvvv(l)) {
            lift_illegal(l);
            return;
        }
        for (unsigned r = 0; r < (l->compat ? 8u : 16u); ++r) { // 32-bit code's own registers only
            lift_put(l, X86_SLOT_YMMH(r), zero128(l));
            if (wide) lift_put(l, X86_SLOT_XMM(r), zero128(l));
        }
        return;
    }
    if (d->map == 2 && (op == 0xf2 || op == 0xf3 || op == 0xf5 || op == 0xf6 || op == 0xf7)) {
        bmi(l);
        return;
    }
    if (d->map == 1 && op == 0xf7 && d->pp == P) { // VMASKMOVDQU
        lift_maskmovdqu(l);
        return;
    }
    if (d->map == 3 && op == 0xf0) {
        if (d->pp == D) bmi(l);
        else lift_illegal(l);
        return;
    }
    if (d->pp == P && d->map == 2) {
        int w0 = !w1(l);
        switch (op) {
        case 0x0e: case 0x0f: // VTESTPS, VTESTPD
            if (!w0 || vvvv(l)) break;
            lift_sse_vex_test(l, wide);
            return;
        case 0x18: case 0x19: case 0x1a: case 0x58: case 0x59: case 0x5a: case 0x78: case 0x79:
            if (!w0 || vvvv(l)) break;
            broadcast(l, op, wide);
            return;
        case 0x16: case 0x36: // VPERMPS, VPERMD
            if (!w0 || !wide) break;
            permute(l, 0);
            return;
        case 0x2c: case 0x2d: case 0x2e: case 0x2f: case 0x8c: case 0x8e:
            masked(l, op, wide);
            return;
        case 0x90: case 0x91: case 0x92: case 0x93:
            gather(l, op, wide);
            return;
        default:
            if ((op >= 0x96 && op <= 0x9f) || (op >= 0xa6 && op <= 0xaf) || (op >= 0xb6 && op <= 0xbf)) {
                vex_fma(l, op, wide);
                return;
            }
            if (lift_sse_vex(l)) break;
            return;
        }
        lift_illegal(l);
        return;
    }
    if (d->pp == P && d->map == 3) {
        int w0 = !w1(l);
        switch (op) {
        case 0x00: case 0x01: // VPERMQ, VPERMPD
            if (w0 || !wide || vvvv(l)) break;
            permute(l, 1);
            return;
        case 0x06: case 0x46: case 0x18: case 0x38: // VPERM2x128, VINSERTx128
            if (!w0 || !wide) break;
            halves(l, op);
            return;
        case 0x19: case 0x39: // VEXTRACTx128
            if (!w0 || !wide || vvvv(l)) break;
            halves(l, op);
            return;
        case 0x1d: // VCVTPS2PH
            if (!w0 || vvvv(l)) break;
            cvtps2ph(l, wide);
            return;
        case 0x4a: case 0x4b: case 0x4c: // VBLENDVPS, VBLENDVPD, VPBLENDVB
            if (!w0) break;
            blendv(l, op, wide);
            return;
        default:
            if (lift_sse_vex(l)) break;
            return;
        }
        lift_illegal(l);
        return;
    }
    if (lift_sse_vex(l)) lift_illegal(l);
}

// ---- Without VEX ----------------------------------------------------------------------------------

// MOVBE (0F 38 F0, F1 without F2): a load or a store with its bytes reversed; no register form.
void lift_movbe(Lift *l) {
    if (is_reg(l)) {
        lift_illegal(l);
        return;
    }
    unsigned size = w1(l) ? 8 : l->d.has_66 ? 2 : 4;
    LiftOperand m = lift_rm(l, size);
    if (l->d.opcode == 0xf0) {
        IrValue x = lift_read(l, &m);
        x = size == 2 ? bin(l, IR_ROL, x, K(l, IR_I16, 8)) : ir_un(l->b, IR_BSWAP, x);
        lift_write_reg(l, reg_of(l), size, x);
    } else {
        IrValue x = lift_read_reg(l, reg_of(l), size);
        x = size == 2 ? bin(l, IR_ROL, x, K(l, IR_I16, 8)) : ir_un(l->b, IR_BSWAP, x);
        lift_write(l, &m, x);
    }
}

// XGETBV (0F 01 D0): XCR0 into EDX:EAX; #GP for ECX other than 0 (x86-64-v3 has no XGETBV1), #UD
// for a CPU without XSAVE.
void lift_xgetbv(Lift *l) {
    lift_flush(l);
    IrValue x = ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, X86_AVX_XGETBV), K64(l, 0), K64(l, 0));
    ir_exit_if(l->b, cmp(l, IR_EQ, x, K64(l, UINT64_MAX)), IR_TRAP_ILLEGAL, 0);
    ir_exit_if(l->b, cmp(l, IR_NE, lift_read_reg(l, X86_RCX, 4), K32(l, 0)), IR_TRAP_GENERAL, 0);
    lift_write_reg(l, X86_RAX, 4, lift_zext(l, x, IR_I32));
    lift_write_reg(l, X86_RDX, 4, lift_zext(l, bin(l, IR_SHR, x, K64(l, 32)), IR_I32));
}

// XSAVE, XRSTOR, XSAVEOPT (0F AE /4, /5, /6, memory): the standard form of the area (avx.h) at a
// 64-byte boundary (#GP otherwise), the components EDX:EAX and XCR0 ask for. The area is read
// whole and written back whole (the bytes the instruction does not change as they were).
void lift_xsave(Lift *l, unsigned reg) {
    if (is_reg(l)) {
        lift_illegal(l);
        return;
    }
    LiftOperand m = lift_rm(l, 1);
    ir_exit_if(l->b, cmp(l, IR_NE, bin(l, IR_AND, m.addr, K64(l, 63)), K64(l, 0)), IR_TRAP_GENERAL, 0);
    // RFBM: EDX:EAX within XCR0, whose bits are all in EAX
    IrValue rfbm = bin(l, IR_AND, lift_zext(l, lift_read_reg(l, X86_RAX, 4), IR_I64), K64(l, X86_XSAVE_COMPONENTS));
    unsigned rex_w = w1(l) ? 1 : 0;
    if (reg == 5) {
        // XRSTOR, in the order this CPU faults (measured): the header, #GP at once for the compacted
        // form (XCOMP_BV's bit 63: no XSAVEC here); then what RFBM asks for, whatever XSTATE_BV
        // says: the legacy region's 416 bytes for any component (the x87's, MXCSR, the XMM
        // registers), the AVX component for AVX, and where it reads nothing, the instruction's
        // own page instead (readable, unused); then #GP for XSTATE_BV beyond XCR0, the header's
        // bytes 8..23 not zero (as a CPU with XSAVEC checks them; Intel SDM vol. 1, 13.8.1), or
        // MXCSR's reserved bits when it is loaded.
        IrValue safe = K64(l, l->pc & ~(uint64_t)4095);
        ir_load_state(l->b, bin(l, IR_ADD, m.addr, K64(l, 512)), X86_SLOT_SCRATCH + 512, 64, m.flags);
        IrValue comp = ir_get(l->b, IR_I64, X86_SLOT_SCRATCH + 520);
        ir_exit_if(l->b, cmp(l, IR_LTS, comp, K64(l, 0)), IR_TRAP_GENERAL, 0);
        IrValue any = cmp(l, IR_NE, rfbm, K64(l, 0));
        ir_load_state(l->b, sel(l, any, m.addr, safe), X86_SLOT_SCRATCH, 416, m.flags);
        IrValue avx = cmp(l, IR_NE, bin(l, IR_AND, rfbm, K64(l, 4)), K64(l, 0));
        ir_load_state(l->b, sel(l, avx, bin(l, IR_ADD, m.addr, K64(l, X86_XSAVE_AVX)), safe), X86_SLOT_SCRATCH + X86_XSAVE_AVX, 256,
                      m.flags);
        IrValue bv = ir_get(l->b, IR_I64, X86_SLOT_SCRATCH + 512), rest = ir_get(l->b, IR_I64, X86_SLOT_SCRATCH + 528);
        IrValue bad = bin(l, IR_OR, bin(l, IR_AND, bv, K64(l, ~(uint64_t)X86_XSAVE_COMPONENTS)), bin(l, IR_OR, comp, rest));
        IrValue mxcsr = ir_get(l->b, IR_I32, X86_SLOT_SCRATCH + X86_FX_MXCSR);
        IrValue mx_bad = bin(l, IR_AND, cmp(l, IR_NE, bin(l, IR_AND, mxcsr, K32(l, 0xffff0000u)), K32(l, 0)),
                             cmp(l, IR_NE, bin(l, IR_AND, rfbm, K64(l, 6)), K64(l, 0)));
        ir_exit_if(l->b, bin(l, IR_OR, cmp(l, IR_NE, bad, K64(l, 0)), mx_bad), IR_TRAP_GENERAL, 0);
        call(l, &x86_avx_helper, X86_AVX_XRSTOR | rex_w << 8, rfbm, K64(l, 0));
        return;
    }
    // XSAVE and XSAVEOPT read and write back the whole standard area (832 bytes), whatever RFBM
    // asks for: a fault where the CPU, which writes only the components asked for and the header,
    // has none (refactor/37-ir.md, "AVX").
    ir_load_state(l->b, m.addr, X86_SLOT_SCRATCH, X86_XSAVE_AREA, m.flags);
    lift_flush(l);
    ir_call(l->b, &x86_avx_scratch_helper, IR_I64, K64(l, X86_AVX_XSAVE | rex_w << 8 | (reg == 6 ? 1u : 0u) << 9), rfbm, K64(l, 0));
    ir_store_state(l->b, m.addr, X86_SLOT_SCRATCH, X86_XSAVE_AREA, IR_NONE, m.flags);
}

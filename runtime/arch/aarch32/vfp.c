// VFP (lift_internal.h): coprocessors 10 and 11 of A32 and T32. ARM DDI 0487, part F ("The AArch32
// Instruction Sets": "Floating-point data-processing", "Advanced SIMD and floating-point 64-bit
// move", "... load/store", "8, 16 and 32-bit transfer between general-purpose and simd&fp registers").
//
// What the arithmetic computes is AArch64's (refactor/58-aarch32.md section 3.5): each instruction
// copies its operands into the scratch registers V16..V19, has the AArch64 scalar floating-point word
// that computes it executed there (AARCH64_HELPER_FP_OP: arch/aarch64/advsimd.c, under FPCR, which
// holds FPSCR's controls), and copies the result back. The moves, loads, stores and the operations
// on bits (VMOV, VABS, VNEG, VSEL) are IR.

#include "lift_internal.h"
#include "../aarch64/lift.h"

#define F(hi, lo) ((insn >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1u))
#define BIT(n) ((insn >> (n)) & 1u)
#define B (L->b)

static IrValue c64(A32Lift *L, uint64_t v) { return ir_const(B, IR_I64, v); }
static IrValue zx64(A32Lift *L, IrValue v) { return ir_conv(B, IR_ZEXT, IR_I64, v); }
static IrValue tr32(A32Lift *L, IrValue v) { return ir_conv(B, IR_TRUNC, IR_I32, v); }

// S(r) or D(r).
static IrValue get_r(A32Lift *L, int dbl, unsigned r) {
    return dbl ? ir_get(B, IR_I64, a32_slot_d(r)) : ir_get(B, IR_I32, a32_slot_s(r));
}
static void put_r(A32Lift *L, int dbl, unsigned r, IrValue v) { ir_put(B, dbl ? a32_slot_d(r) : a32_slot_s(r), v); }
// The low element of a scratch register (AArch64's Sv or Dv).
static IrValue get_v(A32Lift *L, int dbl, unsigned v) { return ir_get(B, dbl ? IR_I64 : IR_I32, AARCH64_SLOT_VREG(v)); }
static void put_v(A32Lift *L, unsigned v, IrValue x) { ir_put(B, AARCH64_SLOT_VREG(v), x); }

// A register number of VFP's: D:Vd (double) or Vd:D (single).
static unsigned vreg(int dbl, unsigned field, unsigned extra) { return dbl ? extra << 4 | field : field << 1 | extra; }

int a32_fp_word(A32Lift *L, uint32_t word) {
    return aarch64_lift_helper(B, L->key, word, &aarch64_helper_fp_op, 0) ? A32_ENDED : A32_NEXT;
}
#define FP(word)                                                                                                       \
    do {                                                                                                               \
        if (a32_fp_word(L, (word))) return A32_ENDED;                                                                  \
    } while (0)

// AArch64's scalar floating-point words ("Floating-point data-processing (1, 2, 3 source)",
// "... compare", "... conversion"), on Sd or Dd.
enum { FP2_MUL, FP2_DIV, FP2_ADD, FP2_SUB, FP2_MAX, FP2_MIN, FP2_MAXNM, FP2_MINNM, FP2_NMUL };
enum { FP1_NEG = 2, FP1_SQRT = 3, FP1_RINTN = 8, FP1_RINTP, FP1_RINTM, FP1_RINTZ, FP1_RINTA, FP1_RINTX = 14, FP1_RINTI };
static uint32_t ftype(int dbl) { return dbl ? 1u << 22 : 0u; }
static uint32_t fp2(int dbl, unsigned op, unsigned d, unsigned n, unsigned m) {
    return 0x1e200800u | ftype(dbl) | m << 16 | op << 12 | n << 5 | d;
}
static uint32_t fp1(int dbl, unsigned op, unsigned d, unsigned n) { return 0x1e204000u | ftype(dbl) | op << 15 | n << 5 | d; }
// FMADD (o1 0, o0 0), FMSUB (0, 1), FNMADD (1, 0), FNMSUB (1, 1): d = +-a +- n * m.
static uint32_t fp3(int dbl, unsigned o1, unsigned o0, unsigned d, unsigned n, unsigned m, unsigned a) {
    return 0x1f000000u | ftype(dbl) | o1 << 21 | m << 16 | o0 << 15 | a << 10 | n << 5 | d;
}

// VFPExpandImm: the value of VMOV's 8-bit immediate (AArch64's FMOV's).
static uint64_t expand_imm(unsigned imm8, int dbl) {
    uint64_t sign = imm8 >> 7, b = (imm8 >> 6) & 1u, rest = (imm8 >> 4) & 3u, frac = imm8 & 0xfu;
    if (!dbl) return sign << 31 | ((!b) << 7 | (b ? 0x7cu : 0u) | rest) << 23 | frac << 19;
    return sign << 63 | ((uint64_t)(!b) << 10 | (b ? 0x3fcu : 0u) | rest) << 52 | frac << 48;
}

// VCVT between floating point and integers (aarch32_ir_guest's AARCH32_HELPER_VCVT).
static IrValue vcvt(A32Lift *L, IrValue v, uint32_t how) {
    return ir_call(B, aarch32_ir_helpers[AARCH32_HELPER_VCVT], IR_I64, v, c64(L, how), c64(L, 0));
}

// VCMP{E}: FPSCR's NZCV (FPSR's bits 31..28) as AArch64's FCMP{E} sets NZCV, which stays the APSR's.
static int vcmp(A32Lift *L, int dbl, unsigned d, unsigned m, int with_zero, int e) {
    put_v(L, A32_V_D, get_r(L, dbl, d));
    if (!with_zero) put_v(L, A32_V_M, get_r(L, dbl, m));
    static const uint32_t slots[4] = {AARCH64_SLOT_N, AARCH64_SLOT_Z, AARCH64_SLOT_C, AARCH64_SLOT_V};
    IrValue apsr[4];
    for (unsigned i = 0; i < 4; ++i) apsr[i] = ir_get(B, IR_I32, slots[i]);
    FP(0x1e202000u | ftype(dbl) | (with_zero ? 0u : A32_V_M << 16) | A32_V_D << 5 | (e ? 0x10u : 0u) | (with_zero ? 8u : 0u));
    IrValue fpsr = ir_bin(B, IR_AND, ir_get(B, IR_I32, AARCH64_SLOT_FPSR), a32_c32(L, 0x0fffffffu));
    for (unsigned i = 0; i < 4; ++i) {
        IrValue f = ir_get(B, IR_I32, slots[i]);
        fpsr = ir_bin(B, IR_OR, fpsr, ir_bin(B, IR_SHL, f, a32_c32(L, 31 - i)));
        ir_put(B, slots[i], apsr[i]);
    }
    ir_put(B, AARCH64_SLOT_FPSR, fpsr);
    return A32_NEXT;
}

// The two-operand arithmetic (opc1 not 1x11): VMLA, VMLS, VNMLA, VNMLS, VMUL, VNMUL, VADD, VSUB,
// VDIV, VFMA, VFMS, VFNMA, VFNMS. VMLA and its kin are not fused: the product is rounded, and then
// added (the Arm ARM's pseudocode: FPAdd(D, FPNeg(product)) for VMLS, whose NaNs FPNeg flips).
static int vfp_arith(A32Lift *L, uint32_t insn, int dbl, unsigned opc1, unsigned d, unsigned n, unsigned m) {
    unsigned op = BIT(6);
    const unsigned D = A32_V_D, N = A32_V_N, M = A32_V_M, T = A32_V_T;
    put_v(L, N, get_r(L, dbl, n));
    put_v(L, M, get_r(L, dbl, m));
    if (opc1 <= 1 || opc1 >= 5) put_v(L, D, get_r(L, dbl, d));
    switch (opc1) {
    case 0: // VMLA, VMLS
    case 1: // VNMLS (op 0), VNMLA (op 1)
        FP(fp2(dbl, FP2_MUL, T, N, M));
        if (op) FP(fp1(dbl, FP1_NEG, T, T));
        if (opc1 == 1) FP(fp1(dbl, FP1_NEG, D, D));
        FP(fp2(dbl, FP2_ADD, D, D, T));
        break;
    case 2: FP(fp2(dbl, op ? FP2_NMUL : FP2_MUL, D, N, M)); break;
    case 3: FP(fp2(dbl, op ? FP2_SUB : FP2_ADD, D, N, M)); break;
    case 4: FP(fp2(dbl, FP2_DIV, D, N, M)); break;
    case 5: FP(fp3(dbl, 1, !op, D, N, M, D)); break; // VFNMA (op 1): FNMADD; VFNMS: FNMSUB
    default: FP(fp3(dbl, 0, op, D, N, M, D)); break; // VFMA: FMADD; VFMS (op 1): FMSUB
    }
    put_r(L, dbl, d, get_v(L, dbl, D));
    return A32_NEXT;
}

// Whether a floating-point data-processing word is UNDEFINED (or UNPREDICTABLE, which is UNDEFINED
// here), whatever its condition: qemu-arm decodes before it looks at the condition.
static int vfp_dp_undefined(uint32_t insn) {
    unsigned opc1 = BIT(23) << 2 | F(21, 20), opc2 = F(19, 16);
    if (opc1 == 4) return (int)BIT(6);
    if (opc1 != 7) return 0;
    if (!BIT(6)) return F(7, 4) != 0; // VMOV immediate
    switch (opc2) {
    case 5: return F(3, 0) || BIT(5); // VCMP with zero
    case 9: return 1;                 // VJCVT: not in this CPU
    case 10: case 11: case 14: case 15: // fixed point: no fewer than 0 fraction bits
        return (F(3, 0) << 1 | BIT(5)) > (BIT(7) ? 32u : 16u);
    default: return opc2 > 15;
    }
}

// Floating-point data processing (cond 1110 .... 101x ...0).
static int vfp_dp(A32Lift *L, uint32_t insn) {
    int dbl = (int)BIT(8);
    unsigned d = vreg(dbl, F(15, 12), BIT(22)), n = vreg(dbl, F(19, 16), BIT(7)), m = vreg(dbl, F(3, 0), BIT(5));
    unsigned opc1 = BIT(23) << 2 | F(21, 20);
    if (vfp_dp_undefined(insn)) return a32_undefined(L);
    a32_skip_unless(L);
    if (opc1 != 7) return vfp_arith(L, insn, dbl, opc1, d, n, m);
    if (!BIT(6)) { // VMOV immediate
        uint64_t imm = expand_imm(F(19, 16) << 4 | F(3, 0), dbl);
        put_r(L, dbl, d, ir_const(B, dbl ? IR_I64 : IR_I32, imm));
        return A32_NEXT;
    }
    unsigned opc2 = F(19, 16), top = BIT(7);
    IrType ty = dbl ? IR_I64 : IR_I32;
    uint64_t sign = dbl ? UINT64_C(1) << 63 : 1u << 31;
    switch (opc2) {
    case 0: // VMOV (register), VABS
        put_r(L, dbl, d, top ? ir_bin(B, IR_AND, get_r(L, dbl, m), ir_const(B, ty, ~sign)) : get_r(L, dbl, m));
        return A32_NEXT;
    case 1: // VNEG, VSQRT
        if (!top) {
            put_r(L, dbl, d, ir_bin(B, IR_XOR, get_r(L, dbl, m), ir_const(B, ty, sign)));
            return A32_NEXT;
        }
        put_v(L, A32_V_M, get_r(L, dbl, m));
        FP(fp1(dbl, FP1_SQRT, A32_V_D, A32_V_M));
        put_r(L, dbl, d, get_v(L, dbl, A32_V_D));
        return A32_NEXT;
    case 2:
    case 3: { // VCVTB, VCVTT: half precision in the bottom or top half of an S register
        int to_half = (int)BIT(16);
        unsigned s_d = vreg(0, F(15, 12), BIT(22)), s_m = vreg(0, F(3, 0), BIT(5));
        if (!to_half) {
            IrValue h = ir_get(B, IR_I32, a32_slot_s(s_m));
            if (top) h = ir_bin(B, IR_SHR, h, a32_c32(L, 16));
            ir_put(B, AARCH64_SLOT_VREG(A32_V_M), ir_conv(B, IR_TRUNC, IR_I16, h));
            FP((dbl ? 0x1ee2c000u : 0x1ee24000u) | A32_V_M << 5 | A32_V_D); // FCVT Sd/Dd, Hn
            put_r(L, dbl, d, get_v(L, dbl, A32_V_D));
            return A32_NEXT;
        }
        put_v(L, A32_V_M, get_r(L, dbl, m));
        FP((dbl ? 0x1e63c000u : 0x1e23c000u) | A32_V_M << 5 | A32_V_D); // FCVT Hd, Sn/Dn
        IrValue h = ir_conv(B, IR_ZEXT, IR_I32, ir_get(B, IR_I16, AARCH64_SLOT_VREG(A32_V_D)));
        IrValue old = ir_get(B, IR_I32, a32_slot_s(s_d));
        IrValue r = top ? ir_bin(B, IR_OR, ir_bin(B, IR_AND, old, a32_c32(L, 0xffffu)), ir_bin(B, IR_SHL, h, a32_c32(L, 16)))
                        : ir_bin(B, IR_OR, ir_bin(B, IR_AND, old, a32_c32(L, 0xffff0000u)), h);
        ir_put(B, a32_slot_s(s_d), r);
        return A32_NEXT;
    }
    case 4: return vcmp(L, dbl, d, m, 0, (int)top);
    case 5: return vcmp(L, dbl, d, m, 1, (int)top);
    case 6: // VRINTR (FPSCR's rounding, no Inexact: FRINTI), VRINTZ
    case 7: // VRINTX; VCVT between double and single precision
        if (opc2 == 7 && top) {
            unsigned cd = vreg(!dbl, F(15, 12), BIT(22)), cm = vreg(dbl, F(3, 0), BIT(5));
            put_v(L, A32_V_M, get_r(L, dbl, cm));
            FP((dbl ? 0x1e624000u : 0x1e22c000u) | A32_V_M << 5 | A32_V_D);
            put_r(L, !dbl, cd, get_v(L, !dbl, A32_V_D));
            return A32_NEXT;
        }
        put_v(L, A32_V_M, get_r(L, dbl, m));
        FP(fp1(dbl, opc2 == 7 ? FP1_RINTX : top ? FP1_RINTZ : FP1_RINTI, A32_V_D, A32_V_M));
        put_r(L, dbl, d, get_v(L, dbl, A32_V_D));
        return A32_NEXT;
    case 8: { // VCVT to floating point from a 32-bit integer in an S register (bit 7: signed)
        unsigned s_m = vreg(0, F(3, 0), BIT(5));
        IrValue r = vcvt(L, zx64(L, ir_get(B, IR_I32, a32_slot_s(s_m))),
                         (dbl ? AARCH32_VCVT_DOUBLE : 0u) | (top ? 0u : AARCH32_VCVT_UNSIGNED) |
                             5u << AARCH32_VCVT_ROUNDING_SHIFT); // FPSCR's rounding
        put_r(L, dbl, d, dbl ? r : tr32(L, r));
        return A32_NEXT;
    }
    case 10: case 11: case 14: case 15: { // VCVT between floating point and fixed point, in place
        int to_fixed = (int)BIT(18), is_unsigned = (int)BIT(16);
        unsigned bits = top ? 32u : 16u, imm = F(3, 0) << 1 | BIT(5);
        uint32_t how = (dbl ? AARCH32_VCVT_DOUBLE : 0u) | (is_unsigned ? AARCH32_VCVT_UNSIGNED : 0u) |
                       (top ? 0u : AARCH32_VCVT_INT16) | (bits - imm) << AARCH32_VCVT_FBITS_SHIFT;
        IrValue v = get_r(L, dbl, d);
        if (!dbl) v = zx64(L, v);
        if (!to_fixed) { // to nearest, whatever FPSCR's rounding (FixedToFP(..., FPRounding_TIEEVEN))
            IrValue r = vcvt(L, v, how);
            put_r(L, dbl, d, dbl ? r : tr32(L, r));
            return A32_NEXT;
        }
        IrValue r = vcvt(L, v, how | AARCH32_VCVT_TO_INT | 3u << AARCH32_VCVT_ROUNDING_SHIFT); // toward zero
        if (bits == 16) r = ir_conv(B, is_unsigned ? IR_ZEXT : IR_SEXT, IR_I64, ir_conv(B, IR_TRUNC, IR_I16, r));
        else if (!is_unsigned) r = ir_conv(B, IR_SEXT, IR_I64, tr32(L, r));
        put_r(L, dbl, d, dbl ? r : tr32(L, r));
        return A32_NEXT;
    }
    case 12: case 13: { // VCVT{R} to a 32-bit integer in an S register: bit 16 signed, bit 7 toward zero
        unsigned s_d = vreg(0, F(15, 12), BIT(22));
        IrValue v = get_r(L, dbl, m);
        if (!dbl) v = zx64(L, v);
        uint32_t how = AARCH32_VCVT_TO_INT | (dbl ? AARCH32_VCVT_DOUBLE : 0u) | (BIT(16) ? 0u : AARCH32_VCVT_UNSIGNED) |
                       (top ? 3u : 5u) << AARCH32_VCVT_ROUNDING_SHIFT; // toward zero, or FPSCR's (VCVTR)
        ir_put(B, a32_slot_s(s_d), tr32(L, vcvt(L, v, how)));
        return A32_NEXT;
    }
    default: return a32_undefined(L); // VJCVT: vfp_dp_undefined
    }
}

// The ARMv8 additions in the unconditional space (1111 1110 .... 101x ...0): VSEL, VMAXNM, VMINNM,
// VRINT{A,N,P,M} and VCVT{A,N,P,M}; FPSCR's controls but for the rounding they name.
static int vfp_v8(A32Lift *L, uint32_t insn) {
    int dbl = (int)BIT(8);
    unsigned d = vreg(dbl, F(15, 12), BIT(22)), n = vreg(dbl, F(19, 16), BIT(7)), m = vreg(dbl, F(3, 0), BIT(5));
    if (BIT(23) ? F(21, 20) != 0 && (F(21, 20) != 3 || !BIT(6) || F(19, 18) < 2 || (F(19, 18) == 2 && BIT(7)))
                : BIT(6))
        return a32_undefined(L);
    a32_skip_unless(L);
    if (!BIT(23)) { // VSEL<cc>: EQ, VS, GE, GT on the APSR
        static const unsigned cc[4] = {0x0, 0x6, 0xa, 0xc};
        put_r(L, dbl, d, ir_select(B, a32_cond(L, cc[F(21, 20)]), get_r(L, dbl, n), get_r(L, dbl, m)));
        return A32_NEXT;
    }
    if (F(21, 20) == 0) { // VMAXNM, VMINNM (bit 6)
        put_v(L, A32_V_N, get_r(L, dbl, n));
        put_v(L, A32_V_M, get_r(L, dbl, m));
        FP(fp2(dbl, BIT(6) ? FP2_MINNM : FP2_MAXNM, A32_V_D, A32_V_N, A32_V_M));
        put_r(L, dbl, d, get_v(L, dbl, A32_V_D));
        return A32_NEXT;
    }
    unsigned rm = F(17, 16);
    if (F(19, 18) == 2) { // VRINTA, VRINTN, VRINTP, VRINTM
        static const unsigned op[4] = {FP1_RINTA, FP1_RINTN, FP1_RINTP, FP1_RINTM};
        put_v(L, A32_V_M, get_r(L, dbl, m));
        FP(fp1(dbl, op[rm], A32_V_D, A32_V_M));
        put_r(L, dbl, d, get_v(L, dbl, A32_V_D));
        return A32_NEXT;
    }
    // VCVTA, VCVTN, VCVTP, VCVTM to a 32-bit integer in an S register (bit 7: signed)
    static const unsigned rounding[4] = {4, 0, 1, 2};
    unsigned s_d = vreg(0, F(15, 12), BIT(22));
    IrValue v = get_r(L, dbl, m);
    if (!dbl) v = zx64(L, v);
    uint32_t how = AARCH32_VCVT_TO_INT | (dbl ? AARCH32_VCVT_DOUBLE : 0u) | (BIT(7) ? 0u : AARCH32_VCVT_UNSIGNED) |
                   rounding[rm] << AARCH32_VCVT_ROUNDING_SHIFT;
    ir_put(B, a32_slot_s(s_d), tr32(L, vcvt(L, v, how)));
    return A32_NEXT;
}

// FPSCR is FPSR's status bits and FPCR's controls. The bits a write keeps are qemu-arm's (-cpu max):
// NZCV, QC, the controls (AHP, DN, FZ, RMode, Stride, FZ16, Len) and the cumulative flags; the trap
// enables read as zero, as on cores without trapping.
enum { FPSCR_STATUS = 0xf800009fu, FPSCR_CONTROL = 0x07ff0000u };

static IrValue fpscr(A32Lift *L) {
    return ir_bin(B, IR_OR, ir_bin(B, IR_AND, ir_get(B, IR_I32, AARCH64_SLOT_FPSR), a32_c32(L, FPSCR_STATUS)),
                  ir_bin(B, IR_AND, ir_get(B, IR_I32, AARCH64_SLOT_FPCR), a32_c32(L, FPSCR_CONTROL)));
}

// The element of D(r) a scalar move names (opc1:opc2): its size in bytes and index; 0 when reserved.
static unsigned scalar_lane(unsigned opc, unsigned *index) {
    if (opc & 8u) return *index = opc & 7u, 1u;
    if (opc & 1u) return *index = (opc >> 1) & 3u, 2u;
    if (!(opc & 2u)) return *index = opc >> 2, 4u;
    return 0;
}

// 8, 16 and 32-bit transfers between core and extension registers (cond 1110 .... 101x ...1).
static int vfp_transfer(A32Lift *L, uint32_t insn) {
    unsigned l = BIT(20), c = BIT(8), a = F(23, 21), rt = F(15, 12);
    if (rt == 15 && !(l && !c && a == 7)) return a32_undefined(L);
    if (!c) {
        if (F(6, 5) || F(3, 0)) return a32_undefined(L);
        if (a == 0) { // VMOV Sn <-> Rt
            unsigned s = vreg(0, F(19, 16), BIT(7));
            a32_skip_unless(L);
            if (l) a32_wr_reg(L, rt, ir_get(B, IR_I32, a32_slot_s(s)));
            else ir_put(B, a32_slot_s(s), a32_rd(L, rt));
            return A32_NEXT;
        }
        // VMRS, VMSR: FPSCR alone at EL0 (FPSID, MVFR*, FPEXC are UNDEFINED there).
        if (a != 7 || F(19, 16) != 1 || BIT(7)) return a32_undefined(L);
        a32_skip_unless(L);
        if (!l) {
            IrValue v = a32_rd(L, rt);
            ir_put(B, AARCH64_SLOT_FPSR, ir_bin(B, IR_AND, v, a32_c32(L, FPSCR_STATUS)));
            ir_put(B, AARCH64_SLOT_FPCR, ir_bin(B, IR_AND, v, a32_c32(L, FPSCR_CONTROL)));
            return A32_NEXT;
        }
        IrValue v = fpscr(L);
        if (rt != 15) {
            a32_wr_reg(L, rt, v);
            return A32_NEXT;
        }
        static const uint32_t slots[4] = {AARCH64_SLOT_N, AARCH64_SLOT_Z, AARCH64_SLOT_C, AARCH64_SLOT_V};
        for (unsigned i = 0; i < 4; ++i)
            ir_put(B, slots[i], ir_bin(B, IR_AND, ir_bin(B, IR_SHR, v, a32_c32(L, 31 - i)), a32_c32(L, 1)));
        return A32_NEXT;
    }
    if (F(3, 0)) return a32_undefined(L);
    unsigned r = BIT(7) << 4 | F(19, 16), opc = F(22, 21) << 2 | F(6, 5), index;
    if (l) { // VMOV.<dt> Rt, Dn[x]: bit 23 unsigned
        unsigned size = scalar_lane(opc, &index);
        if (!size || (size == 4 && BIT(23))) return a32_undefined(L);
        a32_skip_unless(L);
        IrType ty = size == 1 ? IR_I8 : size == 2 ? IR_I16 : IR_I32;
        IrValue v = ir_get(B, ty, a32_slot_d(r) + index * size);
        if (size < 4) v = ir_conv(B, BIT(23) ? IR_ZEXT : IR_SEXT, IR_I32, v);
        a32_wr_reg(L, rt, v);
        return A32_NEXT;
    }
    if (!BIT(23)) { // VMOV.<size> Dd[x], Rt
        unsigned size = scalar_lane(opc, &index);
        if (!size) return a32_undefined(L);
        a32_skip_unless(L);
        IrValue v = a32_rd(L, rt);
        if (size < 4) v = ir_conv(B, IR_TRUNC, size == 1 ? IR_I8 : IR_I16, v);
        ir_put(B, a32_slot_d(r) + index * size, v);
        return A32_NEXT;
    }
    // VDUP.<size> Qd/Dd, Rt: B (bit 22) and E (bit 5) give the size, Q (bit 21) the register
    unsigned be = BIT(22) << 1 | BIT(5), q = BIT(21);
    if (be == 3 || BIT(6) || (q && (r & 1u))) return a32_undefined(L);
    a32_skip_unless(L);
    IrValue v = zx64(L, a32_rd(L, rt));
    if (be == 2) v = ir_bin(B, IR_MUL, ir_bin(B, IR_AND, v, c64(L, 0xff)), c64(L, UINT64_C(0x0101010101010101)));
    else if (be == 1) v = ir_bin(B, IR_MUL, ir_bin(B, IR_AND, v, c64(L, 0xffff)), c64(L, UINT64_C(0x0001000100010001)));
    else v = ir_bin(B, IR_MUL, v, c64(L, UINT64_C(0x0000000100000001)));
    ir_put(B, a32_slot_d(r), v);
    if (q) ir_put(B, a32_slot_d(r + 1u), v);
    return A32_NEXT;
}

// 64-bit transfers between two core registers and D(m) or S(m), S(m+1) (cond 1100 010x .... 101x).
static int vfp_transfer64(A32Lift *L, uint32_t insn) {
    unsigned to_core = BIT(20), rt2 = F(19, 16), rt = F(15, 12), dbl = BIT(8);
    if (F(7, 6) || !BIT(4) || rt == 15 || rt2 == 15) return a32_undefined(L); // Rt == Rt2: Rt2's, as qemu-arm
    unsigned m = vreg((int)dbl, F(3, 0), BIT(5));
    // S31 with "S32" is UNPREDICTABLE: S32 is then the low word of D16 (its slot), as in qemu-arm.
    a32_skip_unless(L);
    if (to_core) {
        IrValue v = dbl ? ir_get(B, IR_I64, a32_slot_d(m))
                        : ir_bin(B, IR_OR, zx64(L, ir_get(B, IR_I32, a32_slot_s(m))),
                                 ir_bin(B, IR_SHL, zx64(L, ir_get(B, IR_I32, a32_slot_s(m + 1u))), c64(L, 32)));
        a32_wr_reg(L, rt, tr32(L, v));
        a32_wr_reg(L, rt2, tr32(L, ir_bin(B, IR_SHR, v, c64(L, 32))));
        return A32_NEXT;
    }
    IrValue lo = a32_rd(L, rt), hi = a32_rd(L, rt2);
    if (dbl) {
        ir_put(B, a32_slot_d(m), ir_bin(B, IR_OR, zx64(L, lo), ir_bin(B, IR_SHL, zx64(L, hi), c64(L, 32))));
    } else {
        ir_put(B, a32_slot_s(m), lo);
        ir_put(B, a32_slot_s(m + 1u), hi);
    }
    return A32_NEXT;
}

// VLDR, VSTR, VLDM, VSTM (VPUSH, VPOP), and FLDMX/FSTMX (an odd count of words with D registers).
// Each word is accessed aligned (MemA): a load faults with IR_MEM_ALIGNED, a store checks first.
static int vfp_load_store(A32Lift *L, uint32_t insn) {
    unsigned p = BIT(24), u = BIT(23), w = BIT(21), l = BIT(20), rn = F(19, 16), imm8 = F(7, 0);
    int dbl = (int)BIT(8);
    if (!p && !u) return BIT(22) && !w ? vfp_transfer64(L, insn) : a32_undefined(L);
    if (p == u && w) return a32_undefined(L);
    unsigned d = vreg(dbl, F(15, 12), BIT(22));
    unsigned count = 1, words;
    if (p && !w) { // VLDR, VSTR
        words = dbl ? 2u : 1u;
    } else {
        count = dbl ? imm8 / 2u : imm8;
        words = imm8;
        if (!count || (dbl && count > 16) || d + count > 32 || (rn == 15 && w)) return a32_undefined(L);
    }
    a32_skip_unless(L);
    IrValue base = a32_base(L, rn);
    IrValue address;
    IrValue moved = IR_NONE;
    if (p && !w) {
        address = ir_bin(B, u ? IR_ADD : IR_SUB, base, a32_c32(L, imm8 * 4u));
    } else {
        address = u ? base : ir_bin(B, IR_SUB, base, a32_c32(L, words * 4u));
        if (w) moved = u ? ir_bin(B, IR_ADD, base, a32_c32(L, words * 4u)) : address;
    }
    IrValue a64 = zx64(L, address);
    unsigned fl = a32_mem_flags(rn);
    unsigned per = dbl ? 8u : 4u;
    if (l) {
        IrValue v[32];
        for (unsigned i = 0; i < count; ++i) {
            IrValue at = ir_bin(B, IR_ADD, a64, c64(L, i * per));
            v[i] = ir_load(B, IR_I32, at, fl | IR_MEM_ALIGNED);
            if (dbl) {
                IrValue hi = ir_load(B, IR_I32, ir_bin(B, IR_ADD, at, c64(L, 4)), fl | IR_MEM_ALIGNED);
                v[i] = ir_bin(B, IR_OR, zx64(L, v[i]), ir_bin(B, IR_SHL, zx64(L, hi), c64(L, 32)));
            }
        }
        if (moved != IR_NONE) a32_wr_reg(L, rn, moved);
        for (unsigned i = 0; i < count; ++i) put_r(L, dbl, d + i, v[i]);
    } else {
        // The registers are consecutive in the state (S(n+1), D(n+1) right after S(n), D(n)): one store.
        a32_check_aligned(L, a64, 3);
        ir_store_state(B, a64, dbl ? a32_slot_d(d) : a32_slot_s(d), count * per, IR_NONE, fl);
        if (moved != IR_NONE) a32_wr_reg(L, rn, moved);
    }
    return A32_NEXT;
}

int a32_lift_vfp(A32Lift *L, uint32_t insn) {
    unsigned cond = F(31, 28);
    if (F(27, 24) == 0xe) {
        if (cond == 15) return BIT(4) ? a32_undefined(L) : vfp_v8(L, insn);
        return BIT(4) ? vfp_transfer(L, insn) : vfp_dp(L, insn);
    }
    if (cond == 15 || F(27, 25) != 6) return a32_undefined(L);
    return vfp_load_store(L, insn);
}

// Advanced SIMD (lift_internal.h): data processing, and element and structure loads and stores, of
// A32 (1111 001U, 1111 0100) and T32 (111U 1111, 1111 1001), in A32's form. ARM DDI 0487, part F:
// "Advanced SIMD data-processing", "Advanced SIMD element or structure load/store"; and the
// Cryptographic Extension's AES, SHA-1, SHA-256 and VMULL.P64.
//
// Each instruction is lifted as the AArch64 Advanced SIMD word that computes it (refactor/58-aarch32.md
// section 3.5): a quadword operand is V(n) itself, a doubleword operand is copied to the low half of a
// scratch register (V16 the destination, V17, V18 the sources) and a doubleword result copied back
// from V16, so that AArch64's 64-bit forms, which clear the upper half they write, touch nothing of
// AArch32's. The word is IR where AArch64's front end lowers it so (aarch64_lift_simd), else a call of
// AARCH32_HELPER_NEON, which executes it with Advanced SIMD's standard FPSCR value. Loads and stores
// are AArch64's LD1..LD4 and ST1..ST4 (aarch64_lift_struct_*) on the D registers in place.

#include "lift_internal.h"
#include "../aarch64/lift.h"

#define F(hi, lo) ((insn >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1u))
#define BIT(n) ((insn >> (n)) & 1u)
#define B (L->b)

#define VD (BIT(22) << 4 | F(15, 12))
#define VN (BIT(7) << 4 | F(19, 16))
#define VM (BIT(5) << 4 | F(3, 0))

static IrValue c64(A32Lift *L, uint64_t v) { return ir_const(B, IR_I64, v); }
static IrValue get_d(A32Lift *L, unsigned d) { return ir_get(B, IR_I64, a32_slot_d(d)); }
static void put_d(A32Lift *L, unsigned d, IrValue v) { ir_put(B, a32_slot_d(d), v); }
static IrValue get_vlo(A32Lift *L, unsigned v) { return ir_get(B, IR_I64, AARCH64_SLOT_VREG(v)); }
static void put_vlo(A32Lift *L, unsigned v, IrValue x) { ir_put(B, AARCH64_SLOT_VREG(v), x); }

static int word(A32Lift *L, uint32_t w) {
    return aarch64_lift_simd(B, L->key, w, aarch32_ir_helpers[AARCH32_HELPER_NEON], 0) ? A32_ENDED : A32_NEXT;
}
#define W(w)                                                                                                           \
    do {                                                                                                               \
        if (word(L, (w))) return A32_ENDED;                                                                            \
    } while (0)

// An operand's AArch64 register: Q(reg / 2) in place (q), or D(reg) copied to the scratch register.
static unsigned src(A32Lift *L, int q, unsigned reg, unsigned scratch) {
    if (q) return reg >> 1;
    put_vlo(L, scratch, get_d(L, reg));
    return scratch;
}
// The destination: Q(reg / 2), or V16 holding D(reg) (an accumulation reads it); dst_end copies it back.
static unsigned dst(A32Lift *L, int q, unsigned reg) { return src(L, q, reg, A32_V_D); }
static void dst_end(A32Lift *L, int q, unsigned reg) {
    if (!q) put_d(L, reg, get_vlo(L, A32_V_D));
}

// AArch64's Advanced SIMD words, registers apart.
static uint32_t three_same(unsigned q, unsigned u, unsigned size, unsigned op5) {
    return 0x0e200400u | q << 30 | u << 29 | size << 22 | op5 << 11;
}
static uint32_t three_same_scalar(unsigned u, unsigned size, unsigned op5) { return 0x5e200400u | u << 29 | size << 22 | op5 << 11; }
static uint32_t three_diff(unsigned u, unsigned size, unsigned op4) { return 0x0e200000u | u << 29 | size << 22 | op4 << 12; }
static uint32_t two_misc(unsigned q, unsigned u, unsigned size, unsigned op5) {
    return 0x0e200800u | q << 30 | u << 29 | size << 22 | op5 << 12;
}
static uint32_t regs(unsigned d, unsigned n, unsigned m) { return m << 16 | n << 5 | d; }

// Vd = Vn op Vm on three registers of one width (q), a vector word whose registers are filled in.
static int same3(A32Lift *L, int q, unsigned d, unsigned n, unsigned m, uint32_t w) {
    unsigned rn = src(L, q, n, A32_V_N), rm = src(L, q, m, A32_V_M), rd = dst(L, q, d);
    W(w | regs(rd, rn, rm));
    dst_end(L, q, d);
    return A32_NEXT;
}

// Vd = op Vm (q): a word whose Vn is Vm.
static int same2(A32Lift *L, int q, unsigned d, unsigned m, uint32_t w) {
    unsigned rm = src(L, q, m, A32_V_M), rd = dst(L, q, d);
    W(w | regs(rd, rm, 0));
    dst_end(L, q, d);
    return A32_NEXT;
}

// VMLA and VMLS of floats: the product rounded, then added or subtracted (not fused), in V19.
static int mul_acc_f(A32Lift *L, int q, unsigned d, unsigned n, unsigned m, int sub, int m_is_v) {
    unsigned rn = src(L, q, n, A32_V_N), rm = m_is_v ? m : src(L, q, m, A32_V_M), rd = dst(L, q, d);
    W(three_same(q, 1, 0, 0x1b) | regs(A32_V_T, rn, rm));                    // FMUL
    W(three_same(q, 0, sub ? 2u : 0u, 0x1a) | regs(rd, rd, A32_V_T));     // FADD, FSUB
    dst_end(L, q, d);
    return A32_NEXT;
}

// VRECPS, VRSQRTS: AArch32's FPRecipStep and FPRSqrtStep, which are not fused as AArch64's FRECPS
// and FRSQRTS are: 2 - n * m and (3 - n * m) / 2 of the rounded product, which is +0 for an
// infinity times a zero (or a denormal, a zero with the standard FPSCR value). Such an infinity is
// made a zero first; the rest is FMUL, FSUB and FMUL by 0.5 (exact).
static IrValue splat32(A32Lift *L, uint32_t v) { return ir_vec(B, IR_VSPLAT, 2, a32_c32(L, v), IR_NONE); }
static IrValue get_q_or_d(A32Lift *L, int q, unsigned r) {
    return q ? ir_get(B, IR_V128, AARCH64_SLOT_VREG(r >> 1)) : ir_conv(B, IR_ZEXT, IR_V128, get_d(L, r));
}
static uint32_t fmov_imm(unsigned q, unsigned imm8, unsigned rd) {
    return 0x0f00f400u | q << 30 | (imm8 >> 5) << 16 | (imm8 & 31u) << 5 | rd;
}
static int neon_step(A32Lift *L, unsigned q, unsigned d, unsigned n, unsigned m, int rsqrt) {
    IrValue a = get_q_or_d(L, (int)q, n), b = get_q_or_d(L, (int)q, m);
    IrValue abs = splat32(L, 0x7fffffffu), exp = splat32(L, 0x7f800000u), zero = splat32(L, 0);
    IrValue inf_a = ir_vec(B, IR_VCMPEQ, 2, ir_bin(B, IR_AND, a, abs), exp);
    IrValue inf_b = ir_vec(B, IR_VCMPEQ, 2, ir_bin(B, IR_AND, b, abs), exp);
    IrValue zero_a = ir_vec(B, IR_VCMPEQ, 2, ir_bin(B, IR_AND, a, exp), zero);
    IrValue zero_b = ir_vec(B, IR_VCMPEQ, 2, ir_bin(B, IR_AND, b, exp), zero);
    ir_put(B, AARCH64_SLOT_VREG(A32_V_N), ir_bin(B, IR_XOR, a, ir_bin(B, IR_AND, a, ir_bin(B, IR_AND, inf_a, zero_b))));
    ir_put(B, AARCH64_SLOT_VREG(A32_V_M), ir_bin(B, IR_XOR, b, ir_bin(B, IR_AND, b, ir_bin(B, IR_AND, inf_b, zero_a))));
    unsigned rd = dst(L, (int)q, d);
    W(three_same(q, 1, 0, 0x1b) | regs(A32_V_T, A32_V_N, A32_V_M));       // FMUL
    W(fmov_imm(q, rsqrt ? 0x08u : 0x00u, A32_V_T2));                       // 3.0, 2.0
    W(three_same(q, 0, 2, 0x1a) | regs(rsqrt ? A32_V_T : rd, A32_V_T2, A32_V_T)); // FSUB
    if (rsqrt) {
        W(fmov_imm(q, 0x60u, A32_V_T2)); // 0.5
        W(three_same(q, 1, 0, 0x1b) | regs(rd, A32_V_T, A32_V_T2));
    }
    dst_end(L, (int)q, d);
    return A32_NEXT;
}

// ---- Three registers of the same length --------------------------------------------------------------

static int neon_three_same(A32Lift *L, uint32_t insn) {
    unsigned u = BIT(24), size = F(21, 20), a = F(11, 8), b4 = BIT(4), q = BIT(6);
    unsigned d = VD, n = VN, m = VM;
    if (q && ((d | n | m) & 1u)) return a32_undefined(L);
    if (a == 12 && !b4) { // SHA1C, SHA1P, SHA1M, SHA1SU0, SHA256H, SHA256H2, SHA256SU1
        if (!q || (u && size == 3)) return a32_undefined(L);
        a32_skip_unless(L);
        W(0x5e000000u | (u << 2 | size) << 12 | regs(d >> 1, n >> 1, m >> 1));
        return A32_NEXT;
    }
    if (a >= 12) { // floating point: size<1> selects the operation, size<0> is half precision
        unsigned op = size >> 1, op5, wu = u;
        if (size & 1u) return a32_unimplemented(L); // FP16: not in this CPU
        switch (a << 1 | b4) {
        case 25: // VFMA, VFMS
            if (u) return a32_undefined(L);
            op5 = 0x19;
            break;
        case 26: op5 = 0x1a; break; // VADD, VSUB (U 0); VPADD (U 1, op 0), VABD (U 1, op 1)
        case 27: // VMLA, VMLS (U 0); VMUL (U 1, op 0)
            if (u && op) return a32_undefined(L);
            if (!u) {
                a32_skip_unless(L);
                return mul_acc_f(L, (int)q, d, n, m, (int)op, 0);
            }
            op5 = 0x1b;
            break;
        case 28: // VCEQ (U 0, op 0); VCGE (U 1, op 0), VCGT (U 1, op 1)
            if (!u && op) return a32_undefined(L);
            op5 = 0x1c;
            break;
        case 29: // VACGE, VACGT
            if (!u) return a32_undefined(L);
            op5 = 0x1d;
            break;
        case 30: op5 = 0x1e; break; // VMAX, VMIN (U 0); VPMAX, VPMIN (U 1)
        default: // VRECPS, VRSQRTS (U 0); VMAXNM, VMINNM (U 1): AArch64's FMAXNM, FMINNM
            if (!u) {
                a32_skip_unless(L);
                return neon_step(L, q, d, n, m, (int)op);
            }
            op5 = 0x18u, wu = 0;
            break;
        }
        if (u && q && (op5 == 0x1e || (op5 == 0x1a && !op))) return a32_undefined(L); // pairwise: D only
        a32_skip_unless(L);
        return same3(L, (int)q, d, n, m, three_same(q, wu, op << 1, op5));
    }
    // Integer: AArch64's opcode is A:B, but that VSHL and its kin take the shift from Vn, AArch64's from Vm.
    unsigned op5 = a << 1 | b4, wu = u;
    int s64 = 0, swap = 0;
    switch (op5) {
    case 1: case 5: case 16: s64 = 1; break;                    // VQADD, VQSUB, VADD/VSUB
    case 8: case 9: case 10: case 11: s64 = 1, swap = 1; break; // VSHL, VQSHL, VRSHL, VQRSHL
    case 3: s64 = 1; break;                                     // the bitwise ones: size is the operation
    case 19: // VMUL (U 0), VMUL.P8 (U 1)
        if (u && size) return a32_undefined(L);
        break;
    case 20: case 21: // VPMAX, VPMIN
        if (q) return a32_undefined(L);
        break;
    case 22: // VQDMULH, VQRDMULH
        if (size == 0 || size == 3) return a32_undefined(L);
        break;
    case 23: // VPADD (U 0); VQRDMLAH (U 1: FEAT_RDM, not in this CPU)
        if (u) return a32_unimplemented(L);
        if (q) return a32_undefined(L);
        break;
    default: break;
    }
    if (size == 3 && !s64) return a32_undefined(L);
    if (swap) {
        unsigned t = n;
        n = m, m = t;
    }
    a32_skip_unless(L);
    uint32_t w = (size == 3 && !q && op5 != 3) ? three_same_scalar(wu, 3, op5) : three_same(q, wu, size, op5);
    return same3(L, (int)q, d, n, m, w);
}

// ---- One register and a modified immediate --------------------------------------------------------

static int neon_modimm(A32Lift *L, uint32_t insn) {
    unsigned q = BIT(6), op = BIT(5), cmode = F(11, 8), d = VD;
    unsigned imm8 = BIT(24) << 7 | F(18, 16) << 4 | F(3, 0);
    if ((q && (d & 1u)) || (cmode == 15 && op)) return a32_undefined(L);
    a32_skip_unless(L);
    unsigned rd = dst(L, (int)q, d);
    W(0x0f000400u | q << 30 | op << 29 | (imm8 >> 5) << 16 | cmode << 12 | (imm8 & 31u) << 5 | rd);
    dst_end(L, (int)q, d);
    return A32_NEXT;
}

// ---- Two registers and a shift amount ----------------------------------------------------------------

static int neon_shift(A32Lift *L, uint32_t insn) {
    unsigned u = BIT(24), a = F(11, 8), l = BIT(7), q = BIT(6), imm7 = l << 6 | F(21, 16);
    unsigned d = VD, m = VM, op5;
    if (a == 8 || a == 9 || a == 10) { // narrowing (D <- Q), and VSHLL/VMOVL (Q <- D): bit 6 is not Q
        if (l || (a == 10 && q)) return a32_undefined(L);
        if (a == 10 ? (d & 1u) : (m & 1u)) return a32_undefined(L);
        op5 = a == 10 ? 0x14u : 0x10u | (a == 9) << 1 | q;
        a32_skip_unless(L);
        if (a == 10) {
            unsigned rn = src(L, 0, m, A32_V_M);
            W(0x0f000400u | u << 29 | imm7 << 16 | op5 << 11 | rn << 5 | d >> 1);
            return A32_NEXT;
        }
        W(0x0f000400u | u << 29 | imm7 << 16 | op5 << 11 | (m >> 1) << 5 | A32_V_D);
        dst_end(L, 0, d);
        return A32_NEXT;
    }
    if (q && ((d | m) & 1u)) return a32_undefined(L);
    switch (a) {
    case 0: case 1: case 2: case 3: op5 = a << 1; break; // VSHR, VSRA, VRSHR, VRSRA
    case 4: // VSRI
        if (!u) return a32_undefined(L);
        op5 = 0x08;
        break;
    case 5: op5 = 0x0a; break; // VSHL (U 0), VSLI (U 1)
    case 6: // VQSHLU
        if (!u) return a32_undefined(L);
        op5 = 0x0c;
        break;
    case 7: op5 = 0x0e; break; // VQSHL
    case 12: case 13: return a32_unimplemented(L); // VCVT with half precision: not in this CPU
    case 14: case 15: // VCVT between float and fixed point (bit 8: to fixed)
        if (l || !BIT(21)) return a32_undefined(L);
        op5 = a == 14 ? 0x1cu : 0x1fu;
        break;
    default: return a32_undefined(L);
    }
    a32_skip_unless(L);
    uint32_t w = (l && !q) ? 0x5f000400u : 0x0f000400u | q << 30;
    return same2(L, (int)q, d, m, w | u << 29 | imm7 << 16 | op5 << 11);
}

// ---- Three registers of different lengths ---------------------------------------------------------

static int neon_three_diff(A32Lift *L, uint32_t insn) {
    unsigned u = BIT(24), size = F(21, 20), a = F(11, 8), d = VD, n = VN, m = VM, wsize = size;
    int narrow = a == 4 || a == 6, wide = a == 1 || a == 3;
    if (a == 15) return a32_undefined(L);
    if ((a == 9 || a == 11 || a == 13) && (u || size == 0)) return a32_undefined(L); // VQDMLAL, VQDMLSL, VQDMULL
    if (a == 14) { // VMULL.P8, VMULL.P64
        if (u || size == 1) return a32_undefined(L);
        if (size == 2) wsize = 3;
    }
    if (narrow ? ((n | m) & 1u) : ((d & 1u) || (wide && (n & 1u)))) return a32_undefined(L);
    a32_skip_unless(L);
    unsigned rn = src(L, narrow || wide, n, A32_V_N), rm = src(L, narrow, m, A32_V_M);
    unsigned rd = narrow ? A32_V_D : d >> 1;
    W(three_diff(u, wsize, a) | regs(rd, rn, rm));
    if (narrow) dst_end(L, 0, d);
    return A32_NEXT;
}

// ---- Two registers and a scalar --------------------------------------------------------------------
// The scalar is duplicated to every lane of V18 (DUP), and the vector form computes the rest.

static int neon_scalar(A32Lift *L, uint32_t insn) {
    unsigned u = BIT(24), size = F(21, 20), a = F(11, 8), d = VD, n = VN;
    int is_float = (a & 0xbu) == 1 || a == 9, is_long = (a & 3u) >= 2 && a < 12, q = !is_long && u;
    if (size == 0 || a == 14 || a == 15) return a == 14 || a == 15 ? a32_unimplemented(L) : a32_undefined(L);
    if (is_float && size == 1) return a32_unimplemented(L); // FP16
    if (is_long && (a & 1u) && u) return a32_undefined(L);   // VQDMLAL, VQDMLSL, VQDMULL
    if (is_long ? (d & 1u) : (q && ((d | n) & 1u))) return a32_undefined(L);
    unsigned m = size == 1 ? F(2, 0) : F(3, 0), index = size == 1 ? BIT(5) << 1 | BIT(3) : BIT(5);
    a32_skip_unless(L);
    put_vlo(L, A32_V_T2, get_d(L, m));
    W(0x4e000400u | (size == 1 ? index << 2 | 2u : index << 3 | 4u) << 16 | A32_V_T2 << 5 | A32_V_M); // DUP V18
    if (is_long) {
        static const unsigned op4[12] = {0, 0, 8, 9, 0, 0, 10, 11, 0, 0, 12, 13};
        unsigned rn = src(L, 0, n, A32_V_N);
        W(three_diff(u, size, op4[a]) | regs(d >> 1, rn, A32_V_M));
        return A32_NEXT;
    }
    if (a == 1 || a == 5) return mul_acc_f(L, q, d, n, A32_V_M, a == 5, 1);
    uint32_t w;
    switch (a) {
    case 0: w = three_same((unsigned)q, 0, size, 0x12); break;  // VMLA: MLA
    case 4: w = three_same((unsigned)q, 1, size, 0x12); break;  // VMLS: MLS
    case 8: w = three_same((unsigned)q, 0, size, 0x13); break;  // VMUL: MUL
    case 9: w = three_same((unsigned)q, 1, 0, 0x1b); break;     // VMUL.F32: FMUL
    case 12: w = three_same((unsigned)q, 0, size, 0x16); break; // VQDMULH: SQDMULH
    default: w = three_same((unsigned)q, 1, size, 0x16); break; // VQRDMULH: SQRDMULH
    }
    unsigned rn = src(L, q, n, A32_V_N), rd = dst(L, q, d);
    W(w | regs(rd, rn, A32_V_M));
    dst_end(L, q, d);
    return A32_NEXT;
}

// ---- Two registers, miscellaneous ----------------------------------------------------------------------

// VSWP, VTRN, VUZP, VZIP: both registers written. AArch64's TRN1/TRN2, UZP1/UZP2, ZIP1/ZIP2 of the two.
static int neon_pairs(A32Lift *L, unsigned kind, unsigned size, int q, unsigned d, unsigned m) {
    unsigned bytes = q ? 2u : 1u;
    IrValue vd[2], vm[2];
    for (unsigned i = 0; i < bytes; ++i) vd[i] = get_d(L, d + i), vm[i] = get_d(L, m + i);
    if (kind == 0) { // VSWP
        for (unsigned i = 0; i < bytes; ++i) put_d(L, d + i, vm[i]), put_d(L, m + i, vd[i]);
        return A32_NEXT;
    }
    for (unsigned i = 0; i < bytes; ++i) {
        ir_put(B, AARCH64_SLOT_VREG(A32_V_N) + 8u * i, vd[i]);
        ir_put(B, AARCH64_SLOT_VREG(A32_V_M) + 8u * i, vm[i]);
    }
    static const unsigned first[4] = {0, 2, 1, 3}; // TRN1, UZP1, ZIP1 (opcode bits 14:12)
    uint32_t w = 0x0e000800u | (unsigned)q << 30 | size << 22 | regs(0, A32_V_N, A32_V_M);
    W(w | first[kind] << 12 | A32_V_D);
    W(w | (first[kind] | 4u) << 12 | A32_V_T);
    for (unsigned i = 0; i < bytes; ++i) { // Vm first: with d == m (UNKNOWN), Vd's (qemu-arm's for D)
        put_d(L, m + i, ir_get(B, IR_I64, AARCH64_SLOT_VREG(A32_V_T) + 8u * i));
        put_d(L, d + i, ir_get(B, IR_I64, AARCH64_SLOT_VREG(A32_V_D) + 8u * i));
    }
    return A32_NEXT;
}

enum { SAME, NARROW, LENGTHEN, QONLY }; // the operands' shapes: Vd, Vm of Q (q) or D; Dd <- Qm; Qd <- Dm; Qd, Qm
static int neon_two_misc(A32Lift *L, uint32_t insn) {
    unsigned size = F(19, 18), a = F(17, 16), opc = F(10, 7), q = BIT(6), d = VD, m = VM;
    unsigned u = 0, op5 = 0, wsize = size, shape = SAME;
    uint32_t w = 0;
    switch (a) {
    case 0:
        if (size == 3) return a32_undefined(L);
        switch (opc) {
        case 0: op5 = 0; break;                                                   // VREV64
        case 1: if (size > 1) return a32_undefined(L); op5 = 0, u = 1; break;      // VREV32
        case 2: if (size) return a32_undefined(L); op5 = 1; break;                // VREV16
        case 4: case 5: op5 = 2, u = opc & 1u; break;                             // VPADDL
        case 6: case 7: // AESE, AESD, AESMC, AESIMC (bits 7:6)
            if (size) return a32_undefined(L);
            w = 0x4e284800u | ((opc & 1u) << 1 | q) << 12;
            shape = QONLY;
            break;
        case 8: op5 = 4; break;                                                   // VCLS
        case 9: op5 = 4, u = 1; break;                                            // VCLZ
        case 10: if (size) return a32_undefined(L); op5 = 5; break;               // VCNT
        case 11: if (size) return a32_undefined(L); op5 = 5, u = 1; break;        // VMVN
        case 12: case 13: op5 = 6, u = opc & 1u; break;                           // VPADAL
        case 14: op5 = 7; break;                                                  // VQABS
        case 15: op5 = 7, u = 1; break;                                           // VQNEG
        default: return a32_undefined(L);
        }
        break;
    case 1: {
        static const unsigned ops[8][2] = {{8, 0}, {8, 1}, {9, 0}, {9, 1}, {10, 0}, {0, 0}, {11, 0}, {11, 1}};
        unsigned o = opc & 7u;
        if (opc == 5) { // SHA1H
            if (size != 2 || !q) return a32_undefined(L);
            w = 0x5e280800u;
            shape = QONLY;
            break;
        }
        if (o == 5 || size == 3) return a32_undefined(L);
        op5 = ops[o][0], u = ops[o][1];
        if (opc & 8u) { // the floating-point forms
            if (size == 1) return a32_unimplemented(L); // FP16
            if (size != 2) return a32_undefined(L);
            op5 += 4, wsize = 2; // FCMGT, FCMGE, FCMEQ, FCMLE, FCMLT #0, FABS, FNEG: a = 1
        }
        break;
    }
    case 2:
        if (opc <= 3) { // VSWP, VTRN, VUZP, VZIP
            if (size == 3 || (opc == 0 && size) || (q && ((d | m) & 1u)) || (opc >= 2 && !q && size == 2))
                return a32_undefined(L);
            a32_skip_unless(L);
            return neon_pairs(L, opc, size, (int)q, d, m);
        }
        switch (opc) {
        case 4: case 5: // VMOVN (XTN), VQMOVUN (SQXTUN); VQMOVN (SQXTN, UQXTN)
            if (size == 3) return a32_undefined(L);
            op5 = opc == 4 ? 0x12u : 0x14u, u = q, shape = NARROW;
            break;
        case 6: // VSHLL #size: SHLL
            if (size == 3 || q) return a32_undefined(L);
            op5 = 0x13, u = 1, shape = LENGTHEN;
            break;
        case 7: // SHA1SU1, SHA256SU0
            if (size != 2) return a32_undefined(L);
            w = q ? 0x5e282800u : 0x5e281800u;
            shape = QONLY;
            break;
        case 12: case 14: // VCVT.F16.F32 (FCVTN), VCVT.F32.F16 (FCVTL)
            if (size != 1 || q) return a32_undefined(L);
            op5 = opc == 12 ? 0x16u : 0x17u, wsize = 0, shape = opc == 12 ? NARROW : LENGTHEN;
            q = 0;
            break;
        default: { // VRINTN, VRINTX, VRINTA, VRINTZ, VRINTM, VRINTP
            static const unsigned rint[8][3] = {{0x18, 0, 0}, {0x19, 1, 0}, {0x18, 1, 0}, {0x19, 0, 1},
                                                {0, 0, 0},    {0x19, 0, 0}, {0, 0, 0},    {0x18, 0, 1}};
            if (size == 1) return a32_unimplemented(L);
            if (size != 2) return a32_undefined(L);
            op5 = rint[opc - 8][0], u = rint[opc - 8][1], wsize = rint[opc - 8][2] << 1;
            break;
        }
        }
        break;
    default: { // a 3: conversions and estimates of 32-bit lanes
        if (size == 1) return a32_unimplemented(L);
        if (size != 2) return a32_undefined(L);
        u = opc & 1u;
        if (opc < 8) { // VCVTA, VCVTN, VCVTP, VCVTM (bits 9:8)
            static const unsigned cvt[4][2] = {{0x1c, 0}, {0x1a, 0}, {0x1a, 1}, {0x1b, 0}};
            op5 = cvt[opc >> 1][0], wsize = cvt[opc >> 1][1] << 1;
        } else { // VRECPE, VRSQRTE (U32, F32), VCVT between F32 and S32/U32
            static const unsigned est[4][2] = {{0x1c, 1}, {0x1d, 1}, {0x1d, 0}, {0x1b, 1}};
            op5 = est[(opc - 8) >> 1][0], wsize = est[(opc - 8) >> 1][1] << 1;
        }
        break;
    }
    }
    if (shape == QONLY) {
        if ((d | m) & 1u) return a32_undefined(L);
        a32_skip_unless(L);
        W(w | regs(d >> 1, m >> 1, 0));
        return A32_NEXT;
    }
    if (shape == NARROW) {
        if (m & 1u) return a32_undefined(L);
        a32_skip_unless(L);
        W(two_misc(0, u, wsize, op5) | regs(A32_V_D, m >> 1, 0));
        dst_end(L, 0, d);
        return A32_NEXT;
    }
    if (shape == LENGTHEN) {
        if (d & 1u) return a32_undefined(L);
        a32_skip_unless(L);
        unsigned rn = src(L, 0, m, A32_V_M);
        W(two_misc(0, u, wsize, op5) | regs(d >> 1, rn, 0));
        return A32_NEXT;
    }
    if (q && ((d | m) & 1u)) return a32_undefined(L);
    a32_skip_unless(L);
    return same2(L, (int)q, d, m, two_misc(q, u, wsize, op5));
}

// VTBL, VTBX: a table of one to four D registers, AArch64's TBL, TBX on V19:V20 (32 bytes, zeros past
// the table). TBX keeps Vd's byte for an index past the table, which TBL of 32 bytes would not see for
// an index below 32: such indexes are made 0xff first.
static int neon_table(A32Lift *L, uint32_t insn) {
    unsigned len = F(9, 8) + 1u, n = VN, d = VD, m = VM, tbx = BIT(6);
    if (n + len > 32) return a32_undefined(L);
    a32_skip_unless(L);
    for (unsigned i = 0; i < 4; ++i)
        ir_put(B, AARCH64_SLOT_VREG(A32_V_T) + 8u * i, i < len ? get_d(L, n + i) : c64(L, 0));
    IrValue idx = get_d(L, m);
    if (tbx && len < 4) {
        IrValue v = ir_conv(B, IR_ZEXT, IR_V128, idx);
        IrValue limit = ir_vec(B, IR_VSPLAT, 0, a32_c32(L, 8u * len), IR_NONE);
        IrValue past = ir_vec(B, IR_VCMPEQ, 0, ir_vec(B, IR_VMAXU, 0, v, limit), v);
        idx = ir_conv(B, IR_TRUNC, IR_I64, ir_bin(B, IR_OR, v, past));
    }
    put_vlo(L, A32_V_M, idx);
    if (tbx) put_vlo(L, A32_V_D, get_d(L, d));
    W(0x0e002000u | tbx << 12 | regs(A32_V_D, A32_V_T, A32_V_M));
    put_d(L, d, get_vlo(L, A32_V_D));
    return A32_NEXT;
}

static int neon_misc(A32Lift *L, uint32_t insn) {
    unsigned q = BIT(6), d = VD, n = VN, m = VM;
    if (!BIT(24)) { // VEXT
        unsigned imm4 = F(11, 8);
        if ((q && ((d | n | m) & 1u)) || (!q && imm4 >= 8)) return a32_undefined(L);
        a32_skip_unless(L);
        return same3(L, (int)q, d, n, m, 0x2e000000u | q << 30 | imm4 << 11);
    }
    if (!BIT(11)) return neon_two_misc(L, insn);
    if (F(11, 10) == 2) return neon_table(L, insn);
    if (F(11, 7) == 0x18) { // VDUP (scalar): DUP (element), imm4 its imm5
        unsigned imm4 = F(19, 16);
        if (!(imm4 & 7u) || (q && (d & 1u))) return a32_undefined(L);
        a32_skip_unless(L);
        unsigned rn = src(L, 0, m, A32_V_M), rd = dst(L, (int)q, d);
        W(0x0e000400u | q << 30 | imm4 << 16 | regs(rd, rn, 0));
        dst_end(L, (int)q, d);
        return A32_NEXT;
    }
    return a32_undefined(L);
}

int a32_lift_neon(A32Lift *L, uint32_t insn) {
    if (!BIT(23)) return neon_three_same(L, insn);
    if (BIT(4)) {
        if (BIT(7) || F(21, 19)) return neon_shift(L, insn);
        return neon_modimm(L, insn);
    }
    if (F(21, 20) == 3) return neon_misc(L, insn);
    return BIT(6) ? neon_scalar(L, insn) : neon_three_diff(L, insn);
}

// ---- Element and structure loads and stores ---------------------------------------------------------
// AArch64's (aarch64_lift_struct_*) on the D registers where they are: the alignment the instruction
// names checked first, then the accesses, the registers and the base's writeback.

int a32_lift_neon_ls(A32Lift *L, uint32_t insn) {
    unsigned all = BIT(23), load = BIT(21), rn = F(19, 16), d = VD, rm = F(3, 0);
    unsigned bytes, align = 1, last;
    AArch64StructRegs regs = {.bytes = 8};
    enum { MULTIPLE, REPLICATE, LANE } kind;
    unsigned opcode = 0, size = 0, nregs = 0, eb = 0, lane = 0;
    if (BIT(20) || rn == 15) return a32_undefined(L);
    if (!all) { // multiple structures: A32's type is AArch64's opcode
        unsigned type = F(11, 8), al = F(5, 4), inc = 1, count;
        size = F(7, 6);
        switch (type) {
        case 7: count = 1; if (al & 2u) return a32_undefined(L); break;          // VLD1, one register
        case 10: count = 2; if (al == 3) return a32_undefined(L); break;          // two
        case 6: count = 3; if (al & 2u) return a32_undefined(L); break;           // three
        case 2: count = 4; break;                                                 // four
        case 8: case 9: count = 2, inc = type - 7u; if (al == 3) return a32_undefined(L); break; // VLD2
        case 3: count = 4; break;                                                 // VLD2, four registers
        case 4: case 5: count = 3, inc = type - 3u; if (al & 2u) return a32_undefined(L); break; // VLD3
        case 0: case 1: count = 4, inc = type + 1u; break;                        // VLD4
        default: return a32_undefined(L);
        }
        opcode = type == 3 ? 8u : type == 9 ? 8u : type == 5 ? 4u : type == 1 ? 0u : type;
        if (opcode != 7 && opcode != 10 && opcode != 6 && opcode != 2 && size == 3) return a32_undefined(L);
        align = al ? 4u << al : 1u;
        bytes = 8u * count;
        last = d + (count - 1u) * (type == 3 ? 1u : inc);
        if (type == 3) { // VLD2 of D(d), D(d+1) and D(d+2), D(d+3): LD2 of two 16-byte registers
            regs.bytes = 16, regs.slot[0] = a32_slot_d(d), regs.slot[1] = a32_slot_d(d + 2u);
        } else {
            unsigned n = aarch64_struct_multiple_regs(opcode, size, 0);
            for (unsigned i = 0; i < n; ++i) regs.slot[i] = a32_slot_d((d + i * inc) & 31u);
        }
        kind = MULTIPLE;
    } else if (F(11, 10) == 3) { // one element to all lanes (VLDn.<size> {Dd[]...}): LD1R..LD4R
        unsigned t = BIT(5), a = BIT(4), inc = t + 1u, ebytes;
        nregs = F(9, 8) + 1u, size = F(7, 6), ebytes = 1u << size;
        if (!load) return a32_undefined(L);
        switch (nregs) {
        case 1:
            if (size == 3 || (size == 0 && a)) return a32_undefined(L);
            align = a ? ebytes : 1u, inc = 1;
            break;
        case 2:
            if (size == 3) return a32_undefined(L);
            align = a ? 2u * ebytes : 1u;
            break;
        case 3:
            if (size == 3 || a) return a32_undefined(L);
            break;
        default:
            if (size == 3 && !a) return a32_undefined(L);
            if (size == 3) ebytes = 4, size = 2, align = 16;
            else align = !a ? 1u : size == 2 ? 8u : 4u * ebytes;
            break;
        }
        bytes = nregs * ebytes;
        if (nregs == 1 && t) { // to D(d) and D(d+1): one 16-byte register
            regs.bytes = 16, regs.slot[0] = a32_slot_d(d), last = d + 1u;
        } else {
            for (unsigned i = 0; i < nregs; ++i) regs.slot[i] = a32_slot_d((d + i * inc) & 31u);
            last = d + (nregs - 1u) * inc;
        }
        kind = REPLICATE;
    } else { // one lane
        unsigned ia = F(7, 4), inc = 1;
        size = F(11, 10), nregs = F(9, 8) + 1u, eb = 1u << size;
        if (size == 0) {
            lane = ia >> 1;
            if ((nregs == 1 || nregs == 3) && (ia & 1u)) return a32_undefined(L);
            align = (ia & 1u) ? (nregs == 2 ? 2u : 4u) : 1u;
        } else if (size == 1) {
            lane = ia >> 2;
            if ((nregs == 1 && (ia & 2u)) || (nregs == 3 && (ia & 1u))) return a32_undefined(L);
            if (nregs > 1) inc = (ia & 2u) ? 2u : 1u;
            align = !(ia & 1u) ? 1u : nregs == 1 ? 2u : nregs == 2 ? 4u : 8u;
        } else {
            lane = ia >> 3;
            if (nregs == 1 && ((ia & 4u) || ((ia & 3u) != 0 && (ia & 3u) != 3))) return a32_undefined(L);
            if ((nregs == 2 && (ia & 2u)) || (nregs == 3 && (ia & 3u)) || (nregs == 4 && (ia & 3u) == 3))
                return a32_undefined(L);
            if (nregs > 1) inc = (ia & 4u) ? 2u : 1u;
            align = nregs == 1 ? ((ia & 3u) ? 4u : 1u)
                    : nregs == 2 ? ((ia & 1u) ? 8u : 1u)
                    : nregs == 4 && (ia & 3u) ? 4u << (ia & 3u) : 1u;
        }
        bytes = nregs * eb;
        for (unsigned i = 0; i < nregs; ++i) regs.slot[i] = a32_slot_d((d + i * inc) & 31u);
        last = d + (nregs - 1u) * inc;
        kind = LANE;
    }
    if (last > 31) return a32_undefined(L);
    a32_skip_unless(L);
    IrValue base = a32_rd(L, rn);
    IrValue a64 = ir_conv(B, IR_ZEXT, IR_I64, base);
    if (align > 1) a32_check_aligned(L, a64, align - 1u);
    unsigned fl = a32_mem_flags(rn);
    if (kind == MULTIPLE) aarch64_lift_struct_multiple(B, load, opcode, size, a64, fl, &regs);
    else if (kind == REPLICATE) aarch64_lift_struct_replicate(B, nregs, size, a64, fl, &regs);
    else aarch64_lift_struct_lane(B, load, nregs, eb, lane, a64, fl, &regs);
    if (rm != 15) a32_wr_reg(L, rn, ir_bin(B, IR_ADD, base, rm == 13 ? a32_c32(L, bytes) : a32_rd(L, rm)));
    return A32_NEXT;
}

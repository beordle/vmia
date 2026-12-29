// AArch64 SSA IR front end (lift.h): lifts AArch64 32-bit instructions into arch/ir/ir.h blocks
// over AArch64CpuState (cpu_state.h). Supports superblocks, stack-access hints (IR_MEM_STACK),
// exact NZCV flags, atomics/exclusives, scalar FP, and core AdvSIMD/NEON.

#include "lift.h"
#include "advsimd.h"
#include "amx.h"
#include "cpu_state.h"

#include <assert.h>
#include <string.h>

static inline int64_t sext(uint64_t v, unsigned bits) {
    uint64_t m = UINT64_C(1) << (bits - 1u);
    return (int64_t)((v ^ m) - m);
}

static inline IrType gpr_ty(unsigned sf) { return sf ? IR_I64 : IR_I32; }

// Reads Xr (sf=1) or Wr (sf=0). When sp_ok!=0, r==31 reads SP; else r==31 reads 0 (XZR/WZR).
static IrValue get_reg(IrBlock *b, unsigned r, unsigned sf, int sp_ok) {
    IrType ty = gpr_ty(sf);
    if (r == 31) {
        if (!sp_ok) return ir_const(b, ty, 0);
        IrValue sp = ir_get(b, IR_I64, AARCH64_SLOT_SP);
        return sf ? sp : ir_conv(b, IR_TRUNC, IR_I32, sp);
    }
    IrValue v = ir_get(b, IR_I64, AARCH64_SLOT_X(r));
    return sf ? v : ir_conv(b, IR_TRUNC, IR_I32, v);
}

// Writes Xr (sf=1) or Wr (sf=0, zero-extended to 64 bits). When sp_ok!=0, r==31 writes SP.
static void put_reg(IrBlock *b, unsigned r, unsigned sf, int sp_ok, IrValue v) {
    if (r == 31) {
        if (!sp_ok) return;
        IrValue v64 = sf ? v : ir_conv(b, IR_ZEXT, IR_I64, v);
        ir_put(b, AARCH64_SLOT_SP, v64);
        return;
    }
    IrValue v64 = sf ? v : ir_conv(b, IR_ZEXT, IR_I64, v);
    ir_put(b, AARCH64_SLOT_X(r), v64);
}

static inline unsigned mem_flags(unsigned rn) { return rn == 31 ? IR_MEM_STACK : 0u; }

// Decodes ARMv8 logical bitmask immediate (N:imms:immr). Returns 1 if valid, 0 if reserved.
static int decode_bitmasks(unsigned sf, unsigned n, unsigned imms, unsigned immr, int immediate,
                           uint64_t *wmask_out, uint64_t *tmask_out) {
    unsigned len = 0;
    unsigned combined = (n << 6) | (~imms & 0x3fu);
    for (int i = 6; i >= 0; --i) {
        if ((combined >> (unsigned)i) & 1u) {
            len = (unsigned)i;
            break;
        }
    }
    if (len < 1) return 0;
    if (!sf && len >= 6) return 0;
    unsigned levels = (1u << len) - 1u;
    unsigned s = imms & levels;
    unsigned r = immr & levels;
    if (immediate && s == levels) return 0;
    unsigned esize = 1u << len;
    uint64_t welem = (s + 1u == 64u) ? ~UINT64_C(0) : ((UINT64_C(1) << (s + 1u)) - 1u);
    uint64_t wrot = welem;
    if (r) {
        uint64_t emask = (esize == 64u) ? ~UINT64_C(0) : ((UINT64_C(1) << esize) - 1u);
        wrot = ((welem >> r) | (welem << (esize - r))) & emask;
    }
    uint64_t wmask = 0;
    unsigned width = sf ? 64u : 32u;
    for (unsigned pos = 0; pos < width; pos += esize) wmask |= wrot << pos;
    if (wmask_out) *wmask_out = wmask;
    if (tmask_out) {
        unsigned diff = (s - r) & levels;
        unsigned tlen = diff + 1u;
        uint64_t telem = (tlen == 64u) ? ~UINT64_C(0) : ((UINT64_C(1) << tlen) - 1u);
        uint64_t tmask = 0;
        for (unsigned pos = 0; pos < width; pos += esize) tmask |= telem << pos;
        *tmask_out = tmask;
    }
    return 1;
}

typedef enum { FH_NONE = 0, FH_SUB, FH_NZ } FlagHintKind;
typedef struct {
    FlagHintKind kind;
    IrValue lhs, rhs, res;
    unsigned sf;
} FlagHint;

// Evaluates any of the 16 AArch64 condition codes into an i32 (0 or 1).
static IrValue eval_cond(IrBlock *b, unsigned cond, const FlagHint *fh) {
    if (fh && fh->kind == FH_SUB) {
        switch (cond) {
        case 0x0: return ir_cmp(b, IR_EQ, fh->lhs, fh->rhs);  // EQ
        case 0x1: return ir_cmp(b, IR_NE, fh->lhs, fh->rhs);  // NE
        case 0x2: return ir_cmp(b, IR_LEU, fh->rhs, fh->lhs); // CS/HS: lhs >=u rhs
        case 0x3: return ir_cmp(b, IR_LTU, fh->lhs, fh->rhs); // CC/LO: lhs <u rhs
        case 0x8: return ir_cmp(b, IR_LTU, fh->rhs, fh->lhs); // HI: lhs >u rhs
        case 0x9: return ir_cmp(b, IR_LEU, fh->lhs, fh->rhs); // LS: lhs <=u rhs
        case 0xa: return ir_cmp(b, IR_LES, fh->rhs, fh->lhs); // GE: lhs >=s rhs
        case 0xb: return ir_cmp(b, IR_LTS, fh->lhs, fh->rhs); // LT: lhs <s rhs
        case 0xc: return ir_cmp(b, IR_LTS, fh->rhs, fh->lhs); // GT: lhs >s rhs
        case 0xd: return ir_cmp(b, IR_LES, fh->lhs, fh->rhs); // LE: lhs <=s rhs
        case 0xe:
        case 0xf: return ir_const(b, IR_I32, 1);
        default: break; // MI/PL/VS/VC fall through to NZCV slots
        }
    } else if (fh && fh->kind == FH_NZ) {
        IrValue zero = ir_const(b, gpr_ty(fh->sf), 0);
        switch (cond) {
        case 0x0: return ir_cmp(b, IR_EQ, fh->res, zero);  // EQ
        case 0x1: return ir_cmp(b, IR_NE, fh->res, zero);  // NE
        case 0x4: return ir_cmp(b, IR_LTS, fh->res, zero); // MI
        case 0x5: return ir_cmp(b, IR_LES, zero, fh->res); // PL
        case 0xe:
        case 0xf: return ir_const(b, IR_I32, 1);
        default: break;
        }
    }
    unsigned base = cond & 0xeu;
    IrValue res;
    switch (base) {
    case 0x0: res = ir_get(b, IR_I32, AARCH64_SLOT_Z); break; // EQ / NE
    case 0x2: res = ir_get(b, IR_I32, AARCH64_SLOT_C); break; // CS / CC
    case 0x4: res = ir_get(b, IR_I32, AARCH64_SLOT_N); break; // MI / PL
    case 0x6: res = ir_get(b, IR_I32, AARCH64_SLOT_V); break; // VS / VC
    case 0x8: { // HI: C==1 && Z==0
        IrValue c = ir_get(b, IR_I32, AARCH64_SLOT_C);
        IrValue nz = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_Z), ir_const(b, IR_I32, 0));
        res = ir_bin(b, IR_AND, c, nz);
        break;
    }
    case 0xa: // GE: N == V
        res = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_N), ir_get(b, IR_I32, AARCH64_SLOT_V));
        break;
    case 0xc: { // GT: Z==0 && N==V
        IrValue nz = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_Z), ir_const(b, IR_I32, 0));
        IrValue nv = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_N), ir_get(b, IR_I32, AARCH64_SLOT_V));
        res = ir_bin(b, IR_AND, nz, nv);
        break;
    }
    default: // AL / NV
        return ir_const(b, IR_I32, 1);
    }
    if (cond & 1u) res = ir_bin(b, IR_XOR, res, ir_const(b, IR_I32, 1));
    return res;
}

static void set_nz_flags(IrBlock *b, unsigned sf, IrValue res, FlagHint *fh) {
    IrType ty = gpr_ty(sf);
    IrValue zero = ir_const(b, ty, 0);
    IrValue n = ir_cmp(b, IR_LTS, res, zero);
    IrValue z = ir_cmp(b, IR_EQ, res, zero);
    ir_put(b, AARCH64_SLOT_N, n);
    ir_put(b, AARCH64_SLOT_Z, z);
    ir_put(b, AARCH64_SLOT_C, ir_const(b, IR_I32, 0));
    ir_put(b, AARCH64_SLOT_V, ir_const(b, IR_I32, 0));
    if (fh) *fh = (FlagHint){FH_NZ, res, IR_NONE, res, sf};
}

IrValue aarch64_lift_addsub(IrBlock *b, int is_sub, IrValue lhs, IrValue rhs, AArch64Flags *f) {
    IrValue zero = ir_const(b, ir_value_type(b, lhs), 0);
    IrValue res = ir_bin(b, is_sub ? IR_SUB : IR_ADD, lhs, rhs);
    if (f) {
        f->n = ir_cmp(b, IR_LTS, res, zero);
        f->z = ir_cmp(b, IR_EQ, res, zero);
        // C: no borrow (lhs >= rhs unsigned) of a difference, the carry out of a sum.
        f->c = is_sub ? ir_cmp(b, IR_LEU, rhs, lhs) : ir_cmp(b, IR_LTU, res, lhs);
        f->v = ir_cmp(b, is_sub ? IR_SUBV : IR_ADDV, lhs, rhs);
    }
    return res;
}

// Emits ADD/ADDS or SUB/SUBS (with optional carry_in for ADC/SBC) and updates NZCV when set_flags!=0.
static IrValue emit_addsub(IrBlock *b, unsigned sf, int is_sub, int set_flags, IrValue lhs, IrValue rhs,
                           IrValue carry_in, FlagHint *fh) {
    IrType ty = gpr_ty(sf);
    AArch64Flags f;
    IrValue res;
    if (carry_in == IR_NONE) {
        res = aarch64_lift_addsub(b, is_sub, lhs, rhs, set_flags ? &f : NULL);
    } else {
        IrValue zero = ir_const(b, ty, 0);
        IrValue op2 = is_sub ? ir_un(b, IR_NOT, rhs) : rhs;
        IrValue c_in = sf ? ir_conv(b, IR_ZEXT, IR_I64, carry_in) : carry_in;
        IrValue sum1 = ir_bin(b, IR_ADD, lhs, op2);
        res = ir_bin(b, IR_ADD, sum1, c_in);
        if (set_flags) {
            f.n = ir_cmp(b, IR_LTS, res, zero);
            f.z = ir_cmp(b, IR_EQ, res, zero);
            // ADC/SBC: carry out = (sum1 < lhs) || (res < sum1)
            f.c = ir_bin(b, IR_OR, ir_cmp(b, IR_LTU, sum1, lhs), ir_cmp(b, IR_LTU, res, sum1));
            // Signed overflow of lhs + op2 + carry: ((lhs ^ res) & (op2 ^ res)) < 0.
            IrValue ov = ir_bin(b, IR_AND, ir_bin(b, IR_XOR, lhs, res), ir_bin(b, IR_XOR, op2, res));
            f.v = ir_cmp(b, IR_LTS, ov, zero);
        }
    }
    if (set_flags) {
        ir_put(b, AARCH64_SLOT_N, f.n);
        ir_put(b, AARCH64_SLOT_Z, f.z);
        ir_put(b, AARCH64_SLOT_C, f.c);
        ir_put(b, AARCH64_SLOT_V, f.v);
        if (fh) {
            if (carry_in == IR_NONE && is_sub) *fh = (FlagHint){FH_SUB, lhs, rhs, res, sf};
            else fh->kind = FH_NONE;
        }
    }
    return res;
}

static IrValue shift_val(IrBlock *b, unsigned sf, unsigned shift_type, IrValue v, unsigned amount) {
    if (!amount) return v;
    IrType ty = gpr_ty(sf);
    IrValue sh = ir_const(b, ty, amount);
    switch (shift_type) {
    case 0: return ir_bin(b, IR_SHL, v, sh);
    case 1: return ir_bin(b, IR_SHR, v, sh);
    case 2: return ir_bin(b, IR_SAR, v, sh);
    default: return ir_bin(b, IR_ROR, v, sh);
    }
}

static IrValue extend_reg(IrBlock *b, unsigned sf, unsigned option, unsigned shift, IrValue rm64) {
    IrValue v;
    switch (option) {
    case 0: v = ir_conv(b, IR_ZEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I8, rm64)); break;  // UXTB
    case 1: v = ir_conv(b, IR_ZEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I16, rm64)); break; // UXTH
    case 2: v = ir_conv(b, IR_ZEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I32, rm64)); break; // UXTW
    case 3: v = rm64; break;                                                            // UXTX
    case 4: v = ir_conv(b, IR_SEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I8, rm64)); break;  // SXTB
    case 5: v = ir_conv(b, IR_SEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I16, rm64)); break; // SXTH
    case 6: v = ir_conv(b, IR_SEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I32, rm64)); break; // SXTW
    default: v = rm64; break;                                                           // SXTX
    }
    if (!sf) v = ir_conv(b, IR_TRUNC, IR_I32, v);
    if (shift) v = ir_bin(b, IR_SHL, v, ir_const(b, gpr_ty(sf), shift));
    return v;
}

// Writes a 1/2/4/8/16-byte scalar/vector value into Vd (zeroing upper bytes of the 128-bit register).
static void put_vreg_scalar(IrBlock *b, unsigned rd, unsigned bytes, IrValue v) {
    uint32_t off = AARCH64_SLOT_VREG(rd);
    if (bytes == 16) {
        ir_put(b, off, v);
        return;
    }
    IrValue lo = (bytes == 8) ? v : ir_conv(b, IR_ZEXT, IR_I64, v);
    ir_put(b, off, lo);
    ir_put(b, off + 8u, ir_const(b, IR_I64, 0));
}

// A v128 constant: lo in bytes 0..7, hi in 8..15.
static IrValue v128_const(IrBlock *b, uint64_t lo, uint64_t hi) {
    return ir_vec(b, IR_VUNPCKL, 3, ir_conv(b, IR_ZEXT, IR_V128, ir_const(b, IR_I64, lo)),
                  ir_conv(b, IR_ZEXT, IR_V128, ir_const(b, IR_I64, hi)));
}

// Writes a vector result to Vd: all 16 bytes when q, else its low 8 and zeros above.
static void put_vreg_q(IrBlock *b, unsigned rd, unsigned q, IrValue v) {
    if (q) {
        ir_put(b, AARCH64_SLOT_VREG(rd), v);
    } else {
        ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, v));
        ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
    }
}

// Byte i of the result is byte at[i] of x (from[i] == 0) or of y (from[i] == 1); from[i] < 0 is 0.
// One swizzle per source used (IR_VSWIZZLE gives 0 for an index of 16 or more).
static IrValue permute_bytes(IrBlock *b, IrValue x, IrValue y, const int8_t from[16], const uint8_t at[16]) {
    IrValue res = IR_NONE;
    for (int src = 0; src < 2; ++src) {
        uint64_t half[2] = {0, 0};
        int used = 0;
        for (unsigned i = 0; i < 16; ++i) {
            uint64_t index = from[i] == src ? at[i] : 0x80u;
            used |= from[i] == src;
            half[i / 8] |= index << (8 * (i % 8));
        }
        if (!used) continue;
        IrValue part = ir_vec(b, IR_VSWIZZLE, 0, src ? y : x, v128_const(b, half[0], half[1]));
        res = res == IR_NONE ? part : ir_bin(b, IR_OR, res, part);
    }
    return res == IR_NONE ? ir_conv(b, IR_ZEXT, IR_V128, ir_const(b, IR_I64, 0)) : res;
}

// A v128 of value v in every lane of 1 << log2 bytes.
static IrValue lane_const(IrBlock *b, unsigned log2, uint64_t v) {
    unsigned bits = 8u << log2;
    if (bits < 64u) v &= (UINT64_C(1) << bits) - 1u;
    for (unsigned w = bits; w < 64u; w *= 2u) v |= v << w;
    return v128_const(b, v, v);
}

static IrValue v128_zero(IrBlock *b) { return ir_conv(b, IR_ZEXT, IR_V128, ir_const(b, IR_I64, 0)); }

// The low (high) 8 bytes of v as lanes of twice 1 << log2 bytes, sign- or zero-extended.
static IrValue widen_half(IrBlock *b, IrValue v, unsigned log2, int is_signed, int high) {
    IrValue ext = is_signed ? ir_vec(b, IR_VCMPGT, log2, v128_zero(b), v) : v128_zero(b); // each next to its sign
    return ir_vec(b, high ? IR_VUNPCKH : IR_VUNPCKL, log2, v, ext);
}

// Each lane of twice 1 << log2 bytes of v cut to its low (high) half, in the low 8 bytes.
static IrValue narrow_lanes(IrBlock *b, IrValue v, unsigned log2, int high) {
    unsigned esize = 1u << log2;
    int8_t from[16];
    uint8_t at[16];
    for (unsigned i = 0; i < 16; ++i) {
        from[i] = i < 8 ? 0 : -1;
        at[i] = (uint8_t)((i / esize) * 2u * esize + (high ? esize : 0u) + i % esize);
    }
    return permute_bytes(b, v, IR_NONE, from, at);
}

// Writes a narrowed result (its low 8 bytes) to Vd: the low half, the high one zeroed (q 0), or the high
// half alone (q 1: XTN2, SHRN2, ADDHN2 ..).
static void put_vreg_narrow(IrBlock *b, unsigned rd, unsigned q, IrValue narrow) {
    if (q) ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_conv(b, IR_TRUNC, IR_I64, narrow));
    else put_vreg_q(b, rd, 0, narrow);
}

// FPSR.QC |= sat (an i32 of 0 or 1).
static void or_qc(IrBlock *b, IrValue sat) {
    IrValue qc = ir_bin(b, IR_SHL, sat, ir_const(b, IR_I32, 27));
    ir_put(b, AARCH64_SLOT_FPSR, ir_bin(b, IR_OR, ir_get(b, IR_I32, AARCH64_SLOT_FPSR), qc));
}

// Lanes of twice 1 << log2 bytes (log2 0 or 1) narrowed with saturation, in the low 8 bytes; FPSR.QC set
// when one saturates. kind 1: signed to signed (SQXTN), 2: unsigned to unsigned (UQXTN), 3: signed to
// unsigned (SQXTUN). A lane saturates when it is not its own narrowed value widened back: signed, when
// shifting it up and back (arithmetically) changes it; to unsigned, when it has a bit above the narrow width.
static IrValue narrow_sat(IrBlock *b, IrValue wide, unsigned log2, unsigned kind) {
    unsigned wl = log2 + 1u, bits = 8u << log2;
    IrValue n = ir_const(b, IR_I64, bits);
    IrValue fits = kind == 1u ? ir_vec(b, IR_VSARI, wl, ir_vec(b, IR_VSHLI, wl, wide, n), n) : v128_zero(b);
    IrValue against = kind == 1u ? wide : ir_vec(b, IR_VSHRI, wl, wide, n);
    or_qc(b, ir_cmp(b, IR_NE, fits, against));
    if (kind == 2u) wide = ir_vec(b, IR_VMINU, wl, wide, lane_const(b, wl, (UINT64_C(1) << bits) - 1u));
    return ir_vec(b, kind == 1u ? IR_VPACKSS : IR_VPACKUS, wl, wide, wide);
}

// Lanes of 1 << log2 bytes of v shifted right by s (1 .. their width), arithmetically or not, and rounded
// when `round`: (v + 2^(s-1)) >> s without overflowing the lane is (v >> s) + bit s-1 of v.
static IrValue shift_right(IrBlock *b, IrValue v, unsigned log2, unsigned s, int is_signed, int round) {
    IrValue r = ir_vec(b, is_signed ? IR_VSARI : IR_VSHRI, log2, v, ir_const(b, IR_I64, s));
    if (!round) return r;
    IrValue bit = ir_bin(b, IR_AND, ir_vec(b, IR_VSHRI, log2, v, ir_const(b, IR_I64, s - 1u)), lane_const(b, log2, 1));
    return ir_vec(b, IR_VADD, log2, r, bit);
}

// Probe an FP/SIMD helper at lift time (its opcode dispatch depends solely on `insn`).
// Supported encodings emit a plain VOID IR_CALL; unsupported encodings terminate the block
// cleanly with IR_TERM_TRAP(IR_TRAP_UNIMPLEMENTED, pc, insn), satisfying ir_check's
// "no exit point after a state-writing op" invariant with zero runtime branch overhead.
int aarch64_lift_helper(IrBlock *b, uint64_t pc, uint32_t insn, const IrHelper *helper, uint64_t arg) {
    AArch64CpuState probe;
    memset(&probe, 0, sizeof probe);
    memset(probe.vreg, 0x3f, sizeof probe.vreg);
    if (helper->fn(&probe, insn, arg, 0) != 0) {
        ir_term_trap(b, IR_TRAP_UNIMPLEMENTED, pc, insn);
        return 1;
    }
    // Constant arguments throughout, so that a back end can lower the call itself (IrGuest.simd_call).
    ir_call(b, helper, IR_VOID, ir_const(b, IR_I64, insn), ir_const(b, IR_I64, arg), ir_const(b, IR_I64, 0));
    return 0;
}

static int emit_checked_helper(IrBlock *b, uint64_t pc, unsigned helper_id, uint32_t insn, unsigned features) {
    return aarch64_lift_helper(b, pc, insn, aarch64_ir_helpers[helper_id], features);
}

// A matrix coprocessor instruction (amx.h). Its memory is loaded into the scratch, or stored from it,
// around the helper, so that a fault is the instruction's before anything has changed. The second of
// two registers is an access of its own: it loads the first again when there is only one, and a store
// of two is two instructions at this pc, the upper half first, which a fault runs again from the
// start.
static void lift_amx(IrBlock *b, uint64_t pc, uint32_t insn) {
    unsigned rt = insn & 31u;
    int pair, access = aarch64_amx_memory(insn, &pair);
    IrValue word = ir_const(b, IR_I64, insn), none = ir_const(b, IR_I64, 0);
    for (int part = access == 2 && pair ? 1 : 0; part >= 0; --part) {
        IrValue addr = IR_NONE, two = IR_NONE;
        if (access) {
            IrValue operand = get_reg(b, rt, 1, 0);
            addr = ir_bin(b, IR_AND, operand, ir_const(b, IR_I64, AARCH64_AMX_ADDRESS));
            if (pair)
                two = ir_cmp(b, IR_NE, ir_bin(b, IR_AND, operand, ir_const(b, IR_I64, UINT64_C(1) << AARCH64_AMX_PAIR_BIT)),
                             ir_const(b, IR_I64, 0));
        }
        IrValue upper = pair ? ir_bin(b, IR_ADD, addr, ir_const(b, IR_I64, 64)) : IR_NONE;
        if (access == 2) {
            ir_call(b, aarch64_ir_helpers[AARCH64_HELPER_AMX_STORE], IR_VOID, word, none, none);
            ir_store_state(b, part ? upper : addr, AARCH64_SLOT_SCRATCH + 64u * (unsigned)part, 64, part ? two : IR_NONE, 0);
            if (part) {
                ir_begin_insn(b, pc);
                word = ir_const(b, IR_I64, insn), none = ir_const(b, IR_I64, 0);
            }
            continue;
        }
        if (access) ir_load_state(b, addr, AARCH64_SLOT_SCRATCH, 64, 0);
        if (pair) ir_load_state(b, ir_select(b, two, upper, addr), AARCH64_SLOT_SCRATCH + 64u, 64, 0);
        ir_call(b, aarch64_ir_helpers[AARCH64_HELPER_AMX], IR_VOID, word, none, none);
    }
}

// ---- Lift one instruction -------------------------------------------------------------------------
// Returns: 0 = fall through to pc+4; 1 = block terminated (branch/syscall/trap); 2 = superblock jump (next_pc updated).
// Fast-path AdvSIMD/NEON lifter: emits native IR_V128 (Wasm SIMD128) and lane IR for hot vector ops,
// eliminating C helper calls. Returns 1 if lifted, 0 to fall back to AARCH64_HELPER_SIMD_OP.
static int lift_simd_fast(IrBlock *b, uint32_t insn) {
    unsigned q = (insn >> 30) & 1u;
    unsigned size = (insn >> 22) & 3u;
    unsigned rm = (insn >> 16) & 31u;
    unsigned rn = (insn >> 5) & 31u;
    unsigned rd = insn & 31u;

    // 1. Modified immediate: MOVI / MVNI / ORR imm / BIC imm (immh == 0, bits [22:19] == 0; o2 = 0)
    if ((insn & 0x9ff80c00u) == 0x0f000400u) {
        unsigned op = (insn >> 29) & 1u;
        unsigned cmode = (insn >> 12) & 0xfu;
        uint64_t abc = (insn >> 16) & 7u;
        uint64_t defgh = (insn >> 5) & 0x1fu;
        uint64_t imm8 = (abc << 5) | defgh;
        if (cmode == 15) { // FMOV (vector, immediate): single, or double with q
            if (op && !q) return 0;
            const uint64_t sign = imm8 >> 7, b6 = (imm8 >> 6) & 1u, low = imm8 & 0x3fu;
            const uint64_t pat = op ? (sign << 63) | ((b6 ^ 1u) << 62) | ((b6 ? UINT64_C(0xff) : 0) << 54) | (low << 48)
                                    : ((sign << 31) | ((b6 ^ 1u) << 30) | ((b6 ? 0x1fu : 0u) << 25) | (low << 19)) *
                                          UINT64_C(0x100000001);
            IrValue c = ir_const(b, IR_I64, pat);
            ir_put(b, AARCH64_SLOT_VREG(rd), c);
            ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, q ? c : ir_const(b, IR_I64, 0));
            return 1;
        }
        if ((cmode & 0x9u) == 0x1u || (cmode & 0xdu) == 0x9u) {
            // ORR / BIC immediate
            uint64_t pat;
            if ((cmode & 0x9u) == 0x1u) {
                uint32_t v32 = (uint32_t)(imm8 << (((cmode >> 1) & 3u) * 8u));
                pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
            } else {
                uint16_t v16 = (uint16_t)(imm8 << (((cmode >> 1) & 1u) * 8u));
                pat = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
            }
            IrValue c = ir_const(b, IR_I64, op ? ~pat : pat);
            IrOpcode iop = op ? IR_AND : IR_OR;
            IrValue lo = ir_bin(b, iop, ir_get(b, IR_I64, AARCH64_SLOT_VREG(rd)), c);
            IrValue hi = q ? ir_bin(b, iop, ir_get(b, IR_I64, AARCH64_SLOT_VREG(rd) + 8u), c) : ir_const(b, IR_I64, 0);
            ir_put(b, AARCH64_SLOT_VREG(rd), lo);
            ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, hi);
            return 1;
        }
        uint64_t pat = 0;
        if (cmode == 14 && op == 0) {
            pat = imm8 * UINT64_C(0x0101010101010101);
        } else if (cmode == 14 && op == 1) {
            for (unsigned i = 0; i < 8; ++i)
                if ((imm8 >> i) & 1u) pat |= UINT64_C(0xff) << (i * 8u);
        } else if ((cmode & 0x9u) == 0x0u) {
            uint32_t v32 = (uint32_t)(imm8 << (((cmode >> 1) & 3u) * 8u));
            if (op) v32 = ~v32;
            pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
        } else if ((cmode & 0xdu) == 0x8u) {
            uint16_t v16 = (uint16_t)(imm8 << (((cmode >> 1) & 1u) * 8u));
            if (op) v16 = (uint16_t)~v16;
            pat = (uint64_t)v16 | ((uint64_t)v16 << 16) | ((uint64_t)v16 << 32) | ((uint64_t)v16 << 48);
        } else if ((cmode & 0xeu) == 0xcu) {
            unsigned shift = ((cmode & 1u) + 1u) * 8u;
            uint32_t v32 = (uint32_t)((imm8 << shift) | ((1u << shift) - 1u));
            if (op) v32 = ~v32;
            pat = (uint64_t)v32 | ((uint64_t)v32 << 32);
        } else {
            return 0;
        }
        IrValue c = ir_const(b, IR_I64, pat);
        ir_put(b, AARCH64_SLOT_VREG(rd), c);
        ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, q ? c : ir_const(b, IR_I64, 0));
        return 1;
    }

    // 1b. TBL / TBX with one to four table registers (Vn, Vn+1, .. modulo 32): byte i is byte idx of the
    //     table, or 0 (TBL) / Vd's byte (TBX) when idx is past its end. Register r is swizzled by idx - 16r,
    //     which is 16 or more (so 0) for every byte that is not in register r.
    if ((insn & 0xbfe08c00u) == 0x0e000000u) {
        unsigned nregs = ((insn >> 13) & 3u) + 1u;
        unsigned tbx = (insn >> 12) & 1u;
        IrValue idx = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
        IrValue res = IR_NONE;
        for (unsigned r = 0; r < nregs; ++r) {
            IrValue table = ir_get(b, IR_V128, AARCH64_SLOT_VREG((rn + r) & 31u));
            IrValue at = r ? ir_vec(b, IR_VSUB, 0, idx, ir_vec(b, IR_VSPLAT, 0, ir_const(b, IR_I32, 16u * r), IR_NONE))
                           : idx;
            IrValue part = ir_vec(b, IR_VSWIZZLE, 0, table, at);
            res = r ? ir_bin(b, IR_OR, res, part) : part;
        }
        if (tbx) { // keep Vd's byte where idx >= 16 * nregs: max(idx, limit) == idx
            IrValue limit = ir_vec(b, IR_VSPLAT, 0, ir_const(b, IR_I32, 16u * nregs), IR_NONE);
            IrValue past = ir_vec(b, IR_VCMPEQ, 0, ir_vec(b, IR_VMAXU, 0, idx, limit), idx);
            res = ir_bin(b, IR_OR, res, ir_bin(b, IR_AND, past, ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd))));
        }
        put_vreg_q(b, rd, q, res);
        return 1;
    }

    // 1d. Permute: UZP1/2, TRN1/2, ZIP1/2 (Arm ARM "UZP1", "TRN1", "ZIP1"): byte maps of Vn and Vm.
    if ((insn & 0xbf208c00u) == 0x0e000800u && (size < 3 || q)) {
        unsigned opcode = (insn >> 12) & 7u;
        if (opcode != 0 && opcode != 4) {
            unsigned part = opcode >> 2, kind = opcode & 3u; // kind 1 UZP, 2 TRN, 3 ZIP
            unsigned esize = 1u << size, elements = (q ? 16u : 8u) / esize;
            assert(esize == 1 || esize == 2 || esize == 4 || esize == 8); // so the loop below fills all 16
            int8_t from[16];
            uint8_t at[16];
            for (unsigned e = 0; e < 16u / esize; ++e) {
                int src = -1;
                unsigned elem = 0;
                if (e < elements) {
                    if (kind == 1) { // UZP: element 2e + part of Vm:Vn
                        unsigned c = 2u * e + part;
                        src = c >= elements;
                        elem = c % elements;
                    } else if (kind == 2) { // TRN
                        src = (int)(e & 1u);
                        elem = (e & ~1u) + part;
                    } else { // ZIP
                        src = (int)(e & 1u);
                        elem = part * elements / 2u + e / 2u;
                    }
                }
                for (unsigned k = 0; k < esize; ++k) {
                    from[e * esize + k] = (int8_t)src;
                    at[e * esize + k] = (uint8_t)(elem * esize + k);
                }
            }
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            put_vreg_q(b, rd, q, permute_bytes(b, vn, vm, from, at));
            return 1;
        }
    }

    // 1e. REV64 (U=0, opcode 0), REV32 (U=1, opcode 0), REV16 (U=0, opcode 1): the bytes of each element
    //     of size 1 << size reversed within containers of 8, 4 or 2 bytes.
    if ((insn & 0x9f3fec00u) == 0x0e200800u) {
        unsigned u = (insn >> 29) & 1u, opcode = (insn >> 12) & 1u;
        unsigned container = opcode ? 2u : u ? 4u : 8u, esize = 1u << size;
        if (!(opcode && u) && esize < container) {
            int8_t from[16];
            uint8_t at[16];
            for (unsigned i = 0; i < 16; ++i) {
                unsigned base = i & ~(container - 1u), within = i & (container - 1u);
                unsigned elem = within / esize, k = within % esize;
                from[i] = 0;
                at[i] = (uint8_t)(base + (container / esize - 1u - elem) * esize + k);
            }
            put_vreg_q(b, rd, q, permute_bytes(b, ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn)), IR_NONE, from, at));
            return 1;
        }
    }

    // 1f. XTN / XTN2 (two-register misc, U=0, opcode 10010): each element of 2 << size bytes truncated to
    //     1 << size; XTN writes the low half and zeros the high one, XTN2 writes the high half only.
    //     SQXTUN (U=1, 10010), SQXTN (U=0, 10100), UQXTN (U=1, 10100) saturate (and set FPSR.QC) to
    //     elements of 1 or 2 bytes; to 4 they stay with the helper.
    if ((insn & 0x9f3e0c00u) == 0x0e200800u && size < 3 &&
        (((insn >> 12) & 0x1fu) == 0x12u || ((insn >> 12) & 0x1fu) == 0x14u)) {
        unsigned u = (insn >> 29) & 1u, opcode = (insn >> 12) & 0x1fu;
        unsigned kind = opcode == 0x12u ? (u ? 3u : 0u) : (u ? 2u : 1u);
        if (!kind || size < 2) {
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            put_vreg_narrow(b, rd, q, kind ? narrow_sat(b, vn, size, kind) : narrow_lanes(b, vn, size, 0));
            return 1;
        }
    }

    // 1c. Shift by immediate: SSHR, USHR (op=0), SSRA, USRA (op=2), SRSHR, URSHR (op=4), SRSRA, URSRA (op=6):
    //     right shifts, rounded (op 4, 6) and added to Vd (op 2, 6); SHL (op=10,u=0); SLI (op=10,u=1) and
    //     SRI (op=8,u=1), which keep the bits of Vd the shift leaves empty.
    if ((insn & 0x9f800400u) == 0x0f000400u) {
        unsigned immh = (insn >> 19) & 0xfu;
        if (immh) {
            unsigned u = (insn >> 29) & 1u;
            unsigned immb = (insn >> 16) & 7u;
            unsigned opcode = (insn >> 11) & 0x1fu;
            unsigned log2 = (immh & 8u) ? 3u : (immh & 4u) ? 2u : (immh & 2u) ? 1u : 0u;
            int right = opcode == 0u || opcode == 2u || opcode == 4u || opcode == 6u;
            if ((log2 < 3u || q) && (right || opcode == 10u || (opcode == 8u && u))) {
                unsigned ebits = 8u << log2;
                unsigned imm = (immh << 3) | immb;
                unsigned shift = (opcode == 10u) ? (imm - ebits) : (2u * ebits - imm);
                uint64_t lane_mask = ebits == 64u ? ~UINT64_C(0) : (UINT64_C(1) << ebits) - 1u;
                IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
                IrValue res;
                if (right) {
                    res = shift_right(b, vn, log2, shift, !u, opcode == 4u || opcode == 6u);
                    if (opcode == 2u || opcode == 6u)
                        res = ir_vec(b, IR_VADD, log2, ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd)), res);
                } else {
                    res = ir_vec(b, opcode == 10u ? IR_VSHLI : IR_VSHRI, log2, vn, ir_const(b, IR_I64, shift));
                    if (u) { // SLI keeps Vd's low `shift` bits, SRI its high ones (all of them for a shift of ebits)
                        uint64_t keep = opcode == 10u ? (UINT64_C(1) << shift) - 1u
                                        : shift >= ebits ? lane_mask : ~(lane_mask >> shift) & lane_mask;
                        IrValue vd = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd));
                        res = ir_bin(b, IR_OR, res, ir_bin(b, IR_AND, vd, lane_const(b, log2, keep)));
                    }
                }
                if (q) {
                    ir_put(b, AARCH64_SLOT_VREG(rd), res);
                } else {
                    ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
                    ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
                }
                return 1;
            }
        }
    }

    // 1g. SHRN/RSHRN(2) (U=0, opcode 10000/10001) and SSHLL/USHLL(2) (opcode 10100): narrowing shift
    //     right of elements of 2 << log2 bytes, and widening shift left of elements of 1 << log2 bytes.
    if ((insn & 0x9f800400u) == 0x0f000400u && ((insn >> 19) & 0xfu) != 0 && ((insn >> 19) & 8u) == 0) {
        unsigned immh = (insn >> 19) & 0xfu, u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 11) & 0x1fu;
        unsigned log2 = (immh & 4u) ? 2u : (immh & 2u) ? 1u : 0u, ebits = 8u << log2;
        unsigned imm = (immh << 3) | ((insn >> 16) & 7u);
        IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
        // SHRN, RSHRN (U=0, 10000, 10001), SQSHRUN, SQRSHRUN (U=1, 10000, 10001), SQSHRN, SQRSHRN (U=0,
        // 10010, 10011), UQSHRN, UQRSHRN (U=1, 10010, 10011); the saturating ones to elements of 1 or 2 bytes.
        if (opcode >= 16u && opcode <= 19u) {
            unsigned kind = opcode < 18u ? (u ? 3u : 0u) : (u ? 2u : 1u);
            if (!kind || log2 < 2u) {
                unsigned shift = 2u * ebits - imm; // 1 .. ebits
                IrValue wide = shift_right(b, vn, log2 + 1u, shift, kind == 1u || kind == 3u, opcode & 1u);
                put_vreg_narrow(b, rd, q, kind ? narrow_sat(b, wide, log2, kind) : narrow_lanes(b, wide, log2, 0));
                return 1;
            }
        }
        if (opcode == 20u) {
            unsigned shift = imm - ebits; // 0 .. ebits - 1
            IrValue wide = widen_half(b, vn, log2, !u, q);
            if (shift) wide = ir_vec(b, IR_VSHLI, log2 + 1u, wide, ir_const(b, IR_I64, shift));
            ir_put(b, AARCH64_SLOT_VREG(rd), wide);
            return 1;
        }
    }

    // 2. Three-same: Bitwise (AND/BIC/ORR/EOR), ADD/SUB, MUL/MLA/MLS (32-bit lanes)
    if ((insn & 0x9f200400u) == 0x0e200400u) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 11) & 0x1fu;
        if (opcode == 3 && ((u == 0 && size <= 3) || (u == 1 && size <= 3))) {
            // Note: IR_ANDN(a, b) computes (~a) & b; ARM BIC(vn, vm) is vn & (~vm) = IR_ANDN(vm, vn).
            if (u == 1 && size >= 1) { // BSL (1): (vd&vn)|(~vd&vm), BIT (2): (vn&vm)|(~vm&vd), BIF (3): (vd&vm)|(~vm&vn)
                IrType ty = q ? IR_V128 : IR_I64;
                IrValue vd = ir_get(b, ty, AARCH64_SLOT_VREG(rd));
                IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
                IrValue vm = ir_get(b, ty, AARCH64_SLOT_VREG(rm));
                IrValue mask = (size == 1) ? vd : vm;
                IrValue on_1 = (size == 3) ? vd : vn;
                IrValue on_0 = (size == 1) ? vm : (size == 2 ? vd : vn);
                IrValue res = ir_bin(b, IR_OR, ir_bin(b, IR_AND, mask, on_1), ir_bin(b, IR_ANDN, mask, on_0));
                ir_put(b, AARCH64_SLOT_VREG(rd), res);
                if (!q) ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
                return 1;
            }
            if (u == 0 && size == 3) { // ORN: vn | ~vm
                IrType ty = q ? IR_V128 : IR_I64;
                IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
                IrValue vm = ir_get(b, ty, AARCH64_SLOT_VREG(rm));
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_bin(b, IR_OR, vn, ir_un(b, IR_NOT, vm)));
                if (!q) ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
                return 1;
            }
            IrOpcode iop = (u == 1) ? IR_XOR : (size == 0 ? IR_AND : size == 1 ? IR_ANDN : IR_OR);
            int swap = (iop == IR_ANDN);
            if (q) {
                IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
                IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_bin(b, iop, swap ? vm : vn, swap ? vn : vm));
            } else {
                IrValue vn = ir_get(b, IR_I64, AARCH64_SLOT_VREG(rn));
                IrValue vm = ir_get(b, IR_I64, AARCH64_SLOT_VREG(rm));
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_bin(b, iop, swap ? vm : vn, swap ? vn : vm));
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            }
            return 1;
        }
        if ((opcode == 1 || opcode == 5) && size <= 1) { // SQADD/UQADD (1), SQSUB/UQSUB (5)
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrOpcode iop = (opcode == 1) ? (u ? IR_VADDUS : IR_VADDS) : (u ? IR_VSUBUS : IR_VSUBS);
            IrValue res = ir_vec(b, iop, size, vn, vm);
            // FPSR.QC when a lane saturated: when the saturated sum differs from the wrapped one.
            IrValue wrap = ir_vec(b, opcode == 1 ? IR_VADD : IR_VSUB, size, vn, vm);
            IrValue sat = q ? ir_cmp(b, IR_NE, res, wrap)
                            : ir_cmp(b, IR_NE, ir_conv(b, IR_TRUNC, IR_I64, res), ir_conv(b, IR_TRUNC, IR_I64, wrap));
            or_qc(b, sat);
            if (q) {
                ir_put(b, AARCH64_SLOT_VREG(rd), res);
            } else {
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            }
            return 1;
        }
        if ((opcode == 6 || opcode == 7) && !u && (size < 3 || q)) { // CMGT (6, u=0), CMGE (7, u=0)
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue res = (opcode == 6) ? ir_vec(b, IR_VCMPGT, size, vn, vm)
                                        : ir_un(b, IR_NOT, ir_vec(b, IR_VCMPGT, size, vm, vn));
            put_vreg_q(b, rd, q, res);
            return 1;
        }
        if ((opcode == 6 || opcode == 7) && u && size <= 2) { // CMHI (6, u=1: a > b), CMHS (7, u=1: a >= b) unsigned
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue res = (opcode == 6)
                              ? ir_un(b, IR_NOT, ir_vec(b, IR_VCMPEQ, size, ir_vec(b, IR_VMINU, size, vn, vm), vn))
                              : ir_vec(b, IR_VCMPEQ, size, ir_vec(b, IR_VMAXU, size, vn, vm), vn);
            put_vreg_q(b, rd, q, res);
            return 1;
        }
        if ((opcode == 12 || opcode == 13) && size <= 2) { // SMAX/UMAX (12), SMIN/UMIN (13)
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrOpcode iop = (opcode == 12) ? (u ? IR_VMAXU : IR_VMAXS) : (u ? IR_VMINU : IR_VMINS);
            IrValue res = ir_vec(b, iop, size, vn, vm);
            if (q) {
                ir_put(b, AARCH64_SLOT_VREG(rd), res);
            } else {
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            }
            return 1;
        }
        if (opcode == 17 && u == 1 && (size < 3 || q)) { // CMEQ (register)
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue res = ir_vec(b, IR_VCMPEQ, size, vn, vm);
            if (q) {
                ir_put(b, AARCH64_SLOT_VREG(rd), res);
            } else {
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            }
            return 1;
        }
        if (opcode == 16 && (size < 3 || q)) { // ADD (u=0) / SUB (u=1)
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue res = ir_vec(b, u ? IR_VSUB : IR_VADD, size, vn, vm);
            if (q) {
                ir_put(b, AARCH64_SLOT_VREG(rd), res);
            } else {
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            }
            return 1;
        }
        if (((!u && opcode == 19) || opcode == 18) && (size == 1 || size == 2)) { // MUL / MLA / MLS (4H/8H/2S/4S)
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue res = ir_vec(b, IR_VMUL, size, vn, vm);
            if (opcode == 18) {
                IrValue vd = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd));
                res = ir_vec(b, u ? IR_VSUB : IR_VADD, size, vd, res);
            }
            if (q) {
                ir_put(b, AARCH64_SLOT_VREG(rd), res);
            } else {
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            }
            return 1;
        }
        // Pairwise integer SMAXP/UMAXP(20), SMINP/UMINP(21), ADDP(23, U=0)
        if (((opcode == 20 || opcode == 21) && size <= 2) || (opcode == 23 && !u && (size <= 2 || q))) {
            unsigned bytes = q ? 16u : 8u;
            unsigned esize = 1u << size;
            unsigned lanes = bytes / esize;
            unsigned half_lanes = lanes / 2u;
            int8_t fe[16], fo[16];
            uint8_t ae[16], ao[16];
            for (unsigned i = 0; i < 16u; ++i) { fe[i] = -1; fo[i] = -1; ae[i] = 0; ao[i] = 0; }
            for (unsigned k = 0; k < lanes; ++k) {
                int8_t src = k >= half_lanes ? 1 : 0;
                unsigned idx = (k % half_lanes) * 2u;
                for (unsigned j = 0; j < esize; ++j) {
                    fe[k * esize + j] = src;
                    ae[k * esize + j] = (uint8_t)(idx * esize + j);
                    fo[k * esize + j] = src;
                    ao[k * esize + j] = (uint8_t)((idx + 1u) * esize + j);
                }
            }
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue even = permute_bytes(b, vn, vm, fe, ae);
            IrValue odd = permute_bytes(b, vn, vm, fo, ao);
            IrOpcode vop = opcode == 23 ? IR_VADD : (opcode == 20 ? (u ? IR_VMAXU : IR_VMAXS) : (u ? IR_VMINU : IR_VMINS));
            put_vreg_q(b, rd, q, ir_vec(b, vop, size, even, odd));
            return 1;
        }
    }

    // 3. Three-different widening: S/U MULL(12), MLAL(8), MLSL(10) (+ *2) via native Wasm SIMD128 extmul;
    //    S/U ADDL(0), SUBL(2), ADDW(1), SUBW(3), ABAL(5), ABDL(7) (+ *2) on the widened half of each narrow
    //    operand; ADDHN(4), SUBHN(6) and the rounding RADDHN, RSUBHN (U=1) (+ *2): the high half of each
    //    wide sum or difference.
    if ((insn & 0x9f200c00u) == 0x0e200000u && size <= 2) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 12) & 0xfu;
        if (opcode == 4 || opcode == 6) {
            unsigned esize = 1u << size;
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue wide = ir_vec(b, opcode == 4 ? IR_VADD : IR_VSUB, size + 1u, vn, vm);
            if (u) wide = ir_vec(b, IR_VADD, size + 1u, wide, lane_const(b, size + 1u, UINT64_C(1) << (8u * esize - 1u)));
            put_vreg_narrow(b, rd, q, narrow_lanes(b, wide, size, 1));
            return 1;
        }
        if (opcode == 8 || opcode == 10 || opcode == 12) {
            unsigned aux = size | (u << 2) | (q << 3);
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue prod = ir_vec(b, IR_VEXTMUL, aux, vn, vm);
            if (opcode == 8 || opcode == 10) {
                IrValue vd = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd));
                prod = ir_vec(b, opcode == 8 ? IR_VADD : IR_VSUB, size + 1u, vd, prod);
            }
            ir_put(b, AARCH64_SLOT_VREG(rd), prod);
            return 1;
        }
        if (opcode <= 3) { // S/U ADDL, ADDW, SUBL, SUBW
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue a = (opcode & 1u) ? vn : widen_half(b, vn, size, !u, q);
            IrValue res = ir_vec(b, opcode < 2 ? IR_VADD : IR_VSUB, size + 1u, a, widen_half(b, vm, size, !u, q));
            ir_put(b, AARCH64_SLOT_VREG(rd), res);
            return 1;
        }
        if (opcode == 5 || opcode == 7) { // S/U ABAL, ABDL: |a - b| = max - min, exact in the narrow lane
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
            IrValue hi = ir_vec(b, u ? IR_VMAXU : IR_VMAXS, size, vn, vm);
            IrValue lo = ir_vec(b, u ? IR_VMINU : IR_VMINS, size, vn, vm);
            IrValue res = widen_half(b, ir_vec(b, IR_VSUB, size, hi, lo), size, 0, q);
            if (opcode == 5) res = ir_vec(b, IR_VADD, size + 1u, ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd)), res);
            ir_put(b, AARCH64_SLOT_VREG(rd), res);
            return 1;
        }
    }

    // 3b. Vector x indexed element integer MUL(8,U=0), MLA(0,U=1), MLS(4,U=1) and widening
    //     S/U MULL(10), MLAL(2), MLSL(6) (+ *2): broadcast Vm[idx] via VSWIZZLE (stays in XMM), then
    //     VMUL or VEXTMUL (+ VADD/VSUB).
    if ((insn & 0x9f000400u) == 0x0f000000u && (size == 1 || size == 2)) {
        unsigned u = (insn >> 29) & 1u;
        unsigned opcode = (insn >> 12) & 0xfu;
        int widening = opcode == 2 || opcode == 6 || opcode == 10;
        int plain = (opcode == 8 && !u) || ((opcode == 0 || opcode == 4) && u);
        if (widening || plain) {
            unsigned l = (insn >> 21) & 1u, mbit = (insn >> 20) & 1u, h = (insn >> 11) & 1u;
            unsigned rm4 = (insn >> 16) & 0xfu;
            unsigned mreg = size == 1 ? rm4 : ((mbit << 4) | rm4);
            unsigned idx = size == 1 ? ((h << 2) | (l << 1) | mbit) : ((h << 1) | l);
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(mreg));
            uint64_t pat;
            if (size == 1) {
                unsigned off = idx * 2u;
                pat = (uint64_t)(off | ((off + 1u) << 8)) * UINT64_C(0x0001000100010001);
            } else {
                unsigned off = idx * 4u;
                uint32_t w = off | ((off + 1u) << 8) | ((off + 2u) << 16) | ((off + 3u) << 24);
                pat = (uint64_t)w | ((uint64_t)w << 32);
            }
            IrValue splat = ir_vec(b, IR_VSWIZZLE, 0, vm, v128_const(b, pat, pat));
            if (widening) {
                unsigned aux = size | (u << 2) | (q << 3);
                IrValue prod = ir_vec(b, IR_VEXTMUL, aux, vn, splat);
                if (opcode == 2 || opcode == 6) {
                    IrValue vd = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd));
                    prod = ir_vec(b, opcode == 2 ? IR_VADD : IR_VSUB, size + 1u, vd, prod);
                }
                ir_put(b, AARCH64_SLOT_VREG(rd), prod);
            } else {
                IrValue prod = ir_vec(b, IR_VMUL, size, vn, splat);
                if (opcode == 0 || opcode == 4) {
                    IrValue vd = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rd));
                    prod = ir_vec(b, opcode == 0 ? IR_VADD : IR_VSUB, size, vd, prod);
                }
                put_vreg_q(b, rd, q, prod);
            }
            return 1;
        }
    }

    // 4. DUP Vd, Rn (general) -> native Wasm SIMD128 splat when q==1 (bit 29 must be 0; bit 29=1 is INS element)
    if ((insn & 0xbfe0fc00u) == 0x0e000c00u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        if (imm5 && (imm5 & 0xfu) != 0) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            if (tz <= 3 && (tz < 3 || q)) {
                IrValue val = get_reg(b, rn, tz == 3, 0);
                IrValue vec = ir_vec(b, IR_VSPLAT, tz, val, IR_NONE);
                if (q) {
                    ir_put(b, AARCH64_SLOT_VREG(rd), vec);
                } else {
                    ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, vec));
                    ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
                }
                return 1;
            }
        }
    }

    // 5. DUP Vd, Vn[idx] (element) -> native Wasm SIMD128 splat (bit 29 must be 0; bit 29=1 is INS element)
    if ((insn & 0xbfe0fc00u) == 0x0e000400u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        if (imm5 && (imm5 & 0xfu) != 0) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            unsigned idx = imm5 >> (tz + 1u);
            unsigned esize = 1u << tz;
            if (tz <= 3 && (tz < 3 || q) && idx * esize < 16u) {
                IrType ty = tz == 0 ? IR_I8 : tz == 1 ? IR_I16 : tz == 2 ? IR_I32 : IR_I64;
                IrValue val = ir_get(b, ty, AARCH64_SLOT_VREG(rn) + idx * esize);
                if (tz < 2) val = ir_conv(b, IR_ZEXT, IR_I32, val);
                IrValue vec = ir_vec(b, IR_VSPLAT, tz, val, IR_NONE);
                if (q) {
                    ir_put(b, AARCH64_SLOT_VREG(rd), vec);
                } else {
                    ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, vec));
                    ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
                }
                return 1;
            }
        }
    }

    // 6. EXT Vd, Vn, Vm, #imm4
    if ((insn & 0xbfe08400u) == 0x2e000000u) {
        unsigned imm4 = (insn >> 11) & 0xfu;
        if (q) {
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            if (imm4 == 0) {
                ir_put(b, AARCH64_SLOT_VREG(rd), vn);
            } else {
                IrValue vm = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rm));
                IrValue lo = ir_vec_imm(b, IR_VBSHR, vn, imm4);
                IrValue hi = ir_vec_imm(b, IR_VBSHL, vm, 16u - imm4);
                ir_put(b, AARCH64_SLOT_VREG(rd), ir_bin(b, IR_OR, lo, hi));
            }
            return 1;
        }
        if (imm4 < 8u) {
            IrValue vn = ir_get(b, IR_I64, AARCH64_SLOT_VREG(rn));
            IrValue res = vn;
            if (imm4 != 0) {
                IrValue vm = ir_get(b, IR_I64, AARCH64_SLOT_VREG(rm));
                res = ir_bin(b, IR_OR, ir_bin(b, IR_SHR, vn, ir_const(b, IR_I64, imm4 * 8u)),
                             ir_bin(b, IR_SHL, vm, ir_const(b, IR_I64, (8u - imm4) * 8u)));
            }
            ir_put(b, AARCH64_SLOT_VREG(rd), res);
            ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
            return 1;
        }
    }

    // 7. UMOV Rd, Vn[idx]
    if ((insn & 0xbfe0fc00u) == 0x0e003c00u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        if (imm5 && (imm5 & 0xfu) != 0) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            unsigned idx = imm5 >> (tz + 1u);
            unsigned esize = 1u << tz;
            if (tz <= 3 && (tz == 3) == (q != 0) && idx * esize < 16u) { // Q = 1 for X only
                IrType ty = tz == 0 ? IR_I8 : tz == 1 ? IR_I16 : tz == 2 ? IR_I32 : IR_I64;
                IrValue v = ir_get(b, ty, AARCH64_SLOT_VREG(rn) + idx * esize);
                if (tz < 2) v = ir_conv(b, IR_ZEXT, IR_I32, v);
                put_reg(b, rd, tz == 3, 0, v);
                return 1;
            }
        }
    }

    // 8. INS Vd[idx], Rn (general)
    if ((insn & 0xffe0fc00u) == 0x4e001c00u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        if (imm5 && (imm5 & 0xfu) != 0) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            unsigned idx = imm5 >> (tz + 1u);
            unsigned esize = 1u << tz;
            if (tz <= 3 && idx * esize < 16u) {
                IrValue v = get_reg(b, rn, tz == 3, 0);
                if (tz == 0) v = ir_conv(b, IR_TRUNC, IR_I8, v);
                else if (tz == 1) v = ir_conv(b, IR_TRUNC, IR_I16, v);
                ir_put(b, AARCH64_SLOT_VREG(rd) + idx * esize, v);
                return 1;
            }
        }
    }

    // 9. ADDV (across-lanes sum): 8B/16B/4H/8H/4S
    if ((insn & 0xbf3ffc00u) == 0x0e31b800u && size <= 2 && (size < 2 || q)) {
        unsigned esize = 1u << size;
        unsigned lanes = (q ? 16u : 8u) / esize;
        IrType ty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : IR_I32;
        IrValue acc = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
        for (unsigned i = 1; i < lanes; ++i)
            acc = ir_bin(b, IR_ADD, acc, ir_get(b, ty, AARCH64_SLOT_VREG(rn) + i * esize));
        IrValue lo = ir_conv(b, IR_ZEXT, IR_I64, acc);
        ir_put(b, AARCH64_SLOT_VREG(rd), lo);
        ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
        return 1;
    }

    // 9.1. SADDLV / UADDLV (across-lanes widening sum): 8B/16B/4H/8H/4S
    if ((insn & 0x9f3ffc00u) == 0x0e303800u && size <= 2 && (size < 2 || q)) {
        unsigned u = (insn >> 29) & 1u;
        unsigned esize = 1u << size;
        unsigned lanes = (q ? 16u : 8u) / esize;
        IrType ty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : IR_I32;
        IrType wty = size == 0 ? IR_I16 : size == 1 ? IR_I32 : IR_I64;
        IrOpcode ext = u ? IR_ZEXT : IR_SEXT;
        IrValue acc = ir_conv(b, ext, wty, ir_get(b, ty, AARCH64_SLOT_VREG(rn)));
        for (unsigned i = 1; i < lanes; ++i) {
            IrValue v = ir_conv(b, ext, wty, ir_get(b, ty, AARCH64_SLOT_VREG(rn) + i * esize));
            acc = ir_bin(b, IR_ADD, acc, v);
        }
        IrValue lo = wty == IR_I64 ? acc : ir_conv(b, IR_ZEXT, IR_I64, acc);
        ir_put(b, AARCH64_SLOT_VREG(rd), lo);
        ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
        return 1;
    }

    // 9.2. CNT Vd.{8B,16B}, Vn.{8B,16B} (per-byte popcount via 4-bit nibble VSWIZZLE LUT)
    if ((insn & 0xbffffc00u) == 0x0e205800u) {
        IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
        IrValue lut = v128_const(b, UINT64_C(0x0302020102010100), UINT64_C(0x0403030203020201));
        IrValue mask = lane_const(b, 0, 0x0fu);
        IrValue lo = ir_vec(b, IR_VSWIZZLE, 0, lut, ir_bin(b, IR_AND, vn, mask));
        IrValue hi = ir_vec(b, IR_VSWIZZLE, 0, lut,
                            ir_bin(b, IR_AND, ir_vec(b, IR_VSHRI, 0, vn, ir_const(b, IR_I64, 4)), mask));
        put_vreg_q(b, rd, q, ir_vec(b, IR_VADD, 0, lo, hi));
        return 1;
    }

    // 9a. SMINV/SMAXV/UMINV/UMAXV (across-lanes min/max): 8B/16B/4H/8H/4S via log2(lanes) tree reduction.
    if ((insn & 0x9f3efc00u) == 0x0e30a800u && size <= 2 && (size < 2 || q)) {
        unsigned u = (insn >> 29) & 1u;
        unsigned is_min = (insn >> 16) & 1u;
        unsigned bytes = q ? 16u : 8u;
        unsigned esize = 1u << size;
        IrOpcode vop = u ? (is_min ? IR_VMINU : IR_VMAXU) : (is_min ? IR_VMINS : IR_VMAXS);
        IrValue acc = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
        for (unsigned step = bytes / 2u; step >= esize; step /= 2u) {
            acc = ir_vec(b, vop, size, acc, ir_vec_imm(b, IR_VBSHR, acc, step));
        }
        IrValue lo = ir_conv(b, IR_TRUNC, IR_I64, acc);
        lo = ir_bin(b, IR_AND, lo, ir_const(b, IR_I64, (UINT64_C(1) << (esize * 8u)) - 1u));
        ir_put(b, AARCH64_SLOT_VREG(rd), lo);
        ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
        return 1;
    }

    // 9b. CMGT (U=0), CMGE (U=1) #0 (opcode 01000); CMEQ (U=0), CMLE (U=1) #0 (01001); CMLT #0 (U=0, 01010):
    //     signed comparisons of each element with zero, as masks.
    if ((insn & 0x9f3e0c00u) == 0x0e200800u && (size < 3 || q)) {
        unsigned u = (insn >> 29) & 1u, opcode = (insn >> 12) & 0x1fu;
        if (opcode == 8u || opcode == 9u || (opcode == 10u && !u)) {
            IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
            IrValue z = ir_conv(b, IR_ZEXT, IR_V128, ir_const(b, IR_I64, 0));
            IrValue res;
            if (opcode == 10u) res = ir_vec(b, IR_VCMPGT, size, z, vn);               // 0 > x
            else if (opcode == 9u && !u) res = ir_vec(b, IR_VCMPEQ, size, vn, z);    // x == 0
            else if (!u) res = ir_vec(b, IR_VCMPGT, size, vn, z);                    // x > 0
            else if (opcode == 8u) res = ir_un(b, IR_NOT, ir_vec(b, IR_VCMPGT, size, z, vn)); // x >= 0
            else res = ir_un(b, IR_NOT, ir_vec(b, IR_VCMPGT, size, vn, z));          // x <= 0
            put_vreg_q(b, rd, q, res);
            return 1;
        }
    }

    // 10. ABS / NEG Vd.{8B,16B,4H,8H,2S,4S}
    if ((insn & 0x9f3ffc00u) == 0x0e20b800u && size <= 2) {
        unsigned u = (insn >> 29) & 1u;
        IrValue vn = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
        IrValue z = ir_conv(b, IR_ZEXT, IR_V128, ir_const(b, IR_I64, 0));
        IrValue neg = ir_vec(b, IR_VSUB, size, z, vn);
        IrValue res = u ? neg : ir_vec(b, IR_VMINU, size, vn, neg);
        if (q) {
            ir_put(b, AARCH64_SLOT_VREG(rd), res);
        } else {
            ir_put(b, AARCH64_SLOT_VREG(rd), ir_conv(b, IR_TRUNC, IR_I64, res));
            ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
        }
        return 1;
    }

    // 10b. NOT / MVN Vd.{8B,16B}, Vn.{8B,16B} (size == 00; size == 01 is RBIT)
    if ((insn & 0xbffffc00u) == 0x2e205800u) {
        IrType ty = q ? IR_V128 : IR_I64;
        IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
        ir_put(b, AARCH64_SLOT_VREG(rd), ir_un(b, IR_NOT, vn));
        if (!q) ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
        return 1;
    }

    // 11. INS Vd.Ts[dst_idx], Vn.Ts[src_idx] (element-to-element)
    if ((insn & 0xffe08400u) == 0x6e000400u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        unsigned imm4 = (insn >> 11) & 0xfu;
        if (imm5 && (imm5 & 0xfu) != 0) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            unsigned dst_idx = imm5 >> (tz + 1u);
            unsigned src_idx = imm4 >> tz;
            unsigned esize = 1u << tz;
            if (tz <= 3u && (dst_idx + 1u) * esize <= 16u && (src_idx + 1u) * esize <= 16u) {
                IrType ty = tz == 0 ? IR_I8 : tz == 1 ? IR_I16 : tz == 2 ? IR_I32 : IR_I64;
                IrValue v = ir_get(b, ty, AARCH64_SLOT_VREG(rn) + src_idx * esize);
                ir_put(b, AARCH64_SLOT_VREG(rd) + dst_idx * esize, v);
                return 1;
            }
        }
    }

    // 12. AdvSIMD scalar DUP (element): MOV Bd/Hd/Sd/Dd, Vn.Ts[idx]
    if ((insn & 0xffe0fc00u) == 0x5e000400u) {
        unsigned imm5 = (insn >> 16) & 0x1fu;
        if (imm5 && (imm5 & 0xfu) != 0) {
            unsigned tz = (unsigned)__builtin_ctz(imm5);
            unsigned idx = imm5 >> (tz + 1u);
            unsigned esize = 1u << tz;
            if (tz <= 3u && (idx + 1u) * esize <= 16u) {
                IrType ty = tz == 0 ? IR_I8 : tz == 1 ? IR_I16 : tz == 2 ? IR_I32 : IR_I64;
                IrValue v = ir_get(b, ty, AARCH64_SLOT_VREG(rn) + idx * esize);
                ir_put(b, AARCH64_SLOT_VREG(rd), tz < 3u ? ir_conv(b, IR_ZEXT, IR_I64, v) : v);
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, ir_const(b, IR_I64, 0));
                return 1;
            }
        }
    }

    // 13. Vector FABS, FNEG (single, double): the sign bits, no arithmetic
    if ((insn & 0x9fbffc00u) == 0x0ea0f800u && (q || !(size & 1u))) {
        const unsigned log2 = size & 1u ? 3u : 2u;
        const uint64_t sign = size & 1u ? UINT64_C(1) << 63 : UINT64_C(1) << 31;
        const unsigned negate = (insn >> 29) & 1u;
        IrValue v = ir_get(b, IR_V128, AARCH64_SLOT_VREG(rn));
        put_vreg_q(b, rd, q, ir_bin(b, negate ? IR_XOR : IR_AND, v, lane_const(b, log2, negate ? sign : sign - 1u)));
        return 1;
    }

    return 0;
}

// ---- Advanced SIMD structure loads and stores (lift.h) ----------------------------------------------

static IrType elem_type(unsigned eb) { return eb == 1 ? IR_I8 : (eb == 2 ? IR_I16 : (eb == 4 ? IR_I32 : IR_I64)); }

unsigned aarch64_struct_multiple_regs(unsigned opcode, unsigned size, unsigned q) {
    unsigned nregs, interleave;
    switch (opcode) {
    case 0x0: nregs = 4, interleave = 4; break; // LD4/ST4
    case 0x2: nregs = 4, interleave = 1; break; // LD1/ST1 (4 regs)
    case 0x4: nregs = 3, interleave = 3; break; // LD3/ST3
    case 0x6: nregs = 3, interleave = 1; break; // LD1/ST1 (3 regs)
    case 0x7: nregs = 1, interleave = 1; break; // LD1/ST1 (1 reg)
    case 0x8: nregs = 2, interleave = 2; break; // LD2/ST2
    case 0xa: nregs = 2, interleave = 1; break; // LD1/ST1 (2 regs)
    default: return 0;
    }
    return interleave > 1 && size == 3 && !q ? 0u : nregs;
}

// A register's value, once every load is done: 8 bytes with the upper 8 zeroed where it says so.
static void put_struct_reg(IrBlock *b, const AArch64StructRegs *r, unsigned i, IrValue v) {
    ir_put(b, r->slot[i], v);
    if (r->bytes == 8 && r->zero_hi) ir_put(b, r->slot[i] + 8u, ir_const(b, IR_I64, 0));
}

void aarch64_lift_struct_multiple(IrBlock *b, unsigned load, unsigned opcode, unsigned size, IrValue base,
                                  unsigned fl, const AArch64StructRegs *regs) {
    unsigned reg_bytes = regs->bytes, q = reg_bytes == 16;
    unsigned nregs = aarch64_struct_multiple_regs(opcode, size, q);
    unsigned interleave = opcode == 0x0 ? 4u : opcode == 0x4 ? 3u : opcode == 0x8 ? 2u : 1u;
    if (interleave == 1) {
        IrType mty = q ? IR_V128 : IR_I64;
        if (load) {
            IrValue vals[4];
            for (unsigned r = 0; r < nregs; ++r) {
                IrValue addr = r ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)r * reg_bytes)) : base;
                vals[r] = ir_load(b, mty, addr, fl);
            }
            for (unsigned r = 0; r < nregs; ++r) put_struct_reg(b, regs, r, vals[r]);
        } else {
            for (unsigned r = 0; r < nregs; ++r)
                ir_put(b, AARCH64_SLOT_SCRATCH + r * reg_bytes, ir_get(b, mty, regs->slot[r]));
            ir_store_state(b, base, AARCH64_SLOT_SCRATCH, nregs * reg_bytes, IR_NONE, fl);
        }
        return;
    }
    unsigned eb = 1u << size, lanes = reg_bytes / eb;
    IrType ety = elem_type(eb);
    if (load) {
        IrValue vals[64];
        for (unsigned lane = 0; lane < lanes; ++lane) {
            for (unsigned r = 0; r < nregs; ++r) {
                uint64_t off = (uint64_t)(lane * nregs + r) * eb;
                IrValue addr = off ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, off)) : base;
                vals[lane * nregs + r] = ir_load(b, ety, addr, fl);
            }
        }
        for (unsigned r = 0; r < nregs; ++r) {
            if (regs->zero_hi && !q) ir_put(b, regs->slot[r] + 8u, ir_const(b, IR_I64, 0));
            for (unsigned lane = 0; lane < lanes; ++lane) ir_put(b, regs->slot[r] + lane * eb, vals[lane * nregs + r]);
        }
    } else {
        for (unsigned lane = 0; lane < lanes; ++lane)
            for (unsigned r = 0; r < nregs; ++r)
                ir_put(b, AARCH64_SLOT_SCRATCH + (lane * nregs + r) * eb, ir_get(b, ety, regs->slot[r] + lane * eb));
        ir_store_state(b, base, AARCH64_SLOT_SCRATCH, nregs * reg_bytes, IR_NONE, fl);
    }
}

void aarch64_lift_struct_replicate(IrBlock *b, unsigned nregs, unsigned size, IrValue base, unsigned fl,
                                   const AArch64StructRegs *regs) {
    unsigned eb = 1u << size, lanes = regs->bytes / eb;
    IrType ety = elem_type(eb);
    IrValue vals[4];
    for (unsigned r = 0; r < nregs; ++r) {
        IrValue addr = r ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)r * eb)) : base;
        vals[r] = ir_load(b, ety, addr, fl);
    }
    for (unsigned r = 0; r < nregs; ++r) {
        if (regs->zero_hi && regs->bytes == 8) ir_put(b, regs->slot[r] + 8u, ir_const(b, IR_I64, 0));
        for (unsigned lane = 0; lane < lanes; ++lane) ir_put(b, regs->slot[r] + lane * eb, vals[r]);
    }
}

void aarch64_lift_struct_lane(IrBlock *b, unsigned load, unsigned nregs, unsigned eb, unsigned lane, IrValue base,
                              unsigned fl, const AArch64StructRegs *regs) {
    IrType ety = elem_type(eb);
    if (load) {
        IrValue vals[4];
        for (unsigned r = 0; r < nregs; ++r) {
            IrValue addr = r ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)r * eb)) : base;
            vals[r] = ir_load(b, ety, addr, fl);
        }
        for (unsigned r = 0; r < nregs; ++r) ir_put(b, regs->slot[r] + lane * eb, vals[r]);
    } else {
        for (unsigned r = 0; r < nregs; ++r)
            ir_put(b, AARCH64_SLOT_SCRATCH + r * eb, ir_get(b, ety, regs->slot[r] + lane * eb));
        ir_store_state(b, base, AARCH64_SLOT_SCRATCH, nregs * eb, IR_NONE, fl);
    }
}

int aarch64_lift_simd(IrBlock *b, uint64_t pc, uint32_t insn, const IrHelper *helper, uint64_t arg) {
    if (lift_simd_fast(b, insn)) return 0;
    return aarch64_lift_helper(b, pc, insn, helper, arg);
}

static int lift_insn(IrBlock *b, uint64_t pc, uint32_t insn, int superblock, int stop_at_call, const IrCuts *cuts,
                     int darwin, uint64_t *next_pc, FlagHint *fh, uint64_t *inline_lr) {
    unsigned rd = insn & 31u;
    unsigned rn = (insn >> 5) & 31u;
    unsigned rm = (insn >> 16) & 31u;
    unsigned ra = (insn >> 10) & 31u;
    unsigned sf = (insn >> 31) & 1u;

    // The features that Darwin programs have without asking (advsimd.h), and Linux ones do not.
    const unsigned features =
        darwin ? AARCH64_FEATURE_FP16 | AARCH64_FEATURE_DOTPROD | AARCH64_FEATURE_SHA3 : 0;

    // 0. Apple Silicon / arm64e extensions (AMX, PAuth authenticated branches/loads/ops).
    if (darwin && (insn & 0xfffffc00u) == 0x00201000u) {
        lift_amx(b, pc, insn);
        return 0;
    }
    if (darwin) {
        int auth_ret = (insn & ~0x400u) == 0xd65f0bffu;
        int auth_zero = (insn & 0xffdff81fu) == 0xd61f081fu;
        int auth_reg = (insn & 0xffdff800u) == 0xd71f0800u;
        if (auth_ret || auth_zero || auth_reg) {
            unsigned target_r = auth_ret ? 30u : rn;
            if (target_r != 31u) {
                IrValue target = ir_bin(b, IR_AND, get_reg(b, target_r, 1, 0),
                                        ir_const(b, IR_I64, UINT64_C(0x0000ffffffffffff)));
                int is_call = !auth_ret && ((insn & 0x200000u) != 0);
                if (is_call) put_reg(b, 30, 1, 0, ir_const_pc(b, IR_I64, pc + 4u));
                IrJumpHint hint = auth_ret ? IR_HINT_RETURN : (is_call ? IR_HINT_CALL : IR_HINT_NONE);
                ir_term_jump_ind(b, target, hint);
                if (is_call) b->term.pc_false = pc + 4u;
                return 1;
            }
        }
        if ((insn & 0xff200400u) == 0xf8200400u) { // LDRAA / LDRAB
            int writeback = (insn & 0x800u) && rn != rd;
            unsigned immediate = ((insn >> 13) & 0x200u) | ((insn >> 12) & 0x1ffu);
            int64_t offset = sext(immediate, 10) * 8;
            IrValue base = ir_bin(b, IR_AND, get_reg(b, rn, 1, 1),
                                  ir_const(b, IR_I64, UINT64_C(0xff00ffffffffffff)));
            IrValue ea = offset ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)offset)) : base;
            IrValue val = ir_load(b, IR_I64, ea, 0);
            put_reg(b, rd, 1, 0, val);
            if (writeback) put_reg(b, rn, 1, 1, ea);
            return 0;
        }
        if ((insn & 0xffff8000u) == 0xdac10000u) { // PAC* / AUT* / XPAC*
            unsigned op2 = (insn >> 10) & 0x7u;
            int is_xpac = (insn & 0x4000u) != 0;
            int is_pac = !is_xpac && op2 <= 3u;
            int is_data = is_xpac ? (op2 == 1u) : (op2 >= 6u);
            if (!is_pac && rd != 31u) {
                // ARMv8.3-A Strip(): replicate bit 55 across the PAC field ([54:48] for data
                // pointers with TBI, [63:48] for instruction pointers) so negative sentinels
                // such as libdispatch's (void *)-2 (DISPATCH_UNOTE_TYPE_MACH_SYNC_REPLY) survive
                // AUTDA/XPACD intact.
                uint64_t keep_mask = is_data ? UINT64_C(0xff00ffffffffffff) : UINT64_C(0x0000ffffffffffff);
                uint64_t pac_mask = ~keep_mask;
                IrValue v = get_reg(b, rd, 1, 0);
                IrValue sign55 = ir_bin(b, IR_SAR, ir_bin(b, IR_SHL, v, ir_const(b, IR_I64, 8)),
                                        ir_const(b, IR_I64, 63));
                IrValue stripped = ir_bin(b, IR_OR, ir_bin(b, IR_AND, v, ir_const(b, IR_I64, keep_mask)),
                                          ir_bin(b, IR_AND, sign55, ir_const(b, IR_I64, pac_mask)));
                put_reg(b, rd, 1, 0, stripped);
            }
            return 0;
        }
        if ((insn & 0xffe0fc00u) == 0x9ac03000u) { // PACGA
            put_reg(b, rd, 1, 0, ir_const(b, IR_I64, 0));
            return 0;
        }
    }

    // 1. Data Processing -- Immediate (bits [28:26] == 100)
    if (((insn >> 26) & 7u) == 4u) {
        unsigned op0 = (insn >> 23) & 7u;
        if (op0 <= 1) {
            // PC-rel addressing: ADR / ADRP
            int is_adrp = (int)sf;
            int64_t imm = sext((((uint64_t)((insn >> 5) & 0x7ffffu)) << 2) | ((insn >> 29) & 3u), 21);
            uint64_t target = is_adrp ? ((pc & ~UINT64_C(0xfff)) + ((uint64_t)imm << 12)) : (pc + (uint64_t)imm);
            put_reg(b, rd, 1, 0, ir_const_pc(b, IR_I64, target));
            return 0;
        }
        if (op0 == 2 || op0 == 3) {
            // Add/Subtract (immediate): ADD, ADDS, SUB, SUBS
            unsigned is_sub = (insn >> 30) & 1u;
            unsigned set_flags = (insn >> 29) & 1u;
            unsigned shift = ((insn >> 22) & 1u) ? 12u : 0u;
            uint64_t imm12 = ((uint64_t)((insn >> 10) & 0xfffu)) << shift;
            IrValue lhs = get_reg(b, rn, sf, 1);
            IrValue rhs = ir_const(b, gpr_ty(sf), imm12);
            IrValue res = emit_addsub(b, sf, (int)is_sub, (int)set_flags, lhs, rhs, IR_NONE, fh);
            put_reg(b, rd, sf, !set_flags, res);
            return 0;
        }
        if (op0 == 4) {
            // Logical (immediate): AND, ORR, EOR, ANDS
            unsigned opc = (insn >> 29) & 3u;
            unsigned n = (insn >> 22) & 1u;
            unsigned immr = (insn >> 16) & 0x3fu;
            unsigned imms = (insn >> 10) & 0x3fu;
            uint64_t imm;
            if (!decode_bitmasks(sf, n, imms, immr, 1, &imm, NULL)) {
                ir_term_trap(b, IR_TRAP_ILLEGAL, pc, insn);
                return 1;
            }
            IrValue lhs = get_reg(b, rn, sf, 0);
            IrValue rhs = ir_const(b, gpr_ty(sf), imm);
            IrOpcode iop = (opc == 0 || opc == 3) ? IR_AND : (opc == 1 ? IR_OR : IR_XOR);
            IrValue res = ir_bin(b, iop, lhs, rhs);
            if (opc == 3) set_nz_flags(b, sf, res, fh);
            put_reg(b, rd, sf, opc != 3, res);
            return 0;
        }
        if (op0 == 5) {
            // Move wide (immediate): MOVN, MOVZ, MOVK
            unsigned opc = (insn >> 29) & 3u;
            unsigned hw = (insn >> 21) & 3u;
            if (!sf && hw >= 2) {
                ir_term_trap(b, IR_TRAP_ILLEGAL, pc, insn);
                return 1;
            }
            uint64_t imm16 = (insn >> 5) & 0xffffu;
            unsigned shift = hw * 16u;
            IrType ty = gpr_ty(sf);
            IrValue res;
            if (opc == 0) { // MOVN
                uint64_t v = ~(imm16 << shift);
                if (!sf) v = (uint32_t)v;
                res = ir_const(b, ty, v);
            } else if (opc == 2) { // MOVZ
                res = ir_const(b, ty, imm16 << shift);
            } else if (opc == 3) { // MOVK
                uint64_t mask = ~(UINT64_C(0xffff) << shift);
                if (!sf) mask = (uint32_t)mask;
                IrValue cur = get_reg(b, rd, sf, 0);
                res = ir_bin(b, IR_OR, ir_bin(b, IR_AND, cur, ir_const(b, ty, mask)),
                             ir_const(b, ty, imm16 << shift));
            } else {
                ir_term_trap(b, IR_TRAP_ILLEGAL, pc, insn);
                return 1;
            }
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
        if (op0 == 6) {
            // Bitfield: SBFM (0), BFM (1), UBFM (2)
            unsigned opc = (insn >> 29) & 3u;
            unsigned n = (insn >> 22) & 1u;
            unsigned immr = (insn >> 16) & 0x3fu;
            unsigned imms = (insn >> 10) & 0x3fu;
            uint64_t wmask, tmask;
            if (opc == 3 || n != sf || !decode_bitmasks(sf, n, imms, immr, 0, &wmask, &tmask)) {
                ir_term_trap(b, IR_TRAP_ILLEGAL, pc, insn);
                return 1;
            }
            IrType ty = gpr_ty(sf);
            unsigned width = sf ? 64u : 32u;
            IrValue src = get_reg(b, rn, sf, 0);
            IrValue res;
            if (opc == 2 && imms == width - 1u) { // LSR #immr
                res = immr ? ir_bin(b, IR_SHR, src, ir_const(b, ty, immr)) : src;
            } else if (opc == 2 && imms + 1u == immr) { // LSL #(width - immr)
                res = ir_bin(b, IR_SHL, src, ir_const(b, ty, width - immr));
            } else if (opc == 2 && immr == 0) { // UXTB / UXTH / UBFX #0
                res = ir_bin(b, IR_AND, src, ir_const(b, ty, wmask & tmask));
            } else if (opc == 2 && imms >= immr) { // UBFX #immr, #(imms - immr + 1)
                unsigned bwidth = imms - immr + 1u;
                uint64_t bmask = (bwidth >= 64u) ? ~UINT64_C(0) : ((UINT64_C(1) << bwidth) - 1u);
                res = ir_bin(b, IR_AND, ir_bin(b, IR_SHR, src, ir_const(b, ty, immr)), ir_const(b, ty, bmask));
            } else if (opc == 0 && imms == width - 1u) { // ASR #immr
                res = immr ? ir_bin(b, IR_SAR, src, ir_const(b, ty, immr)) : src;
            } else if (opc == 0 && immr == 0 && (imms == 7u || imms == 15u || (sf && imms == 31u))) {
                // SXTB / SXTH / SXTW
                IrType st = imms == 7u ? IR_I8 : (imms == 15u ? IR_I16 : IR_I32);
                res = ir_conv(b, IR_SEXT, ty, ir_conv(b, IR_TRUNC, st, src));
            } else {
                IrValue bot;
                if (immr) {
                    IrValue rot = ir_bin(b, IR_ROR, src, ir_const(b, ty, immr));
                    bot = ir_bin(b, IR_AND, rot, ir_const(b, ty, wmask));
                } else {
                    bot = ir_bin(b, IR_AND, src, ir_const(b, ty, wmask));
                }
                if (opc == 2) { // UBFM
                    res = ir_bin(b, IR_AND, bot, ir_const(b, ty, tmask));
                } else if (opc == 1) { // BFM
                    IrValue dst = get_reg(b, rd, sf, 0);
                    uint64_t keep_mask = sf ? ~(wmask & tmask) : (uint32_t)~(wmask & tmask);
                    res = ir_bin(b, IR_OR, ir_bin(b, IR_AND, dst, ir_const(b, ty, keep_mask)),
                                 ir_bin(b, IR_AND, bot, ir_const(b, ty, tmask)));
                } else { // SBFM: sign-extend bit `imms` of src into bits where tmask==0
                    IrValue sign_sh = ir_bin(b, IR_SHL, src, ir_const(b, ty, width - 1u - imms));
                    IrValue top = ir_bin(b, IR_SAR, sign_sh, ir_const(b, ty, width - 1u));
                    uint64_t not_tmask = sf ? ~tmask : (uint32_t)~tmask;
                    res = ir_bin(b, IR_OR, ir_bin(b, IR_AND, top, ir_const(b, ty, not_tmask)),
                                 ir_bin(b, IR_AND, bot, ir_const(b, ty, tmask)));
                }
            }
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
        if (op0 == 7) {
            // Extract: EXTR (including ROR alias when rn == rm)
            unsigned n = (insn >> 22) & 1u;
            unsigned imms = (insn >> 10) & 0x3fu;
            unsigned width = sf ? 64u : 32u;
            if (n != sf || imms >= width) {
                ir_term_trap(b, IR_TRAP_ILLEGAL, pc, insn);
                return 1;
            }
            IrType ty = gpr_ty(sf);
            IrValue vn = get_reg(b, rn, sf, 0);
            IrValue vm = get_reg(b, rm, sf, 0);
            IrValue res;
            if (imms == 0) {
                res = vm;
            } else if (rn == rm) {
                res = ir_bin(b, IR_ROR, vm, ir_const(b, ty, imms));
            } else {
                IrValue lo = ir_bin(b, IR_SHR, vm, ir_const(b, ty, imms));
                IrValue hi = ir_bin(b, IR_SHL, vn, ir_const(b, ty, width - imms));
                res = ir_bin(b, IR_OR, hi, lo);
            }
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
    }

    // 2. Branches, Exception Generating, and System instructions (bits [28:26] == 101)
    if (((insn >> 26) & 7u) == 5u) {
        // Unconditional branch (immediate): B (0x14000000), BL (0x94000000)
        if ((insn & 0x7c000000u) == 0x14000000u) {
            int64_t off = sext(insn & 0x3ffffffu, 26) * 4;
            uint64_t target = pc + (uint64_t)off;
            if (sf) put_reg(b, 30, 1, 0, ir_const_pc(b, IR_I64, pc + 4u));
            if (superblock && (!sf || (!stop_at_call && !ir_cut_at(cuts, target)))) {
                if (sf && inline_lr) *inline_lr = (*inline_lr == 0) ? (pc + 4u) : 0;
                *next_pc = target;
                return 2;
            }
            ir_term_jump(b, target);
            if (sf) {
                b->term.hint = IR_HINT_CALL;
                b->term.pc_false = pc + 4u;
            }
            return 1;
        }
        // Compare and branch (immediate): CBZ / CBNZ
        if ((insn & 0x7e000000u) == 0x34000000u) {
            unsigned is_nz = (insn >> 24) & 1u;
            int64_t off = sext((insn >> 5) & 0x7ffffu, 19) * 4;
            uint64_t target = pc + (uint64_t)off;
            IrValue v = get_reg(b, rd, sf, 0);
            IrValue cond = ir_cmp(b, is_nz ? IR_NE : IR_EQ, v, ir_const(b, gpr_ty(sf), 0));
            if (superblock && target > pc) {
                ir_exit_if(b, cond, IR_TRAP_NONE, target);
                return 0;
            }
            ir_term_branch(b, cond, target, pc + 4u);
            return 1;
        }
        // Test and branch (immediate): TBZ / TBNZ
        if ((insn & 0x7e000000u) == 0x36000000u) {
            unsigned is_nz = (insn >> 24) & 1u;
            unsigned bit = (sf << 5) | ((insn >> 19) & 0x1fu);
            int64_t off = sext((insn >> 5) & 0x3fffu, 14) * 4;
            uint64_t target = pc + (uint64_t)off;
            IrValue v = get_reg(b, rd, 1, 0);
            IrValue masked = ir_bin(b, IR_AND, v, ir_const(b, IR_I64, UINT64_C(1) << bit));
            IrValue cond = ir_cmp(b, is_nz ? IR_NE : IR_EQ, masked, ir_const(b, IR_I64, 0));
            if (superblock && target > pc) {
                ir_exit_if(b, cond, IR_TRAP_NONE, target);
                return 0;
            }
            ir_term_branch(b, cond, target, pc + 4u);
            return 1;
        }
        // Conditional branch (immediate): B.cond
        if ((insn & 0xff000010u) == 0x54000000u) {
            int64_t off = sext((insn >> 5) & 0x7ffffu, 19) * 4;
            uint64_t target = pc + (uint64_t)off;
            IrValue cond = eval_cond(b, insn & 0xfu, fh);
            if (superblock && target > pc) {
                ir_exit_if(b, cond, IR_TRAP_NONE, target);
                return 0;
            }
            ir_term_branch(b, cond, target, pc + 4u);
            return 1;
        }
        // Exception generation: SVC #0, BRK
        if ((insn & 0xff000000u) == 0xd4000000u) {
            if ((insn & 0xffe0001fu) == 0xd4000001u) { // SVC
                ir_term_syscall(b, pc + 4u);
                return 1;
            }
            if ((insn & 0xffe0001fu) == 0xd4200000u) { // BRK
                ir_term_trap(b, IR_TRAP_BREAKPOINT, pc, (insn >> 5) & 0xffffu); // Linux leaves the pc at it
                return 1;
            }
            ir_term_trap(b, IR_TRAP_ILLEGAL, pc, insn);
            return 1;
        }
        // Unconditional branch (register): BR, BLR, RET
        if ((insn & 0xfe1ffc1fu) == 0xd61f0000u) {
            unsigned op = (insn >> 21) & 3u;
            if (op == 2 && rn == 30 && superblock && inline_lr && *inline_lr != 0) {
                // Leaf BL + RET inlining: X30 is statically known to equal *inline_lr.
                *next_pc = *inline_lr;
                *inline_lr = 0;
                return 2;
            }
            IrValue target = get_reg(b, rn, 1, 0);
            if (op == 1) put_reg(b, 30, 1, 0, ir_const_pc(b, IR_I64, pc + 4u)); // BLR
            IrJumpHint hint = (op == 1) ? IR_HINT_CALL : (op == 2 ? IR_HINT_RETURN : IR_HINT_NONE);
            ir_term_jump_ind(b, target, hint);
            if (op == 1) b->term.pc_false = pc + 4u;
            return 1;
        }
        // System instructions: NOP/HINT, DMB/DSB/ISB/CLREX, DC ZVA, IC IVAU, MRS, MSR
        if ((insn & 0xffc00000u) == 0xd5000000u) {
            // Hints (NOP, YIELD, WFE, WFI, SEV, SEVL, BTI, PACIASP/AUTIASP hints) & Barriers (CLREX, DSB, DMB, ISB)
            if (insn == 0xd503203fu || insn == 0xd503205fu || insn == 0xd503207fu) b->spin_hint = 1; // YIELD/WFE/WFI
            if ((insn & 0xfffff0ffu) == 0xd503305fu) { // CLREX #imm
                ir_put(b, AARCH64_SLOT_EXCL_SIZE, ir_const(b, IR_I32, 0));
                return 0;
            }
            if (darwin && (insn & 0xfffffc1fu) == 0xd503201fu) {
                // HINT-space PAuth strip for pre-signed pointers (e.g. dyld_shared_cache).
                if (insn == 0xd503239fu || insn == 0xd50323bfu || insn == 0xd50323dfu ||
                    insn == 0xd50323ffu || insn == 0xd50320ffu) {
                    put_reg(b, 30, 1, 0, ir_bin(b, IR_AND, get_reg(b, 30, 1, 0),
                                                ir_const(b, IR_I64, UINT64_C(0x0000ffffffffffff))));
                    return 0;
                }
                if (insn == 0xd503219fu || insn == 0xd50321dfu) {
                    put_reg(b, 17, 1, 0, ir_bin(b, IR_AND, get_reg(b, 17, 1, 0),
                                                ir_const(b, IR_I64, UINT64_C(0x0000ffffffffffff))));
                    return 0;
                }
            }
            // DSB, ISB: what IC IVAU named (below) is complete, and the block leaves when there is
            // any, so that the JIT takes it before the next block runs (IrGuest.code_sync_offset).
            if ((insn & 0xfffff0ffu) == 0xd503309fu || (insn & 0xfffff0ffu) == 0xd50330dfu) {
                IrValue named = ir_cmp(b, IR_NE, ir_get(b, IR_I64, AARCH64_SLOT_SYNC_HI), ir_const(b, IR_I64, 0));
                ir_exit_if(b, named, IR_TRAP_NONE, pc + 4u);
                return 0;
            }
            if ((insn & 0xfffff01fu) == 0xd503201fu || (insn & 0xfffff000u) == 0xd5033000u) return 0;
            // PSTATE immediate writes: MSR DIT/SSBS/TCO, #imm (ARMv8.4-DIT / SSBS / MTE TCO hints).
            if ((insn & 0xfffff0ffu) == 0xd503405fu || (insn & 0xfffff0ffu) == 0xd503403fu ||
                (insn & 0xfffff0ffu) == 0xd503409fu)
                return 0;
            // IC IVAU: the guest says its line may have changed (CTR_EL0 shows DIC clear, so it
            // must before the code runs). The line widens what is named: NOT of the lowest, the end.
            if ((insn & 0xffffffe0u) == 0xd50b7520u) {
                IrValue line = ir_bin(b, IR_AND, get_reg(b, rd, 1, 0), ir_const(b, IR_I64, ~UINT64_C(63)));
                IrValue end = ir_bin(b, IR_ADD, line, ir_const(b, IR_I64, 64));
                IrValue nline = ir_un(b, IR_NOT, line);
                IrValue hi = ir_get(b, IR_I64, AARCH64_SLOT_SYNC_HI);
                IrValue nlo = ir_get(b, IR_I64, AARCH64_SLOT_SYNC_NLO);
                ir_put(b, AARCH64_SLOT_SYNC_HI, ir_select(b, ir_cmp(b, IR_LTU, hi, end), end, hi));
                ir_put(b, AARCH64_SLOT_SYNC_NLO, ir_select(b, ir_cmp(b, IR_LTU, nlo, nline), nline, nlo));
                return 0;
            }
            // DC CVAU / DC CVAC / DC CIVAC: NOPs (the data is coherent here)
            if ((insn & 0xffffffe0u) == 0xd50b7b20u || (insn & 0xffffffe0u) == 0xd50b7a20u ||
                (insn & 0xffffffe0u) == 0xd50b7e20u)
                return 0;
            // DC ZVA Xt: atomically zero 64-byte block at Xt & ~63 via scratch + IR_STORE_STATE
            if ((insn & 0xffffffe0u) == 0xd50b7420u) {
                IrValue base = ir_bin(b, IR_AND, get_reg(b, rd, 1, 0), ir_const(b, IR_I64, ~UINT64_C(63)));
                IrValue z64 = ir_const(b, IR_I64, 0);
                for (uint32_t off = 0; off < 64u; off += 8u) ir_put(b, AARCH64_SLOT_SCRATCH + off, z64);
                ir_store_state(b, base, AARCH64_SLOT_SCRATCH, 64u, IR_NONE, 0);
                return 0;
            }
            // MRS Xt, sysreg (bit 21 = 1) / MSR sysreg, Xt (bit 21 = 0)
            if ((insn & 0xffc00000u) == 0xd5000000u && (insn & 0x00100000u)) {
                unsigned is_read = (insn >> 21) & 1u;
                unsigned sysreg = (insn >> 5) & 0xffffu;
                if (darwin) {
                    uint32_t sysop = insn & ~31u;
                    if (sysop == 0xd53bd040u) { // MRS Xt, TPIDR_EL0 -> CPU/cluster 0
                        put_reg(b, rd, 1, 0, ir_const(b, IR_I64, 0));
                        return 0;
                    }
                    if (sysop == 0xd51bd040u) return 0; // MSR TPIDR_EL0, Xt -> NOP
                    if (sysop == 0xd53bd060u) { // MRS Xt, TPIDRRO_EL0 -> TLS
                        put_reg(b, rd, 1, 0, ir_get(b, IR_I64, AARCH64_SLOT_TPIDR));
                        return 0;
                    }
                    if (sysop == 0xd53ef1a0u) { // MRS Xt, S3_6_C15_C1_5 (its MAP_JIT permissions)
                        put_reg(b, rd, 1, 0, ir_get(b, IR_I64, AARCH64_SLOT_GUEST_APRR));
                        return 0;
                    }
                    if (sysop == 0xd51ef1a0u) { // MSR S3_6_C15_C1_5, Xt
                        ir_put(b, AARCH64_SLOT_GUEST_APRR, get_reg(b, rd, 1, 0));
                        return 0;
                    }
                    if (sysop == 0xd53cfac0u) { // MRS Xt, S3_4_C15_C10_6 -> CNTVCT_EL0
                        IrValue v = ir_call(b, aarch64_ir_helpers[AARCH64_HELPER_MRS], IR_I64,
                                            ir_const(b, IR_I64, 0xdf02u), IR_NONE, IR_NONE);
                        put_reg(b, rd, 1, 0, v);
                        return 0;
                    }
                }
                if (sysreg == 0xda15u || sysreg == 0xda16u || sysreg == 0xda17u) { // DIT, SSBS, TCO
                    if (is_read) put_reg(b, rd, 1, 0, ir_const(b, IR_I64, 0));
                    return 0;
                }
                if (sysreg == 0xde82u || sysreg == 0x5e82u) { // TPIDR_EL0
                    if (is_read) put_reg(b, rd, 1, 0, ir_get(b, IR_I64, AARCH64_SLOT_TPIDR));
                    else ir_put(b, AARCH64_SLOT_TPIDR, get_reg(b, rd, 1, 0));
                    return 0;
                }
                if (sysreg == 0xda20u || sysreg == 0x5a20u) { // FPCR
                    if (is_read) put_reg(b, rd, 1, 0, ir_conv(b, IR_ZEXT, IR_I64, ir_get(b, IR_I32, AARCH64_SLOT_FPCR)));
                    else ir_put(b, AARCH64_SLOT_FPCR, get_reg(b, rd, 0, 0));
                    return 0;
                }
                if (sysreg == 0xda21u || sysreg == 0x5a21u) { // FPSR
                    if (is_read) put_reg(b, rd, 1, 0, ir_conv(b, IR_ZEXT, IR_I64, ir_get(b, IR_I32, AARCH64_SLOT_FPSR)));
                    else ir_put(b, AARCH64_SLOT_FPSR, get_reg(b, rd, 0, 0));
                    return 0;
                }
                if (sysreg == 0xda10u || sysreg == 0x5a10u) { // NZCV
                    if (is_read) {
                        IrValue n = ir_bin(b, IR_SHL, ir_get(b, IR_I32, AARCH64_SLOT_N), ir_const(b, IR_I32, 31));
                        IrValue z = ir_bin(b, IR_SHL, ir_get(b, IR_I32, AARCH64_SLOT_Z), ir_const(b, IR_I32, 30));
                        IrValue c = ir_bin(b, IR_SHL, ir_get(b, IR_I32, AARCH64_SLOT_C), ir_const(b, IR_I32, 29));
                        IrValue v = ir_bin(b, IR_SHL, ir_get(b, IR_I32, AARCH64_SLOT_V), ir_const(b, IR_I32, 28));
                        IrValue nzcv = ir_bin(b, IR_OR, ir_bin(b, IR_OR, n, z), ir_bin(b, IR_OR, c, v));
                        put_reg(b, rd, 1, 0, ir_conv(b, IR_ZEXT, IR_I64, nzcv));
                    } else {
                        IrValue x = get_reg(b, rd, 0, 0);
                        ir_put(b, AARCH64_SLOT_N, ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, IR_I32, 31)), ir_const(b, IR_I32, 1)));
                        ir_put(b, AARCH64_SLOT_Z, ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, IR_I32, 30)), ir_const(b, IR_I32, 1)));
                        ir_put(b, AARCH64_SLOT_C, ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, IR_I32, 29)), ir_const(b, IR_I32, 1)));
                        ir_put(b, AARCH64_SLOT_V, ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, IR_I32, 28)), ir_const(b, IR_I32, 1)));
                        if (fh) fh->kind = FH_NONE;
                    }
                    return 0;
                }
                if (is_read) {
                    IrValue v = ir_call(b, aarch64_ir_helpers[AARCH64_HELPER_MRS], IR_I64,
                                        ir_const(b, IR_I64, sysreg), IR_NONE, IR_NONE);
                    put_reg(b, rd, 1, 0, v);
                    return 0;
                }
                if (darwin) return 0; // Apple-private MSR writes are NOPs in portable mode
            }
        }
    }

    // 3. Loads and Stores (bit 27 == 1, bit 25 == 0)
    if ((insn & 0x0a000000u) == 0x08000000u) {
        // 3a0. ARMv8.3-RCPC LDAPR{B,H,} (size 38bfc000) and ARMv8.4-RCPC2 LDAPUR/STLUR (size 19 opc 0 imm9 00)
        if ((insn & 0x3ffffc00u) == 0x38bfc000u) {
            unsigned size = (insn >> 30) & 3u;
            IrType mty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : size == 2 ? IR_I32 : IR_I64;
            IrValue v = ir_load(b, mty, get_reg(b, rn, 1, 1), mem_flags(rn));
            put_reg(b, rd, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, v) : v);
            return 0;
        }
        if ((insn & 0x3f200c00u) == 0x19000000u) {
            unsigned size = (insn >> 30) & 3u;
            unsigned opc = (insn >> 22) & 3u;
            int64_t imm9 = sext((insn >> 12) & 0x1ffu, 9);
            IrValue base = get_reg(b, rn, 1, 1);
            IrValue addr = imm9 ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)imm9)) : base;
            IrType mty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : size == 2 ? IR_I32 : IR_I64;
            unsigned fl = mem_flags(rn);
            if (opc == 0) { // STLUR{B,H,}
                IrValue v = get_reg(b, rd, size == 3, 0);
                if (size < 2) v = ir_conv(b, IR_TRUNC, mty, v);
                ir_store(b, addr, v, fl);
            } else { // LDAPUR{B,H,SB,SH,SW,}
                IrValue v = ir_load(b, mty, addr, fl);
                int is_signed = (opc >= 2);
                int dst64 = (opc == 2) || (opc == 1 && size == 3);
                IrType dty = gpr_ty(dst64);
                if (mty != dty) v = ir_conv(b, is_signed ? IR_SEXT : IR_ZEXT, dty, v);
                put_reg(b, rd, dst64, 0, v);
            }
            return 0;
        }
        // 3a. Load/Store Exclusive & Load-Acquire/Store-Release (bits [29:24] == 001000)
        if ((insn & 0x3f000000u) == 0x08000000u) {
            unsigned size = (insn >> 30) & 3u;
            unsigned o2 = (insn >> 23) & 1u;
            unsigned L = (insn >> 22) & 1u;
            unsigned o1 = (insn >> 21) & 1u;
            unsigned o0 = (insn >> 15) & 1u;
            unsigned rs = rm;
            unsigned rt2 = ra;
            IrType mty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : size == 2 ? IR_I32 : IR_I64;
            IrValue addr = get_reg(b, rn, 1, 1);
            unsigned fl = mem_flags(rn);
            if (o2 == 1 && o1 == 0 && o0 == 1) {
                // LDAR / STLR (8/16/32/64-bit)
                if (L) {
                    IrValue v = ir_load(b, mty, addr, fl);
                    put_reg(b, rd, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, v) : v);
                } else {
                    IrValue v = get_reg(b, rd, size == 3, 0);
                    if (size < 2) v = ir_conv(b, IR_TRUNC, mty, v);
                    ir_store(b, addr, v, fl);
                }
                return 0;
            }
            if (o2 == 0 && o1 == 0) {
                // Single Exclusive: LDXR/LDAXR (L=1), STXR/STLXR (L=0)
                if (L) {
                    IrValue v = ir_load(b, mty, addr, fl);
                    IrValue v64 = (mty == IR_I64) ? v : ir_conv(b, IR_ZEXT, IR_I64, v);
                    ir_put(b, AARCH64_SLOT_EXCL_ADDR, addr);
                    ir_put(b, AARCH64_SLOT_EXCL_VAL0, v64);
                    ir_put(b, AARCH64_SLOT_EXCL_SIZE, ir_const(b, IR_I32, 1u << size));
                    put_reg(b, rd, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, v) : v);
                } else {
                    IrValue same_addr = ir_cmp(b, IR_EQ, addr, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_ADDR));
                    IrValue same_size = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_EXCL_SIZE),
                                               ir_const(b, IR_I32, 1u << size));
                    IrValue armed = ir_bin(b, IR_AND, same_addr, same_size);
                    IrValue expected64 = ir_get(b, IR_I64, AARCH64_SLOT_EXCL_VAL0);
                    IrValue exp_w = (size == 3) ? expected64 : ir_conv(b, IR_TRUNC, IR_I32, expected64);
                    IrValue repl_w = get_reg(b, rd, size == 3, 0);
                    IrValue eff_w = ir_select(b, armed, repl_w, exp_w);
                    IrValue expected = (size < 2) ? ir_conv(b, IR_TRUNC, mty, exp_w) : exp_w;
                    IrValue eff_repl = (size < 2) ? ir_conv(b, IR_TRUNC, mty, eff_w) : eff_w;
                    IrValue old = ir_cmpxchg(b, addr, expected, eff_repl, fl);
                    IrValue eq = ir_cmp(b, IR_EQ, old, expected);
                    IrValue ok = ir_bin(b, IR_AND, armed, eq);
                    IrValue fail = ir_bin(b, IR_XOR, ok, ir_const(b, IR_I32, 1));
                    ir_put(b, AARCH64_SLOT_EXCL_SIZE, ir_const(b, IR_I32, 0));
                    put_reg(b, rs, 0, 0, fail);
                }
                return 0;
            }
            if (o2 == 0 && o1 == 1 && (size == 2 || size == 3)) {
                // Pair Exclusive: LDXP/LDAXP (L=1), STXP/STLXP (L=0)
                unsigned eb = (size == 3) ? 8u : 4u;
                IrType pty = (size == 3) ? IR_I64 : IR_I32;
                IrValue addr2 = ir_bin(b, IR_ADD, addr, ir_const(b, IR_I64, eb));
                if (L) {
                    IrValue v1, v2;
                    if (size == 3) {
                        IrValue pair = ir_load(b, IR_V128, addr, fl);
                        v1 = ir_conv(b, IR_TRUNC, IR_I64, pair);
                        v2 = ir_conv(b, IR_TRUNC, IR_I64, ir_vec(b, IR_VUNPCKH, 3, pair, pair));
                    } else {
                        v1 = ir_load(b, pty, addr, fl);
                        v2 = ir_load(b, pty, addr2, fl);
                    }
                    ir_put(b, AARCH64_SLOT_EXCL_ADDR, addr);
                    ir_put(b, AARCH64_SLOT_EXCL_VAL0, size == 3 ? v1 : ir_conv(b, IR_ZEXT, IR_I64, v1));
                    ir_put(b, AARCH64_SLOT_EXCL_VAL1, size == 3 ? v2 : ir_conv(b, IR_ZEXT, IR_I64, v2));
                    ir_put(b, AARCH64_SLOT_EXCL_SIZE, ir_const(b, IR_I32, eb * 2u));
                    put_reg(b, rd, size == 3, 0, v1);
                    put_reg(b, rt2, size == 3, 0, v2);
                } else if (size == 2) {
                    IrValue same_addr = ir_cmp(b, IR_EQ, addr, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_ADDR));
                    IrValue same_size = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_EXCL_SIZE),
                                               ir_const(b, IR_I32, 8u));
                    IrValue armed = ir_bin(b, IR_AND, same_addr, same_size);
                    IrValue exp0 = ir_bin(b, IR_AND, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_VAL0),
                                          ir_const(b, IR_I64, 0xffffffffULL));
                    IrValue exp1 = ir_bin(b, IR_SHL, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_VAL1),
                                          ir_const(b, IR_I64, 32));
                    IrValue expected = ir_bin(b, IR_OR, exp0, exp1);
                    IrValue v1 = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rd, 0, 0));
                    IrValue v2 = ir_bin(b, IR_SHL, ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rt2, 0, 0)),
                                        ir_const(b, IR_I64, 32));
                    IrValue repl = ir_bin(b, IR_OR, v1, v2);
                    IrValue eff_repl = ir_select(b, armed, repl, expected);
                    IrValue old = ir_cmpxchg(b, addr, expected, eff_repl, fl);
                    IrValue ok = ir_bin(b, IR_AND, armed, ir_cmp(b, IR_EQ, old, expected));
                    IrValue fail = ir_bin(b, IR_XOR, ok, ir_const(b, IR_I32, 1));
                    ir_put(b, AARCH64_SLOT_EXCL_SIZE, ir_const(b, IR_I32, 0));
                    put_reg(b, rs, 0, 0, fail);
                } else {
                    IrValue same_addr = ir_cmp(b, IR_EQ, addr, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_ADDR));
                    IrValue same_size = ir_cmp(b, IR_EQ, ir_get(b, IR_I32, AARCH64_SLOT_EXCL_SIZE),
                                               ir_const(b, IR_I32, 16u));
                    IrValue armed = ir_bin(b, IR_AND, same_addr, same_size);
                    IrValue exp = ir_vec(b, IR_VUNPCKL, 3,
                                         ir_conv(b, IR_ZEXT, IR_V128, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_VAL0)),
                                         ir_conv(b, IR_ZEXT, IR_V128, ir_get(b, IR_I64, AARCH64_SLOT_EXCL_VAL1)));
                    IrValue rep = ir_vec(b, IR_VUNPCKL, 3,
                                         ir_conv(b, IR_ZEXT, IR_V128, get_reg(b, rd, 1, 0)),
                                         ir_conv(b, IR_ZEXT, IR_V128, get_reg(b, rt2, 1, 0)));
                    IrValue eff_rep = ir_select(b, armed, rep, exp);
                    IrValue old = ir_cmpxchg(b, addr, exp, eff_rep, fl);
                    IrValue ok = ir_bin(b, IR_AND, armed, ir_cmp(b, IR_EQ, old, exp));
                    IrValue fail = ir_bin(b, IR_XOR, ok, ir_const(b, IR_I32, 1));
                    ir_put(b, AARCH64_SLOT_EXCL_SIZE, ir_const(b, IR_I32, 0));
                    put_reg(b, rs, 0, 0, fail);
                }
                return 0;
            }
        }

        // 3b. Load register (literal): LDR Wt/Xt/St/Dt/Qt, LDRSW, PRFM
        if ((insn & 0x3b000000u) == 0x18000000u) {
            unsigned opc = (insn >> 30) & 3u;
            unsigned V = (insn >> 26) & 1u;
            if (!V && opc == 3) return 0; // PRFM literal -> NOP
            int64_t off = sext((insn >> 5) & 0x7ffffu, 19) * 4;
            IrValue addr = ir_const_pc(b, IR_I64, pc + (uint64_t)off);
            if (!V) {
                if (opc == 0) put_reg(b, rd, 0, 0, ir_load(b, IR_I32, addr, 0));
                else if (opc == 1) put_reg(b, rd, 1, 0, ir_load(b, IR_I64, addr, 0));
                else put_reg(b, rd, 1, 0, ir_conv(b, IR_SEXT, IR_I64, ir_load(b, IR_I32, addr, 0)));
            } else {
                if (opc == 0) put_vreg_scalar(b, rd, 4, ir_load(b, IR_I32, addr, 0));
                else if (opc == 1) put_vreg_scalar(b, rd, 8, ir_load(b, IR_I64, addr, 0));
                else put_vreg_scalar(b, rd, 16, ir_load(b, IR_V128, addr, 0));
            }
            return 0;
        }

        // 3c. Load/Store Pair: LDP, STP, LDPSW, LDNP, STNP (GPR & SIMD/FP)
        if ((insn & 0x3a000000u) == 0x28000000u) {
            unsigned opc = (insn >> 30) & 3u;
            unsigned V = (insn >> 26) & 1u;
            unsigned mode = (insn >> 23) & 3u; // 0=no-alloc, 1=post, 2=signed-off, 3=pre
            unsigned L = (insn >> 22) & 1u;
            unsigned rt2 = ra;
            unsigned scale = V ? (2u + opc) : (2u + (opc >> 1));
            int64_t imm = sext((insn >> 15) & 0x7fu, 7) * (INT64_C(1) << scale);
            unsigned eb = 1u << scale;
            IrValue base = get_reg(b, rn, 1, 1);
            IrValue wb_addr = imm ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)imm)) : base;
            IrValue addr1 = (mode == 1) ? base : wb_addr;
            IrValue addr2 = ir_bin(b, IR_ADD, addr1, ir_const(b, IR_I64, eb));
            unsigned fl = mem_flags(rn);
            if (!V) {
                IrType mty = (opc == 2) ? IR_I64 : IR_I32;
                if (L) {
                    IrValue v1, v2;
                    if (opc == 2) {
                        // 64-bit LDP (e.g. objc_msgSend's `ldp x17, x9, [x13], #-16`): ARMv8.4
                        // FEAT_LSE2 guarantees 16-byte aligned LDP is single-copy atomic. Split
                        // 64-bit loads allow torn reads of lock-free pairs (e.g. ObjC bucket_t
                        // {imp, sel}, jumping to imp=0). Load as one IR_V128 (movdqu on x86-64).
                        IrValue pair = ir_load(b, IR_V128, addr1, fl);
                        v1 = ir_conv(b, IR_TRUNC, IR_I64, pair);
                        v2 = ir_conv(b, IR_TRUNC, IR_I64, ir_vec(b, IR_VUNPCKH, 3, pair, pair));
                    } else {
                        v1 = ir_load(b, mty, addr1, fl);
                        v2 = ir_load(b, mty, addr2, fl);
                    }
                    if (mode == 1 || mode == 3) put_reg(b, rn, 1, 1, wb_addr);
                    if (opc == 1) { // LDPSW
                        put_reg(b, rd, 1, 0, ir_conv(b, IR_SEXT, IR_I64, v1));
                        put_reg(b, rt2, 1, 0, ir_conv(b, IR_SEXT, IR_I64, v2));
                    } else {
                        put_reg(b, rd, opc == 2, 0, v1);
                        put_reg(b, rt2, opc == 2, 0, v2);
                    }
                } else {
                    IrValue v1 = get_reg(b, rd, opc == 2, 0);
                    IrValue v2 = get_reg(b, rt2, opc == 2, 0);
                    ir_put(b, AARCH64_SLOT_SCRATCH, v1);
                    ir_put(b, AARCH64_SLOT_SCRATCH + eb, v2);
                    ir_store_state(b, addr1, AARCH64_SLOT_SCRATCH, eb * 2u, IR_NONE, fl);
                    if (mode == 1 || mode == 3) put_reg(b, rn, 1, 1, wb_addr);
                }
            } else {
                IrType mty = opc == 0 ? IR_I32 : opc == 1 ? IR_I64 : IR_V128;
                if (L) {
                    IrValue v1 = ir_load(b, mty, addr1, fl);
                    IrValue v2 = ir_load(b, mty, addr2, fl);
                    if (mode == 1 || mode == 3) put_reg(b, rn, 1, 1, wb_addr);
                    put_vreg_scalar(b, rd, eb, v1);
                    put_vreg_scalar(b, rt2, eb, v2);
                } else {
                    IrValue v1 = ir_get(b, mty, AARCH64_SLOT_VREG(rd));
                    IrValue v2 = ir_get(b, mty, AARCH64_SLOT_VREG(rt2));
                    ir_put(b, AARCH64_SLOT_SCRATCH, v1);
                    ir_put(b, AARCH64_SLOT_SCRATCH + eb, v2);
                    ir_store_state(b, addr1, AARCH64_SLOT_SCRATCH, eb * 2u, IR_NONE, fl);
                    if (mode == 1 || mode == 3) put_reg(b, rn, 1, 1, wb_addr);
                }
            }
            return 0;
        }

        // 3d. LSE Atomics: LDADD/LDCLR/LDEOR/LDSET/SWP/CAS
        if ((insn & 0x3b200c00u) == 0x38200000u) {
            unsigned size = (insn >> 30) & 3u;
            unsigned opc = (insn >> 12) & 7u;
            unsigned o3 = (insn >> 15) & 1u;
            IrType mty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : size == 2 ? IR_I32 : IR_I64;
            IrValue addr = get_reg(b, rn, 1, 1);
            unsigned fl = mem_flags(rn);
            IrValue rs_v = get_reg(b, rm, size == 3, 0);
            if (size < 2) rs_v = ir_conv(b, IR_TRUNC, mty, rs_v);
            if (o3 == 0 && (opc == 0 || opc == 1 || opc == 2 || opc == 3)) {
                IrRmw rmw = opc == 0 ? IR_RMW_ADD : opc == 1 ? IR_RMW_AND : opc == 2 ? IR_RMW_XOR : IR_RMW_OR;
                if (opc == 1) rs_v = ir_un(b, IR_NOT, rs_v); // LDCLR = AND ~rs
                IrValue old = ir_rmw(b, rmw, addr, rs_v, fl);
                put_reg(b, rd, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, old) : old);
                return 0;
            }
            if (o3 == 1 && opc == 0) { // SWP
                IrValue old = ir_rmw(b, IR_RMW_XCHG, addr, rs_v, fl);
                put_reg(b, rd, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, old) : old);
                return 0;
            }
        }
        // CAS (8/16/32/64-bit): (insn & 0x3fa07c00) == 0x08a07c00
        if ((insn & 0x3fa07c00u) == 0x08a07c00u) {
            unsigned size = (insn >> 30) & 3u;
            IrType mty = size == 0 ? IR_I8 : size == 1 ? IR_I16 : size == 2 ? IR_I32 : IR_I64;
            IrValue addr = get_reg(b, rn, 1, 1);
            IrValue expected = get_reg(b, rm, size == 3, 0);
            IrValue repl = get_reg(b, rd, size == 3, 0);
            if (size < 2) {
                expected = ir_conv(b, IR_TRUNC, mty, expected);
                repl = ir_conv(b, IR_TRUNC, mty, repl);
            }
            IrValue old = ir_cmpxchg(b, addr, expected, repl, mem_flags(rn));
            put_reg(b, rm, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, old) : old);
            return 0;
        }
        // CASP (32-bit/64-bit pair): (insn & 0xbfa07c00) == 0x08207c00
        if ((insn & 0xbfa07c00u) == 0x08207c00u) {
            unsigned is64 = (insn >> 30) & 1u;
            unsigned rs = rm;
            unsigned rt = rd;
            IrValue addr = get_reg(b, rn, 1, 1);
            unsigned fl = mem_flags(rn);
            if (!is64) {
                IrValue elo = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rs, 0, 0));
                IrValue ehi = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, (rs + 1u) & 31u, 0, 0));
                IrValue exp64 = ir_bin(b, IR_OR, elo, ir_bin(b, IR_SHL, ehi, ir_const(b, IR_I64, 32)));
                IrValue rlo = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rt, 0, 0));
                IrValue rhi = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, (rt + 1u) & 31u, 0, 0));
                IrValue rep64 = ir_bin(b, IR_OR, rlo, ir_bin(b, IR_SHL, rhi, ir_const(b, IR_I64, 32)));
                IrValue old64 = ir_cmpxchg(b, addr, exp64, rep64, fl);
                put_reg(b, rs, 0, 0, ir_conv(b, IR_TRUNC, IR_I32, old64));
                put_reg(b, (rs + 1u) & 31u, 0, 0, ir_conv(b, IR_TRUNC, IR_I32, ir_bin(b, IR_SHR, old64, ir_const(b, IR_I64, 32))));
            } else {
                IrValue elo = get_reg(b, rs, 1, 0);
                IrValue ehi = get_reg(b, (rs + 1u) & 31u, 1, 0);
                IrValue rlo = get_reg(b, rt, 1, 0);
                IrValue rhi = get_reg(b, (rt + 1u) & 31u, 1, 0);
                IrValue exp = ir_vec(b, IR_VUNPCKL, 3, ir_conv(b, IR_ZEXT, IR_V128, elo),
                                     ir_conv(b, IR_ZEXT, IR_V128, ehi));
                IrValue rep = ir_vec(b, IR_VUNPCKL, 3, ir_conv(b, IR_ZEXT, IR_V128, rlo),
                                     ir_conv(b, IR_ZEXT, IR_V128, rhi));
                IrValue old = ir_cmpxchg(b, addr, exp, rep, fl);
                put_reg(b, rs, 1, 0, ir_conv(b, IR_TRUNC, IR_I64, old));
                put_reg(b, (rs + 1u) & 31u, 1, 0,
                        ir_conv(b, IR_TRUNC, IR_I64, ir_vec(b, IR_VUNPCKH, 3, old, old)));
            }
            return 0;
        }

        // 3e. Load/Store Register (unsigned offset, unscaled imm9, pre/post-index, register offset)
        if ((insn & 0x3b000000u) == 0x39000000u || (insn & 0x3b200000u) == 0x38000000u ||
            (insn & 0x3b200c00u) == 0x38200800u) {
            unsigned size = (insn >> 30) & 3u;
            unsigned V = (insn >> 26) & 1u;
            unsigned opc = (insn >> 22) & 3u;
            if (!V && size == 3 && opc == 2) return 0; // PRFM -> NOP
            unsigned scale = size;
            if (V && (opc & 2u)) scale = 4u; // 128-bit Q load/store
            unsigned eb = 1u << scale;
            IrValue base = get_reg(b, rn, 1, 1);
            IrValue addr = base;
            IrValue wb_addr = IR_NONE;
            int do_wb = 0;

            if ((insn & 0x3b000000u) == 0x39000000u) {
                // Unsigned offset
                uint64_t off = ((uint64_t)((insn >> 10) & 0xfffu)) << scale;
                if (off) addr = ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, off));
            } else if ((insn & 0x3b200c00u) == 0x38200800u) {
                // Register offset
                unsigned option = (insn >> 13) & 7u;
                unsigned S = (insn >> 12) & 1u;
                IrValue off = extend_reg(b, 1, option, S ? scale : 0u, get_reg(b, rm, 1, 0));
                addr = ir_bin(b, IR_ADD, base, off);
            } else {
                // Imm9: 0=unscaled (LDUR/STUR), 1=post-index, 3=pre-index
                unsigned idx_mode = (insn >> 10) & 3u;
                int64_t imm9 = sext((insn >> 12) & 0x1ffu, 9);
                wb_addr = imm9 ? ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, (uint64_t)imm9)) : base;
                if (idx_mode == 1) {
                    addr = base;
                    do_wb = 1;
                } else if (idx_mode == 3) {
                    addr = wb_addr;
                    do_wb = 1;
                } else {
                    addr = wb_addr;
                }
            }

            unsigned fl = mem_flags(rn);
            IrType mty = eb == 1 ? IR_I8 : eb == 2 ? IR_I16 : eb == 4 ? IR_I32 : eb == 8 ? IR_I64 : IR_V128;
            if (!V) {
                if (opc == 0) { // STR
                    IrValue v = get_reg(b, rd, size == 3, 0);
                    if (size < 2) v = ir_conv(b, IR_TRUNC, mty, v);
                    ir_store(b, addr, v, fl);
                    if (do_wb) put_reg(b, rn, 1, 1, wb_addr);
                } else { // LDR / LDRS
                    IrValue v = ir_load(b, mty, addr, fl);
                    if (do_wb) put_reg(b, rn, 1, 1, wb_addr);
                    if (opc == 1) { // unsigned load
                        put_reg(b, rd, size == 3, 0, size < 2 ? ir_conv(b, IR_ZEXT, IR_I32, v) : v);
                    } else if (opc == 2) { // signed -> 64-bit
                        put_reg(b, rd, 1, 0, ir_conv(b, IR_SEXT, IR_I64, v));
                    } else { // signed -> 32-bit
                        put_reg(b, rd, 0, 0, ir_conv(b, IR_SEXT, IR_I32, v));
                    }
                }
            } else {
                unsigned is_load = opc & 1u;
                if (is_load) {
                    IrValue v = ir_load(b, mty, addr, fl);
                    if (do_wb) put_reg(b, rn, 1, 1, wb_addr);
                    put_vreg_scalar(b, rd, eb, v);
                } else {
                    IrValue v = ir_get(b, mty, AARCH64_SLOT_VREG(rd));
                    ir_store(b, addr, v, fl);
                    if (do_wb) put_reg(b, rn, 1, 1, wb_addr);
                }
            }
            return 0;
        }

        // 3f. AdvSIMD load/store multiple structures (LD1..LD4 / ST1..ST4, no-offset & post-index)
        if ((insn & 0xbfbf0000u) == 0x0c000000u || (insn & 0xbfa00000u) == 0x0c800000u) {
            unsigned q = (insn >> 30) & 1u;
            unsigned post = (insn >> 23) & 1u;
            unsigned opcode = (insn >> 12) & 0xfu;
            unsigned size = (insn >> 10) & 3u;
            AArch64StructRegs regs = {.bytes = q ? 16u : 8u, .zero_hi = !q};
            for (unsigned r = 0; r < 4; ++r) regs.slot[r] = AARCH64_SLOT_VREG((rd + r) & 31u);
            unsigned nregs = aarch64_struct_multiple_regs(opcode, size, q);
            if (nregs) {
                IrValue base = get_reg(b, rn, 1, 1);
                IrValue wb_addr = IR_NONE;
                if (post) {
                    IrValue inc = (rm == 31) ? ir_const(b, IR_I64, (uint64_t)nregs * regs.bytes) : get_reg(b, rm, 1, 0);
                    wb_addr = ir_bin(b, IR_ADD, base, inc);
                }
                aarch64_lift_struct_multiple(b, (insn >> 22) & 1u, opcode, size, base, mem_flags(rn), &regs);
                if (post) put_reg(b, rn, 1, 1, wb_addr);
                return 0;
            }
        }

        // 3g. AdvSIMD load single structure and replicate to all lanes (LD1R..LD4R, no-offset & post-index)
        // (L = 1, opcode 11x, S = 0; R and opcode<0> give the number of registers.)
        if ((insn & 0xbfdfd000u) == 0x0d40c000u || (insn & 0xbfc0d000u) == 0x0dc0c000u) {
            unsigned q = (insn >> 30) & 1u;
            unsigned post = (insn >> 23) & 1u;
            unsigned R = (insn >> 21) & 1u;
            unsigned size = (insn >> 10) & 3u;
            unsigned nregs = (((insn >> 13) & 1u) << 1) + R + 1u; // 1..4
            AArch64StructRegs regs = {.bytes = q ? 16u : 8u, .zero_hi = !q};
            for (unsigned r = 0; r < 4; ++r) regs.slot[r] = AARCH64_SLOT_VREG((rd + r) & 31u);
            IrValue base = get_reg(b, rn, 1, 1);
            IrValue wb_addr = IR_NONE;
            if (post) {
                IrValue inc = (rm == 31) ? ir_const(b, IR_I64, (uint64_t)nregs << size) : get_reg(b, rm, 1, 0);
                wb_addr = ir_bin(b, IR_ADD, base, inc);
            }
            aarch64_lift_struct_replicate(b, nregs, size, base, mem_flags(rn), &regs);
            if (post) put_reg(b, rn, 1, 1, wb_addr);
            return 0;
        }

        // 3h. AdvSIMD load/store single structure to/from one lane (LD1..LD4 / ST1..ST4, no-offset & post-index)
        if ((insn & 0xbf9f0000u) == 0x0d000000u || (insn & 0xbf800000u) == 0x0d800000u) {
            unsigned opcode = (insn >> 13) & 7u;
            unsigned op_hi = (opcode >> 1) & 3u;
            if (op_hi <= 2u) {
                unsigned q = (insn >> 30) & 1u;
                unsigned post = (insn >> 23) & 1u;
                unsigned R = (insn >> 21) & 1u;
                unsigned S = (insn >> 12) & 1u;
                unsigned size = (insn >> 10) & 3u;
                unsigned nregs = ((opcode & 1u) << 1) + R + 1u;
                unsigned eb = 0, lane = 0;
                int valid = 0;
                if (op_hi == 0u) {
                    eb = 1u; lane = (q << 3) | (S << 2) | size; valid = 1;
                } else if (op_hi == 1u && (size & 1u) == 0u) {
                    eb = 2u; lane = (q << 2) | (S << 1) | (size >> 1); valid = 1;
                } else if (op_hi == 2u && size == 0u) {
                    eb = 4u; lane = (q << 1) | S; valid = 1;
                } else if (op_hi == 2u && size == 1u && S == 0u) {
                    eb = 8u; lane = q; valid = 1;
                }
                if (valid) {
                    AArch64StructRegs regs = {.bytes = 16u};
                    for (unsigned r = 0; r < 4; ++r) regs.slot[r] = AARCH64_SLOT_VREG((rd + r) & 31u);
                    IrValue base = get_reg(b, rn, 1, 1);
                    IrValue wb_addr = IR_NONE;
                    if (post) {
                        IrValue inc = (rm == 31) ? ir_const(b, IR_I64, (uint64_t)nregs * eb) : get_reg(b, rm, 1, 0);
                        wb_addr = ir_bin(b, IR_ADD, base, inc);
                    }
                    aarch64_lift_struct_lane(b, (insn >> 22) & 1u, nregs, eb, lane, base, mem_flags(rn), &regs);
                    if (post) put_reg(b, rn, 1, 1, wb_addr);
                    return 0;
                }
            }
        }
    }

    // 4. Data Processing -- Register (bits [27:25] == 101)
    if (((insn >> 25) & 7u) == 5u) {
        unsigned op0 = (insn >> 30) & 1u;
        unsigned op1 = (insn >> 28) & 1u;
        unsigned op2 = (insn >> 21) & 0xfu;
        // 4a. Logical (shifted register)
        if (op1 == 0 && (op2 & 8u) == 0) {
            unsigned opc = (insn >> 29) & 3u;
            unsigned N = (insn >> 21) & 1u;
            unsigned shift_type = (insn >> 22) & 3u;
            unsigned imm6 = (insn >> 10) & 0x3fu;
            IrValue lhs = get_reg(b, rn, sf, 0);
            IrValue rhs = shift_val(b, sf, shift_type, get_reg(b, rm, sf, 0), imm6);
            if (N) rhs = ir_un(b, IR_NOT, rhs);
            IrOpcode iop = (opc == 0 || opc == 3) ? IR_AND : (opc == 1 ? IR_OR : IR_XOR);
            IrValue res = ir_bin(b, iop, lhs, rhs);
            if (opc == 3) set_nz_flags(b, sf, res, fh);
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
        // 4b. Add/Subtract (shifted register)
        if (op1 == 0 && (op2 & 9u) == 8u) {
            unsigned is_sub = op0;
            unsigned set_flags = (insn >> 29) & 1u;
            unsigned shift_type = (insn >> 22) & 3u;
            unsigned imm6 = (insn >> 10) & 0x3fu;
            IrValue lhs = get_reg(b, rn, sf, 0);
            IrValue rhs = shift_val(b, sf, shift_type, get_reg(b, rm, sf, 0), imm6);
            IrValue res = emit_addsub(b, sf, (int)is_sub, (int)set_flags, lhs, rhs, IR_NONE, fh);
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
        // 4c. Add/Subtract (extended register)
        if (op1 == 0 && (op2 & 9u) == 9u) {
            unsigned is_sub = op0;
            unsigned set_flags = (insn >> 29) & 1u;
            unsigned option = (insn >> 13) & 7u;
            unsigned imm3 = (insn >> 10) & 7u;
            IrValue lhs = get_reg(b, rn, sf, 1);
            IrValue rhs = extend_reg(b, sf, option, imm3, get_reg(b, rm, 1, 0));
            IrValue res = emit_addsub(b, sf, (int)is_sub, (int)set_flags, lhs, rhs, IR_NONE, fh);
            put_reg(b, rd, sf, !set_flags, res);
            return 0;
        }
        // 4d. Add/Subtract with carry: ADC, ADCS, SBC, SBCS
        if (op1 == 1 && op2 == 0 && ((insn >> 10) & 0x3fu) == 0) {
            unsigned is_sub = op0;
            unsigned set_flags = (insn >> 29) & 1u;
            IrValue lhs = get_reg(b, rn, sf, 0);
            IrValue rhs = get_reg(b, rm, sf, 0);
            IrValue res = emit_addsub(b, sf, (int)is_sub, (int)set_flags, lhs, rhs,
                                      ir_get(b, IR_I32, AARCH64_SLOT_C), fh);
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
        // 4e. Conditional compare (register / immediate): CCMN, CCMP
        if (op1 == 1 && op2 == 2 && ((insn >> 10) & 1u) == 0) {
            unsigned is_sub = op0;
            unsigned is_imm = (insn >> 11) & 1u;
            unsigned cond = (insn >> 12) & 0xfu;
            unsigned nzcv = insn & 0xfu;
            IrValue take = eval_cond(b, cond, fh);
            IrValue lhs = get_reg(b, rn, sf, 0);
            IrValue rhs = is_imm ? ir_const(b, gpr_ty(sf), rm) : get_reg(b, rm, sf, 0);
            IrType ty = gpr_ty(sf);
            IrValue zero = ir_const(b, ty, 0);
            IrValue op2v = is_sub ? ir_un(b, IR_NOT, rhs) : rhs;
            IrValue sum1 = ir_bin(b, IR_ADD, lhs, op2v);
            IrValue res = is_sub ? ir_bin(b, IR_ADD, sum1, ir_const(b, ty, 1)) : sum1;
            IrValue fn = ir_cmp(b, IR_LTS, res, zero);
            IrValue fz = ir_cmp(b, IR_EQ, res, zero);
            IrValue fc = is_sub ? ir_cmp(b, IR_LEU, rhs, lhs) : ir_cmp(b, IR_LTU, res, lhs);
            IrValue fv = ir_cmp(b, IR_LTS,
                                ir_bin(b, IR_AND, ir_bin(b, IR_XOR, lhs, res), ir_bin(b, IR_XOR, op2v, res)),
                                zero);
            ir_put(b, AARCH64_SLOT_N, ir_select(b, take, fn, ir_const(b, IR_I32, (nzcv >> 3) & 1u)));
            ir_put(b, AARCH64_SLOT_Z, ir_select(b, take, fz, ir_const(b, IR_I32, (nzcv >> 2) & 1u)));
            ir_put(b, AARCH64_SLOT_C, ir_select(b, take, fc, ir_const(b, IR_I32, (nzcv >> 1) & 1u)));
            ir_put(b, AARCH64_SLOT_V, ir_select(b, take, fv, ir_const(b, IR_I32, nzcv & 1u)));
            if (fh) fh->kind = FH_NONE;
            return 0;
        }
        // 4f. Conditional select: CSEL, CSINC, CSINV, CSNEG
        if (op1 == 1 && op2 == 4) {
            unsigned cond = (insn >> 12) & 0xfu;
            unsigned o2 = (insn >> 10) & 3u;
            IrType ty = gpr_ty(sf);
            IrValue take = eval_cond(b, cond, fh);
            IrValue vn = get_reg(b, rn, sf, 0);
            IrValue vm = get_reg(b, rm, sf, 0);
            if (op0) vm = ir_un(b, IR_NOT, vm);
            if (o2 == 1) vm = ir_bin(b, IR_ADD, vm, ir_const(b, ty, 1));
            put_reg(b, rd, sf, 0, ir_select(b, take, vn, vm));
            return 0;
        }
        // 4g. Data-processing (2 source): UDIV, SDIV, LSLV, LSRV, ASRV, RORV, CRC32*, CRC32C*
        if (op1 == 1 && op2 == 6 && op0 == 0) {
            unsigned opcode = (insn >> 10) & 0x3fu;
            if ((opcode & 0x38u) == 0x10u) { // CRC32 (C = opcode bit 2, sz = bits 1:0; X with sf only)
                unsigned sz = opcode & 3u;
                if ((sz == 3u) != (sf != 0)) {
                    ir_term_trap(b, IR_TRAP_UNIMPLEMENTED, pc, insn);
                    return 1;
                }
                IrValue crc = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rn, 0, 0));
                IrValue data = sf ? get_reg(b, rm, 1, 0) : ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rm, 0, 0));
                IrValue value = ir_call(b, aarch64_ir_helpers[AARCH64_HELPER_CRC32], IR_I64, crc, data,
                                        ir_const(b, IR_I64, sz | (opcode & 4u)));
                put_reg(b, rd, 0, 0, ir_conv(b, IR_TRUNC, IR_I32, value));
                return 0;
            }
            IrValue vn = get_reg(b, rn, sf, 0);
            IrValue vm = get_reg(b, rm, sf, 0);
            IrOpcode iop;
            switch (opcode) {
            case 2: iop = IR_UDIV; break;
            case 3: iop = IR_SDIV; break;
            case 8: iop = IR_SHL; break;
            case 9: iop = IR_SHR; break;
            case 10: iop = IR_SAR; break;
            case 11: iop = IR_ROR; break;
            default: ir_term_trap(b, IR_TRAP_UNIMPLEMENTED, pc, insn); return 1;
            }
            put_reg(b, rd, sf, 0, ir_bin(b, iop, vn, vm));
            return 0;
        }
        // 4h. Data-processing (1 source): RBIT, REV16, REV32, REV, CLZ, CLS
        if (op1 == 1 && op2 == 6 && op0 == 1 && rm == 0) {
            unsigned opcode = (insn >> 10) & 0x3fu;
            IrType ty = gpr_ty(sf);
            IrValue vn = get_reg(b, rn, sf, 0);
            IrValue res;
            if (opcode == 4) { // CLZ
                res = ir_un(b, IR_CLZ, vn);
            } else if (opcode == 5) { // CLS = CLZ(vn ^ (vn >>s 1)) - 1
                IrValue x = ir_bin(b, IR_XOR, vn, ir_bin(b, IR_SAR, vn, ir_const(b, ty, 1)));
                res = ir_bin(b, IR_SUB, ir_un(b, IR_CLZ, x), ir_const(b, ty, 1));
            } else if ((opcode == 2 && !sf) || (opcode == 3 && sf)) { // REV (32 or 64)
                res = ir_un(b, IR_BSWAP, vn);
            } else if (opcode == 2 && sf) { // REV32 (64-bit: swap bytes in each 32-bit half)
                IrValue lo = ir_conv(b, IR_ZEXT, IR_I64, ir_un(b, IR_BSWAP, ir_conv(b, IR_TRUNC, IR_I32, vn)));
                IrValue hi = ir_conv(b, IR_ZEXT, IR_I64,
                                     ir_un(b, IR_BSWAP, ir_conv(b, IR_TRUNC, IR_I32, ir_bin(b, IR_SHR, vn, ir_const(b, IR_I64, 32)))));
                res = ir_bin(b, IR_OR, lo, ir_bin(b, IR_SHL, hi, ir_const(b, IR_I64, 32)));
            } else if (opcode == 1) { // REV16
                uint64_t m = sf ? UINT64_C(0x00ff00ff00ff00ff) : 0x00ff00ffu;
                IrValue a = ir_bin(b, IR_SHL, ir_bin(b, IR_AND, vn, ir_const(b, ty, m)), ir_const(b, ty, 8));
                IrValue c = ir_bin(b, IR_AND, ir_bin(b, IR_SHR, vn, ir_const(b, ty, 8)), ir_const(b, ty, m));
                res = ir_bin(b, IR_OR, a, c);
            } else if (opcode == 0) { // RBIT
                IrValue x = ir_un(b, IR_BSWAP, vn);
                uint64_t m4 = sf ? UINT64_C(0x0f0f0f0f0f0f0f0f) : 0x0f0f0f0fu;
                uint64_t m2 = sf ? UINT64_C(0x3333333333333333) : 0x33333333u;
                uint64_t m1 = sf ? UINT64_C(0x5555555555555555) : 0x55555555u;
                x = ir_bin(b, IR_OR, ir_bin(b, IR_SHL, ir_bin(b, IR_AND, x, ir_const(b, ty, m4)), ir_const(b, ty, 4)),
                           ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, ty, 4)), ir_const(b, ty, m4)));
                x = ir_bin(b, IR_OR, ir_bin(b, IR_SHL, ir_bin(b, IR_AND, x, ir_const(b, ty, m2)), ir_const(b, ty, 2)),
                           ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, ty, 2)), ir_const(b, ty, m2)));
                res = ir_bin(b, IR_OR, ir_bin(b, IR_SHL, ir_bin(b, IR_AND, x, ir_const(b, ty, m1)), ir_const(b, ty, 1)),
                             ir_bin(b, IR_AND, ir_bin(b, IR_SHR, x, ir_const(b, ty, 1)), ir_const(b, ty, m1)));
            } else {
                ir_term_trap(b, IR_TRAP_UNIMPLEMENTED, pc, insn);
                return 1;
            }
            put_reg(b, rd, sf, 0, res);
            return 0;
        }
        // 4i. Data-processing (3 source): MADD, MSUB, SMADDL, SMSUBL, SMULH, UMADDL, UMSUBL, UMULH
        if (op1 == 1 && (op2 & 8u) != 0) {
            unsigned op31 = op2 & 7u;
            unsigned o0 = (insn >> 15) & 1u;
            if (op31 == 0) { // MADD / MSUB
                IrValue prod = ir_bin(b, IR_MUL, get_reg(b, rn, sf, 0), get_reg(b, rm, sf, 0));
                IrValue va = get_reg(b, ra, sf, 0);
                IrValue res = ir_bin(b, o0 ? IR_SUB : IR_ADD, va, prod);
                put_reg(b, rd, sf, 0, res);
                return 0;
            }
            if (sf && (op31 == 1 || op31 == 5)) { // SMADDL/SMSUBL (1), UMADDL/UMSUBL (5)
                IrOpcode ext = (op31 == 1) ? IR_SEXT : IR_ZEXT;
                IrValue vn = ir_conv(b, ext, IR_I64, get_reg(b, rn, 0, 0));
                IrValue vm = ir_conv(b, ext, IR_I64, get_reg(b, rm, 0, 0));
                IrValue prod = ir_bin(b, IR_MUL, vn, vm);
                IrValue va = get_reg(b, ra, 1, 0);
                put_reg(b, rd, 1, 0, ir_bin(b, o0 ? IR_SUB : IR_ADD, va, prod));
                return 0;
            }
            if (sf && (op31 == 2 || op31 == 6)) { // SMULH (2) / UMULH (6)
                IrValue res = ir_bin(b, op31 == 2 ? IR_SMULH : IR_UMULH, get_reg(b, rn, 1, 0), get_reg(b, rm, 1, 0));
                put_reg(b, rd, 1, 0, res);
                return 0;
            }
        }
    }

    // 5. Scalar Floating-Point & AdvSIMD (bits [27:25] == 111)
    if (((insn >> 25) & 7u) == 7u) {
        unsigned ftype = (insn >> 22) & 3u;
        // The scalar forms below need M = 0 and S = 0 (bits 31 and 29; bit 31 is sf in the
        // conversions); what they do not take goes to the helper, which refuses the unallocated.
        // 5a. Scalar FP 2-source: FMUL/FDIV/FADD/FSUB (ftype 0=S, 1=D)
        if ((insn & 0xff200c00u) == 0x1e200800u && ftype <= 1) {
            unsigned opcode = (insn >> 12) & 0xfu;
            IrType ty = ftype == 0 ? IR_I32 : IR_I64;
            unsigned eb = ftype == 0 ? 4u : 8u;
            IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, ty, AARCH64_SLOT_VREG(rm));
            IrOpcode iop = IR_NOP;
            if (opcode == 0) iop = IR_FMUL;
            else if (opcode == 1) iop = IR_FDIV;
            else if (opcode == 2) iop = IR_FADD;
            else if (opcode == 3) iop = IR_FSUB;
            if (iop != IR_NOP) {
                put_vreg_scalar(b, rd, eb, ir_bin(b, iop, vn, vm));
                return 0;
            }
            if (opcode >= 4 && opcode <= 8) { // FMAX, FMIN, FMAXNM, FMINNM, FNMUL
                return emit_checked_helper(b, pc, AARCH64_HELPER_FP_OP, insn, features);
            }
        }
        // 5b. Scalar FP 1-source: FMOV, FABS, FNEG, FSQRT, FCVT (S<->D), FRINT*
        if ((insn & 0xff207c00u) == 0x1e204000u && ftype <= 1) {
            unsigned opcode = (insn >> 15) & 0x3fu;
            IrType ty = ftype == 0 ? IR_I32 : IR_I64;
            unsigned eb = ftype == 0 ? 4u : 8u;
            IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
            if (opcode == 0) { // FMOV
                put_vreg_scalar(b, rd, eb, vn);
                return 0;
            }
            if (opcode == 1) { // FABS
                uint64_t mask = ftype == 0 ? 0x7fffffffu : UINT64_C(0x7fffffffffffffff);
                put_vreg_scalar(b, rd, eb, ir_bin(b, IR_AND, vn, ir_const(b, ty, mask)));
                return 0;
            }
            if (opcode == 2) { // FNEG
                uint64_t bit = ftype == 0 ? 0x80000000u : UINT64_C(0x8000000000000000);
                put_vreg_scalar(b, rd, eb, ir_bin(b, IR_XOR, vn, ir_const(b, ty, bit)));
                return 0;
            }
            if (opcode == 3) { // FSQRT
                put_vreg_scalar(b, rd, eb, ir_un(b, IR_FSQRT, vn));
                return 0;
            }
            if (opcode == 4 && ftype == 1) { // FCVT Sd, Dn
                put_vreg_scalar(b, rd, 4, ir_conv(b, IR_FCVT, IR_I32, vn));
                return 0;
            }
            if (opcode == 5 && ftype == 0) { // FCVT Dd, Sn
                put_vreg_scalar(b, rd, 8, ir_conv(b, IR_FCVT, IR_I64, vn));
                return 0;
            }
            if (opcode == 7 || (opcode >= 8 && opcode <= 15)) { // FCVT Hd, Sn/Dn or FRINT*
                return emit_checked_helper(b, pc, AARCH64_HELPER_FP_OP, insn, features);
            }
        }
        // 5c. Scalar FP compare: FCMP / FCMPE (reg or #0.0)
        if ((insn & 0xff20fc07u) == 0x1e202000u && ftype <= 1) {
            unsigned is_zero = (insn >> 3) & 1u;
            IrType ty = ftype == 0 ? IR_I32 : IR_I64;
            IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
            IrValue vm = is_zero ? ir_const(b, ty, 0) : ir_get(b, ty, AARCH64_SLOT_VREG(rm));
            IrValue eq = ir_cmp(b, IR_FEQ, vn, vm);
            IrValue lt = ir_cmp(b, IR_FLT, vn, vm);
            IrValue gt = ir_cmp(b, IR_FLT, vm, vn);
            IrValue ord = ir_bin(b, IR_OR, eq, ir_bin(b, IR_OR, lt, gt));
            IrValue unord = ir_bin(b, IR_XOR, ord, ir_const(b, IR_I32, 1));
            // ARMv8 FCMP NZCV: eq->0110, lt->1000, gt->0010, unord->0011
            ir_put(b, AARCH64_SLOT_N, lt);
            ir_put(b, AARCH64_SLOT_Z, eq);
            ir_put(b, AARCH64_SLOT_C, ir_bin(b, IR_XOR, lt, ir_const(b, IR_I32, 1)));
            ir_put(b, AARCH64_SLOT_V, unord);
            if (fh) fh->kind = FH_NONE;
            return 0;
        }
        // 5c2. Scalar FP conditional compare: FCCMP / FCCMPE
        if ((insn & 0xff200c00u) == 0x1e200400u && ftype <= 1) {
            unsigned cond = (insn >> 12) & 0xfu;
            unsigned nzcv = insn & 0xfu;
            IrValue take = eval_cond(b, cond, fh);
            IrType ty = ftype == 0 ? IR_I32 : IR_I64;
            IrValue vn = ir_get(b, ty, AARCH64_SLOT_VREG(rn));
            IrValue vm = ir_get(b, ty, AARCH64_SLOT_VREG(rm));
            IrValue eq = ir_cmp(b, IR_FEQ, vn, vm);
            IrValue lt = ir_cmp(b, IR_FLT, vn, vm);
            IrValue gt = ir_cmp(b, IR_FLT, vm, vn);
            IrValue ord = ir_bin(b, IR_OR, eq, ir_bin(b, IR_OR, lt, gt));
            IrValue unord = ir_bin(b, IR_XOR, ord, ir_const(b, IR_I32, 1));
            IrValue cflag = ir_bin(b, IR_XOR, lt, ir_const(b, IR_I32, 1));
            ir_put(b, AARCH64_SLOT_N, ir_select(b, take, lt, ir_const(b, IR_I32, (nzcv >> 3) & 1u)));
            ir_put(b, AARCH64_SLOT_Z, ir_select(b, take, eq, ir_const(b, IR_I32, (nzcv >> 2) & 1u)));
            ir_put(b, AARCH64_SLOT_C, ir_select(b, take, cflag, ir_const(b, IR_I32, (nzcv >> 1) & 1u)));
            ir_put(b, AARCH64_SLOT_V, ir_select(b, take, unord, ir_const(b, IR_I32, nzcv & 1u)));
            if (fh) fh->kind = FH_NONE;
            return 0;
        }
        // 5d. Scalar FP conditional select: FCSEL
        if ((insn & 0xff200c00u) == 0x1e200c00u && ftype <= 1) {
            unsigned cond = (insn >> 12) & 0xfu;
            IrType ty = ftype == 0 ? IR_I32 : IR_I64;
            unsigned eb = ftype == 0 ? 4u : 8u;
            IrValue res = ir_select(b, eval_cond(b, cond, fh), ir_get(b, ty, AARCH64_SLOT_VREG(rn)),
                                    ir_get(b, ty, AARCH64_SLOT_VREG(rm)));
            put_vreg_scalar(b, rd, eb, res);
            return 0;
        }
        // 5e. Scalar FP immediate: FMOV Sd/Dd, #imm8
        if ((insn & 0xff201fe0u) == 0x1e201000u && ftype <= 1) {
            unsigned imm8 = (insn >> 13) & 0xffu;
            uint64_t sign = (imm8 >> 7) & 1u;
            uint64_t exp_b = (imm8 >> 6) & 1u;
            uint64_t exp_rest = (imm8 >> 4) & 3u;
            uint64_t frac = imm8 & 0xfu;
            if (ftype == 0) {
                uint32_t exp = (uint32_t)(((!exp_b) << 7) | (exp_b ? 0x7cu : 0x00u) | exp_rest);
                uint32_t bits = (uint32_t)((sign << 31) | (exp << 23) | (frac << 19));
                put_vreg_scalar(b, rd, 4, ir_const(b, IR_I32, bits));
            } else {
                uint64_t exp = ((!exp_b) << 10) | (exp_b ? 0x3fcu : 0x000u) | exp_rest;
                uint64_t bits = (sign << 63) | (exp << 52) | (frac << 48);
                put_vreg_scalar(b, rd, 8, ir_const(b, IR_I64, bits));
            }
            return 0;
        }
        // 5f. Conversion between FP and integer: FMOV (GPR<->FP), SCVTF, UCVTF, FCVT*
        if ((insn & 0x7f20fc00u) == 0x1e200000u) {
            unsigned rmode = (insn >> 19) & 3u;
            unsigned opcode = (insn >> 16) & 7u;
            if (opcode == 6 && rmode == 0 && ftype <= 1 && sf == ftype) { // FMOV Wd/Xd, Sn/Dn
                IrType ty = ftype == 0 ? IR_I32 : IR_I64;
                put_reg(b, rd, sf, 0, ir_get(b, ty, AARCH64_SLOT_VREG(rn)));
                return 0;
            }
            if (opcode == 7 && rmode == 0 && ftype <= 1 && sf == ftype) { // FMOV Sd/Dd, Wn/Xn
                put_vreg_scalar(b, rd, ftype == 0 ? 4u : 8u, get_reg(b, rn, sf, 0));
                return 0;
            }
            if (opcode == 6 && rmode == 1 && ftype == 2 && sf) { // FMOV Xd, Vn.D[1]
                put_reg(b, rd, 1, 0, ir_get(b, IR_I64, AARCH64_SLOT_VREG(rn) + 8u));
                return 0;
            }
            if (opcode == 7 && rmode == 1 && ftype == 2 && sf) { // FMOV Vd.D[1], Xn
                ir_put(b, AARCH64_SLOT_VREG(rd) + 8u, get_reg(b, rn, 1, 0));
                return 0;
            }
            if (opcode == 2 && rmode == 0 && ftype <= 1) { // SCVTF
                put_vreg_scalar(b, rd, ftype == 0 ? 4u : 8u,
                                ir_conv(b, IR_SITOF, ftype == 0 ? IR_I32 : IR_I64, get_reg(b, rn, sf, 0)));
                return 0;
            }
            if (opcode == 3 && rmode == 0 && ftype <= 1 && !sf) { // UCVTF Sd/Dd, Wn (zero-extend to i64 >= 0 -> SITOF)
                IrValue z = ir_conv(b, IR_ZEXT, IR_I64, get_reg(b, rn, 0, 0));
                put_vreg_scalar(b, rd, ftype == 0 ? 4u : 8u, ir_conv(b, IR_SITOF, ftype == 0 ? IR_I32 : IR_I64, z));
                return 0;
            }
            if (opcode == 0 && rmode == 3 && ftype <= 1) { // FCVTZS
                IrType fty = ftype == 0 ? IR_I32 : IR_I64;
                put_reg(b, rd, sf, 0, ir_conv(b, IR_FTOSI, gpr_ty(sf), ir_get(b, fty, AARCH64_SLOT_VREG(rn))));
                return 0;
            }
            if (fh) fh->kind = FH_NONE;
            return emit_checked_helper(b, pc, AARCH64_HELPER_FP_OP, insn, features);
        }
        // 5g. Scalar FP 3-source: FMADD/FMSUB/FNMADD/FNMSUB
        if ((insn & 0xff000000u) == 0x1f000000u && ftype <= 1) {
            return emit_checked_helper(b, pc, AARCH64_HELPER_FP_OP, insn, features);
        }
        // 5g2. Scalar FP16 (ftype == 3): FMOV/FADD/FSUB/FMUL/FDIV/FCVT/FCMP/FCSEL/FMADD/int<->H
        if ((insn & 0x5e000000u) == 0x1e000000u && ftype == 3) {
            // FP16 FCMP/FCMPE/FCCMP/FCCMPE update NZCV inside the helper; drop any superblock flag hint.
            if (fh) fh->kind = FH_NONE;
            return emit_checked_helper(b, pc, AARCH64_HELPER_FP_OP, insn, features);
        }
        // 5h. AdvSIMD vector operations -> native IR_V128/lane fast path, else AARCH64_HELPER_SIMD_OP
        return aarch64_lift_simd(b, pc, insn, aarch64_ir_helpers[AARCH64_HELPER_SIMD_OP], features);
    }

    ir_term_trap(b, IR_TRAP_UNIMPLEMENTED, pc, insn);
    return 1;
}

int aarch64_lift_block(IrBlock *b, uint64_t pc, const AArch64LiftSource *src, const AArch64LiftOptions *options) {
    unsigned max_insns = (options && options->max_insns) ? options->max_insns : AARCH64_LIFT_MAX_INSNS;
    int superblock = options ? options->superblock : 0;
    int stop_at_call = options ? options->stop_at_call : 0;
    const IrCuts *cuts = options ? options->cuts : NULL;
    int no_opt = options ? options->no_optimize : 0;
    int darwin = options ? options->darwin : 0;

    ir_block_reset(b, pc);
    // Every address this front end derives from the PC is an IR_CONST_PC constant or one the block
    // holds relative to its pc (a branch's target, a return address, a literal's address).
    b->relocatable = 1;
    b->nranges = 1;
    b->ranges[0].pc = pc;
    b->ranges[0].len = 0;

    uint64_t cur = pc;
    uint64_t inline_lr = 0;
    FlagHint fh = {.kind = FH_NONE};
    for (unsigned count = 0; count < max_insns; ++count) {
        if ((cur & 3u) != 0) {
            ir_begin_insn(b, cur);
            ir_term_trap(b, IR_TRAP_ILLEGAL, cur, 0);
            break;
        }
        unsigned char raw[4];
        size_t got = src->fetch(src->ctx, cur, raw, 4);
        if (got < 4) {
            if (count == 0) {
                ir_begin_insn(b, cur);
                ir_term_trap(b, IR_TRAP_FETCH, cur, cur + got);
            } else {
                ir_term_jump(b, cur);
            }
            break;
        }
        uint32_t insn;
        memcpy(&insn, raw, 4);
        ir_begin_insn(b, cur);

        // Track lifted code ranges (for cache invalidation / write-watch).
        uint32_t ri = b->nranges - 1u;
        if (cur == b->ranges[ri].pc + b->ranges[ri].len) {
            b->ranges[ri].len += 4u;
        } else if (b->nranges < IR_BLOCK_RANGES) {
            b->ranges[b->nranges].pc = cur;
            b->ranges[b->nranges].len = 4u;
            b->nranges++;
        } else {
            ir_term_jump(b, cur);
            break;
        }

        uint64_t next_pc = cur + 4u;
        uint32_t op_start = b->nops;
        uint64_t prev_lr = inline_lr;
        int res = lift_insn(b, cur, insn, superblock && b->nranges < IR_BLOCK_RANGES, stop_at_call, cuts,
                            darwin, &next_pc, &fh, &inline_lr);
        // Invalidate inline_lr if any non-BL instruction wrote X30 or called a state-writing helper.
        if (prev_lr && inline_lr == prev_lr) {
            for (uint32_t oi = op_start; oi < b->nops; ++oi) {
                const IrOp *op = &b->ops[oi];
                if ((op->op == IR_PUT && op->imm == AARCH64_SLOT_X(30)) ||
                    ((op->op == IR_CALL || op->op == IR_CALL_IF) && op->imm &&
                     (((const IrHelper *)(uintptr_t)op->imm)->effects & IR_HELPER_WRITES_STATE))) {
                    inline_lr = 0;
                    break;
                }
            }
        }
        if (res == 1) break;
        if (res == 2) {
            // Superblock direct jump: avoid looping back to an already-lifted PC in the same block.
            int seen = 0;
            for (uint32_t i = 0; i < b->ninsns; ++i) {
                if (b->insn_pc[i] == next_pc) {
                    seen = 1;
                    break;
                }
            }
            if (seen || b->nranges >= IR_BLOCK_RANGES || ir_cut_at(cuts, next_pc)) {
                ir_term_jump(b, next_pc);
                break;
            }
            cur = next_pc;
            continue;
        }
        cur = next_pc;
        if ((!superblock && (cur & (AARCH64_LIFT_PAGE - 1u)) == 0) || ir_cut_at(cuts, cur)) {
            ir_term_jump(b, cur);
            break;
        }
        if (count + 1u == max_insns) ir_term_jump(b, cur);
    }

    b->len = b->ranges[0].len;
    if (b->term.kind == IR_TERM_NONE) ir_term_jump(b, cur);
    if (!no_opt && !b->oom) ir_optimize(b);
    return b->oom ? -1 : 0;
}

// The coprocessor space (lift_ops.h): the system registers user mode has, VFP and NEON. What has a
// form in the IR is made of it; the rest calls a helper (neon.c) with the instruction.

#include "lift_ops.h"

#include <string.h>

static inline unsigned field(uint32_t insn, unsigned at, unsigned bits) { return insn >> at & ((1u << bits) - 1); }

// Vd, Vn, Vm as double (or the first of a quad) and as single registers.
static unsigned dd(uint32_t i) { return field(i, 12, 4) | (i >> 18 & 16); }
static unsigned dn(uint32_t i) { return field(i, 16, 4) | (i >> 3 & 16); }
static unsigned dm(uint32_t i) { return (i & 15) | (i >> 1 & 16); }
static unsigned sd(uint32_t i) { return field(i, 12, 4) << 1 | (i >> 22 & 1); }
static unsigned sn(uint32_t i) { return field(i, 16, 4) << 1 | (i >> 7 & 1); }
static unsigned sm(uint32_t i) { return (i & 15) << 1 | (i >> 5 & 1); }

static uint32_t slot(int wide, unsigned r) { return wide ? ARM_SLOT_D(r) : ARM_SLOT_S(r); }
static IrType type(int wide) { return wide ? IR_I64 : IR_I32; }

// The instruction by its helper, if it is one: what an encoding is depends on it alone, so a run on
// a state of its own tells.
static void call_helper(ArmLift *l, unsigned id, uint32_t insn, uint32_t original) {
    ArmCpuState probe;
    memset(&probe, 0, sizeof probe);
    if ((id == ARM_HELPER_NEON ? arm_neon_data : arm_vfp_data)(&probe, insn)) {
        arm_undefined(l, original);
        return;
    }
    arm_gate(l);
    ir_call(l->b, arm_ir_helpers[id], IR_VOID, arm_const64(l, insn), IR_NONE, IR_NONE);
}

// ---- VFP ----------------------------------------------------------------------------------------

static void compare(ArmLift *l, int wide, IrValue x, IrValue y) {
    IrBlock *b = l->b;
    IrValue eq = ir_cmp(b, IR_FEQ, x, y), lt = ir_cmp(b, IR_FLT, x, y), gt = ir_cmp(b, IR_FLT, y, x);
    IrValue ordered = arm_bin(l, IR_OR, eq, arm_bin(l, IR_OR, lt, gt));
    (void)wide;
    arm_put_slot(l, ARM_SLOT(fn), lt);
    arm_put_slot(l, ARM_SLOT(fz), eq);
    arm_put_slot(l, ARM_SLOT(fc), arm_bini(l, IR_XOR, lt, 1));
    arm_put_slot(l, ARM_SLOT(fv), arm_bini(l, IR_XOR, ordered, 1));
}

static uint64_t expand_float(unsigned imm8, int wide) {
    uint64_t s = imm8 >> 7, b = imm8 >> 6 & 1, low = imm8 & 0x3f;
    if (wide) return s << 63 | (b ? UINT64_C(0x3fc) : UINT64_C(0x400)) << 52 | low << 48;
    return s << 31 | (b ? UINT64_C(0x3e000000) : UINT64_C(0x40000000)) | low << 19;
}

static void data_processing(ArmLift *l, uint32_t insn, uint32_t original) {
    IrBlock *b = l->b;
    int wide = insn >> 8 & 1, op6 = insn >> 6 & 1, op7 = insn >> 7 & 1;
    IrType ty = type(wide);
    uint32_t d = slot(wide, wide ? dd(insn) : sd(insn)), n = slot(wide, wide ? dn(insn) : sn(insn));
    uint32_t m = slot(wide, wide ? dm(insn) : sm(insn));
    IrValue sign = ir_const(b, ty, UINT64_C(1) << (wide ? 63 : 31));
    unsigned op = field(insn, 20, 4) & 0xb;
    if (op <= 3 || (op == 8 && !op6)) {
        IrValue x = ir_get(b, ty, n), y = ir_get(b, ty, m), r;
        if (op == 8) {
            r = ir_bin(b, IR_FDIV, x, y);
        } else if (op == 3) {
            r = ir_bin(b, op6 ? IR_FSUB : IR_FADD, x, y);
        } else {
            r = ir_bin(b, IR_FMUL, x, y);
            if (op6) r = ir_bin(b, IR_XOR, r, sign);
            if (op < 2) {
                IrValue acc = ir_get(b, ty, d);
                // VMLA, VMLS; VNMLS -d + n * m, VNMLA -d - n * m
                if (op) acc = ir_bin(b, IR_XOR, acc, sign);
                r = ir_bin(b, IR_FADD, acc, r);
            }
        }
        arm_put_slot(l, d, r);
        return;
    }
    if (op != 0xb) {
        call_helper(l, ARM_HELPER_VFP, insn, original);
        return;
    }
    if (!op6) {
        if (insn & 0xa0) arm_undefined(l, original);
        else arm_put_slot(l, d, ir_const(b, ty, expand_float(field(insn, 16, 4) << 4 | (insn & 15), wide)));
        return;
    }
    IrValue v;
    switch (field(insn, 16, 4)) {
    case 0:
        v = ir_get(b, ty, m);
        arm_put_slot(l, d, op7 ? ir_bin(b, IR_ANDN, sign, v) : v);
        return;
    case 1:
        v = ir_get(b, ty, m);
        arm_put_slot(l, d, op7 ? ir_un(b, IR_FSQRT, v) : ir_bin(b, IR_XOR, v, sign));
        return;
    case 4: compare(l, wide, ir_get(b, ty, d), ir_get(b, ty, m)); return;
    case 5: compare(l, wide, ir_get(b, ty, d), ir_const(b, ty, 0)); return;
    case 7:
        if (!op7) break;
        if (wide) arm_put_slot(l, slot(0, sd(insn)), ir_conv(b, IR_FCVT, IR_I32, ir_get(b, IR_I64, m)));
        else arm_put_slot(l, slot(1, dd(insn)), ir_conv(b, IR_FCVT, IR_I64, ir_get(b, IR_I32, m)));
        return;
    case 8:
        v = ir_get(b, IR_I32, slot(0, sm(insn)));
        arm_put_slot(l, d, ir_conv(b, IR_SITOF, ty, op7 ? v : arm_zext(l, v)));
        return;
    case 13:
        if (!op7) break; // VCVTR: the FPSCR's rounding
        arm_put_slot(l, slot(0, sd(insn)), ir_conv(b, IR_FTOSI, IR_I32, ir_get(b, ty, m)));
        return;
    case 12: {
        if (!op7) break;
        IrValue zero = arm_const64(l, 0), top = arm_const64(l, UINT32_MAX);
        v = ir_conv(b, IR_FTOSI, IR_I64, ir_get(b, ty, m));
        v = ir_select(b, ir_cmp(b, IR_LTS, v, zero), zero, v);
        v = ir_select(b, ir_cmp(b, IR_LTS, top, v), top, v);
        arm_put_slot(l, slot(0, sd(insn)), arm_low(l, v));
        return;
    }
    default: break;
    }
    call_helper(l, ARM_HELPER_VFP, insn, original);
}

static void put_half(ArmLift *l, uint32_t offset, IrValue v32, unsigned bytes) {
    if (bytes < 4) v32 = ir_conv(l->b, IR_TRUNC, bytes == 1 ? IR_I8 : IR_I16, v32);
    arm_put_slot(l, offset, v32);
}

static IrValue splat64(ArmLift *l, IrValue v32, unsigned size) {
    static const uint64_t ones[3] = {UINT64_C(0x0101010101010101), UINT64_C(0x0001000100010001), UINT64_C(0x100000001)};
    IrValue v = size == 2 ? v32 : arm_extend(l, v32, 8u << size, 0);
    return ir_bin(l->b, IR_MUL, arm_zext(l, v), arm_const64(l, ones[size]));
}

static void transfer(ArmLift *l, uint32_t insn, uint32_t original) {
    unsigned rt = field(insn, 12, 4), op = field(insn, 21, 3);
    int load = insn >> 20 & 1;
    if (!(insn & 0x100)) {
        if (op == 0) {
            if (load) arm_put(l, rt, ir_get(l->b, IR_I32, ARM_SLOT_S(sn(insn))));
            else arm_put_slot(l, ARM_SLOT_S(sn(insn)), arm_get(l, rt));
        } else if (op == 7 && field(insn, 16, 4) == 1) { // FPSCR
            static const uint32_t from[4] = {ARM_SLOT(fn), ARM_SLOT(fz), ARM_SLOT(fc), ARM_SLOT(fv)};
            static const uint32_t to[4] = {ARM_SLOT(n), ARM_SLOT(z), ARM_SLOT(c), ARM_SLOT(v)};
            IrValue v = load ? ir_get(l->b, IR_I32, ARM_SLOT(fpscr)) : arm_get(l, rt);
            for (unsigned i = 0; i < 4; ++i) {
                if (!load) {
                    arm_put_slot(l, from[i], arm_bini(l, IR_AND, arm_bini(l, IR_SHR, v, 31 - i), 1));
                } else if (rt == 15) {
                    arm_put_slot(l, to[i], ir_get(l->b, IR_I32, from[i]));
                } else {
                    v = arm_bin(l, IR_OR, v, arm_bini(l, IR_SHL, ir_get(l->b, IR_I32, from[i]), 31 - i));
                }
            }
            if (!load) arm_put_slot(l, ARM_SLOT(fpscr), arm_bini(l, IR_AND, v, ARM_FPSCR_WRITABLE));
            else if (rt != 15) arm_put(l, rt, v);
        } else {
            arm_undefined(l, original);
        }
        return;
    }
    if (!load && (op & 4)) { // VDUP
        unsigned be = (op >> 1 & 1) << 1 | (insn >> 5 & 1), d = dn(insn);
        int q = op & 1;
        if (be == 3 || (insn & 0x40) || (q && (d & 1))) {
            arm_undefined(l, original);
            return;
        }
        IrValue v = splat64(l, arm_get(l, rt), be == 2 ? 0 : be == 1 ? 1 : 2);
        arm_put_slot(l, ARM_SLOT_D(d), v);
        if (q) arm_put_slot(l, ARM_SLOT_D(d + 1), v);
        return;
    }
    unsigned lane = (op & 3) << 2 | field(insn, 5, 2), bytes = lane & 8 ? 1 : lane & 1 ? 2 : 4;
    if (bytes == 4 && ((lane & 2) || (load && (op & 4)))) {
        arm_undefined(l, original);
        return;
    }
    uint32_t at = ARM_SLOT_D(dn(insn)) + (bytes == 1 ? lane & 7 : bytes == 2 ? (lane & 6) : lane & 4);
    if (!load) {
        put_half(l, at, arm_get(l, rt), bytes);
    } else {
        IrValue v = ir_get(l->b, bytes == 1 ? IR_I8 : bytes == 2 ? IR_I16 : IR_I32, at);
        arm_put(l, rt, bytes == 4 ? v : ir_conv(l->b, op & 4 ? IR_ZEXT : IR_SEXT, IR_I32, v));
    }
}

static void transfer_two(ArmLift *l, uint32_t insn, uint32_t original) {
    unsigned rt = field(insn, 12, 4), rt2 = field(insn, 16, 4), m = insn & 0x100 ? 2 * dm(insn) : sm(insn);
    if ((insn & 0xd0) != 0x10 || m > 62) {
        arm_undefined(l, original);
    } else if (insn >> 20 & 1) {
        IrValue lo = ir_get(l->b, IR_I32, ARM_SLOT_S(m)), hi = ir_get(l->b, IR_I32, ARM_SLOT_S(m + 1));
        arm_put(l, rt, lo);
        arm_put(l, rt2, hi);
    } else if (insn & 0x100) {
        arm_put_slot(l, ARM_SLOT_S(m), arm_pair(l, arm_get(l, rt), arm_get(l, rt2)));
    } else {
        arm_put_slot(l, ARM_SLOT_S(m), arm_get(l, rt));
        arm_put_slot(l, ARM_SLOT_S(m + 1), arm_get(l, rt2));
    }
}

static void write_back(ArmLift *l, const ArmAddress *a) {
    if (a->back != IR_NONE) arm_put(l, a->rn, a->back);
}

static void load_store(ArmLift *l, uint32_t insn, uint32_t original) {
    int p = insn >> 24 & 1, u = insn >> 23 & 1, w = insn >> 21 & 1, load = insn >> 20 & 1, wide = insn >> 8 & 1;
    unsigned rn = field(insn, 16, 4), first = wide ? dd(insn) : sd(insn), imm8 = insn & 0xff;
    IrBlock *b = l->b;
    IrValue offset = arm_const(l, 4 * imm8);
    if (p && !w) {
        ArmAddress a = arm_offset(l, rn, offset, u, 1, 0);
        if (load) ir_put(b, slot(wide, first), ir_load(b, type(wide), a.addr, a.flags));
        else ir_store(b, a.addr, ir_get(b, type(wide), slot(wide, first)), a.flags);
        return;
    }
    unsigned count = wide ? imm8 / 2 : imm8;
    if (p == u || !count || count > (wide ? 16u : 32u) || first + count > 32 || (rn == 15 && w)) {
        arm_undefined(l, original);
        return;
    }
    // FLDMX, FSTMX (an odd count) move the base a word further.
    ArmAddress a = arm_offset(l, rn, offset, u, p, w);
    unsigned bytes = wide ? 8 * count : 4 * count;
    uint32_t at = slot(wide, first);
    if (!load) {
        if (bytes <= 8) ir_store(b, a.addr, ir_get(b, bytes == 8 ? IR_I64 : IR_I32, at), a.flags);
        else ir_store_state(b, a.addr, at, bytes, IR_NONE, a.flags);
    } else {
        IrValue v[17];
        unsigned n = 0, base = 0;
        for (unsigned done = 0; done < bytes; done += bytes - done >= 8 ? 8 : 4) {
            IrValue addr = done ? arm_zext(l, arm_bini(l, IR_ADD, arm_low(l, a.addr), done)) : a.addr;
            v[n++] = ir_load(b, bytes - done >= 8 ? IR_I64 : IR_I32, addr, a.flags);
        }
        for (unsigned i = 0; i < n; ++i, base += 8) ir_put(b, at + base, v[i]);
    }
    write_back(l, &a);
}

static void system_register(ArmLift *l, uint32_t insn, uint32_t original) {
    unsigned rt = field(insn, 12, 4);
    IrBlock *b = l->b;
    switch (insn & 0x0fff0fffu) {
    case 0x0e1d0f70: arm_put(l, rt, ir_get(b, IR_I32, ARM_SLOT(tpidruro))); return;
    case 0x0e1d0f50: arm_put(l, rt, ir_get(b, IR_I32, ARM_SLOT(tpidrurw))); return;
    case 0x0e0d0f50: arm_put_slot(l, ARM_SLOT(tpidrurw), arm_get(l, rt)); return;
    case 0x0e070fba: case 0x0e070f9a: case 0x0e070f95: return; // ARMv6's DMB, DSB and ISB
    case 0x0e1e0f10: // CNTFRQ
        arm_gate(l);
        arm_put(l, rt, arm_low(l, ir_call(b, arm_ir_helpers[ARM_HELPER_COUNTER], IR_I64, arm_const64(l, 1), IR_NONE, IR_NONE)));
        return;
    default: break;
    }
    if ((insn & 0x0ff00fffu) == 0x0c500f1eu) { // MRRC: CNTVCT
        arm_gate(l);
        IrValue v = ir_call(b, arm_ir_helpers[ARM_HELPER_COUNTER], IR_I64, arm_const64(l, 0), IR_NONE, IR_NONE);
        arm_put(l, rt, arm_low(l, v));
        arm_put(l, field(insn, 16, 4), arm_high(l, v));
        return;
    }
    arm_undefined(l, original);
}

void arm_coprocessor(ArmLift *l, uint32_t original) {
    uint32_t insn = (original & 0x0fffffffu) | 0xe0000000u; // the condition is the lifter's
    unsigned cp = field(insn, 8, 4);
    if (cp == 15) system_register(l, insn, original);
    else if (cp != 10 && cp != 11) arm_undefined(l, original);
    else if ((insn & 0x0f000010u) == 0x0e000000u) data_processing(l, insn, original);
    else if ((insn & 0x0f000010u) == 0x0e000010u) transfer(l, insn, original);
    else if ((insn & 0x0fe00000u) == 0x0c400000u) transfer_two(l, insn, original);
    else load_store(l, insn, original);
}

void arm_coprocessor_uncond(ArmLift *l, uint32_t insn) {
    if ((insn & 0xff800e50u) == 0xfe000a00u) { // VSEL
        static const uint8_t conds[4] = {0, 6, 10, 12};
        int wide = insn >> 8 & 1;
        IrValue n = ir_get(l->b, type(wide), slot(wide, wide ? dn(insn) : sn(insn)));
        IrValue m = ir_get(l->b, type(wide), slot(wide, wide ? dm(insn) : sm(insn)));
        IrValue take = arm_cond(l, conds[field(insn, 20, 2)]);
        arm_put_slot(l, slot(wide, wide ? dd(insn) : sd(insn)), ir_select(l->b, take, n, m));
    } else if ((insn & 0xff000e10u) == 0xfe000a00u) {
        call_helper(l, ARM_HELPER_VFP, insn, insn);
    } else {
        arm_undefined(l, insn);
    }
}

// ---- NEON ---------------------------------------------------------------------------------------

// A register as a vector: a quad, or a double in the low half of one.
static IrValue vector(ArmLift *l, unsigned d, int q) {
    if (q) return ir_get(l->b, IR_V128, ARM_SLOT_D(d));
    return ir_conv(l->b, IR_ZEXT, IR_V128, ir_get(l->b, IR_I64, ARM_SLOT_D(d)));
}
static void put_vector(ArmLift *l, unsigned d, int q, IrValue v) {
    ir_put(l->b, ARM_SLOT_D(d), q ? v : ir_conv(l->b, IR_TRUNC, IR_I64, v));
}
static IrValue zero_vector(ArmLift *l) { return ir_conv(l->b, IR_ZEXT, IR_V128, arm_const64(l, 0)); }

// `op` is the instruction's opc << 4 | bit 4.
static IrValue three_same(ArmLift *l, unsigned op, int u, unsigned size, IrValue n, IrValue m, unsigned d, int q) {
    IrBlock *b = l->b;
    switch (op) {
    case 0x11: // the logical ones
        if (!u) {
            switch (size) {
            case 0: return ir_bin(b, IR_AND, n, m);
            case 1: return ir_bin(b, IR_ANDN, m, n);
            case 2: return ir_bin(b, IR_OR, n, m);
            default: return ir_bin(b, IR_OR, n, ir_un(b, IR_NOT, m));
            }
        } else {
            IrValue old, t;
            if (!size) return ir_bin(b, IR_XOR, n, m);
            old = vector(l, d, q);
            // VBSL (d ? n : m), VBIT (m ? n : d), VBIF (m ? d : n)
            if (size == 1) t = ir_bin(b, IR_AND, ir_bin(b, IR_XOR, n, m), old), old = m;
            else if (size == 2) t = ir_bin(b, IR_AND, ir_bin(b, IR_XOR, n, old), m);
            else t = ir_bin(b, IR_ANDN, m, ir_bin(b, IR_XOR, n, old));
            return ir_bin(b, IR_XOR, old, t);
        }
    case 0x80: return ir_vec(b, u ? IR_VSUB : IR_VADD, size, n, m);
    default: break;
    }
    if (size == 3) return IR_NONE;
    switch (op) {
    case 0x30: case 0x31: {
        if (op == 0x30 && !u) return ir_vec(b, IR_VCMPGT, size, n, m);
        if (op == 0x31) return ir_vec(b, IR_VCMPEQ, size, ir_vec(b, u ? IR_VMAXU : IR_VMAXS, size, n, m), n);
        return ir_un(b, IR_NOT, ir_vec(b, IR_VCMPEQ, size, ir_vec(b, IR_VMINU, size, n, m), n));
    }
    case 0x60: return ir_vec(b, u ? IR_VMAXU : IR_VMAXS, size, n, m);
    case 0x61: return ir_vec(b, u ? IR_VMINU : IR_VMINS, size, n, m);
    case 0x81: {
        if (u) return ir_vec(b, IR_VCMPEQ, size, n, m);
        IrValue none = ir_vec(b, IR_VCMPEQ, size, ir_bin(b, IR_AND, n, m), zero_vector(l));
        return ir_un(b, IR_NOT, none);
    }
    case 0x90: case 0x91: {
        if (!size || (op == 0x91 && u)) return IR_NONE;
        IrValue r = ir_vec(b, IR_VMUL, size, n, m);
        return op == 0x91 ? r : ir_vec(b, u ? IR_VSUB : IR_VADD, size, vector(l, d, q), r);
    }
    default: return IR_NONE;
    }
}

static IrValue widen(ArmLift *l, IrValue v, unsigned size, int u) {
    IrValue zero = zero_vector(l);
    return ir_vec(l->b, IR_VUNPCKL, size, v, u ? zero : ir_vec(l->b, IR_VCMPGT, size, zero, v));
}

static uint64_t expand_immediate(unsigned cmode, unsigned op, uint64_t v) {
    uint64_t r;
    switch (cmode >> 1) {
    case 0: case 1: case 2: case 3: r = v << (8 * (cmode >> 1)), r |= r << 32; return r;
    case 4: case 5: r = v << (8 * (cmode >> 1 & 1)), r |= r << 16; return r | r << 32;
    case 6: r = cmode & 1 ? v << 16 | 0xffff : v << 8 | 0xff; return r | r << 32;
    default:
        if (cmode & 1) {
            r = expand_float((unsigned)v, 0);
            return r | r << 32;
        }
        if (!op) return v * UINT64_C(0x0101010101010101);
        r = 0;
        for (unsigned i = 0; i < 8; ++i)
            if (v >> i & 1) r |= UINT64_C(0xff) << (8 * i);
        return r;
    }
}

// The operations with an IR form; 0 when it is the helper's.
static int neon_fast(ArmLift *l, uint32_t insn) {
    IrBlock *b = l->b;
    int u = insn >> 24 & 1, q = insn >> 6 & 1;
    unsigned d = dd(insn), n = dn(insn), m = dm(insn), size = field(insn, 20, 2), op = field(insn, 8, 4);
    if (!(insn & 0x00800000u)) {
        if (q && ((d | n | m) & 1)) return 0;
        if (op == 1 && !(insn & 0x10)) return 0;
        IrValue r = three_same(l, op << 4 | (insn >> 4 & 1), u, size, vector(l, n, q), vector(l, m, q), d, q);
        if (r == IR_NONE) return 0;
        put_vector(l, d, q, r);
        return 1;
    }
    if (!(insn & 0x10)) {
        if (size != 3) {
            if ((insn & 0x40) || (d & 1)) return 0; // with a scalar, or wrong
            IrValue r, x, y;
            switch (op) {
            case 0: case 1: case 2: case 3: // VADDL, VADDW, VSUBL, VSUBW
                if ((op & 1) && (n & 1)) return 0;
                y = widen(l, vector(l, m, 0), size, u);
                x = op & 1 ? vector(l, n, 1) : widen(l, vector(l, n, 0), size, u);
                r = ir_vec(b, op & 2 ? IR_VSUB : IR_VADD, size + 1, x, y);
                break;
            case 8: case 10: case 12: // VMLAL, VMLSL, VMULL
                r = ir_vec(b, IR_VEXTMUL, size | (unsigned)u << 2, vector(l, n, 0), vector(l, m, 0));
                if (op != 12) r = ir_vec(b, op == 8 ? IR_VADD : IR_VSUB, size + 1, vector(l, d, 1), r);
                break;
            default: return 0;
            }
            put_vector(l, d, 1, r);
            return 1;
        }
        if (!u) { // VEXT
            if (q ? ((d | n | m) & 1) : op > 7) return 0;
            if (!q) {
                IrValue x = ir_get(b, IR_I64, ARM_SLOT_D(n)), y = ir_get(b, IR_I64, ARM_SLOT_D(m));
                if (op) {
                    x = ir_bin(b, IR_SHR, x, arm_const64(l, 8 * op));
                    x = ir_bin(b, IR_OR, x, ir_bin(b, IR_SHL, y, arm_const64(l, 64 - 8 * op)));
                }
                ir_put(b, ARM_SLOT_D(d), x);
                return 1;
            }
            IrValue x = vector(l, n, 1), y = vector(l, m, 1);
            if (op) x = ir_bin(b, IR_OR, ir_vec_imm(b, IR_VBSHR, x, op), ir_vec_imm(b, IR_VBSHL, y, 16 - op));
            put_vector(l, d, 1, x);
            return 1;
        }
        if ((insn & 0xf80) == 0xc00) { // VDUP of a lane
            unsigned imm4 = field(insn, 16, 4), log2 = imm4 & 1 ? 0 : imm4 & 2 ? 1 : 2;
            if (!(imm4 & 7) || (q && (d & 1))) return 0;
            uint32_t at = ARM_SLOT_D(m) + (imm4 >> (log2 + 1) << log2);
            IrValue v = ir_get(b, log2 == 0 ? IR_I8 : log2 == 1 ? IR_I16 : IR_I32, at);
            if (log2 < 2) v = ir_conv(b, IR_ZEXT, IR_I32, v);
            v = splat64(l, v, log2);
            ir_put(b, ARM_SLOT_D(d), v);
            if (q) ir_put(b, ARM_SLOT_D(d + 1), v);
            return 1;
        }
        return 0;
    }
    if (!(insn & 0x00380080u)) { // a modified immediate
        unsigned cmode = op, o = insn >> 5 & 1;
        if ((q && (d & 1)) || (cmode == 15 && o)) return 0;
        uint64_t v = expand_immediate(cmode, o, (uint64_t)u << 7 | field(insn, 16, 3) << 4 | (insn & 15));
        int merges = cmode < 12 && (cmode & 1);
        if (o && cmode != 14) v = ~v;
        for (unsigned i = 0; i < (q ? 2u : 1u); ++i) {
            IrValue r = arm_const64(l, v);
            if (merges) r = ir_bin(b, o ? IR_AND : IR_OR, ir_get(b, IR_I64, ARM_SLOT_D(d + i)), r);
            ir_put(b, ARM_SLOT_D(d + i), r);
        }
        return 1;
    }
    // By an immediate shift.
    unsigned imm6 = field(insn, 16, 6), log2 = insn & 0x80 ? 3 : imm6 & 32 ? 2 : imm6 & 16 ? 1 : 0, bits = 8u << log2;
    if (op == 10 && !q && !(insn & 0x80)) { // VSHLL, VMOVL
        if (d & 1) return 0;
        IrValue r = widen(l, vector(l, m, 0), log2, u);
        if (imm6 != bits) r = ir_vec(b, IR_VSHLI, log2 + 1, r, arm_const64(l, imm6 - bits));
        put_vector(l, d, 1, r);
        return 1;
    }
    if ((q && ((d | m) & 1)) || !(op < 2 || (op == 5 && !u))) return 0;
    unsigned right = log2 == 3 ? 64 - imm6 : 2 * bits - imm6, left = log2 == 3 ? imm6 : imm6 - bits;
    IrValue x = vector(l, m, q);
    x = op == 5 ? ir_vec(b, IR_VSHLI, log2, x, arm_const64(l, left))
                : ir_vec(b, u ? IR_VSHRI : IR_VSARI, log2, x, arm_const64(l, right));
    if (op == 1) x = ir_vec(b, IR_VADD, log2, vector(l, d, q), x);
    put_vector(l, d, q, x);
    return 1;
}

void arm_neon(ArmLift *l, uint32_t insn) {
    arm_gate(l);
    if (!neon_fast(l, insn)) call_helper(l, ARM_HELPER_NEON, insn, insn);
}

static IrValue at_offset(ArmLift *l, IrValue addr, unsigned offset) {
    return offset ? arm_zext(l, arm_bini(l, IR_ADD, arm_low(l, addr), offset)) : addr;
}

void arm_neon_memory(ArmLift *l, uint32_t insn) {
    IrBlock *b = l->b;
    int load = insn >> 21 & 1;
    unsigned rn = field(insn, 16, 4), rm = insn & 15, d = dd(insn), op = field(insn, 8, 4), size = field(insn, 6, 2);
    unsigned n, spacing = 1, registers, bytes, lane = 0;
    enum { MULTIPLE, SINGLE, ALL } how = MULTIPLE;
    if (!(insn & 0x00800000u)) {
        static const struct { uint8_t n, registers, spacing; } forms[16] = {
            {4, 4, 1}, {4, 4, 2}, {1, 4, 1}, {2, 4, 2}, {3, 3, 1}, {3, 3, 2}, {1, 3, 1}, {1, 1, 1},
            {2, 2, 1}, {2, 2, 2}, {1, 2, 1}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
        };
        n = forms[op].n, registers = forms[op].registers, spacing = forms[op].spacing;
        if (!n || (size == 3 && n > 1)) goto undefined;
        unsigned last = n == 1 ? registers : n == 2 && registers == 4 ? 4 : (n - 1) * spacing + 1;
        if (d + last > 32) goto undefined;
        bytes = 8 * registers;
    } else {
        n = (op & 3) + 1, registers = n;
        if (op >> 2 == 3) {
            how = ALL;
            if (!load || (size == 3 && n != 4)) goto undefined;
            if (size == 3) size = 2;
            if (n == 1) registers = (insn >> 5 & 1) + 1;
            else spacing = (insn >> 5 & 1) + 1;
        } else {
            how = SINGLE;
            size = op >> 2;
            lane = field(insn, 5 + size, 3 - size);
            if (size) spacing = (insn >> (4 + size) & 1) + 1;
        }
        if (d + (registers - 1) * spacing >= 32) goto undefined;
        bytes = n << size;
    }
    if (rn == 15) goto undefined;
    ArmAddress a = arm_offset(l, rn, rm == 15 ? IR_NONE : rm == 13 ? arm_const(l, bytes) : arm_get(l, rm), 1, 0, rm != 15);
    unsigned esize = 1u << size;
    IrType ety = size == 0 ? IR_I8 : size == 1 ? IR_I16 : IR_I32;
    IrValue v[4];
    if (how == MULTIPLE) {
        uint64_t shape = ARM_STRUCTURES(d, n, spacing, size, registers);
        if (load) {
            for (unsigned i = 0; i < registers; ++i) v[i] = ir_load(b, IR_I64, at_offset(l, a.addr, 8 * i), a.flags);
            for (unsigned i = 0; i < registers; ++i) ir_put(b, n == 1 ? ARM_SLOT_D(d + i) : ARM_SLOT(scratch) + 8 * i, v[i]);
            if (n > 1) ir_call(b, arm_ir_helpers[ARM_HELPER_NEON_LOAD], IR_VOID, arm_const64(l, shape), IR_NONE, IR_NONE);
        } else if (registers == 1) {
            ir_store(b, a.addr, ir_get(b, IR_I64, ARM_SLOT_D(d)), a.flags);
        } else {
            if (n > 1) ir_call(b, arm_ir_helpers[ARM_HELPER_NEON_STORE], IR_VOID, arm_const64(l, shape), IR_NONE, IR_NONE);
            ir_store_state(b, a.addr, n > 1 ? ARM_SLOT(scratch) : ARM_SLOT_D(d), bytes, IR_NONE, a.flags);
        }
    } else if (load) {
        for (unsigned i = 0; i < n; ++i) v[i] = ir_load(b, ety, at_offset(l, a.addr, i * esize), a.flags);
        for (unsigned i = 0; i < (how == ALL ? registers : n); ++i) {
            IrValue e = v[n == 1 ? 0 : i];
            if (how == SINGLE) {
                ir_put(b, ARM_SLOT_D(d + i * spacing) + lane * esize, e);
            } else {
                if (size < 2) e = ir_conv(b, IR_ZEXT, IR_I32, e);
                ir_put(b, ARM_SLOT_D(d + i * spacing), splat64(l, e, size));
            }
        }
    } else {
        for (unsigned i = 0; i < n; ++i) v[i] = ir_get(b, ety, ARM_SLOT_D(d + i * spacing) + lane * esize);
        if (n == 1) {
            ir_store(b, a.addr, v[0], a.flags);
        } else {
            for (unsigned i = 0; i < n; ++i) ir_put(b, ARM_SLOT(scratch) + i * esize, v[i]);
            ir_store_state(b, a.addr, ARM_SLOT(scratch), bytes, IR_NONE, a.flags);
        }
    }
    write_back(l, &a);
    return;
undefined:
    arm_undefined(l, insn);
}

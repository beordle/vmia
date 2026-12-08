#ifndef ELF_RUNTIME_ARCH_IR_IR_OPS_H
#define ELF_RUNTIME_ARCH_IR_IR_OPS_H

// What each IR operation computes (ir.h), once, in standard C: the interpreter calls these, and the
// C the offline tier emits will include this file, so that both run the same definitions
// (refactor/37-ir.md, "语义只写一次"). Every function is total: defined for every input, with no
// undefined behaviour of C either. Integers travel as uint64_t holding the value zero-extended
// to its width; vectors as IrV128, lo holding bytes 0..7 (little-endian, as every guest and host
// here is).

#include "ir.h"

#include <stdint.h>

typedef struct IrV128 {
    uint64_t lo, hi;
} IrV128;

static inline unsigned ir_bits(IrType ty) {
    switch (ty) {
    case IR_I8: return 8;
    case IR_I16: return 16;
    case IR_I32: case IR_F32: return 32;
    case IR_I64: case IR_F64: return 64;
    case IR_V128: return 128;
    default: return 0;
    }
}

static inline uint64_t ir_mask(IrType ty) {
    unsigned bits = ir_bits(ty);
    return bits >= 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}

// x of type ty, sign-extended to 64 bits (as the two's complement bits of an int64_t).
static inline uint64_t ir_sext64(IrType ty, uint64_t x) {
    unsigned bits = ir_bits(ty);
    if (bits >= 64) return x;
    uint64_t sign = UINT64_C(1) << (bits - 1);
    x &= ir_mask(ty);
    return (x ^ sign) - sign;
}

static inline int64_t ir_signed(IrType ty, uint64_t x) {
    uint64_t v = ir_sext64(ty, x);
    // Two's complement without implementation-defined conversion.
    return v <= (uint64_t)INT64_MAX ? (int64_t)v : -(int64_t)(~v) - 1;
}

// ---- Integers ----------------------------------------------------------------------------------

static inline uint64_t ir_op_add(IrType t, uint64_t a, uint64_t b) { return (a + b) & ir_mask(t); }
static inline uint64_t ir_op_sub(IrType t, uint64_t a, uint64_t b) { return (a - b) & ir_mask(t); }
static inline uint64_t ir_op_mul(IrType t, uint64_t a, uint64_t b) { return (a * b) & ir_mask(t); }
static inline uint64_t ir_op_and(IrType t, uint64_t a, uint64_t b) { return a & b & ir_mask(t); }
static inline uint64_t ir_op_or(IrType t, uint64_t a, uint64_t b) { return (a | b) & ir_mask(t); }
static inline uint64_t ir_op_xor(IrType t, uint64_t a, uint64_t b) { return (a ^ b) & ir_mask(t); }
static inline uint64_t ir_op_andn(IrType t, uint64_t a, uint64_t b) { return ~a & b & ir_mask(t); }
static inline uint64_t ir_op_not(IrType t, uint64_t a) { return ~a & ir_mask(t); }
static inline uint64_t ir_op_neg(IrType t, uint64_t a) { return (0 - a) & ir_mask(t); }

static inline uint64_t ir_op_shl(IrType t, uint64_t a, uint64_t n) {
    return (a << (n & (ir_bits(t) - 1))) & ir_mask(t);
}
static inline uint64_t ir_op_shr(IrType t, uint64_t a, uint64_t n) {
    return (a & ir_mask(t)) >> (n & (ir_bits(t) - 1));
}
static inline uint64_t ir_op_sar(IrType t, uint64_t a, uint64_t n) {
    unsigned s = (unsigned)(n & (ir_bits(t) - 1));
    uint64_t x = ir_sext64(t, a);
    uint64_t fill = (x >> 63) ? ~(UINT64_MAX >> s) : 0; // the sign into the bits shifted in
    return ((x >> s) | fill) & ir_mask(t);
}
static inline uint64_t ir_op_rol(IrType t, uint64_t a, uint64_t n) {
    unsigned bits = ir_bits(t), s = (unsigned)(n & (bits - 1));
    a &= ir_mask(t);
    return s ? ((a << s) | (a >> (bits - s))) & ir_mask(t) : a;
}
static inline uint64_t ir_op_ror(IrType t, uint64_t a, uint64_t n) {
    unsigned bits = ir_bits(t), s = (unsigned)(n & (bits - 1));
    a &= ir_mask(t);
    return s ? ((a >> s) | (a << (bits - s))) & ir_mask(t) : a;
}

static inline uint64_t ir_op_clz(IrType t, uint64_t a) {
    unsigned bits = ir_bits(t), n = 0;
    a &= ir_mask(t);
    for (unsigned i = bits; i-- > 0 && !((a >> i) & 1);) ++n;
    return n;
}
static inline uint64_t ir_op_ctz(IrType t, uint64_t a) {
    unsigned bits = ir_bits(t), n = 0;
    a &= ir_mask(t);
    while (n < bits && !((a >> n) & 1)) ++n;
    return n;
}
static inline uint64_t ir_op_popcnt(IrType t, uint64_t a) {
    a &= ir_mask(t);
    uint64_t n = 0;
    for (; a; a &= a - 1) ++n;
    return n;
}
static inline uint64_t ir_op_bswap(IrType t, uint64_t a) {
    unsigned bytes = ir_bits(t) / 8;
    uint64_t r = 0;
    for (unsigned i = 0; i < bytes; ++i) r |= ((a >> (8 * i)) & 0xff) << (8 * (bytes - 1 - i));
    return r;
}
static inline uint64_t ir_op_parity8(uint64_t a) { return (ir_op_popcnt(IR_I8, a) & 1) ^ 1; }

static inline uint64_t ir_op_umulh(uint64_t a, uint64_t b) {
    uint64_t al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
    uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint64_t mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
    return hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}
static inline uint64_t ir_op_smulh(uint64_t a, uint64_t b) {
    uint64_t h = ir_op_umulh(a, b);
    if (a >> 63) h -= b;
    if (b >> 63) h -= a;
    return h;
}

static inline uint64_t ir_op_udiv(IrType t, uint64_t a, uint64_t b) {
    a &= ir_mask(t), b &= ir_mask(t);
    return b ? a / b : 0;
}
static inline uint64_t ir_op_urem(IrType t, uint64_t a, uint64_t b) {
    a &= ir_mask(t), b &= ir_mask(t);
    return b ? a % b : 0;
}
// Signed division on magnitudes, so that no C operation overflows.
static inline uint64_t ir_op_sdiv(IrType t, uint64_t a, uint64_t b) {
    uint64_t x = ir_sext64(t, a), y = ir_sext64(t, b);
    if (!(y & ir_mask(t))) return 0;
    uint64_t mx = (x >> 63) ? 0 - x : x, my = (y >> 63) ? 0 - y : y;
    uint64_t q = mx / my;
    return (((x ^ y) >> 63) ? 0 - q : q) & ir_mask(t);
}
static inline uint64_t ir_op_srem(IrType t, uint64_t a, uint64_t b) {
    uint64_t x = ir_sext64(t, a), y = ir_sext64(t, b);
    if (!(y & ir_mask(t))) return 0;
    uint64_t mx = (x >> 63) ? 0 - x : x, my = (y >> 63) ? 0 - y : y;
    uint64_t r = mx % my;
    return ((x >> 63) ? 0 - r : r) & ir_mask(t);
}

// (hi:lo) / d and % d, unsigned, 128 by 64 bits: the quotient's low 64 bits and the remainder.
static inline void ir_udiv128(uint64_t hi, uint64_t lo, uint64_t d, uint64_t *q_hi, uint64_t *q_lo, uint64_t *rem) {
    if (!d) {
        *q_hi = *q_lo = *rem = 0;
        return;
    }
    uint64_t r = 0, qh = 0, ql = 0;
    if (hi < d) { // the usual case: one 64-bit quotient
        r = hi;
    } else {
        qh = hi / d, r = hi % d;
    }
    for (int i = 63; i >= 0; --i) {
        uint64_t top = r >> 63;
        r = (r << 1) | ((lo >> i) & 1);
        if (top || r >= d) {
            r -= d;
            ql |= UINT64_C(1) << i;
        }
    }
    *q_hi = qh, *q_lo = ql, *rem = r;
}
static inline uint64_t ir_op_udiv2_faults(uint64_t hi, uint64_t lo, uint64_t d) {
    (void)lo;
    return !d || hi >= d;
}
static inline uint64_t ir_op_udiv2(uint64_t hi, uint64_t lo, uint64_t d) {
    uint64_t qh, ql, r;
    ir_udiv128(hi, lo, d, &qh, &ql, &r);
    return ql;
}
static inline uint64_t ir_op_urem2(uint64_t hi, uint64_t lo, uint64_t d) {
    uint64_t qh, ql, r;
    ir_udiv128(hi, lo, d, &qh, &ql, &r);
    return r;
}
// The signed forms on magnitudes: |hi:lo| / |d|, signs after.
static inline void ir_sdiv128(uint64_t hi, uint64_t lo, uint64_t d, uint64_t *qh, uint64_t *ql, uint64_t *rem,
                              int *negative_q, int *negative_r) {
    int n_neg = (int)(hi >> 63), d_neg = (int)(d >> 63);
    if (n_neg) { // negate the 128-bit dividend
        lo = 0 - lo;
        hi = ~hi + (lo == 0);
    }
    uint64_t md = d_neg ? 0 - d : d;
    ir_udiv128(hi, lo, md, qh, ql, rem);
    *negative_q = n_neg != d_neg;
    *negative_r = n_neg;
}
static inline uint64_t ir_op_sdiv2_faults(uint64_t hi, uint64_t lo, uint64_t d) {
    if (!d) return 1;
    uint64_t qh, ql, r;
    int nq, nr;
    ir_sdiv128(hi, lo, d, &qh, &ql, &r, &nq, &nr);
    if (qh) return 1;
    return nq ? ql > (UINT64_C(1) << 63) : ql > (uint64_t)INT64_MAX;
}
static inline uint64_t ir_op_sdiv2(uint64_t hi, uint64_t lo, uint64_t d) {
    if (ir_op_sdiv2_faults(hi, lo, d)) return 0;
    uint64_t qh, ql, r;
    int nq, nr;
    ir_sdiv128(hi, lo, d, &qh, &ql, &r, &nq, &nr);
    return nq ? 0 - ql : ql;
}
static inline uint64_t ir_op_srem2(uint64_t hi, uint64_t lo, uint64_t d) {
    if (ir_op_sdiv2_faults(hi, lo, d)) return 0;
    uint64_t qh, ql, r;
    int nq, nr;
    ir_sdiv128(hi, lo, d, &qh, &ql, &r, &nq, &nr);
    return nr ? 0 - r : r;
}

static inline uint64_t ir_op_eq(IrType t, uint64_t a, uint64_t b) { return ((a ^ b) & ir_mask(t)) == 0; }
static inline uint64_t ir_op_ne(IrType t, uint64_t a, uint64_t b) { return ((a ^ b) & ir_mask(t)) != 0; }
static inline uint64_t ir_op_ltu(IrType t, uint64_t a, uint64_t b) { return (a & ir_mask(t)) < (b & ir_mask(t)); }
static inline uint64_t ir_op_leu(IrType t, uint64_t a, uint64_t b) { return (a & ir_mask(t)) <= (b & ir_mask(t)); }
// Signed order is unsigned order with the sign bits flipped.
static inline uint64_t ir_op_lts(IrType t, uint64_t a, uint64_t b) {
    uint64_t s = UINT64_C(1) << 63;
    return (ir_sext64(t, a) ^ s) < (ir_sext64(t, b) ^ s);
}
static inline uint64_t ir_op_les(IrType t, uint64_t a, uint64_t b) {
    uint64_t s = UINT64_C(1) << 63;
    return (ir_sext64(t, a) ^ s) <= (ir_sext64(t, b) ^ s);
}

static inline uint64_t ir_op_zext(IrType from, uint64_t a) { return a & ir_mask(from); }
static inline uint64_t ir_op_sext(IrType from, IrType to, uint64_t a) { return ir_sext64(from, a) & ir_mask(to); }
static inline uint64_t ir_op_trunc(IrType to, uint64_t a) { return a & ir_mask(to); }

// Little-endian bytes to and from integers.
static inline uint64_t ir_load_le(const unsigned char *p, unsigned bytes) {
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static inline void ir_store_le(unsigned char *p, uint64_t v, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) p[i] = (unsigned char)(v >> (8 * i));
}

// ---- Vectors -----------------------------------------------------------------------------------

static inline void ir_v128_bytes(IrV128 v, unsigned char out[16]) {
    ir_store_le(out, v.lo, 8);
    ir_store_le(out + 8, v.hi, 8);
}
static inline IrV128 ir_v128_from(const unsigned char in[16]) {
    IrV128 v = {ir_load_le(in, 8), ir_load_le(in + 8, 8)};
    return v;
}
static inline uint64_t ir_v128_lane(IrV128 v, unsigned size, unsigned i) {
    unsigned char b[16];
    ir_v128_bytes(v, b);
    return ir_load_le(b + i * size, size);
}
static inline void ir_v128_set_lane(IrV128 *v, unsigned size, unsigned i, uint64_t x) {
    unsigned char b[16];
    ir_v128_bytes(*v, b);
    ir_store_le(b + i * size, x, size);
    *v = ir_v128_from(b);
}
static inline IrType ir_lane_type(unsigned size) {
    return size == 1 ? IR_I8 : size == 2 ? IR_I16 : size == 4 ? IR_I32 : IR_I64;
}

static inline IrV128 ir_op_v128_bitwise(IrOpcode op, IrV128 a, IrV128 b) {
    IrV128 r;
    switch (op) {
    case IR_AND: r.lo = a.lo & b.lo, r.hi = a.hi & b.hi; break;
    case IR_OR: r.lo = a.lo | b.lo, r.hi = a.hi | b.hi; break;
    case IR_XOR: r.lo = a.lo ^ b.lo, r.hi = a.hi ^ b.hi; break;
    case IR_ANDN: r.lo = ~a.lo & b.lo, r.hi = ~a.hi & b.hi; break;
    default: r.lo = ~a.lo, r.hi = ~a.hi; break; // IR_NOT
    }
    return r;
}

// VADD, VSUB, VCMPEQ, VMINU, VMAXU on lanes of `size` bytes.
static inline IrV128 ir_op_vlanes(IrOpcode op, unsigned size, IrV128 a, IrV128 b) {
    IrType t = ir_lane_type(size);
    IrV128 r = {0, 0};
    for (unsigned i = 0; i < 16 / size; ++i) {
        uint64_t x = ir_v128_lane(a, size, i), y = ir_v128_lane(b, size, i), z;
        switch (op) {
        case IR_VADD: z = ir_op_add(t, x, y); break;
        case IR_VSUB: z = ir_op_sub(t, x, y); break;
        case IR_VCMPEQ: z = x == y ? ir_mask(t) : 0; break;
        case IR_VMINU: z = x < y ? x : y; break;
        default: z = x > y ? x : y; break; // IR_VMAXU
        }
        ir_v128_set_lane(&r, size, i, z);
    }
    return r;
}

// VSHLI, VSHRI, VSARI: every lane by n bits; at least the lane's width gives 0, or the sign.
static inline IrV128 ir_op_vshift(IrOpcode op, unsigned size, IrV128 a, uint64_t n) {
    IrType t = ir_lane_type(size);
    unsigned bits = 8 * size;
    IrV128 r = {0, 0};
    for (unsigned i = 0; i < 16 / size; ++i) {
        uint64_t x = ir_v128_lane(a, size, i), z;
        if (op == IR_VSARI) z = ir_op_sar(t, x, n >= bits ? bits - 1 : n);
        else if (n >= bits) z = 0;
        else z = op == IR_VSHLI ? ir_op_shl(t, x, n) : ir_op_shr(t, x, n);
        ir_v128_set_lane(&r, size, i, z);
    }
    return r;
}

// VBSHL, VBSHR: the whole register by n bytes (16 or more: 0).
static inline IrV128 ir_op_vbshift(IrOpcode op, IrV128 a, uint64_t n) {
    unsigned char in[16], out[16] = {0};
    ir_v128_bytes(a, in);
    for (unsigned i = 0; i < 16; ++i) {
        if (op == IR_VBSHL) {
            if (i >= n) out[i] = in[i - n];
        } else if (i + n < 16) {
            out[i] = in[i + n];
        }
    }
    return ir_v128_from(out);
}

static inline IrV128 ir_op_vshuf32(IrV128 a, uint64_t imm) {
    IrV128 r = {0, 0};
    for (unsigned i = 0; i < 4; ++i) ir_v128_set_lane(&r, 4, i, ir_v128_lane(a, 4, (unsigned)(imm >> (2 * i)) & 3));
    return r;
}

static inline IrV128 ir_op_vunpack(IrOpcode op, unsigned size, IrV128 a, IrV128 b) {
    unsigned half = 8 / size, from = op == IR_VUNPCKH ? half : 0;
    IrV128 r = {0, 0};
    for (unsigned i = 0; i < half; ++i) {
        ir_v128_set_lane(&r, size, 2 * i, ir_v128_lane(a, size, from + i));
        ir_v128_set_lane(&r, size, 2 * i + 1, ir_v128_lane(b, size, from + i));
    }
    return r;
}

static inline uint64_t ir_op_vmovmsk8(IrV128 a) {
    uint64_t m = 0;
    for (unsigned i = 0; i < 8; ++i) {
        m |= ((a.lo >> (8 * i + 7)) & 1) << i;
        m |= ((a.hi >> (8 * i + 7)) & 1) << (i + 8);
    }
    return m;
}

#endif

// What VFP and NEON instructions compute that has no form in the IR (cpu_state.h): element by
// element over the registers, as the architecture's pseudocode has it. NEON's floating point works
// in the "standard FPSCR" whatever the FPSCR says: round to nearest, subnormals flushed to zero,
// the default NaN.

#include "cpu_state.h"

#include <assert.h>
#include <math.h>
#include <string.h>

typedef struct { uint64_t d[2]; } Quad; // a double register uses the first half

static inline unsigned field(uint32_t insn, unsigned at, unsigned bits) { return insn >> at & ((1u << bits) - 1); }

// Element `i` of `bits` bits: 8, 16, 32 or 64, and within the two doubles.
static uint64_t get(const Quad *q, unsigned i, unsigned bits) {
    assert(bits >= 8 && bits <= 64);
    unsigned per = 64 / bits;
    assert(i / per < 2);
    uint64_t v = q->d[i / per] >> (i % per * bits);
    return bits == 64 ? v : v & ((UINT64_C(1) << bits) - 1);
}
static void set(Quad *q, unsigned i, unsigned bits, uint64_t v) {
    assert(bits >= 8 && bits <= 64);
    unsigned per = 64 / bits, at = i % per * bits;
    assert(i / per < 2);
    uint64_t mask = bits == 64 ? ~UINT64_C(0) : (UINT64_C(1) << bits) - 1;
    q->d[i / per] = (q->d[i / per] & ~(mask << at)) | (v & mask) << at;
}
static int64_t extend(uint64_t v, unsigned bits, int u) {
    if (bits == 64) return (int64_t)v;
    uint64_t top = UINT64_C(1) << (bits - 1);
    return u ? (int64_t)v : (int64_t)((v ^ top) - top);
}
static int64_t element(const Quad *q, unsigned i, unsigned bits, int u) { return extend(get(q, i, bits), bits, u); }

static Quad read_reg(const ArmCpuState *s, unsigned d, int q) {
    return (Quad){{s->d[d], q ? s->d[d + 1] : 0}};
}
static void write_reg(ArmCpuState *s, unsigned d, int q, const Quad *v) {
    s->d[d] = v->d[0];
    if (q) s->d[d + 1] = v->d[1];
}

// ---- Saturation and shifts ------------------------------------------------------------------------

static uint64_t saturated(ArmCpuState *s, uint64_t v) {
    s->fpscr |= ARM_FPSCR_QC;
    return v;
}
static uint64_t maximum(unsigned bits, int u) { return u ? ~UINT64_C(0) >> (64 - bits) : ~UINT64_C(0) >> (65 - bits); }
static uint64_t minimum(unsigned bits, int u) { return u ? 0 : UINT64_C(1) << (bits - 1); }

// A value that fits 64 bits signed, to `bits` bits.
static uint64_t saturate(ArmCpuState *s, int64_t v, unsigned bits, int u) {
    if (bits == 64) return u && v < 0 ? saturated(s, 0) : (uint64_t)v;
    int64_t high = (int64_t)maximum(bits, u), low = u ? 0 : -high - 1;
    if (v > high) return saturated(s, (uint64_t)high);
    if (v < low) return saturated(s, (uint64_t)low);
    return (uint64_t)v;
}

static uint64_t add_saturate(ArmCpuState *s, uint64_t x, uint64_t y, unsigned bits, int u, int sub) {
    if (bits < 64) {
        int64_t a = extend(x, bits, u), b = extend(y, bits, u);
        return saturate(s, sub ? a - b : a + b, bits, u);
    }
    uint64_t r = sub ? x - y : x + y;
    if (u) return sub ? (x < y ? saturated(s, 0) : r) : (r < x ? saturated(s, ~UINT64_C(0)) : r);
    uint64_t over = sub ? (x ^ y) & (x ^ r) : (x ^ r) & (y ^ r);
    return over >> 63 ? saturated(s, x >> 63 ? minimum(64, 0) : maximum(64, 0)) : r;
}

// v >> n (1 to 64), rounding when asked.
static uint64_t shift_right(uint64_t v, unsigned n, unsigned bits, int u, int round) {
    int64_t x = extend(v, bits, u);
    uint64_t half = round && n <= 64 ? (uint64_t)x >> (n - 1) & 1 : 0;
    if (n > 64) return round || u ? 0 : (uint64_t)(x >> 63);
    if (n == 64) return (u ? 0 : (uint64_t)(x >> 63)) + half;
    return (u ? (uint64_t)x >> n : (uint64_t)(x >> n)) + half;
}

// v << n, saturated to `bits` bits; `to_unsigned`: a signed value to the unsigned range.
static uint64_t shift_left_saturate(ArmCpuState *s, uint64_t v, unsigned n, unsigned bits, int u, int to_unsigned) {
    int64_t x = extend(v, bits, u);
    if (!x) return 0;
    if (to_unsigned) {
        if (x < 0) return saturated(s, 0);
        u = 1;
    }
    if (u) {
        uint64_t ux = (uint64_t)x;
        return n >= bits || ux > maximum(bits, 1) >> n ? saturated(s, maximum(bits, 1)) : ux << n;
    }
    if (n >= bits || x > (int64_t)maximum(bits, 0) >> n || x < extend(minimum(bits, 0), bits, 0) >> n)
        return saturated(s, x < 0 ? minimum(bits, 0) : maximum(bits, 0));
    return (uint64_t)x << n;
}

// VSHL, VQSHL, VRSHL, VQRSHL by a register: the count is its low byte, negative to the right.
static uint64_t shift_variable(ArmCpuState *s, uint64_t v, uint64_t count, unsigned bits, int u, int saturating, int round) {
    int n = (int8_t)(uint8_t)count;
    if (n < 0) {
        unsigned right = (unsigned)-n;
        if (right > bits) {
            // Everything is shifted out; a rounded signed one gives 0, as does an unsigned one.
            return round || u ? 0 : (uint64_t)(extend(v, bits, 0) >> 63);
        }
        return shift_right(v, right, bits, u, round);
    }
    if (saturating) return shift_left_saturate(s, v, (unsigned)n, bits, u, 0);
    return (unsigned)n >= bits ? 0 : v << n;
}

static uint64_t narrow(ArmCpuState *s, uint64_t v, unsigned bits, int from_unsigned, int to_unsigned) {
    if (from_unsigned) return v > maximum(bits, 1) ? saturated(s, maximum(bits, 1)) : v;
    return saturate(s, (int64_t)v, bits, to_unsigned);
}

static uint64_t polynomial(uint64_t x, uint64_t y) {
    uint64_t r = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (y >> i & 1) r ^= x << i;
    return r;
}

static uint64_t doubling_high(ArmCpuState *s, int64_t x, int64_t y, unsigned bits, int round) {
    int64_t p = x * y; // 2 * p >> bits is p >> (bits - 1)
    if (round) p += INT64_C(1) << (bits - 2);
    return saturate(s, p >> (bits - 1), bits, 0);
}
static uint64_t doubling_long(ArmCpuState *s, int64_t x, int64_t y, unsigned bits) {
    int64_t p = x * y; // only MIN * MIN overflows
    if (p == INT64_C(1) << (2 * bits - 2)) return saturated(s, maximum(2 * bits, 0));
    return (uint64_t)(2 * p);
}

// ---- Floating point -------------------------------------------------------------------------------

static const uint32_t DEFAULT_NAN = 0x7fc00000;
static int is_nan(uint32_t v) { return (v & 0x7fffffff) > 0x7f800000; }
static uint32_t flush(uint32_t v) { return v & 0x7f800000 ? v : v & 0x80000000; }
static float to_float(uint32_t v) {
    float f;
    v = flush(v);
    memcpy(&f, &v, 4);
    return f;
}
static uint32_t from_float(float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    return is_nan(v) ? DEFAULT_NAN : flush(v);
}

static uint32_t add_float(uint32_t x, uint32_t y) { return from_float(to_float(x) + to_float(y)); }
static uint32_t sub_float(uint32_t x, uint32_t y) { return from_float(to_float(x) - to_float(y)); }
static uint32_t mul_float(uint32_t x, uint32_t y) { return from_float(to_float(x) * to_float(y)); }
static uint32_t negate(uint32_t x) { return x ^ 0x80000000; }

static uint32_t max_float(uint32_t x, uint32_t y, int min) {
    if (is_nan(x) || is_nan(y)) return DEFAULT_NAN;
    float a = to_float(x), b = to_float(y);
    if (a == b) return min ? flush(x) | flush(y) : flush(x) & flush(y); // the zeros' signs; else the same bits
    return flush((a < b) == min ? x : y);
}
static uint32_t max_number(uint32_t x, uint32_t y, int min) {
    int quiet_x = is_nan(x) && (x & 0x400000), quiet_y = is_nan(y) && (y & 0x400000);
    if (quiet_x && !is_nan(y)) return flush(y);
    if (quiet_y && !is_nan(x)) return flush(x);
    return max_float(x, y, min);
}

// 0 EQ, 1 GE, 2 GT
static uint32_t compare(uint32_t x, uint32_t y, int how) {
    float a = to_float(x), b = to_float(y);
    return (how == 0 ? a == b : how == 1 ? a >= b : a > b) ? ~0u : 0;
}

// The architecture's estimates: 9 bits in, 8 bits out.
static unsigned estimate_reciprocal(unsigned a) { // 256..511
    a = a * 2 + 1;
    unsigned b = (1u << 19) / a;
    return (b + 1) / 2;
}
static unsigned estimate_root(unsigned a) { // 128..511
    if (a < 256) a = a * 2 + 1;
    else a = (a >> 1 << 1), a = (a + 1) * 2;
    unsigned b = 512;
    while ((uint64_t)a * (b + 1) * (b + 1) < UINT64_C(1) << 28) ++b;
    return (b + 1) / 2;
}
static uint32_t reciprocal_float(uint32_t x) {
    if (is_nan(x)) return DEFAULT_NAN;
    uint32_t sign = x & 0x80000000;
    unsigned exponent = x >> 23 & 0xff;
    if (exponent == 0xff) return sign;
    if (!exponent) return sign | 0x7f800000;
    if (exponent >= 253) return sign; // the result would be subnormal
    unsigned r = estimate_reciprocal(256 | (x >> 15 & 0xff));
    return sign | (253 - exponent) << 23 | (r & 0xff) << 15;
}
static uint32_t root_float(uint32_t x) {
    if (is_nan(x)) return DEFAULT_NAN;
    unsigned exponent = x >> 23 & 0xff;
    if (!exponent) return (x & 0x80000000) | 0x7f800000;
    if (x >> 31) return DEFAULT_NAN;
    if (exponent == 0xff) return 0;
    unsigned scaled = exponent & 1 ? 128 | (x >> 16 & 0x7f) : 256 | (x >> 15 & 0xff);
    return (380 - exponent) / 2 << 23 | (estimate_root(scaled) & 0xff) << 15;
}

enum { NEAREST, UP, DOWN, ZERO, AWAY }; // the first four are FPSCR.RMode's values
static double round_to(double x, int mode) {
    switch (mode) {
    case NEAREST: return rint(x); // the host's rounding is to nearest, as everywhere in vmia
    case UP: return ceil(x);
    case DOWN: return floor(x);
    case ZERO: return trunc(x);
    default: return round(x);
    }
}
static uint32_t to_integer(double x, int mode, int u) {
    if (isnan(x)) return 0;
    x = round_to(x, mode);
    if (u) return x <= 0 ? 0 : x >= 4294967295.0 ? UINT32_MAX : (uint32_t)x;
    return x <= -2147483648.0 ? 0x80000000 : x >= 2147483647.0 ? 0x7fffffff : (uint32_t)(int32_t)x;
}

static uint32_t half_to_float(uint32_t h, int alternative) {
    uint32_t sign = (h & 0x8000) << 16, exponent = h >> 10 & 31, fraction = h & 0x3ff;
    if (exponent == 31 && !alternative) return fraction ? sign | 0x7fc00000 | fraction << 13 : sign | 0x7f800000;
    if (!exponent) {
        if (!fraction) return sign;
        exponent = 1;
        while (!(fraction & 0x400)) fraction <<= 1, --exponent;
        fraction &= 0x3ff;
    }
    return sign | (exponent + 112) << 23 | fraction << 13;
}
// From a double, which holds every float: one rounding, by `mode`.
static uint32_t to_half(double x, int alternative, int mode) {
    uint64_t v;
    memcpy(&v, &x, 8);
    uint32_t sign = v >> 63 ? 0x8000 : 0;
    if (isnan(x)) return alternative ? sign : sign | 0x7e00 | ((uint32_t)(v >> 42) & 0x1ff);
    if (isinf(x)) return sign | (alternative ? 0x7fff : 0x7c00);
    x = fabs(x);
    if (x == 0) return sign;
    if (sign && (mode == UP || mode == DOWN)) mode = mode == UP ? DOWN : UP;
    int exponent;
    (void)frexp(x, &exponent); // x = m * 2^exponent, m in [1/2, 1)
    if (exponent < -13) exponent = -13;
    uint32_t units = (uint32_t)round_to(ldexp(x, 11 - exponent), mode);
    uint32_t r = units + ((uint32_t)(exponent + 13) << 10); // a carry goes into the exponent
    if (alternative) return sign | (r > 0x7fff ? 0x7fff : r);
    if (r >= 0x7c00) return sign | (mode == ZERO || mode == DOWN ? 0x7bff : 0x7c00);
    return sign | r;
}

// ---- NEON data processing --------------------------------------------------------------------------

static int three_same(ArmCpuState *s, uint32_t insn, unsigned op, int u, unsigned size, unsigned d, unsigned n, unsigned m, int q) {
    if (q && ((d | n | m) & 1)) return -1;
    unsigned bits = 8u << size, count = (q ? 128u : 64u) / bits;
    Quad x = read_reg(s, n, q), y = read_reg(s, m, q), old = read_reg(s, d, q), r = {{0, 0}};
    unsigned code = op << 4 | (insn >> 4 & 1);
    if (op >= 12) {
        // Floating point: bit 20 (half precision) must be 0; bit 21 chooses.
        if (size & 1) return -1;
        int high = size >> 1;
        int pairs = u && ((code == 0xd0 && !high) || code == 0xf0);
        if (pairs && q) return -1;
        if ((code == 0xc1 && u) || code == 0xc0 || (code == 0xd1 && u && high) || (code == 0xe0 && !u && high) ||
            (code == 0xe1 && !u))
            return -1;
        for (unsigned i = 0; i < (q ? 4u : 2u); ++i) {
            uint32_t a = (uint32_t)get(&x, i, 32), b = (uint32_t)get(&y, i, 32), v, c = (uint32_t)get(&old, i, 32);
            if (pairs) {
                const Quad *from = i ? &y : &x;
                a = (uint32_t)get(from, 0, 32), b = (uint32_t)get(from, 1, 32);
            }
            switch (code) {
            case 0xc1: v = from_float(fmaf(to_float(high ? negate(a) : a), to_float(b), to_float(c))); break;
            case 0xd0:
                if (!u) v = high ? sub_float(a, b) : add_float(a, b);
                else v = high ? sub_float(a, b) & 0x7fffffff : add_float(a, b);
                break;
            case 0xd1:
                v = mul_float(a, b);
                if (!u) v = high ? sub_float(c, v) : add_float(c, v);
                break;
            case 0xe0: v = compare(a, b, !u ? 0 : high ? 2 : 1); break;
            case 0xe1: v = compare(a & 0x7fffffff, b & 0x7fffffff, high ? 2 : 1); break;
            case 0xf0: v = max_float(a, b, high); break;
            default:
                if (u) {
                    v = max_number(a, b, high);
                } else {
                    // VRECPS 2 - a * b, VRSQRTS (3 - a * b) / 2; zero times infinity counts as 0
                    float fa = to_float(a), fb = to_float(b);
                    float p = (isinf(fa) && fb == 0) || (isinf(fb) && fa == 0) ? 0.0f : to_float(from_float(fa * fb));
                    float t = (high ? 3.0f : 2.0f) - p;
                    v = from_float(high ? t / 2 : t);
                }
                break;
            }
            set(&r, i, 32, v);
        }
        write_reg(s, d, q, &r);
        return 0;
    }
    // Which of them have 64-bit elements: VQADD, VQSUB, the shifts, VADD and VSUB.
    int any = code == 0x01 || code == 0x21 || (code >= 0x40 && code <= 0x51) || code == 0x80;
    if (size == 3 && !any) return -1;
    if ((op == 10 || (code == 0xb1 && !u)) && q) return -1;                  // pairs are of doubles
    if ((code == 0xb0 && (size == 0 || size == 3)) || (code == 0xb1 && u)) return -1; // VQRDMLAH is ARMv8.1's
    if (code == 0x91 && u && size) return -1;
    if (code == 0x11) return -1; // the IR has all of them
    for (unsigned i = 0; i < count; ++i) {
        uint64_t a = get(&x, i, bits), b = get(&y, i, bits), v;
        if (op == 10 || code == 0xb1) {
            unsigned half = count / 2;
            assert(half); // no 64-bit elements (`any`)
            const Quad *from = i < half ? &x : &y;
            unsigned at = i % half * 2;
            a = get(from, at, bits), b = get(from, at + 1, bits);
        }
        int64_t sa = extend(a, bits, u), sb = extend(b, bits, u);
        switch (code) {
        case 0x00: v = (uint64_t)((sa + sb) >> 1); break;
        case 0x01: v = add_saturate(s, a, b, bits, u, 0); break;
        case 0x10: v = (uint64_t)((sa + sb + 1) >> 1); break;
        case 0x20: v = (uint64_t)((sa - sb) >> 1); break;
        case 0x21: v = add_saturate(s, a, b, bits, u, 1); break;
        case 0x30: v = sa > sb ? ~UINT64_C(0) : 0; break;
        case 0x31: v = sa >= sb ? ~UINT64_C(0) : 0; break;
        case 0x40: v = shift_variable(s, b, a, bits, u, 0, 0); break;
        case 0x41: v = shift_variable(s, b, a, bits, u, 1, 0); break;
        case 0x50: v = shift_variable(s, b, a, bits, u, 0, 1); break;
        case 0x51: v = shift_variable(s, b, a, bits, u, 1, 1); break;
        case 0x60: case 0xa0: v = (uint64_t)(sa > sb ? sa : sb); break;
        case 0x61: case 0xa1: v = (uint64_t)(sa < sb ? sa : sb); break;
        case 0x70: v = (uint64_t)(sa > sb ? sa - sb : sb - sa); break;
        case 0x71: v = get(&old, i, bits) + (uint64_t)(sa > sb ? sa - sb : sb - sa); break;
        case 0x80: v = u ? a - b : a + b; break;
        case 0x81: v = (u ? a == b : (a & b) != 0) ? ~UINT64_C(0) : 0; break;
        case 0x90: v = u ? get(&old, i, bits) - a * b : get(&old, i, bits) + a * b; break;
        case 0x91: v = u ? polynomial(a, b) : a * b; break;
        case 0xb0: v = doubling_high(s, extend(a, bits, 0), extend(b, bits, 0), bits, u); break;
        default: v = a + b; break; // VPADD
        }
        set(&r, i, bits, v);
    }
    write_reg(s, d, q, &r);
    return 0;
}

static int three_different(ArmCpuState *s, unsigned op, int u, unsigned size, unsigned d, unsigned n, unsigned m) {
    unsigned bits = 8u << size, wide = 2 * bits, count = 64 / bits;
    int narrows = op == 4 || op == 6, wide_n = op == 1 || op == 3 || narrows;
    if ((!narrows && (d & 1)) || (wide_n && (n & 1)) || (narrows && (m & 1))) return -1;
    if ((op == 9 || op == 11 || op == 13) && (u || !size)) return -1;
    if (op == 15 || (op == 14 && (u || size))) return -1;
    Quad x = read_reg(s, n, wide_n), y = read_reg(s, m, narrows), r = read_reg(s, d, !narrows);
    for (unsigned i = 0; i < count; ++i) {
        uint64_t v, old = narrows ? 0 : get(&r, i, wide);
        if (narrows) {
            uint64_t a = get(&x, i, wide), b = get(&y, i, wide);
            v = op == 4 ? a + b : a - b;
            if (u) v += UINT64_C(1) << (bits - 1);
            set(&r, i, bits, v >> bits);
            continue;
        }
        int64_t a = wide_n ? element(&x, i, wide, u) : element(&x, i, bits, u), b = element(&y, i, bits, u);
        switch (op) {
        case 0: case 1: v = (uint64_t)a + (uint64_t)b; break;
        case 2: case 3: v = (uint64_t)a - (uint64_t)b; break;
        case 5: v = old + (uint64_t)(a > b ? a - b : b - a); break;
        case 7: v = (uint64_t)(a > b ? a - b : b - a); break;
        case 8: v = old + (uint64_t)a * (uint64_t)b; break;
        case 10: v = old - (uint64_t)a * (uint64_t)b; break;
        case 12: v = (uint64_t)a * (uint64_t)b; break;
        case 14: v = polynomial(get(&x, i, bits), get(&y, i, bits)); break;
        case 13: v = doubling_long(s, a, b, bits); break;
        default: v = add_saturate(s, old, doubling_long(s, a, b, bits) & maximum(wide, 1), wide, 0, op == 11); break;
        }
        set(&r, i, wide, v);
    }
    write_reg(s, d, !narrows, &r);
    return 0;
}

static int with_scalar(ArmCpuState *s, unsigned op, int u, unsigned size, unsigned d, unsigned n, unsigned vm) {
    unsigned bits = 8u << size, wide = 2 * bits;
    if (!size || op >= 14) return -1;
    unsigned index = size == 1 ? vm >> 3 : vm >> 4;
    unsigned m = size == 1 ? vm & 7 : vm & 15;
    Quad y = read_reg(s, m, 0);
    uint64_t scalar = get(&y, index, bits);
    int is_long = op == 2 || op == 3 || op == 6 || op == 7 || op == 10 || op == 11;
    if (is_long) {
        if ((d & 1) || ((op & 1) && u)) return -1;
        Quad x = read_reg(s, n, 0), r = read_reg(s, d, 1);
        int64_t b = extend(scalar, bits, u);
        for (unsigned i = 0; i < 64 / bits; ++i) {
            int64_t a = element(&x, i, bits, u);
            uint64_t old = get(&r, i, wide), v;
            if (op & 1) {
                v = doubling_long(s, a, b, bits) & maximum(wide, 1);
                if (op != 11) v = add_saturate(s, old, v, wide, 0, op == 7);
            } else {
                v = (uint64_t)a * (uint64_t)b;
                if (op == 2) v = old + v;
                if (op == 6) v = old - v;
            }
            set(&r, i, wide, v);
        }
        write_reg(s, d, 1, &r);
        return 0;
    }
    int q = u; // the others: U is Q
    int is_float = op == 1 || op == 5 || op == 9;
    if ((q && ((d | n) & 1)) || (is_float && size != 2)) return -1;
    Quad x = read_reg(s, n, q), r = read_reg(s, d, q);
    for (unsigned i = 0; i < (q ? 128u : 64u) / bits; ++i) {
        uint64_t a = get(&x, i, bits), old = get(&r, i, bits), v;
        switch (op) {
        case 0: v = old + a * scalar; break;
        case 4: v = old - a * scalar; break;
        case 8: v = a * scalar; break;
        case 1: v = add_float((uint32_t)old, mul_float((uint32_t)a, (uint32_t)scalar)); break;
        case 5: v = sub_float((uint32_t)old, mul_float((uint32_t)a, (uint32_t)scalar)); break;
        case 9: v = mul_float((uint32_t)a, (uint32_t)scalar); break;
        default: v = doubling_high(s, extend(a, bits, 0), extend(scalar, bits, 0), bits, op == 13); break;
        }
        set(&r, i, bits, v);
    }
    write_reg(s, d, q, &r);
    return 0;
}

static void permute(ArmCpuState *s, unsigned op, unsigned size, unsigned d, unsigned m, int q) {
    Quad a = read_reg(s, d, q), b = read_reg(s, m, q), x = {{0, 0}}, y = {{0, 0}};
    unsigned bits = 8u << size, count = (q ? 128u : 64u) / bits, half = count / 2;
    assert(half); // no 64-bit elements (two_misc)
    for (unsigned i = 0; i < count; ++i) {
        switch (op) {
        case 0: x = b, y = a; break; // VSWP
        case 1:                      // VTRN
            set(&x, i, bits, i & 1 ? get(&b, i - 1, bits) : get(&a, i, bits));
            set(&y, i, bits, i & 1 ? get(&b, i, bits) : get(&a, i + 1, bits));
            break;
        case 2: { // VUZP
            const Quad *from = i < half ? &a : &b;
            unsigned at = i % half * 2;
            set(&x, i, bits, get(from, at, bits));
            set(&y, i, bits, get(from, at + 1, bits));
            break;
        }
        default: // VZIP
            set(&x, i, bits, get(i & 1 ? &b : &a, i / 2, bits));
            set(&y, i, bits, get(i & 1 ? &b : &a, half + i / 2, bits));
            break;
        }
    }
    write_reg(s, d, q, &x);
    if (d != m) write_reg(s, m, q, &y);
}

static uint64_t count_leading(uint64_t v, unsigned bits) {
    unsigned n = 0;
    while (n < bits && !(v >> (bits - 1 - n) & 1)) ++n;
    return n;
}

static int two_misc(ArmCpuState *s, uint32_t insn, unsigned d, unsigned m, int q) {
    unsigned size = field(insn, 18, 2), a = field(insn, 16, 2), op = field(insn, 7, 4), bits = 8u << size;
    if (a == 2 && (op == 4 || op == 5 || op == 6 || op == 12 || op == 14)) {
        // The ones that narrow or widen, where bit 6 is not Q.
        Quad r = {{0, 0}}, x;
        if (op == 6 || op == 14) { // VSHLL by the size, VCVT from half precision
            if (q || (d & 1) || size == 3 || (op == 14 && size != 1)) return -1;
            assert(bits <= 32);
            x = read_reg(s, m, 0);
            for (unsigned i = 0; i < 64 / bits; ++i) {
                uint64_t e = get(&x, i, bits);
                if (op == 6) set(&r, i, 2 * bits, e << bits);
                else set(&r, i, 32, half_to_float((uint32_t)e, 0));
            }
            if (op == 14)
                for (unsigned i = 0; i < 4; ++i)
                    if (is_nan((uint32_t)get(&r, i, 32))) set(&r, i, 32, DEFAULT_NAN);
            write_reg(s, d, 1, &r);
            return 0;
        }
        if ((m & 1) || size == 3 || (op == 12 && (q || size != 1))) return -1;
        x = read_reg(s, m, 1);
        for (unsigned i = 0; i < 64 / bits; ++i) {
            uint64_t e = get(&x, i, 2 * bits), v;
            if (op == 4 && !q) v = e;
            else if (op == 4) v = narrow(s, (uint64_t)extend(e, 2 * bits, 0), bits, 0, 1);
            else if (op == 5) v = narrow(s, q ? e : (uint64_t)extend(e, 2 * bits, 0), bits, q, 0);
            else v = is_nan((uint32_t)e) ? 0x7e00 : to_half((double)to_float((uint32_t)e), 0, NEAREST);
            set(&r, i, bits, v);
        }
        write_reg(s, d, 0, &r);
        return 0;
    }
    if (q && ((d | m) & 1)) return -1;
    if (a == 2 && op < 4) {
        if (size == 3 || (op == 0 && size) || (op >= 2 && size == 2 && !q)) return -1;
        permute(s, op, size, d, m, q);
        return 0;
    }
    int is_float = (a == 1 && (op & 8)) || a == 2 || (a == 3 && op != 8 && op != 9);
    if (size == 3 && !(a == 0 && op == 11)) return -1;
    if (is_float && size != 2) return -1;
    if (a == 0 && ((op < 3 && op + size >= 3) || op == 3 || op == 6 || op == 7 || ((op == 10 || op == 11) && size))) return -1;
    if (a == 1 && (op & 7) == 5) return -1;
    if (a == 2 && (op == 7 || op == 12 || op == 14)) return -1;
    if (a == 3 && op >= 8 && size != 2) return -1;
    Quad x = read_reg(s, m, q), old = read_reg(s, d, q), r = {{0, 0}};
    for (unsigned i = 0; i < (q ? 128u : 64u) / bits; ++i) {
        uint64_t e = get(&x, i, bits), v = 0;
        int64_t se = extend(e, bits, 0);
        uint32_t f = (uint32_t)e;
        if (a == 0) {
            switch (op) {
            case 0: case 1: case 2: v = get(&x, i ^ ((8u >> (op + size)) - 1), bits); break; // VREV64, 32, 16
            case 8: v = count_leading(se < 0 ? ~e & maximum(bits, 1) : e, bits) - 1; break;
            case 9: v = count_leading(e, bits); break;
            case 10: for (; e; e &= e - 1) ++v; break;
            case 11: v = ~e; break;
            case 14: v = saturate(s, se < 0 ? -se : se, bits, 0); break;
            case 15: v = saturate(s, -se, bits, 0); break;
            default: { // VPADDL, VPADAL
                if (i & 1) continue;
                int u = op & 1;
                v = (uint64_t)(extend(e, bits, u) + element(&x, i + 1, bits, u));
                if (op >= 12) v += get(&old, i / 2, 2 * bits);
                set(&r, i / 2, 2 * bits, v);
                continue;
            }
            }
        } else if (a == 1) {
            int fp = op >> 3, how = op & 7;
            if (how >= 6) {
                if (fp) v = how == 6 ? f & 0x7fffffff : negate(f);
                else v = (uint64_t)(how == 7 || se < 0 ? -se : se);
            } else if (fp) {
                static const uint8_t order[5] = {2, 1, 0, 1, 2};
                v = how < 3 ? compare(f, 0, order[how]) : compare(0, f, order[how]);
            } else {
                int yes = how == 0 ? se > 0 : how == 1 ? se >= 0 : how == 2 ? se == 0 : how == 3 ? se <= 0 : se < 0;
                v = yes ? ~UINT64_C(0) : 0;
            }
        } else if (a == 2) { // VRINTN, X, A, Z, M, P
            static const uint8_t modes[8] = {NEAREST, NEAREST, AWAY, ZERO, 0, DOWN, 0, UP};
            v = from_float((float)round_to(to_float(f), modes[op & 7]));
        } else if (op < 8) { // VCVTA, N, P, M
            static const uint8_t modes[4] = {AWAY, NEAREST, UP, DOWN};
            v = to_integer(to_float(f), modes[op >> 1], op & 1);
        } else {
            switch (op) {
            case 8: v = e >> 31 ? (uint64_t)estimate_reciprocal((unsigned)(e >> 23)) << 23 : UINT32_MAX; break;
            case 9: v = e >> 30 ? (uint64_t)estimate_root((unsigned)(e >> 23)) << 23 : UINT32_MAX; break;
            case 10: v = reciprocal_float(f); break;
            case 11: v = root_float(f); break;
            case 12: v = from_float((float)(int32_t)f); break;
            case 13: v = from_float((float)f); break;
            default: v = to_integer(to_float(f), ZERO, op & 1); break;
            }
        }
        set(&r, i, bits, v);
    }
    write_reg(s, d, q, &r);
    return 0;
}

static int table(ArmCpuState *s, uint32_t insn, unsigned d, unsigned n, unsigned m) {
    unsigned length = field(insn, 8, 2) + 1;
    if (n + length > 32) return -1;
    uint64_t index = s->d[m], old = s->d[d], r = 0;
    for (unsigned i = 0; i < 64; i += 8) {
        unsigned at = index >> i & 0xff;
        uint64_t v = insn & 0x40 ? old >> i & 0xff : 0;
        if (at < 8 * length) v = s->d[n + at / 8] >> (at % 8 * 8) & 0xff;
        r |= v << i;
    }
    s->d[d] = r;
    return 0;
}

static int by_immediate(ArmCpuState *s, uint32_t insn, unsigned op, int u, unsigned d, unsigned m, int q) {
    unsigned imm6 = field(insn, 16, 6), is64 = insn >> 7 & 1;
    unsigned bits = is64 ? 64 : imm6 & 32 ? 32 : imm6 & 16 ? 16 : 8;
    unsigned right = is64 ? 64 - imm6 : 2 * bits - imm6, left = is64 ? imm6 : imm6 - bits;
    Quad r = {{0, 0}};
    if (op == 8 || op == 9) { // narrowing, where bit 6 rounds
        if (is64 || (m & 1)) return -1;
        Quad x = read_reg(s, m, 1);
        for (unsigned i = 0; i < 64 / bits; ++i) {
            int from_unsigned = op == 9 && u;
            uint64_t v = shift_right(get(&x, i, 2 * bits), right, 2 * bits, from_unsigned, q);
            if (op == 9) v = narrow(s, v, bits, u, 0);
            else if (u) v = narrow(s, v, bits, 0, 1);
            set(&r, i, bits, v);
        }
        write_reg(s, d, 0, &r);
        return 0;
    }
    if (q && ((d | m) & 1)) return -1;
    Quad x = read_reg(s, m, q), old = read_reg(s, d, q);
    if (op == 14 || op == 15) { // fixed point
        if (is64 || !(imm6 & 32)) return -1;
        for (unsigned i = 0; i < (q ? 4u : 2u); ++i) {
            uint32_t e = (uint32_t)get(&x, i, 32);
            int fraction = 64 - (int)imm6;
            uint32_t v = op == 14 ? from_float((float)ldexp(u ? (double)e : (double)(int32_t)e, -fraction))
                                  : to_integer(ldexp((double)to_float(e), fraction), ZERO, u);
            set(&r, i, 32, v);
        }
        write_reg(s, d, q, &r);
        return 0;
    }
    if ((op == 4 || op == 6) && !u) return -1;
    if (op > 7) return -1;
    for (unsigned i = 0; i < (q ? 128u : 64u) / bits; ++i) {
        uint64_t e = get(&x, i, bits), o = get(&old, i, bits), v;
        switch (op) {
        case 0: v = shift_right(e, right, bits, u, 0); break;
        case 1: v = o + shift_right(e, right, bits, u, 0); break;
        case 2: v = shift_right(e, right, bits, u, 1); break;
        case 3: v = o + shift_right(e, right, bits, u, 1); break;
        case 4: { // VSRI
            uint64_t mask = right == bits ? 0 : maximum(bits, 1) >> right;
            v = (o & ~mask) | (right == bits ? 0 : e >> right);
            break;
        }
        case 5: v = u ? (o & ~(maximum(bits, 1) << left)) | e << left : e << left; break; // VSLI, VSHL
        case 6: v = shift_left_saturate(s, e, left, bits, 0, 1); break;
        default: v = shift_left_saturate(s, e, left, bits, u, 0); break;
        }
        set(&r, i, bits, v);
    }
    write_reg(s, d, q, &r);
    return 0;
}

int arm_neon_data(ArmCpuState *s, uint32_t insn) {
    int u = insn >> 24 & 1, q = insn >> 6 & 1;
    unsigned d = field(insn, 12, 4) | (insn >> 18 & 16), n = field(insn, 16, 4) | (insn >> 3 & 16);
    unsigned m = (insn & 15) | (insn >> 1 & 16), size = field(insn, 20, 2), op = field(insn, 8, 4);
    if (!(insn & 0x00800000)) return three_same(s, insn, op, u, size, d, n, m, q);
    if (insn & 0x10) return insn & 0x00380080 ? by_immediate(s, insn, op, u, d, m, q) : -1;
    if (size != 3) return q ? with_scalar(s, op, u, size, d, n, m) : three_different(s, op, u, size, d, n, m);
    if (!u) return -1; // VEXT is the IR's
    if (op < 8) return two_misc(s, insn, d, m, q);
    return op < 12 ? table(s, insn, d, n, m) : -1;
}

// ---- VFP ------------------------------------------------------------------------------------------

static double read_double(const ArmCpuState *s, unsigned d) {
    double v;
    memcpy(&v, &s->d[d], 8);
    return v;
}
static float read_single(const ArmCpuState *s, unsigned r) {
    float v;
    memcpy(&v, (const unsigned char *)s->d + 4 * r, 4);
    return v;
}
static void write_double(ArmCpuState *s, unsigned d, double v) {
    if (isnan(v)) s->d[d] = UINT64_C(0x7ff8000000000000); // as the IR's operations give it
    else memcpy(&s->d[d], &v, 8);
}
static void write_single(ArmCpuState *s, unsigned r, float v) {
    uint32_t bits = DEFAULT_NAN;
    if (!isnan(v)) memcpy(&bits, &v, 4);
    memcpy((unsigned char *)s->d + 4 * r, &bits, 4);
}
static void write_word(ArmCpuState *s, unsigned r, uint32_t v) { memcpy((unsigned char *)s->d + 4 * r, &v, 4); }

int arm_vfp_data(ArmCpuState *s, uint32_t insn) {
    int wide = insn >> 8 & 1, op6 = insn >> 6 & 1, op7 = insn >> 7 & 1;
    unsigned vd = field(insn, 12, 4), vn = field(insn, 16, 4), vm = insn & 15;
    unsigned sd = vd << 1 | (insn >> 22 & 1), sm = vm << 1 | (insn >> 5 & 1), sn = vn << 1 | (insn >> 7 & 1);
    unsigned dd = vd | (insn >> 18 & 16), dm = vm | (insn >> 1 & 16), dn = vn | (insn >> 3 & 16);
    int mode = (int)(s->fpscr >> ARM_FPSCR_RMODE_SHIFT & 3), alternative = s->fpscr >> 26 & 1;
    unsigned op = field(insn, 20, 4) & 0xb;
    if (insn >> 28 == 15) { // ARMv8's unconditional ones
        if (op == 8) { // VMAXNM, VMINNM
            if (wide) {
                double a = read_double(s, dn), b = read_double(s, dm);
                double r = a == b ? (signbit(a) != 0) == op6 ? a : b : op6 ? fmin(a, b) : fmax(a, b);
                write_double(s, dd, r);
            } else {
                float a = read_single(s, sn), b = read_single(s, sm);
                float r = a == b ? (signbit(a) != 0) == op6 ? a : b : op6 ? fminf(a, b) : fmaxf(a, b);
                write_single(s, sd, r);
            }
            return 0;
        }
        static const uint8_t modes[4] = {AWAY, NEAREST, UP, DOWN};
        double x = wide ? read_double(s, dm) : (double)read_single(s, sm);
        if (op != 0xb || !op6 || !(vn & 8)) return -1;
        if (vn & 4) {
            write_word(s, sd, to_integer(x, modes[vn & 3], !op7));
            return 0;
        }
        if (op7) return -1;
        x = round_to(x, modes[vn & 3]);
        if (wide) write_double(s, dd, x);
        else write_single(s, sd, (float)x);
        return 0;
    }
    if (op == 9 || op == 10) { // VFNMS, VFNMA, VFMA, VFMS
        if (wide) {
            double a = read_double(s, dn), acc = read_double(s, dd);
            write_double(s, dd, fma(op6 ? -a : a, read_double(s, dm), op == 9 ? -acc : acc));
        } else {
            float a = read_single(s, sn), acc = read_single(s, sd);
            write_single(s, sd, fmaf(op6 ? -a : a, read_single(s, sm), op == 9 ? -acc : acc));
        }
        return 0;
    }
    if (op != 11 || !op6) return -1;
    double x = wide ? read_double(s, dm) : (double)read_single(s, sm);
    switch (vn) {
    case 2: { // VCVTB, VCVTT from half precision
        uint32_t half, r;
        memcpy(&half, (unsigned char *)s->d + 4 * sm + (op7 ? 2 : 0), 2);
        half &= 0xffff;
        r = half_to_float(half, alternative);
        if (!wide) {
            write_word(s, sd, r);
        } else {
            float f;
            memcpy(&f, &r, 4);
            write_double(s, dd, (double)f);
        }
        return 0;
    }
    case 3: {
        uint16_t half = (uint16_t)to_half(x, alternative, mode);
        memcpy((unsigned char *)s->d + 4 * sd + (op7 ? 2 : 0), &half, 2);
        return 0;
    }
    case 6: case 7: // VRINTR, VRINTZ, VRINTX
        if (vn == 7 && op7) return -1;
        x = round_to(x, vn == 6 && op7 ? ZERO : mode);
        if (wide) write_double(s, dd, x);
        else write_single(s, sd, (float)x);
        return 0;
    case 12: case 13: write_word(s, sd, to_integer(x, op7 ? ZERO : mode, vn == 12)); return 0;
    case 10: case 11: case 14: case 15: { // fixed point, in the destination register
        unsigned bits = op7 ? 32 : 16, fraction = vm << 1 | (insn >> 5 & 1);
        int u = vn & 1;
        if (fraction > bits) return -1;
        fraction = bits - fraction;
        uint32_t raw;
        memcpy(&raw, (unsigned char *)s->d + (wide ? 8 * dd : 4 * sd), 4);
        if (vn < 12) {
            double v = bits == 32 ? (u ? (double)raw : (double)(int32_t)raw) : (u ? (double)(uint16_t)raw : (double)(int16_t)(uint16_t)raw);
            v = ldexp(v, -(int)fraction);
            if (wide) write_double(s, dd, v);
            else write_single(s, sd, (float)v);
            return 0;
        }
        x = ldexp(wide ? read_double(s, dd) : (double)read_single(s, sd), (int)fraction);
        uint32_t r;
        if (bits == 32) {
            r = to_integer(x, ZERO, u);
        } else {
            double low = u ? 0 : -32768, high = u ? 65535 : 32767;
            x = isnan(x) ? 0 : trunc(x);
            r = (uint32_t)(int32_t)(x < low ? low : x > high ? high : x);
        }
        if (wide) s->d[dd] = u ? r : (uint64_t)(int64_t)(int32_t)r;
        else write_word(s, sd, r);
        return 0;
    }
    default: return -1;
    }
}

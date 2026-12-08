// What the SSE instructions compute (sse.h), in standard C without the C library's mathematics:
// rounding to an integer and the square root are written here, so that the result is the same on
// every host and no build needs libm.

#include "sse.h"
#include "cpu_state.h"

#include <string.h>

static const char *const op_names[X86_SSE_OP_COUNT] = {
#define X86_SSE_NAME(name) #name,
    X86_SSE_OPS(X86_SSE_NAME)
#undef X86_SSE_NAME
};

const char *x86_sse_op_name(X86SseOp op) { return (unsigned)op < X86_SSE_OP_COUNT ? op_names[op] : "?"; }

// ---- Lanes -----------------------------------------------------------------------------------

static uint64_t ld(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static void st(uint8_t *p, uint64_t v, unsigned n) {
    for (unsigned i = 0; i < n; ++i) p[i] = (uint8_t)(v >> (8 * i));
}
static uint64_t mask(unsigned n) { return n >= 8 ? UINT64_MAX : (UINT64_C(1) << (8 * n)) - 1; }
static int64_t sx(uint64_t v, unsigned n) {
    if (n >= 8) return v <= (uint64_t)INT64_MAX ? (int64_t)v : -(int64_t)(~v) - 1;
    uint64_t sign = UINT64_C(1) << (8 * n - 1);
    v &= mask(n);
    return v & sign ? (int64_t)v - (int64_t)(sign << 1) : (int64_t)v;
}
static uint64_t sat_s(int64_t v, unsigned n) {
    int64_t hi = (int64_t)(mask(n) >> 1), lo = -hi - 1;
    return (uint64_t)(v > hi ? hi : v < lo ? lo : v) & mask(n);
}
static uint64_t sat_u(int64_t v, unsigned n) {
    int64_t hi = (int64_t)mask(n);
    return (uint64_t)(v > hi ? hi : v < 0 ? 0 : v);
}

// ---- Floating point ------------------------------------------------------------------------

enum { MX_DAZ = 1u << 6, MX_UM = 1u << 11, MX_RC_SHIFT = 13, MX_FTZ = 1u << 15 };
enum { RC_NEAREST, RC_DOWN, RC_UP, RC_ZERO };

static float f32(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}
static uint32_t b32(float f) {
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}
static double f64(uint64_t b) {
    double f;
    memcpy(&f, &b, 8);
    return f;
}
static uint64_t b64(double f) {
    uint64_t b;
    memcpy(&b, &f, 8);
    return b;
}

static int nan32(uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x7fffffu); }
static int nan64(uint64_t x) {
    return (x & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) && (x & UINT64_C(0xfffffffffffff));
}
#define NAN32 UINT32_C(0xffc00000)
#define NAN64 UINT64_C(0xfff8000000000000)
#define QUIET32 UINT32_C(0x00400000)
#define QUIET64 UINT64_C(0x0008000000000000)

static uint32_t daz32(uint32_t x, uint32_t mx) {
    return (mx & MX_DAZ) && !(x & 0x7f800000u) ? x & 0x80000000u : x;
}
static uint64_t daz64(uint64_t x, uint32_t mx) {
    return (mx & MX_DAZ) && !(x & UINT64_C(0x7ff0000000000000)) ? x & (UINT64_C(1) << 63) : x;
}
static uint32_t ftz32(uint32_t x, uint32_t mx) {
    return (mx & MX_FTZ) && (mx & MX_UM) && !(x & 0x7f800000u) ? x & 0x80000000u : x;
}
static uint64_t ftz64(uint64_t x, uint32_t mx) {
    return (mx & MX_FTZ) && (mx & MX_UM) && !(x & UINT64_C(0x7ff0000000000000)) ? x & (UINT64_C(1) << 63) : x;
}

// x rounded to an integer (still a double): ties to even, down, up or toward zero.
static double round_int(double x, int rc) {
    uint64_t b = b64(x);
    int e = (int)((b >> 52) & 0x7ff) - 1023;
    if (e >= 52) return x; // already an integer, or not a number
    int negative = (int)(b >> 63);
    uint64_t sign = b & (UINT64_C(1) << 63);
    double t; // toward zero
    if (e < 0) {
        t = f64(sign);
    } else {
        uint64_t frac = (UINT64_C(1) << (52 - e)) - 1;
        t = f64(b & ~frac);
    }
    if (t == x) return x;
    switch (rc) {
    case RC_ZERO: return t;
    case RC_DOWN: return negative ? t - 1.0 : t;
    case RC_UP: return negative ? t : t + 1.0;
    default: {
        double diff = negative ? t - x : x - t; // the dropped part, in (0, 1)
        double away = negative ? t - 1.0 : t + 1.0;
        if (diff > 0.5) return away;
        if (diff < 0.5) return t;
        // A tie: to the even one of t and away. t's last integer bit decides.
        uint64_t ti = (uint64_t)(negative ? -t : t);
        return ti & 1 ? away : t;
    }
    }
}

// The correctly rounded square root of a non-negative finite x, from integers.
static double sqrt_pos(double x) {
    uint64_t b = b64(x);
    if (!b) return x;
    int e = (int)((b >> 52) & 0x7ff);
    uint64_t m = b & UINT64_C(0xfffffffffffff);
    if (e == 0) { // subnormal: normalize
        e = 1;
        while (!(m & (UINT64_C(1) << 52))) m <<= 1, --e;
    } else {
        m |= UINT64_C(1) << 52;
    }
    int exp = e - 1023; // x = m * 2^(exp - 52), m in [2^52, 2^53)
    if (exp & 1) m <<= 1, --exp;
    // sqrt(x) = sqrt(m * 2^(exp-52)) = sqrt(m * 2^62) * 2^((exp - 52 - 62) / 2): m * 2^62 < 2^116, so
    // its root is below 2^58; root bit by bit, with the remainder for the sticky bit.
    uint64_t hi = m >> 2, lo = m << 62; // m * 2^62 as 128 bits
    uint64_t root = 0, rem_hi = 0, rem_lo = 0;
    for (int i = 0; i < 64; ++i) {
        // bring down two bits
        rem_hi = (rem_hi << 2) | (rem_lo >> 62);
        rem_lo = (rem_lo << 2) | (hi >> 62);
        hi = (hi << 2) | (lo >> 62);
        lo <<= 2;
        uint64_t trial_lo = (root << 2) | 1, trial_hi = root >> 62;
        root <<= 1;
        if (rem_hi > trial_hi || (rem_hi == trial_hi && rem_lo >= trial_lo)) {
            uint64_t borrow = rem_lo < trial_lo;
            rem_lo -= trial_lo;
            rem_hi -= trial_hi + borrow;
            root |= 1;
        }
    }
    // root = floor(sqrt(m * 2^62)), in [2^57, 2^58); the remainder says whether anything is below.
    int sticky = rem_hi || rem_lo;
    // root < 2^58 and >= 2^57: 58 bits; keep 53, round the 5 below.
    int shift = 63 - __builtin_clzll(root) - 52;
    uint64_t q = root >> shift, rest = root & ((UINT64_C(1) << shift) - 1), half = UINT64_C(1) << (shift - 1);
    if (rest > half || (rest == half && (sticky || (q & 1)))) ++q;
    int rexp = (exp - 52 - 62) / 2 + shift + 52; // the result's exponent for q in [2^52, 2^53)
    if (q >> 53) q >>= 1, ++rexp;
    return f64(((uint64_t)(rexp + 1023) << 52) | (q & UINT64_C(0xfffffffffffff)));
}

static uint64_t sqrt64(uint64_t a, uint32_t mx) {
    a = daz64(a, mx);
    if (nan64(a)) return a | QUIET64;
    if ((a >> 63) && (a << 1)) return NAN64; // negative, not -0
    if ((a & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000)) return a; // +inf
    if (a >> 63) return a; // -0
    return b64(sqrt_pos(f64(a)));
}
static uint32_t sqrt32(uint32_t a, uint32_t mx) {
    a = daz32(a, mx);
    if (nan32(a)) return a | QUIET32;
    if ((a >> 31) && (a << 1)) return NAN32;
    if ((a & 0x7f800000u) == 0x7f800000u || (a >> 31)) return a;
    // Double has more than twice float's precision and two bits: rounding the double root again
    // is exact.
    return b32((float)sqrt_pos((double)f32(a)));
}

enum { F_ADD, F_SUB, F_MUL, F_DIV, F_MIN, F_MAX };

static uint32_t fop32(int op, uint32_t a, uint32_t b, uint32_t mx) {
    a = daz32(a, mx), b = daz32(b, mx);
    float x = f32(a), y = f32(b);
    if (op == F_MIN || op == F_MAX) {
        if (nan32(a) || nan32(b)) return b;
        return (op == F_MIN ? x < y : x > y) ? a : b;
    }
    if (nan32(a)) return a | QUIET32;
    if (nan32(b)) return b | QUIET32;
    float r = op == F_ADD ? x + y : op == F_SUB ? x - y : op == F_MUL ? x * y : x / y;
    uint32_t rb = b32(r);
    return nan32(rb) ? NAN32 : ftz32(rb, mx);
}
static uint64_t fop64(int op, uint64_t a, uint64_t b, uint32_t mx) {
    a = daz64(a, mx), b = daz64(b, mx);
    double x = f64(a), y = f64(b);
    if (op == F_MIN || op == F_MAX) {
        if (nan64(a) || nan64(b)) return b;
        return (op == F_MIN ? x < y : x > y) ? a : b;
    }
    if (nan64(a)) return a | QUIET64;
    if (nan64(b)) return b | QUIET64;
    double r = op == F_ADD ? x + y : op == F_SUB ? x - y : op == F_MUL ? x * y : x / y;
    uint64_t rb = b64(r);
    return nan64(rb) ? NAN64 : ftz64(rb, mx);
}

static int fcmp(unsigned pred, double x, double y, int unordered) {
    switch (pred & 7) {
    case 0: return !unordered && x == y;
    case 1: return !unordered && x < y;
    case 2: return !unordered && x <= y;
    case 3: return unordered;
    case 4: return unordered || x != y;
    case 5: return unordered || !(x < y);
    case 6: return unordered || !(x <= y);
    default: return !unordered;
    }
}

static uint64_t to_double_bits(uint32_t a, uint32_t mx) {
    a = daz32(a, mx);
    if (nan32(a)) return ((uint64_t)(a & 0x80000000u) << 32) | UINT64_C(0x7ff8000000000000) | ((uint64_t)(a & 0x3fffffu) << 29);
    return b64((double)f32(a));
}

// Rounding other than to nearest, for the conversions that narrow (MXCSR.RC): `nearest` is the
// result rounded to nearest (what C's conversions give), `above` says whether the exact value is
// above it (1), below (-1) or the same (0); the result is the neighbour that rc asks for.
static uint32_t step32(uint32_t x, int up) { // the next float toward +inf (up) or -inf
    if ((x & 0x7fffffffu) == 0) return up ? 1u : 0x80000001u;
    return (x >> 31) == (unsigned)!up ? x + 1 : x - 1;
}
static uint64_t step64(uint64_t x, int up) {
    if ((x & ~(UINT64_C(1) << 63)) == 0) return up ? 1u : (UINT64_C(1) << 63) | 1u;
    return (x >> 63) == (uint64_t)!up ? x + 1 : x - 1;
}
static int toward(int above, int negative, int rc) { // 1: step up, -1: step down, 0: keep
    if (!above || rc == RC_NEAREST) return 0;
    if (rc == RC_UP) return above > 0;
    if (rc == RC_DOWN) return -(above < 0);
    return negative ? (above > 0) : -(above < 0); // toward zero
}
static uint32_t rounded32(uint32_t nearest, int above, int rc) {
    int t = toward(above, (int)(nearest >> 31), rc);
    return t ? step32(nearest, t > 0) : nearest;
}
static uint64_t rounded64(uint64_t nearest, int above, int rc) {
    int t = toward(above, (int)(nearest >> 63), rc);
    return t ? step64(nearest, t > 0) : nearest;
}
static int rc_of(uint32_t mx) { return (int)((mx >> MX_RC_SHIFT) & 3); }

static uint32_t to_float_bits(uint64_t a, uint32_t mx) {
    a = daz64(a, mx);
    if (nan64(a)) return (uint32_t)((a >> 32) & 0x80000000u) | 0x7fc00000u | (uint32_t)((a >> 29) & 0x3fffffu);
    double d = f64(a);
    float f = (float)d;
    int above = d > (double)f ? 1 : d < (double)f ? -1 : 0;
    return ftz32(rounded32(b32(f), above, rc_of(mx)), mx);
}

// An integer to a float or a double, rounded by MXCSR.RC.
static uint32_t int_to_float_bits(int64_t v, uint32_t mx) {
    float f = (float)v;
    int above = f >= 9223372036854775808.0f ? -1 : v > (int64_t)f ? 1 : v < (int64_t)f ? -1 : 0;
    return rounded32(b32(f), above, rc_of(mx));
}
static uint64_t int_to_double_bits(int64_t v, uint32_t mx) {
    double f = (double)v;
    int above = f >= 9223372036854775808.0 ? -1 : v > (int64_t)f ? 1 : v < (int64_t)f ? -1 : 0;
    return rounded64(b64(f), above, rc_of(mx));
}

// A double to an integer of `bits` bits, rounded by rc: the integer indefinite (the most negative)
// when it is not a number or out of range.
static uint64_t to_int(double x, unsigned bits, int rc) {
    uint64_t indefinite = UINT64_C(1) << (bits - 1);
    if (x != x) return indefinite;
    double r = round_int(x, rc);
    double limit = bits == 32 ? 2147483648.0 : 9223372036854775808.0;
    if (!(r >= -limit && r < limit)) return indefinite;
    int64_t v = (int64_t)r;
    return (uint64_t)v & mask(bits / 8);
}


static uint32_t round32(uint32_t a, unsigned imm, uint32_t mx) {
    a = daz32(a, mx);
    if (nan32(a)) return a | QUIET32;
    int rc = imm & 4 ? rc_of(mx) : (int)(imm & 3);
    float r = (float)round_int((double)f32(a), rc);
    return b32(r) | (a & 0x80000000u); // a rounded zero keeps the sign
}
static uint64_t round64(uint64_t a, unsigned imm, uint32_t mx) {
    a = daz64(a, mx);
    if (nan64(a)) return a | QUIET64;
    int rc = imm & 4 ? rc_of(mx) : (int)(imm & 3);
    return b64(round_int(f64(a), rc)) | (a & (UINT64_C(1) << 63));
}

// COMISS and the like: ZF, PF, CF as RFLAGS bits.
static uint64_t compare_flags(double x, double y, int unordered) {
    if (unordered) return 0x45;
    if (x < y) return 0x1;
    if (x == y) return 0x40;
    return 0;
}

// ---- CRC32 (Castagnoli) --------------------------------------------------------------------

static uint32_t crc32c(uint32_t crc, uint64_t data, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        crc ^= (uint32_t)(data >> (8 * i)) & 0xff;
        for (int k = 0; k < 8; ++k) crc = crc & 1 ? (crc >> 1) ^ 0x82f63b78u : crc >> 1;
    }
    return crc;
}

// ---- The helper ------------------------------------------------------------------------------

static uint64_t lane_op(X86SseOp op, uint64_t x, uint64_t y, unsigned n) {
    int64_t a = sx(x, n), b = sx(y, n);
    switch (op) {
    case X86_SSE_PADDB: case X86_SSE_PADDW: case X86_SSE_PADDD: case X86_SSE_PADDQ: return (x + y) & mask(n);
    case X86_SSE_PSUBB: case X86_SSE_PSUBW: case X86_SSE_PSUBD: case X86_SSE_PSUBQ: return (x - y) & mask(n);
    case X86_SSE_PADDSB: case X86_SSE_PADDSW: return sat_s(a + b, n);
    case X86_SSE_PSUBSB: case X86_SSE_PSUBSW: return sat_s(a - b, n);
    case X86_SSE_PADDUSB: case X86_SSE_PADDUSW: return sat_u((int64_t)(x + y), n);
    case X86_SSE_PSUBUSB: case X86_SSE_PSUBUSW: return sat_u((int64_t)x - (int64_t)y, n);
    case X86_SSE_PCMPEQB: case X86_SSE_PCMPEQW: case X86_SSE_PCMPEQD: case X86_SSE_PCMPEQQ: return x == y ? mask(n) : 0;
    case X86_SSE_PCMPGTB: case X86_SSE_PCMPGTW: case X86_SSE_PCMPGTD: case X86_SSE_PCMPGTQ: return a > b ? mask(n) : 0;
    case X86_SSE_PMINUB: case X86_SSE_PMINUW: case X86_SSE_PMINUD: return x < y ? x : y;
    case X86_SSE_PMAXUB: case X86_SSE_PMAXUW: case X86_SSE_PMAXUD: return x > y ? x : y;
    case X86_SSE_PMINSB: case X86_SSE_PMINSW: case X86_SSE_PMINSD: return a < b ? x : y;
    case X86_SSE_PMAXSB: case X86_SSE_PMAXSW: case X86_SSE_PMAXSD: return a > b ? x : y;
    case X86_SSE_PAVGB: case X86_SSE_PAVGW: return (x + y + 1) >> 1;
    case X86_SSE_PMULLW: case X86_SSE_PMULLD: return (uint64_t)(a * b) & mask(n);
    case X86_SSE_PMULHW: return (uint64_t)((a * b) >> 16) & 0xffff;
    case X86_SSE_PMULHUW: return ((x * y) >> 16) & 0xffff;
    case X86_SSE_PMULHRSW: return (uint64_t)((((a * b) >> 14) + 1) >> 1) & 0xffff;
    case X86_SSE_PSIGNB: case X86_SSE_PSIGNW: case X86_SSE_PSIGND: return b < 0 ? (0 - x) & mask(n) : b == 0 ? 0 : x;
    case X86_SSE_AND: return x & y;
    case X86_SSE_ANDN: return ~x & y;
    case X86_SSE_OR: return x | y;
    case X86_SSE_XOR: return x ^ y;
    default: return 0;
    }
}

static unsigned lane_size(X86SseOp op) {
    switch (op) {
    case X86_SSE_PADDB: case X86_SSE_PSUBB: case X86_SSE_PADDSB: case X86_SSE_PSUBSB: case X86_SSE_PADDUSB:
    case X86_SSE_PSUBUSB: case X86_SSE_PCMPEQB: case X86_SSE_PCMPGTB: case X86_SSE_PMINUB: case X86_SSE_PMAXUB:
    case X86_SSE_PMINSB: case X86_SSE_PMAXSB: case X86_SSE_PAVGB: case X86_SSE_PSIGNB:
        return 1;
    case X86_SSE_PADDW: case X86_SSE_PSUBW: case X86_SSE_PADDSW: case X86_SSE_PSUBSW: case X86_SSE_PADDUSW:
    case X86_SSE_PSUBUSW: case X86_SSE_PCMPEQW: case X86_SSE_PCMPGTW: case X86_SSE_PMINUW: case X86_SSE_PMAXUW:
    case X86_SSE_PMINSW: case X86_SSE_PMAXSW: case X86_SSE_PAVGW: case X86_SSE_PMULLW: case X86_SSE_PMULHW:
    case X86_SSE_PMULHUW: case X86_SSE_PMULHRSW: case X86_SSE_PSIGNW:
        return 2;
    case X86_SSE_PADDD: case X86_SSE_PSUBD: case X86_SSE_PCMPEQD: case X86_SSE_PCMPGTD: case X86_SSE_PMINUD:
    case X86_SSE_PMAXUD: case X86_SSE_PMINSD: case X86_SSE_PMAXSD: case X86_SSE_PMULLD: case X86_SSE_PSIGND:
        return 4;
    default:
        return 8;
    }
}

// Shifts of every lane of n bytes by count bits.
static void shift_lanes(uint8_t *r, const uint8_t *a, unsigned n, uint64_t count, int kind /* 0 left, 1 right, 2 arith */) {
    for (unsigned i = 0; i < 16; i += n) {
        uint64_t x = ld(a + i, n), v;
        if (kind == 2) {
            uint64_t c = count >= 8 * n ? 8 * n - 1 : count;
            v = (uint64_t)(sx(x, n) >> c) & mask(n);
        } else if (count >= 8 * n) {
            v = 0;
        } else {
            v = (kind ? x >> count : x << count) & mask(n);
        }
        st(r + i, v, n);
    }
}

static void unpack(uint8_t *r, const uint8_t *a, const uint8_t *b, unsigned n, int high) {
    uint8_t t[16];
    unsigned from = high ? 8 : 0;
    for (unsigned i = 0; i < 8 / n; ++i) {
        memcpy(t + 2 * i * n, a + from + i * n, n);
        memcpy(t + (2 * i + 1) * n, b + from + i * n, n);
    }
    memcpy(r, t, 16);
}

static void pack(uint8_t *r, const uint8_t *a, const uint8_t *b, unsigned n, int is_signed) {
    uint8_t t[16];
    unsigned half = n / 2, count = 16 / n;
    for (unsigned i = 0; i < 2 * count; ++i) {
        const uint8_t *src = i < count ? a + i * n : b + (i - count) * n;
        int64_t v = sx(ld(src, n), n);
        st(t + i * half, is_signed ? sat_s(v, half) : sat_u(v, half), half);
    }
    memcpy(r, t, 16);
}

static void move_extend(uint8_t *r, const uint8_t *s, unsigned from, unsigned to, int is_signed) {
    uint8_t t[16];
    for (unsigned i = 0; i < 16 / to; ++i) {
        uint64_t v = ld(s + i * from, from);
        st(t + i * to, is_signed ? (uint64_t)sx(v, from) & mask(to) : v, to);
    }
    memcpy(r, t, 16);
}

static void horizontal(X86SseOp op, uint8_t *r, const uint8_t *a, const uint8_t *b) {
    unsigned n = op == X86_SSE_PHADDD || op == X86_SSE_PHSUBD ? 4 : 2, half = 8 / n;
    int sub = op == X86_SSE_PHSUBW || op == X86_SSE_PHSUBD || op == X86_SSE_PHSUBSW;
    int sat = op == X86_SSE_PHADDSW || op == X86_SSE_PHSUBSW;
    uint8_t t[16];
    for (unsigned i = 0; i < 2 * half; ++i) {
        const uint8_t *src = i < half ? a + 2 * i * n : b + 2 * (i - half) * n;
        int64_t x = sx(ld(src, n), n), y = sx(ld(src + n, n), n);
        int64_t v = sub ? x - y : x + y;
        st(t + i * n, sat ? sat_s(v, n) : (uint64_t)v & mask(n), n);
    }
    memcpy(r, t, 16);
}

typedef uint64_t (*Fop64)(int op, uint64_t a, uint64_t b, uint32_t mx);

static uint64_t fop32_wide(int op, uint64_t a, uint64_t b, uint32_t mx) { return fop32(op, (uint32_t)a, (uint32_t)b, mx); }

// A floating-point operation on lanes of n bytes (4, 8); scalar: the lowest lane only.
static void float_lanes(uint8_t *r, const uint8_t *a, const uint8_t *b, unsigned n, int scalar, int fop, uint32_t mx) {
    Fop64 f = n == 4 ? fop32_wide : fop64;
    for (unsigned i = 0; i < (scalar ? n : 16u); i += n) st(r + i, f(fop, ld(a + i, n), ld(b + i, n), mx), n);
}

static uint64_t helper(void *state, uint64_t desc, uint64_t src_offset, uint64_t imm_arg) {
    X86CpuState *s = state;
    X86SseOp op = (X86SseOp)(desc & 0xffff);
    unsigned dst = (unsigned)(desc >> X86_SSE_DST_SHIFT) & 15, imm = (unsigned)imm_arg & 0xff;
    int w = (desc & X86_SSE_W) != 0;
    uint8_t *d = s->fx + X86_FX_XMM + 16 * dst;
    uint8_t a[16], b[16], r[16];
    memcpy(a, d, 16);
    memcpy(b, (uint8_t *)state + src_offset, 16);
    memcpy(r, a, 16);
    uint32_t mx = (uint32_t)ld(s->fx + X86_FX_MXCSR, 4);
    uint64_t ret = 0;
    int write = 1;
    switch (op) {
    case X86_SSE_MOV128: memcpy(r, b, 16); break;
    case X86_SSE_MOVSS_LOAD: memset(r, 0, 16); memcpy(r, b, 4); break;
    case X86_SSE_MOVSS_REG: memcpy(r, b, 4); break;
    case X86_SSE_MOVSD_LOAD: memset(r, 0, 16); memcpy(r, b, 8); break;
    case X86_SSE_MOVSD_REG: case X86_SSE_MOVLO64: memcpy(r, b, 8); break;
    case X86_SSE_MOVD_ZX: memset(r, 0, 16); memcpy(r, b, 4); break;
    case X86_SSE_MOVQ_ZX: memset(r, 0, 16); memcpy(r, b, 8); break;
    case X86_SSE_MOVHI64: memcpy(r + 8, b, 8); break;
    case X86_SSE_MOVHLPS: memcpy(r, b + 8, 8); break;
    case X86_SSE_MOVDDUP: memcpy(r, b, 8); memcpy(r + 8, b, 8); break;
    case X86_SSE_MOVSHDUP: case X86_SSE_MOVSLDUP: {
        unsigned from = op == X86_SSE_MOVSHDUP ? 4 : 0;
        for (unsigned i = 0; i < 16; i += 8) memcpy(r + i, b + i + from, 4), memcpy(r + i + 4, b + i + from, 4);
        break;
    }
    case X86_SSE_AND: case X86_SSE_ANDN: case X86_SSE_OR: case X86_SSE_XOR:
        for (unsigned i = 0; i < 16; i += 8) st(r + i, lane_op(op, ld(a + i, 8), ld(b + i, 8), 8), 8);
        break;
    case X86_SSE_PADDB: case X86_SSE_PADDW: case X86_SSE_PADDD: case X86_SSE_PADDQ: case X86_SSE_PSUBB:
    case X86_SSE_PSUBW: case X86_SSE_PSUBD: case X86_SSE_PSUBQ: case X86_SSE_PADDSB: case X86_SSE_PADDSW:
    case X86_SSE_PADDUSB: case X86_SSE_PADDUSW: case X86_SSE_PSUBSB: case X86_SSE_PSUBSW: case X86_SSE_PSUBUSB:
    case X86_SSE_PSUBUSW: case X86_SSE_PCMPEQB: case X86_SSE_PCMPEQW: case X86_SSE_PCMPEQD: case X86_SSE_PCMPEQQ:
    case X86_SSE_PCMPGTB: case X86_SSE_PCMPGTW: case X86_SSE_PCMPGTD: case X86_SSE_PCMPGTQ: case X86_SSE_PMINUB:
    case X86_SSE_PMINUW: case X86_SSE_PMINUD: case X86_SSE_PMINSB: case X86_SSE_PMINSW: case X86_SSE_PMINSD:
    case X86_SSE_PMAXUB: case X86_SSE_PMAXUW: case X86_SSE_PMAXUD: case X86_SSE_PMAXSB: case X86_SSE_PMAXSW:
    case X86_SSE_PMAXSD: case X86_SSE_PAVGB: case X86_SSE_PAVGW: case X86_SSE_PMULLW: case X86_SSE_PMULLD:
    case X86_SSE_PMULHW: case X86_SSE_PMULHUW: case X86_SSE_PMULHRSW: case X86_SSE_PSIGNB: case X86_SSE_PSIGNW:
    case X86_SSE_PSIGND: {
        unsigned n = lane_size(op);
        for (unsigned i = 0; i < 16; i += n) st(r + i, lane_op(op, ld(a + i, n), ld(b + i, n), n), n);
        break;
    }
    case X86_SSE_PMULUDQ: case X86_SSE_PMULDQ:
        for (unsigned i = 0; i < 16; i += 8) {
            uint64_t x = ld(a + i, 4), y = ld(b + i, 4);
            st(r + i, op == X86_SSE_PMULUDQ ? x * y : (uint64_t)(sx(x, 4) * sx(y, 4)), 8);
        }
        break;
    case X86_SSE_PMADDWD:
        for (unsigned i = 0; i < 16; i += 4) {
            int64_t v = sx(ld(a + i, 2), 2) * sx(ld(b + i, 2), 2) + sx(ld(a + i + 2, 2), 2) * sx(ld(b + i + 2, 2), 2);
            st(r + i, (uint64_t)v & 0xffffffffu, 4);
        }
        break;
    case X86_SSE_PMADDUBSW:
        for (unsigned i = 0; i < 16; i += 2) {
            int64_t v = (int64_t)a[i] * sx(b[i], 1) + (int64_t)a[i + 1] * sx(b[i + 1], 1);
            st(r + i, sat_s(v, 2), 2);
        }
        break;
    case X86_SSE_PSADBW:
        for (unsigned i = 0; i < 16; i += 8) {
            uint64_t sum = 0;
            for (unsigned k = 0; k < 8; ++k) sum += a[i + k] > b[i + k] ? a[i + k] - b[i + k] : b[i + k] - a[i + k];
            st(r + i, sum, 8);
        }
        break;
    case X86_SSE_PABSB: case X86_SSE_PABSW: case X86_SSE_PABSD: {
        unsigned n = op == X86_SSE_PABSB ? 1 : op == X86_SSE_PABSW ? 2 : 4;
        for (unsigned i = 0; i < 16; i += n) {
            int64_t v = sx(ld(b + i, n), n);
            st(r + i, (uint64_t)(v < 0 ? -v : v) & mask(n), n);
        }
        break;
    }
    case X86_SSE_PHADDW: case X86_SSE_PHADDD: case X86_SSE_PHADDSW: case X86_SSE_PHSUBW: case X86_SSE_PHSUBD:
    case X86_SSE_PHSUBSW:
        horizontal(op, r, a, b);
        break;
    case X86_SSE_PHMINPOSUW: {
        unsigned best = 0;
        for (unsigned i = 1; i < 8; ++i)
            if (ld(b + 2 * i, 2) < ld(b + 2 * best, 2)) best = i;
        memset(r, 0, 16);
        st(r, ld(b + 2 * best, 2), 2);
        st(r + 2, best, 2);
        break;
    }
    case X86_SSE_PSLLW: case X86_SSE_PSLLD: case X86_SSE_PSLLQ: case X86_SSE_PSRLW: case X86_SSE_PSRLD:
    case X86_SSE_PSRLQ: case X86_SSE_PSRAW: case X86_SSE_PSRAD: case X86_SSE_PSLLWI: case X86_SSE_PSLLDI:
    case X86_SSE_PSLLQI: case X86_SSE_PSRLWI: case X86_SSE_PSRLDI: case X86_SSE_PSRLQI: case X86_SSE_PSRAWI:
    case X86_SSE_PSRADI: {
        static const struct { uint8_t n, kind; } shifts[] = {{2, 0}, {4, 0}, {8, 0}, {2, 1}, {4, 1}, {8, 1}, {2, 2}, {4, 2}};
        int by_imm = op >= X86_SSE_PSLLWI;
        unsigned k = (unsigned)(op - (by_imm ? X86_SSE_PSLLWI : X86_SSE_PSLLW));
        uint64_t count = by_imm ? imm : ld(b, 8);
        shift_lanes(r, by_imm ? b : a, shifts[k].n, count, shifts[k].kind);
        break;
    }
    case X86_SSE_PSLLDQ: case X86_SSE_PSRLDQ: {
        memset(r, 0, 16);
        unsigned n = imm > 16 ? 16 : imm;
        if (op == X86_SSE_PSLLDQ) memcpy(r + n, b, 16 - n);
        else memcpy(r, b + n, 16 - n);
        break;
    }
    case X86_SSE_PUNPCKLBW: unpack(r, a, b, 1, 0); break;
    case X86_SSE_PUNPCKLWD: unpack(r, a, b, 2, 0); break;
    case X86_SSE_PUNPCKLDQ: unpack(r, a, b, 4, 0); break;
    case X86_SSE_PUNPCKLQDQ: unpack(r, a, b, 8, 0); break;
    case X86_SSE_PUNPCKHBW: unpack(r, a, b, 1, 1); break;
    case X86_SSE_PUNPCKHWD: unpack(r, a, b, 2, 1); break;
    case X86_SSE_PUNPCKHDQ: unpack(r, a, b, 4, 1); break;
    case X86_SSE_PUNPCKHQDQ: unpack(r, a, b, 8, 1); break;
    case X86_SSE_PACKSSWB: pack(r, a, b, 2, 1); break;
    case X86_SSE_PACKSSDW: pack(r, a, b, 4, 1); break;
    case X86_SSE_PACKUSWB: pack(r, a, b, 2, 0); break;
    case X86_SSE_PACKUSDW: pack(r, a, b, 4, 0); break;
    case X86_SSE_PSHUFD:
        for (unsigned i = 0; i < 4; ++i) memcpy(r + 4 * i, b + 4 * ((imm >> (2 * i)) & 3), 4);
        break;
    case X86_SSE_PSHUFLW: case X86_SSE_PSHUFHW: {
        unsigned base = op == X86_SSE_PSHUFHW ? 8 : 0;
        memcpy(r, b, 16);
        for (unsigned i = 0; i < 4; ++i) memcpy(r + base + 2 * i, b + base + 2 * ((imm >> (2 * i)) & 3), 2);
        break;
    }
    case X86_SSE_SHUFPS:
        for (unsigned i = 0; i < 4; ++i) memcpy(r + 4 * i, (i < 2 ? a : b) + 4 * ((imm >> (2 * i)) & 3), 4);
        break;
    case X86_SSE_SHUFPD:
        memcpy(r, a + 8 * (imm & 1), 8);
        memcpy(r + 8, b + 8 * ((imm >> 1) & 1), 8);
        break;
    case X86_SSE_PSHUFB:
        for (unsigned i = 0; i < 16; ++i) r[i] = b[i] & 0x80 ? 0 : a[b[i] & 15];
        break;
    case X86_SSE_PALIGNR: {
        uint8_t cat[32];
        memcpy(cat, b, 16);
        memcpy(cat + 16, a, 16);
        for (unsigned i = 0; i < 16; ++i) r[i] = imm + i < 32 ? cat[imm + i] : 0;
        break;
    }
    case X86_SSE_PBLENDW:
        for (unsigned i = 0; i < 8; ++i)
            if ((imm >> i) & 1) memcpy(r + 2 * i, b + 2 * i, 2);
        break;
    case X86_SSE_BLENDPS:
        for (unsigned i = 0; i < 4; ++i)
            if ((imm >> i) & 1) memcpy(r + 4 * i, b + 4 * i, 4);
        break;
    case X86_SSE_BLENDPD:
        for (unsigned i = 0; i < 2; ++i)
            if ((imm >> i) & 1) memcpy(r + 8 * i, b + 8 * i, 8);
        break;
    case X86_SSE_PBLENDVB: case X86_SSE_BLENDVPS: case X86_SSE_BLENDVPD: {
        const uint8_t *m = s->fx + X86_FX_XMM; // XMM0
        unsigned n = op == X86_SSE_PBLENDVB ? 1 : op == X86_SSE_BLENDVPS ? 4 : 8;
        for (unsigned i = 0; i < 16; i += n)
            if (m[i + n - 1] & 0x80) memcpy(r + i, b + i, n);
        break;
    }
    case X86_SSE_INSERTPS: {
        unsigned from = desc & X86_SSE_MEMORY ? 0 : (imm >> 6) & 3, to = (imm >> 4) & 3;
        memcpy(r + 4 * to, b + 4 * from, 4);
        for (unsigned i = 0; i < 4; ++i)
            if ((imm >> i) & 1) memset(r + 4 * i, 0, 4);
        break;
    }
    case X86_SSE_PINSRB: memcpy(r + (imm & 15), b, 1); break;
    case X86_SSE_PINSRW: memcpy(r + 2 * (imm & 7), b, 2); break;
    case X86_SSE_PINSRD: memcpy(r + 4 * (imm & 3), b, 4); break;
    case X86_SSE_PINSRQ: memcpy(r + 8 * (imm & 1), b, 8); break;
    case X86_SSE_PMOVSXBW: move_extend(r, b, 1, 2, 1); break;
    case X86_SSE_PMOVSXBD: move_extend(r, b, 1, 4, 1); break;
    case X86_SSE_PMOVSXBQ: move_extend(r, b, 1, 8, 1); break;
    case X86_SSE_PMOVSXWD: move_extend(r, b, 2, 4, 1); break;
    case X86_SSE_PMOVSXWQ: move_extend(r, b, 2, 8, 1); break;
    case X86_SSE_PMOVSXDQ: move_extend(r, b, 4, 8, 1); break;
    case X86_SSE_PMOVZXBW: move_extend(r, b, 1, 2, 0); break;
    case X86_SSE_PMOVZXBD: move_extend(r, b, 1, 4, 0); break;
    case X86_SSE_PMOVZXBQ: move_extend(r, b, 1, 8, 0); break;
    case X86_SSE_PMOVZXWD: move_extend(r, b, 2, 4, 0); break;
    case X86_SSE_PMOVZXWQ: move_extend(r, b, 2, 8, 0); break;
    case X86_SSE_PMOVZXDQ: move_extend(r, b, 4, 8, 0); break;
    case X86_SSE_MPSADBW: {
        unsigned ao = 4 * ((imm >> 2) & 1), bo = 4 * (imm & 3);
        for (unsigned i = 0; i < 8; ++i) {
            unsigned sum = 0;
            for (unsigned k = 0; k < 4; ++k) {
                unsigned x = a[ao + i + k], y = b[bo + k];
                sum += x > y ? x - y : y - x;
            }
            st(r + 2 * i, sum, 2);
        }
        break;
    }
    case X86_SSE_PEXTRB: write = 0, ret = b[imm & 15]; break;
    case X86_SSE_PEXTRW: write = 0, ret = ld(b + 2 * (imm & 7), 2); break;
    case X86_SSE_PEXTRD: write = 0, ret = ld(b + 4 * (imm & 3), 4); break;
    case X86_SSE_PEXTRQ: write = 0, ret = ld(b + 8 * (imm & 1), 8); break;
    case X86_SSE_EXTRACTPS: write = 0, ret = ld(b + 4 * (imm & 3), 4); break;
    case X86_SSE_PMOVMSKB:
        write = 0;
        for (unsigned i = 0; i < 16; ++i) ret |= (uint64_t)(b[i] >> 7) << i;
        break;
    case X86_SSE_MOVMSKPS:
        write = 0;
        for (unsigned i = 0; i < 4; ++i) ret |= (uint64_t)(b[4 * i + 3] >> 7) << i;
        break;
    case X86_SSE_MOVMSKPD:
        write = 0;
        ret = (uint64_t)(b[7] >> 7) | (uint64_t)(b[15] >> 7) << 1;
        break;
    case X86_SSE_MOVD_OUT: write = 0, ret = ld(b, 4); break;
    case X86_SSE_MOVQ_OUT: write = 0, ret = ld(b, 8); break;
    case X86_SSE_PTEST: {
        write = 0;
        uint64_t and_ = (ld(a, 8) & ld(b, 8)) | (ld(a + 8, 8) & ld(b + 8, 8));
        uint64_t andn = (~ld(a, 8) & ld(b, 8)) | (~ld(a + 8, 8) & ld(b + 8, 8));
        ret = (and_ ? 0 : 0x40) | (andn ? 0 : 0x1);
        break;
    }
    case X86_SSE_ADDPS: float_lanes(r, a, b, 4, 0, F_ADD, mx); break;
    case X86_SSE_ADDPD: float_lanes(r, a, b, 8, 0, F_ADD, mx); break;
    case X86_SSE_ADDSS: float_lanes(r, a, b, 4, 1, F_ADD, mx); break;
    case X86_SSE_ADDSD: float_lanes(r, a, b, 8, 1, F_ADD, mx); break;
    case X86_SSE_SUBPS: float_lanes(r, a, b, 4, 0, F_SUB, mx); break;
    case X86_SSE_SUBPD: float_lanes(r, a, b, 8, 0, F_SUB, mx); break;
    case X86_SSE_SUBSS: float_lanes(r, a, b, 4, 1, F_SUB, mx); break;
    case X86_SSE_SUBSD: float_lanes(r, a, b, 8, 1, F_SUB, mx); break;
    case X86_SSE_MULPS: float_lanes(r, a, b, 4, 0, F_MUL, mx); break;
    case X86_SSE_MULPD: float_lanes(r, a, b, 8, 0, F_MUL, mx); break;
    case X86_SSE_MULSS: float_lanes(r, a, b, 4, 1, F_MUL, mx); break;
    case X86_SSE_MULSD: float_lanes(r, a, b, 8, 1, F_MUL, mx); break;
    case X86_SSE_DIVPS: float_lanes(r, a, b, 4, 0, F_DIV, mx); break;
    case X86_SSE_DIVPD: float_lanes(r, a, b, 8, 0, F_DIV, mx); break;
    case X86_SSE_DIVSS: float_lanes(r, a, b, 4, 1, F_DIV, mx); break;
    case X86_SSE_DIVSD: float_lanes(r, a, b, 8, 1, F_DIV, mx); break;
    case X86_SSE_MINPS: float_lanes(r, a, b, 4, 0, F_MIN, mx); break;
    case X86_SSE_MINPD: float_lanes(r, a, b, 8, 0, F_MIN, mx); break;
    case X86_SSE_MINSS: float_lanes(r, a, b, 4, 1, F_MIN, mx); break;
    case X86_SSE_MINSD: float_lanes(r, a, b, 8, 1, F_MIN, mx); break;
    case X86_SSE_MAXPS: float_lanes(r, a, b, 4, 0, F_MAX, mx); break;
    case X86_SSE_MAXPD: float_lanes(r, a, b, 8, 0, F_MAX, mx); break;
    case X86_SSE_MAXSS: float_lanes(r, a, b, 4, 1, F_MAX, mx); break;
    case X86_SSE_MAXSD: float_lanes(r, a, b, 8, 1, F_MAX, mx); break;
    case X86_SSE_SQRTPS: for (unsigned i = 0; i < 16; i += 4) st(r + i, sqrt32((uint32_t)ld(b + i, 4), mx), 4); break;
    case X86_SSE_SQRTSS: st(r, sqrt32((uint32_t)ld(b, 4), mx), 4); break;
    case X86_SSE_SQRTPD: for (unsigned i = 0; i < 16; i += 8) st(r + i, sqrt64(ld(b + i, 8), mx), 8); break;
    case X86_SSE_SQRTSD: st(r, sqrt64(ld(b, 8), mx), 8); break;
    case X86_SSE_RCPPS: case X86_SSE_RCPSS: case X86_SSE_RSQRTPS: case X86_SSE_RSQRTSS: {
        int scalar = op == X86_SSE_RCPSS || op == X86_SSE_RSQRTSS, root = op == X86_SSE_RSQRTPS || op == X86_SSE_RSQRTSS;
        for (unsigned i = 0; i < (scalar ? 4u : 16u); i += 4) {
            uint32_t x = (uint32_t)ld(b + i, 4);
            if (root) x = sqrt32(x, mx);
            st(r + i, fop32(F_DIV, 0x3f800000u, x, mx & ~(uint32_t)MX_DAZ), 4);
        }
        break;
    }
    case X86_SSE_CMPPS: case X86_SSE_CMPSS:
        for (unsigned i = 0; i < (op == X86_SSE_CMPSS ? 4u : 16u); i += 4) {
            uint32_t x = daz32((uint32_t)ld(a + i, 4), mx), y = daz32((uint32_t)ld(b + i, 4), mx);
            st(r + i, fcmp(imm, f32(x), f32(y), nan32(x) || nan32(y)) ? 0xffffffffu : 0, 4);
        }
        break;
    case X86_SSE_CMPPD: case X86_SSE_CMPSD:
        for (unsigned i = 0; i < (op == X86_SSE_CMPSD ? 8u : 16u); i += 8) {
            uint64_t x = daz64(ld(a + i, 8), mx), y = daz64(ld(b + i, 8), mx);
            st(r + i, fcmp(imm, f64(x), f64(y), nan64(x) || nan64(y)) ? UINT64_MAX : 0, 8);
        }
        break;
    case X86_SSE_ADDSUBPS:
        for (unsigned i = 0; i < 16; i += 4)
            st(r + i, fop32(i & 4 ? F_ADD : F_SUB, (uint32_t)ld(a + i, 4), (uint32_t)ld(b + i, 4), mx), 4);
        break;
    case X86_SSE_ADDSUBPD:
        st(r, fop64(F_SUB, ld(a, 8), ld(b, 8), mx), 8);
        st(r + 8, fop64(F_ADD, ld(a + 8, 8), ld(b + 8, 8), mx), 8);
        break;
    case X86_SSE_HADDPS: case X86_SSE_HSUBPS: {
        int f = op == X86_SSE_HADDPS ? F_ADD : F_SUB;
        uint32_t v[4];
        for (unsigned i = 0; i < 4; ++i) {
            const uint8_t *src = i < 2 ? a + 8 * i : b + 8 * (i - 2);
            v[i] = fop32(f, (uint32_t)ld(src, 4), (uint32_t)ld(src + 4, 4), mx);
        }
        for (unsigned i = 0; i < 4; ++i) st(r + 4 * i, v[i], 4);
        break;
    }
    case X86_SSE_HADDPD: case X86_SSE_HSUBPD: {
        int f = op == X86_SSE_HADDPD ? F_ADD : F_SUB;
        uint64_t lo = fop64(f, ld(a, 8), ld(a + 8, 8), mx), hi = fop64(f, ld(b, 8), ld(b + 8, 8), mx);
        st(r, lo, 8);
        st(r + 8, hi, 8);
        break;
    }
    case X86_SSE_ROUNDPS: for (unsigned i = 0; i < 16; i += 4) st(r + i, round32((uint32_t)ld(b + i, 4), imm, mx), 4); break;
    case X86_SSE_ROUNDSS: st(r, round32((uint32_t)ld(b, 4), imm, mx), 4); break;
    case X86_SSE_ROUNDPD: for (unsigned i = 0; i < 16; i += 8) st(r + i, round64(ld(b + i, 8), imm, mx), 8); break;
    case X86_SSE_ROUNDSD: st(r, round64(ld(b, 8), imm, mx), 8); break;
    case X86_SSE_DPPS: {
        uint32_t p[4];
        for (unsigned i = 0; i < 4; ++i)
            p[i] = (imm >> (4 + i)) & 1 ? fop32(F_MUL, (uint32_t)ld(a + 4 * i, 4), (uint32_t)ld(b + 4 * i, 4), mx) : 0;
        // Each lane sums in its own order, which shows when NaNs meet (x86 returns the first
        // operand's): t[i] = p[i ^ 1] + p[i], then t[i] + t[i ^ 2], as this CPU does.
        uint32_t t[4];
        for (unsigned i = 0; i < 4; ++i) t[i] = fop32(F_ADD, p[i ^ 1], p[i], mx);
        for (unsigned i = 0; i < 4; ++i) st(r + 4 * i, (imm >> i) & 1 ? fop32(F_ADD, t[i], t[i ^ 2], mx) : 0, 4);
        break;
    }
    case X86_SSE_DPPD: {
        uint64_t p[2];
        for (unsigned i = 0; i < 2; ++i) p[i] = (imm >> (4 + i)) & 1 ? fop64(F_MUL, ld(a + 8 * i, 8), ld(b + 8 * i, 8), mx) : 0;
        // Lane i sums p[i] + p[i ^ 1] (the order shows when NaNs meet), as this CPU does.
        for (unsigned i = 0; i < 2; ++i) st(r + 8 * i, (imm >> i) & 1 ? fop64(F_ADD, p[i], p[i ^ 1], mx) : 0, 8);
        break;
    }
    case X86_SSE_CVTPS2PD: {
        uint64_t lo = to_double_bits((uint32_t)ld(b, 4), mx), hi = to_double_bits((uint32_t)ld(b + 4, 4), mx);
        st(r, lo, 8);
        st(r + 8, hi, 8);
        break;
    }
    case X86_SSE_CVTPD2PS:
        st(r, to_float_bits(ld(b, 8), mx), 4);
        st(r + 4, to_float_bits(ld(b + 8, 8), mx), 4);
        memset(r + 8, 0, 8);
        break;
    case X86_SSE_CVTSS2SD: st(r, to_double_bits((uint32_t)ld(b, 4), mx), 8); break;
    case X86_SSE_CVTSD2SS: st(r, to_float_bits(ld(b, 8), mx), 4); break;
    case X86_SSE_CVTDQ2PS:
        for (unsigned i = 0; i < 16; i += 4) st(r + i, int_to_float_bits(sx(ld(b + i, 4), 4), mx), 4);
        break;
    case X86_SSE_CVTDQ2PD: {
        int64_t lo = sx(ld(b, 4), 4), hi = sx(ld(b + 4, 4), 4);
        st(r, b64((double)lo), 8);
        st(r + 8, b64((double)hi), 8);
        break;
    }
    case X86_SSE_CVTPS2DQ: case X86_SSE_CVTTPS2DQ:
        for (unsigned i = 0; i < 16; i += 4) {
            uint32_t x = daz32((uint32_t)ld(b + i, 4), mx);
            st(r + i, to_int(nan32(x) ? f64(NAN64) : (double)f32(x), 32, op == X86_SSE_CVTTPS2DQ ? RC_ZERO : rc_of(mx)), 4);
        }
        break;
    case X86_SSE_CVTPD2DQ: case X86_SSE_CVTTPD2DQ:
        for (unsigned i = 0; i < 2; ++i) {
            uint64_t x = daz64(ld(b + 8 * i, 8), mx);
            st(r + 4 * i, to_int(f64(x), 32, op == X86_SSE_CVTTPD2DQ ? RC_ZERO : rc_of(mx)), 4);
        }
        memset(r + 8, 0, 8);
        break;
    case X86_SSE_CVTSI2SS: {
        int64_t v = w ? sx(ld(b, 8), 8) : sx(ld(b, 4), 4);
        st(r, int_to_float_bits(v, mx), 4);
        break;
    }
    case X86_SSE_CVTSI2SD: {
        int64_t v = w ? sx(ld(b, 8), 8) : sx(ld(b, 4), 4);
        st(r, int_to_double_bits(v, mx), 8);
        break;
    }
    case X86_SSE_CVTSS2SI: case X86_SSE_CVTTSS2SI: {
        write = 0;
        uint32_t x = daz32((uint32_t)ld(b, 4), mx);
        ret = to_int(nan32(x) ? f64(NAN64) : (double)f32(x), w ? 64 : 32, op == X86_SSE_CVTTSS2SI ? RC_ZERO : rc_of(mx));
        break;
    }
    case X86_SSE_CVTSD2SI: case X86_SSE_CVTTSD2SI:
        write = 0;
        ret = to_int(f64(daz64(ld(b, 8), mx)), w ? 64 : 32, op == X86_SSE_CVTTSD2SI ? RC_ZERO : rc_of(mx));
        break;
    case X86_SSE_UCOMISS: case X86_SSE_COMISS: {
        write = 0;
        uint32_t x = daz32((uint32_t)ld(a, 4), mx), y = daz32((uint32_t)ld(b, 4), mx);
        ret = compare_flags(f32(x), f32(y), nan32(x) || nan32(y));
        break;
    }
    case X86_SSE_UCOMISD: case X86_SSE_COMISD: {
        write = 0;
        uint64_t x = daz64(ld(a, 8), mx), y = daz64(ld(b, 8), mx);
        ret = compare_flags(f64(x), f64(y), nan64(x) || nan64(y));
        break;
    }
    case X86_SSE_CRC32: // the data in xtmp's low 8 bytes, the CRC in its high 8; imm the data's size
        write = 0;
        ret = crc32c((uint32_t)ld(b + 8, 4), ld(b, 8), imm);
        break;
    case X86_SSE_LDMXCSR:
        write = 0;
        st(s->fx + X86_FX_MXCSR, ld(b, 4), 4);
        break;
    case X86_SSE_OP_COUNT:
        write = 0;
        break;
    }
    if (write) memcpy(d, r, 16);
    return ret;
}

const IrHelper x86_sse_helper = {"sse", helper, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, X86_HELPER_SSE, 1};

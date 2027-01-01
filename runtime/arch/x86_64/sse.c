// What the SSE instructions compute (sse.h), in standard C without the C library's mathematics:
// floating point through SoftFloat (third_party/softfloat3), so that the result and MXCSR's flags
// are the same on every host and no build needs libm.

#include "sse.h"
#include "sse_internal.h"
#include "cpu_state.h"
#include "x87_internal.h"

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
// x86's SSE arithmetic exactly: SoftFloat 3e (third_party/softfloat3, with its 8086-SSE NaN rules:
// the first NaN operand quieted, else the default NaN, the negative quiet one) rounds by MXCSR.RC
// and raises the IEEE flags; around it what is x86's own: DAZ, FTZ, the denormal-operand flag DE,
// MINxx and MAXxx, the comparisons. SoftFloat's mode variables are set for each operation and read
// right after it, in the same call (x87_internal.h says why that is safe for M:1 and 1:1).

enum {
    MX_IE = 1, MX_DE = 2, MX_ZE = 4, MX_OE = 8, MX_UE = 16, MX_PE = 32, MX_FLAGS = 63,
    MX_DAZ = 1u << 6, MX_UM = 1u << 11, MX_RC_SHIFT = 13, MX_FTZ = 1u << 15,
};

typedef X86SseFp Fp;

static uint64_t sign_bit(unsigned n) { return UINT64_C(1) << (8 * n - 1); }
static uint64_t exp_bits(unsigned n) { return n == 4 ? UINT64_C(0x7f800000) : UINT64_C(0x7ff0000000000000); }
static uint64_t frac_bits(unsigned n) { return n == 4 ? UINT64_C(0x7fffff) : UINT64_C(0xfffffffffffff); }
static uint64_t quiet_bit(unsigned n) { return n == 4 ? UINT64_C(0x400000) : UINT64_C(0x8000000000000); }
static int is_nan(uint64_t x, unsigned n) { return (x & exp_bits(n)) == exp_bits(n) && (x & frac_bits(n)); }
static int is_snan(uint64_t x, unsigned n) { return is_nan(x, n) && !(x & quiet_bit(n)); }
static int is_denormal(uint64_t x, unsigned n) { return !(x & exp_bits(n)) && (x & frac_bits(n)); }

// A source operand: DAZ makes a denormal a zero of its sign; else a denormal raises DE where the
// instruction reports it (`de`). A NaN among the operands comes first: no DE then (`other` is the
// other operand, or a value that is not a NaN).
static uint64_t source(Fp *e, uint64_t x, unsigned n, int de, uint64_t other) {
    if (!is_denormal(x, n)) return x;
    if (e->mx & MX_DAZ) return x & sign_bit(n);
    if (de && !is_nan(other, n)) e->flags |= MX_DE;
    return x;
}
// Both operands of a binary operation.
static void sources(Fp *e, uint64_t *a, uint64_t *b, unsigned n) {
    uint64_t x = *a, y = *b;
    *a = source(e, x, n, 1, y);
    *b = source(e, y, n, 1, x);
}

// One operation through SoftFloat: sf_begin, its operands (source, sources), SoftFloat, sf_end.
static void sf_begin(Fp *e, unsigned rc) {
    static const uint8_t modes[4] = {softfloat_round_near_even, softfloat_round_min, softfloat_round_max,
                                     softfloat_round_minMag};
    softfloat_roundingMode = modes[rc & 3];
    softfloat_detectTininess = softfloat_tininess_afterRounding; // SSE's, as the x87's
    softfloat_exceptionFlags = 0;
    e->outer = e->flags;
    e->flags = 0;
}
static unsigned rc_of(const Fp *e) { return (e->mx >> MX_RC_SHIFT) & 3; }

// The flags SoftFloat raised into e: an invalid operation or a division by zero comes before a
// denormal operand (no DE then). A tiny result is zero under FTZ (with UE masked), which is then
// inexact and an underflow.
static uint64_t sf_end(Fp *e, uint64_t r, unsigned n, int ftz) {
    uint_fast8_t f = softfloat_exceptionFlags;
    e->flags |= (f & softfloat_flag_invalid ? MX_IE : 0) | (f & softfloat_flag_infinite ? MX_ZE : 0) |
                (f & softfloat_flag_overflow ? MX_OE : 0) | (f & softfloat_flag_underflow ? MX_UE : 0) |
                (f & softfloat_flag_inexact ? MX_PE : 0);
    if (e->flags & (MX_IE | MX_ZE)) e->flags &= ~(uint32_t)MX_DE;
    if (ftz && (e->mx & MX_FTZ) && (e->mx & MX_UM) && (is_denormal(r, n) || (f & softfloat_flag_underflow))) {
        r &= sign_bit(n);
        e->flags |= MX_UE | MX_PE;
    }
    e->flags |= e->outer;
    return r;
}

static double f64(uint64_t b) {
    double f;
    memcpy(&f, &b, 8);
    return f;
}
static float f32(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    return f;
}
// The value of a float or double that is not a NaN (exactly, as a double).
static double value(uint64_t x, unsigned n) { return n == 4 ? (double)f32((uint32_t)x) : f64(x); }

enum { F_ADD, F_SUB, F_MUL, F_DIV, F_MIN, F_MAX };

// a op b, n bytes each. `operands`: they are the instruction's operands (DAZ, DE), not results of
// an earlier step of it (DPPS).
static uint64_t arith(Fp *e, int op, uint64_t a, uint64_t b, unsigned n, int operands) {
    if (op == F_MIN || op == F_MAX) { // a NaN either side: the second operand; equal: the second
        if (operands) sources(e, &a, &b, n);
        if (is_nan(a, n) || is_nan(b, n)) {
            e->flags |= MX_IE;
            return b;
        }
        double x = value(a, n), y = value(b, n);
        return (op == F_MIN ? x < y : x > y) ? a : b;
    }
    sf_begin(e, rc_of(e));
    if (operands) sources(e, &a, &b, n);
    uint64_t r;
    if (n == 4) {
        float32_t x = {(uint32_t)a}, y = {(uint32_t)b};
        r = (op == F_ADD ? f32_add(x, y) : op == F_SUB ? f32_sub(x, y) : op == F_MUL ? f32_mul(x, y) : f32_div(x, y)).v;
    } else {
        float64_t x = {a}, y = {b};
        r = (op == F_ADD ? f64_add(x, y) : op == F_SUB ? f64_sub(x, y) : op == F_MUL ? f64_mul(x, y) : f64_div(x, y)).v;
    }
    return sf_end(e, r, n, 1);
}

static uint64_t fsqrt(Fp *e, uint64_t a, unsigned n) {
    sf_begin(e, rc_of(e));
    a = source(e, a, n, 1, 0);
    uint64_t r = n == 4 ? f32_sqrt((float32_t){(uint32_t)a}).v : f64_sqrt((float64_t){a}).v;
    return sf_end(e, r, n, 1);
}

// CMPPS and the like, predicate 0..31 (SSE's 0..7, VEX's all): true or false. Of the first 16,
// the ordered relations and their negations (LT, LE, NLT, NLE, NGE, NGT, GE, GT) signal on any NaN,
// the others on a signaling one; predicates 16..31 are 0..15 with that the other way round.
static int fcompare(Fp *e, unsigned pred, uint64_t a, uint64_t b, unsigned n) {
    sources(e, &a, &b, n);
    unsigned base = pred & 15;
    int unordered = is_nan(a, n) || is_nan(b, n), relation = (base & 3) == 1 || (base & 3) == 2;
    if (pred & 16) relation = !relation;
    if (is_snan(a, n) || is_snan(b, n) || (unordered && relation)) e->flags |= MX_IE;
    double x = unordered ? 0 : value(a, n), y = unordered ? 0 : value(b, n);
    switch (base) {
    case 0: return !unordered && x == y;
    case 1: return !unordered && x < y;
    case 2: return !unordered && x <= y;
    case 3: return unordered;
    case 4: return unordered || x != y;
    case 5: return unordered || !(x < y);
    case 6: return unordered || !(x <= y);
    case 7: return !unordered;
    case 8: return unordered || x == y;
    case 9: return unordered || x < y;   // NGE
    case 10: return unordered || x <= y; // NGT
    case 11: return 0;
    case 12: return !unordered && x != y;
    case 13: return !unordered && x >= y;
    case 14: return !unordered && x > y;
    default: return 1;
    }
}

int x86_sse_compare(X86SseFp *fp, unsigned predicate, uint64_t a, uint64_t b, unsigned n) {
    return fcompare(fp, predicate, a, b, n);
}

// COMISS and the like (`signaling`: on any NaN, else on a signaling one): ZF, PF, CF as RFLAGS bits.
static uint64_t fcompare_flags(Fp *e, uint64_t a, uint64_t b, unsigned n, int signaling) {
    sources(e, &a, &b, n);
    int unordered = is_nan(a, n) || is_nan(b, n);
    if (is_snan(a, n) || is_snan(b, n) || (unordered && signaling)) e->flags |= MX_IE;
    if (unordered) return 0x45;
    double x = value(a, n), y = value(b, n);
    return x < y ? 0x1 : x == y ? 0x40 : 0;
}

// Between float (4) and double (8).
static uint64_t fconvert(Fp *e, uint64_t a, unsigned from, unsigned to) {
    sf_begin(e, rc_of(e));
    a = source(e, a, from, 1, 0);
    uint64_t r = from == 4 ? f32_to_f64((float32_t){(uint32_t)a}).v : f64_to_f32((float64_t){a}).v;
    return sf_end(e, r, to, 1);
}

// An integer to a float or double, rounded by MXCSR.RC.
static uint64_t from_int(Fp *e, int64_t v, unsigned n) {
    sf_begin(e, rc_of(e));
    uint64_t r = n == 4 ? i64_to_f32(v).v : i64_to_f64(v).v;
    return sf_end(e, r, n, 0);
}

// A float or double to an integer of `bits` bits, rounded by MXCSR.RC or toward zero (`truncate`):
// the integer indefinite (the most negative) when it is a NaN or out of range.
static uint64_t to_int(Fp *e, uint64_t a, unsigned n, unsigned bits, int truncate) {
    a = source(e, a, n, 0, 0);
    sf_begin(e, rc_of(e));
    uint_fast8_t mode = softfloat_roundingMode;
    uint64_t r;
    if (n == 4) {
        float32_t x = {(uint32_t)a};
        if (bits == 32) r = (uint32_t)(truncate ? f32_to_i32_r_minMag(x, 1) : f32_to_i32(x, mode, 1));
        else r = (uint64_t)(truncate ? f32_to_i64_r_minMag(x, 1) : f32_to_i64(x, mode, 1));
    } else {
        float64_t x = {a};
        if (bits == 32) r = (uint32_t)(truncate ? f64_to_i32_r_minMag(x, 1) : f64_to_i32(x, mode, 1));
        else r = (uint64_t)(truncate ? f64_to_i64_r_minMag(x, 1) : f64_to_i64(x, mode, 1));
    }
    return sf_end(e, r, 8, 0);
}

// ROUNDSS and the like: imm bits 0..1 the direction unless bit 2 says MXCSR.RC's; bit 3 keeps PE.
static uint64_t fround(Fp *e, uint64_t a, unsigned n, unsigned imm) {
    a = source(e, a, n, 0, 0);
    sf_begin(e, imm & 4 ? rc_of(e) : imm & 3);
    uint_fast8_t mode = softfloat_roundingMode;
    uint64_t r = n == 4 ? f32_roundToInt((float32_t){(uint32_t)a}, mode, !(imm & 8)).v
                        : f64_roundToInt((float64_t){a}, mode, !(imm & 8)).v;
    return sf_end(e, r, n, 0);
}

// FMA (VFMADD132PS and the rest): a * b + c rounded once by MXCSR.RC (SoftFloat's mulAdd). A NaN
// among them comes first, quieted, the first of a, b, c (the forms' operands in that order:
// measured), whatever the signs the form changes, and an invalid operation only for a signaling one:
// infinity times zero plus a quiet NaN is that NaN without IE. Else DAZ, DE and FTZ as for the
// other arithmetic; tininess after rounding.
uint64_t x86_sse_fma(X86SseFp *e, uint64_t a, uint64_t b, uint64_t c, unsigned n, int negate_product, int negate_addend) {
    if (is_nan(a, n) || is_nan(b, n) || is_nan(c, n)) {
        if (is_snan(a, n) || is_snan(b, n) || is_snan(c, n)) e->flags |= MX_IE;
        uint64_t first = is_nan(a, n) ? a : is_nan(b, n) ? b : c;
        return first | quiet_bit(n);
    }
    sf_begin(e, rc_of(e));
    a = source(e, a, n, 1, 0);
    b = source(e, b, n, 1, 0);
    c = source(e, c, n, 1, 0);
    if (negate_product) a ^= sign_bit(n);
    if (negate_addend) c ^= sign_bit(n);
    uint64_t r = n == 4 ? f32_mulAdd((float32_t){(uint32_t)a}, (float32_t){(uint32_t)b}, (float32_t){(uint32_t)c}).v
                        : f64_mulAdd((float64_t){a}, (float64_t){b}, (float64_t){c}).v;
    return sf_end(e, r, n, 1);
}

// F16C. VCVTPH2PS is exact: a subnormal half is a normal single (DAZ does not apply to halves), a
// signaling NaN is quieted with IE. VCVTPS2PH rounds by `rc`; DAZ applies to its single operand,
// FTZ not to its result (measured).
uint32_t x86_sse_half_to_single(X86SseFp *e, uint16_t h) {
    sf_begin(e, 0);
    uint32_t r = f16_to_f32((float16_t){h}).v;
    return (uint32_t)sf_end(e, r, 4, 0);
}

uint16_t x86_sse_single_to_half(X86SseFp *e, uint32_t f, unsigned rc) {
    uint64_t x = source(e, f, 4, 1, 0);
    sf_begin(e, rc);
    uint16_t r = f32_to_f16((float32_t){(uint32_t)x}).v;
    uint32_t outer = e->outer;
    uint_fast8_t raised = softfloat_exceptionFlags;
    e->flags |= (raised & softfloat_flag_invalid ? MX_IE : 0) | (raised & softfloat_flag_overflow ? MX_OE : 0) |
                (raised & softfloat_flag_underflow ? MX_UE : 0) | (raised & softfloat_flag_inexact ? MX_PE : 0);
    if (e->flags & MX_IE) e->flags &= ~(uint32_t)MX_DE;
    e->flags |= outer;
    return r;
}

// RCPPS and the like: not the CPU's approximation but the exact value rounded (37-ir.md, "SSE"),
// and no flags (these raise none).
static uint32_t reciprocal(uint32_t x, int root, uint32_t mx) {
    Fp e = {mx, 0, 0};
    if (root) x = (uint32_t)fsqrt(&e, x, 4);
    else x = (uint32_t)source(&e, x, 4, 0, 0);
    e.mx &= ~(uint32_t)MX_DAZ;
    return (uint32_t)arith(&e, F_DIV, 0x3f800000u, x, 4, 0);
}

// ---- CRC32 (Castagnoli) --------------------------------------------------------------------

static uint32_t crc32c(uint32_t crc, uint64_t data, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        crc ^= (uint32_t)(data >> (8 * i)) & 0xff;
        for (int k = 0; k < 8; ++k) crc = crc & 1 ? (crc >> 1) ^ 0x82f63b78u : crc >> 1;
    }
    return crc;
}

// ---- AES-NI and PCLMULQDQ --------------------------------------------------------------------
// The state is FIPS-197's: byte 4c + r of a register is row r of column c.

static const uint8_t aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};
static const uint8_t aes_inv_sbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static uint8_t xtime(uint8_t x) { return (uint8_t)(x << 1 ^ (x & 0x80 ? 0x1b : 0)); }
static uint8_t gf_mul(uint8_t x, unsigned k) { // k: 9, 11, 13 or 14
    uint8_t x2 = xtime(x), x4 = xtime(x2), x8 = xtime(x4);
    return (uint8_t)(x8 ^ (k & 4 ? x4 : 0) ^ (k & 2 ? x2 : 0) ^ (k & 1 ? x : 0));
}

static void aes_round(uint8_t *r, const uint8_t *state, const uint8_t *key, int decrypt, int last) {
    uint8_t t[16];
    for (unsigned c = 0; c < 4; ++c)
        for (unsigned row = 0; row < 4; ++row) {
            unsigned from = decrypt ? (c + 4 - row) % 4 : (c + row) % 4; // (Inv)ShiftRows
            t[4 * c + row] = (decrypt ? aes_inv_sbox : aes_sbox)[state[4 * from + row]];
        }
    if (!last)
        for (unsigned c = 0; c < 4; ++c) {
            uint8_t *x = t + 4 * c, a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];
            if (decrypt) {
                x[0] = (uint8_t)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9));
                x[1] = (uint8_t)(gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13));
                x[2] = (uint8_t)(gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11));
                x[3] = (uint8_t)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14));
            } else {
                uint8_t all = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                x[0] = (uint8_t)(a0 ^ all ^ xtime((uint8_t)(a0 ^ a1)));
                x[1] = (uint8_t)(a1 ^ all ^ xtime((uint8_t)(a1 ^ a2)));
                x[2] = (uint8_t)(a2 ^ all ^ xtime((uint8_t)(a2 ^ a3)));
                x[3] = (uint8_t)(a3 ^ all ^ xtime((uint8_t)(a3 ^ a0)));
            }
        }
    for (unsigned i = 0; i < 16; ++i) r[i] = (uint8_t)(t[i] ^ key[i]);
}

static void aes_imc(uint8_t *r, const uint8_t *b) {
    for (unsigned c = 0; c < 4; ++c) {
        const uint8_t *x = b + 4 * c;
        uint8_t a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];
        r[4 * c] = (uint8_t)(gf_mul(a0, 14) ^ gf_mul(a1, 11) ^ gf_mul(a2, 13) ^ gf_mul(a3, 9));
        r[4 * c + 1] = (uint8_t)(gf_mul(a0, 9) ^ gf_mul(a1, 14) ^ gf_mul(a2, 11) ^ gf_mul(a3, 13));
        r[4 * c + 2] = (uint8_t)(gf_mul(a0, 13) ^ gf_mul(a1, 9) ^ gf_mul(a2, 14) ^ gf_mul(a3, 11));
        r[4 * c + 3] = (uint8_t)(gf_mul(a0, 11) ^ gf_mul(a1, 13) ^ gf_mul(a2, 9) ^ gf_mul(a3, 14));
    }
}

static uint32_t sub_word(uint32_t x) {
    return (uint32_t)aes_sbox[x & 0xff] | (uint32_t)aes_sbox[x >> 8 & 0xff] << 8 | (uint32_t)aes_sbox[x >> 16 & 0xff] << 16 |
           (uint32_t)aes_sbox[x >> 24] << 24;
}

// The carry-less product of x and y.
static void clmul(uint8_t *r, uint64_t x, uint64_t y) {
    uint64_t lo = 0, hi = 0;
    for (unsigned i = 0; i < 64; ++i)
        if (y >> i & 1) {
            lo ^= x << i;
            if (i) hi ^= x >> (64 - i);
        }
    st(r, lo, 8);
    st(r + 8, hi, 8);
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

// One lane of n bytes by its own count (VPSLLVD and the like).
static void shift_lanes_one(uint8_t *r, const uint8_t *a, unsigned n, uint64_t count, int kind) {
    uint64_t x = ld(a, n), v;
    if (kind == 2) v = (uint64_t)(sx(x, n) >> (count >= 8 * n ? 8 * n - 1 : count)) & mask(n);
    else if (count >= 8 * n) v = 0;
    else v = (kind ? x >> count : x << count) & mask(n);
    st(r, v, n);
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

// A floating-point operation on lanes of n bytes (4, 8); scalar: the lowest lane only.
static void float_lanes(Fp *e, uint8_t *r, const uint8_t *a, const uint8_t *b, unsigned n, int scalar, int fop) {
    for (unsigned i = 0; i < (scalar ? n : 16u); i += n) st(r + i, arith(e, fop, ld(a + i, n), ld(b + i, n), n, 1), n);
}

int x86_sse_lane(X86CpuState *s, uint32_t desc, unsigned imm, uint8_t a[16], uint8_t b[16], uint8_t r[16],
                 const uint8_t *blend_mask, X86SseFp *fp, uint64_t *ret_out) {
    X86SseOp op = (X86SseOp)(desc & 0xffff);
    int mmx = (desc & X86_SSE_MMX) != 0;
    int w = (desc & X86_SSE_W) != 0;
    uint32_t mx = fp->mx;
    Fp fe = *fp;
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
    case X86_SSE_PUNPCKHBW:
        if (mmx) { memcpy(a + 8, a + 4, 4); memcpy(b + 8, b + 4, 4); }
        unpack(r, a, b, 1, 1);
        break;
    case X86_SSE_PUNPCKHWD:
        if (mmx) { memcpy(a + 8, a + 4, 4); memcpy(b + 8, b + 4, 4); }
        unpack(r, a, b, 2, 1);
        break;
    case X86_SSE_PUNPCKHDQ:
        if (mmx) { memcpy(a + 8, a + 4, 4); memcpy(b + 8, b + 4, 4); }
        unpack(r, a, b, 4, 1);
        break;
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
        for (unsigned i = 0; i < (mmx ? 8u : 16u); ++i) r[i] = b[i] & 0x80 ? 0 : a[b[i] & (mmx ? 7u : 15u)];
        break;
    case X86_SSE_PALIGNR: {
        uint8_t cat[32];
        unsigned half = mmx ? 8u : 16u;
        memcpy(cat, b, half);
        memcpy(cat + half, a, half);
        for (unsigned i = 0; i < half; ++i) r[i] = imm + i < 2 * half ? cat[imm + i] : 0;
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
        const uint8_t *m = blend_mask; // XMM0, or VEX's fourth register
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
    case X86_SSE_PINSRW: memcpy(r + 2 * (imm & (mmx ? 3u : 7u)), b, 2); break;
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
    case X86_SSE_PEXTRW: write = 0, ret = ld(b + 2 * (imm & (mmx ? 3u : 7u)), 2); break;
    case X86_SSE_PEXTRD: write = 0, ret = ld(b + 4 * (imm & 3), 4); break;
    case X86_SSE_PEXTRQ: write = 0, ret = ld(b + 8 * (imm & 1), 8); break;
    case X86_SSE_EXTRACTPS: write = 0, ret = ld(b + 4 * (imm & 3), 4); break;
    case X86_SSE_PMOVMSKB:
        write = 0;
        for (unsigned i = 0; i < (mmx ? 8u : 16u); ++i) ret |= (uint64_t)(b[i] >> 7) << i;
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
    case X86_SSE_ADDPS: float_lanes(&fe, r, a, b, 4, 0, F_ADD); break;
    case X86_SSE_ADDPD: float_lanes(&fe, r, a, b, 8, 0, F_ADD); break;
    case X86_SSE_ADDSS: float_lanes(&fe, r, a, b, 4, 1, F_ADD); break;
    case X86_SSE_ADDSD: float_lanes(&fe, r, a, b, 8, 1, F_ADD); break;
    case X86_SSE_SUBPS: float_lanes(&fe, r, a, b, 4, 0, F_SUB); break;
    case X86_SSE_SUBPD: float_lanes(&fe, r, a, b, 8, 0, F_SUB); break;
    case X86_SSE_SUBSS: float_lanes(&fe, r, a, b, 4, 1, F_SUB); break;
    case X86_SSE_SUBSD: float_lanes(&fe, r, a, b, 8, 1, F_SUB); break;
    case X86_SSE_MULPS: float_lanes(&fe, r, a, b, 4, 0, F_MUL); break;
    case X86_SSE_MULPD: float_lanes(&fe, r, a, b, 8, 0, F_MUL); break;
    case X86_SSE_MULSS: float_lanes(&fe, r, a, b, 4, 1, F_MUL); break;
    case X86_SSE_MULSD: float_lanes(&fe, r, a, b, 8, 1, F_MUL); break;
    case X86_SSE_DIVPS: float_lanes(&fe, r, a, b, 4, 0, F_DIV); break;
    case X86_SSE_DIVPD: float_lanes(&fe, r, a, b, 8, 0, F_DIV); break;
    case X86_SSE_DIVSS: float_lanes(&fe, r, a, b, 4, 1, F_DIV); break;
    case X86_SSE_DIVSD: float_lanes(&fe, r, a, b, 8, 1, F_DIV); break;
    case X86_SSE_MINPS: float_lanes(&fe, r, a, b, 4, 0, F_MIN); break;
    case X86_SSE_MINPD: float_lanes(&fe, r, a, b, 8, 0, F_MIN); break;
    case X86_SSE_MINSS: float_lanes(&fe, r, a, b, 4, 1, F_MIN); break;
    case X86_SSE_MINSD: float_lanes(&fe, r, a, b, 8, 1, F_MIN); break;
    case X86_SSE_MAXPS: float_lanes(&fe, r, a, b, 4, 0, F_MAX); break;
    case X86_SSE_MAXPD: float_lanes(&fe, r, a, b, 8, 0, F_MAX); break;
    case X86_SSE_MAXSS: float_lanes(&fe, r, a, b, 4, 1, F_MAX); break;
    case X86_SSE_MAXSD: float_lanes(&fe, r, a, b, 8, 1, F_MAX); break;
    case X86_SSE_SQRTPS: for (unsigned i = 0; i < 16; i += 4) st(r + i, fsqrt(&fe, ld(b + i, 4), 4), 4); break;
    case X86_SSE_SQRTSS: st(r, fsqrt(&fe, ld(b, 4), 4), 4); break;
    case X86_SSE_SQRTPD: for (unsigned i = 0; i < 16; i += 8) st(r + i, fsqrt(&fe, ld(b + i, 8), 8), 8); break;
    case X86_SSE_SQRTSD: st(r, fsqrt(&fe, ld(b, 8), 8), 8); break;
    case X86_SSE_RCPPS: case X86_SSE_RCPSS: case X86_SSE_RSQRTPS: case X86_SSE_RSQRTSS: {
        int scalar = op == X86_SSE_RCPSS || op == X86_SSE_RSQRTSS, root = op == X86_SSE_RSQRTPS || op == X86_SSE_RSQRTSS;
        for (unsigned i = 0; i < (scalar ? 4u : 16u); i += 4) st(r + i, reciprocal((uint32_t)ld(b + i, 4), root, mx), 4);
        break;
    }
    case X86_SSE_CMPPS: case X86_SSE_CMPSS:
        for (unsigned i = 0; i < (op == X86_SSE_CMPSS ? 4u : 16u); i += 4)
            st(r + i, fcompare(&fe, desc & X86_SSE_VEX ? imm & 31 : imm & 7, ld(a + i, 4), ld(b + i, 4), 4) ? 0xffffffffu : 0, 4);
        break;
    case X86_SSE_CMPPD: case X86_SSE_CMPSD:
        for (unsigned i = 0; i < (op == X86_SSE_CMPSD ? 8u : 16u); i += 8)
            st(r + i, fcompare(&fe, desc & X86_SSE_VEX ? imm & 31 : imm & 7, ld(a + i, 8), ld(b + i, 8), 8) ? UINT64_MAX : 0, 8);
        break;
    case X86_SSE_ADDSUBPS:
        for (unsigned i = 0; i < 16; i += 4) st(r + i, arith(&fe, i & 4 ? F_ADD : F_SUB, ld(a + i, 4), ld(b + i, 4), 4, 1), 4);
        break;
    case X86_SSE_ADDSUBPD:
        st(r, arith(&fe, F_SUB, ld(a, 8), ld(b, 8), 8, 1), 8);
        st(r + 8, arith(&fe, F_ADD, ld(a + 8, 8), ld(b + 8, 8), 8, 1), 8);
        break;
    case X86_SSE_HADDPS: case X86_SSE_HSUBPS: {
        int f = op == X86_SSE_HADDPS ? F_ADD : F_SUB;
        uint64_t v[4];
        for (unsigned i = 0; i < 4; ++i) {
            const uint8_t *src = i < 2 ? a + 8 * i : b + 8 * (i - 2);
            v[i] = arith(&fe, f, ld(src, 4), ld(src + 4, 4), 4, 1);
        }
        for (unsigned i = 0; i < 4; ++i) st(r + 4 * i, v[i], 4);
        break;
    }
    case X86_SSE_HADDPD: case X86_SSE_HSUBPD: {
        int f = op == X86_SSE_HADDPD ? F_ADD : F_SUB;
        uint64_t lo = arith(&fe, f, ld(a, 8), ld(a + 8, 8), 8, 1), hi = arith(&fe, f, ld(b, 8), ld(b + 8, 8), 8, 1);
        st(r, lo, 8);
        st(r + 8, hi, 8);
        break;
    }
    case X86_SSE_ROUNDPS: for (unsigned i = 0; i < 16; i += 4) st(r + i, fround(&fe, ld(b + i, 4), 4, imm), 4); break;
    case X86_SSE_ROUNDSS: st(r, fround(&fe, ld(b, 4), 4, imm), 4); break;
    case X86_SSE_ROUNDPD: for (unsigned i = 0; i < 16; i += 8) st(r + i, fround(&fe, ld(b + i, 8), 8, imm), 8); break;
    case X86_SSE_ROUNDSD: st(r, fround(&fe, ld(b, 8), 8, imm), 8); break;
    case X86_SSE_DPPS: {
        uint64_t p[4];
        for (unsigned i = 0; i < 4; ++i)
            p[i] = (imm >> (4 + i)) & 1 ? arith(&fe, F_MUL, ld(a + 4 * i, 4), ld(b + 4 * i, 4), 4, 1) : 0;
        // The order of the additions shows when NaNs meet (an addition returns its first operand's).
        // Intel's (measured): each lane its own, t[i] = p[i ^ 1] + p[i], then t[i] + t[i ^ 2]. AMD's
        // (measured on Zen 4c): the SDM's pseudo-code, (p[0] + p[1]) + (p[2] + p[3]) in every lane,
        // so every lane has the first NaN of p[0] to p[3] (refactor/37-ir.md, 11.6).
        uint64_t t[4];
        int amd = x86_cpu_vendor(s) == GUEST_CPU_VENDOR_AMD;
        for (unsigned i = 0; i < 4; ++i)
            t[i] = amd ? arith(&fe, F_ADD, p[i & 2], p[(i & 2) | 1], 4, 1) : arith(&fe, F_ADD, p[i ^ 1], p[i], 4, 1);
        for (unsigned i = 0; i < 4; ++i) { // computed (its flags raised) whether or not it is kept
            uint64_t sum = amd ? arith(&fe, F_ADD, t[0], t[2], 4, 1) : arith(&fe, F_ADD, t[i], t[i ^ 2], 4, 1);
            st(r + 4 * i, (imm >> i) & 1 ? sum : 0, 4);
        }
        break;
    }
    case X86_SSE_DPPD: {
        uint64_t p[2];
        for (unsigned i = 0; i < 2; ++i)
            p[i] = (imm >> (4 + i)) & 1 ? arith(&fe, F_MUL, ld(a + 8 * i, 8), ld(b + 8 * i, 8), 8, 1) : 0;
        // The order shows when NaNs meet. Intel's (measured): lane i sums p[i] + p[i ^ 1]; AMD's
        // (measured on Zen 4c): the SDM's pseudo-code, p[0] + p[1] in both.
        int amd = x86_cpu_vendor(s) == GUEST_CPU_VENDOR_AMD;
        for (unsigned i = 0; i < 2; ++i) { // computed (its flags raised) whether or not it is kept
            unsigned first = amd ? 0 : i;
            uint64_t sum = arith(&fe, F_ADD, p[first], p[first ^ 1], 8, 1);
            st(r + 8 * i, (imm >> i) & 1 ? sum : 0, 8);
        }
        break;
    }
    case X86_SSE_CVTPS2PD: {
        uint64_t lo = fconvert(&fe, ld(b, 4), 4, 8), hi = fconvert(&fe, ld(b + 4, 4), 4, 8);
        st(r, lo, 8);
        st(r + 8, hi, 8);
        break;
    }
    case X86_SSE_CVTPD2PS:
        st(r, fconvert(&fe, ld(b, 8), 8, 4), 4);
        st(r + 4, fconvert(&fe, ld(b + 8, 8), 8, 4), 4);
        memset(r + 8, 0, 8);
        break;
    case X86_SSE_CVTSS2SD: st(r, fconvert(&fe, ld(b, 4), 4, 8), 8); break;
    case X86_SSE_CVTSD2SS: st(r, fconvert(&fe, ld(b, 8), 8, 4), 4); break;
    case X86_SSE_CVTDQ2PS:
        for (unsigned i = 0; i < 16; i += 4) st(r + i, from_int(&fe, sx(ld(b + i, 4), 4), 4), 4);
        break;
    case X86_SSE_CVTDQ2PD: {
        uint64_t lo = from_int(&fe, sx(ld(b, 4), 4), 8), hi = from_int(&fe, sx(ld(b + 4, 4), 4), 8);
        st(r, lo, 8);
        st(r + 8, hi, 8);
        break;
    }
    case X86_SSE_CVTPS2DQ: case X86_SSE_CVTTPS2DQ:
        for (unsigned i = 0; i < 16; i += 4) st(r + i, to_int(&fe, ld(b + i, 4), 4, 32, op == X86_SSE_CVTTPS2DQ), 4);
        break;
    case X86_SSE_CVTPD2DQ: case X86_SSE_CVTTPD2DQ:
        for (unsigned i = 0; i < 2; ++i) st(r + 4 * i, to_int(&fe, ld(b + 8 * i, 8), 8, 32, op == X86_SSE_CVTTPD2DQ), 4);
        memset(r + 8, 0, 8);
        break;
    case X86_SSE_CVTSI2SS: st(r, from_int(&fe, w ? sx(ld(b, 8), 8) : sx(ld(b, 4), 4), 4), 4); break;
    case X86_SSE_CVTSI2SD: st(r, from_int(&fe, w ? sx(ld(b, 8), 8) : sx(ld(b, 4), 4), 8), 8); break;
    case X86_SSE_CVTSS2SI: case X86_SSE_CVTTSS2SI:
        write = 0;
        ret = to_int(&fe, ld(b, 4), 4, w ? 64 : 32, op == X86_SSE_CVTTSS2SI);
        break;
    case X86_SSE_CVTSD2SI: case X86_SSE_CVTTSD2SI:
        write = 0;
        ret = to_int(&fe, ld(b, 8), 8, w ? 64 : 32, op == X86_SSE_CVTTSD2SI);
        break;
    case X86_SSE_UCOMISS: case X86_SSE_COMISS:
        write = 0;
        ret = fcompare_flags(&fe, ld(a, 4), ld(b, 4), 4, op == X86_SSE_COMISS);
        break;
    case X86_SSE_UCOMISD: case X86_SSE_COMISD:
        write = 0;
        ret = fcompare_flags(&fe, ld(a, 8), ld(b, 8), 8, op == X86_SSE_COMISD);
        break;
    case X86_SSE_CRC32: // the data in xtmp's low 8 bytes, the CRC in its high 8; imm the data's size
        write = 0;
        ret = crc32c((uint32_t)ld(b + 8, 4), ld(b, 8), imm);
        break;
    case X86_SSE_LDMXCSR:
        write = 0;
        st(s->fx + X86_FX_MXCSR, ld(b, 4), 4);
        break;
    case X86_SSE_PCMPESTRM: case X86_SSE_PCMPESTRI: case X86_SSE_PCMPISTRM: case X86_SSE_PCMPISTRI: {
        write = 0;
        int explicit_len = op == X86_SSE_PCMPESTRM || op == X86_SSE_PCMPESTRI;
        int is_index = op == X86_SSE_PCMPESTRI || op == X86_SSE_PCMPISTRI;
        unsigned word = (imm & 1u) != 0;
        unsigned is_signed = (imm & 2u) != 0;
        unsigned max_elems = word ? 8u : 16u;
        int32_t va[16], vb[16];
        for (unsigned i = 0; i < max_elems; ++i) {
            if (word) {
                uint16_t ua = (uint16_t)ld(a + 2 * i, 2), ub = (uint16_t)ld(b + 2 * i, 2);
                va[i] = is_signed ? (int16_t)ua : (int32_t)ua;
                vb[i] = is_signed ? (int16_t)ub : (int32_t)ub;
            } else {
                uint8_t ua = a[i], ub = b[i];
                va[i] = is_signed ? (int8_t)ua : (int32_t)ua;
                vb[i] = is_signed ? (int8_t)ub : (int32_t)ub;
            }
        }
        unsigned na = max_elems, nb = max_elems;
        if (explicit_len) {
            int64_t la = w ? (int64_t)s->gpr[X86_RAX] : (int32_t)s->gpr[X86_RAX];
            int64_t lb = w ? (int64_t)s->gpr[X86_RDX] : (int32_t)s->gpr[X86_RDX];
            uint64_t ula = la < 0 ? (uint64_t)(-(uint64_t)la) : (uint64_t)la;
            uint64_t ulb = lb < 0 ? (uint64_t)(-(uint64_t)lb) : (uint64_t)lb;
            na = ula < max_elems ? (unsigned)ula : max_elems;
            nb = ulb < max_elems ? (unsigned)ulb : max_elems;
        } else {
            for (unsigned i = 0; i < max_elems; ++i) if (!va[i]) { na = i; break; }
            for (unsigned j = 0; j < max_elems; ++j) if (!vb[j]) { nb = j; break; }
        }
        uint32_t all_mask = (1u << max_elems) - 1u;
        uint32_t valid_b = nb == max_elems ? all_mask : ((1u << nb) - 1u);
        uint32_t res1 = 0;
        switch ((imm >> 2) & 3u) {
        case 0: // Equal Any
            for (unsigned j = 0; j < nb; ++j)
                for (unsigned i = 0; i < na; ++i)
                    if (va[i] == vb[j]) { res1 |= 1u << j; break; }
            break;
        case 1: // Ranges
            for (unsigned j = 0; j < nb; ++j)
                for (unsigned i = 0; i + 1 < na; i += 2)
                    if (va[i] <= vb[j] && vb[j] <= va[i + 1]) { res1 |= 1u << j; break; }
            break;
        case 2: // Equal Each
            for (unsigned j = 0; j < max_elems; ++j)
                if ((j < na && j < nb && va[j] == vb[j]) || (j >= na && j >= nb)) res1 |= 1u << j;
            break;
        case 3: // Equal Ordered
            for (unsigned j = 0; j < max_elems; ++j) {
                int match = 1;
                for (unsigned k = 0; k < na; ++k) {
                    if (j + k >= nb || va[k] != vb[j + k]) { match = 0; break; }
                }
                if (match) res1 |= 1u << j;
            }
            break;
        }
        uint32_t res2 = res1;
        unsigned pol = (imm >> 4) & 3u;
        if (pol == 1u) res2 = res1 ^ all_mask;
        else if (pol == 3u) res2 = res1 ^ valid_b;
        res2 &= all_mask;
        uint64_t rflags = (res2 ? 0x1u : 0u) | (nb < max_elems ? 0x40u : 0u) | (na < max_elems ? 0x80u : 0u) |
                          ((res2 & 1u) ? 0x800u : 0u);
        if (is_index) {
            uint32_t idx = max_elems;
            if (res2) idx = (imm & 0x40u) ? (uint32_t)(31 - __builtin_clz(res2)) : (uint32_t)__builtin_ctz(res2);
            ret = rflags | ((uint64_t)idx << 32);
        } else {
            uint8_t *xmm0 = s->fx + X86_FX_XMM;
            memset(xmm0, 0, 16);
            if (imm & 0x40u) {
                for (unsigned i = 0; i < max_elems; ++i)
                    if (res2 & (1u << i)) memset(xmm0 + i * (word ? 2 : 1), 0xff, word ? 2 : 1);
            } else {
                st(xmm0, res2, 4);
            }
            ret = rflags;
        }
        break;
    }
    case X86_SSE_AESENC: case X86_SSE_AESENCLAST: case X86_SSE_AESDEC: case X86_SSE_AESDECLAST:
        aes_round(r, a, b, op == X86_SSE_AESDEC || op == X86_SSE_AESDECLAST, op == X86_SSE_AESENCLAST || op == X86_SSE_AESDECLAST);
        break;
    case X86_SSE_AESIMC: aes_imc(r, b); break;
    case X86_SSE_AESKEYGENASSIST: {
        uint32_t x1 = sub_word((uint32_t)ld(b + 4, 4)), x3 = sub_word((uint32_t)ld(b + 12, 4));
        st(r, x1, 4);
        st(r + 4, ((x1 >> 8 | x1 << 24) ^ imm) & 0xffffffffu, 4);
        st(r + 8, x3, 4);
        st(r + 12, ((x3 >> 8 | x3 << 24) ^ imm) & 0xffffffffu, 4);
        break;
    }
    case X86_SSE_PCLMULQDQ: clmul(r, ld(a + (imm & 1 ? 8 : 0), 8), ld(b + (imm & 0x10 ? 8 : 0), 8)); break;
    case X86_SSE_PERMILPS: // a's lanes chosen by b's (VPERMILPS's variable form)
        for (unsigned i = 0; i < 16; i += 4) memcpy(r + i, a + 4 * (b[i] & 3), 4);
        break;
    case X86_SSE_PERMILPD:
        for (unsigned i = 0; i < 16; i += 8) memcpy(r + i, a + 8 * (b[i] >> 1 & 1), 8);
        break;
    case X86_SSE_PERMILPSI:
        for (unsigned i = 0; i < 4; ++i) memcpy(r + 4 * i, b + 4 * (imm >> 2 * i & 3), 4);
        break;
    case X86_SSE_PERMILPDI:
        for (unsigned i = 0; i < 2; ++i) memcpy(r + 8 * i, b + 8 * (imm >> i & 1), 8);
        break;
    case X86_SSE_PSLLVD: case X86_SSE_PSLLVQ: case X86_SSE_PSRLVD: case X86_SSE_PSRLVQ: case X86_SSE_PSRAVD: {
        unsigned n = op == X86_SSE_PSLLVQ || op == X86_SSE_PSRLVQ ? 8 : 4;
        int kind = op == X86_SSE_PSLLVD || op == X86_SSE_PSLLVQ ? 0 : op == X86_SSE_PSRAVD ? 2 : 1;
        for (unsigned i = 0; i < 16; i += n) shift_lanes_one(r + i, a + i, n, ld(b + i, n), kind);
        break;
    }
    case X86_SSE_PBLENDD:
        for (unsigned i = 0; i < 4; ++i)
            if (imm >> i & 1) memcpy(r + 4 * i, b + 4 * i, 4);
        break;
    case X86_SSE_CVTPH2PS:
        for (unsigned i = 0; i < 4; ++i) st(r + 4 * i, x86_sse_half_to_single(&fe, (uint16_t)ld(b + 2 * i, 2)), 4);
        break;
    case X86_SSE_CVTPS2PH:
        for (unsigned i = 0; i < 4; ++i)
            st(r + 2 * i, x86_sse_single_to_half(&fe, (uint32_t)ld(b + 4 * i, 4), imm & 4 ? rc_of(&fe) : imm & 3), 2);
        memset(r + 8, 0, 8);
        break;
    case X86_SSE_FMA: { // a the destination, b the r/m operand, blend_mask the VEX.vvvv one (imm: X86_FMA_*)
        unsigned n = imm & X86_FMA_DOUBLE ? 8 : 4, kind = imm & X86_FMA_KIND, order = imm & X86_FMA_ORDER;
        const uint8_t *c = blend_mask;
        for (unsigned i = 0; i < (imm & X86_FMA_SCALAR ? n : 16u); i += n) {
            uint64_t x = ld(a + i, n), y = ld(b + i, n), z = ld(c + i, n), m1, m2, add;
            if (order == X86_FMA_132) m1 = x, m2 = y, add = z;
            else if (order == X86_FMA_213) m1 = z, m2 = x, add = y;
            else m1 = z, m2 = y, add = x;
            int odd = (i / n) & 1;
            int negate_product = kind == X86_FMA_NMADD || kind == X86_FMA_NMSUB;
            int negate_addend = kind == X86_FMA_MSUB || kind == X86_FMA_NMSUB || (kind == X86_FMA_MADDSUB && !odd) ||
                                (kind == X86_FMA_MSUBADD && odd);
            st(r + i, x86_sse_fma(&fe, m1, m2, add, n, negate_product, negate_addend), n);
        }
        break;
    }
    case X86_SSE_OP_COUNT:
        write = 0;
        break;
    }
    *fp = fe;
    *ret_out = ret;
    return write;
}

static uint64_t helper(void *state, uint64_t desc, uint64_t src_offset, uint64_t imm_arg) {
    X86CpuState *s = state;
    int mmx = (desc & X86_SSE_MMX) != 0;
    unsigned dst = (unsigned)(desc >> X86_SSE_DST_SHIFT) & (mmx ? 7u : X86_SSE_DST_MASK), imm = (unsigned)imm_arg & 0xff;
    uint8_t *d = (uint8_t *)state + (mmx ? X86_SLOT_MM(dst) : X86_SLOT_XMM(dst));
    uint8_t a[16] = {0}, b[16] = {0}, r[16] = {0};
    memcpy(a, d, mmx ? 8 : 16);
    memcpy(b, (uint8_t *)state + src_offset, mmx ? 8 : 16);
    memcpy(r, a, mmx ? 8 : 16);
    uint32_t mx = (uint32_t)ld(s->fx + X86_FX_MXCSR, 4);
    Fp fe = {mx, 0, 0};
    uint64_t ret = 0;
    // The third operand: XMM0 for the legacy forms (BLENDVPS), staged by the VEX ones.
    const uint8_t *third = desc & X86_SSE_VEX ? (uint8_t *)state + X86_SLOT_VEX_THIRD + (desc & X86_SSE_HIGH ? 16 : 0)
                                              : s->fx + X86_FX_XMM;
    if (x86_sse_lane(s, (uint32_t)desc, imm, a, b, r, third, &fe, &ret)) {
        if (mmx) {
            memcpy(d, r, 8);
            d[8] = 0xff;
            d[9] = 0xff;
            memset(d + 10, 0, 6);
            s->fx[4] = 0xff;
            s->fx[3] &= (uint8_t)~0x38u;
        } else {
            memcpy(d, r, 16);
        }
    }
    if (fe.flags & ~mx) st(s->fx + X86_FX_MXCSR, mx | fe.flags, 4); // sticky
    return ret;
}

static const uint64_t x86_helper_fp[] = {X86_HELPER_FP_SPAN, 0};
// And RAX and RDX: the lengths of PCMPESTRI's and PCMPESTRM's strings.
static const uint64_t x86_helper_sse_reads[] = {X86_HELPER_FP_SPAN, IR_STATE_SPAN(offsetof(X86CpuState, gpr) + 8 * X86_RAX, 8),
                                                IR_STATE_SPAN(offsetof(X86CpuState, gpr) + 8 * X86_RDX, 8), 0};

// What one call touches (IrHelper.touch): the registers its descriptor names, never the rest of
// the floating-point state. An operation reads and writes its destination unless it is listed here.
enum { USES_DST = 1, WRITES_DST = 2, USES_THIRD = 4, USES_LENGTHS = 8, WRITES_XMM0 = 16 };
static unsigned uses(X86SseOp op) {
    switch (op) {
    // Every byte of the result is the source's.
    case X86_SSE_MOV128: case X86_SSE_MOVSS_LOAD: case X86_SSE_MOVSD_LOAD: case X86_SSE_MOVD_ZX: case X86_SSE_MOVQ_ZX:
    case X86_SSE_MOVDDUP: case X86_SSE_MOVSHDUP: case X86_SSE_MOVSLDUP:
    case X86_SSE_PABSB: case X86_SSE_PABSW: case X86_SSE_PABSD: case X86_SSE_PHMINPOSUW:
    case X86_SSE_PSLLWI: case X86_SSE_PSLLDI: case X86_SSE_PSLLQI: case X86_SSE_PSRLWI: case X86_SSE_PSRLDI: case X86_SSE_PSRLQI:
    case X86_SSE_PSRAWI: case X86_SSE_PSRADI: case X86_SSE_PSLLDQ: case X86_SSE_PSRLDQ:
    case X86_SSE_PSHUFD: case X86_SSE_PSHUFLW: case X86_SSE_PSHUFHW: case X86_SSE_PERMILPSI: case X86_SSE_PERMILPDI:
    case X86_SSE_PMOVSXBW: case X86_SSE_PMOVSXBD: case X86_SSE_PMOVSXBQ: case X86_SSE_PMOVSXWD: case X86_SSE_PMOVSXWQ:
    case X86_SSE_PMOVSXDQ: case X86_SSE_PMOVZXBW: case X86_SSE_PMOVZXBD: case X86_SSE_PMOVZXBQ: case X86_SSE_PMOVZXWD:
    case X86_SSE_PMOVZXWQ: case X86_SSE_PMOVZXDQ:
    case X86_SSE_SQRTPS: case X86_SSE_SQRTPD: case X86_SSE_RCPPS: case X86_SSE_RSQRTPS: case X86_SSE_ROUNDPS: case X86_SSE_ROUNDPD:
    case X86_SSE_CVTPS2PD: case X86_SSE_CVTPD2PS: case X86_SSE_CVTDQ2PS: case X86_SSE_CVTDQ2PD: case X86_SSE_CVTPS2DQ:
    case X86_SSE_CVTTPS2DQ: case X86_SSE_CVTPD2DQ: case X86_SSE_CVTTPD2DQ: case X86_SSE_CVTPH2PS: case X86_SSE_CVTPS2PH:
    case X86_SSE_AESIMC: case X86_SSE_AESKEYGENASSIST:
        return WRITES_DST;
    // The result goes to a general register or the flags: of the source alone,
    case X86_SSE_PEXTRB: case X86_SSE_PEXTRW: case X86_SSE_PEXTRD: case X86_SSE_PEXTRQ: case X86_SSE_EXTRACTPS:
    case X86_SSE_PMOVMSKB: case X86_SSE_MOVMSKPS: case X86_SSE_MOVMSKPD: case X86_SSE_MOVD_OUT: case X86_SSE_MOVQ_OUT:
    case X86_SSE_CVTSS2SI: case X86_SSE_CVTTSS2SI: case X86_SSE_CVTSD2SI: case X86_SSE_CVTTSD2SI: case X86_SSE_CRC32:
    case X86_SSE_LDMXCSR:
        return 0;
    // or of both operands.
    case X86_SSE_PTEST: case X86_SSE_UCOMISS: case X86_SSE_COMISS: case X86_SSE_UCOMISD: case X86_SSE_COMISD:
    case X86_SSE_PCMPISTRI:
        return USES_DST;
    case X86_SSE_PCMPESTRI: return USES_DST | USES_LENGTHS;
    case X86_SSE_PCMPISTRM: return USES_DST | WRITES_XMM0;
    case X86_SSE_PCMPESTRM: return USES_DST | USES_LENGTHS | WRITES_XMM0;
    case X86_SSE_PBLENDVB: case X86_SSE_BLENDVPS: case X86_SSE_BLENDVPD: case X86_SSE_FMA:
        return USES_DST | WRITES_DST | USES_THIRD;
    default: return USES_DST | WRITES_DST;
    }
}

// Of an operation on the low bytes of its registers: how many of the source it needs and of the
// destination, and how many low bytes of the destination it makes (the rest stays as it was).
// 0 where that is not said.
static int low_part(X86SseOp op, int w, unsigned *from, unsigned *into, unsigned *makes) {
    switch (op) {
    case X86_SSE_ADDSS: case X86_SSE_SUBSS: case X86_SSE_MULSS: case X86_SSE_DIVSS: case X86_SSE_MINSS: case X86_SSE_MAXSS:
    case X86_SSE_CMPSS:
        return *from = *into = *makes = 4, 1;
    case X86_SSE_ADDSD: case X86_SSE_SUBSD: case X86_SSE_MULSD: case X86_SSE_DIVSD: case X86_SSE_MINSD: case X86_SSE_MAXSD:
    case X86_SSE_CMPSD:
        return *from = *into = *makes = 8, 1;
    case X86_SSE_SQRTSS: case X86_SSE_RCPSS: case X86_SSE_RSQRTSS: case X86_SSE_ROUNDSS: case X86_SSE_MOVSS_REG:
        return *from = *makes = 4, *into = 0, 1;
    case X86_SSE_SQRTSD: case X86_SSE_ROUNDSD: case X86_SSE_MOVSD_REG: return *from = *makes = 8, *into = 0, 1;
    case X86_SSE_CVTSS2SD: return *from = 4, *makes = 8, *into = 0, 1;
    case X86_SSE_CVTSD2SS: return *from = 8, *makes = 4, *into = 0, 1;
    case X86_SSE_CVTSI2SS: return *from = w ? 8 : 4, *makes = 4, *into = 0, 1;
    case X86_SSE_CVTSI2SD: return *from = w ? 8 : 4, *makes = 8, *into = 0, 1;
    case X86_SSE_MOVSS_LOAD: case X86_SSE_MOVD_ZX: return *from = 4, *makes = 16, *into = 0, 1;
    case X86_SSE_MOVSD_LOAD: case X86_SSE_MOVQ_ZX: case X86_SSE_CVTPS2PD: case X86_SSE_CVTDQ2PD: return *from = 8, *makes = 16, *into = 0, 1;
    case X86_SSE_UCOMISS: case X86_SSE_COMISS: return *from = *into = 4, *makes = 0, 1;
    case X86_SSE_UCOMISD: case X86_SSE_COMISD: return *from = *into = 8, *makes = 0, 1;
    case X86_SSE_CVTSS2SI: case X86_SSE_CVTTSS2SI: case X86_SSE_MOVD_OUT: return *from = 4, *into = *makes = 0, 1;
    case X86_SSE_CVTSD2SI: case X86_SSE_CVTTSD2SI: case X86_SSE_MOVQ_OUT: return *from = 8, *into = *makes = 0, 1;
    default: return 0;
    }
}

static int touch(uint64_t desc, uint64_t src_offset, uint64_t imm, IrHelperTouch *t) {
    (void)imm;
    unsigned op = (unsigned)desc & 0xffff, nr = 0, nw = 0;
    if (op >= X86_SSE_OP_COUNT) return 0;
    unsigned u = uses((X86SseOp)op);
    int mmx = (desc & X86_SSE_MMX) != 0;
    unsigned dst = (unsigned)(desc >> X86_SSE_DST_SHIFT) & (mmx ? 7u : X86_SSE_DST_MASK);
    uint32_t d = mmx ? X86_SLOT_MM(dst) : X86_SLOT_XMM(dst), mxcsr = (uint32_t)offsetof(X86CpuState, fx) + X86_FX_MXCSR;
    uint32_t xmm0 = X86_SLOT_XMM(0);
    t->reads[nr++] = IR_STATE_SPAN(src_offset, mmx ? 8 : 16);
    t->reads[nr++] = IR_STATE_SPAN(mxcsr, 4);
    t->writes[nw++] = IR_STATE_SPAN(mxcsr, 4); // the sticky flags, or LDMXCSR's value
    if (u & USES_DST) t->reads[nr++] = IR_STATE_SPAN(d, mmx ? 8 : 16);
    if (u & WRITES_DST) t->writes[nw++] = IR_STATE_SPAN(d, 16);
    if ((u & WRITES_DST) && mmx) { // an MMX register is an x87 one: all of them valid, the top the first
        t->reads[nr++] = IR_STATE_SPAN(offsetof(X86CpuState, fx) + X86_FX_FSW, 4);
        t->writes[nw++] = IR_STATE_SPAN(offsetof(X86CpuState, fx) + X86_FX_FSW, 4);
    }
    if (u & USES_THIRD) t->reads[nr++] = IR_STATE_SPAN(desc & X86_SSE_VEX ? X86_SLOT_VEX_THIRD + (desc & X86_SSE_HIGH ? 16u : 0u) : xmm0, 16);
    if (u & USES_LENGTHS) {
        t->reads[nr++] = IR_STATE_SPAN(X86_SLOT_GPR(X86_RAX), 8);
        t->reads[nr++] = IR_STATE_SPAN(X86_SLOT_GPR(X86_RDX), 8);
    }
    if (u & WRITES_XMM0) t->writes[nw++] = IR_STATE_SPAN(xmm0, 16);
    t->reads[nr] = t->writes[nw] = 0;
    unsigned from, into, makes;
    t->exact = !mmx && low_part((X86SseOp)op, (desc & X86_SSE_W) != 0, &from, &into, &makes);
    if (t->exact) {
        unsigned n = 0;
        t->needs[n++] = IR_STATE_SPAN(src_offset, from);
        t->needs[n++] = IR_STATE_SPAN(mxcsr, 4);
        if (into) t->needs[n++] = IR_STATE_SPAN(d, into);
        t->needs[n] = 0;
        t->makes = makes ? IR_STATE_SPAN(d, makes) : 0;
    }
    return 1;
}
const IrHelper x86_sse_helper = {"sse", helper, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, X86_HELPER_SSE, 3, x86_helper_sse_reads, x86_helper_fp,
                                 touch, 1 | 2};

// The same with the descriptor and imm8 in one argument (desc | imm << 32), for CALL_IF, whose
// helper has two.
static uint64_t helper_packed(void *state, uint64_t desc_imm, uint64_t src_offset, uint64_t unused) {
    (void)unused;
    return helper(state, (uint32_t)desc_imm, src_offset, desc_imm >> 32);
}
static int touch_packed(uint64_t desc_imm, uint64_t src_offset, uint64_t unused, IrHelperTouch *t) {
    (void)unused;
    return touch((uint32_t)desc_imm, src_offset, desc_imm >> 32, t);
}
const IrHelper x86_sse_exact_helper = {"sse_exact", helper_packed, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                       X86_HELPER_SSE_EXACT, 2, x86_helper_sse_reads, x86_helper_fp, touch_packed, 1 | 2};

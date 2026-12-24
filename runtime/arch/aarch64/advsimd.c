// What the AArch64 floating-point and Advanced SIMD instructions compute (advsimd.h). The decoding
// follows the Arm ARM's encoding index for "Data processing - scalar floating-point and Advanced
// SIMD", one function per class; each computes into a copy of the destination and writes the
// guest's state only once it has accepted the encoding.

#include "advsimd.h"

#include "../../third_party/softfloat3/platform.h"
#include "../../third_party/softfloat3/softfloat.h"

#include <math.h>
#include <string.h>

typedef AArch64CpuState State;

enum {
    FPSR_IOC = 1u << 0,
    FPSR_DZC = 1u << 1,
    FPSR_OFC = 1u << 2,
    FPSR_UFC = 1u << 3,
    FPSR_IXC = 1u << 4,
    FPSR_IDC = 1u << 7,
    FPSR_QC = 1u << 27,
    FPCR_FZ = 1u << 24,
    FPCR_DN = 1u << 25,
    FPCR_AHP = 1u << 26,
};

// One instruction's view of FPCR and the FPSR bits it raises.
typedef struct {
    uint32_t fpcr, fpsr;
    unsigned features; // AARCH64_FEATURE_*
} Fp;

static unsigned bits(uint32_t insn, unsigned low, unsigned count) { return (insn >> low) & ((1u << count) - 1u); }

// ---- Elements -----------------------------------------------------------------------------------

static uint64_t lane(const unsigned char *v, unsigned i, unsigned esz) {
    uint64_t x = 0;
    memcpy(&x, v + i * esz, esz);
    return x;
}
static void set_lane(unsigned char *v, unsigned i, unsigned esz, uint64_t x) { memcpy(v + i * esz, &x, esz); }
static uint64_t emask(unsigned esz) { return esz >= 8 ? ~UINT64_C(0) : (UINT64_C(1) << (8u * esz)) - 1u; }
static int64_t sx(uint64_t x, unsigned esz) {
    unsigned sh = 64u - 8u * esz;
    return (int64_t)(x << sh) >> sh;
}
static int64_t smax_of(unsigned esz) { return (int64_t)(emask(esz) >> 1); }
static int64_t smin_of(unsigned esz) { return -smax_of(esz) - 1; }

// Signed and unsigned saturation of a value that fits 64 bits to `esz` bytes, raising QC.
static uint64_t sat_s(Fp *fp, int64_t v, unsigned esz) {
    if (v > smax_of(esz)) {
        fp->fpsr |= FPSR_QC;
        v = smax_of(esz);
    } else if (v < smin_of(esz)) {
        fp->fpsr |= FPSR_QC;
        v = smin_of(esz);
    }
    return (uint64_t)v & emask(esz);
}
static uint64_t sat_u(Fp *fp, uint64_t v, unsigned esz) {
    if (v > emask(esz)) {
        fp->fpsr |= FPSR_QC;
        v = emask(esz);
    }
    return v;
}
// A signed value to unsigned saturation (SQXTUN, SQSHRUN, SQSHLU).
static uint64_t sat_su(Fp *fp, int64_t v, unsigned esz) {
    if (v < 0) {
        fp->fpsr |= FPSR_QC;
        return 0;
    }
    return sat_u(fp, (uint64_t)v, esz);
}

// Saturating add and subtract of elements (`esz` bytes, any size).
static uint64_t qadd_s(Fp *fp, uint64_t a, uint64_t b, unsigned esz) {
    int64_t x = sx(a, esz), y = sx(b, esz), r;
    if (esz < 8) return sat_s(fp, x + y, esz);
    if (__builtin_add_overflow(x, y, &r)) {
        fp->fpsr |= FPSR_QC;
        r = x < 0 ? INT64_MIN : INT64_MAX;
    }
    return (uint64_t)r;
}
static uint64_t qsub_s(Fp *fp, uint64_t a, uint64_t b, unsigned esz) {
    int64_t x = sx(a, esz), y = sx(b, esz), r;
    if (esz < 8) return sat_s(fp, x - y, esz);
    if (__builtin_sub_overflow(x, y, &r)) {
        fp->fpsr |= FPSR_QC;
        r = x < 0 ? INT64_MIN : INT64_MAX;
    }
    return (uint64_t)r;
}
static uint64_t qadd_u(Fp *fp, uint64_t a, uint64_t b, unsigned esz) {
    uint64_t r = a + b;
    if (esz < 8) return sat_u(fp, r, esz);
    if (r < a) {
        fp->fpsr |= FPSR_QC;
        r = ~UINT64_C(0);
    }
    return r;
}
static uint64_t qsub_u(Fp *fp, uint64_t a, uint64_t b) {
    if (b > a) {
        fp->fpsr |= FPSR_QC;
        return 0;
    }
    return a - b;
}
// SUQADD: signed a + unsigned b, signed saturation. USQADD: unsigned a + signed b, unsigned.
static uint64_t suqadd(Fp *fp, uint64_t a, uint64_t b, unsigned esz) {
    int64_t x = sx(a, esz);
    uint64_t y = b & emask(esz);
    if (esz < 8) return sat_s(fp, x + (int64_t)y, esz);
    if (x >= 0 ? y > (uint64_t)INT64_MAX - (uint64_t)x : (y > (uint64_t)INT64_MAX + (uint64_t)(-(x + 1)) + 1u)) {
        fp->fpsr |= FPSR_QC;
        return (uint64_t)INT64_MAX;
    }
    return (uint64_t)x + y;
}
static uint64_t usqadd(Fp *fp, uint64_t a, uint64_t b, unsigned esz) {
    int64_t y = sx(b, esz);
    uint64_t x = a & emask(esz);
    if (y < 0) {
        uint64_t m = (uint64_t)(-(y + 1)) + 1u;
        if (m > x) {
            fp->fpsr |= FPSR_QC;
            return 0;
        }
        return x - m;
    }
    uint64_t r = x + (uint64_t)y;
    if (esz == 8 && r < x) {
        fp->fpsr |= FPSR_QC;
        return ~UINT64_C(0);
    }
    return sat_u(fp, r, esz);
}

// Right shifts by 0..(any) of a 64-bit value, with the rounding constant 2^(shift-1) added first
// in enough precision (SRSHR, URSHR, RSHRN, the rounding shifts by register).
static uint64_t shr_u(uint64_t v, unsigned sh, int round) {
    if (sh == 0) return v;
    uint64_t hi = sh >= 64u ? 0 : v >> sh;
    uint64_t bit = sh > 64u ? 0 : (v >> (sh - 1u)) & 1u;
    return round ? hi + bit : hi;
}
static int64_t shr_s(int64_t v, unsigned sh, int round) {
    if (sh == 0) return v;
    int64_t hi = sh >= 64u ? (v < 0 ? -1 : 0) : v >> sh;
    int64_t bit = (int64_t)(((uint64_t)(sh > 64u ? (v < 0 ? -1 : 0) : v >> (sh - 1u))) & 1u);
    return round ? hi + bit : hi;
}

// Left shift with saturation, signed and unsigned (SQSHL, UQSHL, SQSHLU).
// The bound a saturating shift went past: QC, then the largest or smallest element.
static uint64_t qshl_bound_s(Fp *fp, int64_t v, unsigned esz) {
    fp->fpsr |= FPSR_QC;
    return (uint64_t)(v < 0 ? smin_of(esz) : smax_of(esz)) & emask(esz);
}
static uint64_t qshl_s(Fp *fp, int64_t v, unsigned sh, unsigned esz) {
    if (v == 0) return 0;
    if (sh >= 8u * esz) return qshl_bound_s(fp, v, esz);
    int64_t r = (int64_t)((uint64_t)v << sh);
    if ((r >> sh) != v) return qshl_bound_s(fp, v, esz);
    if (esz == 8) return (uint64_t)r;
    return sat_s(fp, r, esz);
}
static uint64_t qshl_u(Fp *fp, uint64_t v, unsigned sh, unsigned esz) {
    if (v == 0) return 0;
    if (sh >= 8u * esz || (v << sh) >> sh != v) {
        fp->fpsr |= FPSR_QC;
        return emask(esz);
    }
    return sat_u(fp, v << sh, esz);
}

// The shifts by register: SSHL, USHL, SRSHL, URSHL, SQSHL, UQSHL, SQRSHL, UQRSHL. `m`'s low byte is
// the signed shift.
static uint64_t shl_reg(Fp *fp, uint64_t a, uint64_t m, unsigned esz, int is_unsigned, int round, int saturate) {
    int sh = (int8_t)(m & 0xffu);
    unsigned ebits = 8u * esz;
    if (is_unsigned) {
        uint64_t v = a & emask(esz);
        if (sh >= 0) {
            if (saturate) return qshl_u(fp, v, (unsigned)sh, esz);
            return (unsigned)sh >= ebits ? 0 : (v << sh) & emask(esz);
        }
        return shr_u(v, (unsigned)-sh, round) & emask(esz);
    }
    int64_t v = sx(a, esz);
    if (sh >= 0) {
        if (saturate) return qshl_s(fp, v, (unsigned)sh, esz);
        return (unsigned)sh >= ebits ? 0 : ((uint64_t)v << sh) & emask(esz);
    }
    return (uint64_t)shr_s(v, (unsigned)-sh, round) & emask(esz);
}

static unsigned clz_e(uint64_t v, unsigned esz) {
    unsigned ebits = 8u * esz;
    v &= emask(esz);
    if (!v) return ebits;
    return (unsigned)__builtin_clzll(v) - (64u - ebits);
}

static uint64_t pmul8(uint64_t a, uint64_t b) { // polynomial product of two bytes, 16 bits
    uint64_t r = 0;
    for (unsigned i = 0; i < 8u; ++i)
        if ((b >> i) & 1u) r ^= a << i;
    return r & 0xffffu;
}

// ---- Floating point -----------------------------------------------------------------------------
// Values are raw bits in a uint64_t, `esz` bytes: 2 (half), 4 (single), 8 (double).

static uint64_t f_sign(unsigned esz) { return UINT64_C(1) << (8u * esz - 1u); }
static uint64_t f_expmask(unsigned esz) {
    return esz == 2 ? 0x7c00u : esz == 4 ? 0x7f800000u : UINT64_C(0x7ff0000000000000);
}
static uint64_t f_fracmask(unsigned esz) {
    return esz == 2 ? 0x3ffu : esz == 4 ? 0x7fffffu : UINT64_C(0xfffffffffffff);
}
static uint64_t f_qbit(unsigned esz) { return (f_fracmask(esz) + 1u) >> 1; }
static uint64_t f_defnan(unsigned esz) { return f_expmask(esz) | f_qbit(esz); }
static int f_isnan(uint64_t v, unsigned esz) { return (v & ~f_sign(esz) & emask(esz)) > f_expmask(esz); }
static int f_issnan(uint64_t v, unsigned esz) { return f_isnan(v, esz) && !(v & f_qbit(esz)); }
static int f_isinf(uint64_t v, unsigned esz) { return (v & ~f_sign(esz) & emask(esz)) == f_expmask(esz); }
static int f_iszero(uint64_t v, unsigned esz) { return (v & ~f_sign(esz) & emask(esz)) == 0; }
static int f_isdenorm(uint64_t v, unsigned esz) { return !(v & f_expmask(esz)) && (v & f_fracmask(esz)); }
static uint64_t f_inf(unsigned esz, int neg) { return f_expmask(esz) | (neg ? f_sign(esz) : 0); }
static uint64_t f_maxnorm(unsigned esz, int neg) {
    return ((f_expmask(esz) - (f_fracmask(esz) + 1u)) | f_fracmask(esz)) | (neg ? f_sign(esz) : 0);
}
// 2.0, 1.5 and 3.0 of a size.
static uint64_t f_const(unsigned esz, unsigned which) {
    static const uint64_t c[3][3] = {
        {0x4000u, 0x3e00u, 0x4200u},
        {0x40000000u, 0x3fc00000u, 0x40400000u},
        {UINT64_C(0x4000000000000000), UINT64_C(0x3ff8000000000000), UINT64_C(0x4008000000000000)},
    };
    return c[esz == 2 ? 0 : esz == 4 ? 1 : 2][which];
}

static double f_to_double(uint64_t v, unsigned esz) {
    if (esz == 8) {
        double d;
        memcpy(&d, &v, 8);
        return d;
    }
    if (esz == 2) v = f16_to_f32((float16_t){(uint16_t)v}).v;
    uint32_t u = (uint32_t)v;
    float f;
    memcpy(&f, &u, 4);
    return (double)f;
}

// FPUnpack's flush of a denormal input to zero (FPCR.FZ; half precision never flushes here).
static uint64_t f_flush(Fp *fp, uint64_t v, unsigned esz) {
    if ((fp->fpcr & FPCR_FZ) && esz != 2 && f_isdenorm(v, esz)) {
        fp->fpsr |= FPSR_IDC;
        return v & f_sign(esz);
    }
    return v;
}

// FPProcessNaN.
static uint64_t f_procnan(Fp *fp, uint64_t v, unsigned esz) {
    if (f_issnan(v, esz)) fp->fpsr |= FPSR_IOC;
    if (fp->fpcr & FPCR_DN) return f_defnan(esz);
    return v | f_qbit(esz);
}
// FPProcessNaNs (two or three operands): 1 and *out when one of them is a NaN.
static int f_nans(Fp *fp, const uint64_t *ops, unsigned n, unsigned esz, uint64_t *out) {
    for (unsigned i = 0; i < n; ++i)
        if (f_issnan(ops[i], esz)) {
            *out = f_procnan(fp, ops[i], esz);
            return 1;
        }
    for (unsigned i = 0; i < n; ++i)
        if (f_isnan(ops[i], esz)) {
            *out = f_procnan(fp, ops[i], esz);
            return 1;
        }
    return 0;
}

static uint_fast8_t sf_mode_of(uint32_t fpcr) {
    switch ((fpcr >> 22) & 3u) {
    case 0: return softfloat_round_near_even;
    case 1: return softfloat_round_max;
    case 2: return softfloat_round_min;
    default: return softfloat_round_minMag;
    }
}
static void sf_begin(uint_fast8_t mode) {
    softfloat_roundingMode = mode;
    softfloat_detectTininess = softfloat_tininess_beforeRounding;
    softfloat_exceptionFlags = 0;
}
static void sf_flags(Fp *fp, uint_fast8_t f) {
    if (f & softfloat_flag_invalid) fp->fpsr |= FPSR_IOC;
    if (f & softfloat_flag_infinite) fp->fpsr |= FPSR_DZC;
    if (f & softfloat_flag_overflow) fp->fpsr |= FPSR_OFC;
    if (f & softfloat_flag_underflow) fp->fpsr |= FPSR_UFC;
    if (f & softfloat_flag_inexact) fp->fpsr |= FPSR_IXC;
}
// The end of an arithmetic operation whose operands were not NaNs: an invalid one's NaN is the
// default NaN; with FPCR.FZ a result that was tiny before rounding is a zero, and raises UFC alone.
static uint64_t sf_end(Fp *fp, uint64_t r, unsigned esz) {
    uint_fast8_t f = softfloat_exceptionFlags;
    if (f_isnan(r, esz)) r = f_defnan(esz);
    if ((fp->fpcr & FPCR_FZ) && esz != 2 && (f_isdenorm(r, esz) || (f & softfloat_flag_underflow))) {
        r &= f_sign(esz);
        f = (uint_fast8_t)((f & ~(softfloat_flag_inexact | softfloat_flag_underflow)) | softfloat_flag_underflow);
    }
    sf_flags(fp, f);
    return r;
}

enum {
    F_ADD,
    F_SUB,
    F_MUL,
    F_DIV,
    F_MAX,
    F_MIN,
    F_MAXNM,
    F_MINNM,
    F_MULX,
    F_ABD,
    F_RECPS,
    F_RSQRTS,
    F_NMUL,
    F_SQRT, // half_op's
    F_FMA,
};

// A half-precision result from `t`, the exact one or the exact one rounded to odd in double: rounded
// once, with `mode`. Double's 53 bits are more than the 2 * 11 + 2 that makes that right for every
// operation here, and FMA's and the reciprocal steps' sums are rounded to odd, which keeps what is
// below in the last bit.
static uint64_t half_round(float64_t t, uint_fast8_t mode) {
    softfloat_roundingMode = softfloat_round_odd;
    float32_t x = f64_to_f32(t);
    softfloat_roundingMode = mode;
    return f32_to_f16(x).v;
}
static float64_t half_wide(uint64_t v) { return f32_to_f64(f16_to_f32((float16_t){(uint16_t)v})); }
// An operation on half-precision operands (never NaNs): in double rounded to odd, then to half. The
// sign of an exact zero sum depends on the mode, so a zero is computed again in it (exactly).
static uint64_t half_op(unsigned op, uint64_t a, uint64_t b, uint64_t c) {
    uint_fast8_t mode = softfloat_roundingMode;
    float64_t x = half_wide(a), y = half_wide(b), z = half_wide(c), t;
    softfloat_roundingMode = softfloat_round_odd;
    for (;;) {
        switch (op) {
        case F_ADD: t = f64_add(x, y); break;
        case F_SUB: t = f64_sub(x, y); break;
        case F_MUL: t = f64_mul(x, y); break;
        case F_DIV: t = f64_div(x, y); break;
        case F_SQRT: t = f64_sqrt(x); break;
        default: t = f64_mulAdd(x, y, z); break; // F_FMA
        }
        if (!f_iszero(t.v, 8) || softfloat_roundingMode == mode) break;
        softfloat_roundingMode = mode;
    }
    return half_round(t, mode);
}

static uint64_t sf_add(uint64_t a, uint64_t b, unsigned esz) {
    if (esz == 2) return half_op(F_ADD, a, b, 0);
    return esz == 4 ? f32_add((float32_t){(uint32_t)a}, (float32_t){(uint32_t)b}).v
                    : f64_add((float64_t){a}, (float64_t){b}).v;
}
static uint64_t sf_sub(uint64_t a, uint64_t b, unsigned esz) {
    if (esz == 2) return half_op(F_SUB, a, b, 0);
    return esz == 4 ? f32_sub((float32_t){(uint32_t)a}, (float32_t){(uint32_t)b}).v
                    : f64_sub((float64_t){a}, (float64_t){b}).v;
}
static uint64_t sf_mul(uint64_t a, uint64_t b, unsigned esz) {
    if (esz == 2) return half_op(F_MUL, a, b, 0);
    return esz == 4 ? f32_mul((float32_t){(uint32_t)a}, (float32_t){(uint32_t)b}).v
                    : f64_mul((float64_t){a}, (float64_t){b}).v;
}
static uint64_t sf_div(uint64_t a, uint64_t b, unsigned esz) {
    if (esz == 2) return half_op(F_DIV, a, b, 0);
    return esz == 4 ? f32_div((float32_t){(uint32_t)a}, (float32_t){(uint32_t)b}).v
                    : f64_div((float64_t){a}, (float64_t){b}).v;
}
static uint64_t sf_fma(uint64_t a, uint64_t b, uint64_t c, unsigned esz) { // a * b + c, one rounding
    if (esz == 2) return half_op(F_FMA, a, b, c);
    return esz == 4 ? f32_mulAdd((float32_t){(uint32_t)a}, (float32_t){(uint32_t)b}, (float32_t){(uint32_t)c}).v
                    : f64_mulAdd((float64_t){a}, (float64_t){b}, (float64_t){c}).v;
}

// FPMax, FPMin of two numbers (no NaNs): +0 is the larger zero.
static uint64_t f_maxmin(uint64_t a, uint64_t b, unsigned esz, int is_max) {
    if (f_iszero(a, esz) && f_iszero(b, esz)) {
        int sa = (a & f_sign(esz)) != 0, sb = (b & f_sign(esz)) != 0;
        if (is_max) return sa && !sb ? b : a;
        return !sa && sb ? b : a;
    }
    double x = f_to_double(a, esz), y = f_to_double(b, esz);
    if (is_max) return x >= y ? a : b;
    return x <= y ? a : b;
}

// The two-operand arithmetic (FPAdd, FPSub, FPMul, FPDiv, FPMax, FPMin, FPMaxNum, FPMinNum,
// FPMulX, FABD, FPRecipStepFused, FPRSqrtStepFused, FNMUL).
static uint64_t f_op2(Fp *fp, unsigned op, uint64_t a, uint64_t b, unsigned esz) {
    uint64_t sign = f_sign(esz);
    a = f_flush(fp, a, esz);
    b = f_flush(fp, b, esz);
    if (op == F_MAXNM || op == F_MINNM) {
        int qa = f_isnan(a, esz) && !f_issnan(a, esz), qb = f_isnan(b, esz) && !f_issnan(b, esz);
        if (qa && !f_isnan(b, esz)) a = f_inf(esz, op == F_MAXNM);
        else if (qb && !f_isnan(a, esz)) b = f_inf(esz, op == F_MAXNM);
    }
    if (op == F_RECPS || op == F_RSQRTS) a ^= sign;
    uint64_t ops[2] = {a, b}, r;
    if (f_nans(fp, ops, 2, esz, &r)) {
        if (op == F_ABD) r &= ~sign;
        if (op == F_NMUL) r ^= sign;
        return r;
    }
    switch (op) {
    case F_MAX:
    case F_MAXNM: return f_maxmin(a, b, esz, 1);
    case F_MIN:
    case F_MINNM: return f_maxmin(a, b, esz, 0);
    default: break;
    }
    int inf_zero = (f_isinf(a, esz) && f_iszero(b, esz)) || (f_iszero(a, esz) && f_isinf(b, esz));
    if (op == F_MULX && inf_zero) return f_const(esz, 0) | ((a ^ b) & sign);
    if (op == F_RECPS && inf_zero) return f_const(esz, 0);
    if (op == F_RSQRTS && inf_zero) return f_const(esz, 1);
    sf_begin(sf_mode_of(fp->fpcr));
    switch (op) {
    case F_ADD: r = sf_add(a, b, esz); break;
    case F_SUB:
    case F_ABD: r = sf_sub(a, b, esz); break;
    case F_MUL:
    case F_MULX:
    case F_NMUL: r = sf_mul(a, b, esz); break;
    case F_DIV: r = sf_div(a, b, esz); break;
    case F_RECPS: r = sf_fma(a, b, f_const(esz, 0), esz); break;
    default: // F_RSQRTS: (3 - a * b) / 2 rounded once
        if (esz == 2) { // in double, exactly, then halved
            float64_t t = f64_mulAdd(half_wide(a), half_wide(b), (float64_t){f_const(8, 2)});
            if (!f_isinf(t.v, 8) && !f_iszero(t.v, 8)) t.v -= UINT64_C(1) << 52;
            r = half_round(t, softfloat_roundingMode);
        } else if (esz == 4) {
            // In double, rounded to odd, then halved (exact) and rounded to single: one rounding.
            uint_fast8_t mode = softfloat_roundingMode;
            softfloat_roundingMode = softfloat_round_odd;
            float64_t x = f32_to_f64((float32_t){(uint32_t)a}), y = f32_to_f64((float32_t){(uint32_t)b});
            float64_t t = f64_mulAdd(x, y, (float64_t){f_const(8, 2)});
            softfloat_roundingMode = mode;
            if (!f_isinf(t.v, 8) && !f_iszero(t.v, 8)) t.v -= UINT64_C(1) << 52; // halve
            r = f64_to_f32(t).v;
        } else {
            // Halve an operand whose halving is exact, so that the one rounding is of the result.
            uint64_t ea = (a >> 52) & 0x7ffu, eb = (b >> 52) & 0x7ffu;
            if (ea > 1u && ea != 0x7ffu) r = sf_fma(a - (UINT64_C(1) << 52), b, f_const(8, 1), 8);
            else if (eb > 1u && eb != 0x7ffu) r = sf_fma(a, b - (UINT64_C(1) << 52), f_const(8, 1), 8);
            else {
                r = sf_fma(a, b, f_const(8, 2), 8);
                if (!f_isinf(r, 8) && !f_isnan(r, 8)) r -= UINT64_C(1) << 52;
            }
        }
        break;
    }
    r = sf_end(fp, r & emask(esz), esz);
    if (op == F_ABD) r &= ~sign;
    if (op == F_NMUL) r ^= sign;
    return r;
}

// FPMulAdd(addend, op1, op2): addend + op1 * op2 with one rounding.
static uint64_t f_muladd(Fp *fp, uint64_t addend, uint64_t a, uint64_t b, unsigned esz) {
    addend = f_flush(fp, addend, esz);
    a = f_flush(fp, a, esz);
    b = f_flush(fp, b, esz);
    int inf_zero = (f_isinf(a, esz) && f_iszero(b, esz)) || (f_iszero(a, esz) && f_isinf(b, esz));
    if (f_isnan(addend, esz) && !f_issnan(addend, esz) && inf_zero && !f_issnan(a, esz) && !f_issnan(b, esz)) {
        fp->fpsr |= FPSR_IOC;
        return f_defnan(esz);
    }
    uint64_t ops[3] = {addend, a, b}, r;
    if (f_nans(fp, ops, 3, esz, &r)) return r;
    sf_begin(sf_mode_of(fp->fpcr));
    r = sf_fma(a, b, addend, esz);
    return sf_end(fp, r & emask(esz), esz);
}

static uint64_t f_sqrt(Fp *fp, uint64_t a, unsigned esz) {
    a = f_flush(fp, a, esz);
    if (f_isnan(a, esz)) return f_procnan(fp, a, esz);
    sf_begin(sf_mode_of(fp->fpcr));
    uint64_t r = esz == 2   ? half_op(F_SQRT, a, 0, 0)
                 : esz == 4 ? f32_sqrt((float32_t){(uint32_t)a}).v
                            : f64_sqrt((float64_t){a}).v;
    return sf_end(fp, r, esz);
}

// FPCompare: 0 equal, 1 less, 2 greater, 3 unordered. `signal`: any NaN raises IOC (FCMPE and the
// ordered comparisons), else only a signaling one.
enum { CMP_EQ, CMP_LT, CMP_GT, CMP_UN };
static unsigned f_compare(Fp *fp, uint64_t a, uint64_t b, unsigned esz, int signal) {
    a = f_flush(fp, a, esz);
    b = f_flush(fp, b, esz);
    if (f_isnan(a, esz) || f_isnan(b, esz)) {
        if (signal || f_issnan(a, esz) || f_issnan(b, esz)) fp->fpsr |= FPSR_IOC;
        return CMP_UN;
    }
    double x = f_to_double(a, esz), y = f_to_double(b, esz);
    return x == y ? CMP_EQ : x < y ? CMP_LT : CMP_GT;
}

// FPRoundInt.
static uint64_t f_roundint(Fp *fp, uint64_t a, unsigned esz, uint_fast8_t mode, int exact) {
    a = f_flush(fp, a, esz);
    if (f_isnan(a, esz)) return f_procnan(fp, a, esz);
    sf_begin(mode);
    uint64_t r;
    if (esz == 2) r = f32_to_f16(f32_roundToInt(f16_to_f32((float16_t){(uint16_t)a}), mode, exact)).v; // exact
    else if (esz == 4) r = f32_roundToInt((float32_t){(uint32_t)a}, mode, exact).v;
    else r = f64_roundToInt((float64_t){a}, mode, exact).v;
    sf_flags(fp, softfloat_exceptionFlags);
    return r;
}

// FPConvertNaN between sizes: the sign, and the top bits of the fraction, quiet.
static uint64_t f_convnan(Fp *fp, uint64_t v, unsigned from, unsigned to) {
    if (f_issnan(v, from)) fp->fpsr |= FPSR_IOC;
    if (fp->fpcr & FPCR_DN) return f_defnan(to);
    unsigned fb = from == 2 ? 10u : from == 4 ? 23u : 52u, tb = to == 2 ? 10u : to == 4 ? 23u : 52u;
    uint64_t frac = v & f_fracmask(from);
    frac = tb >= fb ? frac << (tb - fb) : frac >> (fb - tb);
    return ((v & f_sign(from)) ? f_sign(to) : 0) | f_expmask(to) | f_qbit(to) | frac;
}

// A single as half precision with FPCR.AHP, the alternative format (FPRound's): no infinities or
// NaNs, exponent 31 as normal as the others. Below 2^15 it is IEEE's; above, half of it rounded as
// IEEE's, with exponent + 1; past the largest (131008), the largest, and Invalid Operation alone.
static uint64_t f32_to_ahp(Fp *fp, uint32_t x) {
    if ((x & 0x7fffffffu) < 0x47000000u) {
        uint64_t r = f32_to_f16((float32_t){x}).v;
        sf_flags(fp, softfloat_exceptionFlags);
        return r;
    }
    uint16_t r = f32_to_f16((float32_t){x - 0x00800000u}).v; // x / 2: exact, x being 2^15 or more
    if (softfloat_exceptionFlags & softfloat_flag_overflow) {
        fp->fpsr |= FPSR_IOC;
        return (x >> 16 & 0x8000u) | 0x7fffu;
    }
    sf_flags(fp, softfloat_exceptionFlags);
    return (uint64_t)r + 0x0400u;
}

// A half of the alternative format as a single (exactly).
static uint32_t ahp_to_f32(uint16_t h) {
    if ((h & 0x7c00u) != 0x7c00u) return f16_to_f32((float16_t){h}).v;
    return (uint32_t)(h & 0x8000u) << 16 | (31u - 15u + 127u) << 23 | (uint32_t)(h & 0x3ffu) << 13;
}

// FPConvert between half, single and double, rounding with `mode`; half precision is of the
// alternative format with FPCR.AHP.
static uint64_t f_convert(Fp *fp, uint64_t v, unsigned from, unsigned to, uint_fast8_t mode) {
    int ahp = (fp->fpcr & FPCR_AHP) != 0;
    v = f_flush(fp, v, from);
    if (ahp && to == 2 && (f_isnan(v, from) || f_isinf(v, from))) {
        fp->fpsr |= FPSR_IOC;
        return ((v & f_sign(from)) ? 0x8000u : 0u) | (f_isnan(v, from) ? 0u : 0x7fffu); // a zero, the largest
    }
    if (f_isnan(v, from) && !(ahp && from == 2)) return f_convnan(fp, v, from, to);
    sf_begin(mode);
    uint64_t r;
    if (from == 2) {
        float32_t x = {ahp ? ahp_to_f32((uint16_t)v) : f16_to_f32((float16_t){(uint16_t)v}).v};
        r = to == 4 ? x.v : f32_to_f64(x).v;
    } else if (from == 4) {
        if (to == 2 && ahp) return f32_to_ahp(fp, (uint32_t)v);
        r = to == 8 ? f32_to_f64((float32_t){(uint32_t)v}).v : f32_to_f16((float32_t){(uint32_t)v}).v;
    } else if (to == 4) {
        r = f64_to_f32((float64_t){v}).v;
    } else { // double to half: to single rounded to odd, then to half (one rounding in effect)
        softfloat_roundingMode = softfloat_round_odd;
        float32_t x = f64_to_f32((float64_t){v});
        softfloat_roundingMode = mode;
        if (ahp) { // the second rounding raises what the first did (its inexactness is x's sticky bit)
            softfloat_exceptionFlags = 0;
            return f32_to_ahp(fp, x.v);
        }
        r = f32_to_f16(x).v;
    }
    if (to == 2) {
        sf_flags(fp, softfloat_exceptionFlags);
        return r;
    }
    return sf_end(fp, r, to);
}

// FPToFixed: a float to a `obits`-bit integer with `fbits` fraction bits.
static uint64_t f_to_int(Fp *fp, uint64_t v, unsigned esz, unsigned fbits, uint_fast8_t mode, int is_unsigned,
                         unsigned obits) {
    v = f_flush(fp, v, esz);
    if (f_isnan(v, esz)) {
        fp->fpsr |= FPSR_IOC;
        return 0;
    }
    double x = f_to_double(v, esz);
    if (fbits) x = ldexp(x, (int)fbits);
    float64_t xv;
    memcpy(&xv.v, &x, 8);
    sf_begin(mode);
    float64_t rv = f64_roundToInt(xv, mode, 0);
    double r;
    memcpy(&r, &rv.v, 8);
    int inexact = r != x;
    double lim = ldexp(1.0, (int)(is_unsigned ? obits : obits - 1u));
    uint64_t out;
    if (is_unsigned) {
        if (r < 0) {
            fp->fpsr |= FPSR_IOC;
            return 0;
        }
        if (r >= lim) {
            fp->fpsr |= FPSR_IOC;
            return emask(obits / 8u);
        }
        out = (uint64_t)r;
    } else {
        if (r >= lim || r < -lim) {
            fp->fpsr |= FPSR_IOC;
            return (uint64_t)(r < 0 ? smin_of(obits / 8u) : smax_of(obits / 8u)) & emask(obits / 8u);
        }
        out = (uint64_t)(int64_t)r & emask(obits / 8u);
    }
    if (inexact) fp->fpsr |= FPSR_IXC;
    return out;
}

// FixedToFP: a `ibits`-bit integer with `fbits` fraction bits to a float.
static uint64_t f_from_int(Fp *fp, uint64_t v, unsigned ibits, int is_unsigned, unsigned fbits, unsigned esz) {
    v &= emask(ibits / 8u);
    int neg = 0;
    uint64_t mag = v;
    if (!is_unsigned && (v >> (ibits - 1u)) & 1u) {
        neg = 1;
        mag = (~v + 1u) & emask(ibits / 8u);
        if (ibits < 64u) mag &= emask(ibits / 8u);
    }
    // mag is |value| in 64 bits (2^63 for INT64_MIN); keep a sticky bit while halving it into i64.
    unsigned scale = 0;
    if (mag >> 63) {
        mag = (mag >> 1) | (mag & 1u);
        scale = 1;
    }
    uint_fast8_t mode = sf_mode_of(fp->fpcr);
    // The magnitude is rounded as a positive number: a directed mode rounds it the other way.
    if (neg && mode == softfloat_round_max) mode = softfloat_round_min;
    else if (neg && mode == softfloat_round_min) mode = softfloat_round_max;
    if (esz == 2) { // in double, rounded to odd and scaled exactly; then the one rounding
        sf_begin(softfloat_round_odd);
        float64_t t = i64_to_f64((int64_t)mag);
        if (t.v) t.v += (uint64_t)(int64_t)((int)scale - (int)fbits) << 52;
        uint64_t half = half_round(t, mode);
        sf_flags(fp, softfloat_exceptionFlags);
        return neg ? half | f_sign(2) : half;
    }
    sf_begin(mode);
    uint64_t r = esz == 4 ? i64_to_f32((int64_t)mag).v : i64_to_f64((int64_t)mag).v;
    sf_flags(fp, softfloat_exceptionFlags);
    if (r) {
        int e = (int)scale - (int)fbits;
        unsigned eshift = esz == 4 ? 23u : 52u;
        r += (uint64_t)(int64_t)e << eshift; // exact: the value is at least 2^-64, far from subnormal
    }
    return neg ? r | f_sign(esz) : r;
}

// The estimates (FPRecipEstimate, FPRSqrtEstimate, UnsignedRecipEstimate, UnsignedRSqrtEstimate).
static unsigned recip_estimate(unsigned a) { // a in [256, 512)
    a = a * 2u + 1u;
    unsigned b = (1u << 19) / a;
    return (b + 1u) >> 1;
}
static unsigned rsqrt_estimate(unsigned a) { // a in [128, 512)
    if (a < 256u) a = a * 2u + 1u;
    else {
        a = (a >> 1) << 1;
        a = (a + 1u) * 2u;
    }
    unsigned b = 512u;
    while (a * (b + 1u) * (b + 1u) < (1u << 28)) b += 1u;
    return (b + 1u) / 2u;
}

static int round_to_inf(uint32_t fpcr, int neg) {
    switch ((fpcr >> 22) & 3u) {
    case 0: return 1;
    case 1: return !neg;
    case 2: return neg;
    default: return 0;
    }
}

static uint64_t f_recpe(Fp *fp, uint64_t v, unsigned esz) {
    v = f_flush(fp, v, esz);
    int neg = (v & f_sign(esz)) != 0;
    if (f_isnan(v, esz)) return f_procnan(fp, v, esz);
    if (f_isinf(v, esz)) return neg ? f_sign(esz) : 0;
    if (f_iszero(v, esz)) {
        fp->fpsr |= FPSR_DZC;
        return f_inf(esz, neg);
    }
    uint64_t mag = v & ~f_sign(esz);
    if ((esz == 2 && mag < (UINT64_C(1) << 8)) || (esz == 4 && mag < (UINT64_C(1) << 21)) || (esz == 8 && mag < (UINT64_C(1) << 50))) {
        fp->fpsr |= FPSR_OFC | FPSR_IXC;
        return round_to_inf(fp->fpcr, neg) ? f_inf(esz, neg) : f_maxnorm(esz, neg);
    }
    unsigned ebits = esz == 2 ? 5u : esz == 4 ? 8u : 11u, fbits = esz == 2 ? 10u : esz == 4 ? 23u : 52u;
    int exp = (int)((v >> fbits) & ((1u << ebits) - 1u));
    int exp_off = esz == 2 ? 29 : esz == 4 ? 253 : 2045;
    if (exp >= exp_off && (fp->fpcr & FPCR_FZ) && esz != 2) {
        fp->fpsr |= FPSR_UFC;
        return neg ? f_sign(esz) : 0;
    }
    uint64_t frac = (v & f_fracmask(esz)) << (52u - fbits);
    if (exp == 0) {
        if (((frac >> 51) & 1u) == 0) {
            exp = -1;
            frac <<= 2;
        } else {
            frac <<= 1;
        }
    }
    unsigned scaled = 256u | (unsigned)((frac >> 44) & 0xffu);
    unsigned est = recip_estimate(scaled);
    int rexp = exp_off - exp;
    uint64_t rfrac = (uint64_t)(est & 0xffu) << 44;
    if (rexp == 0) {
        rfrac = (rfrac >> 1) | (UINT64_C(1) << 51);
    } else if (rexp == -1) {
        rfrac = (rfrac >> 2) | (UINT64_C(1) << 50);
        rexp = 0;
    }
    return (neg ? f_sign(esz) : 0) | ((uint64_t)(unsigned)rexp << fbits) | (rfrac >> (52u - fbits));
}

static uint64_t f_rsqrte(Fp *fp, uint64_t v, unsigned esz) {
    v = f_flush(fp, v, esz);
    int neg = (v & f_sign(esz)) != 0;
    if (f_isnan(v, esz)) return f_procnan(fp, v, esz);
    if (f_iszero(v, esz)) {
        fp->fpsr |= FPSR_DZC;
        return f_inf(esz, neg);
    }
    if (neg) {
        fp->fpsr |= FPSR_IOC;
        return f_defnan(esz);
    }
    if (f_isinf(v, esz)) return 0;
    unsigned ebits = esz == 2 ? 5u : esz == 4 ? 8u : 11u, fbits = esz == 2 ? 10u : esz == 4 ? 23u : 52u;
    int exp = (int)((v >> fbits) & ((1u << ebits) - 1u));
    int exp_off = esz == 2 ? 44 : esz == 4 ? 380 : 3068;
    uint64_t frac = (v & f_fracmask(esz)) << (52u - fbits);
    if (exp == 0) {
        while (((frac >> 51) & 1u) == 0) {
            frac <<= 1;
            exp -= 1;
        }
        frac = (frac & ((UINT64_C(1) << 51) - 1u)) << 1;
    }
    unsigned scaled = (exp & 1) ? (128u | (unsigned)((frac >> 45) & 0x7fu)) : (256u | (unsigned)((frac >> 44) & 0xffu));
    unsigned est = rsqrt_estimate(scaled);
    int rexp = (exp_off - exp) / 2;
    return ((uint64_t)(unsigned)rexp << fbits) | ((uint64_t)(est & 0xffu) << (fbits - 8u));
}

static uint64_t f_recpx(Fp *fp, uint64_t v, unsigned esz) {
    if (f_isnan(v, esz)) return f_procnan(fp, v, esz);
    v = f_flush(fp, v, esz);
    unsigned fbits = esz == 2 ? 10u : esz == 4 ? 23u : 52u;
    uint64_t emax = f_expmask(esz) >> fbits;
    uint64_t exp = (v >> fbits) & emax;
    uint64_t s = v & f_sign(esz);
    if (exp == 0) return s | ((emax - 1u) << fbits);
    return s | ((~exp & emax) << fbits);
}

static uint32_t u_recpe(uint32_t a) {
    if (!(a & 0x80000000u)) return 0xffffffffu;
    return (uint32_t)recip_estimate((a >> 23) & 0x1ffu) << 23;
}
static uint32_t u_rsqrte(uint32_t a) {
    if (!(a & 0xc0000000u)) return 0xffffffffu;
    return (uint32_t)rsqrt_estimate((a >> 23) & 0x1ffu) << 23;
}

// VFPExpandImm: an 8-bit immediate as a half, single or double.
static uint64_t f_expand_imm(unsigned imm8, unsigned esz) {
    uint64_t sign = (imm8 >> 7) & 1u, b6 = (imm8 >> 6) & 1u, lo = (imm8 >> 4) & 3u, frac = imm8 & 0xfu;
    if (esz == 2) return (sign << 15) | ((b6 ^ 1u) << 14) | (b6 ? (UINT64_C(3) << 12) : 0) | (lo << 10) | (frac << 6);
    if (esz == 4)
        return (sign << 31) | ((b6 ^ 1u) << 30) | (b6 ? (UINT64_C(0x1f) << 25) : 0) | (lo << 23) | (frac << 19);
    return (sign << 63) | ((b6 ^ 1u) << 62) | (b6 ? (UINT64_C(0xff) << 54) : 0) | (lo << 52) | (frac << 48);
}

// ---- The guest's registers ----------------------------------------------------------------------

static uint64_t xreg(const State *s, unsigned r) { return r == 31 ? 0 : s->x[r]; }

// Writes a whole vector register from `v`: 8 bytes and zeros (q = 0) or 16.
static void put_vec(State *s, unsigned rd, const unsigned char *v, unsigned q) {
    memcpy(s->vreg[rd], v, q ? 16u : 8u);
    if (!q) memset(s->vreg[rd] + 8, 0, 8);
}
// Writes a scalar of `esz` bytes, zeroing the rest of the register.
static void put_scalar(State *s, unsigned rd, uint64_t v, unsigned esz) {
    memset(s->vreg[rd], 0, 16);
    memcpy(s->vreg[rd], &v, esz);
}
// The narrowing instructions' "2" forms write the upper half and keep the lower one.
static void put_narrow(State *s, unsigned rd, const unsigned char *half, unsigned q) {
    if (q) memcpy(s->vreg[rd] + 8, half, 8);
    else {
        memcpy(s->vreg[rd], half, 8);
        memset(s->vreg[rd] + 8, 0, 8);
    }
}

// ---- Cryptography -------------------------------------------------------------------------------

static const unsigned char aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9,
    0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f,
    0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07,
    0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3,
    0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58,
    0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3,
    0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec, 0x5f,
    0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
    0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac,
    0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a,
    0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70,
    0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42,
    0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const unsigned char aes_inv_sbox_table[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb, 0x7c, 0xe3, 0x39,
    0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb, 0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2,
    0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e, 0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76,
    0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25, 0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc,
    0x5d, 0x65, 0xb6, 0x92, 0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d,
    0x84, 0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06, 0xd0, 0x2c,
    0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b, 0x3a, 0x91, 0x11, 0x41, 0x4f,
    0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73, 0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85,
    0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e, 0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62,
    0x0e, 0xaa, 0x18, 0xbe, 0x1b, 0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd,
    0x5a, 0xf4, 0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f, 0x60,
    0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef, 0xa0, 0xe0, 0x3b, 0x4d,
    0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61, 0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6,
    0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static unsigned char aes_inv_sbox(unsigned char x) { return aes_inv_sbox_table[x]; }

static unsigned char gmul(unsigned char a, unsigned char b) {
    unsigned char r = 0;
    while (b) {
        if (b & 1u) r ^= a;
        a = (unsigned char)((a << 1) ^ ((a & 0x80u) ? 0x1bu : 0u));
        b >>= 1;
    }
    return r;
}

static int crypto_aes(State *s, uint32_t insn) {
    unsigned opcode = bits(insn, 12, 5), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    unsigned char st[16], out[16];
    if (opcode == 4 || opcode == 5) { // AESE, AESD
        for (unsigned i = 0; i < 16u; ++i) st[i] = s->vreg[rd][i] ^ s->vreg[rn][i];
        for (unsigned c = 0; c < 4u; ++c)
            for (unsigned r = 0; r < 4u; ++r) {
                unsigned from = opcode == 4 ? (c + r) % 4u : (c + 4u - r) % 4u;
                unsigned char x = st[r + 4u * from];
                out[r + 4u * c] = opcode == 4 ? aes_sbox[x] : aes_inv_sbox(x);
            }
    } else if (opcode == 6 || opcode == 7) { // AESMC, AESIMC
        memcpy(st, s->vreg[rn], 16);
        for (unsigned c = 0; c < 4u; ++c) {
            unsigned char *a = st + 4u * c, *o = out + 4u * c;
            for (unsigned r = 0; r < 4u; ++r) {
                if (opcode == 6)
                    o[r] = (unsigned char)(gmul(a[r], 2) ^ gmul(a[(r + 1u) % 4u], 3) ^ a[(r + 2u) % 4u] ^ a[(r + 3u) % 4u]);
                else
                    o[r] = (unsigned char)(gmul(a[r], 14) ^ gmul(a[(r + 1u) % 4u], 11) ^ gmul(a[(r + 2u) % 4u], 13) ^
                                           gmul(a[(r + 3u) % 4u], 9));
            }
        }
    } else {
        return 1;
    }
    memcpy(s->vreg[rd], out, 16);
    return 0;
}

static uint32_t rol32(uint32_t x, unsigned n) { return n ? (x << n) | (x >> (32u - n)) : x; }
static uint32_t ror32(uint32_t x, unsigned n) { return n ? (x >> n) | (x << (32u - n)) : x; }

static int crypto_sha3reg(State *s, uint32_t insn) {
    unsigned opcode = bits(insn, 12, 3), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    uint32_t d[4], n[4], m[4], r[4];
    memcpy(d, s->vreg[rd], 16);
    memcpy(n, s->vreg[rn], 16);
    memcpy(m, s->vreg[rm], 16);
    if (opcode <= 2) { // SHA1C, SHA1P, SHA1M
        uint32_t x[4], y = n[0];
        memcpy(x, d, 16);
        for (unsigned e = 0; e < 4u; ++e) {
            uint32_t t = opcode == 0 ? ((x[1] & x[2]) | (~x[1] & x[3]))
                         : opcode == 1 ? (x[1] ^ x[2] ^ x[3])
                                       : ((x[1] & x[2]) | (x[1] & x[3]) | (x[2] & x[3]));
            y = y + rol32(x[0], 5) + t + m[e];
            x[1] = rol32(x[1], 30);
            uint32_t top = x[3];
            x[3] = x[2];
            x[2] = x[1];
            x[1] = x[0];
            x[0] = y;
            y = top;
        }
        memcpy(r, x, 16);
    } else if (opcode == 3) { // SHA1SU0
        uint32_t t[4] = {d[2], d[3], n[0], n[1]};
        for (unsigned i = 0; i < 4u; ++i) r[i] = t[i] ^ d[i] ^ m[i];
    } else if (opcode == 4 || opcode == 5) { // SHA256H, SHA256H2
        uint32_t x[4], y[4];
        memcpy(x, opcode == 4 ? d : n, 16);
        memcpy(y, opcode == 4 ? n : d, 16);
        for (unsigned e = 0; e < 4u; ++e) {
            uint32_t chs = (y[0] & y[1]) | (~y[0] & y[2]);
            uint32_t maj = (x[0] & x[1]) | (x[0] & x[2]) | (x[1] & x[2]);
            uint32_t t = y[3] + (ror32(y[0], 6) ^ ror32(y[0], 11) ^ ror32(y[0], 25)) + chs + m[e];
            x[3] = t + x[3];
            y[3] = t + (ror32(x[0], 2) ^ ror32(x[0], 13) ^ ror32(x[0], 22)) + maj;
            // <Y, X> = ROL(Y : X, 32)
            uint32_t ytop = y[3], xtop = x[3];
            y[3] = y[2];
            y[2] = y[1];
            y[1] = y[0];
            y[0] = xtop;
            x[3] = x[2];
            x[2] = x[1];
            x[1] = x[0];
            x[0] = ytop;
        }
        memcpy(r, opcode == 4 ? x : y, 16);
    } else if (opcode == 6) { // SHA256SU1
        uint32_t t0[4] = {n[1], n[2], n[3], m[0]};
        for (unsigned e = 0; e < 2u; ++e) {
            uint32_t elt = m[2u + e];
            elt = ror32(elt, 17) ^ ror32(elt, 19) ^ (elt >> 10);
            r[e] = elt + d[e] + t0[e];
        }
        for (unsigned e = 2; e < 4u; ++e) {
            uint32_t elt = r[e - 2u];
            elt = ror32(elt, 17) ^ ror32(elt, 19) ^ (elt >> 10);
            r[e] = elt + d[e] + t0[e];
        }
    } else {
        return 1;
    }
    memcpy(s->vreg[rd], r, 16);
    return 0;
}

static int crypto_sha2reg(State *s, uint32_t insn) {
    unsigned opcode = bits(insn, 12, 5), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    uint32_t d[4], n[4], r[4] = {0, 0, 0, 0};
    memcpy(d, s->vreg[rd], 16);
    memcpy(n, s->vreg[rn], 16);
    if (opcode == 0) { // SHA1H
        r[0] = rol32(n[0], 30);
    } else if (opcode == 1) { // SHA1SU1
        uint32_t t[4] = {d[0] ^ n[1], d[1] ^ n[2], d[2] ^ n[3], d[3]};
        r[0] = rol32(t[0], 1);
        r[1] = rol32(t[1], 1);
        r[2] = rol32(t[2], 1);
        r[3] = rol32(t[3], 1) ^ rol32(t[0], 2);
    } else if (opcode == 2) { // SHA256SU0
        uint32_t t[4] = {d[1], d[2], d[3], n[0]};
        for (unsigned e = 0; e < 4u; ++e) r[e] = (ror32(t[e], 7) ^ ror32(t[e], 18) ^ (t[e] >> 3)) + d[e];
    } else {
        return 1;
    }
    memcpy(s->vreg[rd], r, 16);
    return 0;
}

// ---- Advanced SIMD: integer element operations ---------------------------------------------------

// The integer "three same" operations of one element pair (`d` the destination's element, for the
// accumulating ones). Returns 1 for an opcode that has no integer meaning here.
static int int_three_same(Fp *fp, unsigned opcode, unsigned u, unsigned esz, uint64_t a, uint64_t b, uint64_t d,
                          uint64_t *out) {
    uint64_t r;
    int64_t x = sx(a, esz), y = sx(b, esz);
    switch (opcode) {
    case 0x00: // SHADD, UHADD
        r = u ? (a >> 1) + (b >> 1) + (a & b & 1u) : (uint64_t)((x >> 1) + (y >> 1) + (x & y & 1));
        break;
    case 0x02: // SRHADD, URHADD
        r = u ? (a >> 1) + (b >> 1) + ((a | b) & 1u) : (uint64_t)((x >> 1) + (y >> 1) + ((x | y) & 1));
        break;
    case 0x04: // SHSUB, UHSUB
        r = u ? (uint64_t)(((int64_t)a - (int64_t)b) >> 1) : (uint64_t)((x - y) >> 1);
        break;
    case 0x01: r = u ? qadd_u(fp, a, b, esz) : qadd_s(fp, a, b, esz); break;
    case 0x05: r = u ? qsub_u(fp, a, b) : qsub_s(fp, a, b, esz); break;
    case 0x06: r = (u ? a > b : x > y) ? ~UINT64_C(0) : 0; break; // CMGT, CMHI
    case 0x07: r = (u ? a >= b : x >= y) ? ~UINT64_C(0) : 0; break; // CMGE, CMHS
    case 0x08: r = shl_reg(fp, a, b, esz, u, 0, 0); break; // SSHL, USHL
    case 0x09: r = shl_reg(fp, a, b, esz, u, 0, 1); break; // SQSHL, UQSHL
    case 0x0a: r = shl_reg(fp, a, b, esz, u, 1, 0); break; // SRSHL, URSHL
    case 0x0b: r = shl_reg(fp, a, b, esz, u, 1, 1); break; // SQRSHL, UQRSHL
    case 0x0c: case 0x14: r = u ? (a > b ? a : b) : (uint64_t)(x > y ? x : y); break; // MAX, MAXP
    case 0x0d: case 0x15: r = u ? (a < b ? a : b) : (uint64_t)(x < y ? x : y); break; // MIN, MINP
    case 0x0e: r = u ? (a > b ? a - b : b - a) : (uint64_t)(x > y ? x - y : y - x); break; // ABD
    case 0x0f: r = d + (u ? (a > b ? a - b : b - a) : (uint64_t)(x > y ? x - y : y - x)); break; // ABA
    case 0x10: r = u ? a - b : a + b; break; // ADD, SUB
    case 0x11: r = u ? (a == b ? ~UINT64_C(0) : 0) : ((a & b) ? ~UINT64_C(0) : 0); break; // CMEQ, CMTST
    case 0x12: r = u ? d - a * b : d + a * b; break; // MLA, MLS
    case 0x13: r = u ? pmul8(a, b) : a * b; break; // MUL, PMUL
    case 0x17: r = a + b; break; // ADDP
    case 0x16: { // SQDMULH, SQRDMULH
        unsigned eb = 8u * esz;
        if (x == smin_of(esz) && y == smin_of(esz)) {
            fp->fpsr |= FPSR_QC;
            r = (uint64_t)smax_of(esz);
        } else {
            int64_t p = 2 * x * y + (u ? (INT64_C(1) << (eb - 1u)) : 0);
            r = (uint64_t)(p >> eb);
        }
        break;
    }
    default: return 1;
    }
    *out = r & emask(esz);
    return 0;
}

// SQDMULL of two elements of `esz` (2 or 4) bytes: a 2*esz result, saturated.
static uint64_t sqdmull(Fp *fp, uint64_t a, uint64_t b, unsigned esz) {
    int64_t x = sx(a, esz), y = sx(b, esz);
    if (x == smin_of(esz) && y == smin_of(esz)) {
        fp->fpsr |= FPSR_QC;
        return (uint64_t)smax_of(2u * esz) & emask(2u * esz);
    }
    return (uint64_t)(2 * x * y) & emask(2u * esz);
}

// The FP "three same" operations, element by element. `key` is U:a:opcode.
enum {
    K_FMAXNM = 0x18, K_FMLA = 0x19, K_FADD = 0x1a, K_FMULX = 0x1b, K_FCMEQ = 0x1c, K_FMAX = 0x1e, K_FRECPS = 0x1f,
    K_FMINNM = 0x38, K_FMLS = 0x39, K_FSUB = 0x3a, K_FMIN = 0x3e, K_FRSQRTS = 0x3f,
    K_FMAXNMP = 0x58, K_FADDP = 0x5a, K_FMUL = 0x5b, K_FCMGE = 0x5c, K_FACGE = 0x5d, K_FMAXP = 0x5e, K_FDIV = 0x5f,
    K_FMINNMP = 0x78, K_FABD = 0x7a, K_FCMGT = 0x7c, K_FACGT = 0x7d, K_FMINP = 0x7e,
};
static int fp_three_same_valid(unsigned key, int scalar) {
    switch (key) {
    case K_FMULX: case K_FCMEQ: case K_FRECPS: case K_FRSQRTS: case K_FCMGE: case K_FACGE: case K_FABD:
    case K_FCMGT: case K_FACGT:
        return 1;
    case K_FMAXNM: case K_FMLA: case K_FADD: case K_FMAX: case K_FMINNM: case K_FMLS: case K_FSUB: case K_FMIN:
    case K_FMAXNMP: case K_FADDP: case K_FMUL: case K_FMAXP: case K_FDIV: case K_FMINNMP: case K_FMINP:
        return !scalar;
    default: return 0;
    }
}
static uint64_t fp_three_same(Fp *fp, unsigned key, uint64_t a, uint64_t b, uint64_t d, unsigned esz) {
    uint64_t ones = emask(esz);
    switch (key) {
    case K_FMAXNM: case K_FMAXNMP: return f_op2(fp, F_MAXNM, a, b, esz);
    case K_FMINNM: case K_FMINNMP: return f_op2(fp, F_MINNM, a, b, esz);
    case K_FMLA: return f_muladd(fp, d, a, b, esz);
    case K_FMLS: return f_muladd(fp, d, a ^ f_sign(esz), b, esz);
    case K_FADD: case K_FADDP: return f_op2(fp, F_ADD, a, b, esz);
    case K_FSUB: return f_op2(fp, F_SUB, a, b, esz);
    case K_FABD: return f_op2(fp, F_ABD, a, b, esz);
    case K_FMULX: return f_op2(fp, F_MULX, a, b, esz);
    case K_FMUL: return f_op2(fp, F_MUL, a, b, esz);
    case K_FDIV: return f_op2(fp, F_DIV, a, b, esz);
    case K_FMAX: case K_FMAXP: return f_op2(fp, F_MAX, a, b, esz);
    case K_FMIN: case K_FMINP: return f_op2(fp, F_MIN, a, b, esz);
    case K_FRECPS: return f_op2(fp, F_RECPS, a, b, esz);
    case K_FRSQRTS: return f_op2(fp, F_RSQRTS, a, b, esz);
    case K_FCMEQ: return f_compare(fp, a, b, esz, 0) == CMP_EQ ? ones : 0;
    case K_FCMGE: {
        unsigned c = f_compare(fp, a, b, esz, 1);
        return c == CMP_EQ || c == CMP_GT ? ones : 0;
    }
    case K_FCMGT: return f_compare(fp, a, b, esz, 1) == CMP_GT ? ones : 0;
    case K_FACGE: {
        unsigned c = f_compare(fp, a & ~f_sign(esz), b & ~f_sign(esz), esz, 1);
        return c == CMP_EQ || c == CMP_GT ? ones : 0;
    }
    case K_FACGT: return f_compare(fp, a & ~f_sign(esz), b & ~f_sign(esz), esz, 1) == CMP_GT ? ones : 0;
    default: return 0;
    }
}

// The floating-point three same: `key` as fp_three_same has it.
static int simd_three_same_fp(State *s, Fp *fp, uint32_t insn, int scalar, unsigned key, unsigned esz) {
    unsigned q = bits(insn, 30, 1), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    const unsigned char *n = s->vreg[rn], *m = s->vreg[rm], *dv = s->vreg[rd];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    unsigned bytes = scalar ? 0u : q ? 16u : 8u;
    if (!fp_three_same_valid(key, scalar) || (!scalar && esz == 8u && !q)) return 1;
    unsigned lanes = scalar ? 1u : bytes / esz;
    int pairwise = key == K_FMAXNMP || key == K_FADDP || key == K_FMAXP || key == K_FMINNMP || key == K_FMINP;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t a, b;
        if (pairwise) {
            unsigned j = 2u * i;
            const unsigned char *src = j < lanes ? n : m;
            a = lane(src, j % lanes, esz);
            b = lane(src, j % lanes + 1u, esz);
        } else {
            a = lane(n, i, esz);
            b = lane(m, i, esz);
        }
        set_lane(out, i, esz, fp_three_same(fp, key, a, b, lane(dv, i, esz), esz));
    }
    if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
    else put_vec(s, rd, out, q);
    return 0;
}

// AdvSIMD three same, vector (scalar = 0) or scalar.
static int simd_three_same(State *s, Fp *fp, uint32_t insn, int scalar) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), size = bits(insn, 22, 2), opcode = bits(insn, 11, 5);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    const unsigned char *n = s->vreg[rn], *m = s->vreg[rm], *dv = s->vreg[rd];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    unsigned bytes = scalar ? 0u : q ? 16u : 8u;
    if (opcode >= 0x18) {
        return simd_three_same_fp(s, fp, insn, scalar, (u << 6) | ((size >> 1) << 5) | opcode, (size & 1u) ? 8u : 4u);
    }
    if (opcode == 0x03) { // AND, BIC, ORR, ORN, EOR, BSL, BIT, BIF
        if (scalar) return 1;
        for (unsigned i = 0; i < bytes / 8u; ++i) {
            uint64_t a = lane(n, i, 8), b = lane(m, i, 8), d = lane(dv, i, 8), r;
            switch ((u << 2) | size) {
            case 0: r = a & b; break;
            case 1: r = a & ~b; break;
            case 2: r = a | b; break;
            case 3: r = a | ~b; break;
            case 4: r = a ^ b; break;
            case 5: r = (d & a) | (~d & b); break;
            case 6: r = (d & ~b) | (a & b); break;
            default: r = (d & b) | (a & ~b); break;
            }
            set_lane(out, i, 8, r);
        }
        put_vec(s, rd, out, q);
        return 0;
    }
    unsigned esz = 1u << size;
    if (scalar) {
        switch (opcode) {
        case 0x01: case 0x05: case 0x09: case 0x0b: break;
        case 0x06: case 0x07: case 0x08: case 0x0a: case 0x10: case 0x11:
            if (size != 3) return 1;
            break;
        case 0x16:
            if (size != 1 && size != 2) return 1;
            break;
        default: return 1;
        }
    } else {
        if (size == 3 && !q) return 1;
        switch (opcode) {
        case 0x00: case 0x02: case 0x04: case 0x0c: case 0x0d: case 0x0e: case 0x0f: case 0x12: case 0x14:
        case 0x15:
            if (size == 3) return 1;
            break;
        case 0x13:
            if (size == 3 || (u && size != 0)) return 1;
            break;
        case 0x16:
            if (size != 1 && size != 2) return 1;
            break;
        case 0x17:
            if (u) return 1;
            break;
        default: break;
        }
    }
    unsigned lanes = scalar ? 1u : bytes / esz;
    int pairwise = opcode == 0x14 || opcode == 0x15 || opcode == 0x17;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t a, b, r;
        if (pairwise) {
            unsigned j = 2u * i;
            const unsigned char *src = j < lanes ? n : m;
            a = lane(src, j % lanes, esz);
            b = lane(src, j % lanes + 1u, esz);
        } else {
            a = lane(n, i, esz);
            b = lane(m, i, esz);
        }
        if (int_three_same(fp, opcode, u, esz, a, b, lane(dv, i, esz), &r)) return 1;
        set_lane(out, i, esz, r);
    }
    if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
    else put_vec(s, rd, out, q);
    return 0;
}

// AdvSIMD three different, vector (scalar = 0) or scalar (SQDMLAL, SQDMLSL, SQDMULL).
static int simd_three_diff(State *s, Fp *fp, uint32_t insn, int scalar) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), size = bits(insn, 22, 2), opcode = bits(insn, 12, 4);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    const unsigned char *n = s->vreg[rn], *m = s->vreg[rm], *dv = s->vreg[rd];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    if (scalar) {
        if ((opcode != 9 && opcode != 11 && opcode != 13) || u || (size != 1 && size != 2)) return 1;
        unsigned esz = 1u << size;
        uint64_t p = sqdmull(fp, lane(n, 0, esz), lane(m, 0, esz), esz), d = lane(dv, 0, 2u * esz);
        uint64_t r = opcode == 13 ? p : opcode == 9 ? qadd_s(fp, d, p, 2u * esz) : qsub_s(fp, d, p, 2u * esz);
        put_scalar(s, rd, r, 2u * esz);
        return 0;
    }
    if (opcode == 15) return 1;
    if (opcode == 14) { // PMULL, PMULL2
        if (u || (size != 0 && size != 3)) return 1;
        unsigned hi = q ? 8u : 0u;
        if (size == 0) {
            for (unsigned i = 0; i < 8u; ++i) set_lane(out, i, 2, pmul8(n[hi + i], m[hi + i]));
        } else {
            uint64_t a = lane(n + hi, 0, 8), b = lane(m + hi, 0, 8), lo = 0, h = 0;
            for (unsigned i = 0; i < 64u; ++i)
                if ((b >> i) & 1u) {
                    lo ^= a << i;
                    if (i) h ^= a >> (64u - i);
                }
            set_lane(out, 0, 8, lo);
            set_lane(out, 1, 8, h);
        }
        memcpy(s->vreg[rd], out, 16);
        return 0;
    }
    if (size == 3) return 1;
    if ((opcode == 9 || opcode == 11 || opcode == 13) && (u || size == 0)) return 1;
    unsigned esz = 1u << size, wsz = 2u * esz, hi = q ? 8u : 0u, lanes = 8u / esz;
    if (opcode == 4 || opcode == 6) { // ADDHN, RADDHN, SUBHN, RSUBHN
        unsigned char half[8];
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t a = lane(n, i, wsz), b = lane(m, i, wsz);
            uint64_t r = (opcode == 4 ? a + b : a - b) + (u ? UINT64_C(1) << (8u * esz - 1u) : 0);
            r &= emask(wsz);
            set_lane(half, i, esz, r >> (8u * esz));
        }
        put_narrow(s, rd, half, q);
        return 0;
    }
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t a = (opcode == 1 || opcode == 3) ? lane(n, i, wsz) : lane(n + hi, i, esz);
        uint64_t b = lane(m + hi, i, esz), d = lane(dv, i, wsz), r;
        int64_t sa = (opcode == 1 || opcode == 3) ? sx(a, wsz) : sx(a, esz), sb = sx(b, esz);
        uint64_t wa = u ? a : (uint64_t)sa, wb = u ? b : (uint64_t)sb;
        uint64_t diff = u ? (a > b ? a - b : b - a) : (uint64_t)(sa > sb ? sa - sb : sb - sa);
        switch (opcode) {
        case 0: case 1: r = wa + wb; break;
        case 2: case 3: r = wa - wb; break;
        case 5: r = d + diff; break;
        case 7: r = diff; break;
        case 8: r = d + wa * wb; break;
        case 10: r = d - wa * wb; break;
        case 12: r = wa * wb; break;
        case 9: r = qadd_s(fp, d, sqdmull(fp, a, b, esz), wsz); break;
        case 11: r = qsub_s(fp, d, sqdmull(fp, a, b, esz), wsz); break;
        default: r = sqdmull(fp, a, b, esz); break; // 13
        }
        set_lane(out, i, wsz, r & emask(wsz));
    }
    memcpy(s->vreg[rd], out, 16);
    return 0;
}

// The FP two-register-misc operations by U:a:opcode (a = size<1>).
enum {
    M_FCVTN = 0x16, M_FCVTL = 0x17, M_FRINTN = 0x18, M_FRINTM = 0x19, M_FCVTNS = 0x1a, M_FCVTMS = 0x1b,
    M_FCVTAS = 0x1c, M_SCVTF = 0x1d,
    M_FCMGT0 = 0x2c, M_FCMEQ0 = 0x2d, M_FCMLT0 = 0x2e, M_FABS = 0x2f, M_FRINTP = 0x38, M_FRINTZ = 0x39,
    M_FCVTPS = 0x3a, M_FCVTZS = 0x3b, M_URECPE = 0x3c, M_FRECPE = 0x3d, M_FRECPX = 0x3f,
    M_FCVTXN = 0x56, M_FRINTA = 0x58, M_FRINTX = 0x59, M_FCVTNU = 0x5a, M_FCVTMU = 0x5b, M_FCVTAU = 0x5c,
    M_UCVTF = 0x5d,
    M_FCMGE0 = 0x6c, M_FCMLE0 = 0x6d, M_FNEG = 0x6f, M_FRINTI = 0x79, M_FCVTPU = 0x7a, M_FCVTZU = 0x7b,
    M_URSQRTE = 0x7c, M_FRSQRTE = 0x7d, M_FSQRT = 0x7f,
};

static uint64_t fp_misc_lane(Fp *fp, unsigned key, uint64_t v, unsigned esz) {
    uint_fast8_t mode = sf_mode_of(fp->fpcr);
    uint64_t ones = emask(esz);
    unsigned c;
    switch (key) {
    case M_FRINTN: return f_roundint(fp, v, esz, softfloat_round_near_even, 0);
    case M_FRINTM: return f_roundint(fp, v, esz, softfloat_round_min, 0);
    case M_FRINTP: return f_roundint(fp, v, esz, softfloat_round_max, 0);
    case M_FRINTZ: return f_roundint(fp, v, esz, softfloat_round_minMag, 0);
    case M_FRINTA: return f_roundint(fp, v, esz, softfloat_round_near_maxMag, 0);
    case M_FRINTX: return f_roundint(fp, v, esz, mode, 1);
    case M_FRINTI: return f_roundint(fp, v, esz, mode, 0);
    case M_FCVTNS: return f_to_int(fp, v, esz, 0, softfloat_round_near_even, 0, 8u * esz);
    case M_FCVTNU: return f_to_int(fp, v, esz, 0, softfloat_round_near_even, 1, 8u * esz);
    case M_FCVTMS: return f_to_int(fp, v, esz, 0, softfloat_round_min, 0, 8u * esz);
    case M_FCVTMU: return f_to_int(fp, v, esz, 0, softfloat_round_min, 1, 8u * esz);
    case M_FCVTAS: return f_to_int(fp, v, esz, 0, softfloat_round_near_maxMag, 0, 8u * esz);
    case M_FCVTAU: return f_to_int(fp, v, esz, 0, softfloat_round_near_maxMag, 1, 8u * esz);
    case M_FCVTPS: return f_to_int(fp, v, esz, 0, softfloat_round_max, 0, 8u * esz);
    case M_FCVTPU: return f_to_int(fp, v, esz, 0, softfloat_round_max, 1, 8u * esz);
    case M_FCVTZS: return f_to_int(fp, v, esz, 0, softfloat_round_minMag, 0, 8u * esz);
    case M_FCVTZU: return f_to_int(fp, v, esz, 0, softfloat_round_minMag, 1, 8u * esz);
    case M_SCVTF: return f_from_int(fp, v, 8u * esz, 0, 0, esz);
    case M_UCVTF: return f_from_int(fp, v, 8u * esz, 1, 0, esz);
    case M_FCMGT0: return f_compare(fp, v, 0, esz, 1) == CMP_GT ? ones : 0;
    case M_FCMGE0: c = f_compare(fp, v, 0, esz, 1); return c == CMP_GT || c == CMP_EQ ? ones : 0;
    case M_FCMEQ0: return f_compare(fp, v, 0, esz, 0) == CMP_EQ ? ones : 0;
    case M_FCMLE0: c = f_compare(fp, v, 0, esz, 1); return c == CMP_LT || c == CMP_EQ ? ones : 0;
    case M_FCMLT0: return f_compare(fp, v, 0, esz, 1) == CMP_LT ? ones : 0;
    case M_FABS: return v & ~f_sign(esz);
    case M_FNEG: return v ^ f_sign(esz);
    case M_FSQRT: return f_sqrt(fp, v, esz);
    case M_FRECPE: return f_recpe(fp, v, esz);
    case M_FRSQRTE: return f_rsqrte(fp, v, esz);
    case M_FRECPX: return f_recpx(fp, v, esz);
    case M_URECPE: return u_recpe((uint32_t)v);
    case M_URSQRTE: return u_rsqrte((uint32_t)v);
    default: return 0;
    }
}

// The floating-point two-register misc that work lane by lane: `key` as fp_misc_lane has it.
static int simd_two_misc_fp(State *s, Fp *fp, uint32_t insn, int scalar, unsigned key, unsigned esz) {
    unsigned q = bits(insn, 30, 1), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    const unsigned char *n = s->vreg[rn];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    unsigned bytes = q ? 16u : 8u;
    switch (key) {
    case M_FRINTN: case M_FRINTM: case M_FRINTP: case M_FRINTZ: case M_FRINTA: case M_FRINTX: case M_FRINTI:
    case M_FCVTNS: case M_FCVTMS: case M_FCVTAS: case M_SCVTF: case M_FCVTPS: case M_FCVTZS: case M_FCVTNU:
    case M_FCVTMU: case M_FCVTAU: case M_UCVTF: case M_FCVTPU: case M_FCVTZU: case M_FCMGT0: case M_FCMEQ0:
    case M_FCMLT0: case M_FCMGE0: case M_FCMLE0: case M_FABS: case M_FNEG: case M_FSQRT: case M_FRECPE:
    case M_FRSQRTE: case M_FRECPX: case M_URECPE: case M_URSQRTE:
        break;
    default: return 1;
    }
    if (scalar && (key >= M_FRINTN && key <= M_FRINTM)) return 1;
    if (scalar && (key == M_FRINTP || key == M_FRINTZ || key == M_FRINTA || key == M_FRINTX ||
                   key == M_FRINTI || key == M_FABS || key == M_FNEG || key == M_FSQRT || key == M_URECPE ||
                   key == M_URSQRTE))
        return 1;
    if (!scalar && key == M_FRECPX) return 1;
    if ((key == M_URECPE || key == M_URSQRTE) && esz != 4u) return 1;
    if (!scalar && esz == 8u && !q) return 1;
    unsigned lanes = scalar ? 1u : bytes / esz;
    for (unsigned i = 0; i < lanes; ++i) set_lane(out, i, esz, fp_misc_lane(fp, key, lane(n, i, esz), esz));
    if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
    else put_vec(s, rd, out, q);
    return 0;
}

// AdvSIMD two-register misc, vector or scalar.
static int simd_two_misc(State *s, Fp *fp, uint32_t insn, int scalar) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), size = bits(insn, 22, 2), opcode = bits(insn, 12, 5);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    const unsigned char *n = s->vreg[rn], *dv = s->vreg[rd];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    unsigned bytes = q ? 16u : 8u;
    unsigned key = (u << 6) | ((size >> 1) << 5) | opcode;
    // FP: opcode 0x0c..0x0f with a = 1, and 0x16..0x1f.
    if ((opcode >= 0x0c && opcode <= 0x0f && (size >> 1)) || opcode >= 0x16) {
        unsigned sz = size & 1u, esz = sz ? 8u : 4u;
        switch (key) {
        case M_FCVTN: case M_FCVTXN: case M_FCVTL: {
            if (key == M_FCVTXN && !sz) return 1;
            if (scalar && key != M_FCVTXN) return 1;
            unsigned wide = sz ? 8u : 4u, nar = sz ? 4u : 2u;
            if (key == M_FCVTL) {
                unsigned lanes = 8u / nar, hi = q ? 8u : 0u;
                for (unsigned i = 0; i < lanes; ++i)
                    set_lane(out, i, wide, f_convert(fp, lane(n + hi, i, nar), nar, wide, sf_mode_of(fp->fpcr)));
                memcpy(s->vreg[rd], out, 16);
                return 0;
            }
            unsigned lanes = scalar ? 1u : 16u / wide;
            unsigned char half[8];
            memset(half, 0, sizeof half);
            for (unsigned i = 0; i < lanes; ++i) {
                uint64_t v = lane(n, i, wide), r;
                if (key == M_FCVTXN) {
                    r = f_convert(fp, v, 8, 4, softfloat_round_odd);
                } else {
                    r = f_convert(fp, v, wide, nar, sf_mode_of(fp->fpcr));
                }
                set_lane(half, i, nar, r);
            }
            if (scalar) put_scalar(s, rd, lane(half, 0, 4), 4);
            else put_narrow(s, rd, half, q);
            return 0;
        }
        default: return simd_two_misc_fp(s, fp, insn, scalar, key, esz);
        }
    }
    unsigned esz = 1u << size;
    if (scalar) {
        switch (opcode) {
        case 0x03: case 0x07: case 0x14: break;
        case 0x12:
            if (!u) return 1;
            break;
        case 0x08: case 0x09: case 0x0b:
            if (size != 3) return 1;
            break;
        case 0x0a:
            if (size != 3 || u) return 1;
            break;
        default: return 1;
        }
    }
    if (opcode == 0x12 || opcode == 0x14) { // XTN, SQXTUN, SQXTN, UQXTN
        if (size == 3) return 1;
        unsigned wsz = 2u * esz, lanes = scalar ? 1u : 8u / esz;
        unsigned char half[8];
        memset(half, 0, sizeof half);
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t v = lane(n, i, wsz), r;
            if (opcode == 0x12) r = u ? sat_su(fp, sx(v, wsz), esz) : v & emask(esz);
            else r = u ? sat_u(fp, v, esz) : sat_s(fp, sx(v, wsz), esz);
            set_lane(half, i, esz, r);
        }
        if (scalar) put_scalar(s, rd, lane(half, 0, esz), esz);
        else put_narrow(s, rd, half, q);
        return 0;
    }
    if (opcode == 0x13) { // SHLL, SHLL2
        if (!u || size == 3) return 1;
        unsigned hi = q ? 8u : 0u, lanes = 8u / esz;
        for (unsigned i = 0; i < lanes; ++i) set_lane(out, i, 2u * esz, lane(n + hi, i, esz) << (8u * esz));
        memcpy(s->vreg[rd], out, 16);
        return 0;
    }
    if (opcode == 0x02 || opcode == 0x06) { // SADDLP, UADDLP, SADALP, UADALP
        if (size == 3) return 1;
        unsigned wsz = 2u * esz, lanes = bytes / wsz;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t a = lane(n, 2u * i, esz), b = lane(n, 2u * i + 1u, esz);
            uint64_t r = u ? a + b : (uint64_t)(sx(a, esz) + sx(b, esz));
            if (opcode == 0x06) r += lane(dv, i, wsz);
            set_lane(out, i, wsz, r & emask(wsz));
        }
        put_vec(s, rd, out, q);
        return 0;
    }
    if (!scalar && size == 3 && !q) return 1;
    switch (opcode) {
    case 0x00:
        if (size + u >= 3u) return 1; // REV64 (8, 16, 32), REV32 (8, 16)
        break;
    case 0x01:
        if (u || size != 0) return 1; // REV16
        break;
    case 0x04:
        if (size == 3) return 1;
        break;
    case 0x05:
        if ((!u && size != 0) || (u && size > 1)) return 1; // CNT, NOT, RBIT
        break;
    case 0x03: case 0x07: case 0x08: case 0x09: case 0x0b: break;
    case 0x0a:
        if (u) return 1;
        break;
    default: return 1;
    }
    if (opcode == 0x00 || opcode == 0x01) {
        unsigned csize = opcode == 1 ? 2u : u ? 4u : 8u;
        for (unsigned off = 0; off < bytes; off += csize)
            for (unsigned j = 0; j < csize; j += esz) memcpy(out + off + j, n + off + (csize - esz - j), esz);
        put_vec(s, rd, out, q);
        return 0;
    }
    if (opcode == 0x05) {
        for (unsigned i = 0; i < bytes; ++i) {
            unsigned x = n[i], r;
            if (!u) r = (unsigned)__builtin_popcount(x);
            else if (size == 0) r = ~x & 0xffu;
            else {
                r = 0;
                for (unsigned k = 0; k < 8u; ++k) r |= ((x >> k) & 1u) << (7u - k);
            }
            out[i] = (unsigned char)r;
        }
        put_vec(s, rd, out, q);
        return 0;
    }
    unsigned lanes = scalar ? 1u : bytes / esz;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t v = lane(n, i, esz), r;
        int64_t x = sx(v, esz);
        switch (opcode) {
        case 0x03: r = u ? usqadd(fp, lane(dv, i, esz), v, esz) : suqadd(fp, lane(dv, i, esz), v, esz); break;
        case 0x04:
            if (u) r = clz_e(v, esz);
            else r = clz_e((uint64_t)(x ^ (x >> 63)), esz) - 1u; // CLS
            break;
        case 0x07: // SQABS, SQNEG
            if (x == smin_of(esz)) {
                fp->fpsr |= FPSR_QC;
                r = (uint64_t)smax_of(esz);
            } else {
                r = (uint64_t)(u ? -x : (x < 0 ? -x : x));
            }
            break;
        case 0x08: r = (u ? x >= 0 : x > 0) ? ~UINT64_C(0) : 0; break;
        case 0x09: r = (u ? x <= 0 : x == 0) ? ~UINT64_C(0) : 0; break;
        case 0x0a: r = x < 0 ? ~UINT64_C(0) : 0; break;
        default: r = (uint64_t)(u ? -x : (x < 0 ? -x : x)); break; // ABS, NEG
        }
        set_lane(out, i, esz, r & emask(esz));
    }
    if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
    else put_vec(s, rd, out, q);
    return 0;
}

// FP reduction as Reduce() does it: halves combined pairwise, recursively.
static uint64_t fp_reduce(Fp *fp, unsigned op, const unsigned char *v, unsigned first, unsigned count, unsigned esz) {
    if (count == 1u) return lane(v, first, esz);
    unsigned half = count / 2u;
    uint64_t lo = fp_reduce(fp, op, v, first, half, esz), hi = fp_reduce(fp, op, v, first + half, half, esz);
    return f_op2(fp, op, lo, hi, esz);
}

// AdvSIMD across lanes.
static int simd_across(State *s, Fp *fp, uint32_t insn) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), size = bits(insn, 22, 2), opcode = bits(insn, 12, 5);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    const unsigned char *n = s->vreg[rn];
    unsigned bytes = q ? 16u : 8u;
    if (opcode == 0x0c || opcode == 0x0f) { // FMAXNMV, FMINNMV, FMAXV, FMINV (4S; 4H, 8H)
        if ((size & 1u) || (u ? !q : !(fp->features & AARCH64_FEATURE_FP16))) return 1;
        unsigned op = opcode == 0x0c ? ((size >> 1) ? F_MINNM : F_MAXNM) : ((size >> 1) ? F_MIN : F_MAX);
        unsigned esz = u ? 4u : 2u;
        put_scalar(s, rd, fp_reduce(fp, op, n, 0, bytes / esz, esz), esz);
        return 0;
    }
    if (size == 3 || (size == 2 && !q)) return 1;
    unsigned esz = 1u << size, lanes = bytes / esz;
    uint64_t acc = lane(n, 0, esz);
    int64_t sacc = sx(acc, esz);
    switch (opcode) {
    case 0x03: // SADDLV, UADDLV
        for (unsigned i = 1; i < lanes; ++i) {
            acc += lane(n, i, esz);
            sacc += sx(lane(n, i, esz), esz);
        }
        put_scalar(s, rd, (u ? acc : (uint64_t)sacc) & emask(2u * esz), 2u * esz);
        return 0;
    case 0x0a: case 0x1a: // SMAXV, UMAXV, SMINV, UMINV
        for (unsigned i = 1; i < lanes; ++i) {
            uint64_t a = lane(n, i, esz);
            int64_t x = sx(a, esz);
            if (opcode == 0x0a) {
                if (u ? a > acc : x > sacc) acc = a, sacc = x;
            } else {
                if (u ? a < acc : x < sacc) acc = a, sacc = x;
            }
        }
        put_scalar(s, rd, acc, esz);
        return 0;
    case 0x1b: // ADDV
        if (u) return 1;
        for (unsigned i = 1; i < lanes; ++i) acc += lane(n, i, esz);
        put_scalar(s, rd, acc & emask(esz), esz);
        return 0;
    default: return 1;
    }
}

// AdvSIMD scalar pairwise: ADDP, FADDP, FMAXNMP, FMINNMP, FMAXP, FMINP.
static int simd_scalar_pairwise(State *s, Fp *fp, uint32_t insn) {
    unsigned u = bits(insn, 29, 1), size = bits(insn, 22, 2), opcode = bits(insn, 12, 5);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    const unsigned char *n = s->vreg[rn];
    int half = !u && opcode != 0x1b; // of FEAT_FP16: ADDP alone has U 0 otherwise
    if (half && ((size & 1u) || !(fp->features & AARCH64_FEATURE_FP16))) return 1;
    if (!u && !half) {
        if (size != 3) return 1;
        put_scalar(s, rd, lane(n, 0, 8) + lane(n, 1, 8), 8);
        return 0;
    }
    unsigned esz = half ? 2u : (size & 1u) ? 8u : 4u, a = size >> 1, op;
    if (opcode == 0x0c) op = a ? F_MINNM : F_MAXNM;
    else if (opcode == 0x0d && !a) op = F_ADD;
    else if (opcode == 0x0f) op = a ? F_MIN : F_MAX;
    else return 1;
    put_scalar(s, rd, f_op2(fp, op, lane(n, 0, esz), lane(n, 1, esz), esz), esz);
    return 0;
}

// AdvSIMD shift by immediate, vector or scalar.
static int simd_shift_imm(State *s, Fp *fp, uint32_t insn, int scalar) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), immh = bits(insn, 19, 4), immb = bits(insn, 16, 3);
    unsigned opcode = bits(insn, 11, 5), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    const unsigned char *n = s->vreg[rn], *dv = s->vreg[rd];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    if (!immh) return 1;
    unsigned hsb = immh & 8u ? 3u : immh & 4u ? 2u : immh & 2u ? 1u : 0u;
    unsigned esz = 1u << hsb, ebits = 8u * esz, imm = (immh << 3) | immb;
    unsigned bytes = q ? 16u : 8u;
    unsigned rshift = 2u * ebits - imm, lshift = imm - ebits;
    if (opcode == 0x14) { // SSHLL, USHLL
        if (scalar || hsb == 3u) return 1;
        unsigned hi = q ? 8u : 0u, lanes = 8u / esz;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t v = lane(n + hi, i, esz);
            if (!u) v = (uint64_t)sx(v, esz);
            set_lane(out, i, 2u * esz, (v << lshift) & emask(2u * esz));
        }
        memcpy(s->vreg[rd], out, 16);
        return 0;
    }
    if (opcode >= 0x10 && opcode <= 0x13) { // the narrowing right shifts
        if (hsb == 3u) return 1;
        if (opcode == 0x10 && !u && scalar) return 1; // SHRN
        if (opcode == 0x11 && !u && scalar) return 1; // RSHRN
        unsigned wsz = 2u * esz, lanes = scalar ? 1u : 8u / esz;
        int round = opcode & 1u;
        unsigned char half[8];
        memset(half, 0, sizeof half);
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t v = lane(n, i, wsz), r;
            if (opcode <= 0x11 && !u) { // SHRN, RSHRN
                r = shr_u(v, rshift, round) & emask(esz);
            } else if (opcode <= 0x11) { // SQSHRUN, SQRSHRUN
                r = sat_su(fp, shr_s(sx(v, wsz), rshift, round), esz);
            } else if (u) { // UQSHRN, UQRSHRN
                r = sat_u(fp, shr_u(v, rshift, round), esz);
            } else { // SQSHRN, SQRSHRN
                r = sat_s(fp, shr_s(sx(v, wsz), rshift, round), esz);
            }
            set_lane(half, i, esz, r);
        }
        if (scalar) put_scalar(s, rd, lane(half, 0, esz), esz);
        else put_narrow(s, rd, half, q);
        return 0;
    }
    if (opcode == 0x1c || opcode == 0x1f) { // SCVTF, UCVTF, FCVTZS, FCVTZU (fixed point)
        if (hsb < (fp->features & AARCH64_FEATURE_FP16 ? 1u : 2u) || (!scalar && hsb == 3u && !q)) return 1;
        unsigned fbits = rshift, lanes = scalar ? 1u : bytes / esz;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t v = lane(n, i, esz);
            uint64_t r = opcode == 0x1c ? f_from_int(fp, v, ebits, u, fbits, esz)
                                        : f_to_int(fp, v, esz, fbits, softfloat_round_minMag, u, ebits);
            set_lane(out, i, esz, r);
        }
        if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
        else put_vec(s, rd, out, q);
        return 0;
    }
    if (!scalar && hsb == 3u && !q) return 1;
    switch (opcode) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x0a: case 0x0e: break;
    case 0x08: case 0x0c:
        if (!u) return 1;
        break;
    default: return 1;
    }
    if (scalar && hsb != 3u && opcode != 0x0c && opcode != 0x0e) return 1;
    unsigned lanes = scalar ? 1u : bytes / esz;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t v = lane(n, i, esz), d = lane(dv, i, esz), r;
        switch (opcode) {
        case 0x00: case 0x02: case 0x04: case 0x06: { // SSHR, SSRA, SRSHR, SRSRA and the unsigned ones
            int round = opcode == 0x04 || opcode == 0x06;
            uint64_t sh = u ? shr_u(v, rshift, round) : (uint64_t)shr_s(sx(v, esz), rshift, round);
            r = (opcode == 0x02 || opcode == 0x06) ? d + sh : sh;
            break;
        }
        case 0x08: { // SRI
            uint64_t keep = rshift >= ebits ? emask(esz) : ~(emask(esz) >> rshift);
            r = (d & keep) | (rshift >= ebits ? 0 : v >> rshift);
            break;
        }
        case 0x0a: // SHL, SLI
            r = u ? ((v << lshift) | (d & ((UINT64_C(1) << lshift) - 1u))) : v << lshift;
            break;
        case 0x0c: // SQSHLU
            r = sat_su(fp, sx(v, esz) < 0 ? -1 : 0, esz);
            if (sx(v, esz) >= 0) r = qshl_u(fp, v, lshift, esz);
            break;
        default: // 0x0e: SQSHL, UQSHL (immediate)
            r = u ? qshl_u(fp, v, lshift, esz) : qshl_s(fp, sx(v, esz), lshift, esz);
            break;
        }
        set_lane(out, i, esz, r & emask(esz));
    }
    if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
    else put_vec(s, rd, out, q);
    return 0;
}

// AdvSIMD vector or scalar x indexed element.
static int simd_indexed(State *s, Fp *fp, uint32_t insn, int scalar) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), size = bits(insn, 22, 2), opcode = bits(insn, 12, 4);
    unsigned l = bits(insn, 21, 1), mbit = bits(insn, 20, 1), h = bits(insn, 11, 1);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 4);
    const unsigned char *n = s->vreg[rn], *dv = s->vreg[rd];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    unsigned bytes = q ? 16u : 8u;
    int fpop = !u ? (opcode == 1 || opcode == 5 || opcode == 9) : opcode == 9;
    if (fpop) { // FMLA, FMLS, FMUL, FMULX (by element)
        int half = size == 0; // of FEAT_FP16
        if (size == 1 || (half && !(fp->features & AARCH64_FEATURE_FP16))) return 1;
        unsigned sz = size & 1u, esz = half ? 2u : sz ? 8u : 4u, idx, mreg = (mbit << 4) | rm;
        if (half) {
            idx = (h << 2) | (l << 1) | mbit;
            mreg = rm;
        } else if (sz) {
            if (l) return 1;
            idx = h;
        } else {
            idx = (h << 1) | l;
        }
        if (!scalar && sz && !q) return 1;
        uint64_t e = lane(s->vreg[mreg], idx, esz);
        unsigned lanes = scalar ? 1u : bytes / esz;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t a = lane(n, i, esz), d = lane(dv, i, esz), r;
            if (opcode == 1) r = f_muladd(fp, d, a, e, esz);
            else if (opcode == 5) r = f_muladd(fp, d, a ^ f_sign(esz), e, esz);
            else r = f_op2(fp, u ? F_MULX : F_MUL, a, e, esz);
            set_lane(out, i, esz, r);
        }
        if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
        else put_vec(s, rd, out, q);
        return 0;
    }
    if (size != 1 && size != 2) return 1;
    unsigned esz = 1u << size, idx, mreg;
    if (size == 1) {
        idx = (h << 2) | (l << 1) | mbit;
        mreg = rm;
    } else {
        idx = (h << 1) | l;
        mreg = (mbit << 4) | rm;
    }
    uint64_t e = lane(s->vreg[mreg], idx, esz);
    int widening = opcode == 2 || opcode == 3 || opcode == 6 || opcode == 7 || opcode == 10 || opcode == 11;
    switch (opcode) {
    case 0: case 4: // MLA, MLS
        if (!u || scalar) return 1;
        break;
    case 8: // MUL
        if (u || scalar) return 1;
        break;
    case 2: case 6: case 10: // SMLAL, UMLAL, SMLSL, UMLSL, SMULL, UMULL
        if (scalar) return 1;
        break;
    case 3: case 7: case 11: // SQDMLAL, SQDMLSL, SQDMULL
    case 12: case 13: // SQDMULH, SQRDMULH
        if (u) return 1;
        break;
    default: return 1;
    }
    if (widening) {
        unsigned wsz = 2u * esz, hi = q ? 8u : 0u, lanes = scalar ? 1u : 8u / esz;
        if (scalar) hi = 0;
        for (unsigned i = 0; i < lanes; ++i) {
            uint64_t a = lane(n + hi, i, esz), d = lane(dv, i, wsz), r;
            uint64_t wa = u ? a : (uint64_t)sx(a, esz), we = u ? e : (uint64_t)sx(e, esz);
            switch (opcode) {
            case 2: r = d + wa * we; break;
            case 6: r = d - wa * we; break;
            case 10: r = wa * we; break;
            case 3: r = qadd_s(fp, d, sqdmull(fp, a, e, esz), wsz); break;
            case 7: r = qsub_s(fp, d, sqdmull(fp, a, e, esz), wsz); break;
            default: r = sqdmull(fp, a, e, esz); break; // 11
            }
            set_lane(out, i, wsz, r & emask(wsz));
        }
        if (scalar) put_scalar(s, rd, lane(out, 0, wsz), wsz);
        else memcpy(s->vreg[rd], out, 16);
        return 0;
    }
    unsigned lanes = scalar ? 1u : bytes / esz;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t a = lane(n, i, esz), d = lane(dv, i, esz), r;
        switch (opcode) {
        case 0: r = d + a * e; break;
        case 4: r = d - a * e; break;
        case 8: r = a * e; break;
        default: int_three_same(fp, 0x16, opcode == 13, esz, a, e, 0, &r); break;
        }
        set_lane(out, i, esz, r & emask(esz));
    }
    if (scalar) put_scalar(s, rd, lane(out, 0, esz), esz);
    else put_vec(s, rd, out, q);
    return 0;
}

// AdvSIMD copy (DUP, INS, SMOV, UMOV) and scalar copy (DUP element).
static int simd_copy(State *s, uint32_t insn, int scalar) {
    unsigned q = bits(insn, 30, 1), op = bits(insn, 29, 1), imm5 = bits(insn, 16, 5), imm4 = bits(insn, 11, 4);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    if (!(imm5 & 0xfu)) return 1;
    unsigned tz = (unsigned)__builtin_ctz(imm5), esz = 1u << tz, idx = imm5 >> (tz + 1u);
    unsigned bytes = q ? 16u : 8u;
    unsigned char out[16];
    memset(out, 0, sizeof out);
    if (scalar) {
        if (op || imm4 != 0) return 1;
        put_scalar(s, rd, lane(s->vreg[rn], idx, esz), esz);
        return 0;
    }
    if (op) { // INS (element)
        if (!q) return 1;
        uint64_t v = lane(s->vreg[rn], imm4 >> tz, esz);
        set_lane(s->vreg[rd], idx, esz, v);
        return 0;
    }
    switch (imm4) {
    case 0: { // DUP (element)
        if (esz == 8u && !q) return 1;
        uint64_t v = lane(s->vreg[rn], idx, esz);
        for (unsigned i = 0; i < bytes / esz; ++i) set_lane(out, i, esz, v);
        put_vec(s, rd, out, q);
        return 0;
    }
    case 1: { // DUP (general)
        if (esz == 8u && !q) return 1;
        uint64_t v = xreg(s, rn);
        for (unsigned i = 0; i < bytes / esz; ++i) set_lane(out, i, esz, v);
        put_vec(s, rd, out, q);
        return 0;
    }
    case 3: // INS (general)
        if (!q) return 1;
        set_lane(s->vreg[rd], idx, esz, xreg(s, rn));
        return 0;
    case 5: { // SMOV
        if (esz == 8u || (esz == 4u && !q)) return 1;
        uint64_t v = (uint64_t)sx(lane(s->vreg[rn], idx, esz), esz);
        if (rd != 31) s->x[rd] = q ? v : (uint32_t)v;
        return 0;
    }
    case 7: { // UMOV
        if ((esz == 8u) != (q != 0)) return 1;
        if (rd != 31) s->x[rd] = lane(s->vreg[rn], idx, esz);
        return 0;
    }
    default: return 1;
    }
}

// AdvSIMD modified immediate: MOVI, MVNI, ORR, BIC, FMOV (vector, immediate).
static int simd_modimm(State *s, const Fp *fp, uint32_t insn) {
    unsigned q = bits(insn, 30, 1), op = bits(insn, 29, 1), cmode = bits(insn, 12, 4), o2 = bits(insn, 11, 1);
    unsigned rd = bits(insn, 0, 5);
    unsigned imm8 = (bits(insn, 16, 3) << 5) | bits(insn, 5, 5);
    uint64_t pat = 0;
    int logic = 0; // 1 ORR, 2 BIC
    if (o2) { // FMOV (half), of FEAT_FP16
        if (op || cmode != 15u || !(fp->features & AARCH64_FEATURE_FP16)) return 1;
        pat = f_expand_imm(imm8, 2) * UINT64_C(0x0001000100010001);
    } else if (cmode < 8u) { // 32-bit shifted
        uint32_t v = (uint32_t)imm8 << (8u * (cmode >> 1));
        if (cmode & 1u) logic = op ? 2 : 1;
        else if (op) v = ~v;
        pat = (uint64_t)v | ((uint64_t)v << 32);
    } else if (cmode < 12u) { // 16-bit shifted
        uint16_t v = (uint16_t)(imm8 << (8u * ((cmode >> 1) & 1u)));
        if (cmode & 1u) logic = op ? 2 : 1;
        else if (op) v = (uint16_t)~v;
        pat = (uint64_t)v * UINT64_C(0x0001000100010001);
    } else if (cmode < 14u) { // 32-bit shifting ones
        uint32_t v = cmode == 12u ? (imm8 << 8) | 0xffu : (imm8 << 16) | 0xffffu;
        if (op) v = ~v;
        pat = (uint64_t)v | ((uint64_t)v << 32);
    } else if (cmode == 14u) {
        if (!op) pat = (uint64_t)imm8 * UINT64_C(0x0101010101010101);
        else
            for (unsigned i = 0; i < 8u; ++i)
                if ((imm8 >> i) & 1u) pat |= UINT64_C(0xff) << (8u * i);
    } else { // FMOV
        if (!op) {
            uint64_t v = f_expand_imm(imm8, 4);
            pat = v | (v << 32);
        } else {
            if (!q) return 1;
            pat = f_expand_imm(imm8, 8);
        }
    }
    uint64_t lo, hi;
    memcpy(&lo, s->vreg[rd], 8);
    memcpy(&hi, s->vreg[rd] + 8, 8);
    if (logic == 1) lo |= pat, hi |= pat;
    else if (logic == 2) lo &= ~pat, hi &= ~pat;
    else lo = hi = pat;
    if (!q) hi = 0;
    memcpy(s->vreg[rd], &lo, 8);
    memcpy(s->vreg[rd] + 8, &hi, 8);
    return 0;
}

// TBL, TBX; UZP, TRN, ZIP; EXT.
static int simd_table(State *s, uint32_t insn) {
    unsigned q = bits(insn, 30, 1), len = bits(insn, 13, 2) + 1u, tbx = bits(insn, 12, 1);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    if (bits(insn, 22, 2)) return 1;
    unsigned char table[64], out[16];
    memset(out, 0, sizeof out);
    for (unsigned r = 0; r < len; ++r) memcpy(table + 16u * r, s->vreg[(rn + r) & 31u], 16);
    unsigned bytes = q ? 16u : 8u;
    for (unsigned i = 0; i < bytes; ++i) {
        unsigned idx = s->vreg[rm][i];
        out[i] = idx < 16u * len ? table[idx] : tbx ? s->vreg[rd][i] : 0;
    }
    put_vec(s, rd, out, q);
    return 0;
}

static int simd_permute(State *s, uint32_t insn) {
    unsigned q = bits(insn, 30, 1), size = bits(insn, 22, 2), opcode = bits(insn, 12, 3);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    if (opcode == 0 || opcode == 4 || (size == 3 && !q)) return 1;
    unsigned esz = 1u << size, bytes = q ? 16u : 8u, lanes = bytes / esz;
    const unsigned char *n = s->vreg[rn], *m = s->vreg[rm];
    unsigned char out[16];
    memset(out, 0, sizeof out);
    unsigned part = (opcode >> 2) & 1u;
    for (unsigned i = 0; i < lanes; ++i) {
        uint64_t v;
        switch (opcode & 3u) {
        case 1: { // UZP1, UZP2
            unsigned j = 2u * i + part;
            v = j < lanes ? lane(n, j, esz) : lane(m, j - lanes, esz);
            break;
        }
        case 2: // TRN1, TRN2
            v = (i & 1u) ? lane(m, (i & ~1u) + part, esz) : lane(n, i + part, esz);
            break;
        default: { // ZIP1, ZIP2
            unsigned base = part * lanes / 2u;
            v = (i & 1u) ? lane(m, base + i / 2u, esz) : lane(n, base + i / 2u, esz);
            break;
        }
        }
        set_lane(out, i, esz, v);
    }
    put_vec(s, rd, out, q);
    return 0;
}

static int simd_ext(State *s, uint32_t insn) {
    unsigned q = bits(insn, 30, 1), imm4 = bits(insn, 11, 4);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    if (bits(insn, 22, 2) || (!q && imm4 >= 8u)) return 1;
    unsigned bytes = q ? 16u : 8u;
    unsigned char cat[32], out[16];
    memset(out, 0, sizeof out);
    memcpy(cat, s->vreg[rn], bytes);
    memcpy(cat + bytes, s->vreg[rm], bytes);
    memcpy(out, cat + imm4, bytes);
    put_vec(s, rd, out, q);
    return 0;
}

// ---- Scalar floating point ----------------------------------------------------------------------

static unsigned ftype_size(unsigned ftype) { return ftype == 0 ? 4u : ftype == 1 ? 8u : ftype == 3 ? 2u : 0u; }

static void set_nzcv(State *s, unsigned nzcv) {
    s->n = (nzcv >> 3) & 1u;
    s->z = (nzcv >> 2) & 1u;
    s->c = (nzcv >> 1) & 1u;
    s->v = nzcv & 1u;
}
static unsigned cmp_nzcv(unsigned c) { return c == CMP_EQ ? 6u : c == CMP_LT ? 8u : c == CMP_GT ? 2u : 3u; }

static int cond_holds(const State *s, unsigned cond) {
    int r;
    switch (cond >> 1) {
    case 0: r = s->z != 0; break;
    case 1: r = s->c != 0; break;
    case 2: r = s->n != 0; break;
    case 3: r = s->v != 0; break;
    case 4: r = s->c && !s->z; break;
    case 5: r = (s->n != 0) == (s->v != 0); break;
    case 6: r = (s->n != 0) == (s->v != 0) && !s->z; break;
    default: r = 1; break;
    }
    if ((cond & 1u) && cond != 15u) r = !r;
    return r;
}

static int fp_scalar(State *s, Fp *fp, uint32_t insn) {
    unsigned sf = bits(insn, 31, 1), ftype = bits(insn, 22, 2), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    unsigned rm = bits(insn, 16, 5), esz = ftype_size(ftype);
    // The least size of an operand: half precision is FCVT's alone without FEAT_FP16.
    const unsigned least = fp->features & AARCH64_FEATURE_FP16 ? 2u : 4u;
    if (bits(insn, 29, 1)) return 1; // S
    // M (bit 31) is 0 but in the conversions to and from general registers, where it is sf.
    if (sf && bits(insn, 21, 1) && !bits(insn, 24, 1) && bits(insn, 10, 6)) return 1;
    if (bits(insn, 24, 1)) { // data-processing (3 source)
        if (sf || esz < least) return 1;
        unsigned o1 = bits(insn, 21, 1), o0 = bits(insn, 15, 1), ra = bits(insn, 10, 5);
        uint64_t a = lane(s->vreg[ra], 0, esz), n = lane(s->vreg[rn], 0, esz), m = lane(s->vreg[rm], 0, esz);
        if (o1) a ^= f_sign(esz);  // FNMADD, FNMSUB
        if (o0 != o1) n ^= f_sign(esz); // FMSUB, FNMADD
        put_scalar(s, rd, f_muladd(fp, a, n, m, esz), esz);
        return 0;
    }
    if (!bits(insn, 21, 1)) { // conversion between floating point and fixed point
        unsigned rmode = bits(insn, 19, 2), opcode = bits(insn, 16, 3), scale = bits(insn, 10, 6);
        unsigned fbits = 64u - scale, ibits = sf ? 64u : 32u;
        if (esz < least || (!sf && scale < 32u)) return 1;
        if (rmode == 3 && opcode <= 1) { // FCVTZS, FCVTZU
            uint64_t r = f_to_int(fp, lane(s->vreg[rn], 0, esz), esz, fbits, softfloat_round_minMag, opcode, ibits);
            if (rd != 31) s->x[rd] = r;
            return 0;
        }
        if (rmode == 0 && (opcode == 2 || opcode == 3)) { // SCVTF, UCVTF
            put_scalar(s, rd, f_from_int(fp, xreg(s, rn), ibits, opcode == 3, fbits, esz), esz);
            return 0;
        }
        return 1;
    }
    unsigned op10 = bits(insn, 10, 2);
    if (op10 == 1) { // FCCMP, FCCMPE
        if (esz < least) return 1;
        unsigned c = cond_holds(s, bits(insn, 12, 4))
                         ? cmp_nzcv(f_compare(fp, lane(s->vreg[rn], 0, esz), lane(s->vreg[rm], 0, esz), esz,
                                              bits(insn, 4, 1)))
                         : bits(insn, 0, 4);
        set_nzcv(s, c);
        return 0;
    }
    if (op10 == 2) { // data-processing (2 source)
        unsigned opcode = bits(insn, 12, 4);
        if (esz < least || opcode > 8u) return 1;
        static const unsigned ops[9] = {F_MUL, F_DIV, F_ADD, F_SUB, F_MAX, F_MIN, F_MAXNM, F_MINNM, F_NMUL};
        put_scalar(s, rd, f_op2(fp, ops[opcode], lane(s->vreg[rn], 0, esz), lane(s->vreg[rm], 0, esz), esz), esz);
        return 0;
    }
    if (op10 == 3) { // FCSEL
        if (esz < least) return 1;
        put_scalar(s, rd, lane(s->vreg[cond_holds(s, bits(insn, 12, 4)) ? rn : rm], 0, esz), esz);
        return 0;
    }
    unsigned b12 = bits(insn, 12, 4);
    if (b12 & 1u) { // FMOV (scalar, immediate): bits 12..10 = 100
        if (esz < least || bits(insn, 10, 3) != 4u || bits(insn, 5, 5)) return 1;
        put_scalar(s, rd, f_expand_imm(bits(insn, 13, 8), esz), esz);
        return 0;
    }
    if ((b12 & 3u) == 2u) { // FCMP, FCMPE
        if (esz < least || bits(insn, 14, 2) || (bits(insn, 0, 3))) return 1;
        uint64_t b = bits(insn, 3, 1) ? 0 : lane(s->vreg[rm], 0, esz);
        set_nzcv(s, cmp_nzcv(f_compare(fp, lane(s->vreg[rn], 0, esz), b, esz, bits(insn, 4, 1))));
        return 0;
    }
    if ((b12 & 7u) == 4u) { // data-processing (1 source)
        unsigned opcode = bits(insn, 15, 6);
        if (!esz) return 1;
        uint64_t v = lane(s->vreg[rn], 0, esz);
        if (opcode >= 4u && opcode <= 7u) { // FCVT
            unsigned to = ftype_size(opcode & 3u);
            if (!to || to == esz) return 1;
            put_scalar(s, rd, f_convert(fp, v, esz, to, sf_mode_of(fp->fpcr)), to);
            return 0;
        }
        if (esz < least) return 1; // the rest of half precision: not advertised
        uint64_t r;
        uint_fast8_t mode = sf_mode_of(fp->fpcr);
        switch (opcode) {
        case 0: r = v; break;
        case 1: r = v & ~f_sign(esz); break;
        case 2: r = v ^ f_sign(esz); break;
        case 3: r = f_sqrt(fp, v, esz); break;
        case 8: r = f_roundint(fp, v, esz, softfloat_round_near_even, 0); break;
        case 9: r = f_roundint(fp, v, esz, softfloat_round_max, 0); break;
        case 10: r = f_roundint(fp, v, esz, softfloat_round_min, 0); break;
        case 11: r = f_roundint(fp, v, esz, softfloat_round_minMag, 0); break;
        case 12: r = f_roundint(fp, v, esz, softfloat_round_near_maxMag, 0); break;
        case 14: r = f_roundint(fp, v, esz, mode, 1); break;
        case 15: r = f_roundint(fp, v, esz, mode, 0); break;
        default: return 1;
        }
        put_scalar(s, rd, r, esz);
        return 0;
    }
    if (b12 == 0 && op10 == 0) { // conversion between floating point and integer
        unsigned rmode = bits(insn, 19, 2), opcode = bits(insn, 16, 3), ibits = sf ? 64u : 32u;
        if (opcode == 6 || opcode == 7) { // FMOV (general)
            if (rmode == 0 && ((ftype == 0 && !sf) || (ftype == 1 && sf) || (ftype == 3 && least == 2u))) {
                if (opcode == 6) {
                    if (rd != 31) s->x[rd] = lane(s->vreg[rn], 0, esz);
                } else {
                    put_scalar(s, rd, xreg(s, rn) & emask(esz), esz);
                }
                return 0;
            }
            if (rmode == 1 && ftype == 2 && sf) { // FMOV Xd, Vn.D[1] / Vd.D[1], Xn
                if (opcode == 6) {
                    if (rd != 31) s->x[rd] = lane(s->vreg[rn], 1, 8);
                } else {
                    set_lane(s->vreg[rd], 1, 8, xreg(s, rn));
                }
                return 0;
            }
            return 1;
        }
        if (esz < least) return 1;
        if (opcode == 2 || opcode == 3) { // SCVTF, UCVTF
            if (rmode) return 1;
            put_scalar(s, rd, f_from_int(fp, xreg(s, rn), ibits, opcode == 3, 0, esz), esz);
            return 0;
        }
        uint_fast8_t mode;
        if (opcode <= 1) {
            static const uint_fast8_t modes[4] = {softfloat_round_near_even, softfloat_round_max, softfloat_round_min,
                                                  softfloat_round_minMag};
            mode = modes[rmode];
        } else if (opcode <= 5 && rmode == 0) { // FCVTAS, FCVTAU
            mode = softfloat_round_near_maxMag;
        } else {
            return 1;
        }
        uint64_t r = f_to_int(fp, lane(s->vreg[rn], 0, esz), esz, 0, mode, opcode & 1u, ibits);
        if (rd != 31) s->x[rd] = r;
        return 0;
    }
    return 1;
}

// ---- Dispatch -----------------------------------------------------------------------------------

// SDOT, UDOT (FEAT_DotProd): four products of bytes added to each word, vector or by element.
static void dot_product(State *s, uint32_t insn, int indexed) {
    unsigned q = bits(insn, 30, 1), u = bits(insn, 29, 1), rd = bits(insn, 0, 5), rn = bits(insn, 5, 5);
    unsigned rm = bits(insn, 16, 5), idx = (bits(insn, 11, 1) << 1) | bits(insn, 21, 1);
    unsigned char out[16];
    memset(out, 0, sizeof out);
    for (unsigned i = 0; i < (q ? 4u : 2u); ++i) {
        uint32_t sum = (uint32_t)lane(s->vreg[rd], i, 4);
        for (unsigned j = 0; j < 4u; ++j) {
            uint64_t a = lane(s->vreg[rn], 4u * i + j, 1), b = lane(s->vreg[rm], 4u * (indexed ? idx : i) + j, 1);
            sum += u ? (uint32_t)(a * b) : (uint32_t)(int32_t)(sx(a, 1) * sx(b, 1));
        }
        set_lane(out, i, 4, sum);
    }
    put_vec(s, rd, out, q);
}

// EOR3, BCAX, RAX1, XAR (FEAT_SHA3).
static int crypto_sha3(State *s, uint32_t insn) {
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), ra = bits(insn, 10, 5), rm = bits(insn, 16, 5);
    unsigned op = bits(insn, 21, 3), imm6 = bits(insn, 10, 6);
    unsigned char out[16];
    if (op == 3u ? imm6 != 0x23u : op != 4u && bits(insn, 15, 1)) return 1;
    for (unsigned i = 0; i < 2u; ++i) {
        uint64_t n = lane(s->vreg[rn], i, 8), m = lane(s->vreg[rm], i, 8), a = lane(s->vreg[ra], i, 8), r;
        switch (op) {
        case 0: r = n ^ m ^ a; break;                    // EOR3
        case 1: r = n ^ (m & ~a); break;                 // BCAX
        case 3: r = n ^ ((m << 1) | (m >> 63)); break;   // RAX1
        case 4: // XAR
            r = n ^ m;
            if (imm6) r = (r >> imm6) | (r << (64u - imm6));
            break;
        default: return 1;
        }
        set_lane(out, i, 8, r);
    }
    put_vec(s, rd, out, 1);
    return 0;
}

// What the features of Armv8.2 that `fp->features` has add: 0 done, 1 not one of these.
static int dispatch_features(State *s, Fp *fp, uint32_t insn) {
    int scalar = bits(insn, 28, 1);
    unsigned u = bits(insn, 29, 1), a = bits(insn, 23, 1);
    if ((fp->features & AARCH64_FEATURE_SHA3) && (insn & 0xff000000u) == 0xce000000u) return crypto_sha3(s, insn);
    if ((fp->features & AARCH64_FEATURE_DOTPROD) && (insn & 0x9fe0fc00u) == 0x0e809400u)
        return dot_product(s, insn, 0), 0;
    if ((fp->features & AARCH64_FEATURE_DOTPROD) && (insn & 0x9fc0f400u) == 0x0f80e000u)
        return dot_product(s, insn, 1), 0;
    if (!(fp->features & AARCH64_FEATURE_FP16)) return 1;
    // Three same and two-register misc of halves: the encodings of singles but for the bits that say
    // the size, so the operation has the same key.
    if ((insn & 0x9f60c400u) == 0x0e400400u || (insn & 0xdf60c400u) == 0x5e400400u)
        return simd_three_same_fp(s, fp, insn, scalar, (u << 6) | (a << 5) | 0x18u | bits(insn, 11, 3), 2);
    if ((insn & 0x9f7e0c00u) == 0x0e780800u || (insn & 0xdf7e0c00u) == 0x5e780800u)
        return simd_two_misc_fp(s, fp, insn, scalar, (u << 6) | (a << 5) | bits(insn, 12, 5), 2);
    return 1;
}

static int dispatch(State *s, Fp *fp, uint32_t insn) {
    if (fp->features && !dispatch_features(s, fp, insn)) return 0;
    if ((insn & 0xff3e0c00u) == 0x4e280800u) return bits(insn, 22, 2) ? 1 : crypto_aes(s, insn);
    if ((insn & 0xff208c00u) == 0x5e000000u) return bits(insn, 22, 2) ? 1 : crypto_sha3reg(s, insn);
    if ((insn & 0xff3e0c00u) == 0x5e280800u) return bits(insn, 22, 2) ? 1 : crypto_sha2reg(s, insn);
    if ((insn & 0x5f000000u) == 0x1e000000u || (insn & 0x5f000000u) == 0x1f000000u) // scalar FP
        return bits(insn, 30, 1) ? 1 : fp_scalar(s, fp, insn);
    if ((insn & 0x9f000000u) == 0x0e000000u || (insn & 0x9f000000u) == 0x0f000000u ||
        (insn & 0xdf000000u) == 0x5e000000u || (insn & 0xdf000000u) == 0x5f000000u) {
        int scalar = bits(insn, 28, 1);
        if (!scalar) {
            if ((insn & 0xbf208c00u) == 0x0e000000u) return simd_table(s, insn);
            if ((insn & 0xbf208c00u) == 0x0e000800u) return simd_permute(s, insn);
            if ((insn & 0xbf208400u) == 0x2e000000u) return simd_ext(s, insn);
        }
        if ((insn & 0x9fe08400u) == 0x0e000400u || (insn & 0xdfe08400u) == 0x5e000400u)
            return simd_copy(s, insn, scalar);
        if (!scalar && (insn & 0x9ff80400u) == 0x0f000400u) return simd_modimm(s, fp, insn);
        if ((insn & 0x9f800400u) == 0x0f000400u || (insn & 0xdf800400u) == 0x5f000400u)
            return simd_shift_imm(s, fp, insn, scalar);
        if ((insn & 0x9f000400u) == 0x0f000000u || (insn & 0xdf000400u) == 0x5f000000u)
            return simd_indexed(s, fp, insn, scalar);
        if ((insn & 0x9f200400u) == 0x0e200400u || (insn & 0xdf200400u) == 0x5e200400u)
            return simd_three_same(s, fp, insn, scalar);
        if ((insn & 0x9f200c00u) == 0x0e200000u || (insn & 0xdf200c00u) == 0x5e200000u)
            return simd_three_diff(s, fp, insn, scalar);
        if ((insn & 0x9f3e0c00u) == 0x0e200800u || (insn & 0xdf3e0c00u) == 0x5e200800u)
            return simd_two_misc(s, fp, insn, scalar);
        if (!scalar && (insn & 0x9f3e0c00u) == 0x0e300800u) return simd_across(s, fp, insn);
        if (scalar && (insn & 0xdf3e0c00u) == 0x5e300800u) return simd_scalar_pairwise(s, fp, insn);
    }
    return 1;
}

int aarch64_advsimd_exec(AArch64CpuState *s, uint32_t insn, unsigned features) {
    Fp fp = {s->fpcr, 0, features};
    int r = dispatch(s, &fp, insn);
    if (r == 0) s->fpsr |= fp.fpsr;
    return r;
}

uint64_t aarch64_fp_to_fixed(AArch64CpuState *s, uint64_t v, unsigned esz, unsigned bits, unsigned fbits,
                             int is_unsigned, unsigned rounding) {
    Fp fp = {s->fpcr, 0, 0};
    uint_fast8_t mode = rounding == AARCH64_ROUND_FPCR      ? sf_mode_of(s->fpcr)
                        : rounding == AARCH64_ROUND_TIEAWAY ? softfloat_round_near_maxMag
                                                            : sf_mode_of(rounding << 22);
    uint64_t r = f_to_int(&fp, v & emask(esz), esz, fbits, mode, is_unsigned, bits);
    s->fpsr |= fp.fpsr;
    return r & emask(bits / 8u);
}

uint64_t aarch64_fixed_to_fp(AArch64CpuState *s, uint64_t v, unsigned bits, unsigned fbits, int is_unsigned,
                             unsigned esz, unsigned rounding) {
    Fp fp = {s->fpcr, 0, 0};
    if (rounding < 4) fp.fpcr = (fp.fpcr & ~(3u << 22)) | rounding << 22;
    uint64_t r = f_from_int(&fp, v, bits, is_unsigned, fbits, esz);
    s->fpsr |= fp.fpsr;
    return r;
}

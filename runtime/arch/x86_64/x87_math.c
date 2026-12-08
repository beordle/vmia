// The x87's transcendental functions (x87_internal.h): computed in SoftFloat's binary128 (113 bits
// of significand) by series after an argument reduction, then rounded once to the extended format
// by the guest's rounding control. The error before that rounding is a few units of the 113th bit,
// so the result is the correctly rounded one but in rare cases near a rounding boundary: within an
// ulp of the 64-bit significand, as the hardware is, but not bit for bit the hardware's
// (refactor/37-ir.md, "x87"). FSIN, FCOS, FSINCOS and FPTAN reduce by the 66-bit pi the x87
// reduces by, so that, as on the hardware, their results near multiples of pi follow that pi.

#include "x87_internal.h"

static float128_t q(uint64_t hi, uint64_t lo) {
    float128_t v;
    v.v[1] = hi;
    v.v[0] = lo;
    return v;
}

static float128_t neg(float128_t a) {
    a.v[1] ^= UINT64_C(1) << 63;
    return a;
}

static float128_t qabs(float128_t a) {
    a.v[1] &= ~(UINT64_C(1) << 63);
    return a;
}

static int is_neg(float128_t a) { return (int)(a.v[1] >> 63); }

static float128_t small(int32_t n) { return i32_to_f128(n); }

static const uint64_t PI_HI = UINT64_C(0x4000921fb54442d1), PI_LO = UINT64_C(0x8469898cc51701b8);
static const uint64_t PIO2_HI = UINT64_C(0x3fff921fb54442d1), PIO2_LO = UINT64_C(0x8469898cc51701b8);
static const uint64_t PI66O2_HI = UINT64_C(0x3fff921fb54442d1), PI66O2_LO = UINT64_C(0x8469800000000000);
static const uint64_t LN2_HI = UINT64_C(0x3ffe62e42fefa39e), LN2_LO = UINT64_C(0xf35793c7673007e6);
static const uint64_t TWO_OVER_LN2_HI = UINT64_C(0x400071547652b82f), TWO_OVER_LN2_LO = UINT64_C(0xe1777d0ffda0d23a);
static const uint64_t SQRT2_HI = UINT64_C(0x3fff6a09e667f3bc), SQRT2_LO = UINT64_C(0xc908b2fb1366ea95);

// Each internal operation rounds to nearest; only the last rounding is the guest's.
static void internal(void) { x87_sf_begin(softfloat_round_near_even, 80); }

static extFloat80_t finish(float128_t r, uint_fast8_t rounding) {
    x87_sf_begin(rounding, 80);
    return f128_to_extF80(r);
}

// Whether a binary128 value is so small that adding the next term cannot change a sum of `of`.
static int negligible(float128_t term, float128_t of) {
    int32_t et = (int32_t)(term.v[1] >> 48 & 0x7fff), eo = (int32_t)(of.v[1] >> 48 & 0x7fff);
    return (term.v[1] << 1 == 0 && term.v[0] == 0) || et < eo - 118;
}

// A sum the rest of whose series is negligible but not zero: one unit of its last place more or
// less (as the next term's sign says), so that its rounding to the extended format is inexact and
// goes the right way, which dropping the rest would lose.
static float128_t settle(float128_t sum, float128_t term) {
    if (term.v[1] << 1 == 0 && term.v[0] == 0) return sum;
    if (is_neg(sum) == is_neg(term)) {
        if (++sum.v[0] == 0) ++sum.v[1];
    } else if (sum.v[0]-- == 0) {
        --sum.v[1];
    }
    return sum;
}

// sin r and cos r for |r| <= pi/4, by their series.
static void sincos_series(float128_t r, float128_t *s, float128_t *c) {
    float128_t r2 = f128_mul(r, r), one = small(1);
    float128_t term = r, sum = r;
    for (int32_t n = 2; n < 80; n += 2) {
        term = f128_div(f128_mul(neg(term), r2), small(n * (n + 1)));
        if (negligible(term, sum)) {
            sum = settle(sum, term);
            break;
        }
        sum = f128_add(sum, term);
    }
    *s = sum;
    term = one, sum = one;
    for (int32_t n = 1; n < 80; n += 2) {
        term = f128_div(f128_mul(neg(term), r2), small(n * (n + 1)));
        if (negligible(term, sum)) {
            sum = settle(sum, term);
            break;
        }
        sum = f128_add(sum, term);
    }
    *c = sum;
}

// x reduced by multiples of pi/2 (the x87's 66-bit pi): r and the quadrant.
static float128_t reduce(float128_t x, unsigned *quadrant) {
    float128_t pio2 = q(PI66O2_HI, PI66O2_LO);
    float128_t k = f128_roundToInt(f128_div(x, pio2), softfloat_round_near_even, false);
    float128_t r = f128_mulAdd(neg(k), pio2, x); // x - k pi/2, rounded once
    int64_t n = f128_to_i64(k, softfloat_round_near_even, false);
    *quadrant = (unsigned)n & 3;
    return r;
}

// Whether x is so small that sin x, tan x and cos x are x and 1 but for their last place.
static int tiny(extFloat80_t x) { return (x.signExp & 0x7fff) < 0x3fff - 120; }

static void sincos128(extFloat80_t x, float128_t *s, float128_t *c) {
    internal();
    if (tiny(x)) { // sin x = x - x^3/6, cos x = 1 - x^2/2
        float128_t fx = extF80_to_f128(x);
        *s = settle(fx, neg(fx));
        *c = settle(small(1), small(-1));
        return;
    }
    unsigned quadrant;
    float128_t r = reduce(extF80_to_f128(x), &quadrant), sr, cr;
    sincos_series(r, &sr, &cr);
    switch (quadrant) {
    case 0: *s = sr, *c = cr; break;
    case 1: *s = cr, *c = neg(sr); break;
    case 2: *s = neg(sr), *c = neg(cr); break;
    default: *s = neg(cr), *c = sr; break;
    }
}

void x87_math_sincos(extFloat80_t x, uint_fast8_t rounding, extFloat80_t *sin_out, extFloat80_t *cos_out) {
    float128_t s, c;
    sincos128(x, &s, &c);
    *cos_out = finish(c, rounding);
    uint_fast8_t flags = softfloat_exceptionFlags;
    *sin_out = finish(s, rounding);
    softfloat_exceptionFlags |= flags;
}

extFloat80_t x87_math_tan(extFloat80_t x, uint_fast8_t rounding) {
    float128_t s, c;
    if (tiny(x)) { // tan x = x + x^3/3
        internal();
        float128_t fx = extF80_to_f128(x);
        return finish(settle(fx, fx), rounding);
    }
    sincos128(x, &s, &c);
    internal();
    return finish(f128_div(s, c), rounding);
}

// atan t for 0 <= t <= 1: two halvings of the angle (atan t = 2 atan(t / (1 + sqrt(1 + t^2)))),
// then the series.
static float128_t atan01(float128_t t) {
    float128_t one = small(1);
    for (int i = 0; i < 2; ++i) t = f128_div(t, f128_add(one, f128_sqrt(f128_add(one, f128_mul(t, t)))));
    float128_t t2 = f128_mul(t, t), power = t, sum = t;
    for (int32_t n = 3; n < 200; n += 2) {
        power = f128_mul(neg(power), t2);
        float128_t term = f128_div(power, small(n));
        if (negligible(term, sum)) {
            sum = settle(sum, term);
            break;
        }
        sum = f128_add(sum, term);
    }
    return f128_mul(sum, small(4));
}

// v (finite, not zero) as m 2^scale with m in [1, 2): m in binary128.
static float128_t unit(extFloat80_t v, int32_t *scale) {
    int32_t e = (int32_t)(v.signExp & 0x7fff);
    uint64_t sig = v.signif;
    if (e == 0) {
        struct exp32_sig64 n = softfloat_normSubnormalExtF80Sig(sig);
        e = 1 + n.exp, sig = n.sig;
    }
    *scale = e - 0x3fff;
    return extF80_to_f128(x87_ext((uint16_t)((v.signExp & 0x8000) | 0x3fff), sig));
}

// finish() of r 2^scale: binary128 has the extended format's range of exponents, so a result near
// its ends (a product with a tiny or a huge ST(1)) is computed scaled to keep its bits, then
// rounded once with its true exponent (which may be out of range: softfloat_extF80_wrap).
static extFloat80_t finish_scaled(float128_t r, int32_t scale, uint_fast8_t rounding) {
    int32_t exp = (int32_t)(r.v[1] >> 48 & 0x7fff);
    if (scale == 0 || exp == 0 || exp == 0x7fff) return finish(r, rounding);
    x87_sf_begin(rounding, 80);
    struct uint128 sig = softfloat_shortShiftLeft128((r.v[1] & UINT64_C(0xffffffffffff)) | UINT64_C(0x1000000000000), r.v[0], 15);
    return softfloat_roundPackToExtF80((bool)(r.v[1] >> 63), exp + scale, sig.v64, sig.v0, 80);
}

extFloat80_t x87_math_atan2(extFloat80_t y, extFloat80_t x, uint_fast8_t rounding) {
    internal();
    int32_t sy, sx;
    float128_t my = unit(y, &sy), mx = unit(x, &sx), r;
    if (sy - sx < -120 && !is_neg(mx)) {
        // atan(y/x) = y/x (1 - (y/x)^2/3 ...): y/x, a little less in magnitude.
        r = f128_div(qabs(my), qabs(mx));
        r = settle(r, neg(r));
        if (is_neg(my)) r = neg(r);
        return finish_scaled(r, sy - sx, rounding);
    }
    float128_t fy = extF80_to_f128(y), fx = extF80_to_f128(x), ay = qabs(fy), ax = qabs(fx);
    if (f128_le(ay, ax)) r = atan01(f128_div(ay, ax));
    else r = f128_sub(q(PIO2_HI, PIO2_LO), atan01(f128_div(ax, ay)));
    if (is_neg(fx)) r = f128_sub(q(PI_HI, PI_LO), r);
    if (is_neg(fy)) r = neg(r);
    return finish(r, rounding);
}

extFloat80_t x87_math_exp2m1(extFloat80_t x, uint_fast8_t rounding) {
    internal();
    int32_t sx;
    float128_t m = unit(x, &sx);
    if (sx < -120) { // x ln 2 (1 + x ln 2 / 2 ...): x ln 2, a little more (toward +inf)
        float128_t t = f128_mul(m, q(LN2_HI, LN2_LO));
        return finish_scaled(settle(t, small(1)), sx, rounding);
    }
    float128_t t = f128_mul(extF80_to_f128(x), q(LN2_HI, LN2_LO)), term = t, sum = t;
    for (int32_t n = 2; n < 80; ++n) {
        term = f128_div(f128_mul(term, t), small(n));
        if (negligible(term, sum)) {
            sum = settle(sum, term);
            break;
        }
        sum = f128_add(sum, term);
    }
    return finish(sum, rounding);
}

// 2 atanh(s) / ln 2 = log2((1 + s) / (1 - s)), |s| small.
static float128_t log2_atanh(float128_t s) {
    float128_t s2 = f128_mul(s, s), power = s, sum = s;
    for (int32_t n = 3; n < 200; n += 2) {
        power = f128_mul(power, s2);
        float128_t term = f128_div(power, small(n));
        if (negligible(term, sum)) {
            sum = settle(sum, term);
            break;
        }
        sum = f128_add(sum, term);
    }
    return f128_mul(sum, q(TWO_OVER_LN2_HI, TWO_OVER_LN2_LO));
}

extFloat80_t x87_math_ylog2x(extFloat80_t y, extFloat80_t x, uint_fast8_t rounding) {
    internal();
    // x = m 2^e, m in [1, 2) (a denormal normalized), then m in [sqrt(1/2), sqrt 2).
    int32_t e, sy;
    float128_t m = unit(x, &e), one = small(1), my = unit(y, &sy);
    if (!f128_lt(m, q(SQRT2_HI, SQRT2_LO))) {
        m = f128_mul(m, q(0x3ffe000000000000u, 0)); // m / 2
        e += 1;
    }
    float128_t l = log2_atanh(f128_div(f128_sub(m, one), f128_add(m, one)));
    l = f128_add(l, small(e));
    return finish_scaled(f128_mul(my, l), sy, rounding);
}

extFloat80_t x87_math_ylog2xp1(extFloat80_t y, extFloat80_t x, uint_fast8_t rounding) {
    internal();
    int32_t sy, sx;
    float128_t my = unit(y, &sy), mx = unit(x, &sx), l;
    if (sx < -120) {
        // log2(1 + x) = (x - x^2/2 ...) / ln 2: x / ln 2, a little less (toward -inf).
        l = f128_mul(mx, q(TWO_OVER_LN2_HI - (UINT64_C(1) << 48), TWO_OVER_LN2_LO)); // x (2/ln 2) / 2
        l = settle(l, q(UINT64_C(1) << 63 | UINT64_C(0x3fff) << 48, 0));
        return finish_scaled(f128_mul(my, l), sy + sx, rounding);
    }
    float128_t fx = extF80_to_f128(x);
    l = log2_atanh(f128_div(fx, f128_add(small(2), fx)));
    return finish_scaled(f128_mul(my, l), sy, rounding);
}

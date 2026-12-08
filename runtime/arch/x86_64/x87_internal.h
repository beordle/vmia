#ifndef ELF_RUNTIME_ARCH_X86_64_X87_INTERNAL_H
#define ELF_RUNTIME_ARCH_X86_64_X87_INTERNAL_H

// What x87.c and x87_math.c share: SoftFloat's extended format, its mode variables, and the
// transcendental functions (x87.h).
//
// SoftFloat keeps its rounding mode, rounding precision, tininess mode and exception flags in
// variables of its own (thread-local here: platform.h). They hold nothing between two calls of a
// helper: x87_sf_begin sets every one of them from the guest's control word before an operation,
// and the caller reads the flags right after it, in the same call. So they are not the guest's
// state, and two guest threads on one host thread (M:1) cannot see each other's
// (refactor/37-ir.md, "x87").

#include "../../third_party/softfloat3/platform.h"
#include "../../third_party/softfloat3/internals.h"
#include "../../third_party/softfloat3/specialize.h"
#include "../../third_party/softfloat3/softfloat.h"

#include <stdint.h>

// SoftFloat's modes for one operation: rounding (a softfloat_round_* value), precision (32, 64 or
// 80 bits of significand), no flags yet.
static inline void x87_sf_begin(uint_fast8_t rounding, uint_fast8_t precision) {
    softfloat_roundingMode = rounding;
    extF80_roundingPrecision = precision;
    softfloat_detectTininess = softfloat_tininess_afterRounding; // the x87's
    softfloat_exceptionFlags = 0;
}

static inline extFloat80_t x87_ext(uint16_t sign_exp, uint64_t sig) {
    extFloat80_t v;
    v.signExp = sign_exp;
    v.signif = sig;
    return v;
}

// The transcendental functions (x87_math.c), of canonical finite operands; NaNs, infinities, zeros
// and the other special cases are x87.c's. Each rounds once, by `rounding`, and leaves SoftFloat's
// flags as that rounding sets them (inexact, underflow).

// sin and cos of x, reduced by the x87's 66-bit pi as the hardware reduces; |x| < 2^63.
void x87_math_sincos(extFloat80_t x, uint_fast8_t rounding, extFloat80_t *sin_out, extFloat80_t *cos_out);
extFloat80_t x87_math_tan(extFloat80_t x, uint_fast8_t rounding);
// atan(y / x) in the quadrant of (x, y), both finite and not both zero.
extFloat80_t x87_math_atan2(extFloat80_t y, extFloat80_t x, uint_fast8_t rounding);
// 2^x - 1, |x| <= 1 (beyond, what the series gives).
extFloat80_t x87_math_exp2m1(extFloat80_t x, uint_fast8_t rounding);
// y * log2(x), x > 0 finite, y finite.
extFloat80_t x87_math_ylog2x(extFloat80_t y, extFloat80_t x, uint_fast8_t rounding);
// y * log2(1 + x), |x| < 1 - sqrt(2)/2 (beyond, what the series gives), y finite.
extFloat80_t x87_math_ylog2xp1(extFloat80_t y, extFloat80_t x, uint_fast8_t rounding);

#endif

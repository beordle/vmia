// The floating point x86-64-v3 adds (runtime/arch/x86_64/sse.c: x86_sse_fma, x86_sse_half_to_single,
// x86_sse_single_to_half, which the IR's FMA3 and F16C instructions run on each element) against
// this CPU's VFMADD231SS/SD, VFMSUB231SS/SD, VFNMADD231SS/SD, VFNMSUB231SS/SD, VCVTPS2PH (each of
// its eight rounding immediates) and VCVTPH2PS: result and MXCSR's flags bit for bit, under each
// of MXCSR's four rounding directions with and without DAZ and FTZ. The operands are mostly hard
// cases: products whose exact value is a hair from a rounding boundary of the sum (the addend
// the product rounded, then nudged by a few units of the last place, both signs), sums that
// cancel, results that are tiny (underflow, FTZ) or overflow, NaNs with payloads (which one comes
// back), infinities, zeros of both signs, denormals; VCVTPH2PS every binary16. Skipped, and said
// so, on a CPU without FMA and F16C. The instructions in context (the 132/213/231 orders, packed
// forms, VEX encodings) are test_ir_diff.c's.
//
// FMA_ROUNDS sets the number of random cases of each kind (default 2000000).

#include "check.h"
#include "arch/x86_64/sse_internal.h"

#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rng = 0x9e3779b97f4a7c15u;
static uint64_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

// ---- This CPU's ------------------------------------------------------------------------------

#define FMA_NATIVE(name, insn, suffix, type, move)                                                                    \
    __attribute__((target("fma"))) static type name(type a, type b, type c, uint32_t *mx) {                          \
        uint32_t m = *mx;                                                                                             \
        __asm__ volatile("ldmxcsr %[m]\n\t" insn suffix " %[b], %[a], %[c]\n\tstmxcsr %[m]\n\t"                      \
                         : [c] "+x"(c), [m] "+m"(m)                                                                   \
                         : [a] "x"(a), [b] "x"(b));                                                                   \
        *mx = m;                                                                                                      \
        return c;                                                                                                     \
    }
typedef float v4 __attribute__((vector_size(16)));
typedef double v2 __attribute__((vector_size(16)));
// c = (+-)(a * b) (+-) c, rounded once
FMA_NATIVE(fmadd_ss, "vfmadd231", "ss", v4, 0)
FMA_NATIVE(fmsub_ss, "vfmsub231", "ss", v4, 0)
FMA_NATIVE(fnmadd_ss, "vfnmadd231", "ss", v4, 0)
FMA_NATIVE(fnmsub_ss, "vfnmsub231", "ss", v4, 0)
FMA_NATIVE(fmadd_sd, "vfmadd231", "sd", v2, 0)
FMA_NATIVE(fmsub_sd, "vfmsub231", "sd", v2, 0)
FMA_NATIVE(fnmadd_sd, "vfnmadd231", "sd", v2, 0)
FMA_NATIVE(fnmsub_sd, "vfnmsub231", "sd", v2, 0)

static uint64_t native_fma(unsigned n, unsigned kind, uint64_t a, uint64_t b, uint64_t c, uint32_t *mx) {
    if (n == 4) {
        v4 x = {0}, y = {0}, z = {0}, r;
        uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b, c32 = (uint32_t)c;
        memcpy(&x, &a32, 4), memcpy(&y, &b32, 4), memcpy(&z, &c32, 4);
        r = kind == 0 ? fmadd_ss(x, y, z, mx) : kind == 1 ? fmsub_ss(x, y, z, mx) : kind == 2 ? fnmadd_ss(x, y, z, mx) : fnmsub_ss(x, y, z, mx);
        uint32_t out;
        memcpy(&out, &r, 4);
        return out;
    }
    v2 x = {0}, y = {0}, z = {0}, r;
    memcpy(&x, &a, 8), memcpy(&y, &b, 8), memcpy(&z, &c, 8);
    r = kind == 0 ? fmadd_sd(x, y, z, mx) : kind == 1 ? fmsub_sd(x, y, z, mx) : kind == 2 ? fnmadd_sd(x, y, z, mx) : fnmsub_sd(x, y, z, mx);
    uint64_t out;
    memcpy(&out, &r, 8);
    return out;
}

#define CVTPS2PH(imm)                                                                                                 \
    case imm:                                                                                                         \
        __asm__ volatile("ldmxcsr %[m]\n\tvcvtps2ph $" #imm ", %[x], %[r]\n\tstmxcsr %[m]\n\t"                       \
                         : [r] "=x"(r), [m] "+m"(m)                                                                   \
                         : [x] "x"(x));                                                                               \
        break;
__attribute__((target("f16c"))) static uint16_t native_single_to_half(uint32_t f, unsigned imm, uint32_t *mx) {
    v4 x = {0}, r;
    memcpy(&x, &f, 4);
    uint32_t m = *mx;
    switch (imm) {
        CVTPS2PH(0) CVTPS2PH(1) CVTPS2PH(2) CVTPS2PH(3) CVTPS2PH(4) CVTPS2PH(5) CVTPS2PH(6) CVTPS2PH(7)
    default: return 0;
    }
    *mx = m;
    uint16_t h;
    memcpy(&h, &r, 2);
    return h;
}

__attribute__((target("f16c"))) static uint32_t native_half_to_single(uint16_t h, uint32_t *mx) {
    v4 x = {0}, r;
    memcpy(&x, &h, 2);
    uint32_t m = *mx;
    __asm__ volatile("ldmxcsr %[m]\n\tvcvtph2ps %[x], %[r]\n\tstmxcsr %[m]\n\t" : [r] "=x"(r), [m] "+m"(m) : [x] "x"(x));
    *mx = m;
    uint32_t f;
    memcpy(&f, &r, 4);
    return f;
}

// ---- Operands --------------------------------------------------------------------------------

static uint64_t sign(unsigned n) { return n == 8 ? UINT64_C(1) << 63 : UINT64_C(1) << 31; }
static unsigned mant_bits(unsigned n) { return n == 8 ? 52 : 23; }
static uint64_t exp_max(unsigned n) { return n == 8 ? 0x7ff : 0xff; }
static uint64_t make(unsigned n, uint64_t s, uint64_t e, uint64_t m) {
    return (s ? sign(n) : 0) | (e << mant_bits(n)) | (m & ((UINT64_C(1) << mant_bits(n)) - 1));
}

// A value of one of the classes, or anything.
static uint64_t special(unsigned n) {
    uint64_t r = rnd(), s = r & 1, m = rnd();
    switch ((r >> 1) % 10) {
    case 0: return make(n, s, 0, 0);                              // zero
    case 1: return make(n, s, exp_max(n), 0);                     // infinity
    case 2: return make(n, s, exp_max(n), m | 1);                 // NaN (signaling or quiet), any payload
    case 3: return make(n, s, 0, m);                              // denormal
    case 4: return make(n, s, 1, m);                              // smallest normals
    case 5: return make(n, s, exp_max(n) - 1, m);                 // largest
    case 6: return make(n, s, (exp_max(n) >> 1) + (rnd() % 8), m); // around 1
    default: return n == 8 ? rnd() : rnd() & 0xffffffffu;
    }
}

// A product near a boundary of the sum: a and b about 1 (or scaled to the extremes), c the product
// rounded, negated now and then, nudged by a few units in the last place.
static void hard(unsigned n, uint64_t *a, uint64_t *b, uint64_t *c) {
    unsigned bias = (unsigned)(exp_max(n) >> 1);
    int scale = 0;
    switch (rnd() % 4) {
    case 0: scale = 0; break;
    case 1: scale = -(int)bias + 2 + (int)(rnd() % 30); break; // tiny products: underflow, denormal sums
    case 2: scale = (int)bias - 2 - (int)(rnd() % 4); break;   // overflow
    default: scale = (int)(rnd() % 40) - 20; break;
    }
    uint64_t ea = (uint64_t)((int)bias + scale / 2), eb = (uint64_t)((int)bias + scale - scale / 2);
    *a = make(n, rnd() & 1, ea, rnd());
    *b = make(n, rnd() & 1, eb, rnd());
    // the product rounded to nearest, in the host's own arithmetic (only a starting point)
    uint64_t p;
    if (n == 8) {
        double x, y, z;
        memcpy(&x, a, 8), memcpy(&y, b, 8);
        z = x * y;
        memcpy(&p, &z, 8);
    } else {
        float x, y, z;
        uint32_t a32 = (uint32_t)*a, b32 = (uint32_t)*b, z32;
        memcpy(&x, &a32, 4), memcpy(&y, &b32, 4);
        z = x * y;
        memcpy(&z32, &z, 4);
        p = z32;
    }
    int64_t ep = (int64_t)((p >> mant_bits(n)) & exp_max(n)), e;
    switch (rnd() % 4) {
    case 0: *c = p ^ sign(n); break;                     // cancels: the product's error is the result
    case 1: *c = (p ^ sign(n)) + (rnd() % 5) - 2; break; // nearly cancels
    case 2: // about half an ulp of the product: the sum's rounding is decided by the product's low bits
        e = ep - (int64_t)mant_bits(n) - 1 + (int64_t)(rnd() % 3);
        *c = make(n, rnd() & 1, e < 0 ? 0 : (uint64_t)e, rnd());
        break;
    default:
        e = ep - (int64_t)(rnd() % (2 * mant_bits(n)));
        *c = make(n, rnd() & 1, e < 0 ? 0 : (uint64_t)e, rnd());
        break;
    }
    if (n == 4) *c &= 0xffffffffu;
}

// ---- Comparing -------------------------------------------------------------------------------

static unsigned failures;
static unsigned double_rounding; // binary64 cases where rounding the product first gives another result

static void check_fma(unsigned n, unsigned kind, uint64_t a, uint64_t b, uint64_t c, uint32_t mx) {
    uint32_t native_mx = mx;
    uint64_t want = native_fma(n, kind, a, b, c, &native_mx);
    X86SseFp fp = {mx, 0, 0};
    // VFMADD231: c = a * b + c; FMSUB: a * b - c; FNMADD: -(a * b) + c; FNMSUB: -(a * b) - c
    uint64_t got = x86_sse_fma(&fp, a, b, c, n, kind >= 2, kind == 1 || kind == 3);
    uint32_t got_mx = mx | fp.flags;
    if (n == 8 && kind == 0 && !(mx & 0x6000)) { // what rounding twice gives, to nearest (the host's C)
        double x, y, z;
        memcpy(&x, &a, 8), memcpy(&y, &b, 8), memcpy(&z, &c, 8);
        volatile double product = x * y;
        double twice = product + z;
        uint64_t bits;
        memcpy(&bits, &twice, 8);
        if (bits != want && twice == twice) ++double_rounding;
    }
    if (got == want && got_mx == native_mx) return;
    if (++failures <= 30)
        printf("%s%s mxcsr %#x: %#llx * %#llx, %#llx: %#llx flags %#x, this CPU %#llx flags %#x\n",
               (const char *[]){"vfmadd", "vfmsub", "vfnmadd", "vfnmsub"}[kind], n == 8 ? "sd" : "ss", mx,
               (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)got, got_mx & 0x3f,
               (unsigned long long)want, native_mx & 0x3f);
}

// MXCSR: a rounding direction, DAZ and FTZ, every exception masked, no flag set
static uint32_t random_mxcsr(void) {
    return 0x1f80 | (uint32_t)(rnd() % 4) << 13 | (rnd() % 2 ? 0x40u : 0) | (rnd() % 2 ? 0x8000u : 0);
}

int main(void) {
    unsigned a, b, c, d;
    __cpuid(1, a, b, c, d);
    uint32_t lo = 0, hi = 0;
    int os_avx = (c & (1u << 27)) != 0;
    if (os_avx) __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if (!(c & (1u << 12)) || !(c & (1u << 29)) || !os_avx || (lo & 6) != 6) {
        printf("skipped: this CPU has no FMA or F16C (or the system no AVX state)\n");
        return check_result();
    }
    (void)hi;
    const char *text = getenv("FMA_ROUNDS");
    unsigned rounds = text ? (unsigned)strtoul(text, NULL, 0) : 2000000;
    unsigned fma_runs = 0;
    for (unsigned n = 4; n <= 8; n += 4)
        for (unsigned i = 0; i < rounds; ++i) {
            uint64_t x, y, z;
            if (i % 4 == 0) x = special(n), y = special(n), z = special(n);
            else hard(n, &x, &y, &z);
            check_fma(n, (unsigned)(rnd() % 4), x, y, z, random_mxcsr());
            ++fma_runs;
        }
    // VCVTPS2PH: random singles, singles near the halves' rounding boundaries, every immediate
    unsigned half_runs = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        uint32_t f;
        switch (i % 4) {
        case 0: f = (uint32_t)special(4); break;
        case 1: f = (uint32_t)rnd(); break;
        default: // a binary16 (any exponent, normal or not) widened, then nudged around half its ulp
            f = (uint32_t)(rnd() & 0x80000000u) | (uint32_t)((112 - 12 + rnd() % 45) << 23) | (uint32_t)(rnd() & 0x7fe000u);
            f += (uint32_t)(0x1000 - 2 + rnd() % 5) * (uint32_t)(rnd() % 2);
            break;
        }
        uint32_t mx = random_mxcsr(), native_mx = mx;
        unsigned imm = (unsigned)(rnd() % 8);
        uint16_t want = native_single_to_half(f, imm, &native_mx);
        X86SseFp fp = {mx, 0, 0};
        uint16_t got = x86_sse_single_to_half(&fp, f, imm & 4 ? (mx >> 13) & 3 : imm & 3);
        ++half_runs;
        if (got == want && (mx | fp.flags) == native_mx) continue;
        if (++failures <= 30)
            printf("vcvtps2ph $%u mxcsr %#x: %#x: %#x flags %#x, this CPU %#x flags %#x\n", imm, mx, f, got, (mx | fp.flags) & 0x3f,
                   want, native_mx & 0x3f);
    }
    // VCVTPH2PS: every binary16, with and without DAZ and FTZ
    for (unsigned h = 0; h < 0x10000; ++h)
        for (unsigned k = 0; k < 4; ++k) {
            uint32_t mx = 0x1f80 | (k & 1 ? 0x40u : 0) | (k & 2 ? 0x8000u : 0), native_mx = mx;
            uint32_t want = native_half_to_single((uint16_t)h, &native_mx);
            X86SseFp fp = {mx, 0, 0};
            uint32_t got = x86_sse_half_to_single(&fp, (uint16_t)h);
            ++half_runs;
            if (got == want && (mx | fp.flags) == native_mx) continue;
            if (++failures <= 30)
                printf("vcvtph2ps mxcsr %#x: %#x: %#x flags %#x, this CPU %#x flags %#x\n", mx, h, got, (mx | fp.flags) & 0x3f, want,
                       native_mx & 0x3f);
        }
    printf("%u FMA (ss, sd; madd, msub, nmadd, nmsub) and %u F16C conversions against this CPU: %u differ\n", fma_runs,
           half_runs, failures);
    printf("%u of the binary64 VFMADD cases rounded to nearest round otherwise when the product is rounded first\n",
           double_rounding);
    if (failures) ++check_failures;
    return check_result();
}

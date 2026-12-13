// SSE floating point against the CPU (runtime/refactor/37-ir.md, section 5): every scalar and packed
// operation of SSE to SSE4.1 that computes on floats, on special values (signed zeros, denormals,
// the smallest normal, the largest finite, infinities, quiet and signaling NaNs with payloads,
// values whose results are inexact, overflow or underflow, the integers at the conversions' edges)
// under MXCSR settings with every exception masked: each rounding direction, FTZ, DAZ, the sticky
// flags clear and already set. Each operation's results, MXCSR afterwards (with its exception
// flags) and RFLAGS where it sets them go into one hash per instruction. Run natively, the output
// is what the CPU does; a translator's must be the same (tests/linux/run.sh, tests/wasm/run.sh).
//
//   sse_float [-v]   -v: every case, one a line, instead of the hashes
//
// Unmasked exceptions (#XM, SIGFPE) and RCPPS, RSQRTPS, RCPSS, RSQRTSS (approximations of the CPU's
// own) are not here: the IR does not model them (37-ir.md, section 5).

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t lo, hi;
} V;

static int verbose;
static uint64_t hash, total;

static void mix(uint64_t x) {
    for (int i = 0; i < 8; ++i) {
        hash ^= (x >> (8 * i)) & 0xff;
        hash *= UINT64_C(0x100000001b3);
    }
}

static const uint32_t configs[] = {
    0x1f80, // the default: nearest, no flags
    0x1fa0, // PE already set
    0x1fbf, // every flag already set
    0x3f80, // down
    0x5f80, // up
    0x7f80, // toward zero
    0x9f80, // FTZ
    0x1fc0, // DAZ
    0x9fc0, // FTZ and DAZ
    0xffe0, // toward zero, FTZ, DAZ, PE set
};
enum { NCONFIGS = sizeof configs / sizeof configs[0] };

static const uint64_t doubles[] = {
    0, UINT64_C(0x8000000000000000), // +0, -0
    1, UINT64_C(0x800fffffffffffff), // denormals
    UINT64_C(0x0010000000000000), UINT64_C(0x8010000000000000), UINT64_C(0x0010000000000001), // around DBL_MIN
    UINT64_C(0x3ff0000000000000), UINT64_C(0xbff0000000000000), UINT64_C(0x3ff8000000000000), // 1, -1, 1.5
    UINT64_C(0x4008000000000000), UINT64_C(0x3fb999999999999a), UINT64_C(0x3ff0000000000001), // 3, 0.1, 1+ulp
    UINT64_C(0x7e37e43c8800759c), UINT64_C(0x81a56e1fc2f8f359), // 1e300, -1e-300
    UINT64_C(0x7fefffffffffffff), UINT64_C(0xffefffffffffffff), // +-DBL_MAX
    UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000), // +-inf
    UINT64_C(0x7ff8000000000000), UINT64_C(0xfff8000000000000), UINT64_C(0x7ff8000000001234), // quiet NaNs
    UINT64_C(0x7ff0000000000001), UINT64_C(0xfff4000000000005), // signaling NaNs
    UINT64_C(0x4340000000000000), UINT64_C(0x43e0000000000000), UINT64_C(0xc3e0000000000000), // 2^53, 2^63, -2^63
    UINT64_C(0x41e0000000000000), UINT64_C(0xc1e0000000100000), UINT64_C(0x41dfffffffe00000), // 2^31, -2^31-.5, 2^31-1
    UINT64_C(0x3fe0000000000000), UINT64_C(0x4004000000000000), UINT64_C(0xc004000000000000), // .5, 2.5, -2.5
    UINT64_C(0x1ff0000000000000), UINT64_C(0x5ff0000000000000), // 2^-512, 2^512: products under and over
    UINT64_C(0x381fffffe0000000), UINT64_C(0x47efffffe0000000), // around FLT_MIN and FLT_MAX
    // Their product is tiny but rounds to DBL_MIN: an underflow with a normal result.
    UINT64_C(0x20000000020f4240), UINT64_C(0x1ffffffffbe17b80),
};
enum { ND = sizeof doubles / sizeof doubles[0] };

static const uint32_t floats[] = {
    0, 0x80000000u, 1, 0x807fffffu, 0x00800000u, 0x80800000u, 0x00800001u, 0x3f800000u, 0xbf800000u, 0x3fc00000u,
    0x40400000u, 0x3dcccccdu, 0x3f800001u, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7fc00000u,
    0xffc00000u, 0x7fc01234u, 0x7f800001u, 0xffa00005u, 0x4b800000u, 0x5f000000u, 0xdf000000u, 0x4f000000u,
    0xcf000000u, 0x3f000000u, 0x40200000u, 0xc0200000u, 0x1f800000u, 0x5f800000u,
    0x20000708u, 0x1ffff1f0u, // their product is tiny but rounds to FLT_MIN
};
enum { NF = sizeof floats / sizeof floats[0] };

static const int64_t ints[] = {
    0, 1, -1, 7, -123456789, (1 << 24) + 1, (INT64_C(1) << 53) + 1, INT32_MIN, INT32_MAX, INT64_MIN, INT64_MAX,
    -98765432101234, INT64_C(0x7fffffffffffffc1),
};
enum { NI = sizeof ints / sizeof ints[0] };

// ---- The operations ---------------------------------------------------------------------------------------
// Each: d op= s with MXCSR m loaded before and stored after, in one block of straight-line code.

typedef void Op(V *d, const V *s, uint32_t *m, uint64_t *r);

#define LDM "ldmxcsr %[m]\n movdqu %[d], %%xmm0\n movdqu %[s], %%xmm1\n "
#define STM "\n movdqu %%xmm0, %[d]\n stmxcsr %[m]"
#define OUTS [d] "+m"(*d), [m] "+m"(*m)
#define INS [s] "m"(*s)
#define REG(fn, insn)                                                                              \
    static void fn(V *d, const V *s, uint32_t *m, uint64_t *r) {                                    \
        (void)r;                                                                                   \
        __asm__ volatile(LDM insn " %%xmm1, %%xmm0" STM : OUTS : INS : "xmm0", "xmm1");            \
    }
#define MEM(fn, insn, type)                                                                        \
    static void fn(V *d, const V *s, uint32_t *m, uint64_t *r) {                                    \
        (void)r;                                                                                   \
        __asm__ volatile("ldmxcsr %[m]\n movdqu %[d], %%xmm0\n " insn " %[x], %%xmm0" STM          \
                         : OUTS : [x] "m"(*(const type *)s) : "xmm0");                             \
    }
#define IMM(fn, insn, imm)                                                                         \
    static void fn(V *d, const V *s, uint32_t *m, uint64_t *r) {                                    \
        (void)r;                                                                                   \
        __asm__ volatile(LDM insn " $" #imm ", %%xmm1, %%xmm0" STM : OUTS : INS : "xmm0", "xmm1"); \
    }
#define FLAGS(fn, insn)                                                                            \
    static void fn(V *d, const V *s, uint32_t *m, uint64_t *r) {                                    \
        uint64_t f;                                                                                \
        __asm__ volatile(LDM "xor %%eax, %%eax\n sahf\n " insn " %%xmm1, %%xmm0\n lahf\n seto %%al" STM \
                         : OUTS, "=a"(f) : INS : "xmm0", "xmm1", "cc");                            \
        *r = (f >> 8 & 0xd5) | (f & 1) << 11;                                                      \
    }
#define TOINT(fn, insn, reg)                                                                       \
    static void fn(V *d, const V *s, uint32_t *m, uint64_t *r) {                                    \
        uint64_t v = 0x5555555555555555;                                                            \
        __asm__ volatile(LDM insn " %%xmm1, %" reg "[v]" STM : OUTS, [v] "+r"(v) : INS : "xmm0", "xmm1"); \
        *r = v;                                                                                    \
    }
#define FROMINT(fn, insn, reg)                                                                     \
    static void fn(V *d, const V *s, uint32_t *m, uint64_t *r) {                                    \
        (void)r;                                                                                   \
        __asm__ volatile("ldmxcsr %[m]\n movdqu %[d], %%xmm0\n " insn " %" reg "[x], %%xmm0" STM   \
                         : OUTS : [x] "r"(s->lo) : "xmm0");                                        \
    }

// clang-format off
#define TWO(X)                                                                                     \
    X(addsd) X(subsd) X(mulsd) X(divsd) X(minsd) X(maxsd) X(sqrtsd)                                \
    X(addss) X(subss) X(mulss) X(divss) X(minss) X(maxss) X(sqrtss)                                \
    X(addpd) X(subpd) X(mulpd) X(divpd) X(minpd) X(maxpd) X(sqrtpd) X(haddpd) X(hsubpd) X(addsubpd) \
    X(addps) X(subps) X(mulps) X(divps) X(minps) X(maxps) X(sqrtps) X(haddps) X(hsubps) X(addsubps) \
    X(cvtsd2ss) X(cvtss2sd) X(cvtpd2ps) X(cvtps2pd) X(cvtpd2dq) X(cvttpd2dq) X(cvtdq2pd) X(cvtdq2ps) \
    X(cvtps2dq) X(cvttps2dq)                                                                       \
    X(andpd) X(andnpd) X(orpd) X(xorpd) X(andps) X(xorps) X(movsd) X(movss) X(movapd) X(unpcklpd)  \
    X(movq) X(movhlps) X(movlhps) X(unpcklps) X(unpckhpd)
// clang-format on
#define DEF_REG(name) REG(op_##name, #name)
TWO(DEF_REG)

MEM(op_addsd_m, "addsd", uint64_t)
MEM(op_mulsd_m, "mulsd", uint64_t)
MEM(op_divss_m, "divss", uint32_t)
MEM(op_sqrtsd_m, "sqrtsd", uint64_t)
MEM(op_movsd_m, "movsd", uint64_t)
MEM(op_movss_m, "movss", uint32_t)
MEM(op_cvtss2sd_m, "cvtss2sd", uint32_t)
MEM(op_cvtsd2ss_m, "cvtsd2ss", uint64_t)
MEM(op_maxsd_m, "maxsd", uint64_t)
MEM(op_movq_m, "movq", uint64_t)
MEM(op_movhpd_m, "movhpd", uint64_t)
MEM(op_movlpd_m, "movlpd", uint64_t)

#define CMPS(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)
#define DEF_CMP(p) IMM(op_cmpsd_##p, "cmpsd", p) IMM(op_cmpss_##p, "cmpss", p) IMM(op_cmppd_##p, "cmppd", p) IMM(op_cmpps_##p, "cmpps", p)
CMPS(DEF_CMP)
#define ROUNDS(X) X(0) X(1) X(2) X(3) X(4) X(8) X(9) X(12)
#define DEF_ROUND(p) IMM(op_roundsd_##p, "roundsd", p) IMM(op_roundss_##p, "roundss", p) IMM(op_roundpd_##p, "roundpd", p) IMM(op_roundps_##p, "roundps", p)
ROUNDS(DEF_ROUND)
IMM(op_dppd, "dppd", 0x33)
IMM(op_dpps, "dpps", 0xf1)

FLAGS(op_ucomisd, "ucomisd")
FLAGS(op_comisd, "comisd")
FLAGS(op_ucomiss, "ucomiss")
FLAGS(op_comiss, "comiss")

TOINT(op_cvtsd2si32, "cvtsd2si", "k")
TOINT(op_cvtsd2si64, "cvtsd2si", "q")
TOINT(op_cvttsd2si32, "cvttsd2si", "k")
TOINT(op_cvttsd2si64, "cvttsd2si", "q")
TOINT(op_cvtss2si32, "cvtss2si", "k")
TOINT(op_cvtss2si64, "cvtss2si", "q")
TOINT(op_cvttss2si32, "cvttss2si", "k")
TOINT(op_cvttss2si64, "cvttss2si", "q")
FROMINT(op_cvtsi2sd32, "cvtsi2sdl", "k")
FROMINT(op_cvtsi2sd64, "cvtsi2sdq", "q")
FROMINT(op_cvtsi2ss32, "cvtsi2ssl", "k")
FROMINT(op_cvtsi2ss64, "cvtsi2ssq", "q")

// A block of several: the flags of one are the next one's starting point, the fast path's guard
// sees what the earlier instructions left.
static void op_chain(V *d, const V *s, uint32_t *m, uint64_t *r) {
    (void)r;
    __asm__ volatile(LDM "addsd %%xmm1, %%xmm0\n mulsd %%xmm1, %%xmm0\n movapd %%xmm0, %%xmm2\n"
                         " divsd %%xmm1, %%xmm2\n subsd %%xmm2, %%xmm0\n sqrtsd %%xmm0, %%xmm0\n"
                         " cvtsd2ss %%xmm0, %%xmm0\n cvtss2sd %%xmm0, %%xmm0\n maxsd %%xmm1, %%xmm0" STM
                     : OUTS : INS : "xmm0", "xmm1", "xmm2");
}
static void op_chain_ss(V *d, const V *s, uint32_t *m, uint64_t *r) {
    __asm__ volatile(LDM "mulss %%xmm1, %%xmm0\n addss %%xmm1, %%xmm0\n ucomiss %%xmm1, %%xmm0\n"
                         " lahf\n seto %%al\n movzwl %%ax, %%ecx\n divss %%xmm1, %%xmm0\n cvttss2si %%xmm0, %%eax\n"
                         " cvtsi2ss %%eax, %%xmm1\n subss %%xmm1, %%xmm0" STM
                     : OUTS, "=c"(*r) : INS : "xmm0", "xmm1", "rax", "cc");
    *r = (*r >> 8 & 0xd5) | (*r & 1) << 11;
}

// ---- Running them --------------------------------------------------------------------------------------

enum { K_D, K_F, K_I }; // the inputs: doubles, floats, integers

typedef struct {
    const char *name;
    Op *fn;
    int kind;
} Case;

#define CASE(name, kind) {#name, op_##name, kind},
#define CASE_D(name) CASE(name, K_D)
#define CASE_F(name) CASE(name, K_F)
#define CMP_CASES(p) {"cmpsd" #p, op_cmpsd_##p, K_D}, {"cmpss" #p, op_cmpss_##p, K_F}, \
    {"cmppd" #p, op_cmppd_##p, K_D}, {"cmpps" #p, op_cmpps_##p, K_F},
#define ROUND_CASES(p) {"roundsd" #p, op_roundsd_##p, K_D}, {"roundss" #p, op_roundss_##p, K_F}, \
    {"roundpd" #p, op_roundpd_##p, K_D}, {"roundps" #p, op_roundps_##p, K_F},

static const Case cases[] = {
    CASE_D(addsd) CASE_D(subsd) CASE_D(mulsd) CASE_D(divsd) CASE_D(minsd) CASE_D(maxsd) CASE_D(sqrtsd)
    CASE_F(addss) CASE_F(subss) CASE_F(mulss) CASE_F(divss) CASE_F(minss) CASE_F(maxss) CASE_F(sqrtss)
    CASE_D(addpd) CASE_D(subpd) CASE_D(mulpd) CASE_D(divpd) CASE_D(minpd) CASE_D(maxpd) CASE_D(sqrtpd)
    CASE_D(haddpd) CASE_D(hsubpd) CASE_D(addsubpd)
    CASE_F(addps) CASE_F(subps) CASE_F(mulps) CASE_F(divps) CASE_F(minps) CASE_F(maxps) CASE_F(sqrtps)
    CASE_F(haddps) CASE_F(hsubps) CASE_F(addsubps)
    CASE_D(cvtsd2ss) CASE_F(cvtss2sd) CASE_D(cvtpd2ps) CASE_F(cvtps2pd) CASE_D(cvtpd2dq) CASE_D(cvttpd2dq)
    CASE(cvtdq2pd, K_I) CASE(cvtdq2ps, K_I) CASE_F(cvtps2dq) CASE_F(cvttps2dq)
    CASE_D(andpd) CASE_D(andnpd) CASE_D(orpd) CASE_D(xorpd) CASE_F(andps) CASE_F(xorps) CASE_D(movsd)
    CASE_F(movss) CASE_D(movapd) CASE_D(unpcklpd) CASE_D(movq) CASE_D(movhlps) CASE_D(movlhps) CASE_F(unpcklps)
    CASE_D(unpckhpd)
    CASE_D(addsd_m) CASE_D(mulsd_m) CASE_F(divss_m) CASE_D(sqrtsd_m) CASE_D(movsd_m) CASE_F(movss_m)
    CASE_F(cvtss2sd_m) CASE_D(cvtsd2ss_m) CASE_D(maxsd_m) CASE_D(movq_m) CASE_D(movhpd_m) CASE_D(movlpd_m)
    CMPS(CMP_CASES)
    ROUNDS(ROUND_CASES)
    CASE_D(dppd) CASE_F(dpps)
    CASE_D(ucomisd) CASE_D(comisd) CASE_F(ucomiss) CASE_F(comiss)
    CASE_D(cvtsd2si32) CASE_D(cvtsd2si64) CASE_D(cvttsd2si32) CASE_D(cvttsd2si64)
    CASE_F(cvtss2si32) CASE_F(cvtss2si64) CASE_F(cvttss2si32) CASE_F(cvttss2si64)
    CASE(cvtsi2sd32, K_I) CASE(cvtsi2sd64, K_I) CASE(cvtsi2ss32, K_I) CASE(cvtsi2ss64, K_I)
    CASE_D(chain) CASE_F(chain_ss)
};

static uint64_t input(int kind, unsigned i) {
    switch (kind) {
    case K_D: return doubles[i % ND];
    case K_F: return floats[i % NF] | (uint64_t)floats[(i * 7 + 3) % NF] << 32;
    default: return (uint64_t)ints[i % NI];
    }
}
static unsigned count(int kind) { return kind == K_D ? ND : kind == K_F ? NF : NI; }

// Which NaN DPPS and DPPD return when lanes hold several is the vendor's (Intel's and AMD's orders
// of the sums differ, refactor/37-ir.md 11.6), and a guest keeps its vendor whatever CPU it runs on
// (a WebAssembly guest's is Intel's): here every NaN lane counts as one NaN, so the answers agree
// between vendors; tests/arch/x86_64/test_ir_vendor.c checks each vendor's choice.
static void canonical_nans(V *d, int kind) {
    uint64_t *lanes[2] = {&d->lo, &d->hi};
    for (int i = 0; i < 2; ++i) {
        if (kind == K_D) {
            if ((*lanes[i] & UINT64_C(0x7ff0000000000000)) == UINT64_C(0x7ff0000000000000) &&
                (*lanes[i] & UINT64_C(0x000fffffffffffff)))
                *lanes[i] = UINT64_C(0x7ff8000000000000);
        } else {
            for (int half = 0; half < 64; half += 32) {
                uint32_t f = (uint32_t)(*lanes[i] >> half);
                if ((f & 0x7f800000u) == 0x7f800000u && (f & 0x007fffffu))
                    *lanes[i] = (*lanes[i] & ~(UINT64_C(0xffffffff) << half)) | (uint64_t)0x7fc00000u << half;
            }
        }
    }
}

static void run(const Case *c) {
    hash = UINT64_C(0xcbf29ce484222325);
    unsigned n = count(c->kind);
    for (unsigned k = 0; k < NCONFIGS; ++k)
        for (unsigned i = 0; i < n; ++i)
            for (unsigned j = 0; j < n; ++j) {
                // Lane 0 is (i, j); the others are other pairs, so that packed lanes differ.
                V d = {input(c->kind, i), input(c->kind, j + 5)}, s = {input(c->kind, j), input(c->kind, i + 11)};
                if (c->kind == K_I) d.hi = UINT64_C(0x0123456789abcdef);
                uint32_t m = configs[k];
                uint64_t r = 0;
                V before = d;
                c->fn(&d, &s, &m, &r);
                if (c->fn == op_dpps || c->fn == op_dppd) canonical_nans(&d, c->kind);
                mix(d.lo), mix(d.hi), mix(m), mix(r);
                if (verbose)
                    printf("%s %04x %016llx:%016llx %016llx:%016llx -> %016llx:%016llx %08x %016llx\n", c->name,
                           configs[k], (unsigned long long)before.hi, (unsigned long long)before.lo,
                           (unsigned long long)s.hi, (unsigned long long)s.lo, (unsigned long long)d.hi,
                           (unsigned long long)d.lo, m, (unsigned long long)r);
            }
    if (!verbose) printf("%-12s %016llx\n", c->name, (unsigned long long)hash);
    total = total * 31 + hash;
}

int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    const char *only = argc > 2 ? argv[2] : NULL;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i)
        if (!only || !strcmp(only, cases[i].name)) run(&cases[i]);
    if (!verbose) printf("total %016llx\n", (unsigned long long)total);
    return 0;
}

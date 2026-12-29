// The x87's everyday arithmetic (runtime/arch/x86_64/x87.c, arith_normal, store_normal) against the
// CPU's own: add, subtract, multiply, load and store of normal numbers, in every rounding direction
// and precision, with operands made for what is delicate there: carries out of the top, long
// cancellations, ties, operands more than a significand apart, and results at the ends of a
// format's range, where SoftFloat takes over. test_ir_diff.c compares whole blocks of every x87
// instruction; its random operands seldom meet these.
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/x87.h"

#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t seed = 0x9e3779b97f4a7c15u;
static uint64_t next(void) {
    seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
    return seed * 0x2545f4914f6cdd1du;
}

typedef struct {
    uint64_t sig;
    uint16_t exp;
    uint16_t zero[3];
} Ext;

static uint64_t significand(void) {
    uint64_t v = next();
    switch (next() % 7) {
    case 0: v = 0; break;                              // a power of two
    case 1: v = ~UINT64_C(0); break;                   // the one before the next
    case 2: v &= ~UINT64_C(0) << (next() % 63); break; // few bits: ties and exact results
    case 3: v |= ~UINT64_C(0) >> (next() % 63); break;
    case 4: v = UINT64_C(1) << (next() % 63); break;
    case 5: v = 0 - (UINT64_C(1) << (next() % 63)); break;
    default: break;
    }
    return v | UINT64_C(1) << 63;
}

static Ext operand(void) {
    static const int around[] = {0x3fff, 0x3fff, 0x3fff, 0x3fff - 0x7f, 0x3fff + 0x7f, 0x3fff - 0x3ff, 0x3fff + 0x3ff, 3, 0x7ffc};
    int exp = around[next() % 9] + (int)(next() % 5) - 2;
    if (exp > 0x7ffe) exp = 0x7ffe;
    return (Ext){significand(), (uint16_t)(exp | (next() & 1) << 15), {0}};
}

// One of a's own size, near enough to cancel, or a chosen distance away.
static Ext partner(Ext a) {
    if (next() % 4 == 0) return operand();
    int exp = (a.exp & 0x7fff) + (int)(next() % 3 ? next() % 3 : next() % 135) * (next() & 1 ? 1 : -1);
    if (exp < 1 || exp > 0x7ffe) exp = a.exp & 0x7fff;
    uint64_t sig = next() % 3 ? significand() : (a.sig + (next() % 5) - 2) | UINT64_C(1) << 63;
    return (Ext){sig, (uint16_t)(exp | (next() & 1) << 15), {0}};
}

static X86CpuState state;

static uint64_t helper(const IrHelper *h, unsigned fop, int mem, uint64_t value) {
    return h->fn(&state, fop | (mem ? X86_X87_MEM : 0), 0, value);
}

static Ext top(void) {
    Ext v;
    memcpy(&v, state.fx + X86_FX_ST, sizeof v);
    return v;
}

static uint16_t fsw(void) {
    uint16_t v;
    memcpy(&v, state.fx + 2, 2);
    return v;
}

static void begin(uint16_t fcw) {
    x86_x87_init(state.fx);
    memcpy(state.fx, &fcw, 2);
}

static void load_ext(Ext v) { // FLD m80
    memcpy(state.scratch, &v, 10);
    helper(&x86_x87_helper, 0x300 | 5 << 3, 1, 0);
}

static int bad;
static void differs(const char *what, uint16_t fcw, Ext a, Ext b, Ext got, Ext want, unsigned got_sw, unsigned want_sw) {
    if (++bad <= 10)
        printf("%s fcw %04x: %04x.%016llx, %04x.%016llx gave %04x.%016llx (%04x), the CPU %04x.%016llx (%04x)\n", what, fcw,
               a.exp, (unsigned long long)a.sig, b.exp, (unsigned long long)b.sig, got.exp, (unsigned long long)got.sig, got_sw,
               want.exp, (unsigned long long)want.sig, want_sw);
}

// st(0) = a op b, and the status before anything else happens.
#define CPU(NAME)                                                                                                \
    static void cpu_##NAME(uint16_t fcw, const Ext *a, const Ext *b, Ext *r, uint16_t *sw) {                      \
        __asm__ volatile("fninit\n fldcw %2\n fldt %4\n fldt %3\n " #NAME " %%st(1), %%st\n fnstsw %1\n"          \
                         "fstpt %0\n fninit\n"                                                                    \
                         : "=m"(*r), "=m"(*sw) : "m"(fcw), "m"(*a), "m"(*b));                                     \
    }
CPU(fadd) CPU(fmul) CPU(fsub) CPU(fsubr) CPU(fdiv) CPU(fdivr)

int main(void) {
    static const struct {
        const char *name;
        unsigned reg;
        void (*cpu)(uint16_t, const Ext *, const Ext *, Ext *, uint16_t *);
    } ops[] = {{"fadd", 0, cpu_fadd}, {"fmul", 1, cpu_fmul}, {"fsub", 4, cpu_fsub}, {"fsubr", 5, cpu_fsubr}, {"fdiv", 6, cpu_fdiv}, {"fdivr", 7, cpu_fdivr}};
    static const unsigned precisions[] = {0, 2, 3};
    enum { ROUNDS = 1500000, SW = 0x3f | 0x40 | 0x200 }; // the exceptions, the stack fault, C1
    for (int n = 0; n < ROUNDS; ++n) {
        uint16_t fcw = (uint16_t)(0x7f | precisions[next() % 3] << 8 | (next() & 3) << 10), sw = 0;
        Ext a = operand(), b = partner(a), want = {0}, got;
        unsigned o = (unsigned)(next() % 6);
        ops[o].cpu(fcw, &a, &b, &want, &sw);
        begin(fcw);
        load_ext(b), load_ext(a);
        helper(&x86_x87_helper, ops[o].reg << 3 | 0xc1, 0, 0);
        got = top();
        if (memcmp(&got, &want, sizeof got) || ((fsw() ^ sw) & SW)) differs(ops[o].name, fcw, a, b, got, want, fsw() & SW, sw & SW);

        // the loads and the stores
        float f = 0, f2 = 0;
        double d = 0, d2 = 0;
        uint16_t sw32 = 0, sw64 = 0;
        __asm__ volatile("fninit\n fldcw %4\n fldt %5\n fsts %0\n fnstsw %1\n fnclex\n fstl %2\n fnstsw %3\n fninit\n"
                         : "=m"(f), "=m"(sw32), "=m"(d), "=m"(sw64) : "m"(fcw), "m"(a));
        begin(fcw);
        load_ext(a);
        CHECK(helper(&x86_x87_store_helper, 0x100 | 2 << 3, 1, 0) == 1);
        memcpy(&f2, state.scratch, 4);
        helper(&x86_x87_helper, 0x100 | 2 << 3, 1, 0);
        Ext none = {0};
        if (memcmp(&f, &f2, 4) || ((fsw() ^ sw32) & SW)) differs("fsts", fcw, a, none, none, none, fsw() & SW, sw32 & SW);
        begin(fcw);
        load_ext(a);
        CHECK(helper(&x86_x87_store_helper, 0x500 | 2 << 3, 1, 0) == 1);
        memcpy(&d2, state.scratch, 8);
        helper(&x86_x87_helper, 0x500 | 2 << 3, 1, 0);
        if (memcmp(&d, &d2, 8) || ((fsw() ^ sw64) & SW)) differs("fstl", fcw, a, none, none, none, fsw() & SW, sw64 & SW);

        uint32_t bits32 = (uint32_t)next();
        uint64_t bits64 = next();
        if (next() % 8 == 0) bits32 &= 0x80ffffff, bits64 &= UINT64_C(0x801fffffffffffff); // the smallest, and denormals
        if (((bits32 >> 23 & 0xff) == 0xff) || ((bits64 >> 52 & 0x7ff) == 0x7ff)) continue; // NaNs: test_ir_diff.c
        __asm__ volatile("fninit\n fldcw %3\n flds %2\n fnstsw %1\n fstpt %0\n fninit\n" : "=m"(want), "=m"(sw) : "m"(bits32), "m"(fcw));
        begin(fcw);
        helper(&x86_x87_helper, 0x100, 1, bits32);
        got = top();
        if (memcmp(&got, &want, sizeof got) || ((fsw() ^ sw) & SW)) differs("flds", fcw, a, none, got, want, fsw() & SW, sw & SW);
        __asm__ volatile("fninit\n fldcw %3\n fldl %2\n fnstsw %1\n fstpt %0\n fninit\n" : "=m"(want), "=m"(sw) : "m"(bits64), "m"(fcw));
        begin(fcw);
        helper(&x86_x87_helper, 0x500, 1, bits64);
        got = top();
        if (memcmp(&got, &want, sizeof got) || ((fsw() ^ sw) & SW)) differs("fldl", fcw, a, none, got, want, fsw() & SW, sw & SW);
    }
    CHECK(bad == 0);
    printf("x87 normal numbers: %d rounds of six operations, loads and stores as the CPU has them\n", ROUNDS);
    return 0;
}

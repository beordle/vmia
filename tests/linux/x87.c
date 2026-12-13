// The x87 as a guest sees it (refactor/37-ir.md, "x87"), on Linux first (the oracle) and then under
// the interpreter engine (--debug interp), which runs x87 instructions through the IR's helpers:
// - arithmetic, conversions and the transcendental functions in long double, to the last bit
//   where the result is exact and within an ulp where it is not;
// - the control word's rounding and precision;
// - an unmasked exception: the next waiting x87 instruction raises #MF, a SIGFPE whose si_code is
//   the exception's, whose si_addr is that instruction and whose frame holds the x87 state of
//   the moment (the status word with the exception, the stack); the handler starts with a clean
//   x87 (FNINIT's control word); sigreturn brings back the state of the frame, as the handler
//   changed it;
// - FNSTENV, FLDENV, FNSAVE, FRSTOR and FXSAVE, FXRSTOR keep the state across;
// - FNSTENV after an FLDS: FIP is the FLDS's address on every CPU, and on AMD's FOP is its opcode,
//   FDP its operand's address and FCS 0x33 (refactor/37-ir.md, 11.6); the same when a store
//   between them writes the page of the code that runs (which the shadow engine watches: the
//   store faults on the host, whose kernel's XSAVE drops an AMD CPU's pointers).
// Prints PASSED, or what differs and exits 1.

#define _GNU_SOURCE
#include <cpuid.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

static int failures;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAILED line %d: ", __LINE__);                                                  \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

static uint16_t fstcw(void) {
    uint16_t v;
    __asm__ volatile("fnstcw %0" : "=m"(v));
    return v;
}
static void fldcw(uint16_t v) { __asm__ volatile("fldcw %0" ::"m"(v)); }
static uint16_t fstsw(void) {
    uint16_t v;
    __asm__ volatile("fnstsw %0" : "=a"(v));
    return v;
}

typedef struct {
    uint64_t sig;
    uint16_t se;
} Bits;

static Bits bits(long double v) {
    Bits b;
    memcpy(&b.sig, &v, 8);
    memcpy(&b.se, (char *)&v + 8, 2);
    return b;
}

#define SAME(v, se_, sig_)                                                                         \
    do {                                                                                           \
        Bits b_ = bits(v);                                                                         \
        CHECK(b_.se == (se_) && b_.sig == (sig_), "%s: %04x:%016llx, want %04x:%016llx", #v, b_.se,  \
              (unsigned long long)b_.sig, (unsigned)(se_), (unsigned long long)(sig_));            \
    } while (0)

// Within an ulp of the 64-bit significand.
static void near(const char *what, long double v, uint16_t se, uint64_t sig) {
    Bits b = bits(v);
    uint64_t d = b.sig > sig ? b.sig - sig : sig - b.sig;
    CHECK(b.se == se && d <= 1, "%s: %04x:%016llx, want %04x:%016llx", what, b.se, (unsigned long long)b.sig, se,
          (unsigned long long)sig);
}

static void arithmetic(void) {
    volatile long double one = 1, three = 3, two = 2, ten = 10;
    long double third = one / three;
    SAME(third, 0x3ffd, 0xaaaaaaaaaaaaaaabull);
    long double root;
    __asm__("fsqrt" : "=t"(root) : "0"(two));
    SAME(root, 0x3fff, 0xb504f333f9de6484ull);
    int64_t i;
    __asm__ volatile("fistpll %0" : "=m"(i) : "t"(ten * three + one / two) : "st");
    CHECK(i == 30, "fistp %lld", (long long)i); // 30.5 to nearest even
    // Rounding toward zero, then single precision.
    uint16_t cw = fstcw();
    fldcw((uint16_t)(cw | 0xc00));
    third = one / three;
    SAME(third, 0x3ffd, 0xaaaaaaaaaaaaaaaaull);
    fldcw((uint16_t)((cw & ~0x300) | 0x000));
    third = one / three;
    SAME(third, 0x3ffd, 0xaaaaab0000000000ull);
    fldcw(cw);
    // FPREM: 10 mod 3; FSCALE; FXTRACT.
    long double r;
    __asm__("1: fprem\n fnstsw %%ax\n testb $4, %%ah\n jnz 1b" : "=t"(r) : "0"(ten), "u"(three) : "ax");
    SAME(r, 0x3fff, 0x8000000000000000ull);
    __asm__("fscale" : "=t"(r) : "0"(three), "u"(ten));
    SAME(r, 0x400a, 0xc000000000000000ull);
    long double m, e;
    __asm__("fxtract" : "=t"(m), "=u"(e) : "0"(ten));
    SAME(m, 0x3fff, 0xa000000000000000ull);
    SAME(e, 0x4000, 0xc000000000000000ull);
    // Constants and the transcendental functions.
    long double pi;
    __asm__("fldpi" : "=t"(pi));
    SAME(pi, 0x4000, 0xc90fdaa22168c235ull);
    long double s, c;
    __asm__("fsincos" : "=t"(c), "=u"(s) : "0"(one));
    near("sin 1", s, 0x3ffe, 0xd76aa47848677021ull);
    near("cos 1", c, 0x3ffe, 0x8a51407da8345c92ull);
    __asm__("fpatan" : "=t"(r) : "0"(one), "u"(one) : "st(1)");
    near("atan 1", r, 0x3ffe, 0xc90fdaa22168c235ull);
    __asm__("fyl2x" : "=t"(r) : "0"(ten), "u"(one) : "st(1)");
    near("log2 10", r, 0x4000, 0xd49a784bcd1b8afeull);
    long double half = 0.5L;
    __asm__("f2xm1" : "=t"(r) : "0"(half));
    near("2^0.5 - 1", r, 0x3ffd, 0xd413cccfe7799211ull);
    // Comparisons.
    unsigned char below;
    __asm__("fcomip %%st(1), %%st\n fstp %%st(0)\n setb %0" : "=r"(below) : "t"(one), "u"(two));
    CHECK(below == 1, "fcomip");
    __asm__ volatile("fninit");
}

static volatile int caught, handler_cw_clean;
static volatile uintptr_t caught_addr, caught_code;
static volatile uint16_t frame_swd, frame_cwd;
static volatile uint64_t frame_st0_sig;

static void on_fpe(int signal, siginfo_t *info, void *context) {
    (void)signal;
    ucontext_t *uc = context;
    ++caught;
    caught_code = (uintptr_t)info->si_code;
    caught_addr = (uintptr_t)info->si_addr;
    frame_swd = uc->uc_mcontext.fpregs->swd;
    frame_cwd = uc->uc_mcontext.fpregs->cwd;
    memcpy((void *)&frame_st0_sig, &uc->uc_mcontext.fpregs->_st[0], 8);
    handler_cw_clean = fstcw() == 0x37f;
    // Mask the exception and clear it in the frame: sigreturn brings that back.
    uc->uc_mcontext.fpregs->cwd |= 0x3f;
    uc->uc_mcontext.fpregs->swd &= (uint16_t)~0x80ff;
}

extern char x87_waiting[];

static void exception(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fpe;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGFPE, &sa, NULL);
    __asm__ volatile("fninit");
    fldcw((uint16_t)(0x37f & ~0x04)); // zero divide unmasked
    long double q;
    // 1 / 0: ZE, pending. The next waiting instruction faults; after the handler, it runs again,
    // with the exception masked and cleared in the frame.
    __asm__ volatile("fldz\n fld1\n fdiv %%st(1), %%st\n"
                     ".globl x87_waiting\n x87_waiting: fwait\n fstp %%st(1)"
                     : "=t"(q));
    CHECK(caught == 1, "SIGFPE %d times", caught);
    CHECK(caught_code == FPE_FLTDIV, "si_code %lu", (unsigned long)caught_code);
    CHECK(caught_addr == (uintptr_t)x87_waiting, "si_addr %#lx, want %#lx", (unsigned long)caught_addr,
          (unsigned long)(uintptr_t)x87_waiting);
    CHECK((frame_swd & 0x84) == 0x84, "frame's status word %#x", frame_swd);
    CHECK((frame_cwd & 0x3f) == 0x3b, "frame's control word %#x", frame_cwd);
    CHECK(frame_st0_sig == 0x8000000000000000ull, "frame's ST(0) %#llx", (unsigned long long)frame_st0_sig); // 1
    CHECK(handler_cw_clean, "the handler's control word");
    CHECK((fstcw() & 0x3f) == 0x3f, "control word after sigreturn %#x", fstcw());
    CHECK((fstsw() & 0x80ff) == 0, "status word after sigreturn %#x", fstsw());
    Bits b = bits(q);
    // An unmasked exception leaves the destination as it was: ST(0) is still 1.
    CHECK(b.se == 0x3fff && b.sig == 0x8000000000000000ull, "1/0 %04x:%016llx", b.se, (unsigned long long)b.sig);
    __asm__ volatile("fninit");
    signal(SIGFPE, SIG_DFL);
}

static void environments(void) {
    __asm__ volatile("fninit");
    volatile long double a = 1.5L, b = -2.25L;
    __asm__ volatile("fldt %0\n fldt %1" ::"m"(a), "m"(b));
    fldcw(0x0b7f);
    unsigned char env[28], save[108];
    _Alignas(16) unsigned char fx[512], fx2[512];
    __asm__ volatile("fnstenv %0" : "=m"(env));
    __asm__ volatile("fldenv %0" ::"m"(env));
    CHECK(fstcw() == 0x0b7f, "fldenv's control word %#x", fstcw());
    __asm__ volatile("fnsave %0" : "=m"(save));
    CHECK(fstcw() == 0x37f, "fnsave's fninit");
    __asm__ volatile("frstor %0" ::"m"(save));
    __asm__ volatile("fxsave64 %0" : "=m"(fx));
    __asm__ volatile("fninit\n fxrstor64 %0" ::"m"(fx));
    __asm__ volatile("fxsave64 %0" : "=m"(fx2));
    CHECK(!memcmp(fx, fx2, 160), "fxrstor, fxsave");
    long double top, next;
    __asm__ volatile("fstpt %0\n fstpt %1" : "=m"(top), "=m"(next));
    SAME(top, 0xc000, 0x9000000000000000ull);
    SAME(next, 0x3fff, 0xc000000000000000ull);
    CHECK((fstsw() >> 11 & 7) == 0, "TOP %u", fstsw() >> 11 & 7);
    __asm__ volatile("fninit");
}

static float one_f = 1.0f;

static int amd_cpu(void) {
    unsigned eax, ebx, ecx, edx;
    __cpuid(0, eax, ebx, ecx, edx);
    return ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u; // AuthenticAMD
}

// The FLDS's pointers, which the FNSTENV after it stores (low 32 bits in 64-bit mode). The shadow
// engine emulates FNSTENV, after the thread left translated code: its FIP and FOP are the guest's
// instruction's, not the translation's, and on AMD's they outlive the engine's XSAVE.
static void pointers(void) {
    unsigned char env[28];
    const unsigned char *at;
    __asm__ volatile("fninit\n\t"
                     "lea 1f(%%rip), %[at]\n\t"
                     "1: flds %[one]\n\t"
                     "fnstenv %[env]\n\t"
                     "fninit"
                     : [at] "=&r"(at), [env] "=m"(env)
                     : [one] "m"(one_f));
    uint32_t fip, word, fdp, fds;
    memcpy(&fip, env + 12, 4), memcpy(&word, env + 16, 4), memcpy(&fdp, env + 20, 4), memcpy(&fds, env + 24, 4);
    unsigned k = 0;
    while (at[k] >= 0x40 && at[k] <= 0x4f) ++k; // REX
    CHECK(at[k] == 0xd9, "flds's opcode %#x", at[k]);
    uint32_t fop = word >> 16 & 0x7ff, fcs = word & 0xffff, want_fop = 0x100u | at[k + 1];
    uint32_t want_fdp = (uint32_t)(uintptr_t)&one_f;
    CHECK(fip == (uint32_t)(uintptr_t)at, "fip %#x, flds at %p", fip, (const void *)at);
    if (amd_cpu()) {
        CHECK(fop == want_fop, "fop %#x, expected %#x", fop, want_fop);
        CHECK(fdp == want_fdp, "fdp %#x, expected %#x", fdp, want_fdp);
        CHECK(fcs == 0x33 && (fds & 0xffff) == 0, "fcs %#x fds %#x", fcs, fds & 0xffff);
    } else {
        CHECK(fop == 0 || fop == want_fop, "fop %#x, expected 0 or %#x", fop, want_fop);
        CHECK(fdp == 0 || fdp == want_fdp, "fdp %#x, expected 0 or %#x", fdp, want_fdp);
    }
}

// The same with a store to the code's own page between FLDS and FNSTENV: flds [P+0x100];
// mov [P+0x200], eax; fnstenv [P+0x300]; fstp st(0); ret, on a page P of its own, run three times
// (each time the engine translates the page, watches it and takes the store's fault).
static void pointers_after_store(void) {
    static const unsigned char code[] = {0xd9, 0x05, 0xfa, 0x00, 0x00, 0x00,  // flds [rip + 0xfa]
                                         0x89, 0x05, 0xf4, 0x01, 0x00, 0x00,  // mov [rip + 0x1f4], eax
                                         0xd9, 0x35, 0xee, 0x02, 0x00, 0x00,  // fnstenv [rip + 0x2ee]
                                         0xdd, 0xd8, 0xc3};                    // fstp st(0); ret
    unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED, "mmap");
    if (page == MAP_FAILED) return;
    memcpy(page, code, sizeof(code));
    memcpy(page + 0x100, &one_f, 4);
    int amd = amd_cpu();
    for (int round = 0; round < 3; ++round) {
        __asm__ volatile("fninit\n\tcall *%0\n\tfninit" ::"r"(page) : "rax", "memory");
        uint32_t fip, word, fdp;
        memcpy(&fip, page + 0x300 + 12, 4), memcpy(&word, page + 0x300 + 16, 4), memcpy(&fdp, page + 0x300 + 20, 4);
        uint32_t fop = word >> 16 & 0x7ff, want_fdp = (uint32_t)(uintptr_t)(page + 0x100);
        CHECK(fip == (uint32_t)(uintptr_t)page, "round %d: fip %#x, flds at %p", round, fip, (void *)page);
        if (amd) {
            CHECK(fop == 0x105, "round %d: fop %#x", round, fop);
            CHECK(fdp == want_fdp, "round %d: fdp %#x, expected %#x", round, fdp, want_fdp);
        }
    }
    munmap(page, 4096);
}

int main(void) {
    arithmetic();
    exception();
    environments();
    pointers();
    pointers_after_store();
    if (failures) return 1;
    printf("PASSED\n");
    return 0;
}

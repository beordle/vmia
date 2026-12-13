// Linux AArch64 guest. Verify results independently of the diagnostic timings.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); return 1; } } while (0)

extern uint64_t branches(uint64_t n);
extern uint64_t frames(uint64_t n);
extern uint64_t arithmetic(uint64_t n, uint64_t seed, uint64_t step);
extern uint64_t edges(void);

__asm__(".text\n"
        ".p2align 10\n"
        "branches: mov x1, #0\n"
        "1: adrp x4, branches; add x2, x4, :lo12:branches\n"
        "   add x1, x1, #1; subs x0, x0, #1; b.ne 1b\n"
        "   adr x3, branches; cmp x2, x3; csel x0, x1, xzr, eq; ret\n"
        ".p2align 10\n"
        "frames: mov x12, x30; mov x1, #0; mov x13, x29; mov x14, sp\n"
        "1: bl 2f; subs x0, x0, #1; b.ne 1b\n"
        "   cmp x13, x29; b.ne 3f\n"
        "   cmp sp, x14; csel x0, x1, xzr, eq; ret x12\n"
        "2: stp x29, x30, [sp, #-32]!; mov x29, sp; cmp sp, x29; b.ne 3f\n"
        "   add x1, x1, #1; ldp x29, x30, [sp], #32; ret\n"
        "3: brk #0\n"
        ".p2align 10\n"
        "arithmetic: mov x3, #13\n"
        "1: add x1, x1, x2; eor x1, x1, x3; add x1, x1, x1; sub x1, x1, x2\n"
        "   subs x0, x0, #1; b.ne 1b; mov x0, x1; ret\n"
        ".p2align 10\n"
        "edges: mov x0, #0; mov x1, #1; mov x2, #7; cmp x1, x1; b 1f\n"
        "   subs x0, x0, #1\n"
        "1: b.ne 9f; mov w3, #0x80000000; subs w3, w3, #1; b.vc 9f\n"
        "   b.mi 9f; b.cc 9f; b.eq 9f; mov x3, #-1; adds xzr, x3, #1; b.ne 9f; b.cc 9f\n"
        "   mov x4, #-1; add w4, w4, w1; eor w4, w4, w2; orr w4, w4, w1; b.cc 9f\n"
        "   cmp x4, #7; b.ne 9f; b 2f\n"
        "   add x2, x2, x1\n"
        "2: add x2, x2, x1; eor x2, x2, x1; cmp x2, #9; b.ne 9f\n"
        "   mov x5, #5; add x5, x1, x5; add x5, x5, x5; and x5, x5, x2; cmp x5, #8; b.ne 9f\n"
        "   sub sp, sp, #48; stp x29, x30, [sp, #16]; add x29, sp, #16\n"
        "   sub x3, x29, #16; cmp sp, x3; b.ne 9f; mov x0, #1\n"
        "   ldp x29, x30, [sp, #16]; add sp, sp, #48; ret\n"
        "9: brk #0\n");

// Use an alternate signal stack so the guest can inspect both failed
// accesses even though the interrupted SP points into a protected page.
extern void frame_fault(void *sp, int load);
extern char push_pc[], pop_pc[], resume_pc[];
__asm__(".text\n"
        ".p2align 10\n"
        "frame_fault: mov x9, sp; mov x10, x29; mov x11, x30; mov sp, x0; cbnz w1, pop_pc\n"
        "push_pc: stp x29, x30, [sp, #-16]!; mov x29, sp; brk #0\n"
        "pop_pc: ldp x29, x30, [sp], #16; brk #0\n"
        "resume_pc: ret\n");

static volatile sig_atomic_t faults;
static _Alignas(16) unsigned char alternate[65536];

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    int load = m->regs[1] != 0;
    if (m->pc != (uintptr_t)(load ? pop_pc : push_pc) ||
        m->sp != m->regs[0] || m->regs[29] != m->regs[10] || m->regs[30] != m->regs[11] ||
        (uintptr_t)info->si_addr != m->sp - (load ? 0 : 16)) _exit(20);
    m->sp = m->regs[9];
    m->pc = (uintptr_t)resume_pc;
    faults |= load ? 2 : 1;
}

static int check_frames(void) {
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_ONSTACK | SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    CHECK(!sigaltstack(&stack, NULL) && !sigaction(SIGSEGV, &action, NULL));
    size_t len = (size_t)sysconf(_SC_PAGESIZE);
    char *mem = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED);
    frame_fault(mem + 32, 0);
    frame_fault(mem + 32, 1);
    CHECK(faults == 3 && !munmap(mem, len));
    return 0;
}

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) exit(21);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// Every NZCV input, including combinations that CMP alone cannot produce.
static int check_conditions(void) {
    for (unsigned f = 0; f < 16; ++f) {
        unsigned n = f >> 3, z = f >> 2 & 1, c = f >> 1 & 1, v = f & 1;
        unsigned want = z | c << 1 | n << 2 | v << 3 | (c && !z) << 4 |
                        (n == v) << 5 | (n == v && !z) << 6;
        uint64_t flags = (uint64_t)f << 28;
        unsigned got, inverse;
#define CHECK_CC(cond, dst, bit) "b." #cond " 1f; b 2f; 1: orr %w" #dst ", %w" #dst ", #" #bit "; 2:\n"
        __asm__ volatile("msr nzcv, %2; mov %w0, wzr; mov %w1, wzr\n"
                         CHECK_CC(eq, 0, 1) CHECK_CC(cs, 0, 2) CHECK_CC(mi, 0, 4) CHECK_CC(vs, 0, 8)
                         CHECK_CC(hi, 0, 16) CHECK_CC(ge, 0, 32) CHECK_CC(gt, 0, 64) CHECK_CC(al, 0, 128)
                         CHECK_CC(ne, 1, 1) CHECK_CC(cc, 1, 2) CHECK_CC(pl, 1, 4) CHECK_CC(vc, 1, 8)
                         CHECK_CC(ls, 1, 16) CHECK_CC(lt, 1, 32) CHECK_CC(le, 1, 64) CHECK_CC(nv, 1, 128)
                         : "=r"(got), "=r"(inverse) : "r"(flags) : "cc");
#undef CHECK_CC
        CHECK(got == (want | 128) && inverse == (want ^ 255));
    }
    return 0;
}

static int check_fields(void) {
    uint64_t x = UINT64_C(0x8043ab09876543f1), y = UINT64_C(0x12345678aaaaaaaa), out;
#define FIELD(insn, expected) do { \
    out = y; \
    __asm__ volatile(insn : "+r"(out) : "r"(x)); \
    CHECK(out == (uint64_t)(expected)); \
} while (0)
    FIELD("sbfx %0, %1, #60, #4", -8);
    FIELD("sbfiz %w0, %w1, #5, #8", 0xfffffe20u);
    FIELD("ubfx %w0, %w1, #0, #32", (uint32_t)x);
    FIELD("ubfiz %0, %1, #63, #1", UINT64_C(1) << 63);
    FIELD("bfi %0, %1, #9, #7", (y & ~0xfe00ull) | ((x & 127) << 9));
    FIELD("bfxil %w0, %w1, #16, #16", 0xaaaa8765u);
    FIELD("bfxil %0, %1, #0, #64", x);
    FIELD("ror %0, %1, #0", x);
    FIELD("ror %w0, %w1, #31", 0x0eca87e3u);
    FIELD("extr %0, %0, %1, #32", (y << 32) | (x >> 32));
    FIELD("eor %w0, %w0, %w1, ror #4", 0xaaaaaaaa ^ 0x1876543fu);
    FIELD("eor %0, %1, %0, ror #63", x ^ (y << 1));
    FIELD("bic %0, %0, %1", y & ~x);
    FIELD("add %0, %0, %w1, uxtw #4", y + ((x & UINT32_MAX) << 4));
    FIELD("add %0, %0, %w1, sxtw", y + (uint64_t)(int32_t)x);
    FIELD("and %0, %0, #0xff00ff00ff00ff00", y & UINT64_C(0xff00ff00ff00ff00));
#undef FIELD
    return 0;
}

int main(void) {
    CHECK(!check_conditions() && !check_fields());
    enum { n = 1000000 };
    uint64_t expected = 37;
    CHECK(edges() == 1 && !check_frames());
    CHECK(branches(50) == 50 && frames(50) == 50);
    for (int i = 0; i < 127; ++i) {
        expected = ((expected + 123) ^ 13) * 2 - 123;
        CHECK(arithmetic(i + 1, 37, 123) == expected);
    }
    // The recurrence reaches a fixed point modulo 2^64.
    uint64_t start = now();
    CHECK(branches(n) == n);
    uint64_t middle = now();
    CHECK(frames(n) == n);
    uint64_t end = now();
    CHECK(arithmetic(n, 37, 123) == expected);
    printf("fusion cpu_ns/1000 branch=%llu frame=%llu alu=%llu\n",
           (unsigned long long)((middle - start) / (n / 1000)),
           (unsigned long long)((end - middle) / (n / 1000)),
           (unsigned long long)((now() - end) / (n / 1000)));
    return 0;
}

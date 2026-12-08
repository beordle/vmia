// Guest program for direct calls and returns whose callee an engine may translate into its caller's
// block (runtime/refactor/perf-shadow.md, step 16): what Linux does for them, which a translation
// that follows the call into the callee must keep. Run natively first, as the oracle. Prints
// "ok CASE" per case, "PASSED" at the end, and exits with 1 at the first case that fails.
//
//   matched    a loop of calls to small functions that return where they were called from
//   elsewhere  a callee that returns past its call site, by changing its return address on the
//              stack, always and every other call
//   longjmp    a callee that leaves by longjmp, out of a loop that calls it
//   fault      a load in a callee faults: the handler sees the load's address in ucontext, the
//              caller's continuation on the stack, and resumes after the load
//   async      signals from a timer while a loop calls a callee: in ucontext, the instruction and
//              the registers are those of one instruction boundary
//   rewrite    caller and callee in read-execute pages of their own (the callee through a jump
//              into a third page): the callee's pages are made writable, rewritten and made
//              executable again after the caller has run; the caller must run the new callee
//   unmap      the callee's page is unmapped, made non-executable, and mapped again with other
//              code: the caller faults at the callee's first instruction, then runs the new code
//   recursion  a function that calls itself 100000 deep, and returns through every frame
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

// The functions whose instructions the cases look at are written out, so that their addresses and
// the registers they use are known.
__asm__(".text\n"
        // long re_always(void): returns 2; its callee skips the "mov $1" that follows its call.
        ".globl re_always\n"
        "re_always:\n"
        "  xor %eax,%eax\n"
        "  call re_skip\n"
        "  mov $1,%eax\n" // 5 bytes
        "  ret\n"         // 1 byte
        "  mov $2,%eax\n"
        "  ret\n"
        "re_skip:\n"
        "  addq $6,(%rsp)\n"
        "  ret\n"
        // long re_odd(long n): returns 1 for an even n, 2 for an odd one.
        ".globl re_odd\n"
        "re_odd:\n"
        "  call re_skip_odd\n"
        "  mov $1,%eax\n"
        "  ret\n"
        "  mov $2,%eax\n"
        "  ret\n"
        "re_skip_odd:\n"
        "  test $1,%dil\n"
        "  jz 1f\n"
        "  addq $6,(%rsp)\n"
        "1:\n"
        "  ret\n"
        // int sf_caller(int *p): returns *p, through a callee whose load is sf_load.
        ".globl sf_caller, sf_cont, sf_load, sf_after\n"
        "sf_caller:\n"
        "  call sf_callee\n"
        "sf_cont:\n"
        "  ret\n"
        "sf_callee:\n"
        "sf_load:\n"
        "  mov (%rdi),%eax\n"
        "sf_after:\n"
        "  ret\n"
        // long sa_loop(long n): 3 * n, a call per step. At each instruction boundary
        // rax / 3 + rdi is n, or n + 1 between the callee's add and the caller's dec.
        ".globl sa_loop, sa_cont, sa_callee, sa_ret, sa_end\n"
        "sa_loop:\n"
        "  xor %eax,%eax\n"
        "1:\n"
        "  call sa_callee\n"
        "sa_cont:\n"
        "  dec %rdi\n"
        "  jnz 1b\n"
        "  ret\n"
        "sa_callee:\n"
        "  add $3,%rax\n"
        "sa_ret:\n"
        "  ret\n"
        "sa_end:\n"
        // long rec(long n): n + (n - 1) + ... + 1, n frames deep.
        ".globl rec\n"
        "rec:\n"
        "  test %rdi,%rdi\n"
        "  jz 1f\n"
        "  push %rdi\n"
        "  dec %rdi\n"
        "  call rec\n"
        "  pop %rdi\n"
        "  add %rdi,%rax\n"
        "  ret\n"
        "1:\n"
        "  xor %eax,%eax\n"
        "  ret\n");

long re_always(void);
long re_odd(long n);
int sf_caller(int *p);
long sa_loop(long n);
long rec(long n);
extern const char sf_cont[], sf_load[], sf_after[];
extern const char sa_loop_start[] __asm__("sa_loop"), sa_cont[], sa_callee[], sa_ret[], sa_end[];

static void fail(const char *test, const char *what) {
    printf("FAIL %s: %s\n", test, what);
    fflush(stdout);
    exit(1);
}

__attribute__((noinline)) static long add3(long x) { return x + 3; }
__attribute__((noinline)) static long twice(long x) { return add3(x) * 2; }

static void test_matched(void) {
    long sum = 0;
    for (long i = 0; i < 1000000; ++i) sum += add3(i) + twice(i & 7);
    long want = 0;
    for (long i = 0; i < 1000000; ++i) want += i + 3 + 2 * ((i & 7) + 3);
    if (sum != want) fail("matched", "wrong sum");
    puts("ok matched");
}

static void test_elsewhere(void) {
    for (long i = 0; i < 100000; ++i) {
        if (re_always() != 2) fail("elsewhere", "re_always did not skip");
        if (re_odd(i) != 1 + (i & 1)) fail("elsewhere", "re_odd returned to the wrong place");
    }
    puts("ok elsewhere");
}

static jmp_buf lj_buf;
__attribute__((noinline)) static long lj_callee(long x) {
    if (x < 0) longjmp(lj_buf, (int)-x);
    return x + 1;
}

static void test_longjmp(void) {
    for (int round = 1; round <= 1000; ++round) {
        volatile long sum = 0;
        int got = setjmp(lj_buf);
        if (got) {
            if (got != round || sum != (long)round * (round + 1) / 2)
                fail("longjmp", "wrong state after longjmp");
            continue;
        }
        for (long i = 0;; ++i) sum += lj_callee(i < round ? i : -round);
    }
    puts("ok longjmp");
}

static volatile sig_atomic_t sf_faults, sf_bad;
static void sf_handler(int sig, siginfo_t *info, void *context) {
    (void)sig;
    ucontext_t *uc = context;
    greg_t *gregs = uc->uc_mcontext.gregs;
    if (gregs[REG_RIP] != (greg_t)(uintptr_t)sf_load || info->si_addr != NULL ||
        *(uintptr_t *)gregs[REG_RSP] != (uintptr_t)sf_cont)
        sf_bad = 1;
    gregs[REG_RIP] = (greg_t)(uintptr_t)sf_after;
    gregs[REG_RAX] = 77;
    ++sf_faults;
}

static void test_fault(void) {
    struct sigaction sa = {.sa_sigaction = sf_handler, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &sa, NULL);
    int value = 5;
    for (int i = 0; i < 2000; ++i) {
        int got = sf_caller(i & 1 ? NULL : &value);
        if (got != (i & 1 ? 77 : 5)) fail("fault", "wrong result");
        if (sf_bad) fail("fault", "wrong state in ucontext");
    }
    if (sf_faults != 1000) fail("fault", "wrong number of faults");
    signal(SIGSEGV, SIG_DFL);
    puts("ok fault");
}

static volatile sig_atomic_t sa_signals, sa_in_callee, sa_bad;
static volatile long sa_n;
static void async_handler(int sig, siginfo_t *info, void *context) {
    (void)sig, (void)info;
    ucontext_t *uc = context;
    greg_t *gregs = uc->uc_mcontext.gregs;
    uintptr_t rip = (uintptr_t)gregs[REG_RIP];
    ++sa_signals;
    if (rip <= (uintptr_t)sa_loop_start || rip >= (uintptr_t)sa_end) return; // rax is not set yet, or outside
    long rax = gregs[REG_RAX], rdi = gregs[REG_RDI], steps = rax / 3 + rdi;
    // Between the callee's add and the caller's dec, one more step is counted.
    long want = sa_n + (rip == (uintptr_t)sa_ret || rip == (uintptr_t)sa_cont);
    if (rax % 3 || steps != want) sa_bad = 1;
    if (rip >= (uintptr_t)sa_callee) {
        ++sa_in_callee;
        if (*(uintptr_t *)gregs[REG_RSP] != (uintptr_t)sa_cont) sa_bad = 2;
    }
}

static void test_async(void) {
    struct sigaction sa = {.sa_sigaction = async_handler, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval timer = {.it_interval = {0, 500}, .it_value = {0, 500}};
    setitimer(ITIMER_REAL, &timer, NULL);
    for (int i = 0; i < 2000 && sa_signals < 200; ++i) {
        sa_n = 1000000 + i;
        if (sa_loop(sa_n) != 3 * sa_n) fail("async", "wrong result");
        if (sa_bad) fail("async", sa_bad == 2 ? "wrong return address in callee" : "registers between boundaries");
    }
    struct itimerval off = {0};
    setitimer(ITIMER_REAL, &off, NULL);
    signal(SIGALRM, SIG_DFL);
    if (sa_signals < 10) fail("async", "too few signals");
    printf("ok async\n");
}

// Pages of generated code: the caller in page 0 calls page 1, which returns a value or jumps to
// page 2, which returns one.
enum { PAGE = 4096 };
static unsigned char *pages;

static void put_return(unsigned char *at, uint32_t value) {
    at[0] = 0xb8; // mov $value,%eax
    memcpy(at + 1, &value, 4);
    at[5] = 0xc3; // ret
}

static void put_rel32(unsigned char *at, unsigned char opcode, const unsigned char *to) {
    int32_t rel = (int32_t)(to - (at + 5));
    at[0] = opcode;
    memcpy(at + 1, &rel, 4);
}

static void write_pages(int page, int to_page2, uint32_t value) {
    unsigned char *at = pages + page * PAGE;
    if (mprotect(at, PAGE, PROT_READ | PROT_WRITE)) fail("rewrite", "mprotect writable");
    if (to_page2)
        put_rel32(at, 0xe9, pages + 2 * PAGE); // jmp page 2
    else
        put_return(at, value);
    if (mprotect(at, PAGE, PROT_READ | PROT_EXEC)) fail("rewrite", "mprotect executable");
}

static void make_pages(void) {
    pages = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) fail("rewrite", "mmap");
    // caller: call page 1; add $10,%eax; ret
    put_rel32(pages, 0xe8, pages + PAGE);
    memcpy(pages + 5, "\x83\xc0\x0a\xc3", 4);
    put_return(pages + PAGE, 1);
    put_return(pages + 2 * PAGE, 100);
    if (mprotect(pages, 3 * PAGE, PROT_READ | PROT_EXEC)) fail("rewrite", "mprotect");
}

static long call_pages(void) { return ((long (*)(void))pages)(); }

static void expect_pages(const char *test, long want) {
    for (int i = 0; i < 1000; ++i)
        if (call_pages() != want) {
            char what[64];
            snprintf(what, sizeof what, "returned %ld, not %ld", call_pages(), want);
            fail(test, what);
        }
}

static void test_rewrite(void) {
    make_pages();
    expect_pages("rewrite", 11);
    for (uint32_t v = 2; v < 50; ++v) {
        write_pages(1, 0, v);
        expect_pages("rewrite", 10 + v);
    }
    write_pages(1, 1, 0); // page 1 now jumps to page 2
    expect_pages("rewrite", 110);
    for (uint32_t v = 200; v < 250; ++v) {
        write_pages(2, 0, v);
        expect_pages("rewrite", 10 + v);
    }
    puts("ok rewrite");
}

static sigjmp_buf unmap_buf;
static volatile uintptr_t unmap_rip, unmap_addr;
static void unmap_handler(int sig, siginfo_t *info, void *context) {
    (void)sig;
    unmap_rip = (uintptr_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
    unmap_addr = (uintptr_t)info->si_addr;
    siglongjmp(unmap_buf, 1);
}

static void expect_fault(const char *what) {
    unmap_rip = unmap_addr = 0;
    if (!sigsetjmp(unmap_buf, 1)) {
        call_pages();
        fail("unmap", what);
    }
    uintptr_t page1 = (uintptr_t)pages + PAGE;
    if (unmap_rip != page1 || unmap_addr != page1) fail("unmap", "fault not at the callee's first instruction");
}

static void test_unmap(void) {
    write_pages(1, 0, 7);
    expect_pages("unmap", 17);
    struct sigaction sa = {.sa_sigaction = unmap_handler, .sa_flags = SA_SIGINFO | SA_NODEFER};
    sigaction(SIGSEGV, &sa, NULL);
    if (munmap(pages + PAGE, PAGE)) fail("unmap", "munmap");
    expect_fault("ran an unmapped callee");
    unsigned char *page1 = mmap(pages + PAGE, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (page1 != pages + PAGE) fail("unmap", "mmap again");
    put_return(page1, 8);
    if (mprotect(page1, PAGE, PROT_READ | PROT_EXEC)) fail("unmap", "mprotect");
    expect_pages("unmap", 18);
    if (mprotect(page1, PAGE, PROT_READ)) fail("unmap", "mprotect read");
    expect_fault("ran a callee that is not executable");
    if (mprotect(page1, PAGE, PROT_READ | PROT_EXEC)) fail("unmap", "mprotect executable");
    expect_pages("unmap", 18);
    signal(SIGSEGV, SIG_DFL);
    puts("ok unmap");
}

static void test_recursion(void) {
    for (int i = 0; i < 20; ++i)
        if (rec(100000) != 100000L * 100001 / 2) fail("recursion", "wrong sum");
    puts("ok recursion");
}

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        void (*run)(void);
    } cases[] = {{"matched", test_matched}, {"elsewhere", test_elsewhere}, {"longjmp", test_longjmp},
                 {"fault", test_fault},     {"async", test_async},         {"rewrite", test_rewrite},
                 {"unmap", test_unmap},     {"recursion", test_recursion}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        if (argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        if (!strcmp(cases[i].name, "unmap") && !pages) make_pages();
        cases[i].run();
    }
    puts("PASSED");
    return 0;
}

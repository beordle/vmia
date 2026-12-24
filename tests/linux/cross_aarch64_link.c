// Blocks the translator has linked to one another (refactor/56-host-emit.md, section 7, "块出口") must
// stop being linked when the code they lead to changes or goes away, and must still let signals
// in. An AArch64 program; the code it makes at run time is AArch64 instruction words. Each step
// prints a line; the same lines come out natively (and under qemu-aarch64, which check L compares
// with when it is there).
//
//   page A:  b B            a direct jump out of its page, into
//   page B:  movz w0, #v ; ret
//
// A is called in a loop until every exit on the way is linked: the caller's call to A, A's jump to
// B, B's return. Then B changes under the link: rewritten in place (mprotect, write, mprotect),
// replaced (munmap, mmap of other code at the same address), and taken away (munmap: the next call
// must fault at B, not run what was there). The same again with A reached through a pointer that
// alternates between two targets, and with a conditional branch in A taken both ways.
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

enum { PAGE = 65536 }; // a multiple of every page size an AArch64 Linux has

static uint32_t movz_w0(unsigned v) { return 0x52800000u | (v << 5); }
static const uint32_t RET = 0xd65f03c0u;
static uint32_t b_to(const uint8_t *from, const uint8_t *to) {
    return 0x14000000u | (uint32_t)(((to - from) / 4) & 0x03ffffff);
}
static uint32_t cbz_w0(const uint8_t *from, const uint8_t *to) {
    return 0x34000000u | ((uint32_t)(((to - from) / 4) & 0x7ffff) << 5);
}

static void put(uint8_t *page, const uint32_t *words, size_t n) {
    memcpy(page, words, n * 4);
    __builtin___clear_cache((char *)page, (char *)page + n * 4);
}

static void *code_page(void *at, int flags) {
    void *p = mmap(at, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

typedef unsigned (*Fn)(unsigned);

__attribute__((noinline)) static unsigned long many(Fn f, unsigned arg, unsigned n) {
    unsigned long sum = 0;
    for (unsigned i = 0; i < n; ++i) sum += f(arg);
    return sum;
}

static sigjmp_buf fault_jmp;
static volatile uintptr_t fault_at;
static void on_fault(int sig, siginfo_t *info, void *uc) {
    (void)sig;
    (void)uc;
    fault_at = (uintptr_t)info->si_addr;
    siglongjmp(fault_jmp, 1);
}

static volatile sig_atomic_t ticks;
static void on_tick(int sig) {
    (void)sig;
    ticks = ticks + 1;
}

// A loop of three blocks in two functions that ends only when a signal handler has run `until`
// times: every exit in it is a link.
__attribute__((noinline)) static unsigned long step(unsigned long x) { return x * 6364136223846793005ul + 1442695040888963407ul; }
__attribute__((noinline)) static unsigned long spin(int until) {
    unsigned long x = 1, n = 0;
    while (ticks < until) {
        x = step(x);
        ++n;
    }
    return n | (x & 0);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    uint8_t *a = code_page(NULL, 0);
    uint8_t *b = code_page(NULL, 0);
    uint8_t *c = code_page(NULL, 0);
    if (!a || !b || !c) return 1;

    // 1. A direct jump, linked, then its target rewritten in place.
    uint32_t in_a[] = {b_to(a, b)};
    uint32_t in_b[] = {movz_w0(1), RET};
    put(a, in_a, 1);
    put(b, in_b, 2);
    mprotect(a, PAGE, PROT_READ | PROT_EXEC);
    mprotect(b, PAGE, PROT_READ | PROT_EXEC);
    printf("linked %lu\n", many((Fn)(uintptr_t)a, 0, 1000));
    mprotect(b, PAGE, PROT_READ | PROT_WRITE);
    in_b[0] = movz_w0(2);
    put(b, in_b, 2);
    mprotect(b, PAGE, PROT_READ | PROT_EXEC);
    printf("rewritten %lu\n", many((Fn)(uintptr_t)a, 0, 1000));

    // 2. The target replaced by another mapping at its address.
    munmap(b, PAGE);
    if (code_page(b, MAP_FIXED) != b) return 2;
    in_b[0] = movz_w0(3);
    put(b, in_b, 2);
    mprotect(b, PAGE, PROT_READ | PROT_EXEC);
    printf("replaced %lu\n", many((Fn)(uintptr_t)a, 0, 1000));

    // 3. The target written while it stays writable and executable: no mprotect tells of it, the
    //    guest's cache flush does.
    mprotect(b, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC);
    unsigned long sum = 0;
    for (unsigned v = 4; v < 40; ++v) {
        in_b[0] = movz_w0(v);
        put(b, in_b, 2);
        sum += many((Fn)(uintptr_t)a, 0, 50);
    }
    printf("rewritten in place %lu\n", sum);
    mprotect(b, PAGE, PROT_READ | PROT_EXEC);

    // 4. A conditional branch in A, both ways linked (to B and to C), then both targets changed.
    //    A: cbz w0, B ; b C
    uint32_t in_c[] = {movz_w0(100), RET};
    put(c, in_c, 2);
    mprotect(c, PAGE, PROT_READ | PROT_EXEC);
    mprotect(a, PAGE, PROT_READ | PROT_WRITE);
    uint32_t cond_a[] = {cbz_w0(a, b), b_to(a + 4, c)};
    put(a, cond_a, 2);
    mprotect(a, PAGE, PROT_READ | PROT_EXEC);
    printf("both ways %lu %lu\n", many((Fn)(uintptr_t)a, 0, 1000), many((Fn)(uintptr_t)a, 1, 1000));
    mprotect(b, PAGE, PROT_READ | PROT_WRITE);
    mprotect(c, PAGE, PROT_READ | PROT_WRITE);
    in_b[0] = movz_w0(7);
    in_c[0] = movz_w0(200);
    put(b, in_b, 2);
    put(c, in_c, 2);
    mprotect(b, PAGE, PROT_READ | PROT_EXEC);
    mprotect(c, PAGE, PROT_READ | PROT_EXEC);
    printf("both ways rewritten %lu %lu\n", many((Fn)(uintptr_t)a, 0, 1000), many((Fn)(uintptr_t)a, 1, 1000));

    // 5. One call site whose target alternates (the site remembers one target at a time), then
    //    each target changed.
    Fn two[2] = {(Fn)(uintptr_t)b, (Fn)(uintptr_t)c};
    sum = 0;
    for (unsigned i = 0; i < 2000; ++i) sum += two[i & 1](0);
    printf("alternating %lu\n", sum);
    mprotect(c, PAGE, PROT_READ | PROT_WRITE);
    in_c[0] = movz_w0(300);
    put(c, in_c, 2);
    mprotect(c, PAGE, PROT_READ | PROT_EXEC);
    sum = 0;
    for (unsigned i = 0; i < 2000; ++i) sum += two[i & 1](0);
    printf("alternating rewritten %lu\n", sum);

    // 6. The target taken away: A's jump (cbz taken) must fault at B.
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    printf("before unmap %lu\n", many((Fn)(uintptr_t)a, 0, 1000));
    munmap(b, PAGE);
    if (sigsetjmp(fault_jmp, 1) == 0) {
        printf("unmapped ran %lu\n", many((Fn)(uintptr_t)a, 0, 1000));
    } else {
        printf("unmapped faulted %s\n", fault_at == (uintptr_t)b ? "at the target" : "elsewhere");
    }
    // ... and the other way still runs.
    printf("other way %lu\n", many((Fn)(uintptr_t)a, 1, 1000));

    // 7. Signals get in while linked code spins, each of them.
    struct sigaction ta;
    memset(&ta, 0, sizeof(ta));
    ta.sa_handler = on_tick;
    sigaction(SIGALRM, &ta, NULL);
    struct itimerval tv = {.it_interval = {0, 5000}, .it_value = {0, 5000}};
    setitimer(ITIMER_REAL, &tv, NULL);
    unsigned long spun = spin(20);
    memset(&tv, 0, sizeof(tv));
    setitimer(ITIMER_REAL, &tv, NULL);
    printf("signals %s\n", ticks >= 20 && spun > 0 ? "came" : "lost");
    printf("LINK_OK\n");
    return 0;
}

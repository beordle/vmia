// REP MOVS and REP STOS of every element, in 64-bit and in 32-bit code (CS 0x23), against the CPU:
// what an engine that does many elements at once has to get right. Source and destination overlap
// either way and by less than an element, both directions, elements across pages, pages that cannot
// be read or written in the middle (the registers and the address of the fault), pages shared with a
// parent or child process until they are written, and for 32-bit code addresses that go on at 0.
//
//   rep_strings [cases [seed]]     one line per case; the same as the native run's
//
// Built static and fixed-address (-no-pie): 32-bit code and what it reaches are below 4 GiB.

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 27, TOP_PAGES = 4, OPS = 16 };
#define BASE ((unsigned char *)0x40000000)
#define TOP ((unsigned char *)(0x100000000 - TOP_PAGES * PAGE))

// Each operation, then back: 64-bit code returns, 32-bit code goes to rep_back, which has the stack
// in r12 and where to go on in r13. Going down starts DOWN bytes on: the direction is set right before
// the operation, so that an engine that has it at hand must use what it has.
enum { DOWN = 16 };
#define REP(name, what, back) ".globl " name "\n" name ": cld\n rep " what "\n" back ".balign 16\n std\n rep " what "\n cld\n" back ".balign 16\n"
// Loops of them, both ways in turn: engines keep registers, the direction among them, elsewhere there.
#define TURNS(name, back) ".balign 16\n.globl " name "\n" name ": mov %ecx, %edx\n and $7, %edx\n" \
    "1: std\n mov $5, %ecx\n rep movsb\n movsl\n stosb\n mov $3, %ecx\n rep stosw\n" \
    "cld\n mov $9, %ecx\n rep stosl\n movsb\n mov $4, %ecx\n rep movsl\n lodsb\n dec %edx\n jns 1b\n" back
#define REP64(name, what) ".balign 16\n" REP(name, what, "ret\n")
#define REP32(name, what) ".balign 16\n" REP(name, what, "ljmp $0x33, $rep_back\n")
__asm__(".text\n" REP64("movsb64", "movsb") REP64("movsw64", "movsw") REP64("movsl64", "movsl") REP64("movsq64", "movsq")
        REP64("stosb64", "stosb") REP64("stosw64", "stosw") REP64("stosl64", "stosl") REP64("stosq64", "stosq")
        TURNS("turns64", "ret\n")
        ".code32\n" REP32("movsb32", "movsb") REP32("movsw32", "movsw") REP32("movsl32", "movsl")
        REP32("stosb32", "stosb") REP32("stosw32", "stosw") REP32("stosl32", "stosl")
        TURNS("turns32", "ljmp $0x33, $rep_back\n")
        ".code64\nrep_back: mov %r12, %rsp\n jmp *%r13\n");
extern char movsb64[], movsw64[], movsl64[], movsq64[], stosb64[], stosw64[], stosl64[], stosq64[], turns64[];
extern char movsb32[], movsw32[], movsl32[], stosb32[], stosw32[], stosl32[], turns32[];

static const struct { const char *name; char *code; unsigned size; int fill, half; } ops[OPS] = {
    {"movsb", movsb64, 1, 0, 0}, {"movsw", movsw64, 2, 0, 0}, {"movsl", movsl64, 4, 0, 0}, {"movsq", movsq64, 8, 0, 0},
    {"stosb", stosb64, 1, 1, 0}, {"stosw", stosw64, 2, 1, 0}, {"stosl", stosl64, 4, 1, 0}, {"stosq", stosq64, 8, 1, 0},
    {"movsb32", movsb32, 1, 0, 1}, {"movsw32", movsw32, 2, 0, 1}, {"movsl32", movsl32, 4, 0, 1},
    {"stosb32", stosb32, 1, 1, 1}, {"stosw32", stosw32, 2, 1, 1}, {"stosl32", stosl32, 4, 1, 1},
    {"turns", turns64, 1, 0, 0}, {"turns32", turns32, 1, 0, 1},
};

static sigjmp_buf back;
static volatile uint64_t at_di, at_si, at_cx, at_address;
static volatile int at_signal;

static void on_fault(int sig, siginfo_t *info, void *context) {
    const greg_t *r = ((ucontext_t *)context)->uc_mcontext.gregs;
    at_signal = sig, at_address = (uint64_t)info->si_addr;
    at_di = (uint64_t)r[REG_RDI], at_si = (uint64_t)r[REG_RSI], at_cx = (uint64_t)r[REG_RCX];
    siglongjmp(back, 1);
}

static void run(unsigned op, uint64_t di, uint64_t si, uint64_t cx, uint64_t ax, int down) {
    at_signal = 0, at_address = 0;
    if (sigsetjmp(back, 1)) return;
    char *code = ops[op].code + (down ? DOWN : 0);
    if (ops[op].half) {
        struct { uint32_t offset; uint16_t selector; } __attribute__((packed)) far = {(uint32_t)(uintptr_t)code, 0x23};
        __asm__ volatile("mov %%rsp, %%r12\n lea 1f(%%rip), %%r13\n ljmp *%[far]\n1:\n"
                         : "+D"(di), "+S"(si), "+c"(cx) : "a"(ax), [far] "m"(far) : "rdx", "r12", "r13", "memory", "cc");
    } else {
        __asm__ volatile("sub $128, %%rsp\n call *%[code]\n add $128, %%rsp\n"
                         : "+D"(di), "+S"(si), "+c"(cx) : "a"(ax), [code] "r"(code) : "rdx", "memory", "cc");
    }
    at_di = di, at_si = si, at_cx = cx;
}

static uint64_t state;
static uint64_t rnd(void) {
    state ^= state << 13, state ^= state >> 7, state ^= state << 17;
    return state;
}
static uint64_t rn(uint64_t n) { return rnd() % n; }

static uint64_t hash(const unsigned char *at, size_t bytes, uint64_t h) {
    for (size_t i = 0; i < bytes; i += 8) {
        uint64_t v;
        memcpy(&v, at + i, 8);
        h = (h ^ v) * UINT64_C(0x9e3779b97f4a7c15), h ^= h >> 29;
    }
    return h;
}

// Pages 8 and 26 cannot be used at all, 17 can only be read.
static int usable(unsigned page) { return page != 8 && page != 26; }

static uint64_t pointer(int half) {
    static const unsigned edge[] = {0, 8, 9, 17, 18, 26};
    if (half && rn(12) == 0) return (uint64_t)(uintptr_t)TOP + TOP_PAGES * PAGE - rn(600);
    uint64_t near = rn(3) ? rn(PAGES * PAGE) : edge[rn(6)] * PAGE + rn(80) - 40;
    return (uint64_t)(uintptr_t)BASE + near;
}

static void cases(unsigned from, unsigned to) {
    for (unsigned n = from; n < to; ++n) {
        unsigned op = (unsigned)rn(OPS), size = ops[op].size;
        uint64_t di = pointer(ops[op].half), si = rn(3) ? pointer(ops[op].half) : di + rn(65) - 32;
        uint64_t cx = rn(3) ? rn(40) : rn(3) ? rn(600) : rn(6000), ax = rn(2) ? rnd() : UINT64_C(0x5a5a5a5a5a5a5a5a);
        int down = rn(4) == 0 && ops[op].code != turns64 && ops[op].code != turns32;
        // What 32-bit code cannot see of its registers.
        if (ops[op].half) di = (uint32_t)di, si = (uint32_t)si;
        run(op, di, si, cx, ax, down);
        uint64_t h = 1;
        for (unsigned p = 0; p < PAGES; ++p)
            if (usable(p)) h = hash(BASE + p * PAGE, PAGE, h);
        h = hash(TOP, TOP_PAGES * PAGE, h);
        printf("%u %s%s di=%llx si=%llx cx=%llx size=%u: signal %d at %llx, di=%llx si=%llx cx=%llx memory %016llx\n", n,
               ops[op].name, down ? " down" : "", (unsigned long long)di, (unsigned long long)si, (unsigned long long)cx, size,
               at_signal, (unsigned long long)at_address, (unsigned long long)at_di, (unsigned long long)at_si,
               (unsigned long long)at_cx, (unsigned long long)h);
        // Different again, where all copies have become the same.
        for (unsigned i = 0; i < 64; ++i) BASE[(rn(8) + (rn(2) ? 0 : 9)) * PAGE + rn(PAGE)] = (unsigned char)rnd();
    }
}

int main(int argc, char **argv) {
    unsigned count = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 3000;
    state = (argc > 2 ? strtoull(argv[2], NULL, 0) : 1) * UINT64_C(0x2545f4914f6cdd1d) + 1;
    static unsigned char alternate[65536];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigaltstack(&stack, NULL);
    sigaction(SIGSEGV, &action, NULL), sigaction(SIGBUS, &action, NULL);
    if (mmap(BASE, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != BASE ||
        mmap(TOP, TOP_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != TOP) {
        perror("mmap");
        return 1;
    }
    for (unsigned i = 0; i < PAGES * PAGE; i += 8) {
        uint64_t v = rnd();
        memcpy(BASE + i, &v, 8);
    }
    mprotect(BASE + 8 * PAGE, PAGE, PROT_NONE), mprotect(BASE + 26 * PAGE, PAGE, PROT_NONE);
    mprotect(BASE + 17 * PAGE, PAGE, PROT_READ);
    // A 64-bit process starts with none, and 32-bit code addresses memory by them.
    __asm__ volatile("mov %0, %%ds\n mov %0, %%es" :: "r"(0x2b));
    cases(0, count / 2);
    // The child's pages are its parent's until either writes them; then the parent, whose child is gone.
    fflush(stdout);
    for (unsigned part = 0; part < 4; ++part) {
        pid_t child = fork();
        if (!child) {
            cases(count / 2, count / 2 + count / 8);
            fflush(stdout);
            _exit(0);
        }
        int status = 0;
        if (child < 0 || waitpid(child, &status, 0) != child || status) {
            printf("the child failed: %x\n", status);
            return 1;
        }
        printf("parent\n");
        cases(count / 2, count / 2 + count / 8);
        fflush(stdout);
    }
    return 0;
}

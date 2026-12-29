// Loops over memory whose kind changes under them or around them: long enough that a translator looks
// at their addresses once for many rounds, over memory that a fork shares, that a system call writes in
// between, whose next page allows nothing or no write, that is a file's; and what loops of images do.
// Says sums of what they read and wrote, and exactly where they stopped.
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

#define KEEP __attribute__((noinline))
// PAGE: whole pages for a guest of 4 KiB pages and one of 16 KiB ones.
enum { PAGE = 16384, CHUNK = 65536, WIDTH = 320, HEIGHT = 200 };

static uint32_t mix(uint32_t h, uint32_t v) { return (h ^ v) * 16777619u; }

KEEP static uint32_t sum(const volatile uint32_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = mix(h, p[i]);
    return h;
}
KEEP static void copy(volatile uint8_t *to, const volatile uint8_t *from, size_t n) {
    for (size_t i = 0; i < n; ++i) to[i] = from[i];
}
KEEP static void copy_down(volatile uint8_t *to, const volatile uint8_t *from, size_t n) {
    while (n--) to[n] = from[n];
}
KEEP static void add(volatile uint32_t *p, size_t n, uint32_t v) {
    for (size_t i = 0; i < n; ++i) p[i] += v;
}
// Pixels through a palette, one colour of it left out: rows apart from each other.
KEEP static void draw(volatile uint32_t *to, const volatile uint8_t *from, const volatile uint32_t *palette, int pitch) {
    for (int y = 0; y < HEIGHT; ++y, to += pitch, from += WIDTH)
        for (int x = 0; x < WIDTH; ++x)
            if (from[x]) to[x] = palette[from[x]];
}
KEEP static void gray(volatile uint8_t *to, const volatile uint32_t *from, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = from[i];
        to[i] = (uint8_t)(((c >> 16 & 255) * 77 + (c >> 8 & 255) * 150 + (c & 255) * 29) >> 8);
    }
}
KEEP static void count(volatile uint32_t *bins, const volatile uint8_t *from, size_t n) {
    for (size_t i = 0; i < n; ++i) ++bins[from[i]];
}

// Stores one word after another until one faults: the number of the store is in a register.
static sigjmp_buf back;
static volatile uintptr_t fault_at, fault_round, fault_pointer;
KEEP static void store_on(uint32_t *p) {
#if defined(__x86_64__)
    __asm__ volatile("xor %%ecx, %%ecx\n1: movl %%ecx, (%%rdi,%%rcx,4)\n inc %%rcx\n cmp $0x100000, %%rcx\n jne 1b"
                     : "+D"(p) : : "rcx", "memory", "cc");
#else
    register uint32_t *x9 __asm__("x9") = p;
    register uint64_t x10 __asm__("x10") = 0;
    __asm__ volatile("1: str w10, [x9, x10, lsl #2]\n add x10, x10, #1\n cmp x10, #0x100, lsl #12\n b.ne 1b"
                     : "+r"(x9), "+r"(x10) : : "memory", "cc");
#endif
}
static void on_fault(int signal, siginfo_t *info, void *context) {
    const ucontext_t *u = context;
    (void)signal;
    fault_at = (uintptr_t)info->si_addr;
#if defined(__x86_64__)
    fault_round = (uintptr_t)u->uc_mcontext.gregs[REG_RCX], fault_pointer = (uintptr_t)u->uc_mcontext.gregs[REG_RDI];
#else
    fault_round = u->uc_mcontext.regs[10], fault_pointer = u->uc_mcontext.regs[9];
#endif
    siglongjmp(back, 1);
}
static void until_fault(const char *name, uint8_t *base, size_t from, size_t readable) {
    if (!sigsetjmp(back, 1)) {
        store_on((uint32_t *)(base + from));
        printf("%s: no fault\n", name);
        return;
    }
    // Of a store into two pages, which of them the kernel names is not what this is about.
    size_t at = fault_pointer + 4 * fault_round, named = from % 4 && fault_at >= at && fault_at < at + 4 ? at : fault_at;
    printf("%s: at %#zx, store %zu, from %#zx, memory %08x\n", name, named - (uintptr_t)base, (size_t)fault_round,
           (size_t)(fault_pointer - (uintptr_t)base), sum((uint32_t *)base, readable / 4));
}

// Has the kernel write into what a loop reads, over and over in one function, so that a translator
// need not leave its code in between: how often the loop did not read what was written.
static inline __attribute__((always_inline)) long clock_into(void *to) {
#if defined(__x86_64__)
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "0"(228L), "D"(1L), "S"(to) : "rcx", "r11", "memory");
#else
    register long result __asm__("x0") = 1;
    register void *x1 __asm__("x1") = to;
    register long x8 __asm__("x8") = 113;
    __asm__ volatile("svc #0" : "+r"(result) : "r"(x1), "r"(x8) : "memory");
#endif
    return result;
}
KEEP static unsigned clocked(volatile uint32_t *p, size_t n, int rounds) {
    static uint32_t aside[4]; // the clock's at first: the loops run a while before what they read changes
    unsigned wrong = 0;
    for (int round = 0; round < rounds; ++round) {
        uint32_t before = 0, after = 0;
        for (size_t i = 0; i < n; ++i) before += p[i];
        size_t at = (n / 2 + (size_t)round * 4) % n & ~(size_t)3; // not where a loop only begins
        uint32_t was = p[at] + p[at + 1] + p[at + 2] + p[at + 3];
        if (clock_into(round < rounds / 2 ? (void *)aside : (void *)(p + at))) return ~0u;
        for (size_t i = 0; i < n; ++i) after += p[i];
        wrong += after - before != p[at] + p[at + 1] + p[at + 2] + p[at + 3] - was;
    }
    return wrong;
}

static uint8_t *map(size_t size) {
    uint8_t *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) exit(1);
    return p;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    size_t size = 8 * CHUNK;
    uint8_t *a = map(size), *b = map(size);
    for (size_t i = 0; i < size; ++i) a[i] = (uint8_t)(i * 7 + (i >> 9));

    for (int i = 0; i < 6; ++i) copy(b + i * 13, a + i, size - 100);
    printf("copy %08x\n", sum((uint32_t *)b, size / 4));
    for (int i = 0; i < 6; ++i) copy_down(b + 5000, b + i, size - 9000); // over what it reads
    printf("copy down %08x\n", sum((uint32_t *)b, size / 4));
    copy(b + 1, b, size - 1); // its own output
    printf("fill %08x\n", sum((uint32_t *)b, size / 4));

    static uint32_t palette[256], bins[256];
    for (int i = 0; i < 256; ++i) palette[i] = (uint32_t)i * 0x01030507u;
    for (int i = 0; i < 5; ++i) draw((uint32_t *)(b + 4 * i), a + i, palette, WIDTH);
    printf("draw %08x\n", sum((uint32_t *)b, size / 4));
    for (int i = 0; i < 5; ++i) gray(a + 3 * CHUNK + i, (uint32_t *)b, size / 8);
    printf("gray %08x\n", sum((uint32_t *)a, size / 4));
    for (int i = 0; i < 3; ++i) count(bins, a, size);
    printf("count %08x\n", sum(bins, 256));

    // What a fork shares, written by the child, then by the parent.
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        for (int i = 0; i < 4; ++i) add((uint32_t *)a, size / 4, 3);
        printf("child %08x\n", sum((uint32_t *)a, size / 4));
        _exit(0);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) return 1;
    printf("parent %08x\n", sum((uint32_t *)a, size / 4));
    pid = fork();
    if (!pid) {
        usleep(20000);
        printf("child, after %08x\n", sum((uint32_t *)a, size / 4));
        _exit(0);
    }
    for (int i = 0; i < 4; ++i) add((uint32_t *)a, size / 4, 5);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) return 1;
    printf("parent, after %08x\n", sum((uint32_t *)a, size / 4));

    // Memory a fork shares, which a system call writes between two runs of a loop that reads it. The
    // pages on both sides differ from each other, so that no chunk is all of one kind; and nothing else is
    // near, which the child would write first.
    uint8_t *m = a + 2 * CHUNK;
    m += -(uintptr_t)m % CHUNK;
    clocked((uint32_t *)b, 512, 300);
    int fds[2];
    if (pipe(fds)) return 1;
    if (mprotect(m + PAGE, PAGE, PROT_READ) || mprotect(m + 3 * PAGE, PAGE, PROT_NONE)) return 1;
    uint32_t h = 0;
    for (int round = 0; round < 40; ++round) {
        fflush(stdout);
        if ((pid = fork()) == 0) pause();
        h = mix(h, clocked((uint32_t *)(m + 2 * PAGE), PAGE / 4, 60));
        memset(m + 2 * PAGE, 7, PAGE);
        for (int i = 0; i < 30; ++i) h = mix(h, sum((uint32_t *)(m + 2 * PAGE), PAGE / 4));
        uint8_t line[256];
        memset(line, round, sizeof line);
        for (int i = 0; i < 20; ++i) {
            line[0] = (uint8_t)i;
            if (write(fds[1], line, sizeof line) != sizeof line || read(fds[0], m + 2 * PAGE + 256 * i, sizeof line) != sizeof line) return 1;
            h = mix(h, sum((uint32_t *)(m + 2 * PAGE), PAGE / 4));
        }
        if (pid < 0 || kill(pid, SIGKILL) || waitpid(pid, &status, 0) != pid) return 1;
    }
    printf("written between %08x, by the clock %u\n", h, clocked((uint32_t *)(m + 2 * PAGE), PAGE / 4, 100));

    // Memory only read so far, which is nothing but zeroes until the kernel is the first to write it.
    unsigned missed = 0;
    for (int round = 0; round < 20; ++round) {
        uint8_t *z = map(3 * CHUNK), *in = z + -(uintptr_t)z % CHUNK;
        if (mprotect(in, PAGE, PROT_READ) || mprotect(in + 3 * PAGE, PAGE, PROT_NONE)) return 1;
        missed += clocked((uint32_t *)(in + PAGE), 2 * PAGE / 4, 40);
        munmap(z, 3 * CHUNK);
    }
    printf("first written by the kernel, missed %u\n", missed);

    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER};
    sigaction(SIGSEGV, &action, NULL), sigaction(SIGBUS, &action, NULL);
    uint8_t *c = map(4 * CHUNK);
    if (mprotect(c + 3 * CHUNK, CHUNK, PROT_NONE)) return 1;
    until_fault("into nothing, a chunk", c, 8, 3 * CHUNK);
    until_fault("into nothing, misaligned", c, 6, 3 * CHUNK);
    if (mprotect(c + CHUNK + 2 * PAGE, PAGE, PROT_READ)) return 1;
    until_fault("into what is only read", c, 4096, 3 * CHUNK);
    if (mprotect(c + CHUNK + 2 * PAGE, PAGE, PROT_READ | PROT_WRITE)) return 1;
    until_fault("written again", c, 12, 3 * CHUNK);

    // A private mapping of a file: its pages are the process's once written, and the file stays.
    FILE *f = tmpfile();
    if (!f || fwrite(a, 1, 5 * PAGE, f) != 5 * PAGE || fflush(f)) return 1;
    uint8_t *d = mmap(NULL, 5 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(f), 0);
    if (d == MAP_FAILED) return 1;
    uint32_t before = sum((uint32_t *)d, 5 * PAGE / 4);
    for (int i = 0; i < 9; ++i) add((uint32_t *)d + i, 5 * PAGE / 4 - 9, 1);
    uint8_t *e = mmap(NULL, 5 * PAGE, PROT_READ, MAP_PRIVATE, fileno(f), 0);
    if (e == MAP_FAILED) return 1;
    printf("a file's %08x, written %08x, the file %d\n", before, sum((uint32_t *)d, 5 * PAGE / 4), sum((uint32_t *)e, 5 * PAGE / 4) == before);
    return 0;
}

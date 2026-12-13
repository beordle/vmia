// Exercise the two byte loops independently of the linked libc's code layout.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int (*volatile compare)(const char *, const char *) = strcmp;

#ifndef __APPLE__
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#ifdef VMIA_STRCMP_DYNAMIC
#include <dlfcn.h>
#endif

typedef struct {
    uintptr_t a, b, index, x, y, flags;
} Trace;
typedef void Loop(const char *, const char *, uint64_t, Trace *);
extern Loop post, indexed;
extern char post_load[], indexed_load[];

// Start with NZCV clear. A CBZ exit on the very first pair must preserve it.
// Store both bases, the index, final bytes and NZCV before returning.
__asm__(
    ".text\n"
    ".macro record_pair\n"
    "mrs x6,nzcv\n"
    "stp x0,x1,[x3]\n"
    "stp x2,x4,[x3,#16]\n"
    "stp x5,x6,[x3,#32]\n"
    "ret\n"
    ".endm\n"
    ".p2align 6\n"
    ".global post, post_load\n"
    "post: msr nzcv,xzr\n"
    "post_load: ldrb w4,[x0],#1\n"
    "ldrb w5,[x1],#1\n"
    "cbz w4,1f\n"
    "cmp w4,w5\n"
    "b.eq post_load\n"
    "1: record_pair\n"
    ".p2align 6\n"
    ".global indexed, indexed_load\n"
    "indexed: msr nzcv,xzr\n"
    "indexed_load: ldrb w4,[x0,x2]\n"
    "ldrb w5,[x1,x2]\n"
    "add x2,x2,#1\n"
    "cmp w4,w5\n"
    "b.ne 2f\n"
    "cbnz w5,indexed_load\n"
    "nop\n"
    "2: record_pair\n");

static uintptr_t expected_pc, guard, expected_a, expected_b, expected_index, expected_x;
static volatile sig_atomic_t faults;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    if (m->pc != expected_pc || (uintptr_t)info->si_addr != guard ||
        m->regs[0] != expected_a || m->regs[1] != expected_b || m->regs[2] != expected_index ||
        m->regs[4] != expected_x || m->regs[5] != 'A' || (m->pstate & 0xf0000000u) != 0x60000000u)
        _exit(18);
    ++faults;
    m->pc = m->regs[30];
}

static int check_loops(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *base = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED || mprotect(base + page, page, PROT_NONE)) return 10;
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) return 11;
    guard = (uintptr_t)(base + page);
    char other[160];
    for (unsigned mode = 0; mode < 2; ++mode) {
        Loop *loop = mode ? indexed : post;
        for (unsigned pos = 0; pos < 80; ++pos) {
            char *a = base + (pos % 13), *b = other + (pos % 7);
            unsigned start = mode ? 3 : 0;
            for (unsigned k = 0; k < 4; ++k) {
                memset(a, 'A', 112);
                memset(b, 'A', 112);
                unsigned x = k == 2 ? 255 : k == 3 ? 7 : 0;
                unsigned y = k == 0 ? 0 : k == 3 ? 128 : 5;
                a[pos + start] = (char)x;
                b[pos + start] = (char)y;
                a[pos + start + 1] = 1;
                b[pos + start + 1] = 2;
                Trace t;
                loop(a, b, start, &t);
                unsigned n = pos + 1, step = mode ? 0 : n;
                unsigned flags = !mode && !x ? (pos ? 6 : 0) : x == y ? 6 : x < y ? 8 : 2;
                if (t.a != (uintptr_t)(a + step) || t.b != (uintptr_t)(b + step) ||
                    t.index != (mode ? n + start : 0) || t.x != x || t.y != y ||
                    t.flags != ((uint64_t)flags << 28)) return 12;
            }
        }
        for (unsigned side = 0; side < 2; ++side) {
            for (unsigned n = 16; n <= 48; ++n) {
                char *edge = base + page - n;
                memset(edge, 'A', n);
                memset(other, 'A', sizeof(other));
                other[n] = 'Z';
                char *a = side ? other : edge, *b = side ? edge : other;
                expected_pc = (uintptr_t)(mode ? indexed_load : post_load) + side * 4;
                expected_a = (uintptr_t)a + (mode ? 0 : n + side);
                expected_b = (uintptr_t)b + (mode ? 0 : n);
                expected_index = mode ? n : 0;
                expected_x = side ? 'Z' : 'A';
                Trace t;
                loop(a, b, 0, &t);
            }
        }
    }
    if (faults != 132) return 13;
    return munmap(base, page * 2);
}
#endif

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static uint64_t bench(char *a, char *b, unsigned len, int diff, unsigned reps) {
    memset(a, 'A', len);
    memset(b, 'A', len);
    a[len] = b[len] = 0;
    if (diff) b[len - 1] = (char)255;
    uint64_t start = now();
    for (unsigned i = 0; i < reps; ++i) {
        int result = compare(a, b);
        if (diff ? result >= 0 : result != 0) exit(4);
    }
    return (now() - start) / 1000;
}

int main(void) {
#ifdef VMIA_STRCMP_DYNAMIC
    compare = dlsym(RTLD_DEFAULT, "strcmp");
    if (!compare) return 2;
#endif
#ifndef __APPLE__
    int rc = check_loops();
    if (rc) return rc;
#endif
    static char a[65568], b[65568];
    for (unsigned offset = 0; offset < 16; ++offset) {
        char *left = a + offset, *right = b + 15 - offset;
        memset(left, 'A', 129);
        memset(right, 'A', 129);
        left[128] = right[128] = 0;
        for (unsigned i = 0; i < 128; ++i) {
            right[i] = (char)255;
            if (compare(left, right) >= 0 || compare(right, left) <= 0) return 3;
            right[i] = 'A';
        }
    }
    uint64_t early = bench(a, b, 1, 1, 20000);
    uint64_t small = bench(a, b, 8, 0, 20000);
    uint64_t medium = bench(a + 1, b + 7, 64, 1, 8192);
    uint64_t large = bench(a, b, 4096, 0, 256);
    uint64_t late = bench(a + 3, b + 11, 65536, 1, 16);
    printf("strcmp cpu_us early=%llu small=%llu medium=%llu large=%llu late=%llu\n",
           (unsigned long long)early, (unsigned long long)small, (unsigned long long)medium,
           (unsigned long long)large, (unsigned long long)late);
    return 0;
}

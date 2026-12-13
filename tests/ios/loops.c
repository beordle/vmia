// Same workload for the guest's static and dynamically resolved libc loops.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef VMIA_LOOPS_DYNAMIC
#include <dlfcn.h>
#endif

static size_t (*volatile length)(const char *) = strlen;
static void *(*volatile find)(const void *, int, size_t) = memchr;
static int (*volatile compare)(const void *, const void *, size_t) = memcmp;
static void *(*volatile copy)(void *, const void *, size_t) = memcpy;
static void *(*volatile fill)(void *, int, size_t) = memset;

#ifndef __APPLE__
#include <signal.h>
#include <ucontext.h>

extern void copy_run(void *, const void *, size_t);
extern void fill_run(void *, size_t);
extern void compare_run(const void *, const void *, size_t);
extern char copy_fault[], fill_fault[], compare_fault[];
__asm__(".text\n.p2align 6\n"
        "copy_run: ldr q0,[x1],#16; subs x2,x2,#1\n"
        "copy_fault: str q0,[x0],#16; b.ne copy_run; ret\n"
        ".p2align 6\n"
        "fill_run: movi v0.16b,#53\n"
        "1: stp q0,q0,[x0,#32]\n"
        "fill_fault: stp q0,q0,[x0,#64]!; subs x1,x1,#64; b.hi 1b; ret\n"
        ".p2align 6\n"
        "compare_run: cbz x2,2f; ldrb w3,[x0]; sub x2,x2,#1\n"
        "compare_fault: ldrb w4,[x1]; add x0,x0,#1; add x1,x1,#1; cmp w3,w4; b.eq compare_run\n"
        "2: ret\n");

static volatile uintptr_t guard, other;
static volatile sig_atomic_t seen;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    unsigned flags = (m->pstate >> 28) & 15u;
    if ((uintptr_t)info->si_addr != guard) _exit(30);
    if (m->pc == (uintptr_t)copy_fault && m->regs[0] == guard && m->regs[1] == other + 80 &&
        !m->regs[2] && flags == 6) seen |= 1;
    else if (m->pc == (uintptr_t)fill_fault && m->regs[0] == guard - 64 &&
             m->regs[1] == 64 && flags == 2) seen |= 2;
    else if (m->pc == (uintptr_t)compare_fault && m->regs[0] == other + 65 &&
             m->regs[1] == guard && m->regs[2] == 2 && m->regs[3] == 55 && m->regs[4] == 53 &&
             flags == 6) seen |= 4;
    else _exit(31);
    m->pc = m->regs[30];
}

// A later group faults after earlier stores and pointer changes committed.
static int faults(unsigned char *end, unsigned char *src) {
    struct sigaction a = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO}, old;
    sigemptyset(&a.sa_mask);
    if (sigaction(SIGSEGV, &a, &old)) return 32;
    guard = (uintptr_t)end;
    other = (uintptr_t)src;
    for (unsigned j = 0; j < 80; ++j) src[j] = (unsigned char)(j + 1);
    end[-65] = 23;
    copy_run(end - 64, src, 5);
    if (end[-65] != 23 || compare(end - 64, src, 64)) return 33;
    end[-225] = 23;
    fill_run(end - 256, 256);
    if (end[-225] != 23) return 34;
    for (int j = 1; j <= 224; ++j) if (end[-j] != 53) return 35;
    fill(src, 53, 65);
    src[65] = 55;
    compare_run(src, end - 65, 68);
    if (seen != 7 || sigaction(SIGSEGV, &old, NULL)) return 36;
    return 0;
}
#endif

static unsigned char *guarded(size_t page) {
    unsigned char *p = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + 2 * page, page, PROT_NONE)) exit(10);
    return p + 2 * page;
}

// Finish either operand against an inaccessible page. The other can have
// different alignment. Bytes after the first mismatch must not affect sign.
static int edges(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *left = guarded(page), *right = guarded(page);
    if (compare(left, right, 0) || find(left, 42, 0)) return 11;
    for (size_t i = 0; i < 385; ++i) {
        size_t n = i < 256 ? i + 1 : page + i - 320;
        for (unsigned side = 0; side < 2; ++side) {
            size_t shift = i % 31 + 1;
            unsigned char *a = left - n - (side ? 0 : shift);
            unsigned char *b = right - n - (side ? shift : 0);
            a[-1] = b[-1] = 37;
            if (side) b[n] = 38;
            else a[n] = 38;
            for (size_t j = 0; j < n; ++j) a[j] = (unsigned char)(1 + j % 127);
            if (copy(b, a, n) != b || b[-1] != 37 || (side && b[n] != 38)) return 12;
            for (size_t j = 0; j < n; ++j) if (b[j] != 1 + j % 127) return 13;
            if (compare(a, b, n) || compare(b, a, n) || find(a, 255, n)) return 14;
            size_t at = n - 1 - (i % 32);
            b[at] = 255;
            if (at + 1 < n) b[at + 1] = 0;
            if (compare(a, b, n) >= 0 || compare(b, a, n) <= 0 ||
                find(b, 0x1ff, n) != b + at || find(b, 255, at)) return 15;
            a[n - 1] = 0;
            if (length((char *)a) != n - 1 || find(a, 0, n) != a + n - 1) return 16;
            for (unsigned value = 0; value <= 165; value += 165) {
                if (fill(a, value, n) != a || a[-1] != 37 || (!side && a[n] != 38)) return 17;
                for (size_t j = 0; j < n; ++j) if (a[j] != value) return 18;
            }
        }
    }
    // Equal embedded NULs must not terminate a binary comparison.
    fill(left - 128, 0, 128);
    fill(right - 128, 0, 128);
    for (unsigned i = 0; i < 128; ++i) {
        unsigned char *a = left - 128, *b = right - 128;
        b[i] = 255;
        if (compare(a, b, i) || compare(a, b, i + 1) >= 0 || compare(b, a, 128) <= 0) return 28;
        b[i] = 0;
    }
#ifndef __APPLE__
    int rc = faults(left, right - 256);
    if (rc) return rc;
#endif
    if (munmap(left - 2 * page, 3 * page) || munmap(right - 2 * page, 3 * page)) return 19;
    return 0;
}

static uint64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) exit(1);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void bench(unsigned n, unsigned offset, unsigned reps) {
    static _Alignas(64) unsigned char src[65536 + 64], dst[65536 + 64];
    unsigned char *a = src + offset, *b = dst + (offset ? 11 : 0);
    for (unsigned i = 0; i < n; ++i) a[i] = b[i] = (unsigned char)(1 + i % 127);
    a[n] = b[n] = 0;
    uint64_t t0 = now();
    for (unsigned i = 0; i < reps; ++i) if (length((char *)a) != n) exit(21);
    uint64_t t1 = now();
    for (unsigned i = 0; i < reps; ++i) if (find(a, 255, n)) exit(22);
    uint64_t t2 = now();
    for (unsigned i = 0; i < reps; ++i) if (compare(a, b, n)) exit(23);
    uint64_t t3 = now();
    for (unsigned i = 0; i < reps; ++i) if (copy(b, a, n) != b) exit(24);
    uint64_t t4 = now();
    for (unsigned i = 0; i < reps; ++i) if (fill(b, 165, n) != b) exit(25);
    uint64_t t5 = now();
    for (unsigned i = 0; i < reps; ++i) if (fill(b, 0, n) != b) exit(26);
    uint64_t t6 = now();
    for (unsigned i = 0; i < n; ++i) if (b[i]) exit(27);
    printf("loops %u cpu_ns %llu %llu %llu %llu %llu %llu\n", n,
           (unsigned long long)(t1-t0), (unsigned long long)(t2-t1), (unsigned long long)(t3-t2),
           (unsigned long long)(t4-t3), (unsigned long long)(t5-t4), (unsigned long long)(t6-t5));
}

int main(int argc, char **argv) {
#ifdef VMIA_LOOPS_DYNAMIC
    length = dlsym(RTLD_DEFAULT, "strlen");
    find = dlsym(RTLD_DEFAULT, "memchr");
    compare = dlsym(RTLD_DEFAULT, "memcmp");
    copy = dlsym(RTLD_DEFAULT, "memcpy");
    fill = dlsym(RTLD_DEFAULT, "memset");
    if (!length || !find || !compare || !copy || !fill) return 2;
#endif
    if (argc == 1) {
        int rc = edges();
        if (rc) return rc;
        puts("guarded loops OK");
    } else if (strcmp(argv[1], "bench")) return 3;
    bench(16, 0, 8192);
    bench(256, 3, 2048);
    bench(4096, 0, 256);
    bench(65536, 3, 16);
    return 0;
}

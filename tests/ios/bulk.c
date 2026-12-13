// Exercise the linked libc through opaque calls, and check precise state in
// the middle of bulk transfers under the Linux signal ABI.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef __APPLE__
#ifdef VMIA_BULK_DYNAMIC
#include <dlfcn.h>
#endif
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#endif

static void *(*volatile copy_bytes)(void *, const void *, size_t) = memcpy;
static void *(*volatile fill_bytes)(void *, int, size_t) = memset;
extern uint64_t literals(long n);
#ifdef __APPLE__
#define ENTRY "_literals"
#else
#define ENTRY "literals"
#endif
__asm__(".text\n.p2align 10\n"
        ENTRY ":\nb 2f\n.p2align 3\n"
        "1: .long 0x80000001\n.long 0x12345678\n"
        "2: ldr x1, 1b\nldr w2, 1b\nldrsw x3, 1b\n"
        "subs x0, x0, #1\nb.ne 2b\nadd x0, x1, x2\nadd x0, x0, x3\nret\n");

#ifndef __APPLE__
extern void vector_copy(void *, const void *, size_t);
extern void fill64(void *);
extern void pipeline(void *, const void *);
extern char store_pc[], fill_pc[], load_pc[], last_pc[], resume_pc[];
__asm__(".text\n.p2align 6\n"
        "vector_copy: ldr q1, [x1], #16; subs x2, x2, #1\n"
        "store_pc: str q1, [x0], #16; b.ne vector_copy; ret\n"
        "fill64: movi v2.16b, #33; stp q2, q2, [x0, #32]\n"
        "fill_pc: stp q2, q2, [x0, #64]!; ret\n"
        ".p2align 6\n"
        "pipeline: mov x4, #7; mov x5, #8; mov x6, #9; mov x7, #10\n"
        "stp x4, x5, [x0, #16]; ldp x4, x5, [x1, #16]\n"
        "stp x6, x7, [x0, #32]\n"
        "load_pc: ldp x6, x7, [x1, #32]\n"
        "stp x8, x9, [x0, #48]; ldp x8, x9, [x1, #48]\n"
        "stp x10, x11, [x0, #64]!\nlast_pc: ldp x10, x11, [x1, #64]!\n"
        "resume_pc: ret\n");

static volatile sig_atomic_t caught;
static volatile uintptr_t expected_dst;
static void fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    uintptr_t at = (uintptr_t)info->si_addr;
    if (m->pc == (uintptr_t)store_pc && m->regs[0] == at && m->regs[1] == at - 16 &&
        m->regs[2] == 0 && (m->pstate & 0xf0000000u) == 0x60000000u) caught = 1;
    else if (m->pc == (uintptr_t)fill_pc && m->regs[0] + 64 == at) caught = 2;
    else if (m->pc == (uintptr_t)load_pc && m->regs[1] + 32 == at && m->regs[4] == 41 &&
             m->regs[5] == 42 && m->regs[6] == 9 && m->regs[7] == 10) caught = 3;
    else if (m->pc == (uintptr_t)last_pc && m->regs[1] + 64 == at && m->regs[0] == expected_dst &&
             m->regs[8] == 41 && m->regs[9] == 42) caught = 4;
    else _exit(11);
    m->pc = (uintptr_t)resume_pc;
}

static int edges(void) {
    struct sigaction action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) return 12;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int rw = PROT_READ | PROT_WRITE, flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned char *mem = mmap(NULL, 2 * page, rw, flags, -1, 0);
    if (mem == MAP_FAILED || mprotect(mem + page, page, PROT_NONE)) return 13;
    unsigned char *end = mem + page;
    vector_copy(end, end - 32, 1);
    if (caught != 1) return 14;
    fill64(end - 64);
    if (caught != 2 || end[-33]) return 15;
    for (int i = 1; i <= 32; ++i) if (end[-i] != 33) return 16;
    uint64_t *src = (uint64_t *)(end - 32), dst[10] = {0};
    src[2] = 41;
    src[3] = 42;
    pipeline(dst, src);
    if (caught != 3 || dst[2] != 7 || dst[3] != 8 || dst[4] != 9 || dst[5] != 10 || dst[6]) return 17;
    expected_dst = (uintptr_t)(dst + 8);
    pipeline(dst, end - 64);
    if (caught != 4) return 21;
    // LDR W0,pc+8; RET; literal. Reuse the exact same guest PC.
    uint32_t *code = (uint32_t *)mem;
    for (unsigned i = 1; i <= 5; ++i) {
        if (mprotect(mem, page, rw)) return 18;
        code[0] = 0x18000040;
        code[1] = 0xd65f03c0;
        code[2] = i;
        __builtin___clear_cache((char *)code, (char *)(code + 3));
        if (mprotect(mem, page, PROT_READ | PROT_EXEC)) return 19;
        for (int j = 0; j < 32; ++j) if (((unsigned (*)(void))code)() != i) return 20;
    }
    // The same LDR form reading a different, writable unit must stay live.
    if (mprotect(mem, page, rw) || mprotect(end, page, rw)) return 22;
    code[0] = 0x18000000u | (uint32_t)(page / 4) << 5;
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    if (mprotect(mem, page, PROT_READ | PROT_EXEC)) return 23;
    for (unsigned i = 11; i <= 42; ++i) {
        *(volatile uint32_t *)end = i;
        if (((unsigned (*)(void))code)() != i) return 24;
    }
    return munmap(mem, 2 * page);
}
#endif

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int main(void) {
#ifndef __APPLE__
#ifdef VMIA_BULK_DYNAMIC
    // The compiler can link its own hidden memcpy even in a dynamic ELF.
    copy_bytes = dlsym(RTLD_DEFAULT, "memcpy");
    fill_bytes = dlsym(RTLD_DEFAULT, "memset");
    if (!copy_bytes || !fill_bytes) return 25;
#endif
    int error = edges();
    if (error) return error;
#endif
    enum { n = 65536, reps = 128 };
    static unsigned char a[n + 64], b[n + 64];
    for (size_t i = 0; i < sizeof(a); ++i) a[i] = (unsigned char)(i * 73 + i / 257);
    for (size_t i = 0; i < 48; ++i) {
        size_t length = i < 16 ? i : (i < 32 ? i + 113 : n - i);
        unsigned char *dst = b + 1 + (i & 15);
        const unsigned char *src = a + (i * 7 % 16);
        dst[-1] = dst[length] = 91;
        if (copy_bytes(dst, src, length) != dst || memcmp(dst, src, length) ||
            dst[-1] != 91 || dst[length] != 91) return 2;
        int value = i & 1 ? 0 : 123;
        if (fill_bytes(dst, value, length) != dst || dst[-1] != 91 || dst[length] != 91) return 3;
        for (size_t j = 0; j < length; ++j) if (dst[j] != value) return 4;
    }
    uint64_t start = now();
    for (int i = 0; i < reps; ++i) copy_bytes(b + 3, a + 5, n);
    uint64_t copied = now();
    if (memcmp(a + 5, b + 3, n)) return 5;
    uint64_t mid = now();
    for (int i = 0; i < reps; ++i) fill_bytes(b + 1, i + 1, n);
    uint64_t filled = now();
    for (int i = 1; i <= n; ++i) if (b[i] != reps) return 6;
    uint64_t begin = now();
    if (literals(500000) != UINT64_C(0x1234567880000003)) return 7;
    printf("bulk cpu_us copy=%llu fill=%llu literal=%llu\n",
           (unsigned long long)((copied - start) / 1000), (unsigned long long)((filled - mid) / 1000),
           (unsigned long long)((now() - begin) / 1000));
    return 0;
}

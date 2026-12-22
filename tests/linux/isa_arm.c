// AArch64 functions an x86-64 program runs on its own threads through /dev/vmia-isa (isa_call.c,
// runtime/refactor/60-native-bridge.md). Built twice by run.sh: as a position-independent blob with
// no C library (isa_arm.ld), which isa_call.c embeds, and with ISA_ORACLE as an AArch64 program that
// prints what the functions that only compute return, for qemu-aarch64 to run: isa_call prints the
// same lines from what the device returned.
#include <stddef.h>
#include <stdint.h>

#include "isa_arm.h"

#define HIDDEN __attribute__((visibility("hidden"), noinline))

HIDDEN void arm_empty(void) {}

static uint64_t rotl(uint64_t value, unsigned by) { return value << (by & 63) | value >> (-by & 63); }

// Eight integer arguments: x0..x7.
HIDDEN uint64_t arm_mix(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g,
                        uint64_t h) {
    uint64_t x = a * 0x9e3779b97f4a7c15ull + rotl(b, 13);
    x ^= c / (d | 1);
    x += (uint64_t)((int64_t)e % (int64_t)(f | 1));
    x = rotl(x, 31) * (g | 1);
    return x ^ h ^ (uint64_t)__builtin_popcountll(x) ^ (uint64_t)__builtin_clzll(x | 1) << 8;
}

HIDDEN uint64_t arm_collatz(uint64_t n) {
    uint64_t steps = 0;
    while (n != 1) {
        n = n & 1 ? 3 * n + 1 : n >> 1;
        ++steps;
    }
    return steps;
}

// Floating-point arguments in d0, d1, s2, an integer beside them in w0; the result in d0.
HIDDEN double arm_poly(double x, double y, float z, int n) {
    double sum = 0;
    for (int i = 1; i <= n; ++i) sum = sum * x + __builtin_sqrt(y * i) / (double)(z + (float)i);
    return __builtin_fma(sum, x, y) - (double)(int64_t)(sum / 3);
}

// Eight single-precision arguments: s0..s7.
HIDDEN float arm_fsum(float a, float b, float c, float d, float e, float f, float g, float h) {
    return ((a * b + c) / d - e) * f + g / h;
}

// What a compiler makes AdvSIMD of.
HIDDEN uint64_t arm_bytes(const uint8_t *bytes, size_t count) {
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i) sum += (uint64_t)bytes[i] * (bytes[i] ^ 0x5a);
    return sum;
}

static inline long svc(long number, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
    return x0;
}

// Any system call, by its AArch64 number.
HIDDEN long arm_svc(long number, long a, long b, long c, long d, long e, long f) {
    return svc(number, a, b, c, d, e, f);
}

enum { SYS_write = 64, SYS_fstat = 80, SYS_getpid = 172, SYS_gettid = 178, SYS_munmap = 215, SYS_mmap = 222 };

// write, getpid, gettid, and an anonymous mapping it uses and unmaps. Returns the sum of what it
// stored in the mapping, or a negative number that says which step failed; *pid and *tid are what
// the kernel said.
HIDDEN long arm_system(int fd, const char *text, long size, long *pid, long *tid) {
    if (svc(SYS_write, fd, (long)text, size, 0, 0, 0) != size) return -1;
    *pid = svc(SYS_getpid, 0, 0, 0, 0, 0, 0);
    *tid = svc(SYS_gettid, 0, 0, 0, 0, 0, 0);
    enum { BYTES = 3 * 4096 };
    long at = svc(SYS_mmap, 0, BYTES, 3 /* PROT_READ | PROT_WRITE */, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, -1, 0);
    if (at < 0 && at > -4096) return -2;
    volatile uint32_t *words = (volatile uint32_t *)at;
    long sum = 0;
    for (long i = 0; i < BYTES / 4; ++i) words[i] = (uint32_t)(i * 7 + 1);
    for (long i = 0; i < BYTES / 4; ++i) sum += words[i];
    if (svc(SYS_munmap, at, BYTES, 0, 0, 0, 0)) return -3;
    return sum;
}

// fstat into the caller's buffer: AArch64's struct stat, which is not x86-64's.
HIDDEN long arm_fstat(int fd, void *out) { return svc(SYS_fstat, fd, (long)out, 0, 0, 0, 0); }

// hvc #1 with a value in x0, and what came back in x0 goes on: the caller answered it, with a call
// of its own into AArch64 code on the way.
HIDDEN uint64_t arm_nest(uint64_t value);
__asm__(".text\n"
        ".globl arm_nest\n.hidden arm_nest\n.type arm_nest,%function\n"
        "arm_nest:\n"
        "    stp x29, x30, [sp, #-32]!\n"
        "    str x19, [sp, #16]\n"
        "    mov x19, x0\n"
        "    hvc #1\n"
        ".globl arm_nest_after\n.hidden arm_nest_after\n"
        "arm_nest_after:\n"
        "    add x0, x0, x0, lsl #1\n" // 3 * the answer
        "    add x0, x0, x19\n"        // + the argument, kept in a register across the exit
        "    ldr x19, [sp, #16]\n"
        "    ldp x29, x30, [sp], #32\n"
        "    ret\n"
        // The flags across an exit: compares, leaves with hvc #2, and returns the flags it came back
        // with as N, Z, C, V in bits 3..0.
        ".globl arm_flags\n.hidden arm_flags\n.type arm_flags,%function\n"
        "arm_flags:\n"
        "    cmp x0, x1\n"
        "    hvc #2\n"
        "    mrs x0, nzcv\n"
        "    lsr x0, x0, #28\n"
        "    ret\n"
        ".globl arm_tls\n.hidden arm_tls\n.type arm_tls,%function\n"
        "arm_tls:\n"
        "    mrs x0, tpidr_el0\n"
        "    mrs x1, fpcr\n"
        "    add x0, x0, x1\n"
        "    ret\n"
        ".globl arm_return\n.hidden arm_return\n.type arm_return,%function\n"
        "arm_return:\n"
        "    hvc #0\n");
extern const char arm_nest_after[] __attribute__((visibility("hidden")));
HIDDEN uint64_t arm_flags(uint64_t a, uint64_t b);
HIDDEN uint64_t arm_tls(void);
HIDDEN void arm_return(void);

HIDDEN uint64_t arm_load(const volatile uint64_t *from) { return *from; }

HIDDEN void arm_store(volatile uint32_t *to, uint32_t value) { *to = value; }

// Spins until *stop is not 0, then reads one byte of `fd` when it is not negative: what read returned.
HIDDEN long arm_spin(const volatile uint32_t *stop, int fd, char *byte) {
    while (!*stop) {}
    return fd < 0 ? 0 : svc(63 /* read */, fd, (long)byte, 1, 0, 0, 0);
}

#ifndef ISA_ORACLE
__asm__(".section .head,\"a\"\n"
        ".globl isa_head\n"
        "isa_head:\n"
        "    .quad arm_return - isa_head\n"
        "    .quad arm_empty - isa_head\n"
        "    .quad arm_mix - isa_head\n"
        "    .quad arm_collatz - isa_head\n"
        "    .quad arm_poly - isa_head\n"
        "    .quad arm_fsum - isa_head\n"
        "    .quad arm_bytes - isa_head\n"
        "    .quad arm_svc - isa_head\n"
        "    .quad arm_system - isa_head\n"
        "    .quad arm_fstat - isa_head\n"
        "    .quad arm_nest - isa_head\n"
        "    .quad arm_nest_after - isa_head\n"
        "    .quad arm_flags - isa_head\n"
        "    .quad arm_tls - isa_head\n"
        "    .quad arm_load - isa_head\n"
        "    .quad arm_spin - isa_head\n"
        "    .quad arm_store - isa_head\n"
        ".text\n");
#else
#include <stdio.h>
#include <string.h>

#include "isa_values.h"

int main(void) {
    isa_values(arm_mix, arm_collatz, arm_poly, arm_fsum, arm_bytes);
    return 0;
}
#endif

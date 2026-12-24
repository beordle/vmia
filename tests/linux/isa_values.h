// The lines isa_call (x86-64, through /dev/vmia-isa) and isa_arm's oracle (AArch64, under
// qemu-aarch64) both print: the functions of isa_arm.c that only compute, with the same arguments.
#ifndef TESTS_LINUX_ISA_VALUES_H
#define TESTS_LINUX_ISA_VALUES_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t IsaMix(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t IsaCollatz(uint64_t);
typedef double IsaPoly(double, double, float, int);
typedef float IsaFsum(float, float, float, float, float, float, float, float);
typedef uint64_t IsaBytes(const uint8_t *, size_t);

static inline void isa_values(IsaMix *mix, IsaCollatz *collatz, IsaPoly *poly, IsaFsum *fsum, IsaBytes *bytes) {
    for (uint64_t i = 0; i < 6; ++i) {
        uint64_t s = i * 0x0123456789abcdefull + 3;
        printf("mix %llu %016llx\n", (unsigned long long)i,
               (unsigned long long)mix(s, ~s, s << 7 | i, s >> 9, (uint64_t)-(int64_t)(s >> 3), i * 977 + 5, s ^ 0xffff, i));
    }
    static const uint64_t starts[] = {1, 27, 97, 871, 6171, 837799};
    for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i)
        printf("collatz %llu %llu\n", (unsigned long long)starts[i], (unsigned long long)collatz(starts[i]));
    for (int n = 0; n < 5; ++n) {
        double value = poly(1.0 + n * 0.125, 2.5 * (n + 1), 0.75f * (float)(n + 1), 3 + 4 * n);
        uint64_t bits;
        memcpy(&bits, &value, sizeof(bits));
        printf("poly %d %016llx\n", n, (unsigned long long)bits);
    }
    for (int n = 1; n < 4; ++n) {
        float f = (float)n;
        float value = fsum(1.5f * f, 2.25f, f / 3, 7.0f, 0.1f * f, 3.0f, 1.0f, f + 0.5f);
        uint32_t bits;
        memcpy(&bits, &value, sizeof(bits));
        printf("fsum %d %08x\n", n, (unsigned)bits);
    }
    static uint8_t data[1000];
    for (unsigned i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(i * 31 + 7);
    printf("bytes %llu %llu\n", (unsigned long long)bytes(data, sizeof(data)), (unsigned long long)bytes(data + 3, 61));
}

#endif

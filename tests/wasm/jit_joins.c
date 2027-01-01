// A program that becomes hot a part at a time, and then goes on in all of its parts at once
// (jit_joins.mjs): the live JIT makes a module of each part as it does, and the last loop goes from
// one to the next for every few blocks it runs.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint32_t (*Part)(uint32_t);
// Enough blocks for a module of its own, none of which another part has.
#define PART(k)                                                          \
    __attribute__((noinline)) static uint32_t part_##k(uint32_t x) {     \
        for (uint32_t i = 0; i < 2 + (x & 1); ++i) {                     \
            __asm__ volatile("" : "+r"(x));                              \
            if (x & 4) x = x * 5 + k;                                    \
            else x ^= x >> 7;                                            \
            __asm__ volatile("" : "+r"(x));                              \
            if (x & 32) x += 0x9e3779b9u ^ (k * 131u);                   \
            else x = x << 3 | x >> 29;                                   \
            __asm__ volatile("" : "+r"(x));                              \
        }                                                                \
        return x;                                                        \
    }
#define PARTS(X) \
    X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) \
    X(20) X(21) X(22)
PARTS(PART)
#define NAME(k) part_##k,
static Part volatile parts[] = {PARTS(NAME)};

int main(int argc, char **argv) {
    enum { COUNT = sizeof parts / sizeof parts[0] };
    const uint32_t rounds = argc > 1 ? (uint32_t)atoi(argv[1]) : 1000000;
    uint32_t x = 1;
    for (uint32_t have = 1; have <= COUNT; ++have)
        for (uint32_t i = 0; i < 4000; ++i) x = parts[have - 1](x);
    for (uint32_t i = 0; i < rounds; ++i)
        for (uint32_t k = 0; k < COUNT; ++k) x = parts[k](x);
    printf("%08x\n", x);
    return 0;
}

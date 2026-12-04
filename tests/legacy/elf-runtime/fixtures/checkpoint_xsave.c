#define _GNU_SOURCE
#include "checkpoint_abi.h"

#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static void check(int ok, const char *message) {
    if (ok) return;
    fprintf(stderr, "checkpoint XSAVE: %s\n", message);
    exit(1);
}

int main(int argc, char **argv) {
    enum { AREA = 16384, HEADER = 512, XTILECFG = 17, XTILEDATA = 18 };
    check(argc == 2 && (!strcmp(argv[1], "avx512") || !strcmp(argv[1], "amx")), "expected avx512 or amx");
    int amx = !strcmp(argv[1], "amx");
    uint32_t mask = amx ? (1u << XTILECFG) | (1u << XTILEDATA) : 7u << 5;
    unsigned a, b, c, d;
    check(__get_cpuid(1, &a, &b, &c, &d) && (c & bit_OSXSAVE), "kernel lacks OSXSAVE");
    __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    check((a & mask) == mask, "target CPU or kernel has not enabled the requested XSAVE components");
    if (amx) {
        check(syscall(SYS_arch_prctl, 0x1023, XTILEDATA) == 0, "kernel denied AMX permission");
        _Alignas(64) const unsigned char config[64] = {[0] = 1, [16] = 64, [48] = 1};
        __asm__ volatile("ldtilecfg (%0)\n\ttilezero %%tmm0" : : "r"(config) : "memory");
    }
    _Alignas(64) unsigned char before[AREA] = {0}, after[AREA] = {0};
    uint64_t features = mask;
    memcpy(before + HEADER, &features, sizeof(features));
    unsigned offsets[32] = {0}, sizes[32] = {0};
    for (unsigned i = 2; i < 32; ++i) {
        if (!(mask & (1u << i))) continue;
        unsigned size, offset;
        check(__get_cpuid_count(0xd, i, &size, &offset, &c, &d) && size && offset >= 576 &&
              offset <= AREA && size <= AREA - offset, "invalid CPUID layout");
        offsets[i] = offset;
        sizes[i] = size;
        if (i == XTILECFG) {
            check(size >= 64, "invalid tile configuration width");
            before[offset] = 1;
            before[offset + 16] = 64;
            before[offset + 48] = 1;
        } else {
            unsigned filled = i == XTILEDATA ? 64 : size;
            check(filled <= size, "invalid tile data width");
            for (unsigned j = 0; j < filled; ++j) before[offset + j] = (unsigned char)(1 + (j + i) % 251);
        }
    }
    long result;
    // Keep the checkpoint syscall between XRSTOR and XSAVE so the compiler
    // and libc never get a chance to reuse the register values under test.
    __asm__ volatile(
        "mov %[mask], %%eax\n\txor %%edx, %%edx\n\txrstor64 (%[before])\n\t"
        "mov %[number], %%eax\n\tsyscall\n\tmov %%rax, %[result]\n\t"
        "mov %[mask], %%eax\n\txor %%edx, %%edx\n\txsave64 (%[after])"
        : [result] "=&r" (result)
        : [mask] "r" (mask), [number] "i" (VMIA_LINUX_CHECKPOINT_SYSCALL),
          [before] "r" (before), [after] "r" (after)
        : "rax", "rdx", "rcx", "r11", "cc", "memory");
    check(result == 0, "checkpoint syscall did not resume successfully");
    memcpy(&features, after + HEADER, sizeof(features));
    check((features & mask) == mask, "restored XSAVE mask is incomplete");
    for (unsigned i = 2; i < 32; ++i)
        if (sizes[i]) check(!memcmp(before + offsets[i], after + offsets[i], sizes[i]), "restored component differs");
    printf("%s XSAVE state restored exactly\n", argv[1]);
    return 0;
}

// Compare the exact XMM bits and sticky flags across all three execution tiers.
// The loop must remain in the guest even when the host compiler can fold it.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef float Vec4 __attribute__((vector_size(16)));

int main(void) {
    Vec4 x = {0.125f, 2.375f, -5.5f, 0.875f};
    Vec4 scale = {0.9997f, 1.0001f, 1.0002f, 0.9998f};
    Vec4 delta = {0.00032f, -0.0077f, 0.013f, 0.0064f};
    uint32_t mx = 0x1f80;
    __asm__ volatile("ldmxcsr %0" : : "m"(mx));
    for (unsigned i = 0; i < 20000; ++i) {
        __asm__ volatile("mulps %1, %0\n\taddps %2, %0\n\tshufps $0x39, %0, %0"
                         : "+x"(x) : "x"(scale), "x"(delta));
    }
    uint32_t bits[4], first_mx;
    __asm__ volatile("stmxcsr %0" : "=m"(first_mx));
    memcpy(bits, &x, 16);
    // Check the mask and flag paths in the same hot loop as vector selection.
    Vec4 mask;
    uint32_t sign;
    unsigned char less;
    for (unsigned i = 0; i < 20000; ++i) {
        __asm__ volatile("minps %4, %0\n\tmaxps %5, %0\n\t"
                         "movaps %0, %1\n\tcmpltps %4, %1\n\tmovmskps %1, %2\n\t"
                         "ucomiss %4, %0\n\tsetb %3\n\tinsertps $0x90, %5, %0"
                         : "+&x"(x), "=&x"(mask), "=r"(sign), "=qm"(less)
                         : "x"(scale), "x"(delta) : "cc");
    }
    __asm__ volatile("stmxcsr %0" : "=m"(mx));
    printf("%x %u\n", sign, (unsigned)less);
    printf("%08x %08x %08x %08x %04x\n", bits[0], bits[1], bits[2], bits[3], first_mx);
    memcpy(bits, &x, 16);
    printf("%08x %08x %08x %08x %04x\n", bits[0], bits[1], bits[2], bits[3], mx);
    mx = 0x1fa0;
    __asm__ volatile("ldmxcsr %0" : : "m"(mx));
    for (unsigned i = 1; i <= 20000; ++i) {
        __asm__ volatile("cvtsi2ss %1, %0\n\tshufps $0, %0, %0\n\t"
                         "dpps $0x7f, %2, %0\n\tsqrtps %0, %0\n\t"
                         "cvtps2dq %0, %0\n\tcvtdq2ps %0, %0"
                         : "=&x"(x) : "r"(i), "x"(scale));
    }
    __asm__ volatile("stmxcsr %0" : "=m"(mx));
    memcpy(bits, &x, 16);
    printf("%08x %08x %08x %08x %04x\n", bits[0], bits[1], bits[2], bits[3], mx);
    return 0;
}

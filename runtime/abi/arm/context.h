#ifndef ELF_RUNTIME_ABI_ARM_CONTEXT_H
#define ELF_RUNTIME_ABI_ARM_CONTEXT_H

// The ARM (AArch32, EABI) guest's registers at a safe point (abi/guest_abi.h).

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct GuestContext GuestContext;

// CPSR's bits a program sees or changes (the mode bits are always user mode's, 0x10).
enum {
    ARM_CPSR_T = 1u << 5,
    ARM_CPSR_IT_LOW = 0xfc00u,      // IT[7:2]
    ARM_CPSR_GE = 0xf0000u,
    ARM_CPSR_IT_HIGH = 0x6000000u,  // IT[1:0]
    ARM_CPSR_Q = 1u << 27,
    ARM_CPSR_USER = 0x10,
};
#define ARM_CPSR_V (1u << 28)
#define ARM_CPSR_C (1u << 29)
#define ARM_CPSR_Z (1u << 30)
#define ARM_CPSR_N (1u << 31)

struct GuestContext {
    uint32_t r[16]; // r13 sp, r14 lr, r15 the pc without its Thumb bit, which is CPSR's T
    uint32_t cpsr;
    // r0 as the system call found it: a restarted call gets it back, for its result replaced it.
    uint32_t orig_r0;
    uint32_t fpscr;
    uint32_t reserved;
    // The engine's D0..D31, 8 bytes each, which signal frames copy and sigreturn writes back.
    unsigned char (*d)[8];
};

enum { GUEST_ARM_VECTOR_BYTES = 32 * 8 };

// Copies `from` into `to`, which keeps its own vector registers.
static inline void guest_context_copy(GuestContext *to, const GuestContext *from) {
    unsigned char (*d)[8] = to->d;
    *to = *from;
    to->d = d;
    if (from->d) memcpy(d, from->d, GUEST_ARM_VECTOR_BYTES);
}

#endif

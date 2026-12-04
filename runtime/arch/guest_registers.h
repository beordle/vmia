#ifndef VMIA_GUEST_REGISTERS_H
#define VMIA_GUEST_REGISTERS_H

#include <stdint.h>

/* Architectural state only. Host stack pointers, dispatch tables and kernel
 * signal frames belong to the backend that is executing this state. */
typedef struct {
    uint64_t x[31], sp, pc, pstate, tls;
    uint32_t fpsr, fpcr;
    unsigned char v[32][16];
} AArch64GuestRegisters;

enum {
    X86_GUEST_RAX, X86_GUEST_RBX, X86_GUEST_RCX, X86_GUEST_RDX,
    X86_GUEST_RSI, X86_GUEST_RDI, X86_GUEST_RBP, X86_GUEST_RSP,
    X86_GUEST_R8, X86_GUEST_R9, X86_GUEST_R10, X86_GUEST_R11,
    X86_GUEST_R12, X86_GUEST_R13, X86_GUEST_R14, X86_GUEST_R15,
    X86_GUEST_GPR_COUNT,
};

typedef struct {
    uint64_t gpr[X86_GUEST_GPR_COUNT], pc, flags, tls;
    uint64_t fp_features;
    /* Architectural x87 and SSE fields of the FXSAVE image. */
    unsigned char fp[416];
    unsigned char ymm_high[16][16];
    uint32_t pkru;
} X86GuestRegisters;

#endif

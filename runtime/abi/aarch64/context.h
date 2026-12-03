#ifndef ELF_RUNTIME_ABI_AARCH64_CONTEXT_H
#define ELF_RUNTIME_ABI_AARCH64_CONTEXT_H

// The AArch64 guest's registers at a safe point (abi/guest_abi.h).

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct GuestContext GuestContext;

struct GuestContext {
    // In the order of Linux's struct sigcontext: x0..x30, sp, pc, and the condition flags (NZCV,
    // in PSTATE's bits 28..31; the rest of PSTATE is not the guest's to see).
    uint64_t x[31];
    uint64_t sp, pc, pstate;
    // x0 as the system call found it: a restarted call gets it back, for its result replaced it.
    uint64_t orig_x0;
    uint32_t fpsr, fpcr;
    // The engine's V0..V31, 16 bytes each, which signal frames copy and sigreturn writes back.
    unsigned char (*v)[16];
};

enum { GUEST_AARCH64_VECTOR_BYTES = 32 * 16 };

// Copies `from` into `to`, which keeps its own vector registers.
static inline void guest_context_copy(GuestContext *to, const GuestContext *from) {
    unsigned char (*v)[16] = to->v;
    *to = *from;
    to->v = v;
    if (from->v) memcpy(v, from->v, GUEST_AARCH64_VECTOR_BYTES);
}

#endif

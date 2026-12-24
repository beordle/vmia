#ifndef ELF_RUNTIME_ABI_AARCH64_REGISTERS_H
#define ELF_RUNTIME_ABI_AARCH64_REGISTERS_H

// The AArch64 guest's struct GuestContext (context.h) for a file that includes another architecture's:
// a worker that runs AArch64 programs beside its own (worker/linux_x86_64.c) and hands their registers
// to core/ by address (kernel_darwin_syscall).

#include <stdint.h>

typedef struct GuestContext GuestContext;

typedef struct {
    uint64_t *x; // x0..x30
    uint64_t *sp, *pc, *pstate;
} GuestAarch64Registers;

GuestAarch64Registers guest_aarch64_registers(GuestContext *regs);

#endif

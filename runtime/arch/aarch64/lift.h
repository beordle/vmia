#ifndef ELF_RUNTIME_ARCH_AARCH64_LIFT_H
#define ELF_RUNTIME_ARCH_AARCH64_LIFT_H

// The AArch64 front end of the SSA IR (arch/ir/ir.h): lifts AArch64 instructions into an IrBlock
// over AArch64CpuState (cpu_state.h), ready for ir_interp.c or the WebAssembly AOT encoder.

#include "../ir/ir.h"

#include <stddef.h>
#include <stdint.h>

enum {
    AARCH64_LIFT_MAX_INSNS = 96,
    AARCH64_LIFT_PAGE = 4096,
};

typedef struct AArch64LiftSource {
    void *ctx;
    size_t (*fetch)(void *ctx, uint64_t pc, unsigned char *buf, size_t max);
} AArch64LiftSource;

typedef struct AArch64LiftOptions {
    unsigned max_insns; // 0: AARCH64_LIFT_MAX_INSNS
    int no_optimize;
    int superblock;
    int stop_at_call;
    int darwin;
} AArch64LiftOptions;

int aarch64_lift_block(IrBlock *b, uint64_t pc, const AArch64LiftSource *src, const AArch64LiftOptions *options);

#endif

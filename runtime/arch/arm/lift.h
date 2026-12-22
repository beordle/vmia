#ifndef ELF_RUNTIME_ARCH_ARM_LIFT_H
#define ELF_RUNTIME_ARCH_ARM_LIFT_H

// The ARM (AArch32) front end of the IR (arch/ir/ir.h): A32 and T32 (Thumb-2) instructions with
// VFPv4 and NEON into blocks over ArmCpuState (refactor/58-arm32.md).

#include "../ir/ir.h"

#include <stddef.h>
#include <stdint.h>

enum { ARM_LIFT_MAX_INSNS = 64 };

typedef struct ArmLiftSource {
    void *ctx;
    // Up to `max` bytes of executable guest memory at the address `at` (no Thumb bit).
    size_t (*fetch)(void *ctx, uint64_t at, unsigned char *buf, size_t max);
} ArmLiftSource;

typedef struct ArmLiftOptions {
    unsigned max_insns; // 0: ARM_LIFT_MAX_INSNS
    int no_optimize;
    int superblock; // goes on at the target of a direct branch
} ArmLiftOptions;

// Lifts the block at `pc` (arm_pc: with the execution state). 0, or -1 without memory.
int arm_lift_block(IrBlock *b, uint64_t pc, const ArmLiftSource *src, const ArmLiftOptions *options);

#endif

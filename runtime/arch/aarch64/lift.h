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
    const IrCuts *cuts; // where blocks end; NULL: nowhere in particular
    // The guest is a program of macOS's (arm64, arm64e): pointer authentication strips and never
    // fails, TPIDRRO_EL0 is the thread's pointer, the system registers and the matrix coprocessor it
    // uses are there, and so are the features it does not ask for (advsimd.h). A Linux program's code
    // must not see any of it.
    int darwin;
} AArch64LiftOptions;

int aarch64_lift_block(IrBlock *b, uint64_t pc, const AArch64LiftSource *src, const AArch64LiftOptions *options);

// For a front end over the same state whose instructions AArch64's compute (AArch32's VFP and Advanced
// SIMD, arch/aarch32/, refactor/58-aarch32.md section 3.5): one AArch64 instruction `insn` lifted into
// `b`, whose current instruction (ir_begin_insn) is at `pc`, a pc of that front end. Each returns 0
// when the instruction falls through, 1 when it ended the block: then with IR_TRAP_UNIMPLEMENTED at
// `pc` (info `insn`) when the word is not one this front end executes.
//
// An instruction of "Data processing - scalar floating-point and Advanced SIMD": as IR where this
// front end lowers it to IR without FPCR (the integer Advanced SIMD forms), else as aarch64_lift_helper.
int aarch64_lift_simd(IrBlock *b, uint64_t pc, uint32_t insn, const IrHelper *helper, uint64_t arg);
// A call of `helper` (one that executes an AArch64 word, as AARCH64_HELPER_FP_OP does) with the
// constant arguments insn, arg and 0, once the helper said at lift time that it executes `insn` with
// `arg` (its answer depends on the encoding alone).
int aarch64_lift_helper(IrBlock *b, uint64_t pc, uint32_t insn, const IrHelper *helper, uint64_t arg);

// lhs + rhs or lhs - rhs (two i32 or two i64) and, with `flags`, the NZCV of ADDS or SUBS as four
// i32 of 0 or 1, in the shapes a back end makes its own flags of (arch/ir/emit_x86_64.c): N and Z
// compare the result with 0, C compares the operands (SUBS) or the sum with an operand (ADDS), V is
// IR_SUBV or IR_ADDV. For AArch64's and AArch32's flag-setting additions and comparisons alike.
typedef struct AArch64Flags {
    IrValue n, z, c, v;
} AArch64Flags;
IrValue aarch64_lift_addsub(IrBlock *b, int is_sub, IrValue lhs, IrValue rhs, AArch64Flags *flags);

// Advanced SIMD structure loads and stores (LD1..LD4, ST1..ST4: multiple structures, one lane, one
// element to all lanes) at `base` (an i64 address; fl its IR_MEM_* flags), for AArch64's and AArch32's
// (VLD1..VLD4, VST1..VST4) registers alike: the loads or the store first (the exit points), then the
// registers' writes; the base's writeback is the caller's. Register i of the list is `bytes` bytes (8:
// the D form, 16: the Q form) at slot[i]; zero_hi: writing 8 bytes also zeroes the 8 above (AArch64's
// V registers, not AArch32's D).
typedef struct AArch64StructRegs {
    uint32_t slot[4];
    unsigned bytes;
    int zero_hi;
} AArch64StructRegs;
// The registers LD1..LD4 (multiple structures) of AArch64's opcode (bits 15:12) and size transfer
// with Q `q`; 0 when the encoding is reserved.
unsigned aarch64_struct_multiple_regs(unsigned opcode, unsigned size, unsigned q);
// Multiple structures (opcode as above, which it must allow), with Q = regs->bytes == 16.
void aarch64_lift_struct_multiple(IrBlock *b, unsigned load, unsigned opcode, unsigned size, IrValue base,
                                  unsigned fl, const AArch64StructRegs *regs);
// One structure of nregs elements of 1 << size bytes, each to every lane of its register (LD1R..LD4R).
void aarch64_lift_struct_replicate(IrBlock *b, unsigned nregs, unsigned size, IrValue base, unsigned fl,
                                   const AArch64StructRegs *regs);
// One structure of nregs elements of eb bytes, to or from lane `lane` of its registers.
void aarch64_lift_struct_lane(IrBlock *b, unsigned load, unsigned nregs, unsigned eb, unsigned lane, IrValue base,
                              unsigned fl, const AArch64StructRegs *regs);

#endif

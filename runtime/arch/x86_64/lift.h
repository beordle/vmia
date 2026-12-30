#ifndef ELF_RUNTIME_ARCH_X86_64_LIFT_H
#define ELF_RUNTIME_ARCH_X86_64_LIFT_H

// The x86-64 front end of the IR (refactor/37-ir.md): guest code, decoded by decode.c, to an IR
// block (arch/ir/ir.h) over the state of cpu_state.h. The integer instructions, memory, control
// flow, the flags, the string instructions (lift.c), x87 (lift_x87.c), MMX and SSE to SSE4.2
// (lift_sse.c, sse.c), covering the x86-64-v2 baseline; anything else ends the block with a trap
// that raises SIGILL (IR_TRAP_UNIMPLEMENTED),
// and an instruction the guest's CPU model lacks with IR_TRAP_ILLEGAL, as the shadow translator
// does (insn_isa.h).
//
// A block ends at the first instruction that leaves it (a jump, a call, a return, a system call, a
// trap), before a REP string instruction that is not its first (which is a block of its own: one
// iteration, then a branch back to itself), at max_insns, and before an instruction that starts
// on another page than the first (a superblock goes on: X86LiftOptions.superblock). The flags are explicit (each instruction writes what it sets)
// and the block is optimized (ir_optimize) before it is returned.

#include "decode.h"
#include "../ir/ir.h"
#include "../../abi/isa_policy.h"

#include <stddef.h>
#include <stdint.h>

enum {
    X86_LIFT_MAX_INSNS = 64,
    X86_LIFT_PAGE = 4096,
};

typedef struct X86LiftSource {
    void *ctx;
    // Copies up to `max` bytes of guest code at `pc` into `buf`; returns how many it could (fewer
    // where the code is not readable).
    size_t (*fetch)(void *ctx, uint64_t pc, unsigned char *buf, size_t max);
} X86LiftSource;

typedef struct X86LiftOptions {
    const GuestIsaPolicy *policy; // what the guest's CPU model allows; NULL: every instruction
    unsigned max_insns;           // 0: X86_LIFT_MAX_INSNS
    int no_optimize;              // leave the block as lifted (tests of the optimizer)
    // A superblock: the block goes on across direct jumps and calls, and past conditional branches,
    // which leave it by an EXIT_IF to their target; across pages too. Its code is then several
    // runs (IrBlock.ranges), up to max_insns instructions in all, and no instruction twice.
    int superblock;
    int compat;                   // 32-bit compatibility mode (CS 0x23)
    // Scalar SSE floating point as IR operations behind guards, the exact helper behind them
    // (lift_sse.c): for a tier that compiles the IR, where it is many times faster than the
    // helper's call; an interpreter runs the one call faster than the guards' operations.
    int inline_float;
    // The engine runs an instruction that a block leaves with IR_TRAP_RETRY from a block lifted
    // without this. With inline_float, x87 instructions are IR operations too (lift_x87_inline.c).
    int may_retry;
    // With may_retry, a block with x87 instructions in two versions (lift_x87_inline.c): one that
    // assumes the usual control word and usual values in the registers, looks at the start whether
    // that holds (IR_TRAP_ASSUMED) and does no more than that case takes, whose IrBlock.full does
    // everything. For a back end that goes from the one to the other. The one that assumes may leave
    // the x87's empty registers with other contents than the instructions do.
    int versions;
    // End a superblock at a direct CALL instead of inlining into the callee, preserving
    // IR_HINT_CALL / pc_false for Return Address Stack prediction and shared callee compilation.
    int stop_at_call;
    const IrCuts *cuts; // where blocks end; NULL: nowhere in particular
    // Whether the guest may write the code at [pc, pc + len) without a system call (asked with
    // X86LiftSource.ctx; NULL: it may not). A superblock goes on neither from such code nor into it: a
    // program that changes its own code sees the change once it has jumped (Intel's manual, volume 3,
    // "Handling Self- and Cross-Modifying Code"), and an engine looks for one as a block starts.
    int (*writable)(void *ctx, uint64_t pc, size_t len);
} X86LiftOptions;

// Lifts the block at `pc` into `b` (whose guest is x86_ir_guest; reset first). 0, or -1 when
// memory ran out.
int x86_lift_block(IrBlock *b, uint64_t pc, const X86LiftSource *src, const X86LiftOptions *options);

// The flags (X86_FLAG_*) that the instruction leaves undefined as Intel's manual says, which the
// front end leaves as they were, and that a test against a CPU compares no further. Shifts and
// rotates by CL count as by more than 1.
uint32_t x86_lift_undefined_flags(const unsigned char *bytes, const X86Decoded *d);

#endif

#ifndef ELF_RUNTIME_RECOMPILER_FUNC_H
#define ELF_RUNTIME_RECOMPILER_FUNC_H

// A function as the recompiler sees it (refactor/63-recompiler.md, section 0.3): the blocks of the
// IR (arch/ir/ir.h) that are reached from one entry without leaving through a call, a return, an
// indirect jump nobody saw the targets of, a system call or a trap. It knows no guest architecture
// and no runtime: the code and what a run saw come through RcSource.
//
// What is in a function is decided by its direct edges alone: a jump, both sides of a branch, an
// EXIT_IF to an address, the instruction after a call or a system call (where the guest goes on
// when the callee returns), and where a run saw an indirect jump go (RcSource). A direct jump to another function's code (a tail call) makes that
// code blocks of this function too: the same bytes may be blocks of several functions, and
// running either copy is the same.

#include "../arch/ir/ir.h"

#include <stddef.h>
#include <stdint.h>

// What the recompiler asks whoever knows the program: its code, and the facts a run saw. Facts only
// add blocks to a function; without one the code behind it leaves the function and nothing is wrong.
typedef struct RcSource {
    void *ctx;
    // Lifts the block at `pc` into `b` (initialized, of the guest the function is built for). 0, or
    // not 0 when there is no code the front end can lift there.
    int (*lift)(void *ctx, IrBlock *b, uint64_t pc);
    // Where the indirect jump that ends the block at `pc` was seen to go (a jump, not a call or a
    // return: a jump table's cases, a tail call): the number of addresses, at *targets. NULL: none known.
    size_t (*jump_targets)(void *ctx, uint64_t pc, const uint64_t **targets);
} RcSource;

typedef struct RcFunc {
    const IrGuest *guest;
    uint64_t entry;
    IrBlock **blocks; // sorted by pc; blocks[i]->pc are distinct
    size_t nblocks, cap;
    int truncated;    // max_blocks was reached: edges to blocks that are not here leave the function
} RcFunc;

// Builds the function at `entry`: at most max_blocks blocks. 0, or -1 when the entry itself does
// not lift or memory ran out (the function is then empty and needs no rc_func_destroy).
int rc_func_build(RcFunc *f, const IrGuest *guest, uint64_t entry, const RcSource *source, size_t max_blocks);
void rc_func_destroy(RcFunc *f);

// The block that starts at pc, or NULL.
const IrBlock *rc_func_block(const RcFunc *f, uint64_t pc);

// Where the guest goes on after the block's last instruction when its terminator is a call
// (IR_HINT_CALL): the address after the block's bytes.
static inline uint64_t rc_block_end(const IrBlock *b) {
    return b->nranges ? b->ranges[b->nranges - 1].pc + b->ranges[b->nranges - 1].len : b->pc + b->len;
}

#endif

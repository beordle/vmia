#ifndef ELF_RUNTIME_RECOMPILER_FUNC_H
#define ELF_RUNTIME_RECOMPILER_FUNC_H

// A function as the recompiler sees it (refactor/63-recompiler.md, section 0.3): the blocks of the
// IR (arch/ir/ir.h) that are reached from one entry without leaving through a call, a return, an
// indirect jump nobody saw the targets of, a system call or a trap. It knows no guest architecture
// and no runtime: the code and what a run saw come through RcSource.
//
// What is in a function is decided by its direct edges alone: a jump, both sides of a branch, an
// EXIT_IF to an address, the instruction after a call or a system call (where the guest goes on
// when the callee returns), and where a run saw an indirect jump go (RcSource). A jump to the entry of
// another function of the program leaves the function (a tail call: the function returns what
// that one returns). A jump into code that is no function's entry makes that code blocks of this
// function too: the same bytes may be blocks of several functions, and running either copy is
// the same.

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
    // The bytes at addr of the program as it is loaded, where nothing it does can change them (its
    // constants): how many of the n there are. What a switch's table holds (switch.h). NULL: none known.
    size_t (*constant)(void *ctx, uint64_t addr, unsigned char *buf, size_t n);
    // The same of the indirect call that ends the block at `pc`: the functions it was seen to call.
    size_t (*call_targets)(void *ctx, uint64_t pc, const uint64_t **targets);
    // Whether a run saw the register at state `offset` hold something that is no address (neither
    // zero nor an address of mapped memory) when the function at `entry` was called (result 0) or
    // when it returned (result 1). NULL: no run says. Such a register is not called an address
    // (types.h), whatever the code does with it on a path the run did not take.
    int (*not_address)(void *ctx, uint64_t entry, uint32_t offset, int result);
    // What a run saw depend on the register at state `offset` as the function at `entry` was called
    // with it. The run called the function, and called it again from the same registers and memory
    // with another value in that register alone; both calls returned. `on` is the register (its
    // offset in the state) asked about as the function returned, or RC_ON_MEMORY (memory that is
    // still somebody's when the function has returned: not the stack below where it returned to),
    // or RC_ON_LEAVING (the second call did not return, or not to the same place with the same
    // stack pointer); the result is whether that differed between the two calls. With RC_ON_CALLS
    // the result is how many such calls of the function there were, whatever `offset`. NULL: no
    // run says. What differs is used: a register a run saw the function depend on is one it takes
    // (stack.h), whatever the code looks like; one no run saw it depend on may still be read on a
    // path the runs did not take.
    int (*depends)(void *ctx, uint64_t entry, uint32_t offset, uint32_t on);
    // How many arguments the system call that ends the block at `pc` reads: the most of the calls
    // a run saw made there, which is the kernel's to know (what each call reads). Negative: no run
    // made one there, or made one whoever answers does not know. NULL: nobody says. Without it a
    // system call is handed the registers as somebody unknown is (stack.h).
    int (*syscall_arguments)(void *ctx, uint64_t pc);
    // How many arguments the system call `number` reads, which the kernel knows without a run: asked
    // where the code itself says the number. Some read more or fewer by what another argument is:
    // `second` is the second one where the code says it too, else NULL. Negative, or NULL: nobody says.
    int (*syscall_reads)(void *ctx, uint64_t number, const uint64_t *second);
    // Where the program itself lies as it is loaded, its code and its data: `images` ranges. A
    // constant that is an address there is where something is, not a distance (rc_program_address).
    // None: nobody says.
    const struct RcRange { uint64_t from, to; } *image;
    size_t images;
    // Whether it is only a guess that there is a function at `entry` (entries.h). It is built and
    // written like any other, but is no evidence of how the program's functions behave. NULL: none is.
    int (*guessed)(void *ctx, uint64_t entry);
} RcSource;
typedef struct RcRange RcRange;
#define RC_ON_MEMORY (UINT32_MAX - 1)
#define RC_ON_LEAVING (UINT32_MAX - 2)
#define RC_ON_CALLS (UINT32_MAX - 3)

// An edge of a function's control flow: from the block `from` to the block `to` (indices of blocks).
typedef enum {
    RC_EDGE_JUMP,          // a direct jump
    RC_EDGE_TAKEN,         // a branch, its condition true
    RC_EDGE_NOT_TAKEN,     // and false
    RC_EDGE_EXIT_IF,       // the EXIT_IF to an address at operation `op`, taken
    RC_EDGE_AFTER_CALL,    // where the guest goes on when the block's call returns
    RC_EDGE_AFTER_SYSCALL, // and its system call
    RC_EDGE_ADDRESS,       // where the block's indirect jump goes (RcJump)
} RcEdgeKind;

typedef struct RcEdge {
    uint32_t from, to;
    uint32_t op;  // RC_EDGE_EXIT_IF: the operation; else the block's nops
    uint8_t kind; // RcEdgeKind
} RcEdge;

// A call a block ends with. `target` is where a direct call goes; an indirect one has 0 there and
// the addresses a run saw it go to (RcSource.call_targets) in seen[].
typedef struct RcCall {
    uint32_t block;
    uint8_t indirect;
    uint64_t target, ret; // ret: where the guest goes on when it returns
    uint64_t *seen;
    size_t nseen;
} RcCall;

// An indirect jump a block ends with that is neither a call nor a return, and where it goes: where a
// run saw it go (RcSource.jump_targets) and where its table says (switch.h), other functions'
// entries among them. `all`: there is nowhere else, by the function's own code. `back`: the block
// leaves with a stack pointer it read from memory: it goes back into some function that is still to
// return, to where a call of that one returns to; `at` is empty, for that is no place of its own.
typedef struct RcJump {
    uint64_t pc; // of the block
    uint8_t all, back;
    uint64_t *at;
    size_t n;
} RcJump;

typedef struct RcFunc {
    const IrGuest *guest;
    uint64_t entry;
    IrBlock **blocks; // sorted by pc; blocks[i]->pc are distinct
    size_t nblocks, cap;
    int guessed;      // RcSource.guessed
    int truncated;    // max_blocks was reached: edges to blocks that are not here leave the function
    // The control flow between the blocks: edges sorted by `from` (out[i] to out[i + 1] are block
    // i's), and the same edges by `to` (in[i] to in[i + 1] index into by_to).
    RcEdge *edges;
    uint32_t *out, *in, *by_to;
    size_t nedges;
    RcCall *calls; // by block
    size_t ncalls;
    RcJump *jumps; // by pc
    size_t njumps;
    // An indirect jump may go where nobody knows (RcJump.all is 0): the function can be left to
    // code nobody knows.
    int open;
} RcFunc;

// Builds the function at `entry`: at most max_blocks blocks. `entries` (sorted; NULL: none) are
// the entries of the program's functions: a direct jump to one that is not its own, and an
// indirect jump seen to go to one, leaves the function there. 0, or -1 when the entry itself does
// not lift or memory ran out (the function is then empty and needs no rc_func_destroy). `own`: where
// the function's code lies, for a switch whose table nothing says the length of (switch.h); NULL:
// from its entry to the next of `entries` that is no guess, when they are given.
int rc_func_build(RcFunc *f, const IrGuest *guest, uint64_t entry, const RcSource *source, const uint64_t *entries, size_t nentries,
                  const RcRange *own, size_t max_blocks);
void rc_func_destroy(RcFunc *f);

// The block that starts at pc, or NULL.
const IrBlock *rc_func_block(const RcFunc *f, uint64_t pc);
// Where the indirect jump of the block at pc goes, or NULL when it has none that is neither a call nor a return.
const RcJump *rc_func_jump(const RcFunc *f, uint64_t pc);
// Its index in blocks[], or UINT32_MAX.
uint32_t rc_func_block_index(const RcFunc *f, uint64_t pc);

// Where the guest goes on after the block's last instruction when its terminator is a call
// (IR_HINT_CALL): the address after the block's bytes.
static inline uint64_t rc_block_end(const IrBlock *b) {
    return b->nranges ? b->ranges[b->nranges - 1].pc + b->ranges[b->nranges - 1].len : b->pc + b->len;
}

#endif

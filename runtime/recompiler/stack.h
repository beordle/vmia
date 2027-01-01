#ifndef ELF_RUNTIME_RECOMPILER_STACK_H
#define ELF_RUNTIME_RECOMPILER_STACK_H

// Where the stack pointer is, and what a function keeps (refactor/63-recompiler.md, section 0.15):
// of each value of a function (ssa.h), whether it is what a register held when the function was
// entered plus a constant; of each function, by how much the stack pointer has moved when it
// returns, and which registers then hold what they held when it was entered.
//
// Inside a function it follows the values: a slot as entered is itself plus 0, adding and
// subtracting constants moves it, a copy keeps it (so a frame pointer is the stack pointer plus a
// constant), and where paths meet it is known when they agree. It follows them through the frame:
// what is stored 8 bytes wide at the entry's stack pointer plus a constant is what a load from
// there gives, until something is stored over it. After a system call the stack pointer is where
// it was. After a call the stack pointer has moved by what the callee moves it by, and a register
// the callee keeps is what it was: the callee's own results, computed for the whole program to a
// fixed point from "every function keeps everything".
//
// What is guessed, and must be checked by code written from this where it relies on it:
//   - a store that is not at a known place of the frame, a call and a system call do not write
//     the frame's cells that are followed (they hold saved registers in a program that keeps its
//     conventions; a local whose address was given away is written so);
//   - an indirect call, and a call of code that is no function of the program, moves the stack
//     pointer by what nine in ten functions of the program with a known result move it by, and
//     keeps the registers nine in ten of those keep (guessed functions, RcFunc.guessed, aside); so does a function whose own result is unknown
//     (`guessed` counts such calls).

#include "values.h"

// RC_SP_WEAK is where no known path leads, but one would if a callee that was never seen to return
// did return, as callees are guessed to: what the stack pointer would be then. It gives way to
// anything a known path says, and nothing that is taken of a function (where it returns, what it
// keeps, its frame) counts it; it is there for whoever writes such a block to be read.
typedef enum { RC_SP_UNSEEN, RC_SP_PLUS, RC_SP_NOT, RC_SP_WEAK } RcSpKind;

typedef struct RcSp {
    uint8_t kind;  // RcSpKind; RC_SP_UNSEEN: no path reaches it
    uint32_t base; // RC_SP_PLUS: the state offset of the register whose value at entry it is, plus `plus`
    int64_t plus;
} RcSp;

typedef struct RcFuncStack {
    uint32_t slot; // the stack pointer's slot in the function's slots, or UINT32_MAX: nothing is known
    RcSp *of;      // of each value of the function
    RcSp *in;      // the stack pointer where each block starts: the entry's plus, or RC_SP_NOT
    RcSp *end;     // and where it ends, before what its terminator does (a call's callee, a system call)
    RcValue *pre;  // [block * slots + slot]: the slot's writer there
    RcSp returns;  // the stack pointer when the function returns (RC_SP_UNSEEN: it is not seen to return)
    uint64_t *keeps; // bits by state offset / 8: the 8 bytes there are at a return what they were at entry
    uint32_t guessed; // calls of which the callee's results are a guess
    // What passes between the function and its callers (rc_stack_build's last step), as bits by
    // state offset / 8:
    //   takes: a register whose value at entry the function uses for more than saving it, handing
    //     it back or keeping it where it is, or hands in it to a callee that takes it;
    //   gives: a register a caller reads after a call of the function, that the function does not keep.
    // Neither holds what no function writes, nor, by a callee's taking alone, what the program's
    // functions keep for their callers (a guess: RcStack.guess_keeps). What an indirect callee
    // takes is not known, and is not counted; a read after a call on one path of several counts.
    uint64_t *takes, *gives;
    // Of the vector registers in `takes` and `gives`, those of which more than the low 8 bytes are
    // used: a double is handed in the low half, and the rest of the register is nobody's.
    uint64_t *takes_high, *gives_high;
    // Of the general registers in them, by state offset / 8: the bits that are used, of what the
    // register held at entry and of what the callers read. A function that only looks at the low
    // byte of an argument makes its caller want no more than that, and `sete cl` in the caller is
    // then no reader of what rcx held before.
    uint64_t *takes_bits, *gives_bits;
    // What the function hands on, as it was entered with it, to somebody unknown (itself, or through
    // a callee that does): not known to be an argument, so not in `takes`, but whoever is handed an
    // address in it may use it.
    uint64_t *through;
    // What it may use as entered on a path the analysis cannot rule out: one of several writers of
    // a value somebody wants (a register set on one path and left as entered on another, used after
    // they join), itself or through a callee. Not counted in `takes`, which is for reading; whoever
    // needs to be sure a register is not read (RC_LEVEL_SIGNATURES) leaves these alone.
    uint64_t *maybe;
    // What a run saw the function depend on (RcSource.depends): how it left, memory that outlives
    // it, or a register it gives differed when the register alone was another value at its call.
    // All of these are in `takes`. `by_run` are those the code alone had not put there when the
    // run's word did.
    uint64_t *seen, *by_run;
    // A function with a variable number of arguments, as its code shows it: it stores registers
    // as it was entered with them (`saved`) in cells of its frame it never loads itself, and it
    // stores the address of where its caller's words on the stack are (`above`): the two halves of
    // what such a function keeps to walk its arguments by. `rest` (NULL: it is none) are those of
    // the registers arguments are passed in, when the function has a parameter that is none of
    // them: the arguments after its named ones, as many of them as a call wrote. They stay in `maybe`, also
    // where a run saw one used.
    // Its caller's words on the stack are then arguments after the named ones too, reached by their
    // address (rc_stack_words) and not each by its place: `stack_takes` has none. A function that
    // leaves by a jump to such a one with some of those registers as it was entered with them has
    // them, and the words, as that one does. (`stored`: as `saved`, but loaded by the function too,
    // which counts where the function is such a one: it may read the first of them by their place.)
    // `placed`: put in the frame other than by a push, with or without a constant added, and not
    // loaded there: for who the function hands the address to. Such a register is taken.
    uint64_t *saved, *stored, *rest, *placed;
    // And the vector registers such a function keeps so, in the order their places in the state
    // have (that arguments are passed in): numbers after the named ones, apart from the others.
    uint32_t rest_vectors[8];
    uint8_t nrest_vectors;
    uint32_t vectors_in; // the register that says how many: by it alone the function decides to keep them; or UINT32_MAX
    uint8_t above;
    // The function keeps the address it returns to somewhere that is not its frame: whoever finds
    // it there may go back to it once more (rc_stack_goes_back), long after the function returned.
    uint8_t again;
    // By block, for a function that makes system calls (else NULL): 1 + how many arguments the
    // system call that ends the block reads (RcSource.syscall_arguments), 0 where that is not said.
    uint8_t *syscalls;
    uint32_t probed; // calls of it the run could ask so (0: the run says nothing of it)
    uint64_t stack_takes; // bit n: it loads the 8 bytes n * 8 above where the stack pointer is when it returns
} RcFuncStack;

typedef struct RcStack {
    const RcValues *v;
    RcFuncStack *funcs; // as v->funcs
    size_t words;       // of a `keeps`
    const RcSource *run; // while it is built
    int asking;          // while it is built: the run is asked (after what the code says is found)
    RcSp guess;         // what an unknown callee is taken to move the stack pointer by (RC_SP_NOT: nothing)
    uint64_t *guess_keeps;
    uint64_t *every;    // all bits
    // What a system call of n arguments reads: `words` words for each n from 0 to the guest's
    // count (the register of its number, and of its first n arguments). NULL: the guest does not say.
    uint64_t *syscall_wants;
    uint64_t *registers; // what some function holds as 8 bytes of its own, the flags aside
    uint64_t *results;  // what some function gives
    uint64_t *ambient;  // what no function of the program writes: it passes between none of them
    // Every register (its offset), in the order arguments are read in: first those some function
    // takes and callees do not keep, the most taken first (`passing` of them), then the rest by
    // offset. The program's own functions say so; nothing here knows a calling convention.
    uint32_t *order;
    size_t norder, passing;
    unsigned rounds;
} RcStack;

// What a direct call of the function at `target` is taken to do: by how much the stack pointer has
// moved when it returns (from where it was at the callee's entry), and the registers it keeps
// (rc_stack_bit by state offset). A guess (*guess) when the target is no function of the program or
// its own result is unknown.
const uint64_t *rc_stack_call(const RcStack *s, uint64_t target, RcSp *returns, int *guess);
static inline int rc_stack_bit(const uint64_t *bits, uint32_t offset) { return (int)(bits[offset / 8 / 64] >> (offset / 8 % 64) & 1); }

// Who the end of a block hands the registers to: a callee (what it takes), the function's callers
// at a return (what it gives), the kernel at a system call whose arguments are counted (its number
// and those), or somebody unknown (an indirect call or jump, a system call nobody counted the
// arguments of, a jump out of the program's functions): then every register the program's functions
// do not keep for their callers.
typedef struct RcLeave {
    const uint64_t *wants; // bits by state offset / 8, or NULL: unknown
    const uint64_t *high;  // with `wants`: the vector registers of which more than the low half is wanted
    uint32_t callee;       // RC_NO_FUNC: none, or not known
    uint8_t unknown, callers, call;
    uint8_t syscall; // a system call: `arguments` of them are read
    uint8_t arguments;
} RcLeave;
// 0 when block `block` of function fi ends inside the function or in a trap; else 1 and *leave.
// *site runs over the function's calls: 0 before its first block, and the blocks in order.
// Whether a path of the function reaches the block: not what only follows a call of a function
// that never returns. And whether a function of the program is one that never returns.
// Whether the block ends with a jump by address whose stack pointer was loaded from memory that is
// not the function's frame: a going back into some function that is still to return, and no
// leaving for a caller or a callee. A function all of whose leaves are so never returns.
int rc_stack_goes_back(const RcStack *s, size_t fi, size_t block);
// How many numbers in vector registers the end of `block` of function fi, which goes to `callee`, says
// it hands on after the named arguments (rest_vectors, vectors_in). Negative: it does not say.
int rc_stack_vectors_said(const RcStack *s, size_t fi, size_t block, uint32_t callee);
// Whether the function itself put the value there: computed it, or was given it (`takes`), and it is
// not what an earlier call left.
int rc_stack_fresh(const RcStack *s, size_t fi, RcValue w);
// Or the result a function called before is said to give.
int rc_stack_fresh_or_given(const RcStack *s, size_t fi, RcValue w);
// The vector registers functions take, in the order arguments are passed in them: how many.
size_t rc_stack_vectors(const RcStack *s, uint32_t at[8]);
int rc_stack_reached(const RcStack *s, size_t fi, size_t block);
int rc_stack_never_returns(const RcStack *s, uint32_t callee);
int rc_stack_leave(const RcStack *s, size_t fi, size_t block, size_t *site, RcLeave *leave);
// Whether what the slot holds there is handed over (to a callee: in what it takes or hands on to
// somebody unknown).
int rc_stack_hands(const RcStack *s, const RcLeave *leave, const RcSlot *slot);
// The same, and what a callee may use besides (RcFuncStack.maybe: an argument after the named ones
// among them), but for what it also keeps for its caller: such a register it saves and restores,
// and no more. For whoever must not miss a use: an address so handed over has left.
int rc_stack_may_hand(const RcStack *s, const RcLeave *leave, const RcSlot *slot);

// The bits of each value of function fi somebody wants (bits.h), with the function's leaves as
// above: bits[] of rc values (operations, then definitions), zeroed by the caller.
void rc_stack_wants(const RcStack *s, size_t fi, uint64_t *bits);

// Whether what the slot held before definition d (RC_DEF_AFTER) is what it holds after: the
// helper writes no state, the callee keeps the register.
int rc_stack_carried(const RcStack *s, size_t fi, const RcDef *d);
// Whether function fi has a variable number of arguments and the register at `offset` is one of
// those that hold the ones after its named parameters (RcFuncStack.rest).
// Where such a function's caller's words on the stack start, from the stack pointer it is entered with; 0: it is none, or not known.
int64_t rc_stack_words(const RcStack *s, size_t fi);
static inline int rc_stack_rest(const RcStack *s, size_t fi, uint32_t offset) { return s->funcs[fi].rest && rc_stack_bit(s->funcs[fi].rest, offset); }

// As text, a function a line: what it returns with, keeps, takes and gives.
void rc_stack_print(const RcStack *s, FILE *out);

// Whether x is the stack pointer the function was entered with, plus x.plus.
static inline int rc_sp_frame(const RcStack *s, RcSp x) {
    return x.kind == RC_SP_PLUS && s->v->p->guest->stack_offset_count && x.base == s->v->p->guest->stack_offsets[0];
}
// The same, or what it would be (RC_SP_WEAK).
static inline int rc_sp_frame_or_weak(const RcStack *s, RcSp x) {
    return (x.kind == RC_SP_PLUS || x.kind == RC_SP_WEAK) && s->v->p->guest->stack_offset_count && x.base == s->v->p->guest->stack_offsets[0];
}

// 0, or -1 without memory.
// Whether a function a run saw the call by address that ends the function's block `block` go to
// takes the register at state `offset`; the same of a jump by address in place of a return.
int rc_stack_seen_takes(const RcStack *s, size_t fi, size_t block, uint32_t offset);
// Whether the block ends with a jump by address in place of a return: to no block of the function,
// with the stack pointer where the function was entered, so that whoever is there returns to the caller.
int rc_stack_tail_by_address(const RcStack *s, size_t fi, size_t block);

// `run` (or NULL) is asked what a run saw the functions depend on (RcSource.depends); it is used
// while the structure is built only.
int rc_stack_build(RcStack *s, const RcValues *v, const RcSource *run);
void rc_stack_destroy(RcStack *s);

#endif

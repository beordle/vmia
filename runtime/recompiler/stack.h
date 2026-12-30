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
//     pointer by what every function of the program with a known result moves it by, and keeps
//     the registers nine in ten of those keep; so does a function whose own result is unknown
//     (`guessed` counts such calls).

#include "values.h"

typedef enum { RC_SP_UNSEEN, RC_SP_PLUS, RC_SP_NOT } RcSpKind;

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
} RcFuncStack;

typedef struct RcStack {
    const RcValues *v;
    RcFuncStack *funcs; // as v->funcs
    size_t words;       // of a `keeps`
    RcSp guess;         // what an unknown callee is taken to move the stack pointer by (RC_SP_NOT: nothing)
    uint64_t *guess_keeps;
    unsigned rounds;
} RcStack;

// Whether x is the stack pointer the function was entered with, plus x.plus.
static inline int rc_sp_frame(const RcStack *s, RcSp x) {
    return x.kind == RC_SP_PLUS && s->v->p->guest->stack_offset_count && x.base == s->v->p->guest->stack_offsets[0];
}

// 0, or -1 without memory.
int rc_stack_build(RcStack *s, const RcValues *v);
void rc_stack_destroy(RcStack *s);

#endif

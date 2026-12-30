#ifndef ELF_RUNTIME_RECOMPILER_VALUES_H
#define ELF_RUNTIME_RECOMPILER_VALUES_H

// The values of a program's functions (ssa.h), and what passes between them
// (refactor/63-recompiler.md, section 0.13).
//
// A function need not keep the arithmetic flags right where it calls or returns if nobody on the
// other side reads them. That is found here, not assumed: to a fixed point over the call graph,
//   - a call shows the flags when its callee needs flags as it was entered with them (to read
//     them, or to show them on where it leaves: the demand passes through a function that only
//     hands the flags on) (an indirect
//     call: when any function of the program does; a callee that is not a function of the
//     program: always);
//   - a function's returns show the flags when a call of it is followed by a read of the flags it
//     left (when an indirect call anywhere is: every function's returns do).
// The demands only grow, so it ends. What it does not see is code outside the program: a caller
// there is taken not to read the flags a function of the program returns with.
//
// The same sets, for every slot, are what a function takes and gives: `entry_reads`, the slots it
// reads as it was entered with them, and `after_reads` of each call, the slots read as the call
// left them. They are upper bounds of arguments and results: a register the function only saves
// and restores is read too.

#include "program.h"
#include "ssa.h"

typedef struct RcFuncValues {
    RcSlots slots;
    RcSsa ssa;               // live as the fixed point left it
    uint64_t *entry_reads;   // bits by slot index, rc_ssa_words(&ssa) words
    uint64_t *after_reads;   // the same for each of the function's calls, one after the other
    uint8_t *call_shows;     // of each of the function's calls: it shows the flags
    uint8_t return_shows;    // its returns show the flags
    uint8_t entry_flags;     // it needs a flag as it was entered with it: to read, or to show on
    uint8_t *after_flags;    // of each of its calls: it needs a flag as the call left it
} RcFuncValues;

typedef struct RcValues {
    const RcProgram *p;
    RcFuncValues *funcs; // as p->funcs
    uint8_t flags_at_fault;
    unsigned rounds;
    // The flags any function of the program names: every function has them as slots, also one
    // that names none, so that who needs a flag from it (its returns show the flags) is seen to
    // need it from its callers, or from its callees.
    RcSlots carried;
} RcValues;

// flags_at_fault: whether a failed access or a trap shows the flags (whoever handles it reads
// them). 0, or -1 without memory (nothing is then held).
int rc_values_build(RcValues *v, const RcProgram *p, int flags_at_fault);
void rc_values_destroy(RcValues *v);

// As text, a function a paragraph: what it reads as it was entered, what it reads after each call.
void rc_values_print(const RcValues *v, FILE *out);

#endif

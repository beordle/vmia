#ifndef ELF_RUNTIME_RECOMPILER_EMIT_C_H
#define ELF_RUNTIME_RECOMPILER_EMIT_C_H

// The C of a function (refactor/63-recompiler.md, section 0.3), at one of two levels so far.
//
// RC_LEVEL_STATE is the lowest: every operation of the IR one statement, the guest's registers
// the bytes of its state. It is the interpreter with the function's code fixed: what each statement
// computes is arch/ir/ir_ops.h's, which the emitted file includes through recompiler/emitted.h.
// Nothing is recovered there; it is where every higher level starts from and where a function
// stays that cannot be raised.
//
// RC_LEVEL_LOCALS keeps the guest's registers and flags in C variables while the function runs
// (emit_c.c, "Slots"): read from the state where the function is entered, written back wherever it
// leaves, and around whatever else reads or writes the state (a helper, a span of it). The
// statements and their order are the lowest level's, so the state is the same wherever the
// function leaves, a failed memory access included; no assumption is made.
//
// One file holds any number of functions and ends with their table:
//
//   rc_emit_c_begin(&e, out, level);
//   rc_emit_c_function(&e, f, why, sizeof why);   // once a function; one that is refused writes nothing
//   rc_emit_c_end(&e);                            // const RcEmitted rc_emitted[]; const size_t rc_emitted_count;

#include "func.h"

#include <stddef.h>
#include <stdio.h>

typedef enum { RC_LEVEL_STATE, RC_LEVEL_LOCALS } RcLevel;

typedef struct RcEmitC {
    FILE *out;
    RcLevel level;
    uint64_t *entries;
    size_t nentries, cap;
    int failed;
} RcEmitC;

void rc_emit_c_begin(RcEmitC *e, FILE *out, RcLevel level);
// 0, or -1 with the reason in `why` when the function holds an operation this level does not
// write (nothing of it is written then).
int rc_emit_c_function(RcEmitC *e, const RcFunc *f, char *why, size_t why_size);
// 0, or -1 when memory ran out or writing failed along the way.
int rc_emit_c_end(RcEmitC *e);

#endif

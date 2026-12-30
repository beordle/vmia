#ifndef ELF_RUNTIME_RECOMPILER_EMIT_C_H
#define ELF_RUNTIME_RECOMPILER_EMIT_C_H

// The C of a function at the lowest level (refactor/63-recompiler.md, section 0.3): every operation
// of the IR one statement, the guest's registers the bytes of its state. It is the interpreter
// with the function's code fixed: what each statement computes is arch/ir/ir_ops.h's, which the
// emitted file includes through recompiler/emitted.h. Nothing is recovered here; it is where every
// higher level starts from and where a function stays that cannot be raised.
//
// One file holds any number of functions and ends with their table:
//
//   rc_emit_c_begin(out);
//   rc_emit_c_function(out, f, why, sizeof why);   // once a function; one that is refused writes nothing
//   rc_emit_c_end(out);                            // const RcEmitted rc_emitted[]; const size_t rc_emitted_count;

#include "func.h"

#include <stddef.h>
#include <stdio.h>

typedef struct RcEmitC {
    FILE *out;
    uint64_t *entries;
    size_t nentries, cap;
    int failed;
} RcEmitC;

void rc_emit_c_begin(RcEmitC *e, FILE *out);
// 0, or -1 with the reason in `why` when the function holds an operation this level does not
// write (nothing of it is written then).
int rc_emit_c_function(RcEmitC *e, const RcFunc *f, char *why, size_t why_size);
// 0, or -1 when memory ran out or writing failed along the way.
int rc_emit_c_end(RcEmitC *e);

#endif

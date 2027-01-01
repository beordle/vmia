#ifndef ELF_RUNTIME_RECOMPILER_SWITCH_H
#define ELF_RUNTIME_RECOMPILER_SWITCH_H

// Where a jump by address goes, by the code alone (refactor/63-recompiler.md, section 0.74): a
// switch, whose cases' addresses lie in a table of the program's constants. No instruction or form
// of table is looked for. Where the jump goes is written as an expression of one value x, and so is
// the condition of every branch on the way to it; each x for which all of them let the run through
// is put in, and what the expression then gives is a place the jump goes to. A table is read only
// where the program cannot write (RcSource.constant).
//
// The ways to the jump are followed backwards from block to block until the branches leave few
// values of x (a way that comes in from a call or from the function's caller before that says
// nothing of x). When every way does, the places found are all there are.
//
// A compiler that was told a switch has no other case leaves out the check, and nothing says how long
// the table is. It is then read from its start as long as it holds addresses of the function's own
// code (`own`): cases, but not known to be all, and the last of them may be another table's.

#include "func.h"

// The places the jump that ends block `block` of f goes to, added to *at (realloc'ed), *n of them,
// each once; f's edges are those known so far, `own` where its code lies (NULL: nobody knows). 1: these are all, by the edges known so far; 0: there
// may be others; -1: no memory.
int rc_switch_targets(const RcFunc *f, uint32_t block, const RcSource *source, const RcRange *own, uint64_t **at, size_t *n);

#endif

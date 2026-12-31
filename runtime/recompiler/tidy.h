#ifndef ELF_RUNTIME_RECOMPILER_TIDY_H
#define ELF_RUNTIME_RECOMPILER_TIDY_H

// The text of one function of the reading form, without what it declares at its head and never
// uses: a variable nothing but its own declaration names (and, through it, what only that
// declaration named), what a call left in a register nobody then reads (`r_a = rc_left(a);`), and
// RC_IN and RC_OUT where the function never calls them. Nothing else of
// the text changes. Returns -1 when out of memory (nothing is written).

#include <stdio.h>

int rc_tidy(const char *text, FILE *out);

#endif

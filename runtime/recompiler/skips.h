#ifndef ELF_RUNTIME_RECOMPILER_SKIPS_H
#define ELF_RUNTIME_RECOMPILER_SKIPS_H

// The text of one function of the reading form (indented by its braces, four spaces a level; a
// label one level out), with a conditional jump that only skips what follows written as the
// conditional it is:
//
//     if (c) { goto L; }                 if (!(c)) {
//     A;                                     A;
//     B;                          =>         B;
//     L:;                                }
//
// where L stands in the same block after the jump, or is the first thing reached when the block
// ends (through the ends of conditionals around it, never of a loop or a switch). The statements
// keep their order and each is reached exactly as before: a jump into them from elsewhere is one
// into a block, which C allows. Left as it was where a value declared among the skipped statements
// is named after them. A label nobody jumps to any more is left out. Returns -1 when out of memory
// (nothing is written).

#include <stdio.h>

int rc_skips(const char *text, FILE *out);

#endif

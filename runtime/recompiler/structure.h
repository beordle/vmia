#ifndef ELF_RUNTIME_RECOMPILER_STRUCTURE_H
#define ELF_RUNTIME_RECOMPILER_STRUCTURE_H

// The structure of a function's control flow (refactor/63-recompiler.md, section 0.14): loops and
// conditionals found in the order the blocks are written in, so that most jumps between its blocks
// need not be written: the guest goes on where the text does.
//
// That order is the structure's own (order[], pos[]), not that of the addresses: from the entry, a
// block after every block that goes to it but by a jump back, and right after the last of them when
// it can be. The two sides of a branch follow it, what they join at follows both, a block a
// compiler put far away is written where it is used, and only a loop jumps back. It changes where
// a block is written and nothing of what it does.
//
// A scope covers the places first..last of that order, and scopes are nested or apart:
//   - a loop: the blocks from the target of a jump back (its head) to the last block that jumps
//     back to it; falling off its end goes to the head;
//   - a conditional: the block `first` ends with a branch one side of which is the next block and
//     the other a later one; its body is first + 1 .. else_first - 1, entered when the branch's
//     condition is true (`negate`: false). When the body's last block ends with a jump forward
//     past the other side, the blocks from the other side to that jump's target are the else part,
//     else_first .. last; without one else_first is last + 1.
//   - a switch (RC_SCOPE_SWITCH): the block `first` ends with a jump by address, and the blocks
//     after it to `last` are those a run saw it go to that it dominates, each with what that
//     dominates (RcStructure.is_case). Going on from one case's end is entering the next, as in C;
//     going on from the last is leaving the switch.
// A jump the scopes do not explain stays a goto: nothing is refused, and nothing is assumed (a
// block may still be entered from outside, at its label).

#include "func.h"

typedef enum { RC_SCOPE_LOOP, RC_SCOPE_IF, RC_SCOPE_SWITCH } RcScopeKind;

typedef struct RcScope {
    uint32_t first, last;
    uint32_t else_first; // RC_SCOPE_IF
    uint8_t kind;        // RcScopeKind
    uint8_t negate;      // RC_SCOPE_IF: the body runs when the condition is false
    uint32_t other;      // RC_SCOPE_IF without an else part: the block of the branch's other side; else UINT32_MAX
} RcScope;

typedef struct RcStructure {
    const RcFunc *f;
    uint32_t *order, *pos; // the order the blocks are written in: order[place] is a block's index, pos[] its inverse
    // By block: it is written again in the place of every jump to it (RC_GO_COPY) and has no place
    // among the others: a block the caller said is short, that two or more ends of blocks or exits
    // go to and nothing else, and that either ends the function's run of it, as a return does (1),
    // or does nothing but jump on to one other block (2): then whoever jumps to it goes on to that
    // block, and that is what the order and the scopes are made for. Its own place is after all
    // others, in no scope: where a jump by address finds it.
    // 3: the caller said the block is never got to (bit 2 of its `copied`): it is not written, no
    // way to it or from it is part of the structure, and a jump to it is RC_GO_NEVER.
    uint8_t *copied;
    // By block: it is a case of the switch around it: a block the switch's jump by address was seen
    // to go to (RC_EDGE_ADDRESS).
    uint8_t *is_case;
    RcScope *scopes; // a scope before those inside it
    size_t n;
} RcStructure;

// 0, or -1 without memory.
// `copied`: by block, whether it is short enough to be written again where it is jumped from when
// it ends the function's run (bit 0) and when it goes on (bit 1), or NULL.
int rc_structure_build(RcStructure *s, const RcFunc *f, const uint8_t *copied);
void rc_structure_destroy(RcStructure *s);

// How the end of block `from` gets to block `to`, as the text has it: by going on (nothing is
// written), by `continue` or `break` of the innermost loop around `from`, by a goto, or by the
// block `to` written there once more (RcStructure.copied).
typedef enum { RC_GO_ON, RC_GO_CONTINUE, RC_GO_BREAK, RC_GO_GOTO, RC_GO_COPY, RC_GO_NEVER } RcGo;
// `switches`: whether switches are written (a `break` inside one is the switch's); they are a
// reading, since the code that runs leaves the function at a jump by address.
RcGo rc_structure_go(const RcStructure *s, uint32_t from, uint32_t to, int switches);

// The switch block `block` opens, or NULL.
const RcScope *rc_structure_switch(const RcStructure *s, uint32_t block);

// The conditional block `block` opens, or NULL.
const RcScope *rc_structure_if(const RcStructure *s, uint32_t block);
// Where the guest is after the scope's last block went on: a block's index, or f->nblocks.
uint32_t rc_structure_after(const RcStructure *s, const RcScope *scope);

#endif

#ifndef ELF_RUNTIME_RECOMPILER_STRUCTURE_H
#define ELF_RUNTIME_RECOMPILER_STRUCTURE_H

// The structure of a function's control flow (refactor/63-recompiler.md, section 0.14): loops and
// conditionals found in the order the blocks have in the program, so that most jumps between its
// blocks need not be written: the guest goes on where the text does.
//
// A scope covers the blocks first..last, and scopes are nested or apart:
//   - a loop: the blocks from the target of a jump back (its head) to the last block that jumps
//     back to it; falling off its end goes to the head;
//   - a conditional: the block `first` ends with a branch one side of which is the next block and
//     the other a later one; its body is first + 1 .. else_first - 1, entered when the branch's
//     condition is true (`negate`: false). When the body's last block ends with a jump forward
//     past the other side, the blocks from the other side to that jump's target are the else part,
//     else_first .. last; without one else_first is last + 1.
// A jump the scopes do not explain stays a goto: nothing is refused, and nothing is assumed (a
// block may still be entered from outside, at its label).

#include "func.h"

typedef enum { RC_SCOPE_LOOP, RC_SCOPE_IF } RcScopeKind;

typedef struct RcScope {
    uint32_t first, last;
    uint32_t else_first; // RC_SCOPE_IF
    uint8_t kind;        // RcScopeKind
    uint8_t negate;      // RC_SCOPE_IF: the body runs when the condition is false
} RcScope;

typedef struct RcStructure {
    const RcFunc *f;
    RcScope *scopes; // a scope before those inside it
    size_t n;
} RcStructure;

// 0, or -1 without memory.
int rc_structure_build(RcStructure *s, const RcFunc *f);
void rc_structure_destroy(RcStructure *s);

// How the end of block `from` gets to block `to`, as the text has it: by going on (nothing is
// written), by `continue` or `break` of the innermost loop around `from`, or by a goto.
typedef enum { RC_GO_ON, RC_GO_CONTINUE, RC_GO_BREAK, RC_GO_GOTO } RcGo;
RcGo rc_structure_go(const RcStructure *s, uint32_t from, uint32_t to);

// The conditional block `block` opens, or NULL.
const RcScope *rc_structure_if(const RcStructure *s, uint32_t block);
// Where the guest is after the scope's last block went on: a block's index, or f->nblocks.
uint32_t rc_structure_after(const RcStructure *s, const RcScope *scope);

#endif

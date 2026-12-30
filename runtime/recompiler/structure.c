#include "structure.h"

#include <stdlib.h>
#include <string.h>

void rc_structure_destroy(RcStructure *s) {
    free(s->scopes);
    memset(s, 0, sizeof *s);
}

static int has_else(const RcScope *x) { return x->kind == RC_SCOPE_IF && x->else_first <= x->last; }

// Whether x may stand beside the scopes there are.
static int fits(const RcStructure *s, const RcScope *x) {
    for (size_t i = 0; i < s->n; ++i) {
        const RcScope *y = &s->scopes[i];
        if (x->last < y->first || y->last < x->first) continue; // apart
        const RcScope *outer = x->first != y->first ? (x->first < y->first ? x : y) : x->kind == RC_SCOPE_LOOP ? x : y;
        const RcScope *inner = outer == x ? y : x;
        if (inner->last > outer->last) return 0; // they cross
        // A conditional opens inside its first block, a loop before it: of two with one first
        // block the loop is the outer one.
        if (inner->first == outer->first && (outer->kind != RC_SCOPE_LOOP || inner->kind != RC_SCOPE_IF)) return 0;
        // Inside a conditional: in its body or in its else part, whole.
        if (outer->kind == RC_SCOPE_IF && inner->first < outer->else_first && inner->last >= outer->else_first) return 0;
    }
    return 1;
}

static int by_nesting(const void *a, const void *b) {
    const RcScope *x = a, *y = b;
    if (x->first != y->first) return x->first < y->first ? -1 : 1;
    if (x->last != y->last) return x->last > y->last ? -1 : 1;
    return (int)x->kind - (int)y->kind;
}

int rc_structure_build(RcStructure *s, const RcFunc *f) {
    memset(s, 0, sizeof *s);
    s->f = f;
    uint32_t n = (uint32_t)f->nblocks;
    s->scopes = malloc((2 * (size_t)n + 1) * sizeof *s->scopes);
    uint32_t *back = malloc(((size_t)n + 1) * sizeof *back); // of a block: the last block that jumps back to it
    if (!s->scopes || !back) return free(back), rc_structure_destroy(s), -1;
    for (uint32_t i = 0; i < n; ++i) back[i] = UINT32_MAX;
    for (size_t e = 0; e < f->nedges; ++e) {
        const RcEdge *x = &f->edges[e];
        if (x->kind != RC_EDGE_JUMP && x->kind != RC_EDGE_TAKEN && x->kind != RC_EDGE_NOT_TAKEN && x->kind != RC_EDGE_EXIT_IF)
            continue;
        if (x->to <= x->from && (back[x->to] == UINT32_MAX || back[x->to] < x->from)) back[x->to] = x->from;
    }
    for (uint32_t h = 0; h < n; ++h) { // by first block; an outer loop that crosses an earlier one is left out
        RcScope loop = {.first = h, .last = back[h], .else_first = 0, .kind = RC_SCOPE_LOOP};
        if (back[h] != UINT32_MAX && fits(s, &loop)) s->scopes[s->n++] = loop;
    }
    free(back);
    for (uint32_t i = 0; i + 2 < n; ++i) {
        const IrTerm *t = &f->blocks[i]->term;
        if (t->kind != IR_TERM_BRANCH) continue;
        uint32_t yes = rc_func_block_index(f, t->pc), no = rc_func_block_index(f, t->pc_false);
        if (yes == no || (yes != i + 1 && no != i + 1)) continue;
        uint32_t other = yes == i + 1 ? no : yes;
        if (other >= n || other <= i + 1) continue;
        RcScope x = {.first = i, .last = other - 1, .else_first = other, .kind = RC_SCOPE_IF, .negate = yes != i + 1};
        // The else part: the body ends with a jump forward past the other side.
        const IrTerm *end = &f->blocks[other - 1]->term;
        uint32_t join = end->kind == IR_TERM_JUMP && end->hint == IR_HINT_NONE ? rc_func_block_index(f, end->pc) : n;
        if (join < n && join > other) {
            RcScope with = x;
            with.last = join - 1;
            if (fits(s, &with)) {
                s->scopes[s->n++] = with;
                continue;
            }
        }
        if (fits(s, &x)) s->scopes[s->n++] = x;
    }
    qsort(s->scopes, s->n, sizeof *s->scopes, by_nesting);
    return 0;
}

// The guest was at block p and goes on to `next` by the text's order unless a scope around p ends
// there: the scopes before index `from`, innermost first.
static uint32_t on(const RcStructure *s, size_t from, uint32_t p, uint32_t next) {
    for (size_t k = from; k-- > 0;) {
        const RcScope *x = &s->scopes[k];
        if (p < x->first || p > x->last) continue;
        if (has_else(x) && p < x->else_first) {
            if (next != x->else_first) return next;
            next = x->last + 1; // the body's end goes past the else part
            continue;
        }
        if (next != x->last + 1) return next;
        if (x->kind == RC_SCOPE_LOOP) return x->first;
    }
    return next;
}

uint32_t rc_structure_after(const RcStructure *s, const RcScope *scope) {
    return on(s, (size_t)(scope - s->scopes), scope->last, scope->last + 1);
}

const RcScope *rc_structure_if(const RcStructure *s, uint32_t block) {
    for (size_t k = 0; k < s->n; ++k)
        if (s->scopes[k].kind == RC_SCOPE_IF && s->scopes[k].first == block) return &s->scopes[k];
    return NULL;
}

RcGo rc_structure_go(const RcStructure *s, uint32_t from, uint32_t to) {
    if (on(s, s->n, from, from + 1) == to) return RC_GO_ON;
    for (size_t k = s->n; k-- > 0;) {
        const RcScope *x = &s->scopes[k];
        if (x->kind != RC_SCOPE_LOOP || from < x->first || from > x->last) continue;
        if (to == x->first) return RC_GO_CONTINUE;
        if (rc_structure_after(s, x) == to) return RC_GO_BREAK;
        break;
    }
    return RC_GO_GOTO;
}

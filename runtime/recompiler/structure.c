#include "structure.h"

#include <stdlib.h>
#include <string.h>

void rc_structure_destroy(RcStructure *s) {
    free(s->scopes);
    free(s->order);
    free(s->pos);
    free(s->copied);
    free(s->is_case);
    memset(s, 0, sizeof *s);
}

static int has_else(const RcScope *x) { return x->kind == RC_SCOPE_IF && x->else_first <= x->last; }

typedef struct Way {
    uint32_t from, to;
    uint8_t kind; // RcEdgeKind
} Way;

// What the order and the scopes are made from.
typedef struct Build {
    const RcFunc *f;
    const uint8_t *copied;  // RcStructure.copied: such a block is in no walk and no order but the last places
    uint32_t n;
    // The ways between the blocks that have places of their own: the function's edges but those of
    // and to copied blocks, an edge to one that is copied for going on elsewhere being a way there.
    Way *ways;
    uint32_t *out, *in, *by_to; // as RcFunc's
    uint32_t nways;
    uint32_t *rpo, reached; // the blocks in reverse postorder of a walk from the entry, then from what it did not reach
    uint32_t *num;          // of a block: its place in rpo
    uint32_t *idom;         // its immediate dominator; n: none (a root of the walk)
    uint8_t *back;          // of an edge: 1 a loop's jump back (its target dominates its source), 2 another jump against the walk
    uint32_t *fin;          // of a block: the edges into it that are neither
    uint32_t *size;         // the blocks it dominates, itself included
    uint32_t *kid0, *kids;  // the blocks it dominates immediately: kids[kid0[b] .. kid0[b + 1]), in rpo's order
    uint32_t *loop, *outer; // the head of the innermost loop it is in (a head: of its own); of a head: of the loop around
    uint8_t *inlined;       // it is written as a side of its dominator's branch, or right after its jump or call
    uint8_t *mode;          // of a block that ends with a branch: MODE_*
    uint32_t *order, placed;
    uint32_t *at;           // where it was put in order when it was placed; UINT32_MAX: not yet
} Build;

enum { MODE_NONE, MODE_ONE, MODE_BOTH, MODE_FLAT };

static int ends_block(uint8_t kind) {
    return kind == RC_EDGE_JUMP || kind == RC_EDGE_TAKEN || kind == RC_EDGE_NOT_TAKEN || kind == RC_EDGE_AFTER_CALL ||
           kind == RC_EDGE_AFTER_SYSCALL;
}

static int dominates(const Build *x, uint32_t a, uint32_t b) {
    while (b != x->n && x->num[b] > x->num[a]) b = x->idom[b];
    return a == b;
}

// Whether c is in the loop of head `head` (UINT32_MAX: no loop, everything is).
static int inside(const Build *x, uint32_t c, uint32_t head) {
    if (head == UINT32_MAX) return 1;
    for (uint32_t h = x->loop[c]; h != UINT32_MAX; h = x->outer[h])
        if (h == head) return 1;
    return 0;
}

// The walk, the dominators and the loops. `stack` has room for an entry an edge and a block.
static void analyse(Build *x, uint32_t *stack, uint32_t *next, uint8_t *state) {
    const RcFunc *f = x->f;
    uint32_t n = x->n, entry = rc_func_block_index(f, f->entry), post = 0;
    for (uint32_t r = 0; r <= n; ++r) { // the entry first, then every block not reached yet, by address
        uint32_t root = r ? r - 1 : entry;
        if (root >= n || state[root] || x->copied[root]) continue;
        size_t top = 0;
        stack[top++] = root, state[root] = 1, next[root] = x->out[root];
        x->mode[root] = 1; // a root, until the dominators are known
        while (top) {
            uint32_t b = stack[top - 1];
            if (next[b] == x->out[b + 1]) {
                state[b] = 2, top--, x->rpo[post++] = b; // postorder for now
                continue;
            }
            uint32_t e = next[b]++, to = x->ways[e].to;
            if (to >= n) continue;
            if (state[to] == 1) x->back[e] = 2;
            else if (!state[to]) stack[top++] = to, state[to] = 1, next[to] = x->out[to];
        }
    }
    x->reached = post;
    for (uint32_t i = 0; i < post / 2; ++i) {
        uint32_t t = x->rpo[i];
        x->rpo[i] = x->rpo[post - 1 - i], x->rpo[post - 1 - i] = t;
    }
    for (uint32_t i = 0; i < post; ++i) x->num[x->rpo[i]] = i;
    // Immediate dominators, to a fixed point over the reverse postorder; n stands above the roots.
    for (uint32_t i = 0; i <= n; ++i) x->idom[i] = UINT32_MAX;
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < post; ++i) {
            uint32_t b = x->rpo[i], best = UINT32_MAX;
            for (uint32_t k = x->in[b]; k < x->in[b + 1] && best != n; ++k) {
                uint32_t p = x->ways[x->by_to[k]].from;
                if (x->idom[p] == UINT32_MAX) continue; // not known yet
                if (best == UINT32_MAX) {
                    best = p;
                    continue;
                }
                for (uint32_t a = p; a != best;) { // the nearest block above both
                    if (a == n || best == n) {
                        best = n;
                        break;
                    }
                    if (x->num[a] > x->num[best]) a = x->idom[a];
                    else best = x->idom[best];
                }
            }
            // A block the walk started at, or one first met from one, has no block above it.
            if (best == UINT32_MAX || x->mode[b]) best = n;
            if (x->idom[b] != best) x->idom[b] = best, changed = 1;
        }
    }
    for (size_t e = 0; e < x->nways; ++e) {
        const Way *g = &x->ways[e];
        if (g->to >= n) continue;
        if (x->back[e] && dominates(x, g->to, g->from)) x->back[e] = 1;
        if (!x->back[e]) x->fin[g->to]++;
    }
    memset(x->mode, 0, (size_t)n + 1);
    memset(next, 0, ((size_t)n + 1) * sizeof *next);
    for (uint32_t i = 0; i < post; ++i) x->size[x->rpo[i]] = 1;
    for (uint32_t i = post; i-- > 0;)
        if (x->idom[x->rpo[i]] != n) x->size[x->idom[x->rpo[i]]] += x->size[x->rpo[i]];
    for (uint32_t i = 0; i < post; ++i) x->kid0[x->idom[x->rpo[i]] + 1]++;
    for (uint32_t i = 0; i <= n; ++i) x->kid0[i + 1] += x->kid0[i];
    for (uint32_t i = 0; i < post; ++i) x->kids[x->kid0[x->idom[x->rpo[i]]] + next[x->idom[x->rpo[i]]]++] = x->rpo[i];
    // Loops, outer ones first: of each head, the blocks that reach one of its jumps back without it.
    for (uint32_t i = 0; i <= n; ++i) x->loop[i] = x->outer[i] = next[i] = UINT32_MAX; // next: the head it is marked for
    for (uint32_t i = 0; i < post; ++i) {
        uint32_t h = x->rpo[i];
        size_t top = 0;
        for (uint32_t k = x->in[h]; k < x->in[h + 1]; ++k) {
            uint32_t e = x->by_to[k], from = x->ways[e].from;
            if (x->back[e] != 1) continue;
            if (!top && x->loop[h] != h) x->outer[h] = x->loop[h], x->loop[h] = h;
            if (next[from] != h) next[from] = h, stack[top++] = from;
        }
        while (top) {
            uint32_t b = stack[--top];
            if (b == h) continue;
            x->loop[b] = h;
            for (uint32_t k = x->in[b]; k < x->in[b + 1]; ++k) {
                uint32_t from = x->ways[x->by_to[k]].from;
                if (x->num[from] == UINT32_MAX || !dominates(x, h, from)) continue;
                if (next[from] != h) next[from] = h, stack[top++] = from;
            }
        }
    }
}

// Whether the block goes on to a block written after what its dominator has: by an edge that is
// not a jump back.
static int goes_on(const Build *x, uint32_t b) {
    for (uint32_t e = x->out[b]; e < x->out[b + 1]; ++e)
        if (!x->back[e] && x->ways[e].to < x->n) return 1;
    return 0;
}

// b, then what it dominates: the blocks only its end goes to (the sides of its branch, or where
// its jump or call goes on), each with what that dominates, then the others, where several ways
// meet, those of the loop b is in before those out of it.
static void place(Build *x, uint32_t b) {
    x->at[b] = x->placed;
    x->order[x->placed++] = b;
    uint32_t side[2], nside = 0;
    for (int pass = 0; pass < 2; ++pass) // the side the code falls into before the side it jumps to
        for (uint32_t e = x->out[b]; e < x->out[b + 1]; ++e) {
            const Way *g = &x->ways[e];
            if ((g->kind == RC_EDGE_TAKEN) != pass || !ends_block(g->kind) || x->back[e] || g->to >= x->n) continue;
            if (g->to == b || x->fin[g->to] != 1 || x->idom[g->to] != b || x->inlined[g->to] || nside == 2) continue;
            x->inlined[g->to] = 1, side[nside++] = g->to;
        }
    if (nside) {
        uint32_t p0 = x->placed;
        place(x, side[0]);
        uint32_t p1 = x->placed;
        if (nside == 2) {
            place(x, side[1]);
            int on0 = goes_on(x, x->order[p1 - 1]), on1 = goes_on(x, x->order[x->placed - 1]);
            // Both go on: an if and its else. Else the side that ends there (a return, a jump
            // back) is the conditional's body and the other follows it; of two, the shorter.
            x->mode[b] = on0 && on1 ? MODE_BOTH : MODE_FLAT;
            if (!(on0 && on1) && (on0 || (!on1 && x->size[side[1]] < x->size[side[0]]))) {
                uint32_t a = p1 - p0, c = x->placed - p1; // side[1]'s blocks before side[0]'s
                uint32_t *t = malloc(((size_t)a + 1) * sizeof *t);
                if (t) {
                    memcpy(t, x->order + p0, a * sizeof *t);
                    memmove(x->order + p0, x->order + p1, c * sizeof *t);
                    memcpy(x->order + p0 + c, t, a * sizeof *t);
                    free(t);
                }
            }
        } else {
            x->mode[b] = MODE_ONE;
        }
    }
    // The others: one whose ways in are all written already, the cases of b's jump by address
    // before the rest, of the loop b is in before one out
    // of it, and of those the one most ways lead to from what was written last: the end of that
    // goes on into it without a jump.
    for (uint32_t last = x->at[b];;) {
        uint32_t best = UINT32_MAX, best_key = 0;
        for (uint32_t k = x->kid0[b]; k < x->kid0[b + 1]; ++k) {
            uint32_t c = x->kids[k], ready = 1, near = 0, seen = 0;
            if (x->at[c] != UINT32_MAX) continue;
            for (uint32_t j = x->in[c]; j < x->in[c + 1]; ++j) {
                uint32_t e = x->by_to[j], from = x->ways[e].from;
                if (from == b && x->ways[e].kind == RC_EDGE_ADDRESS) seen = 1; // where b's jump by address was seen to go: its cases
                if (x->back[e]) continue;
                if (x->at[from] == UINT32_MAX) ready = 0;
                else if (x->at[from] >= last && near < 0xffff) near++;
            }
            uint32_t key = 1 + (ready << 19) + (seen << 18) + ((uint32_t)inside(x, c, x->loop[b]) << 17) + near;
            if (key > best_key) best = c, best_key = key;
        }
        if (best == UINT32_MAX) break;
        last = x->placed;
        place(x, best);
    }
}

static int by_nesting(const void *a, const void *b) {
    const RcScope *x = a, *y = b;
    if (x->first != y->first) return x->first < y->first ? -1 : 1;
    if (x->last != y->last) return x->last > y->last ? -1 : 1;
    return (int)x->kind - (int)y->kind;
}

int rc_structure_build(RcStructure *s, const RcFunc *f, const uint8_t *copied) {
    memset(s, 0, sizeof *s);
    s->f = f;
    uint32_t n = (uint32_t)f->nblocks;
    size_t room = (size_t)n + 2;
    Build x = {.f = f, .n = n};
    s->copied = calloc(room, 1);
    s->is_case = calloc(room, 1);
    s->order = malloc(room * sizeof *s->order);
    s->pos = malloc(room * sizeof *s->pos);
    s->scopes = malloc(2 * room * sizeof *s->scopes);
    uint32_t *words = calloc(14 * room + 2 * f->nedges + 2, sizeof *words);
    x.ways = malloc((f->nedges + 1) * sizeof *x.ways);
    uint8_t *bytes = calloc(3 * room + f->nedges + 1, 1);
    if (!s->order || !s->pos || !s->scopes || !s->copied || !s->is_case || !words || !bytes || !x.ways) return free(words), free(bytes), free(x.ways), rc_structure_destroy(s), -1;
    x.rpo = words, x.num = words + room, x.idom = words + 2 * room, x.fin = words + 3 * room, x.size = words + 4 * room;
    x.kid0 = words + 5 * room, x.kids = words + 6 * room, x.loop = words + 7 * room, x.outer = words + 8 * room;
    uint32_t *next = words + 9 * room, *stack = words + 11 * room; // the stack: an entry a block and an edge
    x.at = words + 10 * room;
    x.out = words + 11 * room + f->nedges + 1, x.in = x.out + room, x.by_to = x.in + room;
    x.inlined = bytes, x.mode = bytes + room;
    uint8_t *state = bytes + 2 * room;
    x.back = bytes + 3 * room;
    x.order = s->order;
    x.copied = s->copied;
    uint32_t entry = rc_func_block_index(f, f->entry);
    for (uint32_t i = 0; copied && i < n; ++i) {
        // Only ends of blocks and exits go to it, two or more: and it ends the function's run
        // (1), or does nothing but go on to one other block (2).
        const IrTerm *t = &f->blocks[i]->term;
        if ((copied[i] & 4) && i != entry) {
            s->copied[i] = 3;
            continue;
        }
        int ok = i != entry && f->in[i + 1] - f->in[i] >= 2;
        for (uint32_t k = f->in[i]; ok && k < f->in[i + 1]; ++k)
            ok = ends_block(f->edges[f->by_to[k]].kind) || f->edges[f->by_to[k]].kind == RC_EDGE_EXIT_IF;
        if (!ok) continue;
        if ((copied[i] & 1) && f->out[i] == f->out[i + 1]) s->copied[i] = 1;
        else if ((copied[i] & 2) && f->out[i + 1] - f->out[i] == 1 && f->edges[f->out[i]].kind == RC_EDGE_JUMP &&
                 t->kind == IR_TERM_JUMP && f->edges[f->out[i]].to != i && f->edges[f->out[i]].to < n)
            s->copied[i] = 2;
    }
    for (uint32_t i = 0; i < n; ++i) // not one after another: the second keeps its place
        if (s->copied[i] == 2 && s->copied[f->edges[f->out[i]].to] == 2) s->copied[f->edges[f->out[i]].to] = 0;
    for (uint32_t i = 0; i < n; ++i) {
        x.out[i] = x.nways;
        for (uint32_t e = f->out[i]; !s->copied[i] && e < f->out[i + 1]; ++e) {
            uint32_t to = f->edges[e].to;
            if (to < n && s->copied[to] == 2) to = f->edges[f->out[to]].to;
            if (to >= n || s->copied[to]) continue;
            x.ways[x.nways++] = (Way){i, to, f->edges[e].kind};
            x.in[to + 1]++;
        }
    }
    x.out[n] = x.out[n + 1] = x.nways;
    for (uint32_t i = 0; i <= n; ++i) x.in[i + 1] += x.in[i];
    for (uint32_t e = 0; e < x.nways; ++e) x.by_to[x.in[x.ways[e].to] + next[x.ways[e].to]++] = e;
    memset(next, 0, room * sizeof *next);
    for (uint32_t i = 0; i <= n; ++i) x.num[i] = x.at[i] = UINT32_MAX;
    analyse(&x, stack, next, state);
    // The roots (the entry first, then what nothing known reaches from it) and what they share.
    if (entry < n) place(&x, entry);
    for (uint32_t k = x.kid0[n]; k < x.kid0[n + 1]; ++k)
        if (x.kids[k] != entry) place(&x, x.kids[k]);
    for (uint32_t i = 0; i < n; ++i)
        if (s->copied[i]) s->order[x.placed++] = i;
    for (uint32_t i = 0; i < n; ++i) s->pos[s->order[i]] = i;

    // A conditional: the branch's block and the side written after it, with what that dominates.
    for (uint32_t i = 0; i + 1 < n; ++i) {
        uint32_t b = s->order[i];
        const IrTerm *t = &f->blocks[b]->term;
        if (t->kind != IR_TERM_BRANCH || x.mode[b] == MODE_NONE) continue;
        uint32_t body = s->order[i + 1], end = i + x.size[body];
        uint32_t yes = rc_func_block_index(f, t->pc), no = rc_func_block_index(f, t->pc_false);
        if (yes < n && s->copied[yes] == 2) yes = f->edges[f->out[yes]].to; // the side goes on there
        if (no < n && s->copied[no] == 2) no = f->edges[f->out[no]].to;
        RcScope y = {.first = i, .last = end, .else_first = end + 1, .kind = RC_SCOPE_IF, .negate = body != yes};
        y.other = body == yes ? no : yes;
        if (x.mode[b] == MODE_BOTH) y.last = end + x.size[s->order[end + 1]], y.other = UINT32_MAX;
        s->scopes[s->n++] = y;
    }
    // A switch: a jump by address and, after it, the blocks it was seen to go to that it dominates,
    // each with what that dominates.
    for (uint32_t i = 0; i + 1 < n; ++i) {
        uint32_t b = s->order[i], end = i;
        const IrTerm *t = &f->blocks[b]->term;
        if (t->kind != IR_TERM_JUMP_IND || t->hint != IR_HINT_NONE || s->copied[b]) continue;
        while (end + 1 < n) {
            uint32_t c = s->order[end + 1], seen = 0;
            for (uint32_t j = x.in[c]; x.idom[c] == b && j < x.in[c + 1]; ++j)
                seen |= x.ways[x.by_to[j]].from == b && x.ways[x.by_to[j]].kind == RC_EDGE_ADDRESS;
            if (!seen) break;
            s->is_case[c] = 1, end += x.size[c];
        }
        if (end > i) s->scopes[s->n++] = (RcScope){.first = i, .last = end, .kind = RC_SCOPE_SWITCH, .other = UINT32_MAX};
    }
    // A loop: from its head to the last block that jumps back to it, and on to the end of what
    // begins inside it. Inner loops first, so that the outer one covers them whole.
    for (uint32_t i = n; i-- > 0;) {
        uint32_t h = s->order[i], last = UINT32_MAX;
        for (uint32_t k = x.in[h]; k < x.in[h + 1]; ++k)
            if (x.back[x.by_to[k]] == 1 && (last == UINT32_MAX || s->pos[x.ways[x.by_to[k]].from] > last))
                last = s->pos[x.ways[x.by_to[k]].from];
        if (last == UINT32_MAX) continue;
        for (int grew = 1; grew;) {
            grew = 0;
            for (size_t k = 0; k < s->n; ++k)
                if (s->scopes[k].first >= i && s->scopes[k].first <= last && s->scopes[k].last > last) last = s->scopes[k].last, grew = 1;
        }
        s->scopes[s->n++] = (RcScope){.first = i, .last = last, .kind = RC_SCOPE_LOOP, .other = UINT32_MAX};
    }
    free(words), free(bytes), free(x.ways);
    qsort(s->scopes, s->n, sizeof *s->scopes, by_nesting);
    // A conditional without an else part is one only when skipping it is going to the other side;
    // else the branch is written as a jump and its body follows it. Outer scopes first: an inner
    // one does not change where an outer one's end goes on.
    size_t kept = 0;
    for (size_t k = 0; k < s->n; ++k) {
        RcScope y = s->scopes[k];
        s->scopes[kept] = y;
        if (y.kind == RC_SCOPE_IF && y.other != UINT32_MAX && rc_structure_after(s, &s->scopes[kept]) != s->pos[y.other]) continue;
        kept++;
    }
    s->n = kept;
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
        if (s->scopes[k].kind == RC_SCOPE_IF && s->scopes[k].first == s->pos[block]) return &s->scopes[k];
    return NULL;
}

const RcScope *rc_structure_switch(const RcStructure *s, uint32_t block) {
    for (size_t k = 0; k < s->n; ++k)
        if (s->scopes[k].kind == RC_SCOPE_SWITCH && s->scopes[k].first == s->pos[block]) return &s->scopes[k];
    return NULL;
}

RcGo rc_structure_go(const RcStructure *s, uint32_t from_block, uint32_t to_block, int switches) {
    if (to_block >= s->f->nblocks) return RC_GO_GOTO;
    if (s->copied[to_block] == 3) return RC_GO_NEVER;
    if (s->copied[to_block]) return RC_GO_COPY;
    uint32_t from = s->pos[from_block], to = s->pos[to_block];
    if (on(s, s->n, from, from + 1) == to) return RC_GO_ON;
    int breaks = 1; // a break is the innermost loop's or switch's
    for (size_t k = s->n; k-- > 0;) {
        const RcScope *x = &s->scopes[k];
        if (x->kind == RC_SCOPE_IF || from < x->first || from > x->last) continue;
        if (x->kind == RC_SCOPE_SWITCH && !switches) continue;
        if (breaks && rc_structure_after(s, x) == to) return RC_GO_BREAK;
        breaks = 0;
        if (x->kind != RC_SCOPE_LOOP) continue;
        if (to == x->first) return RC_GO_CONTINUE;
        break;
    }
    return RC_GO_GOTO;
}

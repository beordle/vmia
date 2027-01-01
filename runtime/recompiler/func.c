#include "func.h"

#include <stdlib.h>
#include <string.h>

static size_t lower_bound(const RcFunc *f, uint64_t pc) {
    size_t lo = 0, hi = f->nblocks;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f->blocks[mid]->pc < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

const IrBlock *rc_func_block(const RcFunc *f, uint64_t pc) {
    size_t i = lower_bound(f, pc);
    return i < f->nblocks && f->blocks[i]->pc == pc ? f->blocks[i] : NULL;
}

void rc_func_destroy(RcFunc *f) {
    for (size_t i = 0; i < f->nblocks; ++i) {
        ir_block_destroy(f->blocks[i]);
        free(f->blocks[i]);
    }
    for (size_t i = 0; i < f->ncalls; ++i) free(f->calls[i].seen);
    free(f->blocks);
    free(f->edges);
    free(f->out);
    free(f->in);
    free(f->by_to);
    free(f->calls);
    memset(f, 0, sizeof *f);
}

// Where a block may go on inside its function: (kind, address, operation) each.
typedef struct Target {
    uint64_t pc;
    uint32_t op;
    uint8_t kind;
} Target;

typedef struct Targets {
    Target *at;
    size_t n, cap;
} Targets;

static int push(Targets *w, RcEdgeKind kind, uint64_t pc, uint32_t op) {
    if (w->n == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 32;
        Target *p = realloc(w->at, cap * sizeof *p);
        if (!p) return -1;
        w->at = p;
        w->cap = cap;
    }
    w->at[w->n++] = (Target){pc, op, (uint8_t)kind};
    return 0;
}

// The other functions' entries a function is built among: sorted, and never its own.
typedef struct Others {
    const uint64_t *at;
    size_t n;
    uint64_t own;
} Others;

static int other(const Others *o, uint64_t pc) {
    size_t lo = 0, hi = o->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (o->at[mid] < pc) lo = mid + 1;
        else hi = mid;
    }
    return pc != o->own && lo < o->n && o->at[lo] == pc;
}

// The block's successors inside its function, appended to w. A jump to another function's entry
// is none: the function is left there, as by a call that does not come back (a tail call).
static int successors(const IrBlock *b, const RcSource *source, const Others *others, Targets *w) {
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE && push(w, RC_EDGE_EXIT_IF, op->imm, i)) return -1;
    }
    const IrTerm *t = &b->term;
    switch ((IrTermKind)t->kind) {
    case IR_TERM_JUMP:
        if (t->hint == IR_HINT_CALL) return push(w, RC_EDGE_AFTER_CALL, rc_block_end(b), b->nops);
        return other(others, t->pc) ? 0 : push(w, RC_EDGE_JUMP, t->pc, b->nops);
    case IR_TERM_BRANCH:
        return push(w, RC_EDGE_TAKEN, t->pc, b->nops) || push(w, RC_EDGE_NOT_TAKEN, t->pc_false, b->nops) ? -1 : 0;
    case IR_TERM_JUMP_IND: {
        if (t->hint == IR_HINT_CALL) return push(w, RC_EDGE_AFTER_CALL, rc_block_end(b), b->nops);
        const uint64_t *targets = NULL;
        size_t n = t->hint == IR_HINT_NONE && source->jump_targets ? source->jump_targets(source->ctx, b->pc, &targets) : 0;
        for (size_t i = 0; i < n; ++i)
            if (!other(others, targets[i]) && push(w, RC_EDGE_SEEN, targets[i], b->nops)) return -1;
        return 0;
    }
    case IR_TERM_SYSCALL:
        return push(w, RC_EDGE_AFTER_SYSCALL, t->pc, b->nops);
    default:
        return 0;
    }
}

uint32_t rc_func_block_index(const RcFunc *f, uint64_t pc) {
    size_t i = lower_bound(f, pc);
    return i < f->nblocks && f->blocks[i]->pc == pc ? (uint32_t)i : UINT32_MAX;
}

// The edges and the calls of the function's blocks, which are all there. 0, or -1 without memory.
static int connect(RcFunc *f, const RcSource *source, const Others *others) {
    Targets w = {0};
    size_t cap = 0, ncalls = 0;
    f->out = calloc(f->nblocks + 1, sizeof *f->out);
    f->in = calloc(f->nblocks + 1, sizeof *f->in);
    if (!f->out || !f->in) return -1;
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        const IrTerm *t = &b->term;
        w.n = 0;
        if (successors(b, source, others, &w)) return free(w.at), -1;
        f->out[i] = (uint32_t)f->nedges;
        for (size_t k = 0; k < w.n; ++k) {
            uint32_t to = rc_func_block_index(f, w.at[k].pc);
            if (to == UINT32_MAX) continue; // it leaves the function there
            if (f->nedges == cap) {
                cap = cap ? cap * 2 : 64;
                RcEdge *p = realloc(f->edges, cap * sizeof *p);
                if (!p) return free(w.at), -1;
                f->edges = p;
            }
            f->edges[f->nedges++] = (RcEdge){(uint32_t)i, to, w.at[k].op, w.at[k].kind};
        }
        if (t->kind == IR_TERM_JUMP_IND && t->hint == IR_HINT_NONE) f->open = 1;
        if ((t->kind == IR_TERM_JUMP || t->kind == IR_TERM_JUMP_IND) && t->hint == IR_HINT_CALL) ncalls++;
    }
    free(w.at);
    f->out[f->nblocks] = (uint32_t)f->nedges;
    f->by_to = malloc((f->nedges ? f->nedges : 1) * sizeof *f->by_to);
    f->calls = calloc(ncalls ? ncalls : 1, sizeof *f->calls);
    if (!f->by_to || !f->calls) return -1;
    for (size_t e = 0; e < f->nedges; ++e) f->in[f->edges[e].to + 1]++;
    for (size_t i = 0; i < f->nblocks; ++i) f->in[i + 1] += f->in[i];
    uint32_t *next = malloc((f->nblocks + 1) * sizeof *next);
    if (!next) return -1;
    memcpy(next, f->in, (f->nblocks + 1) * sizeof *next);
    for (size_t e = 0; e < f->nedges; ++e) f->by_to[next[f->edges[e].to]++] = (uint32_t)e;
    free(next);
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        const IrTerm *t = &b->term;
        if (!((t->kind == IR_TERM_JUMP || t->kind == IR_TERM_JUMP_IND) && t->hint == IR_HINT_CALL)) continue;
        RcCall *c = &f->calls[f->ncalls++];
        *c = (RcCall){.block = (uint32_t)i, .indirect = t->kind == IR_TERM_JUMP_IND, .ret = rc_block_end(b)};
        if (!c->indirect) {
            c->target = t->pc;
            continue;
        }
        const uint64_t *seen = NULL;
        size_t n = source->call_targets ? source->call_targets(source->ctx, b->pc, &seen) : 0;
        if (!n) continue;
        c->seen = malloc(n * sizeof *c->seen);
        if (!c->seen) return -1;
        memcpy(c->seen, seen, n * sizeof *c->seen);
        c->nseen = n;
    }
    return 0;
}

int rc_func_build(RcFunc *f, const IrGuest *guest, uint64_t entry, const RcSource *source, const uint64_t *entries, size_t nentries,
                  size_t max_blocks) {
    Targets w = {0};
    const Others others = {entries, entries ? nentries : 0, entry};
    int failed = 0;
    memset(f, 0, sizeof *f);
    f->guest = guest;
    f->entry = entry;
    f->guessed = source->guessed && source->guessed(source->ctx, entry);
    if (push(&w, RC_EDGE_JUMP, entry, 0)) failed = 1;
    while (!failed && w.n) {
        uint64_t pc = w.at[--w.n].pc;
        size_t at = lower_bound(f, pc);
        if (at < f->nblocks && f->blocks[at]->pc == pc) continue;
        if (f->nblocks >= max_blocks) {
            f->truncated = 1;
            continue;
        }
        IrBlock *b = malloc(sizeof *b);
        if (!b) {
            failed = 1;
            break;
        }
        ir_block_init(b, guest);
        if (source->lift(source->ctx, b, pc) || b->oom) {
            // Nothing the front end lifts there: an edge to it leaves the function, and whoever runs
            // the guest finds out what is there. The entry must lift.
            int oom = b->oom;
            ir_block_destroy(b);
            free(b);
            if (oom || pc == entry) failed = 1;
            continue;
        }
        if (f->nblocks == f->cap) {
            size_t cap = f->cap ? f->cap * 2 : 16;
            IrBlock **p = realloc(f->blocks, cap * sizeof *p);
            if (!p) {
                ir_block_destroy(b);
                free(b);
                failed = 1;
                break;
            }
            f->blocks = p;
            f->cap = cap;
        }
        memmove(f->blocks + at + 1, f->blocks + at, (f->nblocks - at) * sizeof *f->blocks);
        f->blocks[at] = b;
        f->nblocks++;
        if (successors(b, source, &others, &w)) failed = 1;
    }
    free(w.at);
    if (!failed && connect(f, source, &others)) failed = 1;
    if (failed) {
        rc_func_destroy(f);
        return -1;
    }
    return 0;
}

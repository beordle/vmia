#include "func.h"

#include "switch.h"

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

// The edges and the calls, which are made of the blocks.
static void disconnect(RcFunc *f) {
    for (size_t i = 0; i < f->ncalls; ++i) free(f->calls[i].seen);
    free(f->edges);
    free(f->out);
    free(f->in);
    free(f->by_to);
    free(f->calls);
    f->edges = NULL, f->out = f->in = f->by_to = NULL, f->calls = NULL;
    f->nedges = f->ncalls = 0;
}

void rc_func_destroy(RcFunc *f) {
    for (size_t i = 0; i < f->nblocks; ++i) {
        ir_block_destroy(f->blocks[i]);
        free(f->blocks[i]);
    }
    disconnect(f);
    for (size_t i = 0; i < f->njumps; ++i) free(f->jumps[i].at);
    free(f->jumps);
    free(f->blocks);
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
static int successors(const RcFunc *f, const IrBlock *b, const Others *others, Targets *w) {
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
        const RcJump *j = rc_func_jump(f, b->pc);
        for (size_t i = 0; j && i < j->n; ++i)
            if (!other(others, j->at[i]) && push(w, RC_EDGE_ADDRESS, j->at[i], b->nops)) return -1;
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

const RcJump *rc_func_jump(const RcFunc *f, uint64_t pc) {
    size_t lo = 0, hi = f->njumps;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f->jumps[mid].pc < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo < f->njumps && f->jumps[lo].pc == pc ? &f->jumps[lo] : NULL;
}

// Whether the block leaves with a stack pointer it read from memory (RcJump.back).
static int other_stack(const RcFunc *f, const IrBlock *b) {
    int loaded = 0;
    for (uint32_t k = 0; f->guest->stack_offset_count && k < b->nops; ++k)
        if (b->ops[k].op == IR_PUT && b->ops[k].imm == f->guest->stack_offsets[0] && b->ops[k].a != IR_NONE) loaded = b->ops[b->ops[k].a].op == IR_LOAD;
    return loaded;
}

// The jump of the block at pc, which is new: where a run saw it go. 0, or -1 without memory.
static int jump(RcFunc *f, const RcSource *source, const IrBlock *b, uint64_t pc) {
    size_t at = 0;
    while (at < f->njumps && f->jumps[at].pc < pc) ++at;
    RcJump *p = realloc(f->jumps, (f->njumps + 1) * sizeof *p);
    if (!p) return -1;
    f->jumps = p;
    const uint64_t *seen = NULL;
    const int back = other_stack(f, b);
    size_t n = source->jump_targets && !back ? source->jump_targets(source->ctx, pc, &seen) : 0;
    RcJump j = {.pc = pc, .back = (uint8_t)back, .n = n, .at = malloc((n ? n : 1) * sizeof *j.at)};
    if (!j.at) return -1;
    if (n) memcpy(j.at, seen, n * sizeof *seen);
    memmove(p + at + 1, p + at, (f->njumps - at) * sizeof *p);
    p[at] = j;
    f->njumps++;
    return 0;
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
        if (successors(f, b, others, &w)) return free(w.at), -1;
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

// The blocks the work reaches, and what it gives rise to. 0, or -1.
static int reach(RcFunc *f, const RcSource *source, const Others *others, Targets *w, size_t max_blocks) {
    while (w->n) {
        uint64_t pc = w->at[--w->n].pc;
        size_t at = lower_bound(f, pc);
        if (at < f->nblocks && f->blocks[at]->pc == pc) continue;
        if (f->nblocks >= max_blocks) {
            f->truncated = 1;
            continue;
        }
        IrBlock *b = malloc(sizeof *b);
        if (!b) return -1;
        ir_block_init(b, f->guest);
        if (source->lift(source->ctx, b, pc) || b->oom) {
            // Nothing the front end lifts there: an edge to it leaves the function, and whoever runs
            // the guest finds out what is there. The entry must lift.
            int oom = b->oom;
            ir_block_destroy(b);
            free(b);
            if (oom || pc == f->entry) return -1;
            continue;
        }
        if (f->nblocks == f->cap) {
            size_t cap = f->cap ? f->cap * 2 : 16;
            IrBlock **p = realloc(f->blocks, cap * sizeof *p);
            if (!p) {
                ir_block_destroy(b);
                free(b);
                return -1;
            }
            f->blocks = p;
            f->cap = cap;
        }
        memmove(f->blocks + at + 1, f->blocks + at, (f->nblocks - at) * sizeof *f->blocks);
        f->blocks[at] = b;
        f->nblocks++;
        if (b->term.kind == IR_TERM_JUMP_IND && b->term.hint == IR_HINT_NONE && jump(f, source, b, pc)) return -1;
        if (successors(f, b, others, w)) return -1;
    }
    return 0;
}

static int has(const uint64_t *at, size_t n, uint64_t pc) {
    for (size_t i = 0; i < n; ++i)
        if (at[i] == pc) return 1;
    return 0;
}

// Where the function's indirect jumps go by their tables, by the edges there are (switch.h): what is
// new is more work, and may lead to more ways to a jump. 0, or -1 without memory.
static int tables(RcFunc *f, const RcSource *source, const Others *others, const RcRange *own, Targets *w) {
    for (size_t i = 0; i < f->njumps; ++i) {
        RcJump *j = &f->jumps[i];
        uint64_t *at = NULL;
        size_t n = 0;
        int all = rc_switch_targets(f, rc_func_block_index(f, j->pc), source, own, &at, &n), failed = all < 0;
        // Gone where the table does not say: the table is not all there is.
        for (size_t k = 0; k < j->n; ++k) all = all && has(at, n, j->at[k]);
        j->all = (uint8_t)(all > 0);
        for (size_t k = 0; k < n && !failed; ++k) {
            if (has(j->at, j->n, at[k])) continue;
            uint64_t *p = realloc(j->at, (j->n + 1) * sizeof *p);
            if (!p) {
                failed = 1;
                break;
            }
            j->at = p;
            p[j->n++] = at[k];
            if (!other(others, at[k])) failed = push(w, RC_EDGE_ADDRESS, at[k], 0) != 0;
        }
        free(at);
        if (failed) return -1;
    }
    return 0;
}

int rc_func_build(RcFunc *f, const IrGuest *guest, uint64_t entry, const RcSource *source, const uint64_t *entries, size_t nentries,
                  const RcRange *own, size_t max_blocks) {
    Targets w = {0};
    const Others others = {entries, entries ? nentries : 0, entry};
    memset(f, 0, sizeof *f);
    f->guest = guest;
    f->entry = entry;
    f->guessed = source->guessed && source->guessed(source->ctx, entry);
    RcRange to_next = {entry, UINT64_MAX};
    for (size_t i = 0; i < others.n && !own && to_next.to == UINT64_MAX; ++i)
        if (others.at[i] > entry && !(source->guessed && source->guessed(source->ctx, others.at[i]))) to_next.to = others.at[i];
    if (!own && others.n) own = &to_next;
    int failed = push(&w, RC_EDGE_JUMP, entry, 0);
    while (!failed) {
        failed = reach(f, source, &others, &w, max_blocks) || connect(f, source, &others) || tables(f, source, &others, own, &w);
        if (failed || !w.n) break;
        disconnect(f);
    }
    for (size_t i = 0; i < f->njumps; ++i) f->open |= !f->jumps[i].all;
    free(w.at);
    if (failed) {
        rc_func_destroy(f);
        return -1;
    }
    return 0;
}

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
    free(f->blocks);
    memset(f, 0, sizeof *f);
}

typedef struct Work {
    uint64_t *pc;
    size_t n, cap;
} Work;

static int push(Work *w, uint64_t pc) {
    if (w->n == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 32;
        uint64_t *p = realloc(w->pc, cap * sizeof *p);
        if (!p) return -1;
        w->pc = p;
        w->cap = cap;
    }
    w->pc[w->n++] = pc;
    return 0;
}

// The block's direct successors inside its function.
static int successors(const IrBlock *b, const RcSource *source, Work *w) {
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE && push(w, op->imm)) return -1;
    }
    const IrTerm *t = &b->term;
    switch ((IrTermKind)t->kind) {
    case IR_TERM_JUMP:
        return push(w, t->hint == IR_HINT_CALL ? rc_block_end(b) : t->pc);
    case IR_TERM_BRANCH:
        return push(w, t->pc) || push(w, t->pc_false) ? -1 : 0;
    case IR_TERM_JUMP_IND: {
        if (t->hint == IR_HINT_CALL) return push(w, rc_block_end(b));
        const uint64_t *targets = NULL;
        size_t n = t->hint == IR_HINT_NONE && source->jump_targets ? source->jump_targets(source->ctx, b->pc, &targets) : 0;
        for (size_t i = 0; i < n; ++i)
            if (push(w, targets[i])) return -1;
        return 0;
    }
    case IR_TERM_SYSCALL:
        return push(w, t->pc);
    default:
        return 0;
    }
}

int rc_func_build(RcFunc *f, const IrGuest *guest, uint64_t entry, const RcSource *source, size_t max_blocks) {
    Work w = {0};
    int failed = 0;
    memset(f, 0, sizeof *f);
    f->guest = guest;
    f->entry = entry;
    if (push(&w, entry)) failed = 1;
    while (!failed && w.n) {
        uint64_t pc = w.pc[--w.n];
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
        if (successors(b, source, &w)) failed = 1;
    }
    free(w.pc);
    if (failed) {
        rc_func_destroy(f);
        return -1;
    }
    return 0;
}

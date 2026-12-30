#include "frame.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "arch/ir/ir_ops.h"
#include "bits.h"

static int bit(const uint64_t *bits, uint32_t offset) { return rc_stack_bit(bits, offset); }

static uint32_t bytes_of(IrType ty) { return ty == IR_V128 ? 16 : (uint32_t)ir_bits(ty) / 8; }

typedef struct {
    RcFrame *f;
    size_t cap;
    int failed;
} Cells;

// One more access of `bytes` at `at`: a cell of its own until the cells are joined.
static RcCell *cell(Cells *c, int64_t at, uint32_t bytes) {
    RcFrame *f = c->f;
    for (size_t i = 0; i < f->ncells; ++i)
        if (f->cells[i].at == at && f->cells[i].bytes == bytes) return &f->cells[i];
    if (f->ncells == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 16;
        RcCell *p = realloc(f->cells, cap * sizeof *p);
        if (!p) return c->failed = 1, NULL;
        f->cells = p, c->cap = cap;
    }
    f->cells[f->ncells] = (RcCell){.at = at, .bytes = bytes, .saved = UINT32_MAX};
    return &f->cells[f->ncells++];
}

static void escape(RcFrame *f, int64_t at) {
    if (!f->escapes || at < f->lowest) f->lowest = at;
    f->escapes = 1;
}

static int by_at(const void *a, const void *b) {
    const RcCell *x = a, *y = b;
    return x->at < y->at ? -1 : x->at > y->at ? 1 : x->bytes < y->bytes ? 1 : x->bytes > y->bytes ? -1 : 0;
}

// Cells that overlap are one cell.
static void join(RcFrame *f) {
    if (!f->ncells) return;
    qsort(f->cells, f->ncells, sizeof *f->cells, by_at);
    size_t n = 0;
    for (size_t i = 1; i < f->ncells; ++i) {
        RcCell *a = &f->cells[n], *b = &f->cells[i];
        if (b->at >= a->at + (int64_t)a->bytes) {
            f->cells[++n] = *b;
            continue;
        }
        int64_t end = b->at + (int64_t)b->bytes;
        if (end > a->at + (int64_t)a->bytes) a->bytes = (uint32_t)(end - a->at);
        a->loads += b->loads, a->stores += b->stores, a->mixed = 1;
        if (a->saved != b->saved) a->saved = UINT32_MAX - 1; // not one register's
    }
    f->ncells = n + 1;
}

static int frame(RcFrames *fr, size_t fi) {
    const RcStack *s = fr->s;
    const RcProgram *p = s->v->p;
    const RcFunc *f = p->funcs[fi];
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFuncStack *st = &s->funcs[fi];
    RcFrame *out = &fr->funcs[fi];
    Cells cells = {.f = out};
    uint32_t nslots = (uint32_t)fv->slots.n, sp = p->guest->stack_offset_count ? p->guest->stack_offsets[0] : UINT32_MAX;
    if (st->slot == UINT32_MAX) return 0;
    out->whole = 1;
    size_t site = 0, total = (size_t)ssa->base[f->nblocks] + ssa->ndefs;
    uint64_t *bits = calloc(total ? total : 1, sizeof *bits);
    if (!bits) return -1;
    rc_stack_wants(s, fi, bits);
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        if (st->in[i].kind == RC_SP_NOT || st->end[i].kind == RC_SP_NOT) out->whole = 0;
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            RcValue v = ssa->base[i] + k;
            const IrValue operands[3] = {op->a, op->b, op->c};
            int access = op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_ATOMIC_RMW || op->op == IR_CMPXCHG;
            for (int n = 0; n < 3; ++n) {
                if (operands[n] == IR_NONE) continue;
                RcSp x = st->of[ssa->base[i] + operands[n]];
                if (!rc_sp_frame(s, x)) continue;
                if (access && n == 0) {
                    RcCell *c = cell(&cells, x.plus, bytes_of((IrType)(op->op == IR_STORE ? op->sty : op->ty)));
                    if (!c) return free(bits), -1;
                    if (op->op != IR_STORE) c->loads++;
                    if (op->op != IR_LOAD) c->stores++;
                    // What is stored: what one register held at entry, or anything else.
                    RcSp value = op->op == IR_STORE ? st->of[ssa->base[i] + op->b] : (RcSp){RC_SP_NOT, 0, 0};
                    uint32_t from = op->op == IR_LOAD ? c->saved
                                    : value.kind == RC_SP_PLUS && value.base != sp && !value.plus && c->bytes == 8 ? value.base
                                                                                                                   : UINT32_MAX - 1;
                    if (op->op != IR_LOAD) c->saved = c->saved == UINT32_MAX || c->saved == from ? from : UINT32_MAX - 1;
                    continue;
                }
                if (!rc_bits_wants(&fv->slots, b, op, n, bits[v])) continue;                  // nobody wants what comes of it
                if (op->op == IR_PUT && rc_slots_of(&fv->slots, op)) continue;                // a copy
                if ((op->op == IR_ADD || op->op == IR_SUB) && rc_sp_frame(s, st->of[v])) continue; // moved by a constant
                if (op->op == IR_EQ || op->op == IR_NE || op->op == IR_LTU || op->op == IR_LTS || op->op == IR_LEU || op->op == IR_LES)
                    continue; // compared: nothing of it goes on
                escape(out, x.plus);
            }
        }
        RcLeave leave;
        if (!rc_stack_leave(s, fi, i, &site, &leave)) continue;
        for (size_t q = 0; q < nslots; ++q) {
            RcValue w = st->pre[i * nslots + q];
            if (w != RC_NO_VALUE && rc_sp_frame(s, st->of[w]) && rc_stack_hands(s, &leave, &fv->slots.slots[q])) escape(out, st->of[w].plus);
        }
        int call = leave.call;
        uint32_t callee = leave.callee;
        // Arguments on the stack: above the return address the call pushed.
        if (!call || st->end[i].kind != RC_SP_PLUS) continue;
        RcCell *pushed = cell(&cells, st->end[i].plus, 8); // the return address: the callee's to load
        if (!pushed) return free(bits), -1;
        pushed->passed = 1;
        for (unsigned n = 0; callee != RC_NO_FUNC && n < 64; ++n) {
            if (!(s->funcs[callee].stack_takes >> n & 1)) continue;
            RcCell *c = cell(&cells, st->end[i].plus + 8 + 8 * (int64_t)n, 8);
            if (!c) return free(bits), -1;
            c->passed = 1;
        }
        if (callee == RC_NO_FUNC) { // marked once the cells are joined: remember where the bottom is
            RcCell *c = cell(&cells, st->end[i].plus + 8, 0);
            if (!c) return free(bits), -1;
            c->maybe_passed = 1;
        }
    }
    free(bits);
    // The bottoms of the frame at calls of somebody unknown were kept as cells of no bytes: out with
    // them, and the run of cells from each upward may be arguments.
    size_t nbottoms = 0;
    int64_t *bottoms = malloc((out->ncells ? out->ncells : 1) * sizeof *bottoms);
    if (!bottoms) return -1;
    size_t kept = 0;
    for (size_t i = 0; i < out->ncells; ++i) {
        if (!out->cells[i].bytes) bottoms[nbottoms++] = out->cells[i].at;
        else out->cells[kept++] = out->cells[i];
    }
    out->ncells = kept;
    join(out);
    for (size_t k = 0; k < nbottoms; ++k) {
        int64_t at = bottoms[k];
        for (size_t i = 0; i < out->ncells; ++i) {
            RcCell *c = &out->cells[i];
            if (c->at != at || c->at >= 0) continue;
            c->maybe_passed = 1;
            at += c->bytes;
        }
    }
    free(bottoms);
    for (size_t i = 0; i < out->ncells; ++i) {
        RcCell *c = &out->cells[i];
        c->reachable = out->escapes && c->at + (int64_t)c->bytes > out->lowest;
        if (c->at >= 8) c->kind = RC_CELL_ARGUMENT;
        else if (c->at == 0 && c->bytes == 8) c->kind = RC_CELL_RETURN;
        else if (c->at > -8 && c->at < 8) c->kind = RC_CELL_ARGUMENT, out->whole = 0; // across the return address
        else if (c->saved < UINT32_MAX - 1 && bit(st->keeps, c->saved)) c->kind = RC_CELL_SAVED;
        else c->kind = RC_CELL_LOCAL;
        if (c->kind != RC_CELL_SAVED) c->saved = UINT32_MAX;
    }
    if (cells.failed) return -1;
    // Which saved registers may be variables. First those whose every access is the whole cell,
    // with every load proven; then, of at most 64 of them, those never loaded twice in a row.
    size_t ncand = 0;
    uint8_t *cand = calloc(out->ncells ? out->ncells : 1, 1); // 1 + the cell's bit
    uint64_t *state = calloc(3 * (f->nblocks ? f->nblocks : 1), sizeof *state);
    if (!cand || !state) return free(cand), free(state), -1;
    for (size_t k = 0; k < out->ncells; ++k) {
        RcCell *c = &out->cells[k];
        int saved = c->kind == RC_CELL_SAVED && c->bytes == 8;
        int local = c->kind == RC_CELL_LOCAL && (c->bytes == 1 || c->bytes == 2 || c->bytes == 4 || c->bytes == 8);
        if ((saved || local) && !c->mixed && rc_cell_private(out, c) && ncand < 64) cand[k] = (uint8_t)(1 + ncand++);
    }
    uint64_t bad = 0, *in = state, *end = state + f->nblocks, *any = state + 2 * f->nblocks;
    for (int changed = 1; changed && ncand;) {
        changed = 0;
        for (size_t i = 0; i < f->nblocks; ++i) {
            const IrBlock *b = f->blocks[i];
            uint64_t now = 0, all;
            for (size_t e = 0; e < f->nedges; ++e)
                if (f->edges[e].to == i) now |= f->edges[e].kind == RC_EDGE_EXIT_IF ? any[f->edges[e].from] : end[f->edges[e].from];
            in[i] = all = now;
            for (uint32_t k = 0; k < b->nops; ++k) {
                const IrOp *op = &b->ops[k];
                if (op->op != IR_LOAD && op->op != IR_STORE && op->op != IR_ATOMIC_RMW && op->op != IR_CMPXCHG) continue;
                RcSp x = st->of[ssa->base[i] + op->a];
                if (!rc_sp_frame(s, x)) continue;
                for (size_t q = 0; q < out->ncells; ++q) {
                    const RcCell *c = &out->cells[q];
                    IrType ty = op->op == IR_STORE ? (IrType)op->sty : ir_value_type(b, k);
                    int64_t wide = op->op == IR_LOAD || op->op == IR_STORE ? (int64_t)ir_type_bytes(ty) : 16;
                    if (!cand[q] || x.plus + wide <= c->at || x.plus >= c->at + (int64_t)c->bytes) continue;
                    uint64_t m = UINT64_C(1) << (cand[q] - 1);
                    RcSp got = st->of[ssa->base[i] + k];
                    // A local: every access a load or a store of the whole cell, no vector.
                    if (c->kind == RC_CELL_LOCAL) {
                        if ((op->op != IR_LOAD && op->op != IR_STORE) || x.plus != c->at || wide != (int64_t)c->bytes || ty == IR_V128) bad |= m;
                        continue;
                    }
                    if (op->op == IR_STORE) now &= ~m;
                    else if (op->op != IR_LOAD || now & m || got.kind != RC_SP_PLUS || got.base != c->saved || got.plus) bad |= m;
                    else now |= m;
                }
                all |= now;
            }
            if (end[i] != now || any[i] != all) end[i] = now, any[i] = all, changed = 1;
        }
    }
    for (size_t k = 0; k < out->ncells; ++k) out->cells[k].variable = cand[k] && !(bad >> (cand[k] - 1) & 1);
    free(cand);
    free(state);
    return 0;
}

int rc_frames_build(RcFrames *fr, const RcStack *s) {
    memset(fr, 0, sizeof *fr);
    fr->s = s;
    size_t n = s->v->p->nfuncs;
    fr->funcs = calloc(n ? n : 1, sizeof *fr->funcs);
    if (!fr->funcs) return -1;
    for (size_t i = 0; i < n; ++i)
        if (frame(fr, i)) return rc_frames_destroy(fr), -1;
    return 0;
}

void rc_frames_destroy(RcFrames *fr) {
    for (size_t i = 0; fr->funcs && fr->s && i < fr->s->v->p->nfuncs; ++i) free(fr->funcs[i].cells);
    free(fr->funcs);
    memset(fr, 0, sizeof *fr);
}

const RcCell *rc_frame_private(const RcFrames *fr, size_t fi, int64_t at) {
    const RcFrame *f = &fr->funcs[fi];
    for (size_t i = 0; i < f->ncells; ++i)
        if (at >= f->cells[i].at && at < f->cells[i].at + (int64_t)f->cells[i].bytes)
            return rc_cell_private(f, &f->cells[i]) ? &f->cells[i] : NULL;
    return NULL;
}

const RcCell *rc_frame_variable(const RcFrames *fr, size_t fi, int64_t at) {
    const RcFrame *f = &fr->funcs[fi];
    for (size_t i = 0; i < f->ncells; ++i)
        if (f->cells[i].at == at) return f->cells[i].variable ? &f->cells[i] : NULL;
    return NULL;
}

void rc_frames_print(const RcFrames *fr, FILE *out) {
    const RcProgram *p = fr->s->v->p;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFrame *f = &fr->funcs[i];
        fprintf(out, "function %" PRIx64 ": %s", p->funcs[i]->entry, f->whole ? "frame known" : "frame not known whole");
        if (f->escapes) fprintf(out, "; an address of it leaves, the lowest %+" PRId64, f->lowest);
        fputs("\n", out);
        for (size_t k = 0; k < f->ncells; ++k) {
            const RcCell *c = &f->cells[k];
            static const char *const kinds[] = {"local", "saved", "return address", "argument"};
            fprintf(out, "  %+" PRId64 " %" PRIu32 " bytes: %s", c->at, c->bytes, kinds[c->kind]);
            if (c->kind == RC_CELL_SAVED && p->guest->slot_name && p->guest->slot_name(c->saved))
                fprintf(out, " %s", p->guest->slot_name(c->saved));
            fprintf(out, "; %" PRIu32 " loads, %" PRIu32 " stores%s%s%s%s%s\n", c->loads, c->stores, c->mixed ? "; of several sizes" : "",
                    c->reachable ? "; reachable" : "", c->passed ? "; passed to a callee" : "",
                    c->maybe_passed ? "; may be passed to a callee" : "", c->variable ? "; private, a variable" : rc_cell_private(f, c) ? "; private" : "");
        }
    }
}

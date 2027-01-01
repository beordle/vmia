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

static void left(RcFrame *f, int64_t at);
static void escape(RcFrame *f, int64_t at) {
    if (!f->escapes || at < f->lowest) f->lowest = at;
    f->escapes = 1;
    left(f, at);
}
// An address from which on somebody else reads.
static void left(RcFrame *f, int64_t at) {
    if (f->nleft == f->left_cap) {
        size_t cap = f->left_cap ? 2 * f->left_cap : 8;
        int64_t *p = realloc(f->left, cap * sizeof *p);
        if (!p) {
            f->left_lost = 1;
            return;
        }
        f->left = p, f->left_cap = cap;
    }
    f->left[f->nleft++] = at;
}

static int by_place(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

// A cell that is no part of an object: it is a variable, or a call's return address.
static int apart(const RcCell *c) { return c->variable || c->link || c->kept; } // not `argument`: the code that runs has it in the frame
// A cell that is an object alone whatever addresses left below it: where a register is saved.
static int alone(const RcCell *c) { return !c->word && (!c->reachable || c->kind == RC_CELL_SAVED); }

// The frame's objects (frame.h), once its cells are what they are.
// An address of the frame with something added that is no constant: an array's element, the
// step what that something is multiplied by.
static void indexed(RcFrame *f, int64_t at, uint32_t step, int below) {
    for (size_t i = 0; i < f->nindexed; ++i)
        if (f->indexed[i] == at) {
            if (step < f->step[i]) f->step[i] = step;
            f->below[i] |= (uint8_t)below;
            return;
        }
    int64_t *p = realloc(f->indexed, (f->nindexed + 1) * sizeof *p);
    if (p) f->indexed = p;
    uint32_t *q = p ? realloc(f->step, (f->nindexed + 1) * sizeof *q) : NULL;
    if (q) f->step = q;
    uint8_t *r = q ? realloc(f->below, f->nindexed + 1) : NULL;
    if (!r) { // forgotten: the object is then bytes, and nothing is known of what is below it
        f->left_lost = 1;
        return;
    }
    f->below = r;
    f->indexed[f->nindexed] = at, f->step[f->nindexed] = step, f->below[f->nindexed++] = (uint8_t)below;
}

static void spanned(RcFrame *f, int64_t at, uint32_t bytes) {
    for (size_t i = 0; i < f->nspans; ++i)
        if (f->spans[2 * i] == at && f->spans[2 * i + 1] == at + (int64_t)bytes) return;
    int64_t *p = realloc(f->spans, 2 * (f->nspans + 1) * sizeof *p);
    if (!p) {
        f->left_lost = 1;
        return;
    }
    f->spans = p;
    p[2 * f->nspans] = at, p[2 * f->nspans++ + 1] = at + (int64_t)bytes;
}

// Whether what the operation computes, read as a number with a sign, is known not to be below 0:
// something narrower widened with zeros, or masked with a constant that has no top bit, and such a
// thing of 32 bits or fewer times a small constant.
static int not_below(const IrBlock *b, IrValue v, int narrow) {
    if (v == IR_NONE) return 0;
    const IrOp *op = &b->ops[v];
    const IrOp *x = op->a != IR_NONE ? &b->ops[op->a] : NULL, *y = op->b != IR_NONE ? &b->ops[op->b] : NULL;
    if (op->op == IR_ZEXT) return ir_bits((IrType)op->sty) <= (narrow ? 32 : 63);
    if (op->op == IR_AND) return (x && ir_is_plain_const(x) && x->imm <= (narrow ? UINT32_MAX : (uint64_t)INT64_MAX)) || (y && ir_is_plain_const(y) && y->imm <= (narrow ? UINT32_MAX : (uint64_t)INT64_MAX));
    if ((op->op == IR_SHL && y && ir_is_plain_const(y) && y->imm < 16) || (op->op == IR_MUL && y && ir_is_plain_const(y) && y->imm < 65536)) return not_below(b, op->a, 1);
    return 0;
}

static int objects(RcFrame *out) {
    if (!out->whole || out->left_lost) return 0;
    // Where something starts or ends for certain (2): a cell that is apart; a cell no address that
    // left reaches; the return address. Where something may start (1): an address that left. And
    // where it is only read to (0): a cell after a gap. What starts where an address left goes on
    // to the next certain place, gaps and all: whoever has the address can reach that far (the run
    // says so: tests/recompiler, "objects"), and so past another address that left, which may be
    // of something inside it as well as of the next thing (a record's array given to one callee,
    // the record to another: the reading form's own run found the two taken apart).
    size_t cap = out->nleft + 2 * out->ncells + 1, n = 0;
    int64_t *at = malloc(2 * cap * sizeof *at); // the place, then 1 when it is certain
    RcObject *obj = malloc(cap * sizeof *obj);
    if (!at || !obj) return free(at), free(obj), -1;
    for (size_t i = 0; i < out->nleft; ++i)
        if (out->left[i] < 0) at[2 * n] = out->left[i], at[2 * n++ + 1] = 1;
    for (size_t i = 0; i < out->ncells; ++i) {
        const RcCell *c = &out->cells[i];
        if (c->at >= 0) continue;
        int certain = apart(c) || alone(c);
        if (certain || !i || apart(c - 1) || (c - 1)->at + (int64_t)(c - 1)->bytes < c->at) at[2 * n] = c->at, at[2 * n++ + 1] = 2 * certain;
        if (certain) at[2 * n] = c->at + (int64_t)c->bytes < 0 ? c->at + (int64_t)c->bytes : 0, at[2 * n++ + 1] = 2;
    }
    at[2 * n] = 0, at[2 * n++ + 1] = 2;
    qsort(at, n, 2 * sizeof *at, by_place);
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) { // once each, and none inside a cell or a span
        int inside = 0;
        if (m && at[2 * (m - 1)] == at[2 * i]) {
            at[2 * (m - 1) + 1] |= at[2 * i + 1];
            continue;
        }
        for (size_t k = 0; k < out->ncells && !inside; ++k) inside = out->cells[k].at < at[2 * i] && at[2 * i] < out->cells[k].at + (int64_t)out->cells[k].bytes;
        for (size_t k = 0; k < out->nspans && !inside; ++k) inside = out->spans[2 * k] < at[2 * i] && at[2 * i] < out->spans[2 * k + 1];
        if (!inside) at[2 * m] = at[2 * i], at[2 * m++ + 1] = at[2 * i + 1];
    }
    size_t nobj = 0;
    for (size_t i = 0, next; i + 1 < m; i = next) {
        int leaves = 0;
        for (size_t k = 0; k < out->nleft; ++k) leaves |= out->left[k] == at[2 * i];
        // Bytes no cell is in, before an address that left to which something that may be below 0
        // is added: whoever has the address can reach them, so they are of what starts there
        // (an array filled from its end).
        int64_t inner = at[2 * i];
        if (!leaves && i + 2 < m && at[2 * (i + 1) + 1] < 2) {
            int below = 0, empty = 1;
            for (size_t k = 0; k < out->nindexed; ++k) below |= out->indexed[k] == at[2 * (i + 1)] && out->below[k];
            for (size_t k = 0; k < out->ncells; ++k) empty &= out->cells[k].at + (int64_t)out->cells[k].bytes <= at[2 * i] || out->cells[k].at >= at[2 * (i + 1)];
            if (below && empty) leaves = 1, inner = at[2 * (i + 1)];
        }
        next = i + 1;
        while (leaves && next + 1 < m && at[2 * next + 1] < 2) next++;
        const RcCell *first = NULL, *last = NULL;
        size_t ncells = 0;
        int hole = 0;
        for (size_t k = 0; k < out->ncells; ++k) {
            const RcCell *c = &out->cells[k];
            if (c->at < at[2 * i] || c->at >= at[2 * next]) continue;
            if (apart(c)) hole = 1;
            else first = first ? first : c, last = c, ncells++;
        }
        if (hole || (!first && !leaves)) continue;
        int64_t end = (leaves && !(first && alone(first))) || !last ? at[2 * next] : last->at + (int64_t)last->bytes;
        RcObject o = {.at = at[2 * i], .bytes = (uint32_t)(end - at[2 * i]), .leaves = (uint8_t)leaves};
        if (ncells == 1 && first->at == o.at && !first->mixed && (first->bytes == 1 || first->bytes == 2 || first->bytes == 4 || first->bytes == 8) &&
            (o.bytes == first->bytes || (!leaves && o.bytes <= 8)))
            o.scalar = 1, o.bytes = first->bytes;
        // What it is made of. An array: its address is indexed, and what is accessed of it by a
        // constant is elements. A record: its cells are its fields.
        uint32_t step = 0;
        for (size_t k = 0; k < out->nindexed; ++k)
            if (out->indexed[k] == o.at || out->indexed[k] == inner) step = out->step[k];
        int bytes_only = 1;
        int fields = !o.scalar && ncells > 0, elements = !o.scalar && (step == 1 || step == 2 || step == 4 || step == 8) && o.bytes % step == 0;
        const RcCell *before = NULL;
        for (size_t k = 0; k < out->ncells; ++k) {
            const RcCell *c = &out->cells[k];
            if (c->at < o.at || c->at >= o.at + (int64_t)o.bytes) continue;
            int plain = !c->mixed && (c->bytes == 1 || c->bytes == 2 || c->bytes == 4 || c->bytes == 8) && c->at + (int64_t)c->bytes <= o.at + (int64_t)o.bytes;
            fields &= plain && (!before || before->at + (int64_t)before->bytes <= c->at);
            elements = elements && (step == 1 || (!c->mixed && c->bytes % step == 0 && (c->at - o.at) % step == 0)); // or several at once: a copy
            bytes_only &= c->bytes == 1;
            before = c;
        }
        if (elements) o.element = step;
        else if (fields && !step && bytes_only && ncells > 2) o.element = 1; // written a byte at a time: bytes
        else if (fields && !step) o.record = 1;
        obj[nobj++] = o;
    }
    free(at);
    out->objects = obj, out->nobjects = nobj;
    return 0;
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
        a->passed |= b->passed, a->maybe_passed |= b->maybe_passed;
        if (a->saved != b->saved) a->saved = UINT32_MAX - 1; // not one register's
    }
    f->ncells = n + 1;
}

// What a function's operations and calls say of its frame, until every function's are read: who may
// see a word passed on the stack depends on what the callee does with the address of it.
typedef struct Handed { // a call, or a jump to another function
    int64_t bottom;     // where the stack pointer is as the callee starts
    uint32_t callee;    // RC_NO_FUNC: not known
    uint8_t call;
} Handed;
typedef struct Scan {
    int64_t *given; // the addresses of the frame handed over in a register, where a block ends
    size_t ngiven;
    Handed *handed;
    size_t nhanded;
    int64_t lent;   // the lowest address of its caller's words on the stack that left the function's hands; 0: none
} Scan;

static void lend(Scan *scan, int64_t at) {
    if (at >= 8 && (!scan->lent || at < scan->lent)) scan->lent = at;
}

// The 8 bytes a call of the function leaves its return address in that `at` is in, when the function
// puts nothing else there: where they start; 1 when there are none.
static int64_t link_at(const RcStack *s, size_t fi, int64_t at) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncStack *st = &s->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    int64_t link = 1;
    for (size_t i = 0; i < f->nblocks && link > 0; ++i)
        if (f->blocks[i]->term.hint == IR_HINT_CALL && rc_sp_frame(s, st->end[i]) && st->end[i].plus <= at && at < st->end[i].plus + 8) link = st->end[i].plus;
    for (size_t i = 0; link < 0 && i < f->nblocks; ++i)
        for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
            const IrOp *op = &f->blocks[i]->ops[k];
            if (op->op != IR_LOAD && op->op != IR_STORE) continue;
            RcSp x = st->of[ssa->base[i] + op->a];
            int64_t bytes = bytes_of((IrType)(op->op == IR_STORE ? op->sty : op->ty));
            if (!rc_sp_frame(s, x) || x.plus + bytes <= link || x.plus >= link + 8) continue;
            if (op->op == IR_LOAD || x.plus != link || bytes != 8 || op->b == IR_NONE || f->blocks[i]->ops[op->b].op != IR_CONST) return 1;
        }
    return link;
}

static int index_of(const RcStack *s, size_t fi, size_t block, IrValue k, int64_t *at, IrValue *index) {
    const IrBlock *b = s->v->p->funcs[fi]->blocks[block];
    const IrOp *op = &b->ops[k];
    const RcSp *of = s->funcs[fi].of + s->v->funcs[fi].ssa.base[block];
    if ((op->op != IR_ADD && op->op != IR_SUB) || op->ty != IR_I64 || op->a == IR_NONE || op->b == IR_NONE) return 0;
    for (int n = 0; n < 2 && op->op == IR_ADD; ++n) {
        IrValue base = n ? op->b : op->a, other = n ? op->a : op->b;
        if (!rc_sp_frame(s, of[base]) || rc_sp_frame(s, of[k]) || ir_is_plain_const(&b->ops[other])) continue;
        *at = of[base].plus;
        // `fp + (x - 64)` is the place fp - 64 as well, with x added.
        for (const IrOp *add = &b->ops[other]; (add->op == IR_ADD || add->op == IR_SUB) && add->ty == IR_I64 && add->a != IR_NONE && add->b != IR_NONE;
             add = &b->ops[other]) {
            int first = add->op == IR_ADD && ir_is_plain_const(&b->ops[add->a]);
            if (!first && !ir_is_plain_const(&b->ops[add->b])) break;
            int64_t by = (int64_t)b->ops[first ? add->a : add->b].imm;
            *at += add->op == IR_ADD ? by : -by;
            other = first ? add->b : add->a;
        }
        return *index = other, 1;
    }
    if (!ir_is_plain_const(&b->ops[op->b]) || !index_of(s, fi, block, op->a, at, index)) return 0;
    *at += op->op == IR_ADD ? (int64_t)b->ops[op->b].imm : -(int64_t)b->ops[op->b].imm;
    return 1;
}

int rc_frame_indexed(const RcStack *s, size_t fi, size_t block, IrValue k, int64_t *at, int64_t *less, IrValue *index) {
    if (k == IR_NONE || !index_of(s, fi, block, k, at, index)) return 0;
    int64_t link = *at < 0 ? link_at(s, fi, *at) : 1;
    *less = link < 0 ? link + 8 - *at : 0;
    *at += *less;
    return 1;
}

// Whether the block uses the sum k only to add constants to it.
static int only_moved(const IrBlock *b, const RcSsa *ssa, size_t block, IrValue k) {
    int moved = 0;
    for (uint32_t u = k + 1; u < b->nops; ++u) {
        const IrOp *op = &b->ops[u];
        if (op->a != k && op->b != k && op->c != k) continue;
        if (!ssa->live[ssa->base[block] + u]) continue;
        if ((op->op != IR_ADD && op->op != IR_SUB) || op->a != k || op->b == IR_NONE || !ir_is_plain_const(&b->ops[op->b])) return 0;
        moved = 1;
    }
    return moved && b->term.cond != k && b->term.target != k;
}

// An address of the frame with something added that is no constant, as operation k computes it.
static void indexes(RcFrame *out, Scan *scan, const RcStack *s, size_t fi, size_t block, IrValue k) {
    const IrBlock *b = s->v->p->funcs[fi]->blocks[block];
    int64_t at, less;
    IrValue index;
    if (only_moved(b, &s->v->funcs[fi].ssa, block, k) || !rc_frame_indexed(s, fi, block, k, &at, &less, &index)) return;
    const IrOp *other = &b->ops[index];
    const IrOp *by = other->b != IR_NONE ? &b->ops[other->b] : NULL;
    uint32_t step = 1;
    if (by && ir_is_plain_const(by) && other->op == IR_SHL && by->imm < 16) step = UINT32_C(1) << by->imm;
    if (by && ir_is_plain_const(by) && other->op == IR_MUL && by->imm && by->imm < 65536) step = (uint32_t)by->imm;
    indexed(out, at, step, !not_below(b, index, 0));
    escape(out, at), lend(scan, at);
}

static int scan_frame(RcFrames *fr, size_t fi, Scan *scan) {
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
    size_t given_cap = 0;
    if (!bits || !(scan->handed = malloc((f->nblocks ? f->nblocks : 1) * sizeof *scan->handed))) return free(bits), -1;
    rc_stack_wants(s, fi, bits);
    // An address of the frame that the function goes on using without the analysis following it:
    // a register that held one, written anew by something not known to keep it (a callee, a
    // helper), and read after. What is reached through it may be anywhere in the frame, so the
    // frame is not known whole.
    {
        RcValue nops = ssa->base[f->nblocks];
        uint8_t *ever = calloc(nslots + ssa->ndefs + 1, 1), *lost = ever ? ever + nslots : NULL;
        if (!ever) return free(bits), -1;
        for (size_t i = 0; i < f->nblocks; ++i)
            for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
                const IrOp *op = &f->blocks[i]->ops[k];
                const RcSlot *slot = op->op == IR_PUT && op->a != IR_NONE ? rc_slots_of(&fv->slots, op) : NULL;
                if (slot && slot->bytes == 8 && !slot->v128 && slot->offset != sp && rc_sp_frame(s, st->of[ssa->base[i] + op->a]))
                    ever[slot - fv->slots.slots] = 1;
            }
        // (Not by a callee that never returns: nothing is read after it. Nor read by code no path reaches.)
        uint8_t *never = calloc(f->nblocks ? f->nblocks : 1, 1);
        if (!never) return free(ever), free(bits), -1;
        RcLeave leave;
        for (size_t i = 0, site = 0; i < f->nblocks; ++i)
            never[i] = rc_stack_leave(s, fi, i, &site, &leave) && leave.call && rc_stack_never_returns(s, leave.callee);
        for (size_t d = 0; d < ssa->ndefs; ++d)
            // (Nor where the register is kept over it: it holds what it held, an address or not.)
            lost[d] = ssa->defs[d].kind == RC_DEF_AFTER && ever[ssa->defs[d].slot] && st->of[nops + d].kind == RC_SP_NOT &&
                      !rc_stack_carried(s, fi, &ssa->defs[d]) &&
                      !(ssa->defs[d].after == RC_AFTER_CALL && never[ssa->defs[d].block]) &&
                      // A result is an address of the frame only when the callee was handed one,
                      // or found one that was stored: of an object others can reach already.
                      !(ssa->defs[d].after != RC_AFTER_HELPER && rc_stack_bit(s->results, fv->slots.slots[ssa->defs[d].slot].offset));
        free(never);
        for (int more = 1; more;) { // and whichever of several writers may be one
            more = 0;
            for (size_t d = 0; d < ssa->ndefs; ++d) {
                const RcDef *def = &ssa->defs[d];
                for (uint32_t a = 0; def->kind == RC_DEF_PHI && !lost[d] && a < def->nargs; ++a) {
                    RcValue w = ssa->phi_args[def->args + a];
                    if (w != RC_NO_VALUE && w >= nops && lost[w - nops]) lost[d] = 1, more = 1;
                }
            }
        }
        for (size_t i = 0; i < f->nblocks; ++i)
            for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
                RcValue v = ssa->base[i] + k, w = f->blocks[i]->ops[k].op == IR_GET ? ssa->reach[v] : RC_NO_VALUE;
                // (Read for its high bits: what is only wanted for its low half is no address.)
                if (w != RC_NO_VALUE && w >= nops && lost[w - nops] && ssa->live[v] && bits[v] >> 32 && rc_stack_reached(s, fi, i))
                    out->whole = 0, out->lost = 1;
            }
        free(ever);
    }
    // An address of the frame on one path and something else on another (a list's tail: a local head
    // first, then each node): what follows goes through the one or the other, not by a known place.
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        RcValue v = ssa->base[f->nblocks] + (RcValue)d;
        if (def->kind != RC_DEF_PHI || st->of[v].kind != RC_SP_NOT || !(bits[v] >> 32) || fv->slots.slots[def->slot].offset == sp) continue;
        for (uint32_t k = 0; k < def->nargs; ++k) {
            RcValue w = ssa->phi_args[def->args + k];
            if (w != RC_NO_VALUE && rc_sp_frame(s, st->of[w])) escape(out, st->of[w].plus), lend(scan, st->of[w].plus);
        }
    }
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        if (st->in[i].kind == RC_SP_NOT || st->end[i].kind == RC_SP_NOT) out->whole = 0;
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            RcValue v = ssa->base[i] + k;
            const IrValue operands[3] = {op->a, op->b, op->c};
            if (op->op == IR_ADD || op->op == IR_SUB) {
                if (rc_bits_wants(&fv->slots, b, op, 0, bits[v])) indexes(out, scan, s, fi, i, k);
            }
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
                if (op->op == IR_ADD && op->b != IR_NONE && op->ty == IR_I64 && !ir_is_plain_const(&b->ops[n == 0 ? op->b : op->a])) continue; // indexes()
                if (n == 0 && (op->op == IR_LOAD_STATE || op->op == IR_STORE_STATE)) spanned(out, x.plus, ir_state_span_bytes(op->imm));
                escape(out, x.plus), lend(scan, x.plus);
            }
        }
        RcLeave leave;
        if (!rc_stack_leave(s, fi, i, &site, &leave)) continue;
        for (size_t q = 0; q < nslots; ++q) {
            RcValue w = st->pre[i * nslots + q];
            if (w == RC_NO_VALUE || !rc_sp_frame(s, st->of[w]) || !rc_stack_may_hand(s, &leave, &fv->slots.slots[q])) continue;
            escape(out, st->of[w].plus), lend(scan, st->of[w].plus);
            if (scan->ngiven == given_cap) {
                size_t cap = given_cap ? 2 * given_cap : 8;
                int64_t *p = realloc(scan->given, cap * sizeof *p);
                if (!p) return free(bits), -1;
                scan->given = p, given_cap = cap;
            }
            scan->given[scan->ngiven++] = st->of[w].plus;
        }
        int call = leave.call;
        uint32_t callee = leave.callee;
        if (st->end[i].kind != RC_SP_PLUS) continue;
        if (call || callee != RC_NO_FUNC) scan->handed[scan->nhanded++] = (Handed){st->end[i].plus, callee, (uint8_t)call};
        // Arguments on the stack: above the return address the call pushed.
        if (!call) continue;
        RcCell *pushed = cell(&cells, st->end[i].plus, 8); // the return address: the callee's to load
        if (!pushed) return free(bits), -1;
        pushed->passed = 1;
        for (unsigned n = 0; callee != RC_NO_FUNC && n < 64; ++n) {
            if (!(s->funcs[callee].stack_takes >> n & 1)) continue;
            RcCell *c = cell(&cells, st->end[i].plus + 8 + 8 * (int64_t)n, 8);
            if (!c) return free(bits), -1;
            c->passed = 1;
        }
    }
    free(bits);
    return cells.failed ? -1 : 0;
}

static int frame(RcFrames *fr, size_t fi, const Scan *scans) {
    const RcStack *s = fr->s;
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    const RcFuncStack *st = &s->funcs[fi];
    const Scan *scan = &scans[fi];
    RcFrame *out = &fr->funcs[fi];
    if (st->slot == UINT32_MAX) return 0;
    join(out);
    for (size_t i = 0; i < out->ncells; ++i) {
        RcCell *c = &out->cells[i];
        c->reachable = out->escapes && c->at + (int64_t)c->bytes > out->lowest;
        if (c->at >= 8) c->kind = RC_CELL_ARGUMENT;
        else if (c->at == 0 && c->bytes == 8) c->kind = RC_CELL_RETURN;
        else if (c->at > -8 && c->at < 8) c->kind = RC_CELL_ARGUMENT, out->whole = 0; // across the return address
        // Not where a function with a variable number of arguments stores those after its named
        // ones (stack.h): whoever walks them reads that cell, and nothing restores the register from it.
        // And only of a register functions keep, where that is known: an argument still in its
        // register as the function returns may have been stored as a field of something.
        else if (c->saved < UINT32_MAX - 1 && bit(st->keeps, c->saved) && (s->guess.kind != RC_SP_PLUS || bit(s->guess_keeps, c->saved)) && !(st->rest && bit(st->rest, c->saved))) c->kind = RC_CELL_SAVED;
        else c->kind = RC_CELL_LOCAL;
        if (c->kind != RC_CELL_SAVED) c->saved = UINT32_MAX;
    }
    // Arguments on the stack nobody says who reads: the run of cells from the bottom at a call of
    // somebody unknown, and from where the address leads that a callee lets out of its hands (one
    // that takes a variable number of arguments does). It ends where a register is saved for the
    // callers: what that held at entry is no argument of anybody's, and the arguments lie below it.
    for (size_t k = 0; k < scan->nhanded; ++k) {
        const Handed *h = &scan->handed[k];
        if (!h->call || (h->callee != RC_NO_FUNC && !scans[h->callee].lent)) continue;
        int64_t at = h->bottom + (h->callee == RC_NO_FUNC ? 8 : scans[h->callee].lent);
        for (size_t i = 0; i < out->ncells; ++i) {
            RcCell *c = &out->cells[i];
            if (c->at != at || c->at >= 0 || c->kind == RC_CELL_SAVED) continue;
            c->maybe_passed = 1;
            if (h->callee != RC_NO_FUNC && rc_stack_words(s, h->callee)) {
                c->word = 1;
                if (at == h->bottom + scans[h->callee].lent) left(out, at);
            }
            at += c->bytes;
        }
    }
    // Which saved registers may be variables. First those whose every access is the whole cell,
    // with every load proven; then, of at most 64 of them, those never loaded twice in a row.
    size_t ncand = 0;
    uint8_t *cand = calloc(out->ncells ? out->ncells : 1, 1); // 1 + the cell's bit
    uint64_t *state = calloc(3 * (f->nblocks ? f->nblocks : 1), sizeof *state);
    if (!cand || !state) return free(cand), free(state), -1;
    for (size_t k = 0; k < out->ncells; ++k) {
        RcCell *c = &out->cells[k];
        // A saved register that an address which left below it reaches is followed too: `kept`.
        int saved = c->kind == RC_CELL_SAVED && c->bytes == 8 && out->whole && !c->passed; // also one a callee nobody knows may be passed: `kept`
        int local = c->kind == RC_CELL_LOCAL && (c->bytes == 1 || c->bytes == 2 || c->bytes == 4 || c->bytes == 8) && rc_cell_private(out, c);
        int argument = c->kind == RC_CELL_LOCAL && c->bytes == 8 && out->whole && !c->reachable && c->passed && !c->maybe_passed; // `argument`
        if ((saved || local || argument) && !c->mixed && ncand < 64) cand[k] = (uint8_t)(1 + ncand++);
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
    for (size_t k = 0; k < out->ncells; ++k) {
        RcCell *c = &out->cells[k];
        // A cell whose address is in a register handed to a callee or to the callers is an object
        // they were given, whatever was stored there: not where a register is saved (an argument
        // stored for a callee that is given its address is the register as entered too).
        int pointed = 0;
        for (size_t q = 0; q < scan->ngiven; ++q) pointed |= scan->given[q] >= c->at && scan->given[q] < c->at + (int64_t)c->bytes;
        c->kept = cand[k] && !(bad >> (cand[k] - 1) & 1) && c->kind == RC_CELL_SAVED && !pointed;
        c->variable = cand[k] && !(bad >> (cand[k] - 1) & 1) && rc_cell_private(out, c);
        c->argument = cand[k] && !(bad >> (cand[k] - 1) & 1) && c->kind == RC_CELL_LOCAL && !c->variable && !c->link;
    }
    free(cand);
    free(state);
    // Which cells are only where calls leave their return address.
    uint32_t *links = calloc(out->ncells ? out->ncells : 1, sizeof *links);
    if (!links) return -1;
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        if (b->term.hint != IR_HINT_CALL || st->end[i].kind != RC_SP_PLUS || !rc_sp_frame(s, st->end[i])) continue;
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            if (op->op != IR_STORE || op->sty != IR_I64 || op->b == IR_NONE || b->ops[op->b].op != IR_CONST) continue;
            RcSp x = st->of[ssa->base[i] + op->a];
            if (!rc_sp_frame(s, x) || x.plus != st->end[i].plus) continue;
            for (size_t q = 0; q < out->ncells; ++q)
                if (out->cells[q].at == x.plus && out->cells[q].bytes == 8) links[q]++;
        }
    }
    for (size_t q = 0; q < out->ncells; ++q) {
        RcCell *c = &out->cells[q];
        c->link = out->whole && c->at < 0 && !c->loads && c->stores && links[q] == c->stores && !c->mixed && !c->reachable;
        if (c->link) c->argument = 0;
        if (c->link) c->variable = 0; // it is what the call is, not a variable
    }
    free(links);
    return objects(out);
}

int rc_frames_build(RcFrames *fr, const RcStack *s) {
    memset(fr, 0, sizeof *fr);
    fr->s = s;
    size_t n = s->v->p->nfuncs;
    fr->funcs = calloc(n ? n : 1, sizeof *fr->funcs);
    Scan *scans = calloc(n ? n : 1, sizeof *scans);
    int failed = !fr->funcs || !scans;
    for (size_t i = 0; i < n && !failed; ++i) failed = scan_frame(fr, i, &scans[i]);
    // A function that leaves by a jump to one that lets the address out: its caller's words are that one's.
    for (int more = !failed; more;) {
        more = 0;
        for (size_t i = 0; i < n; ++i)
            for (size_t k = 0; k < scans[i].nhanded; ++k) {
                const Handed *h = &scans[i].handed[k];
                int64_t was = scans[i].lent;
                if (!h->call && h->callee != RC_NO_FUNC && scans[h->callee].lent) lend(&scans[i], h->bottom + scans[h->callee].lent);
                more |= scans[i].lent != was;
            }
    }
    for (size_t i = 0; i < n && !failed; ++i) failed = frame(fr, i, scans);
    for (size_t i = 0; scans && i < n; ++i) free(scans[i].given), free(scans[i].handed);
    free(scans);
    if (failed) rc_frames_destroy(fr);
    return failed ? -1 : 0;
}

void rc_frames_destroy(RcFrames *fr) {
    for (size_t i = 0; fr->funcs && fr->s && i < fr->s->v->p->nfuncs; ++i) free(fr->funcs[i].cells), free(fr->funcs[i].left), free(fr->funcs[i].objects), free(fr->funcs[i].indexed), free(fr->funcs[i].spans), free(fr->funcs[i].step), free(fr->funcs[i].below);
    free(fr->funcs);
    memset(fr, 0, sizeof *fr);
}

const RcObject *rc_frame_object(const RcFrames *fr, size_t fi, int64_t at) {
    const RcFrame *f = &fr->funcs[fi];
    for (size_t i = 0; i < f->nobjects; ++i)
        if (f->objects[i].at <= at && at < f->objects[i].at + (int64_t)f->objects[i].bytes) return &f->objects[i];
    return NULL;
}

const RcCell *rc_frame_cell(const RcFrames *fr, size_t fi, int64_t at) {
    const RcFrame *f = &fr->funcs[fi];
    for (size_t i = 0; i < f->ncells; ++i)
        if (f->cells[i].at == at) return &f->cells[i];
    return NULL;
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
        if (f->lost) fputs("; a register that held an address of it is read after something not known to keep it", out);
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
                    c->maybe_passed ? "; may be passed to a callee" : "", c->link ? "; a call's return address" : c->variable ? "; private, a variable" : c->kept ? "; kept" : c->argument ? "; a callee's argument, a variable" : rc_cell_private(f, c) ? "; private" : "");
        }
        for (size_t k = 0; k < f->nobjects; ++k)
        {
            const RcObject *o = &f->objects[k];
            fprintf(out, "  object %+" PRId64 " %" PRIu32 " bytes%s", o->at, o->bytes, o->scalar ? "; a scalar" : o->record ? "; a record" : "");
            if (o->element) fprintf(out, "; an array of elements of %" PRIu32 " byte%s", o->element, o->element > 1 ? "s" : "");
            fprintf(out, "%s\n", o->leaves ? "; its address leaves" : "");
        }
    }
}

#include "stack.h"

#include "arch/ir/ir_ops.h"
#include "bits.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define CELLS 48 // of a frame that are followed; a function that stores to more has the rest unknown

void rc_stack_destroy(RcStack *s) {
    for (size_t i = 0; s->funcs && i < s->v->p->nfuncs; ++i) {
        free(s->funcs[i].of);
        free(s->funcs[i].in);
        free(s->funcs[i].end);
        free(s->funcs[i].pre);
        free(s->funcs[i].keeps);
        free(s->funcs[i].takes);
        free(s->funcs[i].gives);
        free(s->funcs[i].takes_high);
        free(s->funcs[i].takes_bits);
        free(s->funcs[i].gives_bits);
        free(s->funcs[i].gives_high);
        free(s->funcs[i].through);
        free(s->funcs[i].maybe);
        free(s->funcs[i].seen);
        free(s->funcs[i].by_run);
        free(s->funcs[i].saved);
        free(s->funcs[i].rest);
        free(s->funcs[i].stored);
        free(s->funcs[i].placed);
        free(s->funcs[i].syscalls);
    }
    free(s->funcs);
    free(s->guess_keeps);
    free(s->order);
    free(s->ambient);
    free(s->results);
    free(s->every);
    free(s->syscall_wants);
    free(s->registers);
    memset(s, 0, sizeof *s);
}

static const RcSp not_sp = {RC_SP_NOT, 0, 0}, unseen = {RC_SP_UNSEEN, 0, 0};

static int same(RcSp a, RcSp b) { return a.kind == b.kind && a.base == b.base && a.plus == b.plus; }

// What is known when it is a and also b.
// A weak one gives way to anything known; two that differ are weak and say nothing.
static RcSp meet(RcSp a, RcSp b) {
    if (a.kind == RC_SP_UNSEEN) return b;
    if (b.kind == RC_SP_UNSEEN) return a;
    if (a.kind == RC_SP_WEAK && b.kind == RC_SP_WEAK) return same(a, b) ? a : (RcSp){RC_SP_WEAK, UINT32_MAX, 0};
    if (a.kind == RC_SP_WEAK) return b;
    if (b.kind == RC_SP_WEAK) return a;
    return same(a, b) ? a : not_sp;
}

static RcSp moved(RcSp a, uint64_t by) {
    if (a.kind == RC_SP_PLUS || (a.kind == RC_SP_WEAK && a.base != UINT32_MAX)) a.plus = (int64_t)((uint64_t)a.plus + by);
    return a;
}

// Past a call whose callee was never seen to return: no path, but what it would be if it did.
static RcSp past_unseen(const RcStack *s, RcSp was) {
    if (s->guess.kind != RC_SP_PLUS || (was.kind != RC_SP_PLUS && was.kind != RC_SP_WEAK) || was.base == UINT32_MAX) return unseen;
    was = moved(was, (uint64_t)s->guess.plus);
    was.kind = RC_SP_WEAK;
    return was;
}

static int set(RcSp *at, RcSp x) {
    if (same(*at, x)) return 0;
    *at = x;
    return 1;
}

static int bit(const uint64_t *bits, uint32_t offset) { return bits[offset / 8 / 64] >> (offset / 8 % 64) & 1; }

// The callee of the function's call `site`, or RC_NO_FUNC when its results are a guess.
static uint32_t callee_of(const RcStack *s, size_t fi, size_t site) {
    const RcProgram *p = s->v->p;
    if (p->funcs[fi]->calls[site].indirect) return RC_NO_FUNC;
    for (uint32_t e = p->calls_of[fi]; e < p->calls_of[fi + 1]; ++e)
        if (p->calls[e].site == site) return p->calls[e].callee;
    return RC_NO_FUNC;
}

// The functions a run saw the function's indirect call `site` call: the edges [*e, end).
static uint32_t seen_callees(const RcStack *s, size_t fi, size_t site, uint32_t *e) {
    const RcProgram *p = s->v->p;
    uint32_t end = p->calls_of[fi + 1];
    *e = end;
    if (!p->funcs[fi]->calls[site].indirect) return end;
    for (uint32_t k = p->calls_of[fi]; k < end; ++k)
        if (p->calls[k].site == site && p->calls[k].seen) {
            *e = k;
            while (k < end && p->calls[k].site == site && p->calls[k].seen) k++;
            return k;
        }
    return end;
}

int rc_stack_seen_takes(const RcStack *s, size_t fi, size_t block, uint32_t offset) {
    const RcFunc *f = s->v->p->funcs[fi];
    for (size_t site = 0; site < f->ncalls; ++site) {
        if (f->calls[site].block != block) continue;
        uint32_t e, end = seen_callees(s, fi, site, &e);
        for (; e < end; ++e)
            if (bit(s->funcs[s->v->p->calls[e].callee].takes, offset)) return 1;
    }
    for (uint32_t e = s->v->p->jumps_of[fi]; rc_stack_tail_by_address(s, fi, block) && e < s->v->p->jumps_of[fi + 1]; ++e)
        if (s->v->p->jumps[e].block == block && bit(s->funcs[s->v->p->jumps[e].callee].takes, offset)) return 1;
    return 0;
}

// The same as the function is being followed (`end`: the stack pointer where the block ends).
static int goes_back(const RcStack *s, size_t fi, size_t block, RcSp end) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcFuncStack *st = &s->funcs[fi];
    const IrTerm *t = &f->blocks[block]->term;
    if (t->kind != IR_TERM_JUMP_IND || t->hint != IR_HINT_NONE || end.kind != RC_SP_NOT || st->slot == UINT32_MAX) return 0;
    for (uint32_t e = f->out[block]; e < f->out[block + 1]; ++e)
        if (f->edges[e].from == block) return 0; // a switch: its cases are the function's own
    RcValue w = st->pre[block * fv->slots.n + st->slot], first = fv->ssa.base[block];
    if (w == RC_NO_VALUE || w < first || w >= first + f->blocks[block]->nops) return 0;
    const IrOp *op = &f->blocks[block]->ops[w - first];
    if (op->op == IR_PUT) op = &f->blocks[block]->ops[op->a];
    return op->op == IR_LOAD && !rc_sp_frame(s, st->of[first + op->a]);
}
int rc_stack_goes_back(const RcStack *s, size_t fi, size_t block) { return goes_back(s, fi, block, s->funcs[fi].end[block]); }

int rc_stack_tail_by_address(const RcStack *s, size_t fi, size_t block) {
    const RcFunc *f = s->v->p->funcs[fi];
    const IrTerm *t = &f->blocks[block]->term;
    if (t->kind != IR_TERM_JUMP_IND || t->hint != IR_HINT_NONE || !rc_sp_frame(s, s->funcs[fi].end[block]) || s->funcs[fi].end[block].plus) return 0;
    for (uint32_t e = f->out[block]; e < f->out[block + 1]; ++e)
        if (f->edges[e].from == block) return 0; // a switch: its cases are the function's own
    return 1;
}

// Whether what the callee does is a guess: it is unknown, or its own result is.
static int guess_of(const RcStack *s, uint32_t callee) { return callee == RC_NO_FUNC || s->funcs[callee].returns.kind == RC_SP_NOT; }
static RcSp returns_of(const RcStack *s, uint32_t callee) { return guess_of(s, callee) ? s->guess : s->funcs[callee].returns; }
static const uint64_t *keeps_of(const RcStack *s, uint32_t callee) {
    return guess_of(s, callee) ? s->guess_keeps : s->funcs[callee].keeps;
}

typedef struct Frame {
    int64_t at[CELLS]; // the cells: 8 bytes at the entry's stack pointer plus this
    uint32_t n;
    RcSp *in, *out;     // [block * CELLS + cell]
    RcSp *left;         // [edge * CELLS + cell]: what an edge out of a block's middle leaves with
} Frame;

static void frame_store(Frame *fr, RcSp *now, int64_t at, unsigned bytes, RcSp value) {
    for (uint32_t c = 0; c < fr->n; ++c)
        if (fr->at[c] < at + (int64_t)bytes && at < fr->at[c] + 8) now[c] = not_sp;
    if (bytes != 8) return;
    uint32_t c = 0;
    while (c < fr->n && fr->at[c] != at) ++c;
    if (c == CELLS) return;
    if (c == fr->n) fr->at[fr->n++] = at;
    now[c] = value;
}

// Whether the slot of the definition d, made after something that may write any register, holds
// after it what it held before: a helper that says it writes no state and a store from the state
// write nothing, a load into the state its span; a jump writes no register (where its indirect jump
// was seen to go, they are as they were); a call, what the callee does not keep; a system call,
// where the guest says which its registers are (IrGuest), all but its result.
static int carried(const RcStack *s, size_t fi, const RcDef *d) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSlot *slot = &s->v->funcs[fi].slots.slots[d->slot];
    if (d->kind != RC_DEF_AFTER) return 0;
    if (d->after == RC_AFTER_JUMP) return 1;
    if (d->after == RC_AFTER_SYSCALL) {
        uint32_t result = f->guest->syscall_result_offset;
        return f->guest->syscall_argument_count && (slot->offset + slot->bytes <= result || slot->offset >= result + 8u);
    }
    if (d->after == RC_AFTER_HELPER) {
        const IrOp *op = &f->blocks[d->block]->ops[d->op];
        const IrHelper *helper = op->op == IR_CALL || op->op == IR_CALL_IF ? (const IrHelper *)(uintptr_t)op->imm : NULL;
        if (helper && !(helper->effects & IR_HELPER_WRITES_STATE)) return 1;
        return !rc_slot_written_by(slot, f->blocks[d->block], op);
    }
    if (d->after == RC_AFTER_CALL)
        for (size_t site = 0; site < f->ncalls; ++site)
            if (f->calls[site].block == d->block) return bit(keeps_of(s, callee_of(s, fi, site)), slot->offset);
    return 0;
}

// Whether the block ends with a call that is handed the address of these bytes of the frame: in a
// register functions do not keep (a frame pointer is no argument), which has to be known first.
static int64_t handed_from(const RcStack *s, size_t fi, size_t block, int64_t from, int64_t to);
static int hands_cell(const RcStack *s, size_t fi, size_t block, int64_t at, int64_t bytes) {
    return handed_from(s, fi, block, at, at + bytes) < at + bytes;
}
// The lowest address of the frame in [from, to) that the call is handed so; `to`: none.
static int64_t handed_from(const RcStack *s, size_t fi, size_t block, int64_t from, int64_t to) {
    const RcSlots *slots = &s->v->funcs[fi].slots;
    const RcFuncStack *st = &s->funcs[fi];
    if (s->guess.kind != RC_SP_PLUS || s->v->p->funcs[fi]->blocks[block]->term.hint != IR_HINT_CALL) return to;
    for (size_t q = 0; q < slots->n; ++q) {
        uint32_t o = slots->slots[q].offset;
        RcValue w = st->pre[block * slots->n + q];
        if (w == RC_NO_VALUE || slots->slots[q].v128 || o == s->v->p->guest->stack_offsets[0] || bit(s->guess_keeps, o)) continue;
        RcSp x = st->of[w];
        if (x.kind == RC_SP_PLUS && x.base == s->v->p->guest->stack_offsets[0] && x.plus >= from && x.plus < to) to = x.plus;
    }
    return to;
}

// One function, from what is known of the others. 1 when what is known of it changed.
// Whether a path of the function reaches the block: not what only follows a call of a function
// that never returns (the bytes after such a call are often the next function's).
static int reached(const RcFuncStack *st, size_t block) { return st->in[block].kind != RC_SP_UNSEEN && st->in[block].kind != RC_SP_WEAK; }

static int function(RcStack *s, size_t fi) {
    const RcProgram *p = s->v->p;
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFunc *f = ssa->f;
    RcFuncStack *st = &s->funcs[fi];
    uint32_t nops = ssa->base[f->nblocks], nslots = (uint32_t)fv->slots.n, entry = rc_func_block_index(f, f->entry);
    size_t nvalues = nops + ssa->ndefs;
    if (st->slot == UINT32_MAX) {
        int changed = set(&st->returns, not_sp);
        for (size_t w = 0; w < s->words; ++w) changed |= st->keeps[w] != 0, st->keeps[w] = 0;
        return changed;
    }
    Frame fr = {.n = 0};
    fr.in = calloc(f->nblocks * CELLS, sizeof *fr.in);
    fr.out = calloc(f->nblocks * CELLS, sizeof *fr.out);
    fr.left = malloc((f->nedges * CELLS + 1) * sizeof *fr.left);
    if (!fr.in || !fr.out || !fr.left) return free(fr.in), free(fr.out), free(fr.left), 0;
    for (size_t i = 0; i < f->nedges * CELLS; ++i) fr.left[i] = unseen;
    memset(st->of, 0, (nvalues ? nvalues : 1) * sizeof *st->of);
    memset(st->end, 0, f->nblocks * sizeof *st->end);
    uint32_t sp_offset = fv->slots.slots[st->slot].offset;
    for (int changed = 1; changed;) {
        changed = 0;
        // Definitions that are no operation; a call's needs the block's end, of the round before.
        for (size_t i = 0; i < ssa->ndefs; ++i) {
            const RcDef *d = &ssa->defs[i];
            const RcSlot *slot = &fv->slots.slots[d->slot];
            RcSp x = not_sp;
            if (slot->bytes == 8 && !slot->v128) {
                RcValue before = d->kind == RC_DEF_AFTER ? st->pre[d->block * nslots + d->slot] : RC_NO_VALUE;
                RcSp was = before == RC_NO_VALUE ? not_sp : st->of[before];
                if (d->kind == RC_DEF_ENTRY) x = (RcSp){RC_SP_PLUS, slot->offset, 0};
                if (d->kind == RC_DEF_PHI) {
                    // What comes from a block no path reaches (after a call that never returns)
                    // says nothing of a register; of the stack pointer it is weak and gives way.
                    uint32_t npreds = f->in[d->block + 1] - f->in[d->block];
                    x = unseen;
                    for (uint32_t a = 0; a < d->nargs; ++a) {
                        if (ssa->phi_args[d->args + a] == RC_NO_VALUE) continue;
                        if (a < npreds && d->slot != st->slot && !reached(st, f->edges[f->by_to[f->in[d->block] + a]].from)) continue;
                        x = meet(x, st->of[ssa->phi_args[d->args + a]]);
                    }
                }
                if (d->kind == RC_DEF_AFTER && (d->after != RC_AFTER_CALL || d->slot != st->slot) && carried(s, fi, d)) x = was;
                if (d->kind == RC_DEF_AFTER && d->after == RC_AFTER_CALL && d->slot == st->slot) {
                    for (size_t site = 0; site < f->ncalls; ++site) {
                        if (f->calls[site].block != d->block) continue;
                        RcSp by = returns_of(s, callee_of(s, fi, site));
                        x = by.kind == RC_SP_PLUS ? moved(was, (uint64_t)by.plus) : by.kind == RC_SP_UNSEEN ? past_unseen(s, was) : not_sp;
                    }
                }
            }
            changed |= set(&st->of[nops + i], x);
        }
        for (size_t i = 0; i < f->nblocks; ++i) {
            const IrBlock *b = f->blocks[i];
            RcSp *now = fr.out + i * CELLS;
            // The frame where the block starts: unknown where the function is entered, and what
            // the blocks before it leave.
            RcSp start[CELLS];
            for (uint32_t c = 0; c < CELLS; ++c) start[c] = i == entry ? not_sp : unseen;
            for (size_t e = 0; e < f->nedges; ++e) {
                const RcEdge *x = &f->edges[e];
                if (x->to != i || !reached(st, x->from)) continue; // nor do the frame's cells come from there
                for (uint32_t c = 0; c < CELLS; ++c) {
                    // Left in its middle: with what the cells held there, not at the block's end.
                    start[c] = meet(start[c], x->kind == RC_EDGE_EXIT_IF ? fr.left[e * CELLS + c] : fr.out[x->from * CELLS + c]);
                }
            }
            for (uint32_t c = 0; c < CELLS; ++c) changed |= set(&fr.in[i * CELLS + c], start[c]);
            memcpy(now, start, sizeof start);
            for (uint32_t k = 0; k < b->nops; ++k) {
                const IrOp *op = &b->ops[k];
                RcValue v = ssa->base[i] + k;
                RcSp x = not_sp;
                RcSp at = op->a != IR_NONE ? st->of[ssa->base[i] + op->a] : not_sp;
                for (size_t e = 0; op->op == IR_EXIT_IF && e < f->nedges; ++e)
                    if (f->edges[e].from == i && f->edges[e].kind == RC_EDGE_EXIT_IF && f->edges[e].op == k)
                        for (uint32_t c = 0; c < CELLS; ++c) changed |= set(&fr.left[e * CELLS + c], now[c]);
                int framed = at.kind == RC_SP_PLUS && at.base == sp_offset;
                if (op->op == IR_GET && ssa->reach[v] != RC_NO_VALUE && op->ty == IR_I64) x = st->of[ssa->reach[v]];
                if (op->op == IR_PUT && rc_slots_of(&fv->slots, op) && op->sty == IR_I64) x = at;
                if ((op->op == IR_ADD || op->op == IR_SUB) && op->ty == IR_I64 && op->a != IR_NONE && op->b != IR_NONE) {
                    const IrOp *a = &b->ops[op->a], *c = &b->ops[op->b];
                    if (c->op == IR_CONST) x = moved(at, op->op == IR_ADD ? c->imm : 0 - c->imm);
                    else if (a->op == IR_CONST && op->op == IR_ADD) x = moved(st->of[ssa->base[i] + op->b], a->imm);
                }
                // What is not computed yet is not seen, not unknown: an unknown would stay in a loop's
                // cells after the round that corrects it. A cell first met by a load is followed
                // from there on (every block already carries what it holds: nothing known where
                // the function is entered).
                if (op->op == IR_LOAD && at.kind == RC_SP_UNSEEN) x = unseen;
                if (op->op == IR_LOAD && framed && op->ty == IR_I64) {
                    uint32_t c = 0;
                    while (c < fr.n && fr.at[c] != at.plus) ++c;
                    if (c == fr.n && c < CELLS) {
                        int apart = 1;
                        for (uint32_t o = 0; o < fr.n; ++o) apart &= fr.at[o] + 8 <= at.plus || at.plus + 8 <= fr.at[o];
                        if (apart) fr.at[fr.n++] = at.plus;
                    }
                    if (c < fr.n) x = now[c];
                }
                if (op->op == IR_STORE && framed)
                    frame_store(&fr, now, at.plus, ir_type_bytes((IrType)op->sty),
                                op->b != IR_NONE ? st->of[ssa->base[i] + op->b] : not_sp);
                if ((op->op == IR_ATOMIC_RMW || op->op == IR_CMPXCHG) && framed)
                    frame_store(&fr, now, at.plus, 16, not_sp);
                changed |= set(&st->of[v], x);
            }
            // What a callee was handed the address of is what it made of it: those bytes, and of
            // what lies above them (they may be the first of a larger object) what holds an address of
            // the frame. A register saved there is none of the object's.
            int64_t from = handed_from(s, fi, i, INT64_MIN, 0);
            for (uint32_t c = 0; c < fr.n; ++c) {
                int address = (now[c].kind == RC_SP_PLUS || now[c].kind == RC_SP_WEAK) && now[c].base == sp_offset;
                if (now[c].kind != RC_SP_NOT && ((address && from < fr.at[c] + 8) || hands_cell(s, fi, i, fr.at[c], 8))) now[c] = not_sp;
            }
            RcValue in = ssa->in[i * nslots + st->slot], end = st->pre[i * nslots + st->slot];
            RcSp at_in = in == RC_NO_VALUE ? not_sp : st->of[in], at_end = end == RC_NO_VALUE ? not_sp : st->of[end];
            changed |= set(&st->in[i], at_in.kind == RC_SP_PLUS && at_in.base != sp_offset ? not_sp : at_in.kind == RC_SP_WEAK && at_in.base != sp_offset ? unseen : at_in);
            changed |= set(&st->end[i], at_end.kind == RC_SP_PLUS && at_end.base != sp_offset ? not_sp : at_end.kind == RC_SP_WEAK && at_end.base != sp_offset ? unseen : at_end);
        }
    }
    free(fr.in);
    free(fr.out);
    free(fr.left);
    // What it returns with: at its returns, and at its jumps to other functions with what those do.
    RcSp returns = unseen;
    uint64_t *keeps = malloc(s->words * sizeof *keeps);
    if (!keeps) return 0;
    memset(keeps, 0xff, s->words * sizeof *keeps);
    // A register the function has no slot of is kept when everything it calls keeps it; one it
    // reads or writes in parts is not followed.
    for (size_t t = 0; t < nslots; ++t) {
        const RcSlot *slot = &fv->slots.slots[t];
        for (uint32_t o = slot->offset / 8; o <= (slot->offset + slot->bytes - 1) / 8; ++o)
            if (!slot->local || slot->bytes != 8 || slot->v128) keeps[o / 64] &= ~(UINT64_C(1) << (o % 64));
    }
    for (size_t site = 0; site < f->ncalls; ++site) {
        const uint64_t *callee = keeps_of(s, callee_of(s, fi, site));
        // A callee that never returns changes nothing of what the function returns with.
        if (callee_of(s, fi, site) != RC_NO_FUNC && s->funcs[callee_of(s, fi, site)].returns.kind == RC_SP_UNSEEN) continue;
        for (size_t w = 0; w < s->words; ++w) {
            uint64_t followed = 0;
            for (size_t t = 0; t < nslots; ++t) {
                const RcSlot *slot = &fv->slots.slots[t];
                if (slot->local && slot->bytes == 8 && !slot->v128 && slot->offset / 8 / 64 == w)
                    followed |= UINT64_C(1) << (slot->offset / 8 % 64);
            }
            keeps[w] &= callee[w] | followed;
        }
    }
    st->guessed = 0;
    for (size_t site = 0; site < f->ncalls; ++site) st->guessed += (uint32_t)guess_of(s, callee_of(s, fi, site));
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrTerm *t = &f->blocks[i]->term;
        if (st->in[i].kind == RC_SP_UNSEEN || st->in[i].kind == RC_SP_WEAK) continue; // no path reaches the block
        int tail = t->kind == IR_TERM_JUMP && t->hint == IR_HINT_NONE && !rc_func_block(f, t->pc);
        int tail_ind = t->kind == IR_TERM_JUMP_IND && t->hint == IR_HINT_NONE;
        // An indirect jump seen to go to the function's own blocks is one of its switches, not a leave.
        for (size_t e = 0; tail_ind && e < f->nedges; ++e)
            if (f->edges[e].from == i && f->edges[e].kind == RC_EDGE_ADDRESS) tail_ind = 0;
        if (!tail && !tail_ind && !(t->kind == IR_TERM_JUMP_IND && t->hint == IR_HINT_RETURN)) continue;
        if (tail_ind && goes_back(s, fi, i, st->end[i])) continue; // it does not return there
        uint32_t callee = tail ? rc_program_func(p, t->pc) : RC_NO_FUNC;
        RcSp by = tail || tail_ind ? returns_of(s, callee) : (RcSp){RC_SP_PLUS, 0, 0};
        returns = meet(returns, by.kind == RC_SP_PLUS ? moved(st->end[i], (uint64_t)by.plus) : by.kind == RC_SP_UNSEEN ? unseen : not_sp);
        // Left by a jump to another function: the function keeps no more than that one does, of
        // the registers it never names too.
        for (size_t w = 0; (tail || tail_ind) && w < s->words; ++w) keeps[w] &= keeps_of(s, callee)[w];
        for (size_t slot_i = 0; slot_i < nslots; ++slot_i) {
            const RcSlot *slot = &fv->slots.slots[slot_i];
            if (!slot->local || slot->bytes != 8 || slot->v128) continue;
            RcValue w = st->pre[i * nslots + slot_i];
            RcSp x = w == RC_NO_VALUE ? not_sp : st->of[w];
            int kept = x.kind == RC_SP_UNSEEN || (x.kind == RC_SP_PLUS && x.base == slot->offset && x.plus == 0);
            if ((tail || tail_ind) && !bit(keeps_of(s, callee), slot->offset)) kept = 0;
            if (!kept) keeps[slot->offset / 8 / 64] &= ~(UINT64_C(1) << (slot->offset / 8 % 64));
        }
    }
    int changed = set(&st->returns, returns) | (memcmp(keeps, st->keeps, s->words * sizeof *keeps) != 0);
    memcpy(st->keeps, keeps, s->words * sizeof *keeps);
    free(keeps);
    return changed;
}

static void program(RcStack *s) {
    const RcProgram *p = s->v->p;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        s->funcs[i].returns = unseen;
        memset(s->funcs[i].keeps, 0xff, s->words * sizeof *s->funcs[i].keeps);
    }
    for (int changed = 1; changed;) {
        changed = 0;
        s->rounds++;
        for (size_t k = 0; k < p->nfuncs; ++k) changed |= function(s, p->order[k]); // callees first
    }
}

const uint64_t *rc_stack_call(const RcStack *s, uint64_t target, RcSp *returns, int *guess) {
    uint32_t callee = rc_program_func(s->v->p, target);
    *returns = returns_of(s, callee);
    *guess = guess_of(s, callee);
    return keeps_of(s, callee);
}

static int add(uint64_t *bits, uint32_t offset) {
    uint64_t m = UINT64_C(1) << (offset / 8 % 64);
    if (bits[offset / 8 / 64] & m) return 0;
    bits[offset / 8 / 64] |= m;
    return 1;
}
// Of the register at `offset`, these bits are used. 1 when that is more than was said.
static int use(uint64_t *bits, uint32_t offset, uint64_t used) {
    uint64_t was = bits[offset / 8];
    return (bits[offset / 8] |= used) != was;
}

// The function's slot of exactly the 8 bytes at `offset`, or NULL.
static const RcSlot *slot_at(const RcFuncValues *fv, uint32_t offset) {
    for (size_t t = 0; t < fv->slots.n; ++t)
        if (fv->slots.slots[t].offset == offset && fv->slots.slots[t].local && fv->slots.slots[t].bytes == 8 && !fv->slots.slots[t].v128)
            return &fv->slots.slots[t];
    return NULL;
}

// The function's slot of the vector register at `offset`, or NULL.
static const RcSlot *vector_slot_at(const RcFuncValues *fv, uint32_t offset) {
    for (size_t t = 0; t < fv->slots.n; ++t)
        if (fv->slots.slots[t].offset == offset && fv->slots.slots[t].local && fv->slots.slots[t].v128) return &fv->slots.slots[t];
    return NULL;
}

// Whether the value is what the register of slot t held when the function was entered.
static int entered(const RcFuncValues *fv, RcValue w, uint32_t t) {
    RcValue nops = fv->ssa.base[fv->ssa.f->nblocks];
    while (w != RC_NO_VALUE && w >= nops) {
        const RcDef *d = &fv->ssa.defs[w - nops];
        if (d->kind == RC_DEF_ENTRY) return d->slot == t;
        if (d->kind != RC_DEF_PHI || d->same == w) return 0;
        w = d->same;
    }
    return 0;
}

static int touches(const RcFuncValues *fv, uint32_t offset) {
    for (size_t t = 0; t < fv->slots.n; ++t)
        if (fv->slots.slots[t].offset < offset + 8 && offset < fv->slots.slots[t].offset + fv->slots.slots[t].bytes) return 1;
    return 0;
}

// Whether the 8 bytes at `offset`, which the function has no slot of, are at the end of `block` what
// they were at entry on every path: no call on the way of a callee that does not keep them.
static int untouched_to(const RcStack *s, size_t fi, size_t block, uint32_t offset) {
    const RcFunc *f = s->v->p->funcs[fi];
    // Blocks from which `block` is reached, backwards; a call's callee is met on its AFTER_CALL edge.
    uint8_t *seen = calloc(f->nblocks ? f->nblocks : 1, 1);
    uint32_t *work = malloc((f->nblocks ? f->nblocks : 1) * sizeof *work);
    size_t n = 0;
    int clean = seen && work;
    if (clean) seen[block] = 1, work[n++] = (uint32_t)block;
    while (clean && n) {
        uint32_t at = work[--n];
        for (size_t e = 0; clean && e < f->nedges; ++e) {
            const RcEdge *x = &f->edges[e];
            if (x->to != at) continue;
            if (x->kind == RC_EDGE_AFTER_SYSCALL) clean = 0;
            for (size_t site = 0; x->kind == RC_EDGE_AFTER_CALL && site < f->ncalls; ++site)
                if (f->calls[site].block == x->from && !bit(keeps_of(s, callee_of(s, fi, site)), offset)) clean = 0;
            if (!seen[x->from]) seen[x->from] = 1, work[n++] = x->from;
        }
    }
    free(seen);
    free(work);
    return clean;
}

// The callee takes what `takes` says: what of it the function, at the end of block `block`, hands
// on from its own entry. 1 when its takes grew.
static int hands_on(RcStack *s, size_t fi, size_t block, const uint64_t *takes, const uint64_t *used, uint64_t *into) {
    const RcFuncValues *fv = &s->v->funcs[fi];
    RcFuncStack *st = &s->funcs[fi];
    uint32_t nslots = (uint32_t)fv->slots.n, sp = s->v->p->guest->stack_offsets[0];
    int changed = 0;
    for (uint32_t o = 0; o < s->words * 64 * 8; o += 8) {
        // What the program's functions keep for their callers is not how one is handed anything
        // (it reaches a function that saves it somewhere else than its frame all the same).
        if (!bit(takes, o) || o == sp || bit(s->guess_keeps, o) || bit(s->ambient, o)) continue;
        const RcSlot *slot = slot_at(fv, o);
        if (!slot) { // not followed here: the function's own entry value when nothing wrote it on the way
            if (!touches(fv, o) && untouched_to(s, fi, block, o)) changed |= add(into, o) | (into == st->takes && use(st->takes_bits, o, used ? used[o / 8] : ~UINT64_C(0)));
            continue;
        }
        RcValue w = st->pre[block * nslots + (size_t)(slot - fv->slots.slots)];
        RcSp x = w == RC_NO_VALUE ? not_sp : st->of[w];
        if (x.kind != RC_SP_PLUS || x.base == sp) continue;
        changed |= add(into, x.base) | (into == st->takes && use(st->takes_bits, x.base, used && !x.plus ? used[o / 8] : ~UINT64_C(0)));
    }
    return changed;
}

int rc_stack_leave(const RcStack *s, size_t fi, size_t block, size_t *site, RcLeave *leave) {
    const RcProgram *p = s->v->p;
    const RcFunc *f = p->funcs[fi];
    const IrTerm *t = &f->blocks[block]->term;
    *leave = (RcLeave){.callee = RC_NO_FUNC};
    if (*site < f->ncalls && f->calls[*site].block == block) {
        leave->call = 1;
        leave->callee = callee_of(s, fi, (*site)++);
        leave->unknown = leave->callee == RC_NO_FUNC;
    } else if (t->kind == IR_TERM_JUMP_IND && t->hint == IR_HINT_RETURN) {
        leave->wants = s->funcs[fi].gives, leave->high = s->funcs[fi].gives_high, leave->callers = 1;
    } else if (t->kind == IR_TERM_JUMP && !rc_func_block(f, t->pc)) {
        leave->callee = rc_program_func(p, t->pc);
        leave->unknown = leave->callee == RC_NO_FUNC;
    } else if (t->kind == IR_TERM_SYSCALL && s->syscall_wants && s->funcs[fi].syscalls && s->funcs[fi].syscalls[block]) {
        leave->syscall = 1, leave->arguments = (uint8_t)(s->funcs[fi].syscalls[block] - 1);
        leave->wants = s->syscall_wants + (size_t)leave->arguments * s->words;
        return 1;
    } else if (t->kind == IR_TERM_JUMP_IND || t->kind == IR_TERM_SYSCALL ||
               (t->kind == IR_TERM_BRANCH && (!rc_func_block(f, t->pc) || !rc_func_block(f, t->pc_false)))) {
        leave->unknown = 1;
    } else {
        return 0;
    }
    if (leave->callee != RC_NO_FUNC) leave->wants = s->funcs[leave->callee].takes, leave->high = s->funcs[leave->callee].takes_high;
    return 1;
}

int rc_stack_hands(const RcStack *s, const RcLeave *leave, const RcSlot *slot) {
    uint32_t sp = s->v->p->guest->stack_offsets[0];
    if (!slot->local || slot->flag || slot->offset == sp || bit(s->ambient, slot->offset)) return 0;
    if (!leave->callers && bit(s->guess_keeps, slot->offset)) return 0;
    return leave->unknown || bit(leave->wants, slot->offset) ||
           (leave->callee != RC_NO_FUNC && bit(s->funcs[leave->callee].through, slot->offset));
}

int rc_stack_may_hand(const RcStack *s, const RcLeave *leave, const RcSlot *slot) {
    if (rc_stack_hands(s, leave, slot)) return 1;
    if (!slot->local || slot->flag || slot->bytes != 8 || slot->v128 || leave->callee == RC_NO_FUNC) return 0;
    const RcFuncStack *callee = &s->funcs[leave->callee];
    return slot->offset != s->v->p->guest->stack_offsets[0] && bit(callee->maybe, slot->offset) && !bit(callee->keeps, slot->offset) &&
           !bit(s->guess_keeps, slot->offset);
}

// As rc_stack_hands, of what the callee or the callers are said to use only: not what a callee
// hands on to somebody unknown.
static int hands_known(const RcStack *s, const RcLeave *leave, const RcSlot *slot) {
    uint32_t sp = s->v->p->guest->stack_offsets[0];
    if (!slot->local || slot->flag || slot->offset == sp || bit(s->ambient, slot->offset)) return 0;
    return (leave->wants && bit(leave->wants, slot->offset)) ||
           (leave->callee != RC_NO_FUNC && bit(s->funcs[leave->callee].maybe, slot->offset));
}

// Whether the slot holds, at that call, what may be one of the arguments after the callee's named
// ones: one that was put there is wanted (which of them the callee goes on to read, the call says).
static int hands_rest(const RcStack *s, const RcLeave *leave, const RcSlot *slot) {
    const RcFuncStack *callee = leave->callee != RC_NO_FUNC ? &s->funcs[leave->callee] : NULL;
    return callee && callee->above && slot->bytes == 8 && !slot->v128 && bit(callee->saved, slot->offset);
}

static void want_said(void *ctx, RcValue op, uint32_t slot, RcValue writer, uint64_t needed) {
    (void)op, (void)slot;
    ((uint64_t *)ctx)[writer] |= needed;
}
// What of the slot is handed over where the block ends, to somebody known to use it.
static uint64_t handed(const RcStack *s, size_t fi, const RcLeave *leave, const RcSlot *slot) {
    if (slot->bytes == 8 && !slot->v128 && leave->callers) return s->funcs[fi].gives_bits[slot->offset / 8];
    if (slot->bytes == 8 && !slot->v128 && leave->callee != RC_NO_FUNC && bit(leave->wants, slot->offset)) return s->funcs[leave->callee].takes_bits[slot->offset / 8];
    return !slot->v128 || !leave->high || bit(leave->high, slot->offset) ? ~UINT64_C(0) : UINT64_C(0xff);
}
// A register stored in the function's frame, whole or its low bits, and a load from there. Who else
// reads the frame is not known here, and is taken for somebody unknown: what the function put in the
// register is wanted. What a call or its caller left in the rest of it (`sete cl`, and ecx kept
// where the compiler had no register left) is wanted where the function loads it and wants it.
typedef struct Spill {
    RcValue op, value; // the store, and what it stores
    int64_t at;
    uint32_t bytes, block;
    uint32_t *read_by, nread_by; // the loads a path goes to from the store with nothing stored there on the way
    uint64_t handed; // of a load: what of it is handed on as it is
    uint8_t asked;
} Spill;
typedef struct Spills {
    Spill *stores, *loads; // of a load: `op`, `at`, `bytes`
    size_t nstores, nloads;
    uint8_t *aside; // rc_bits_run's
} Spills;
static void spills_free(Spills *x) {
    for (size_t n = 0; n < x->nstores; ++n) free(x->stores[n].read_by);
    free(x->stores), free(x->loads), free(x->aside), *x = (Spills){0};
}
static uint64_t spill_mask(const Spill *y) { return y->bytes == 8 ? ~UINT64_C(0) : (UINT64_C(1) << 8 * y->bytes) - 1; }
static size_t spill_load(const Spills *x, RcValue op) { // which of the loads it is, or nloads
    size_t lo = 0, hi = x->nloads; // by value, as they were met
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (x->loads[mid].op < op) lo = mid + 1;
        else hi = mid;
    }
    return lo < x->nloads && x->loads[lo].op == op ? lo : x->nloads;
}

// What is handed to somebody nobody knows: of a value, what the function made, on each path the
// value comes by, back through copies, through the PHIs, and through writes of a part of a register
// (`sete cl`: rcx & ~0xff | the byte) to what it put there before them. Wanted is what it made; not
// what a call, or whoever called the function, left in the part not written (`left`), nor what a
// call left in the very register that is handed over, which nobody put there.
typedef struct Step {
    RcValue v;
    uint32_t reg; // the register the value is read from
    uint64_t mask;
    uint8_t part, moved; // behind a write of a part; not in the register that is handed over
} Step;
typedef struct Made {
    const RcStack *s;
    size_t fi;
    const RcFunc *f;
    const RcSsa *ssa;
    Spills *kept;
    uint64_t *bits;
    uint64_t *seen; // of each value, by part and moved: the bits asked for
    uint8_t *left;  // of each value: 1 when it was come by, 2 as well when some of it is what was left there
    Step *work;
    RcValue *met; // the values come by that are no end: each is made of the ones behind it
    size_t n, cap, nmet, met_cap;
    int failed;
} Made;
static void made_free(Made *m) { free(m->seen), free(m->left), free(m->work), free(m->met), m->seen = NULL, m->left = NULL, m->work = NULL, m->met = NULL; }
static void step(Made *m, Step x) {
    if (x.v == RC_NO_VALUE || !x.mask) return;
    uint64_t *seen = &m->seen[4 * (size_t)x.v + 2 * x.part + x.moved];
    if (!(x.mask & ~*seen)) return;
    *seen |= x.mask;
    if (m->n == m->cap) {
        Step *q = realloc(m->work, (m->cap ? 2 * m->cap : 64) * sizeof *q);
        if (!q) {
            m->failed = 1;
            return;
        }
        m->work = q, m->cap = m->cap ? 2 * m->cap : 64;
    }
    m->work[m->n++] = x;
}
static int is_int(IrType ty) { return ty >= IR_I8 && ty <= IR_I64; }
static uint32_t block_of(const RcFunc *f, const RcSsa *ssa, RcValue v) {
    size_t lo = 0, hi = f->nblocks;
    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;
        if (ssa->base[mid] <= v) lo = mid;
        else hi = mid;
    }
    return (uint32_t)lo;
}
// Of an OR that puts something in a part of what was there: the operand that is what was there and
// the bits kept of it (*kept), or IR_NONE.
static IrValue part_written(const IrBlock *b, const IrOp *op, uint64_t *kept, IrValue *put) {
    for (int n = 0; op->op == IR_OR && n < 2; ++n) {
        const IrOp *was = &b->ops[n ? op->b : op->a];
        if (was->op != IR_AND || !ir_is_plain_const(&b->ops[was->b])) continue;
        return *kept = b->ops[was->b].imm, *put = n ? op->a : op->b, was->a;
    }
    return IR_NONE;
}
// The values the value v is made of as it is walked back (at most `max` of them into `of`, unless
// it is a PHI), or 0: it is an end.
static int made_of(const Made *m, RcValue v, RcValue of[2]) {
    const RcFunc *f = m->f;
    const RcSsa *ssa = m->ssa;
    uint32_t nops = ssa->base[f->nblocks];
    if (v >= nops) {
        const RcDef *d = &ssa->defs[v - nops];
        if (carried(m->s, m->fi, d)) return of[0] = ssa->before[v - nops], of[0] != RC_NO_VALUE; // left as it was
        if (d->kind != RC_DEF_AFTER || d->after != RC_AFTER_HELPER ||
            !rc_slot_made_by(&ssa->slots->slots[d->slot], f->blocks[d->block], &f->blocks[d->block]->ops[d->op])) return 0;
        return of[0] = ssa->before[v - nops], 1;
    }
    uint32_t i = block_of(f, ssa, v);
    const IrBlock *b = f->blocks[i];
    const IrOp *op = &b->ops[v - ssa->base[i]];
    uint64_t kept;
    IrValue put, was;
    if (op->op == IR_GET) return of[0] = ssa->reach[v], of[0] != RC_NO_VALUE;
    if (op->op == IR_PUT) return of[0] = ssa->base[i] + op->a, 1;
    if ((op->op == IR_TRUNC || op->op == IR_ZEXT) && is_int((IrType)op->sty) && is_int((IrType)op->ty)) return of[0] = ssa->base[i] + op->a, 1;
    if ((was = part_written(b, op, &kept, &put)) != IR_NONE) return of[0] = ssa->base[i] + was, of[1] = ssa->base[i] + put, 2;
    return 0;
}
static void made_walk(Made *m, RcValue from, uint32_t reg, uint64_t mask, int moved) {
    const RcFunc *f = m->f;
    const RcSsa *ssa = m->ssa;
    uint32_t nops = ssa->base[f->nblocks];
    for (step(m, (Step){from, reg, mask, 0, (uint8_t)moved}); m->n;) {
        Step x = m->work[--m->n];
        const RcDef *d = x.v >= nops ? &ssa->defs[x.v - nops] : NULL;
        RcValue of[2];
        int n = made_of(m, x.v, of);
        if (!n && !(d && d->kind == RC_DEF_PHI)) { // an end
            size_t l = d ? m->kept->nloads : spill_load(m->kept, x.v);
            // (What was kept in the frame: what the function made of it is wanted where it was stored.)
            if (l < m->kept->nloads) m->kept->loads[l].handed |= x.mask, m->left[x.v] |= 2;
            else if (!d) m->bits[x.v] |= x.mask;
            else if (!x.part && (x.moved || d->kind != RC_DEF_AFTER || d->after != RC_AFTER_CALL)) m->bits[x.v] |= x.mask;
            else m->left[x.v] |= 2;
            continue;
        }
        if (!(m->left[x.v] & 1)) {
            if (m->nmet == m->met_cap) {
                RcValue *q = realloc(m->met, (m->met_cap ? 2 * m->met_cap : 64) * sizeof *q);
                if (!q) {
                    m->failed = 1;
                    return;
                }
                m->met = q, m->met_cap = m->met_cap ? 2 * m->met_cap : 64;
            }
            m->left[x.v] |= 1, m->met[m->nmet++] = x.v;
        }
        if (d && d->kind == RC_DEF_PHI) {
            for (uint32_t a = 0; a < d->nargs; ++a) step(m, (Step){ssa->phi_args[d->args + a], x.reg, x.mask, x.part, x.moved});
        } else if (d && carried(m->s, m->fi, d)) {
            step(m, (Step){of[0], x.reg, x.mask, x.part, x.moved});
        } else if (d) { // an operation that makes some bytes of a vector register
            uint64_t made = rc_slot_made_by(&ssa->slots->slots[d->slot], f->blocks[d->block], &f->blocks[d->block]->ops[d->op]);
            m->bits[x.v] |= made & x.mask;
            step(m, (Step){of[0], x.reg, x.mask, 1, x.moved});
        } else {
            uint32_t i = block_of(f, ssa, x.v);
            const IrBlock *b = f->blocks[i];
            const IrOp *op = &b->ops[x.v - ssa->base[i]];
            uint64_t kept = ~UINT64_C(0);
            IrValue put;
            if (op->op == IR_GET) step(m, (Step){of[0], (uint32_t)op->imm, x.mask, x.part, (uint8_t)(x.moved || x.reg != (uint32_t)op->imm)});
            else if (op->op == IR_PUT) step(m, (Step){of[0], x.reg, x.mask, x.part, x.moved});
            else if (n == 1) step(m, (Step){of[0], x.reg, x.mask & ir_mask((IrType)(op->op == IR_ZEXT ? op->sty : op->ty)), x.part, x.moved});
            else {
                (void)part_written(b, op, &kept, &put);
                step(m, (Step){of[0], x.reg, x.mask & kept, 1, x.moved});
                step(m, (Step){of[1], x.reg, x.mask, x.part, 1});
            }
        }
    }
}
// Of what was come by: it holds what was left there when something it is made of does (`bits` 0), or
// is wanted as far as that is. To be handed no further back.
static void made_up(Made *m, int bits) {
    const RcSsa *ssa = m->ssa;
    uint32_t nops = ssa->base[m->f->nblocks];
    for (int more = 1; more;) {
        more = 0;
        for (size_t k = m->nmet; k-- > 0;) {
            RcValue v = m->met[k], of[2];
            const RcDef *d = v >= nops ? &ssa->defs[v - nops] : NULL;
            int phi = d && d->kind == RC_DEF_PHI, n = phi ? (int)d->nargs : made_of(m, v, of);
            for (int a = 0; a < n; ++a) {
                RcValue w = phi ? ssa->phi_args[d->args + (uint32_t)a] : of[a];
                if (w == RC_NO_VALUE) continue;
                if (bits && (m->bits[v] | m->bits[w]) != m->bits[v]) m->bits[v] |= m->bits[w], more = 1;
                if (!bits && (m->left[w] & 2) && !(m->left[v] & 2)) m->left[v] |= 2, more = 1;
            }
        }
    }
}

static void spills(const RcStack *s, size_t fi, Spills *x) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    const RcFuncStack *st = &s->funcs[fi];
    uint32_t nops = ssa->base[f->nblocks], sp = s->v->p->guest->stack_offsets[0];
    size_t stores = 0, loads = 0;
    *x = (Spills){0};
    if (st->slot == UINT32_MAX) return;
    for (size_t i = 0; i < f->nblocks; ++i)
        for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) stores += f->blocks[i]->ops[k].op == IR_STORE, loads += f->blocks[i]->ops[k].op == IR_LOAD;
    if (!stores) return;
    x->stores = malloc(stores * sizeof *x->stores), x->loads = malloc((loads ? loads : 1) * sizeof *x->loads), x->aside = calloc(nops, 1);
    if (!x->stores || !x->loads || !x->aside) return spills_free(x);
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            if (op->op != IR_STORE && op->op != IR_LOAD) continue;
            RcSp at = st->of[ssa->base[i] + op->a];
            if (at.kind != RC_SP_PLUS || at.base != sp) continue;
            Spill y = {ssa->base[i] + k, op->op == IR_STORE ? ssa->base[i] + op->b : RC_NO_VALUE, at.plus, (uint32_t)ir_type_bytes((IrType)(op->op == IR_LOAD ? op->ty : op->sty)), (uint32_t)i, NULL, 0, 0, 0};
            if (op->op == IR_LOAD) {
                x->loads[x->nloads++] = y;
                continue;
            }
            if (y.bytes > 8 || op->b == IR_NONE) continue;
            x->aside[y.op] = 1;
            x->stores[x->nstores++] = y;
        }
    }
}
// Whether the store, operation k of block b, is a push: the address it stores at becomes the stack
// pointer after it.
static int pushes(const RcFuncValues *fv, const IrBlock *b, uint32_t k, uint32_t sp) {
    for (uint32_t j = k + 1; j < b->nops; ++j) {
        const RcSlot *slot = b->ops[j].op == IR_PUT && b->ops[j].a == b->ops[k].a ? rc_slots_of(&fv->slots, &b->ops[j]) : NULL;
        if (slot && slot->offset == sp) return 1;
    }
    return 0;
}

// The loads that may read what the store stored. Without memory: any that overlaps it. What a push
// made room with is not what is there once a call was handed the address: the callee put it there.
static void spill_reads(const RcStack *s, size_t fi, Spills *x, Spill *y) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    const RcFuncStack *st = &s->funcs[fi];
    uint32_t sp = s->v->p->guest->stack_offsets[0];
    uint8_t *seen = calloc(f->nblocks, 1), *met = calloc(x->nloads ? x->nloads : 1, 1);
    uint32_t *work = malloc((f->nblocks + 1) * sizeof *work), n = 0;
    int follow = seen && work && met;
    const int room = pushes(&s->v->funcs[fi], f->blocks[y->block], y->op - ssa->base[y->block], sp);
    y->asked = 1;
    if (follow) work[n++] = y->block;
    for (int first = 1; follow && n; first = 0) {
        uint32_t i = work[--n];
        const IrBlock *b = f->blocks[i];
        int covered = 0;
        for (uint32_t k = first ? y->op - ssa->base[i] + 1 : 0; k < b->nops && !covered; ++k) {
            const IrOp *op = &b->ops[k];
            if (op->op != IR_STORE && op->op != IR_LOAD) continue;
            RcSp at = st->of[ssa->base[i] + op->a];
            if (at.kind != RC_SP_PLUS || at.base != sp) continue;
            if (op->op == IR_STORE) {
                covered = at.plus <= y->at && at.plus + (int64_t)ir_type_bytes((IrType)op->sty) >= y->at + (int64_t)y->bytes;
                continue;
            }
            size_t l = spill_load(x, ssa->base[i] + k);
            if (l < x->nloads) met[l] = 1;
        }
        if (room && !covered) covered = hands_cell(s, fi, i, y->at, y->bytes);
        for (uint32_t e = f->out[i]; !covered && e < f->out[i + 1]; ++e) {
            uint32_t to = f->edges[e].to;
            if (to < f->nblocks && !seen[to]) seen[to] = 1, work[n++] = to;
        }
    }
    y->read_by = malloc((x->nloads ? x->nloads : 1) * sizeof *y->read_by);
    for (size_t l = 0; y->read_by && l < x->nloads; ++l) {
        const Spill *z = &x->loads[l];
        if ((!follow || met[l]) && z->at < y->at + (int64_t)y->bytes && y->at < z->at + (int64_t)z->bytes) y->read_by[y->nread_by++] = (uint32_t)l;
    }
    free(seen), free(work), free(met);
}
// What the loads want of what was stored where they load. 1 when that is more than was known.
static int spills_loaded(const RcStack *s, size_t fi, Spills *x, const uint8_t *left, uint64_t *bits) {
    int more = 0;
    for (size_t n = 0; n < x->nstores; ++n) {
        Spill *y = &x->stores[n];
        uint64_t want = 0, mask = spill_mask(y);
        RcValue w = y->value;
        if (!(left[w] & 2) || (bits[w] & mask) == mask) continue; // it made it all
        if (!y->asked) spill_reads(s, fi, x, y);
        if (!y->read_by) want = mask;
        for (size_t l = 0; l < y->nread_by; ++l) {
            const Spill *z = &x->loads[y->read_by[l]];
            int64_t by = z->at - y->at;
            if (!bits[z->op]) continue;
            uint64_t of = z->bytes > 8 ? 0 : bits[z->op] & spill_mask(z); // (of a byte read, a byte)
            if (z->bytes > 8) want = mask;
            else want |= (by >= 0 ? of << 8 * by : of >> -8 * by) & mask;
        }
        if ((bits[w] | want) != bits[w]) bits[w] |= want, more = 1;
    }
    return more;
}
static void wants(const RcStack *s, size_t fi, uint64_t *bits, int unknown_too) {
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncStack *st = &s->funcs[fi];
    uint32_t nslots = (uint32_t)fv->slots.n;
    size_t site = 0;
    RcLeave leave;
    size_t total = (size_t)ssa->base[f->nblocks] + ssa->ndefs + 1;
    Spills kept = {0};
    spills(s, fi, &kept);
    Made made = {.s = s, .fi = fi, .kept = &kept, .f = f, .ssa = ssa, .bits = bits, .seen = calloc(4 * total, sizeof *made.seen), .left = calloc(total, 1)};
    made.failed = !made.seen || !made.left;
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrTerm *t = &f->blocks[i]->term;
        if (t->kind == IR_TERM_BRANCH && t->cond != IR_NONE) bits[ssa->base[i] + t->cond] = ~UINT64_C(0);
        if (t->kind == IR_TERM_JUMP_IND) bits[ssa->base[i] + t->target] = ~UINT64_C(0);
        if (!rc_stack_leave(s, fi, i, &site, &leave)) continue;
        if (leave.unknown && !unknown_too) continue;
        for (size_t q = 0; q < nslots; ++q) {
            RcValue w = st->pre[i * nslots + q];
            const RcSlot *slot = &fv->slots.slots[q];
            if (w == RC_NO_VALUE) continue;
            int known = !unknown_too ? hands_known(s, &leave, slot) : rc_stack_hands(s, &leave, slot) && leave.wants && bit(leave.wants, slot->offset) && !hands_rest(s, &leave, slot);
            if (!known && !(unknown_too && (rc_stack_hands(s, &leave, slot) || hands_rest(s, &leave, slot)))) continue;
            if (!known && !made.failed) made_walk(&made, w, slot->offset, ~UINT64_C(0), 0);
            else bits[w] |= known ? handed(s, fi, &leave, slot) : ~UINT64_C(0);
        }
        for (int n = leave.callee != RC_NO_FUNC ? rc_stack_vectors_said(s, fi, i, leave.callee) : 0; n > 0; --n) // numbers after its named arguments
            for (size_t q = 0; q < nslots; ++q)
                if (fv->slots.slots[q].offset == s->funcs[leave.callee].rest_vectors[n - 1] && st->pre[i * nslots + q] != RC_NO_VALUE)
                    bits[st->pre[i * nslots + q]] |= UINT64_C(0xff);
    }
    for (size_t n = 0; n < kept.nstores; ++n) made_walk(&made, kept.stores[n].value, UINT32_MAX, spill_mask(&kept.stores[n]), 1);
    if (!made.failed) made_up(&made, 0);
    if (rc_ssa_said_reads(ssa, want_said, bits) || made.failed) // without memory: every value is wanted
        memset(bits, 0xff, (ssa->base[f->nblocks] + ssa->ndefs) * sizeof *bits);
    // A want of a register after something that kept it is a want of what it held before.
    for (int more = 1; more;) {
        more = 0;
        rc_bits_run(ssa, bits, kept.aside);
        more |= spills_loaded(s, fi, &kept, made.left, bits);
        for (size_t d = 0; d < ssa->ndefs; ++d) {
            const RcDef *def = &ssa->defs[d];
            RcValue after = ssa->base[f->nblocks] + (uint32_t)d;
            RcValue before = def->kind == RC_DEF_AFTER ? st->pre[def->block * nslots + def->slot] : RC_NO_VALUE;
            if (before == RC_NO_VALUE || (bits[before] | bits[after]) == bits[before] || !carried(s, fi, def)) continue;
            bits[before] |= bits[after], more = 1;
        }
    }
    for (size_t n = 0; n < kept.nstores; ++n) { // the store itself stores them all
        uint64_t mask = spill_mask(&kept.stores[n]);
        bits[kept.stores[n].value] |= mask;
    }
    for (size_t n = 0; n < kept.nloads; ++n) bits[kept.loads[n].op] |= kept.loads[n].handed & (kept.loads[n].bytes > 8 ? ~UINT64_C(0) : spill_mask(&kept.loads[n]));
    if (!made.failed) made_up(&made, 1);
    spills_free(&kept);
    made_free(&made);
}

void rc_stack_wants(const RcStack *s, size_t fi, uint64_t *bits) { wants(s, fi, bits, 1); }
int rc_stack_carried(const RcStack *s, size_t fi, const RcDef *d) { return carried(s, fi, d); }

// Whether every path from the function's entry to block `to` goes through block `through`
// (`room`: 5 bytes a block).
static int only_through(const RcFunc *f, uint32_t through, uint32_t to, unsigned char *room) {
    uint32_t entry = rc_func_block_index(f, f->entry), n = 0;
    uint32_t *todo = (uint32_t *)(void *)(room + f->nblocks + (4 - f->nblocks % 4) % 4);
    if (through == entry || to == through) return 1;
    if (entry >= f->nblocks) return 0;
    memset(room, 0, f->nblocks);
    room[entry] = 1, todo[n++] = entry;
    while (n) {
        uint32_t b = todo[--n];
        if (b == to) return 0;
        for (uint32_t e = f->out[b]; e < f->out[b + 1]; ++e) {
            uint32_t next = f->edges[e].to;
            if (next < f->nblocks && next != through && !room[next]) room[next] = 1, todo[n++] = next;
        }
    }
    return 1;
}

// Whether the value w is one the function's operations made, on some paths maybe still `same`.
static int written_or_same(const RcFunc *f, const RcSsa *ssa, RcValue w, RcValue same, int depth) {
    if (w == same || w < ssa->base[f->nblocks]) return 1;
    if (w == RC_NO_VALUE || depth > 6) return 0;
    const RcDef *d = &ssa->defs[w - ssa->base[f->nblocks]];
    for (uint32_t n = 0; d->kind == RC_DEF_PHI && n < d->nargs; ++n)
        if (!written_or_same(f, ssa, ssa->phi_args[d->args + n], same, depth + 1)) return 0;
    return d->kind == RC_DEF_PHI;
}
// Whether a PHI's argument n, a register as the function was entered with it, is what a loop
// starts with: every other way into the PHI's block brings the same, or comes from inside the
// loop the block heads (it is reached only through the block). The loop's first round then reads
// the register as entered wherever a later one reads what the loop made of it: a use of the PHI is
// a use of it, as one outside a loop is. (Where two paths join otherwise, the one that did not
// write the register may never be the one that goes on to read it: that stays a `maybe`.)
// Lua 5.4.7, against its symbols: counting every join's readers gets 13 more of 56 signatures wrong.
static int loop_starts_with(const RcFunc *f, const RcSsa *ssa, const RcFuncStack *st, const RcDef *def, uint32_t n, unsigned char *room) {
    uint32_t npreds = f->in[def->block + 1] - f->in[def->block], loops = 0;
    RcSp x = st->of[ssa->phi_args[def->args + n]];
    for (uint32_t m = 0; m < def->nargs && m < npreds; ++m) {
        RcValue arg = ssa->phi_args[def->args + m];
        if (m == n || arg == RC_NO_VALUE) continue;
        if (st->of[arg].kind == RC_SP_PLUS && st->of[arg].base == x.base && st->of[arg].plus == x.plus) continue;
        // What the loop made of it is something the function wrote: what a callee happened to
        // leave there (or a join of such) is read by nobody but a callee wrongly said to take it.
        if (!written_or_same(f, ssa, arg, (RcValue)(ssa->base[f->nblocks] + (size_t)(def - ssa->defs)), 0)) return 0;
        if (!only_through(f, def->block, f->edges[f->by_to[f->in[def->block] + m]].from, room)) return 0;
        loops++;
    }
    return loops != 0;
}

// Whether an operation of the function uses the PHI's value as read from its register: wanting
// some bit of it, and not to copy it or to save it in the frame (as uses() counts a use of a
// register as entered). What only reaches a use through another join or a callee is not seen here.
static int read_and_used(const RcStack *s, size_t fi, RcValue phi, const uint64_t *bits) {
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncStack *st = &s->funcs[fi];
    uint32_t sp = s->v->p->guest->stack_offsets[0];
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            const IrValue operands[3] = {op->a, op->b, op->c};
            RcSp at = op->a != IR_NONE ? st->of[ssa->base[i] + op->a] : (RcSp){RC_SP_NOT, 0, 0};
            for (int n = 0; n < 3; ++n) {
                if (operands[n] == IR_NONE || b->ops[operands[n]].op != IR_GET || ssa->reach[ssa->base[i] + operands[n]] != phi) continue;
                if (!rc_bits_wants(&fv->slots, b, op, n, bits[ssa->base[i] + k])) continue;
                if (op->op == IR_PUT && rc_slots_of(&fv->slots, op)) continue;
                if (op->op == IR_STORE && n == 1 && at.kind == RC_SP_PLUS && at.base == sp && op->sty == IR_I64) continue;
                return 1;
            }
        }
        const IrTerm *t = &b->term;
        IrValue used = t->kind == IR_TERM_BRANCH ? t->cond : t->kind == IR_TERM_JUMP_IND ? t->target : IR_NONE;
        if (used != IR_NONE && b->ops[used].op == IR_GET && ssa->reach[ssa->base[i] + used] == phi) return 1;
    }
    return 0;
}

// What is wanted of slot t as the call that ends the block left it, or (RC_NO_BLOCK) as the function
// was entered with it.
#define RC_NO_BLOCK UINT32_MAX
static uint64_t bits_left(const RcStack *s, size_t fi, uint32_t block, uint32_t t, const uint64_t *bits) {
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    uint64_t all = 0;
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        if (def->slot == t && (block == RC_NO_BLOCK ? def->kind == RC_DEF_ENTRY : def->kind == RC_DEF_AFTER && def->after == RC_AFTER_CALL && def->block == block))
            all |= bits[ssa->base[s->v->p->funcs[fi]->nblocks] + d];
    }
    return all;
}

// Of a vector register only the high half's bytes are wanted: an operation on the low half wrote that
// and left the rest as it was. What was there is not a value anybody handed over.
static int only_high(uint64_t wanted) { return wanted >> 8 && !(wanted & 0xff); }

// Gives: what the function reads after its calls (`after`, as rc_ssa_reads_outside has it), of whom
// it calls, unless it is what the function had there before the call; `bits`, what is wanted of each value (NULL:
// all). 1 when somebody's gives grew.
static int gives(RcStack *s, size_t fi, const uint64_t *after, const uint64_t *bits) {
    const RcProgram *p = s->v->p;
    const RcFuncValues *fv = &s->v->funcs[fi];
    uint32_t sp = p->guest->stack_offsets[0];
    size_t words = rc_ssa_words(&fv->ssa);
    int changed = 0;
    for (size_t site = 0; site < p->funcs[fi]->ncalls; ++site) {
        // The callee, or each function a run saw the call by address go to.
        uint32_t callee = callee_of(s, fi, site), e, end = seen_callees(s, fi, site, &e);
        for (; callee != RC_NO_FUNC || e < end; callee = RC_NO_FUNC) {
            uint32_t to = callee != RC_NO_FUNC ? callee : p->calls[e++].callee;
            if (s->funcs[to].returns.kind == RC_SP_UNSEEN) continue; // it never returns: nobody reads after it
            for (size_t t = 0; t < fv->slots.n; ++t) {
                const RcSlot *slot = &fv->slots.slots[t];
                if (!(after[site * words + t / 64] >> (t % 64) & 1) || slot->flag || slot->shared || slot->offset == sp) continue;
                if (slot->bytes == 8 && !slot->v128 && (bit(keeps_of(s, to), slot->offset) || bit(s->guess_keeps, slot->offset))) continue;
                if (bit(s->ambient, slot->offset)) continue;
                uint64_t wanted = slot->v128 && bits ? bits_left(s, fi, p->funcs[fi]->calls[site].block, (uint32_t)t, bits) : ~UINT64_C(0);
                if (only_high(wanted)) continue;
                changed |= add(s->funcs[to].gives, slot->offset);
                if (slot->bytes == 8 && !slot->v128)
                    changed |= use(s->funcs[to].gives_bits, slot->offset, bits ? bits_left(s, fi, p->funcs[fi]->calls[site].block, (uint32_t)t, bits) : ~UINT64_C(0));
                if (slot->v128 && wanted >> 8) changed |= add(s->funcs[to].gives_high, slot->offset);
            }
        }
    }
    return changed;
}

// What is not followed (vectors, parts of registers): taken where some of it is wanted as entered
// (`entry`, as rc_ssa_reads_outside has it), unless every such read is only stored in the frame (a
// function of variable arguments saves them so).
// Which of the function's values may be what a register held as it was entered: that, through PHIs
// and what left it as it was, whole or in part. NULL without memory.
static uint8_t *may_be_entered(const RcSsa *ssa, uint32_t nops) {
    uint8_t *may = calloc((size_t)nops + ssa->ndefs + 1, 1);
    for (int more = may != NULL; more;) {
        more = 0;
        for (size_t d = 0; d < ssa->ndefs; ++d) {
            const RcDef *def = &ssa->defs[d];
            int is = def->kind == RC_DEF_ENTRY || (def->kind == RC_DEF_AFTER && ssa->before[d] != RC_NO_VALUE && may[ssa->before[d]]);
            for (uint32_t n = 0; def->kind == RC_DEF_PHI && n < def->nargs && !is; ++n) is = ssa->phi_args[def->args + n] != RC_NO_VALUE && may[ssa->phi_args[def->args + n]];
            if (is && !may[nops + d]) may[nops + d] = 1, more = 1;
        }
    }
    return may;
}
typedef struct SaidUse {
    const uint8_t *may;
    uint64_t *used;
} SaidUse;
static void said_use(void *ctx, RcValue op, uint32_t slot, RcValue writer, uint64_t needed) {
    const SaidUse *x = ctx;
    (void)op;
    if (needed && x->may[writer]) x->used[slot / 64] |= UINT64_C(1) << (slot % 64);
}
static int takes_unfollowed(RcStack *s, size_t fi, const uint64_t *entry, const uint64_t *bits) {
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFunc *f = s->v->p->funcs[fi];
    RcFuncStack *st = &s->funcs[fi];
    uint32_t sp = s->v->p->guest->stack_offsets[0];
    size_t words = rc_ssa_words(ssa);
    uint64_t *used = calloc(words, sizeof *used), any = 0;
    uint8_t *may = may_be_entered(ssa, ssa->base[f->nblocks]);
    SaidUse said = {may, used};
    int changed = 0;
    if (!used || !may || rc_ssa_said_reads(ssa, said_use, &said)) return free(used), free(may), 0; // a helper's call reads it where it is
    for (size_t t = 0; t < fv->slots.n; ++t) {
        const RcSlot *slot = &fv->slots.slots[t];
        any |= entry[t / 64] >> (t % 64) & (slot->bytes != 8 || slot->v128);
    }
    for (size_t i = 0; any && i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            const IrValue operands[3] = {op->a, op->b, op->c};
            RcSp at = op->a != IR_NONE ? st->of[ssa->base[i] + op->a] : not_sp;
            for (int n = 0; n < 3; ++n) {
                const IrOp *get = operands[n] != IR_NONE ? &b->ops[operands[n]] : NULL;
                const RcSlot *slot = get && get->op == IR_GET ? rc_slots_of(&fv->slots, get) : NULL;
                if (!slot || !rc_bits_wants(&fv->slots, b, op, n, bits[ssa->base[i] + k])) continue;
                RcValue w = ssa->reach[ssa->base[i] + operands[n]];
                if (w != RC_NO_VALUE && !may[w]) continue; // what it put there itself
                if (op->op == IR_STORE && n == 1 && at.kind == RC_SP_PLUS && at.base == sp) continue;
                used[(size_t)(slot - fv->slots.slots) / 64] |= UINT64_C(1) << ((size_t)(slot - fv->slots.slots) % 64);
            }
        }
        const IrTerm *t = &b->term;
        IrValue v = t->kind == IR_TERM_BRANCH ? t->cond : t->kind == IR_TERM_JUMP_IND ? t->target : IR_NONE;
        const RcSlot *slot = v != IR_NONE && b->ops[v].op == IR_GET ? rc_slots_of(&fv->slots, &b->ops[v]) : NULL;
        if (slot) used[(size_t)(slot - fv->slots.slots) / 64] |= UINT64_C(1) << ((size_t)(slot - fv->slots.slots) % 64);
    }
    for (size_t t = 0; any && t < fv->slots.n; ++t) {
        const RcSlot *slot = &fv->slots.slots[t];
        if (!(entry[t / 64] >> (t % 64) & 1 && used[t / 64] >> (t % 64) & 1) || slot->flag || slot->shared || (slot->bytes == 8 && !slot->v128) ||
            bit(s->ambient, slot->offset))
            continue;
        uint64_t wanted = slot->v128 ? bits_left(s, fi, RC_NO_BLOCK, (uint32_t)t, bits) : ~UINT64_C(0);
        if (only_high(wanted)) continue;
        changed |= add(st->takes, slot->offset);
        if (slot->v128 && wanted >> 8) changed |= add(st->takes_high, slot->offset);
    }
    free(used), free(may);
    return changed;
}

// The function's uses of what its registers held at entry, given what its callees take so far and
// what it gives: 1 when its takes grew.
//
// A use is an operation that wants some bit of such a value (bits.h): not a copy, not the value
// moved by a constant, not saving it in the frame. The value as entered handed to somebody unknown
// is not counted (stack.h).
int rc_stack_reached(const RcStack *s, size_t fi, size_t block) { return reached(&s->funcs[fi], block); }
int rc_stack_never_returns(const RcStack *s, uint32_t callee) { return callee != RC_NO_FUNC && s->funcs[callee].returns.kind == RC_SP_UNSEEN; }

static int hands_back(RcStack *s, size_t fi, RcValue w, uint32_t offset, int high, int depth);

// The same of the vector registers, which are not followed from one to another: what the callee is
// said to take (`high`: and of that, the high half) is the function's own when it is as the function
// was entered with it, and the result of the callee before when that one left it there.
static int hands_on_vectors(RcStack *s, size_t fi, size_t block, const uint64_t *takes, const uint64_t *high) {
    const RcFuncValues *fv = &s->v->funcs[fi];
    RcFuncStack *st = &s->funcs[fi];
    uint32_t nslots = (uint32_t)fv->slots.n;
    int changed = 0;
    for (uint32_t q = 0; q < nslots; ++q) {
        const RcSlot *slot = &fv->slots.slots[q];
        uint32_t o = slot->offset;
        if (!slot->v128 || !slot->local || !bit(takes, o) || bit(s->ambient, o) || bit(s->guess_keeps, o)) continue;
        RcValue w = st->pre[block * nslots + q];
        if (entered(fv, w, q)) changed |= add(st->takes, o) | (bit(high, o) && add(st->takes_high, o));
        changed |= hands_back(s, fi, w, o, bit(high, o), 0);
    }
    return changed;
}

// The constant the value is, or NULL.
static const IrOp *constant_of(const RcStack *s, size_t fi, RcValue w) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    size_t b = 0;
    if (w == RC_NO_VALUE || w >= ssa->base[f->nblocks]) return NULL;
    while (b + 1 < f->nblocks && ssa->base[b + 1] <= w) b++;
    const IrOp *op = &f->blocks[b]->ops[w - ssa->base[b]];
    if (op->op == IR_PUT) op = &f->blocks[b]->ops[op->a];
    return ir_is_plain_const(op) ? op : NULL;
}

// The register, as the function was entered with it, by which alone it is decided whether block i is
// come to: its offset, or UINT32_MAX.
static uint32_t guarded_by(const RcStack *s, size_t fi, size_t i) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncValues *fv = &s->v->funcs[fi];
    if (f->in[i + 1] - f->in[i] != 1) return UINT32_MAX;
    uint32_t from = f->edges[f->by_to[f->in[i]]].from, o = UINT32_MAX;
    const IrBlock *b = f->blocks[from];
    if (b->term.kind != IR_TERM_BRANCH) return UINT32_MAX;
    IrValue work[32];
    size_t n = 0;
    for (work[n++] = b->term.cond; n;) {
        const IrValue v = work[--n];
        const IrOp *op = &b->ops[v];
        const IrValue operands[3] = {op->a, op->b, op->c};
        const RcSlot *slot = op->op == IR_GET ? rc_slots_of(&fv->slots, op) : NULL;
        if (op->op == IR_LOAD || op->op == IR_CALL) return UINT32_MAX;
        if (op->op == IR_GET) {
            if (!slot || slot->bytes != 8 || slot->v128 || !entered(fv, fv->ssa.reach[fv->ssa.base[from] + v], (uint32_t)(slot - fv->slots.slots)) ||
                (o != UINT32_MAX && o != slot->offset))
                return UINT32_MAX;
            o = slot->offset;
            continue;
        }
        for (int k = 0; k < 3; ++k) {
            if (operands[k] == IR_NONE) continue;
            if (n == sizeof work / sizeof *work) return UINT32_MAX;
            work[n++] = operands[k];
        }
    }
    return o;
}

static int fresh(const RcStack *s, size_t fi, RcValue w, int given, int depth) {
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    RcValue ops = ssa->base[s->v->p->funcs[fi]->nblocks];
    if (w == RC_NO_VALUE) return 0;
    if (w < ops) return 1;
    const RcDef *d = &ssa->defs[w - ops];
    if (d->kind == RC_DEF_ENTRY) return bit(s->funcs[fi].takes, fv->slots.slots[d->slot].offset);
    if (d->kind == RC_DEF_AFTER && d->after == RC_AFTER_HELPER) return fv->slots.slots[d->slot].v128; // what it computed
    if (d->kind == RC_DEF_AFTER) {
        const RcFunc *f = s->v->p->funcs[fi];
        for (size_t site = 0; given && d->after == RC_AFTER_CALL && site < f->ncalls; ++site)
            if (f->calls[site].block == d->block)
                return f->calls[site].indirect || callee_of(s, fi, site) == RC_NO_FUNC ? 0 : bit(s->funcs[callee_of(s, fi, site)].gives, fv->slots.slots[d->slot].offset);
        return 0;
    }
    if (d->same != RC_NO_VALUE) return fresh(s, fi, d->same, given, depth);
    if (depth > 6) return 1;
    for (uint32_t i = 0; i < d->nargs; ++i)
        if (ssa->phi_args[d->args + i] != w && !fresh(s, fi, ssa->phi_args[d->args + i], given, depth + 1)) return 0;
    return 1;
}
int rc_stack_fresh(const RcStack *s, size_t fi, RcValue w) { return fresh(s, fi, w, 0, 0); }
int rc_stack_fresh_or_given(const RcStack *s, size_t fi, RcValue w) { return fresh(s, fi, w, 1, 0); }
size_t rc_stack_vectors(const RcStack *s, uint32_t at[8]) {
    size_t n = 0;
    for (size_t fi = 0; fi < s->v->p->nfuncs; ++fi)
        for (size_t t = 0; t < s->v->funcs[fi].slots.n; ++t) {
            const RcSlot *slot = &s->v->funcs[fi].slots.slots[t];
            if (!slot->v128 || !bit(s->funcs[fi].takes, slot->offset)) continue;
            size_t k = 0;
            while (k < n && at[k] < slot->offset) ++k;
            if (k == 8 || (k < n && at[k] == slot->offset)) continue;
            if (n < 8) ++n;
            for (size_t m = n - 1; m > k; --m) at[m] = at[m - 1];
            at[k] = slot->offset;
        }
    return n;
}
// The vector registers a function with a variable number of arguments stores in its frame as it
// was entered with them (stack.h: rest_vectors).
static int vectors_kept(const RcStack *s, size_t fi) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    RcFuncStack *st = &s->funcs[fi];
    const uint8_t had = st->nrest_vectors;
    int saves = 0;
    for (size_t w = 0; w < s->words; ++w) saves |= st->saved[w] != 0;
    st->nrest_vectors = 0, st->vectors_in = UINT32_MAX;
    for (size_t t = 0; st->above && saves && t < fv->slots.n && st->nrest_vectors < 8; ++t) {
        const RcSlot *slot = &fv->slots.slots[t];
        int kept = 0;
        size_t in = 0;
        for (size_t i = 0; slot->v128 && slot->local && !kept && i < f->nblocks; ++i)
            for (uint32_t k = 0; k < f->blocks[i]->nops && !kept; ++k) {
                const IrOp *op = &f->blocks[i]->ops[k];
                if (op->op != IR_STORE || op->sty != IR_V128 || f->blocks[i]->ops[op->b].op != IR_GET || !rc_sp_frame(s, st->of[ssa->base[i] + op->a])) continue;
                RcValue w = ssa->reach[ssa->base[i] + op->b];
                kept = w != RC_NO_VALUE && w >= ssa->base[f->nblocks] && ssa->defs[w - ssa->base[f->nblocks]].slot == t && entered(fv, w, (uint32_t)t);
                if (kept) in = i;
            }
        if (!kept || bit(st->takes, slot->offset)) continue;
        uint32_t at = st->nrest_vectors++;
        for (; at > 0 && st->rest_vectors[at - 1] > slot->offset; --at) st->rest_vectors[at] = st->rest_vectors[at - 1];
        st->rest_vectors[at] = slot->offset;
        if (st->vectors_in == UINT32_MAX) st->vectors_in = guarded_by(s, fi, in);
    }
    return st->nrest_vectors != had;
}

// Those bits of the value the mask has, when they are constant, whatever the others are (a part of
// a register written). 0, or -1.
static int constant_bits(const RcStack *s, size_t fi, RcValue w, uint64_t mask, uint64_t *value) {
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    if (w == RC_NO_VALUE || w >= ssa->base[s->v->p->funcs[fi]->nblocks]) return -1;
    uint32_t i = block_of(s->v->p->funcs[fi], ssa, w);
    const IrBlock *b = s->v->p->funcs[fi]->blocks[i];
    const IrOp *op = &b->ops[w - ssa->base[i]];
    uint64_t kept;
    IrValue put;
    if (op->op == IR_PUT) op = &b->ops[op->a];
    if (part_written(b, op, &kept, &put) != IR_NONE && !(kept & mask)) op = &b->ops[put];
    while (op->op == IR_ZEXT && !(mask & ~ir_mask((IrType)op->sty))) op = &b->ops[op->a];
    return ir_is_plain_const(op) ? (*value = op->imm & mask, 0) : -1;
}
int rc_stack_vectors_said(const RcStack *s, size_t fi, size_t block, uint32_t callee) {
    const RcFuncStack *to = &s->funcs[callee];
    const RcSlots *slots = &s->v->funcs[fi].slots;
    if (!to->nrest_vectors || to->vectors_in == UINT32_MAX) return -1;
    for (size_t q = 0; q < slots->n; ++q) {
        if (slots->slots[q].offset != to->vectors_in || slots->slots[q].bytes != 8 || slots->slots[q].v128) continue;
        uint64_t n; // as much of it as the callee looks at
        return !constant_bits(s, fi, s->funcs[fi].pre[block * slots->n + q], to->takes_bits[to->vectors_in / 8], &n) && n <= to->nrest_vectors ? (int)n : -1;
    }
    return -1;
}

static int uses(RcStack *s, size_t fi) {
    const RcProgram *p = s->v->p;
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFunc *f = p->funcs[fi];
    RcFuncStack *st = &s->funcs[fi];
    uint32_t nslots = (uint32_t)fv->slots.n, sp = p->guest->stack_offsets[0];
    if (st->slot == UINT32_MAX) return 0;
    size_t total = (size_t)ssa->base[f->nblocks] + ssa->ndefs, site = 0;
    uint64_t *bits = calloc(total ? total : 1, sizeof *bits);
    uint64_t *rest = calloc(2 * s->words, sizeof *rest); // and none of their high halves
    if (!bits || !rest) return free(bits), free(rest), 0;
    int changed = 0;
    RcLeave leave;
    for (size_t i = 0; i < f->nblocks; ++i) {
        if (!rc_stack_leave(s, fi, i, &site, &leave) || !reached(st, i)) continue;
        if (leave.callee != RC_NO_FUNC || leave.syscall) changed |= hands_on(s, fi, i, leave.wants, leave.callee != RC_NO_FUNC ? s->funcs[leave.callee].takes_bits : NULL, st->takes);
        if (leave.callee != RC_NO_FUNC) changed |= hands_on(s, fi, i, leave.high, NULL, st->takes_high);
        if (leave.callee != RC_NO_FUNC) changed |= hands_on_vectors(s, fi, i, leave.wants, leave.high);
        for (int n = leave.callee != RC_NO_FUNC ? rc_stack_vectors_said(s, fi, i, leave.callee) : 0; n > 0; --n) // numbers after its named arguments
            add(rest, s->funcs[leave.callee].rest_vectors[n - 1]);
        changed |= hands_on_vectors(s, fi, i, rest, rest + s->words);
        memset(rest, 0, s->words * sizeof *rest);
        // A function a run saw the call go to takes what it takes, whoever else the call may reach.
        if (leave.call && leave.callee == RC_NO_FUNC) {
            uint32_t e, end = seen_callees(s, fi, site - 1, &e);
            for (; e < end; ++e)
                changed |= hands_on_vectors(s, fi, i, s->funcs[p->calls[e].callee].takes, s->funcs[p->calls[e].callee].takes_high) |
                           hands_on(s, fi, i, s->funcs[p->calls[e].callee].takes, s->funcs[p->calls[e].callee].takes_bits, st->takes) |
                           hands_on(s, fi, i, s->funcs[p->calls[e].callee].takes_high, NULL, st->takes_high);
        }
        // The same of a jump by address in place of a return.
        for (uint32_t e = p->jumps_of[fi]; rc_stack_tail_by_address(s, fi, i) && e < p->jumps_of[fi + 1]; ++e) {
            const RcFuncStack *to = &s->funcs[p->jumps[e].callee];
            if (p->jumps[e].block != i) continue;
            changed |= hands_on_vectors(s, fi, i, to->takes, to->takes_high) | hands_on(s, fi, i, to->takes, to->takes_bits, st->takes) |
                       hands_on(s, fi, i, to->takes_high, NULL, st->takes_high);
        }
        // What it hands on, as entered, to somebody unknown, itself or through a callee.
        if (leave.unknown) changed |= hands_on(s, fi, i, s->every, NULL, st->through);
        else if (leave.callee != RC_NO_FUNC) changed |= hands_on(s, fi, i, s->funcs[leave.callee].through, NULL, st->through);
        if (leave.callee != RC_NO_FUNC) changed |= hands_on(s, fi, i, s->funcs[leave.callee].maybe, NULL, st->maybe);
        for (size_t q = 0; leave.callers && q < nslots; ++q) { // handed back as entered
            const RcSlot *slot = &fv->slots.slots[q];
            RcValue w = st->pre[i * nslots + q];
            if (w == RC_NO_VALUE || !rc_stack_hands(s, &leave, slot) || slot->bytes != 8 || slot->v128) continue;
            RcSp x = st->of[w];
            if (x.kind == RC_SP_PLUS && x.base != sp) changed |= add(st->takes, x.base);
        }
    }
    int whole = 1;
    for (size_t i = 0; i < f->nblocks; ++i) whole &= st->in[i].kind == RC_SP_PLUS;
    // Where the function loads from its frame.
    size_t nloaded = 0, loaded_cap = 0;
    struct Loaded {
        int64_t at, bytes;
    } *loaded_at = NULL;
    st->above = 0; // found anew each time: what the stack pointer is known to be only grows
    memset(st->saved, 0, s->words * sizeof *st->saved);
    memset(st->stored, 0, s->words * sizeof *st->stored);
    memset(st->placed, 0, s->words * sizeof *st->placed);
    for (size_t i = 0; i < f->nblocks; ++i)
        for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
            const IrOp *op = &f->blocks[i]->ops[k];
            if (op->op != IR_LOAD && op->op != IR_ATOMIC_RMW && op->op != IR_CMPXCHG) continue;
            RcSp x = st->of[ssa->base[i] + op->a];
            if (x.kind != RC_SP_PLUS || x.base != sp) continue;
            if (nloaded == loaded_cap) {
                struct Loaded *more = realloc(loaded_at, (loaded_cap = loaded_cap ? 2 * loaded_cap : 16) * sizeof *more);
                if (!more) {
                    whole = 0; // as if not followed
                    break;
                }
                loaded_at = more;
            }
            loaded_at[nloaded++] = (struct Loaded){x.plus, op->op == IR_LOAD ? ir_type_bytes((IrType)op->ty) : 16};
        }
    rc_stack_wants(s, fi, bits);
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcSlot *slot = &fv->slots.slots[ssa->defs[d].slot];
        if (ssa->defs[d].kind == RC_DEF_ENTRY && slot->bytes == 8 && !slot->v128) changed |= use(st->takes_bits, slot->offset, bits[ssa->base[f->nblocks] + d]);
    }
    // What it reads of what its callees left: counted when some bit of it is wanted. (`setne cl`
    // reads the rest of rcx, which nobody may ever look at.)
    size_t words = rc_ssa_words(ssa);
    uint64_t *outside = malloc(((f->ncalls ? f->ncalls : 1) + 1) * words * sizeof *outside);
    int by_bits = outside && !rc_ssa_reads_outside(ssa, bits, outside, outside + words);
    changed |= gives(s, fi, by_bits ? outside + words : fv->after_reads, by_bits ? bits : NULL);
    // (What is only handed to somebody unknown is not counted there either.)
    uint64_t *known = calloc(total ? total : 1, sizeof *known);
    if (known) wants(s, fi, known, 0);
    by_bits = known && outside && !rc_ssa_reads_outside(ssa, known, outside, outside + words);
    changed |= takes_unfollowed(s, fi, by_bits ? outside : fv->entry_reads, by_bits ? known : bits);
    free(outside);
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        if (!reached(st, i)) continue;
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            RcValue v = ssa->base[i] + k;
            const IrValue operands[3] = {op->a, op->b, op->c};
            RcSp at = op->a != IR_NONE ? st->of[ssa->base[i] + op->a] : not_sp;
            int framed = at.kind == RC_SP_PLUS && at.base == sp;
            for (int n = 0; n < 3; ++n) {
                if (operands[n] == IR_NONE) continue;
                RcSp x = st->of[ssa->base[i] + operands[n]];
                // The address of the caller's words on the stack, stored: half of what a function
                // with a variable number of arguments keeps (stack.h).
                if (op->op == IR_STORE && n == 1 && x.kind == RC_SP_PLUS && x.base == sp && x.plus >= 0) st->above = 1;
                if (x.kind != RC_SP_PLUS || x.base == sp || bit(s->ambient, x.base)) continue;
                if (!rc_bits_wants(&fv->slots, b, op, n, bits[v])) continue;                      // nobody wants those bits
                if (op->op == IR_PUT && rc_slots_of(&fv->slots, op)) continue;                    // a copy
                if ((op->op == IR_ADD || op->op == IR_SUB) && st->of[v].kind == RC_SP_PLUS) continue; // it plus a constant
                if (op->op == IR_STORE && n == 1 && framed && op->sty == IR_I64) { // saved in the frame
                    // A cell the function loads is followed, and its uses are the loaded value's.
                    // But one it never loads may be there for somebody else to read (a structure
                    // of its own it hands the address of; or nobody: a push that aligns the
                    // stack), and where the frame is not followed everywhere, or the register is
                    // not given back as it came, a reader nobody recognizes may use it. Which
                    // cells others can reach is frame.h's, built on this: not fed back yet.
                    int loaded = 0;
                    for (size_t q = 0; q < nloaded && !loaded; ++q) loaded = loaded_at[q].at < at.plus + 8 && loaded_at[q].at + loaded_at[q].bytes > at.plus;
                    if (!loaded || !whole || !bit(st->keeps, x.base)) changed |= add(st->maybe, x.base);
                    if (x.plus == 0) add(loaded ? st->stored : st->saved, x.base);
                    for (size_t q = 0; q < f->nblocks && loaded; ++q) loaded = !hands_cell(s, fi, q, at.plus, 8); // not by what loads it then
                    if (!loaded && !pushes(fv, b, k, sp)) add(st->placed, x.base);
                    continue;
                }
                changed |= add(st->takes, x.base);
            }
        }
        const IrTerm *t = &b->term;
        IrValue used = t->kind == IR_TERM_BRANCH ? t->cond : t->kind == IR_TERM_JUMP_IND ? t->target : IR_NONE;
        if (used != IR_NONE && st->of[ssa->base[i] + used].kind == RC_SP_PLUS && st->of[ssa->base[i] + used].base != sp)
            changed |= add(st->takes, st->of[ssa->base[i] + used].base);
    }
    // What it puts in its frame and never loads is there for who it hands the address to (a push
    // may only make room, and what a variable number of arguments came in is its callers' to say).
    for (uint32_t o = 0; !st->above && o < 64 * 8 * s->words; o += 8)
        if (bit(st->placed, o) && !(bit(st->keeps, o) && bit(s->guess_keeps, o))) changed |= add(st->takes, o) | use(st->takes_bits, o, ~UINT64_C(0));
    changed |= vectors_kept(s, fi);
    // One of several writers a path may come with, somebody wanting the result: a use of each
    // (a PHI that is always the register as entered is a copy of it, and followed as one).
    // What somebody unknown is handed is not counted, here as above.
    if (known) memcpy(bits, known, total * sizeof *bits); // (without it, those of somebody unknown too)
    free(known);
    unsigned char *room = malloc(5 * (size_t)f->nblocks + 8); // without it, as before: a `maybe`
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        RcValue v = ssa->base[f->nblocks] + (RcValue)d;
        if (def->kind != RC_DEF_PHI || !bits[v] || st->of[v].kind == RC_SP_PLUS || !reached(st, def->block)) continue;
        for (uint32_t n = 0; n < def->nargs; ++n) {
            RcValue arg = ssa->phi_args[def->args + n];
            if (arg == RC_NO_VALUE || !bits[arg]) continue; // (what was left there, on that path: wants())
            RcSp x = st->of[arg];
            if (x.kind != RC_SP_PLUS || x.base == sp || bit(s->ambient, x.base)) continue;
            if (room && x.plus == 0 && loop_starts_with(f, ssa, st, def, n, room) && read_and_used(s, fi, v, bits)) changed |= add(st->takes, x.base);
            else changed |= add(st->maybe, x.base);
        }
    }
    free(room);
    free(bits);
    free(rest);
    free(loaded_at);
    // What a run saw it depend on: used, whatever the code looks like. A register that differs as
    // the function returns counts where the function is said to give it (what it leaves in a
    // register nobody reads is nothing).
    for (uint32_t o = 0; s->run && s->asking && st->probed && o < 64 * 8 * s->words; o += 8) {
        if (!bit(s->registers, o) || o == sp || bit(s->ambient, o) || bit(st->seen, o)) continue;
        int depends = s->run->depends(s->run->ctx, f->entry, o, RC_ON_LEAVING) || s->run->depends(s->run->ctx, f->entry, o, RC_ON_MEMORY);
        for (uint32_t g = 0; !depends && g < 64 * 8 * s->words; g += 8)
            depends = bit(st->gives, g) && s->run->depends(s->run->ctx, f->entry, o, g);
        if (!depends) continue;
        add(st->seen, o);
        // (One of the arguments after the named ones, which that call had and another may not:
        // no caller is taken to hand on what it holds there. They stay in `maybe`.)
        if (st->above && bit(st->saved, o)) continue;
        if (add(st->takes, o)) add(st->by_run, o), use(st->takes_bits, o, ~UINT64_C(0)), changed = 1;
    }
    return changed;
}

// The function's result is the register at `offset`, which holds the value `w` where it returns:
// when a call the function made left it there (and nothing wrote it since), it is the callee's
// result, or that of each function a run saw the call by address go to. 1 when somebody's gives grew.
static int gives_back(RcStack *s, size_t from, uint32_t to, uint32_t offset, int high) {
    if (bit(keeps_of(s, to), offset)) return 0;
    return use(s->funcs[to].gives_bits, offset, s->funcs[from].gives_bits[offset / 8]) | add(s->funcs[to].gives, offset) | (high && add(s->funcs[to].gives_high, offset));
}
static int hands_back(RcStack *s, size_t fi, RcValue w, uint32_t offset, int high, int depth) {
    const RcProgram *p = s->v->p;
    const RcFunc *f = p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    uint32_t nops = ssa->base[f->nblocks];
    if (w == RC_NO_VALUE || w < nops || depth > 8) return 0;
    const RcDef *d = &ssa->defs[w - nops];
    int changed = 0;
    for (uint32_t n = 0; d->kind == RC_DEF_PHI && n < d->nargs; ++n) changed |= hands_back(s, fi, ssa->phi_args[d->args + n], offset, high, depth + 1);
    if (d->kind != RC_DEF_AFTER || d->after != RC_AFTER_CALL) return changed;
    for (size_t site = 0; site < f->ncalls; ++site) {
        if (f->calls[site].block != d->block) continue;
        uint32_t callee = callee_of(s, fi, site), e, end = seen_callees(s, fi, site, &e);
        for (; callee != RC_NO_FUNC || e < end; callee = RC_NO_FUNC) {
            uint32_t to = callee != RC_NO_FUNC ? callee : p->calls[e++].callee;
            changed |= gives_back(s, fi, to, offset, high);
        }
    }
    return changed;
}

// The same of a register the function has no slot of (it never names it): whoever it called last
// before the end of `block` left it there. Backwards from the block; a call is met on its
// AFTER_CALL edge, and the walk goes on behind it only when every callee there keeps the register.
static int hands_back_unnamed(RcStack *s, size_t fi, size_t block, uint32_t offset, int high) {
    const RcProgram *p = s->v->p;
    const RcFunc *f = p->funcs[fi];
    uint8_t *seen = calloc(f->nblocks ? f->nblocks : 1, 1);
    uint32_t *work = malloc((f->nblocks ? f->nblocks : 1) * sizeof *work);
    size_t n = 0;
    int changed = 0;
    if (seen && work) seen[block] = 1, work[n++] = (uint32_t)block;
    while (seen && work && n) {
        uint32_t at = work[--n];
        for (size_t e = 0; e < f->nedges; ++e) {
            const RcEdge *x = &f->edges[e];
            if (x->to != at || x->kind == RC_EDGE_AFTER_SYSCALL) continue;
            int through = 1;
            for (size_t site = 0; x->kind == RC_EDGE_AFTER_CALL && site < f->ncalls; ++site) {
                if (f->calls[site].block != x->from) continue;
                uint32_t callee = callee_of(s, fi, site), k, end = seen_callees(s, fi, site, &k);
                if (callee == RC_NO_FUNC && k == end) through = 0; // nobody known
                for (; callee != RC_NO_FUNC || k < end; callee = RC_NO_FUNC) {
                    uint32_t to = callee != RC_NO_FUNC ? callee : p->calls[k++].callee;
                    if (bit(keeps_of(s, to), offset)) continue;
                    through = 0;
                    changed |= gives_back(s, fi, to, offset, high);
                }
            }
            if (through && !seen[x->from]) seen[x->from] = 1, work[n++] = x->from;
        }
    }
    free(seen);
    free(work);
    return changed;
}

// What a callee takes on the stack where the function's own arguments are (it jumps to the callee, and
// has not written there) is the function's argument too. 1 when somebody's grew.
static int stacked_on(RcStack *s, size_t fi) {
    const RcProgram *p = s->v->p;
    const RcFunc *f = p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    RcFuncStack *st = &s->funcs[fi];
    uint32_t sp = p->guest->stack_offsets[0];
    uint64_t was = st->stack_takes;
    if (st->slot == UINT32_MAX || st->returns.kind != RC_SP_PLUS) return 0;
    for (uint32_t e = p->jumps_of[fi]; e < p->jumps_of[fi + 1]; ++e) {
        const RcFuncStack *to = &s->funcs[p->jumps[e].callee];
        RcSp at = st->end[p->jumps[e].block];
        if (at.kind != RC_SP_PLUS || at.base != sp || to->returns.kind != RC_SP_PLUS) continue;
        for (unsigned n = 0; n < 64; ++n) {
            int64_t place = at.plus + to->returns.plus + 8 * (int64_t)n, own = (place - st->returns.plus) / 8;
            if (!(to->stack_takes >> n & 1) || place < st->returns.plus || own >= 64) continue;
            int written = 0;
            for (size_t i = 0; i < f->nblocks && !written; ++i)
                for (uint32_t k = 0; k < f->blocks[i]->nops && !written; ++k) {
                    const IrOp *op = &f->blocks[i]->ops[k];
                    if (op->op != IR_STORE && op->op != IR_STORE_STATE) continue;
                    RcSp x = st->of[ssa->base[i] + op->a];
                    int64_t bytes = op->op == IR_STORE ? ir_type_bytes((IrType)op->sty) : ir_state_span_bytes(op->imm);
                    written = x.kind == RC_SP_PLUS && x.base == sp && x.plus < place + 8 && place < x.plus + bytes;
                }
            if (!written) st->stack_takes |= UINT64_C(1) << own;
        }
    }
    return st->stack_takes != was;
}

// Handed back. A function's result (the first register it gives, as the text to be read has
// it) that a callee of its left there is the callee's result too: the function returns with it,
// or jumps to the callee in place of returning. Only the result: what else is read after a call
// may be read by somebody unknown the caller hands it to, and handing that back through every
// function that returns would spread it over the program.
static int handed_back(RcStack *s) {
    const RcProgram *p = s->v->p;
    uint32_t sp = p->guest->stack_offsets[0];
    int grew = 0;
    for (int changed = 1; changed; grew |= changed) {
        changed = 0;
        for (size_t fi = 0; fi < p->nfuncs; ++fi) {
            const RcFuncValues *fv = &s->v->funcs[fi];
            const RcFuncStack *st = &s->funcs[fi];
            uint32_t nslots = (uint32_t)fv->slots.n, o = 0;
            while (o < s->words * 64 * 8 && !(bit(st->gives, o) && bit(s->registers, o))) o += 8;
            if (o >= s->words * 64 * 8) // none of the general registers: a vector register
                for (o = 0; o < s->words * 64 * 8 && !bit(st->gives, o);) o += 8;
            if (o >= s->words * 64 * 8 || o == sp || bit(s->ambient, o) || bit(s->guess_keeps, o)) continue;
            const RcSlot *slot = slot_at(fv, o);
            if (!slot) slot = vector_slot_at(fv, o);
            size_t site = 0;
            RcLeave leave;
            for (size_t i = 0; st->pre && i < p->funcs[fi]->nblocks; ++i) {
                if (!rc_stack_leave(s, fi, i, &site, &leave) || leave.call) continue;
                if (rc_stack_tail_by_address(s, fi, i)) { // those a run saw it go to
                    for (uint32_t e = p->jumps_of[fi]; e < p->jumps_of[fi + 1]; ++e)
                        if (p->jumps[e].block == i) changed |= gives_back(s, fi, p->jumps[e].callee, o, bit(st->gives_high, o));
                } else if (!leave.callers) changed |= leave.callee != RC_NO_FUNC && gives_back(s, fi, leave.callee, o, bit(st->gives_high, o));
                else if (slot) changed |= hands_back(s, fi, st->pre[i * nslots + (size_t)(slot - fv->slots.slots)], o, bit(st->gives_high, o), 0);
                else if (!touches(fv, o)) changed |= hands_back_unnamed(s, fi, i, o, bit(st->gives_high, o));
            }
        }
    }
    return grew;
}

static void passes(RcStack *s) {
    const RcProgram *p = s->v->p;
    uint32_t sp = p->guest->stack_offsets[0];
    // What no function of the program writes is the same for all of them: not handed from one to another.
    memset(s->ambient, 0xff, s->words * sizeof *s->ambient);
    for (size_t fi = 0; fi < p->nfuncs; ++fi)
        for (size_t t = 0; t < s->v->funcs[fi].slots.n; ++t) {
            const RcSlot *slot = &s->v->funcs[fi].slots.slots[t];
            for (uint32_t o = slot->offset / 8; slot->written && o <= (slot->offset + slot->bytes - 1) / 8; ++o)
                s->ambient[o / 64] &= ~(UINT64_C(1) << (o % 64));
        }
    // Takes: the uses of what a register held at entry.
    for (size_t fi = 0; fi < p->nfuncs; ++fi) {
        const RcFuncValues *fv = &s->v->funcs[fi];
        const RcSsa *ssa = &fv->ssa;
        const RcFunc *f = p->funcs[fi];
        RcFuncStack *st = &s->funcs[fi];
        uint32_t nslots = (uint32_t)fv->slots.n;
        if (st->slot == UINT32_MAX) { // nothing is followed: what it reads as entered, and after its calls
            (void)gives(s, fi, fv->after_reads, NULL);
            for (size_t t = 0; t < fv->slots.n; ++t)
                if (fv->entry_reads[t / 64] >> (t % 64) & 1 && !fv->slots.slots[t].flag && !fv->slots.slots[t].shared)
                    add(st->takes, fv->slots.slots[t].offset), add(st->takes_high, fv->slots.slots[t].offset), use(st->takes_bits, fv->slots.slots[t].offset, ~UINT64_C(0));
            continue;
        }
        // Arguments on the stack: loads above where the stack pointer is at the return.
        for (size_t i = 0; i < f->nblocks && st->returns.kind == RC_SP_PLUS; ++i) {
            const IrBlock *b = f->blocks[i];
            for (uint32_t k = 0; k < b->nops; ++k) {
                const IrOp *op = &b->ops[k];
                // One of more than 8 bytes (a long double, into the state for a helper) is several.
                int64_t bytes = op->op == IR_LOAD ? ir_type_bytes((IrType)op->ty) : op->op == IR_LOAD_STATE ? ir_state_span_bytes(op->imm) : 0;
                RcSp at = bytes && ssa->live[ssa->base[i] + k] ? st->of[ssa->base[i] + op->a] : not_sp;
                if (at.kind != RC_SP_PLUS || at.base != sp || at.plus < st->returns.plus) continue;
                for (int64_t n = (at.plus - st->returns.plus) / 8; n < 64 && st->returns.plus + 8 * n < at.plus + bytes; ++n)
                    st->stack_takes |= UINT64_C(1) << n;
            }
        }
        (void)nslots;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t k = 0; k < p->nfuncs; ++k) changed |= stacked_on(s, p->order[k]);
    }
    // The uses of what a register held at entry, and what is handed on to a callee that takes it;
    // and what a function reads after a call, wanting some of it. Each depends on what the callees
    // take and the function gives: both grow together from nothing, so that a register one
    // function is only said to give because another is said to take it, and the other way round,
    // is neither.
    // First what the code says, to the end; then what a run saw (RcSource.depends) and what the
    // code makes of that: so that what is taken on the run's word alone is what the code would
    // never have found.
    for (s->asking = 0; s->asking < 2; ++s->asking)
        for (int changed = 1; changed;) {
            changed = 0;
            for (size_t k = 0; k < p->nfuncs; ++k) changed |= uses(s, p->order[k]);
            if (!changed) changed = handed_back(s);
        }
}

static void names(const IrGuest *g, const uint64_t *bits, size_t words, FILE *out) {
    int any = 0;
    for (uint32_t o = 0; o < words * 64 * 8 && o < g->state_size; o += 8)
        if (bit(bits, o) && g->slot_name && g->slot_name(o)) fprintf(out, " %s", g->slot_name(o)), any = 1;
    if (!any) fputs(" nothing", out);
}

void rc_stack_print(const RcStack *s, FILE *out) {
    const RcProgram *p = s->v->p;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncStack *st = &s->funcs[i];
        fprintf(out, "function %" PRIx64 ": returns with the stack pointer ", p->funcs[i]->entry);
        if (st->returns.kind == RC_SP_PLUS) fprintf(out, "%+" PRId64, st->returns.plus);
        else fputs(st->returns.kind == RC_SP_NOT ? "unknown" : "never", out);
        fputs("; takes", out);
        names(p->guest, st->takes, s->words, out);
        for (unsigned n = 0; n < 64; ++n)
            if (st->stack_takes >> n & 1) fprintf(out, " stack+%u", n * 8);
        fputs("; gives", out);
        names(p->guest, st->gives, s->words, out);
        int any = 0;
        for (size_t w = 0; w < s->words; ++w) any |= st->maybe[w] != 0;
        if (any) {
            fputs("; may use", out);
            names(p->guest, st->maybe, s->words, out);
        }
        if (st->rest) {
            fputs("; a variable number of arguments, in", out);
            names(p->guest, st->rest, s->words, out);
        }
        if (st->again) fputs("; may be gone back to where it returned", out);
        fputs("; keeps", out);
        uint64_t kept[8] = {0}; // of the registers some function of the program does not keep
        for (size_t w = 0; w < s->words && w < 8; ++w) {
            uint64_t all = ~UINT64_C(0);
            for (size_t k = 0; k < p->nfuncs; ++k) all &= s->funcs[k].keeps[w];
            kept[w] = st->keeps[w] & ~all;
        }
        names(p->guest, kept, s->words < 8 ? s->words : 8, out);
        if (st->probed) {
            fprintf(out, "; %" PRIu32 " calls asked: seen to use", st->probed);
            names(p->guest, st->seen, s->words, out);
        }
        any = 0;
        for (size_t w = 0; w < s->words; ++w) any |= st->by_run[w] != 0;
        if (any) {
            fputs(", on that alone", out);
            names(p->guest, st->by_run, s->words, out);
        }
        fputs("\n", out);
    }
}

// Whether the function's code alone says it takes the register.
static int by_code(const RcFuncStack *st, uint32_t offset) { return bit(st->takes, offset) && !(st->by_run && bit(st->by_run, offset)); }

int64_t rc_stack_words(const RcStack *s, size_t fi) {
    const RcFuncStack *st = &s->funcs[fi];
    const RcSp *returns = st->returns.kind == RC_SP_PLUS ? &st->returns : &s->guess; // one that never returns
    return st->rest && returns->kind == RC_SP_PLUS ? returns->plus : 0;
}

// A function that leaves by a jump to one with a variable number of arguments (stack.h): 1 when it
// has the registers after the named ones of that one that it was entered with itself.
// Whether some function that `fi` is left to takes the register by its own code: then `fi`, which
// does not name the register, takes it as a named argument too.
static int left_to_one_naming(const RcStack *s, size_t fi, uint32_t offset) {
    size_t site = 0;
    for (size_t i = 0; i < s->v->p->funcs[fi]->nblocks; ++i) {
        RcLeave leave;
        if (!rc_stack_leave(s, fi, i, &site, &leave) || leave.call || leave.callee == RC_NO_FUNC) continue;
        if (!rc_stack_rest(s, leave.callee, offset) && by_code(&s->funcs[leave.callee], offset)) return 1;
    }
    return 0;
}

// Whether the value w of the register at `offset` is one a result may be: computed, or the result of
// what was called last (`answers`: of the functions, those whose every return leaves one there).
static int answer(const RcStack *s, size_t fi, RcValue w, uint32_t offset, const uint8_t *answers, int depth) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    RcValue nops = ssa->base[f->nblocks];
    if (w == RC_NO_VALUE || depth > 8) return 0;
    if (w < nops) return 1;
    const RcDef *d = &ssa->defs[w - nops];
    if (d->kind == RC_DEF_ENTRY) return 0;
    for (uint32_t n = 0; d->kind == RC_DEF_PHI && n < d->nargs; ++n)
        if (ssa->phi_args[d->args + n] != w && !answer(s, fi, ssa->phi_args[d->args + n], offset, answers, depth + 1)) return 0;
    for (size_t site = 0; d->kind == RC_DEF_AFTER && d->after == RC_AFTER_CALL && site < f->ncalls; ++site) {
        uint32_t to = f->calls[site].block == d->block ? callee_of(s, fi, site) : RC_NO_FUNC;
        if (to != RC_NO_FUNC && s->funcs[to].returns.kind != RC_SP_UNSEEN && !bit(s->funcs[to].gives, offset) && !answers[to]) return 0;
    }
    return 1;
}

// Functions nobody was seen to call (what calls them has their address) may give a result nobody is
// seen to read: where every return leaves one in the register results come in, it is given.
// 1 when somebody's gives grew, -1 without memory.
static int answers(RcStack *s, uint32_t offset) {
    const RcProgram *p = s->v->p;
    uint8_t *known = calloc(2 * p->nfuncs + 1, 1), *yes = known ? known + p->nfuncs : NULL;
    int grew = 0;
    if (!known) return -1;
    for (size_t e = 0; e < p->ncalls; ++e)
        if (p->calls[e].callee != RC_NO_FUNC) known[p->calls[e].callee] = 1;
    for (size_t e = 0; e < p->njumps; ++e)
        if (p->jumps[e].callee != RC_NO_FUNC) known[p->jumps[e].callee] = 1;
    for (int more = 1; more;) {
        more = 0;
        for (size_t fi = 0; fi < p->nfuncs; ++fi) {
            const RcFuncValues *fv = &s->v->funcs[fi];
            const RcFuncStack *st = &s->funcs[fi];
            size_t site = 0, leaves = 0, q = 0;
            int all = 1;
            RcLeave leave;
            while (q < fv->slots.n && (fv->slots.slots[q].offset != offset || fv->slots.slots[q].bytes != 8 || fv->slots.slots[q].v128)) q++;
            if (yes[fi] || st->slot == UINT32_MAX) continue;
            for (size_t i = 0; all && i < p->funcs[fi]->nblocks; ++i) {
                if (!rc_stack_leave(s, fi, i, &site, &leave) || leave.call || leave.syscall || !reached(st, i)) continue;
                if (leave.callee != RC_NO_FUNC && s->funcs[leave.callee].returns.kind == RC_SP_UNSEEN) continue;
                leaves++;
                if (leave.callee != RC_NO_FUNC) all = bit(s->funcs[leave.callee].gives, offset) || yes[leave.callee];
                else if (leave.callers) all = q < fv->slots.n && answer(s, fi, st->pre[i * fv->slots.n + q], offset, yes, 0);
            }
            if (all && leaves) yes[fi] = 1, more = 1;
        }
    }
    for (size_t fi = 0; fi < p->nfuncs; ++fi)
        if (yes[fi] && !known[fi]) grew |= add(s->funcs[fi].gives, offset) | use(s->funcs[fi].gives_bits, offset, ~UINT64_C(0));
    free(known);
    return grew;
}

// Whether the function stores the address it returns to outside its frame.
static int keeps_return(const RcStack *s, size_t fi) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    const RcFuncStack *st = &s->funcs[fi];
    for (size_t i = 0; st->returns.kind == RC_SP_PLUS && i < f->nblocks; ++i)
        for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
            const IrOp *op = &f->blocks[i]->ops[k];
            if (op->op != IR_STORE || op->sty != IR_I64 || rc_sp_frame(s, st->of[ssa->base[i] + op->a])) continue;
            const IrOp *from = &f->blocks[i]->ops[op->b];
            RcValue w = from->op == IR_GET ? ssa->reach[ssa->base[i] + op->b] : ssa->base[i] + op->b;
            for (size_t b = 0; w != RC_NO_VALUE && w < ssa->base[f->nblocks] && b < f->nblocks; ++b) {
                if (w < ssa->base[b] || w >= ssa->base[b] + f->blocks[b]->nops) continue;
                const IrOp *at = &f->blocks[b]->ops[w - ssa->base[b]];
                if (at->op == IR_PUT) at = &f->blocks[b]->ops[at->a];
                RcSp x = at->op == IR_LOAD && at->ty == IR_I64 ? st->of[ssa->base[b] + at->a] : not_sp;
                if (x.kind == RC_SP_PLUS && rc_sp_frame(s, x) && x.plus == 0) return 1;
            }
        }
    return 0;
}

// How many arguments the system call that ends the block reads: what the runs saw made there, and
// of the numbers the code puts there itself what the kernel says; all there are where it is made
// for a caller who says the number. Negative: nobody says.
static int syscall_number_reads(const RcStack *s, size_t fi, RcValue w, RcValue second, int depth) {
    const IrOp *op = constant_of(s, fi, w), *other = constant_of(s, fi, second);
    RcValue nops = s->v->funcs[fi].ssa.base[s->v->p->funcs[fi]->nblocks];
    if (op) return s->run->syscall_reads ? s->run->syscall_reads(s->run->ctx, op->imm, other ? &other->imm : NULL) : -1;
    if (w == RC_NO_VALUE || w < nops || depth > 8) return -1;
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    const RcDef *d = &ssa->defs[w - nops];
    if (d->kind == RC_DEF_ENTRY) return (int)s->v->p->guest->syscall_argument_count;
    int most = -1;
    for (uint32_t n = 0; d->kind == RC_DEF_PHI && n < d->nargs; ++n) {
        int reads = ssa->phi_args[d->args + n] == w ? -1 : syscall_number_reads(s, fi, ssa->phi_args[d->args + n], second, depth + 1);
        most = reads > most ? reads : most;
    }
    return most;
}
static int syscall_reads(const RcStack *s, size_t fi, size_t block) {
    const RcSlots *slots = &s->v->funcs[fi].slots;
    const IrGuest *g = s->v->p->guest;
    int seen = s->run->syscall_arguments(s->run->ctx, s->v->p->funcs[fi]->blocks[block]->pc);
    RcValue number = RC_NO_VALUE, second = RC_NO_VALUE;
    for (size_t t = 0; t < slots->n; ++t) {
        if (slots->slots[t].bytes != 8 || slots->slots[t].v128) continue;
        if (slots->slots[t].offset == g->syscall_number_offset) number = s->funcs[fi].pre[block * slots->n + t];
        if (g->syscall_argument_count > 1 && slots->slots[t].offset == g->syscall_argument_offsets[1]) second = s->funcs[fi].pre[block * slots->n + t];
    }
    int said = syscall_number_reads(s, fi, number, second, 0);
    return said > seen ? said : seen;
}

// What the function hands on, as it was entered with it, among the arguments after the named ones
// of a function with a variable number of them: each register up to the last it put something in
// itself for that call (they come one after another) is one of its own arguments, and so is one
// whose value it put in another. 1 when its takes grew.
static int hands_to_rest(RcStack *s, size_t fi) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSlots *slots = &s->v->funcs[fi].slots;
    RcFuncStack *st = &s->funcs[fi];
    size_t site = 0;
    int grew = 0;
    RcLeave leave;
    if (st->slot == UINT32_MAX) return 0;
    for (size_t i = 0; i < f->nblocks; ++i) {
        if (!rc_stack_leave(s, fi, i, &site, &leave) || leave.callee == RC_NO_FUNC || !s->funcs[leave.callee].rest || !reached(st, i)) continue;
        uint32_t own = UINT32_MAX; // entered with, and not yet followed by one put there
        for (size_t at = 0, held = 0; at < s->passing; ++at) {
            uint32_t o = s->order[at];
            size_t q = 0;
            if (!bit(s->funcs[leave.callee].rest, o)) continue;
            while (q < slots->n && (slots->slots[q].offset != o || slots->slots[q].bytes != 8 || slots->slots[q].v128)) q++;
            if (q == slots->n || (st->rest && bit(st->rest, o))) break;
            RcValue w = st->pre[i * slots->n + q], nops = s->v->funcs[fi].ssa.base[f->nblocks];
            RcSp x = w == RC_NO_VALUE ? not_sp : st->of[w];
            int entry = w != RC_NO_VALUE && w >= nops && s->v->funcs[fi].ssa.defs[w - nops].kind == RC_DEF_ENTRY && !bit(st->takes, o);
            if (entry) {
                if (held++) break; // (two in a row: what is there is anybody's guess)
                own = o;
                continue;
            }
            if (!fresh(s, fi, w, 0, 0)) break;
            if (own != UINT32_MAX) grew |= add(st->takes, own) | use(st->takes_bits, own, ~UINT64_C(0));
            own = UINT32_MAX, held = 0;
            if (x.kind == RC_SP_PLUS && x.base != s->v->p->guest->stack_offsets[0] && !bit(s->ambient, x.base) && !bit(s->guess_keeps, x.base))
                grew |= add(st->takes, x.base) | use(st->takes_bits, x.base, ~UINT64_C(0));
        }
    }
    return grew;
}

static int hands_rest_on(RcStack *s, size_t fi) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcFuncValues *fv = &s->v->funcs[fi];
    RcFuncStack *st = &s->funcs[fi];
    size_t site = 0, named = 0;
    for (size_t at = 0; at < s->passing; ++at) named += bit(st->takes, s->order[at]);
    if (st->rest || !named) return 0;
    for (size_t i = 0; i < f->nblocks; ++i) {
        RcLeave leave;
        if (!rc_stack_leave(s, fi, i, &site, &leave) || leave.call || leave.callee == RC_NO_FUNC || !s->funcs[leave.callee].rest) continue;
        for (size_t at = 0; at < s->passing; ++at) {
            uint32_t o = s->order[at];
            size_t q = 0;
            while (q < fv->slots.n && fv->slots.slots[q].offset != o) q++;
            RcValue w = q < fv->slots.n ? st->pre[i * fv->slots.n + q] : RC_NO_VALUE;
            if (!rc_stack_rest(s, leave.callee, o)) continue;
            // One it does not name it takes for the callee alone, which takes it as one of the rest.
            if (q == fv->slots.n ? left_to_one_naming(s, fi, o) : by_code(st, o)) continue;
            if (q == fv->slots.n ? f->ncalls != 0 // it does not name the register: only a callee may have changed it
                                 : w == RC_NO_VALUE || st->of[w].kind != RC_SP_PLUS || st->of[w].base != o || st->of[w].plus) continue;
            if (!st->rest && !(st->rest = calloc(s->words, sizeof *st->rest))) return -1;
            add(st->rest, o);
        }
    }
    return st->rest != NULL;
}

// Where the function keeps the register at `offset` as it was entered with it (`saved`), from its
// stack pointer then. 0 when it does.
static int kept_at(const RcStack *s, size_t fi, uint32_t offset, int64_t *at) {
    const RcFunc *f = s->v->p->funcs[fi];
    const RcSsa *ssa = &s->v->funcs[fi].ssa;
    const RcFuncStack *st = &s->funcs[fi];
    uint32_t sp = s->v->p->guest->stack_offsets[0];
    for (size_t i = 0; bit(st->saved, offset) && i < f->nblocks; ++i)
        for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
            const IrOp *op = &f->blocks[i]->ops[k];
            if (op->op != IR_STORE || op->sty != IR_I64) continue;
            RcSp to = st->of[ssa->base[i] + op->a], x = st->of[ssa->base[i] + op->b];
            if (to.kind == RC_SP_PLUS && to.base == sp && x.kind == RC_SP_PLUS && x.base == offset && !x.plus) return *at = to.plus, 0;
        }
    return -1;
}
// A function with a variable number of arguments walks them one after another where it keeps them:
// the order of their places is the order arguments are passed in. Of the one that keeps the most.
static void order_as_kept(RcStack *s) {
    size_t most = 1, who = 0;
    int64_t at, other;
    for (size_t i = 0; i < s->v->p->nfuncs; ++i) {
        size_t n = 0;
        for (size_t k = 0; s->funcs[i].above && k < s->passing; ++k) n += !kept_at(s, i, s->order[k], &at);
        if (n > most) most = n, who = i;
    }
    for (size_t k = 0; most > 1 && k < s->passing; ++k) // those it keeps change places among themselves
        for (size_t j = k + 1; !kept_at(s, who, s->order[k], &at) && j < s->passing; ++j)
            if (!kept_at(s, who, s->order[j], &other) && other < at) {
                uint32_t o = s->order[k];
                s->order[k] = s->order[j], s->order[j] = o, at = other;
            }
}

int rc_stack_build(RcStack *s, const RcValues *v, const RcSource *run) {
    const RcProgram *p = v->p;
    memset(s, 0, sizeof *s);
    s->v = v;
    s->run = run && run->depends ? run : NULL;
    s->words = p->guest->state_size / 8 / 64 + 1;
    s->funcs = calloc(p->nfuncs ? p->nfuncs : 1, sizeof *s->funcs);
    s->guess_keeps = calloc(s->words, sizeof *s->guess_keeps);
    s->registers = calloc(s->words ? s->words : 1, sizeof *s->registers);
    for (size_t i = 0; s->registers && i < v->p->nfuncs; ++i)
        for (size_t k = 0; k < v->funcs[i].slots.n; ++k) {
            const RcSlot *slot = &v->funcs[i].slots.slots[k];
            if (slot->local && slot->bytes == 8 && !slot->v128 && !slot->flag) add(s->registers, slot->offset);
        }
    s->every = malloc((s->words ? s->words : 1) * sizeof *s->every);
    if (s->every) memset(s->every, 0xff, s->words * sizeof *s->every);
    s->ambient = calloc(s->words, sizeof *s->ambient);
    s->results = calloc(s->words, sizeof *s->results);
    if (!s->funcs || !s->guess_keeps || !s->ambient || !s->results || !s->every || !s->registers) return rc_stack_destroy(s), -1;
    const IrGuest *g = p->guest;
    if (g->syscall_argument_count && run && run->syscall_arguments) {
        s->syscall_wants = calloc((g->syscall_argument_count + 1u) * s->words, sizeof *s->syscall_wants);
        if (!s->syscall_wants) return rc_stack_destroy(s), -1;
        for (unsigned n = 0; n <= g->syscall_argument_count; ++n) {
            uint64_t *wants = s->syscall_wants + n * s->words;
            add(wants, g->syscall_number_offset);
            for (unsigned k = 0; k < n; ++k) add(wants, g->syscall_argument_offsets[k]);
        }
    }
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *fv = &v->funcs[i];
        const RcFunc *f = p->funcs[i];
        const RcSsa *ssa = &fv->ssa;
        RcFuncStack *st = &s->funcs[i];
        uint32_t nops = ssa->base[f->nblocks], nslots = (uint32_t)fv->slots.n;
        size_t nvalues = nops + ssa->ndefs, nblocks = f->nblocks;
        st->slot = UINT32_MAX;
        for (size_t t = 0; p->guest->stack_offset_count && t < fv->slots.n; ++t)
            if (fv->slots.slots[t].local && fv->slots.slots[t].bytes == 8 && fv->slots.slots[t].offset == p->guest->stack_offsets[0])
                st->slot = (uint32_t)t;
        st->of = calloc(nvalues ? nvalues : 1, sizeof *st->of);
        st->in = calloc(nblocks ? nblocks : 1, sizeof *st->in);
        st->end = calloc(nblocks ? nblocks : 1, sizeof *st->end);
        st->pre = malloc((nblocks && nslots ? nblocks * nslots : 1) * sizeof *st->pre);
        st->keeps = calloc(s->words, sizeof *st->keeps);
        st->takes = calloc(s->words, sizeof *st->takes);
        st->gives = calloc(s->words, sizeof *st->gives);
        st->takes_high = calloc(s->words, sizeof *st->takes_high);
        st->gives_high = calloc(s->words, sizeof *st->gives_high);
        st->takes_bits = calloc(s->words * 64, sizeof *st->takes_bits);
        st->gives_bits = calloc(s->words * 64, sizeof *st->gives_bits);
        st->through = calloc(s->words, sizeof *st->through);
        st->maybe = calloc(s->words, sizeof *st->maybe);
        st->seen = calloc(s->words, sizeof *st->seen);
        st->by_run = calloc(s->words, sizeof *st->by_run);
        st->saved = calloc(s->words, sizeof *st->saved);
        st->stored = calloc(s->words, sizeof *st->stored);
        st->placed = calloc(s->words, sizeof *st->placed);
        st->probed = s->run ? (uint32_t)s->run->depends(s->run->ctx, f->entry, 0, RC_ON_CALLS) : 0;
        if (!st->of || !st->in || !st->end || !st->pre || !st->keeps || !st->takes || !st->gives || !st->takes_high || !st->gives_high || !st->takes_bits || !st->gives_bits || !st->through || !st->maybe || !st->seen || !st->by_run || !st->saved || !st->stored || !st->placed) return rc_stack_destroy(s), -1;
        // Each slot's writer where a block ends, before what its terminator does.
        for (size_t b = 0; b < nblocks; ++b) {
            RcValue *cur = st->pre + b * nslots;
            memcpy(cur, ssa->in + b * nslots, nslots * sizeof *cur);
            for (uint32_t k = 0; k < f->blocks[b]->nops; ++k) {
                const IrOp *op = &f->blocks[b]->ops[k];
                const RcSlot *slot = op->op == IR_PUT ? rc_slots_of(&fv->slots, op) : NULL;
                if (slot) cur[slot - fv->slots.slots] = ssa->base[b] + k;
            }
        }
        for (size_t d = 0; d < ssa->ndefs; ++d) { // an operation that writes the state on its own: in order
            const RcDef *def = &ssa->defs[d];
            if (def->kind != RC_DEF_AFTER || def->after != RC_AFTER_HELPER) continue;
            RcValue *cur = &st->pre[def->block * nslots + def->slot];
            // unless a later PUT of the slot in the block is its writer
            if (*cur != RC_NO_VALUE && *cur >= nops && ssa->defs[*cur - nops].kind == RC_DEF_AFTER &&
                ssa->defs[*cur - nops].block == def->block && ssa->defs[*cur - nops].op > def->op)
                continue;
            if (*cur == RC_NO_VALUE || *cur >= nops || *cur < ssa->base[def->block] + def->op) *cur = nops + (RcValue)d;
        }
        for (size_t b = 0; s->syscall_wants && b < nblocks; ++b) {
            int n = f->blocks[b]->term.kind == IR_TERM_SYSCALL ? syscall_reads(s, i, b) : -1;
            if (n < 0) continue;
            if (!st->syscalls && !(st->syscalls = calloc(nblocks, 1))) return rc_stack_destroy(s), -1;
            st->syscalls[b] = (uint8_t)(1 + (n < g->syscall_argument_count ? n : g->syscall_argument_count));
        }
    }
    // First with nothing taken of unknown callees; then with what the functions with a known result do.
    s->guess = not_sp;
    program(s);
    // The stack pointer: what nine in ten move it by, as with the registers (one function written in
    // assembly that leaves it elsewhere is no other convention). What is only guessed to be a function
    // has no say in either.
    // A register: kept by an unknown callee when
    // nine in ten of the functions that write it keep it all the same (one that jumps out of its
    // callers, or is written in assembly, keeps less than the program's convention has). A
    // function that never writes a register says nothing of it: that it comes back unchanged is
    // no sign that anybody takes care to keep it.
    RcSp agreed = not_sp;
    size_t known = 0, alike = 0;
    for (size_t i = 0, lead = 0; i < p->nfuncs; ++i) { // the one that more than half have, if any does
        const RcSp *r = &s->funcs[i].returns;
        if (r->kind != RC_SP_PLUS || p->funcs[i]->guessed) continue;
        known++;
        if (!lead) agreed = *r, lead = 1;
        else if (r->base == agreed.base && r->plus == agreed.plus) lead++;
        else lead--;
    }
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcSp *r = &s->funcs[i].returns;
        alike += !p->funcs[i]->guessed && r->kind == RC_SP_PLUS && r->base == agreed.base && r->plus == agreed.plus;
    }
    if (alike * 10 < known * 9) agreed = not_sp;
    size_t bits = s->words * 64;
    uint32_t *votes = calloc(2 * bits, sizeof *votes), *writes = votes ? votes + bits : NULL;
    uint64_t *written = calloc(s->words, sizeof *written);
    if (!votes || !written) return free(votes), free(written), rc_stack_destroy(s), -1;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        if (s->funcs[i].returns.kind != RC_SP_PLUS || p->funcs[i]->guessed) continue;
        const RcFunc *f = p->funcs[i];
        memset(written, 0, s->words * sizeof *written);
        for (size_t k = 0; k < f->nblocks; ++k)
            for (uint32_t n = 0; n < f->blocks[k]->nops; ++n) {
                const IrOp *op = &f->blocks[k]->ops[n];
                const RcSlot *slot = op->op == IR_PUT ? rc_slots_of(&v->funcs[i].slots, op) : NULL;
                for (uint32_t o = slot ? slot->offset / 8 : 1; slot && o <= (slot->offset + slot->bytes - 1) / 8 && o < bits; ++o)
                    written[o / 64] |= UINT64_C(1) << (o % 64);
            }
        for (size_t b = 0; b < bits; ++b) {
            writes[b] += written[b / 64] >> (b % 64) & 1;
            votes[b] += written[b / 64] >> (b % 64) & s->funcs[i].keeps[b / 64] >> (b % 64) & 1;
        }
    }
    if (agreed.kind == RC_SP_PLUS) {
        for (size_t b = 0; b < bits; ++b)
            if (writes[b] && votes[b] * 10 >= writes[b] * 9) s->guess_keeps[b / 64] |= UINT64_C(1) << (b % 64);
        s->guess = agreed;
        program(s);
    }
    free(votes), free(written);
    passes(s);
    {   // The register most functions give their result in, and who else gives one there.
        uint32_t result = 0;
        size_t most = 0;
        for (uint32_t o = 0; o < 64 * 8 * s->words; o += 8) {
            size_t given = 0;
            for (size_t i = 0; i < p->nfuncs; ++i) given += bit(s->funcs[i].gives, o) != 0;
            if (given > most) most = given, result = o;
        }
        int grew = most ? answers(s, result) : 0;
        if (grew < 0) return rc_stack_destroy(s), -1;
        if (grew) passes(s);
    }
    // The order arguments are read in (stack.h).
    s->norder = bits; // a bit a register: 8 bytes of the state
    uint32_t *taken = calloc(s->norder + 1, sizeof *taken);
    s->order = calloc(s->norder + 1, sizeof *s->order);
    if (!taken || !s->order) return free(taken), rc_stack_destroy(s), -1;
    for (size_t k = 0; k < s->norder; ++k) {
        uint32_t o = (uint32_t)(8 * k);
        if (o == p->guest->stack_offsets[0] || !bit(s->registers, o) || bit(s->guess_keeps, o) || bit(s->ambient, o)) continue;
        for (size_t i = 0; i < p->nfuncs; ++i) taken[k] += bit(s->funcs[i].takes, o);
    }
    for (size_t k = 0; k < s->norder; ++k) { // by how many take it, then by offset
        if (!taken[k]) continue;
        size_t at = s->passing++;
        while (at > 0 && taken[s->order[at - 1] / 8] < taken[k]) s->order[at] = s->order[at - 1], at--;
        s->order[at] = (uint32_t)(8 * k);
    }
    for (size_t k = 0, n = s->passing; k < s->norder; ++k)
        if (!taken[k]) s->order[n++] = (uint32_t)(8 * k);
    free(taken);
    order_as_kept(s);
    // The functions with a variable number of arguments (stack.h).
    for (size_t i = 0; i < p->nfuncs; ++i) {
        RcFuncStack *st = &s->funcs[i];
        size_t n = 0, named = 0;
        for (size_t at = 0; at < s->passing; ++at) {
            if (bit(st->saved, s->order[at])) n++;
            else named += bit(st->takes, s->order[at]);
        }
        if (!st->above || !n || !named) continue;
        if (!(st->rest = calloc(s->words, sizeof *st->rest))) return rc_stack_destroy(s), -1;
        for (size_t at = 0; at < s->passing; ++at)
            if (bit(st->saved, s->order[at]) || (bit(st->stored, s->order[at]) && !by_code(st, s->order[at]))) add(st->rest, s->order[at]);
    }
    for (int more = 1; more;) { // and those that leave by a jump to one
        more = 0;
        for (size_t i = 0; i < p->nfuncs; ++i) {
            int had = s->funcs[i].rest != NULL, r = hands_rest_on(s, i);
            if (r < 0) return rc_stack_destroy(s), -1;
            more |= r && !had;
        }
    }
    for (int more = 1; more;) {
        more = 0;
        for (size_t i = 0; i < p->nfuncs; ++i) more |= hands_to_rest(s, i);
        if (more) passes(s);
    }
    for (size_t i = 0; i < p->nfuncs; ++i) {
        s->funcs[i].again = (uint8_t)keeps_return(s, i);
        if (!s->funcs[i].rest) s->funcs[i].nrest_vectors = 0;
        if (rc_stack_words(s, i)) s->funcs[i].stack_takes = 0;
        for (size_t w = 0; w < s->words; ++w) s->results[w] |= s->funcs[i].gives[w];
    }
    return 0;
}

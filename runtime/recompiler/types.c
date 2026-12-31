#include "recompiler/types.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "recompiler/bits.h"

void rc_types_destroy(RcTypes *t) {
    for (size_t i = 0; t->funcs && i < t->s->v->p->nfuncs; ++i) free(t->funcs[i].want), free(t->funcs[i].address), free(t->funcs[i].is_signed), free(t->funcs[i].never);
    free(t->funcs);
    *t = (RcTypes){0};
}

static uint64_t hand(void *ctx, size_t fi, const RcLeave *leave, const RcSlot *slot) {
    const RcTypes *t = ctx;
    if (slot->bytes != 8 || slot->v128) return ~UINT64_C(0);
    if (leave->unknown) { // somebody unknown reads what the program's functions pass each other, and nothing else
        for (size_t at = 0; at < t->s->passing; ++at)
            if (t->s->order[at] == slot->offset) return ~UINT64_C(0);
        return 0;
    }
    if (leave->callers) return slot->offset == t->result ? t->funcs[fi].gives_want : ~UINT64_C(0);
    if (leave->callee == RC_NO_FUNC || !rc_stack_bit(t->s->funcs[leave->callee].takes, slot->offset)) return ~UINT64_C(0);
    return t->funcs[leave->callee].want[slot->offset / 8];
}

// The value of block `block`'s operand v, or RC_NO_VALUE.
static RcValue operand(const RcSsa *ssa, size_t block, IrValue v) { return v == IR_NONE ? RC_NO_VALUE : ssa->base[block] + v; }

static int mark(uint8_t *flags, RcValue v) {
    if (v == RC_NO_VALUE || flags[v]) return 0;
    flags[v] = 1;
    return 1;
}

// Whether the operation makes what counts elements and is no address: something extended from
// fewer bits, shifted or multiplied.
static int counts(const IrOp *op) { return op->op == IR_ZEXT || op->op == IR_SEXT || op->op == IR_SHL || op->op == IR_MUL; }

// One function, given what the others are said to be so far. 1 when what it says changed.
static int function(RcTypes *t, size_t fi, uint64_t *bits, uint8_t *address, uint8_t *sign) {
    const RcStack *s = t->s;
    const RcProgram *p = s->v->p;
    const RcFuncValues *fv = &s->v->funcs[fi];
    const RcSsa *ssa = &fv->ssa;
    const RcFunc *f = p->funcs[fi];
    const RcFuncStack *st = &s->funcs[fi];
    RcFuncTypes *ft = &t->funcs[fi];
    uint32_t nops = ssa->base[f->nblocks], nslots = (uint32_t)fv->slots.n;
    size_t nvalues = nops + ssa->ndefs;
    int changed = 0;
    if (st->slot == UINT32_MAX || ssa->failed) { // not followed: everything is read
        for (size_t r = 0; r < t->nreg; ++r) changed |= ft->want[r] != ~UINT64_C(0), ft->want[r] = ~UINT64_C(0);
        return changed;
    }
    memset(bits, 0, nvalues * sizeof *bits);
    memset(address, 0, nvalues);
    memset(sign, 0, nvalues);
    rc_stack_wants_by(s, fi, bits, hand, t);
    // Seeds: the address of an access; what a sign extension extends; what a leave hands to
    // somebody who uses it as an address.
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            if (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_ATOMIC_RMW || op->op == IR_CMPXCHG) mark(address, operand(ssa, i, op->a));
            if (op->op == IR_SEXT && op->a != IR_NONE) {
                const IrOp *a = &b->ops[op->a];
                mark(sign, operand(ssa, i, a->op == IR_TRUNC ? a->a : op->a));
            }
        }
    }
    size_t site = 0;
    RcLeave leave;
    for (size_t i = 0; i < f->nblocks; ++i) {
        if (!rc_stack_leave(s, fi, i, &site, &leave)) continue;
        for (size_t q = 0; q < nslots; ++q) {
            const RcSlot *slot = &fv->slots.slots[q];
            RcValue w = st->pre[i * nslots + q];
            if (w == RC_NO_VALUE || slot->bytes != 8 || slot->v128 || !rc_stack_hands(s, &leave, slot)) continue;
            if (leave.callers && slot->offset == t->result && ft->gives_address && !ft->gives_never) mark(address, w);
            if (leave.callee != RC_NO_FUNC && rc_stack_bit(s->funcs[leave.callee].takes, slot->offset)) {
                if (t->funcs[leave.callee].address[slot->offset / 8] && !t->funcs[leave.callee].never[slot->offset / 8]) mark(address, w);
                if (t->funcs[leave.callee].is_signed[slot->offset / 8]) mark(sign, w);
            }
        }
    }
    // Back to where the values come from.
    for (int more = 1; more;) {
        more = 0;
        for (size_t i = f->nblocks; i-- > 0;) {
            const IrBlock *b = f->blocks[i];
            for (uint32_t k = b->nops; k-- > 0;) {
                const IrOp *op = &b->ops[k];
                RcValue v = ssa->base[i] + k;
                if (!address[v] && !sign[v]) continue;
                uint8_t *both[2] = {address, sign};
                for (int n = 0; n < 2; ++n) {
                    uint8_t *flags = both[n];
                    if (!flags[v]) continue;
                    if (op->op == IR_GET && ssa->reach[v] != RC_NO_VALUE) more |= mark(flags, ssa->reach[v]);
                    if (op->op == IR_PUT && rc_slots_of(&fv->slots, op)) more |= mark(flags, operand(ssa, i, op->a));
                    if (n || op->ty != IR_I64 || (op->op != IR_ADD && op->op != IR_SUB) || op->a == IR_NONE || op->b == IR_NONE) continue;
                    // What is added to where something of the program's is counts from there.
                    if (op->op == IR_ADD && ((ir_is_plain_const(&b->ops[op->b]) && rc_program_address(p, b->ops[op->b].imm)) ||
                                             (ir_is_plain_const(&b->ops[op->a]) && rc_program_address(p, b->ops[op->a].imm)))) continue;
                    if (ir_is_plain_const(&b->ops[op->b])) more |= mark(flags, operand(ssa, i, op->a));
                    else if (op->op == IR_ADD && ir_is_plain_const(&b->ops[op->a])) more |= mark(flags, operand(ssa, i, op->b));
                    else if (op->op == IR_ADD && counts(&b->ops[op->b]) != counts(&b->ops[op->a])) // an address and what counts from it
                        more |= mark(flags, operand(ssa, i, counts(&b->ops[op->b]) ? op->a : op->b));
                }
            }
        }
        for (size_t d = ssa->ndefs; d-- > 0;) {
            const RcDef *def = &ssa->defs[d];
            RcValue v = nops + (uint32_t)d;
            uint8_t *both[2] = {address, sign};
            for (int n = 0; n < 2; ++n) {
                if (!both[n][v]) continue;
                if (def->kind == RC_DEF_PHI)
                    for (uint32_t a = 0; a < def->nargs; ++a) more |= mark(both[n], ssa->phi_args[def->args + a]);
                if (def->kind == RC_DEF_AFTER && rc_stack_carried(s, fi, def)) more |= mark(both[n], st->pre[def->block * nslots + def->slot]);
            }
        }
    }
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcSlot *slot = &fv->slots.slots[ssa->defs[d].slot];
        if (ssa->defs[d].kind == RC_DEF_ENTRY && slot->bytes == 8 && !slot->v128 && slot->local && sign[nops + d] && !ft->is_signed[slot->offset / 8])
            ft->is_signed[slot->offset / 8] = 1, changed = 1;
    }
    // Whether the result is 32 bits extended at every return: `sign` is free by now and holds, of
    // each value, that its upper half is zero (taken so of a value that waits for itself).
    memset(sign, 1, nvalues);
    for (int more = 1; more;) {
        more = 0;
        for (size_t i = 0; i < f->nblocks; ++i) {
            const IrBlock *b = f->blocks[i];
            for (uint32_t k = 0; k < b->nops; ++k) {
                const IrOp *op = &b->ops[k];
                RcValue v = ssa->base[i] + k;
                int z = 0;
                if (op->op == IR_CONST) z = ir_is_plain_const(op) && op->imm <= UINT32_MAX;
                else if (op->op == IR_ZEXT) z = op->sty == IR_I8 || op->sty == IR_I16 || op->sty == IR_I32;
                else if (op->op == IR_GET) z = ssa->reach[v] != RC_NO_VALUE && sign[ssa->reach[v]];
                else if (op->op == IR_PUT) z = rc_slots_of(&fv->slots, op) && op->a != IR_NONE && sign[ssa->base[i] + op->a];
                else if (op->ty != IR_I64) z = op->ty == IR_I8 || op->ty == IR_I16 || op->ty == IR_I32;
                else if (op->op == IR_AND) z = (op->a != IR_NONE && sign[ssa->base[i] + op->a]) || (op->b != IR_NONE && sign[ssa->base[i] + op->b]);
                if (sign[v] && !z) sign[v] = 0, more = 1;
            }
        }
        for (size_t d = 0; d < ssa->ndefs; ++d) {
            const RcDef *def = &ssa->defs[d];
            const RcSlot *slot = &fv->slots.slots[def->slot];
            RcValue v = nops + (uint32_t)d;
            int z = 0;
            if (def->kind == RC_DEF_PHI) {
                z = 1;
                for (uint32_t a = 0; a < def->nargs; ++a) z &= ssa->phi_args[def->args + a] != RC_NO_VALUE && sign[ssa->phi_args[def->args + a]];
            } else if (def->kind == RC_DEF_AFTER && rc_stack_carried(s, fi, def)) {
                RcValue before = st->pre[def->block * nslots + def->slot];
                z = before != RC_NO_VALUE && sign[before];
            } else if (def->kind == RC_DEF_AFTER && def->after == RC_AFTER_CALL && slot->offset == t->result) {
                for (size_t c = 0; c < f->ncalls; ++c) {
                    uint32_t callee = f->calls[c].block == def->block && !f->calls[c].indirect ? rc_program_func(p, f->calls[c].target) : RC_NO_FUNC;
                    if (callee != RC_NO_FUNC) z = t->funcs[callee].gives_narrow;
                }
            }
            if (sign[v] && !z) sign[v] = 0, more = 1;
        }
    }
    site = 0;
    int narrow = 1;
    for (size_t i = 0; i < f->nblocks; ++i) {
        if (!rc_stack_leave(s, fi, i, &site, &leave) || leave.call) continue;
        if (leave.callee != RC_NO_FUNC) narrow &= t->funcs[leave.callee].gives_narrow;
        else if (leave.unknown) narrow = 0;
        else
            for (size_t q = 0; q < nslots; ++q)
                if (fv->slots.slots[q].offset == t->result && fv->slots.slots[q].bytes == 8) narrow &= st->pre[i * nslots + q] != RC_NO_VALUE && sign[st->pre[i * nslots + q]];
    }
    if (ft->gives_narrow && !narrow) ft->gives_narrow = 0, changed = 1;
    // What it says of itself, and of the results of those it calls.
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        const RcSlot *slot = &fv->slots.slots[def->slot];
        RcValue v = nops + (uint32_t)d;
        if (slot->bytes != 8 || slot->v128 || !slot->local) continue;
        size_t r = slot->offset / 8;
        if (def->kind == RC_DEF_ENTRY) {
            if ((ft->want[r] | bits[v]) != ft->want[r]) ft->want[r] |= bits[v], changed = 1;
            if (address[v] && ft->never[r]) ft->never[r] = 2; // and the code uses it as one
            if (address[v] && !ft->address[r] && !ft->never[r]) ft->address[r] = 1, changed = 1;
        }
        if (def->kind != RC_DEF_AFTER || def->after != RC_AFTER_CALL || slot->offset != t->result) continue;
        for (size_t c = 0; c < f->ncalls; ++c) {
            const RcCall *call = &f->calls[c];
            if (call->block != def->block) continue;
            for (size_t k = 0; k < (call->indirect ? call->nseen : 1); ++k) {
                uint32_t callee = rc_program_func(p, call->indirect ? call->seen[k] : call->target);
                if (callee == RC_NO_FUNC) continue;
                RcFuncTypes *ct = &t->funcs[callee];
                if ((ct->gives_want | bits[v]) != ct->gives_want) ct->gives_want |= bits[v], changed = 1;
                if (address[v] && ct->gives_never) ct->gives_never = 2;
                if (address[v] && !ct->gives_address && !ct->gives_never) ct->gives_address = 1, changed = 1;
            }
        }
    }
    // A jump to another function gives its result to this one's callers.
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrTerm *term = &f->blocks[i]->term;
        if (term->kind != IR_TERM_JUMP || rc_func_block(f, term->pc)) continue;
        uint32_t callee = rc_program_func(p, term->pc);
        if (callee == RC_NO_FUNC) continue;
        RcFuncTypes *ct = &t->funcs[callee];
        if ((ct->gives_want | ft->gives_want) != ct->gives_want) ct->gives_want |= ft->gives_want, changed = 1;
        if (ft->gives_address && !ct->gives_address && !ct->gives_never) ct->gives_address = 1, changed = 1;
    }
    return changed;
}

int rc_types_build(RcTypes *t, const RcStack *s, const RcSource *source) {
    const RcProgram *p = s->v->p;
    *t = (RcTypes){.s = s, .nreg = s->words * 64, .result = UINT32_MAX};
    t->funcs = calloc(p->nfuncs ? p->nfuncs : 1, sizeof *t->funcs);
    if (!t->funcs) return -1;
    size_t most = 1;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        RcFuncTypes *ft = &t->funcs[i];
        const RcSsa *ssa = &s->v->funcs[i].ssa;
        ft->want = calloc(t->nreg, sizeof *ft->want);
        ft->address = calloc(t->nreg, 1);
        ft->is_signed = calloc(t->nreg, 1);
        ft->never = calloc(t->nreg, 1);
        if (!ft->want || !ft->address || !ft->is_signed || !ft->never) return rc_types_destroy(t), -1;
        if (!ssa->failed && ssa->base && ssa->base[p->funcs[i]->nblocks] + ssa->ndefs > most) most = ssa->base[p->funcs[i]->nblocks] + ssa->ndefs;
        for (uint32_t o = 0; o / 8 < t->nreg && t->result == UINT32_MAX; o += 8)
            if (rc_stack_bit(s->funcs[i].gives, o)) t->result = o;
    }
    // Who is called: a function nobody of the program is seen to call has callers that read all.
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFunc *f = p->funcs[i];
        for (size_t c = 0; c < f->ncalls; ++c)
            for (size_t k = 0; k < (f->calls[c].indirect ? f->calls[c].nseen : 1); ++k) {
                uint32_t callee = rc_program_func(p, f->calls[c].indirect ? f->calls[c].seen[k] : f->calls[c].target);
                if (callee != RC_NO_FUNC) t->funcs[callee].called = 1;
            }
        for (size_t b = 0; b < f->nblocks; ++b) {
            const IrTerm *term = &f->blocks[b]->term;
            uint32_t callee = term->kind == IR_TERM_JUMP && !rc_func_block(f, term->pc) ? rc_program_func(p, term->pc) : RC_NO_FUNC;
            if (callee != RC_NO_FUNC) t->funcs[callee].called = 1;
        }
    }
    for (size_t i = 0; i < p->nfuncs; ++i) {
        if (!t->funcs[i].called) t->funcs[i].gives_want = ~UINT64_C(0);
        t->funcs[i].gives_narrow = 1;
        if (!source || !source->not_address) continue;
        for (uint32_t o = 0; o / 8 < t->nreg; o += 8)
            if (rc_stack_bit(s->funcs[i].takes, o)) t->funcs[i].never[o / 8] = (uint8_t)(source->not_address(source->ctx, p->funcs[i]->entry, o, 0) != 0);
        if (t->result != UINT32_MAX) t->funcs[i].gives_never = (uint8_t)(source->not_address(source->ctx, p->funcs[i]->entry, t->result, 1) != 0);
    }
    uint64_t *bits = malloc(most * sizeof *bits);
    uint8_t *address = malloc(most), *sign = malloc(most);
    if (!bits || !address || !sign) return free(bits), free(address), free(sign), rc_types_destroy(t), -1;
    for (int changed = 1; changed;) {
        changed = 0;
        t->rounds++;
        for (size_t k = 0; k < p->nfuncs; ++k) changed |= function(t, p->order[k], bits, address, sign);
    }
    free(bits);
    free(address);
    free(sign);
    return 0;
}

static RcType type_of(uint64_t want, int address, int is_signed) {
    RcType ty = {.bits = !want ? 0 : want <= 0xff ? 8 : want <= 0xffff ? 16 : want <= 0xffffffffu ? 32 : 64};
    ty.address = address && ty.bits == 64;
    ty.is_signed = is_signed && ty.bits && ty.bits < 64;
    return ty;
}

RcType rc_types_takes(const RcTypes *t, size_t fi, uint32_t offset) {
    const RcFuncTypes *ft = &t->funcs[fi];
    return type_of(ft->want[offset / 8], ft->address[offset / 8], ft->is_signed[offset / 8]);
}

RcType rc_types_gives(const RcTypes *t, size_t fi) {
    const RcFuncTypes *ft = &t->funcs[fi];
    return type_of(ft->gives_narrow ? ft->gives_want & UINT32_MAX : ft->gives_want, ft->gives_address, 0);
}

const char *rc_type_name(RcType ty) {
    if (ty.address) return "ptr_t";
    switch (ty.bits) {
    case 8: return ty.is_signed ? "int8_t" : "uint8_t";
    case 16: return ty.is_signed ? "int16_t" : "uint16_t";
    case 32: return ty.is_signed ? "int32_t" : "uint32_t";
    default: return "uint64_t";
    }
}

void rc_types_print(const RcTypes *t, FILE *out) {
    const RcStack *s = t->s;
    const RcProgram *p = s->v->p;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncStack *fs = &s->funcs[i];
        fprintf(out, "function %" PRIx64 ": takes", p->funcs[i]->entry);
        int n = 0;
        for (size_t at = 0; at < s->norder; ++at) {
            uint32_t o = s->order[at];
            if (!rc_stack_bit(fs->takes, o)) continue;
            const char *reg = p->guest->slot_name ? p->guest->slot_name(o) : NULL;
            RcType ty = rc_types_takes(t, i, o);
            fprintf(out, " %s", reg ? reg : "state");
            if (ty.address) fputs(" an address", out);
            else if (!ty.bits) fputs(" unread", out);
            else fprintf(out, " %u bits%s", ty.bits, ty.is_signed ? " signed" : "");
            fputs(",", out), n++;
        }
        if (!n) fputs(" nothing", out);
        RcType g = rc_types_gives(t, i);
        if (t->result == UINT32_MAX || !rc_stack_bit(fs->gives, t->result)) fputs("; gives nothing", out);
        else if (g.address) fputs("; gives an address", out);
        else if (!g.bits) fputs("; gives what nobody reads", out);
        else fprintf(out, "; gives %u bits", g.bits);
        fprintf(out, "%s\n", t->funcs[i].called ? "" : "; nobody is seen to call it");
    }
}

#include "values.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

void rc_values_destroy(RcValues *v) {
    for (size_t i = 0; v->funcs && i < v->p->nfuncs; ++i) {
        RcFuncValues *f = &v->funcs[i];
        rc_ssa_destroy(&f->ssa);
        rc_slots_destroy(&f->slots);
        free(f->entry_reads);
        free(f->after_reads);
        free(f->call_shows);
        free(f->after_flags);
    }
    free(v->funcs);
    rc_slots_destroy(&v->carried);
    memset(v, 0, sizeof *v);
}

// Which flags the function needs from outside, after rc_ssa_live: a needed definition of a flag
// that is the entry's is the caller's to have right, one that is a call's the callee's. Needed is
// not only read: a leave that shows the flags (because whoever is there reads them) needs them
// from wherever they come, so the demand is handed on through a function that only passes them.
static void flags_from_outside(RcFuncValues *f, const RcFunc *fn) {
    const RcSsa *s = &f->ssa;
    uint32_t nops = s->base[fn->nblocks];
    f->entry_flags = 0;
    memset(f->after_flags, 0, fn->ncalls ? fn->ncalls : 1);
    for (size_t i = 0; i < s->ndefs; ++i) {
        const RcDef *d = &s->defs[i];
        if (!s->live[nops + i] || !f->slots.slots[d->slot].flag) continue;
        if (d->kind == RC_DEF_ENTRY) f->entry_flags = 1;
        if (d->kind != RC_DEF_AFTER || d->after != RC_AFTER_CALL) continue;
        for (size_t site = 0; site < fn->ncalls; ++site)
            if (fn->calls[site].block == d->block) f->after_flags[site] = 1;
    }
}

static int append(RcSlots *out, size_t *cap, const RcSlot *slot) {
    if (out->n == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        RcSlot *q = realloc(out->slots, *cap * sizeof *q);
        if (!q) return -1;
        out->slots = q;
    }
    out->slots[out->n++] = *slot;
    return 0;
}

// The flags and the vector registers the program's functions name, each once, where every function
// that names it agrees on it; not the front end's scratch, which no call outlives.
static int carried_slots(RcSlots *out, const RcProgram *p) {
    size_t cap = 0;
    uint32_t scratch = p->guest->scratch_offset, scratch_end = scratch + p->guest->scratch_size;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        RcSlots own;
        if (rc_slots_build(&own, p->funcs[i], NULL)) return -1;
        for (size_t t = 0; t < own.n; ++t) {
            const RcSlot *slot = &own.slots[t];
            int have = 0;
            for (size_t k = 0; k < out->n; ++k) have |= out->slots[k].offset == slot->offset && out->slots[k].bytes == slot->bytes;
            if (!(slot->flag || slot->v128) || !slot->local || have) continue;
            if (slot->offset < scratch_end && scratch < slot->offset + slot->bytes) continue;
            if (append(out, &cap, slot)) return rc_slots_destroy(&own), -1;
        }
        rc_slots_destroy(&own);
    }
    return 0;
}

static int touches(const uint64_t *bits, const RcSlot *slot) {
    for (uint32_t unit = slot->offset / 8; unit <= (slot->offset + slot->bytes - 1) / 8; ++unit)
        if (bits[unit / 64] >> (unit % 64) & 1) return 1;
    return 0;
}

// Those of them function i carries whether it names them or not: every flag, and a vector register
// one of its callees may write and one may read. What the one leaves there may be what the other is
// called with, as in f(g(x)) of floating point, where the caller's code never names the register.
// (An integer register is not carried so: nearly every one is written and read, saved and restored,
// by any callee, and a result there is moved to where an argument goes, which names it.)
static int carried_by(RcSlots *out, const RcProgram *p, const RcSlots *all, size_t i) {
    size_t cap = 0;
    memset(out, 0, sizeof *out);
    for (size_t t = 0; t < all->n; ++t) {
        int written = 0, read = 0;
        for (uint32_t e = p->into_of[i]; e < p->into_of[i + 1]; ++e) {
            written |= touches(p->summary[p->into[e]].writes, &all->slots[t]);
            read |= touches(p->summary[p->into[e]].reads, &all->slots[t]);
        }
        if ((all->slots[t].flag || (written && read)) && append(out, &cap, &all->slots[t])) return rc_slots_destroy(out), -1;
    }
    return 0;
}

int rc_values_build(RcValues *v, const RcProgram *p, int flags_at_fault) {
    memset(v, 0, sizeof *v);
    v->p = p;
    v->flags_at_fault = flags_at_fault != 0;
    v->funcs = calloc(p->nfuncs ? p->nfuncs : 1, sizeof *v->funcs);
    if (!v->funcs) return -1;
    if (carried_slots(&v->carried, p)) return rc_values_destroy(v), -1;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        RcFuncValues *f = &v->funcs[i];
        const RcFunc *fn = p->funcs[i];
        RcSlots carried;
        if (carried_by(&carried, p, &v->carried, i)) return rc_values_destroy(v), -1;
        int failed = rc_slots_build(&f->slots, fn, &carried) || rc_ssa_build(&f->ssa, fn, &f->slots);
        rc_slots_destroy(&carried);
        if (failed) return rc_values_destroy(v), -1;
        size_t words = rc_ssa_words(&f->ssa), calls = fn->ncalls ? fn->ncalls : 1;
        f->entry_reads = calloc(words, sizeof *f->entry_reads);
        f->after_reads = calloc(calls * words, sizeof *f->after_reads);
        f->call_shows = calloc(calls, 1);
        f->after_flags = calloc(calls, 1);
        if (!f->entry_reads || !f->after_reads || !f->call_shows || !f->after_flags) return rc_values_destroy(v), -1;
    }
    // From nobody showing the flags, up.
    int any_entry = 0, all_return = 0;
    for (int changed = 1; changed;) {
        changed = 0;
        v->rounds++;
        for (size_t i = 0; i < p->nfuncs; ++i) {
            RcFuncValues *f = &v->funcs[i];
            const RcFunc *fn = p->funcs[i];
            RcSees sees = {v->flags_at_fault, f->return_shows, f->call_shows};
            if (rc_ssa_live(&f->ssa, &sees) || rc_ssa_reads_outside(&f->ssa, NULL, f->entry_reads, f->after_reads))
                return rc_values_destroy(v), -1;
            flags_from_outside(f, fn);
            any_entry |= f->entry_flags;
        }
        for (size_t i = 0; i < p->nfuncs; ++i) {
            RcFuncValues *f = &v->funcs[i];
            const RcFunc *fn = p->funcs[i];
            uint32_t e = p->calls_of[i];
            for (size_t site = 0; site < fn->ncalls; ++site) {
                int after = f->after_flags[site], shows;
                if (fn->calls[site].indirect) {
                    shows = any_entry;
                    if (after && !all_return) all_return = 1, changed = 1;
                    while (e < p->calls_of[i + 1] && p->calls[e].site == site) ++e;
                } else if (e < p->calls_of[i + 1] && p->calls[e].site == site) {
                    RcFuncValues *callee = &v->funcs[p->calls[e++].callee];
                    shows = callee->entry_flags;
                    if (after && !callee->return_shows) callee->return_shows = 1, changed = 1;
                } else {
                    shows = 1; // to code that is no function of the program
                }
                if (shows && !f->call_shows[site]) f->call_shows[site] = 1, changed = 1;
            }
        }
        // A function left by a jump to another returns where that one returns: who reads the flags
        // after the one reads them after the other. (By a jump nobody knows the target of: anyone's.)
        for (size_t e = 0; e < p->njumps; ++e)
            if (v->funcs[p->jumps[e].caller].return_shows && !v->funcs[p->jumps[e].callee].return_shows)
                v->funcs[p->jumps[e].callee].return_shows = 1, changed = 1;
        for (size_t i = 0; !all_return && i < p->nfuncs; ++i) {
            const RcFunc *fn = p->funcs[i];
            for (size_t k = 0; v->funcs[i].return_shows && !all_return && k < fn->nblocks; ++k) {
                const IrTerm *t = &fn->blocks[k]->term;
                int away = t->kind == IR_TERM_JUMP_IND && t->hint == IR_HINT_NONE; // one of its switches is not
                for (uint32_t e = fn->out[k]; away && e < fn->out[k + 1]; ++e) away = fn->edges[e].kind != RC_EDGE_ADDRESS;
                if (away) all_return = 1, changed = 1;
            }
        }
        for (size_t i = 0; all_return && i < p->nfuncs; ++i)
            if (!v->funcs[i].return_shows) v->funcs[i].return_shows = 1, changed = 1;
    }
    return 0;
}

static void print_slots(const RcFuncValues *f, const uint64_t *bits, FILE *out) {
    int any = 0;
    for (size_t t = 0; t < f->slots.n; ++t)
        if (bits[t / 64] >> (t % 64) & 1) fprintf(out, " %s", f->slots.slots[t].name + 2), any = 1;
    if (!any) fputs(" nothing", out);
}

void rc_values_print(const RcValues *v, FILE *out) {
    const RcProgram *p = v->p;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *f = &v->funcs[i];
        const RcFunc *fn = p->funcs[i];
        size_t words = rc_ssa_words(&f->ssa);
        fprintf(out, "function %" PRIx64 ":%s\n  reads as entered:", fn->entry, f->return_shows ? " its returns show the flags" : "");
        print_slots(f, f->entry_reads, out);
        for (size_t site = 0; site < fn->ncalls; ++site) {
            const RcCall *c = &fn->calls[site];
            fprintf(out, "\n  after the call at %" PRIx64, fn->blocks[c->block]->pc);
            if (c->indirect) fputs(" (indirect)", out);
            else fprintf(out, " to %" PRIx64, c->target);
            fprintf(out, "%s reads:", f->call_shows[site] ? ", which shows the flags," : "");
            print_slots(f, f->after_reads + site * words, out);
        }
        fputs("\n", out);
    }
}

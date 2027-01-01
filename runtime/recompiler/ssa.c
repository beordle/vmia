#include "ssa.h"

#include <stdlib.h>
#include <string.h>

void rc_ssa_destroy(RcSsa *s) {
    free(s->base);
    free(s->defs);
    free(s->phi_args);
    free(s->reach);
    free(s->in);
    free(s->out);
    free(s->before);
    free(s->live);
    memset(s, 0, sizeof *s);
}

static RcValue def_new(RcSsa *s, RcDef d) {
    if (s->ndefs == s->defs_cap) {
        size_t cap = s->defs_cap ? s->defs_cap * 2 : 256;
        RcDef *p = realloc(s->defs, cap * sizeof *p);
        if (!p) return s->failed = 1, RC_NO_VALUE;
        s->defs = p;
        s->defs_cap = cap;
    }
    d.same = RC_NO_VALUE;
    s->defs[s->ndefs] = d;
    return s->base[s->f->nblocks] + (uint32_t)s->ndefs++;
}

static int is_call(const IrTerm *t) {
    return (t->kind == IR_TERM_JUMP || t->kind == IR_TERM_JUMP_IND) && t->hint == IR_HINT_CALL;
}

// Whether an operation may read and write any of the state on its own.
static int is_barrier(const IrOp *op) {
    return op->op == IR_CALL || op->op == IR_CALL_IF || op->op == IR_LOAD_STATE || op->op == IR_STORE_STATE;
}

// The definitions made after the operation k of the block i (one for each slot it may write: none,
// where it writes none) follow one another, and those of all such operations are in the order of
// the blocks and of their operations, before any other: the first of (i, k)'s at or after `from`,
// or where they would be.
static int is_after(const RcDef *d, uint32_t i, uint32_t k) { return d->kind == RC_DEF_AFTER && d->block == i && d->op == k; }
static size_t afters(const RcSsa *s, size_t from, uint32_t i, uint32_t k) {
    while (from < s->ndefs && s->defs[from].kind == RC_DEF_AFTER && (s->defs[from].block < i || (s->defs[from].block == i && s->defs[from].op < k))) ++from;
    return from;
}

// Whether the block's end defines every slot anew, and why.
static int ends_anew(const IrBlock *b, RcAfter *why) {
    const IrTerm *t = &b->term;
    if (is_call(t)) return *why = RC_AFTER_CALL, 1;
    if (t->kind == IR_TERM_SYSCALL) return *why = RC_AFTER_SYSCALL, 1;
    if (t->kind == IR_TERM_JUMP_IND) return *why = RC_AFTER_JUMP, 1;
    return 0;
}

static RcValue slot_out(RcSsa *s, uint32_t block, uint32_t slot);
static RcValue slot_on(RcSsa *s, const RcEdge *e, uint32_t slot);

// The slot's writer where the block starts.
static RcValue slot_in(RcSsa *s, uint32_t block, uint32_t slot) {
    const RcFunc *f = s->f;
    size_t at = (size_t)block * s->slots->n + slot;
    if (s->in[at] != RC_NO_VALUE) return s->in[at];
    int entry = f->blocks[block]->pc == f->entry;
    uint32_t npreds = f->in[block + 1] - f->in[block];
    if (npreds + (uint32_t)entry == 1) {
        RcValue v = entry ? def_new(s, (RcDef){.kind = RC_DEF_ENTRY, .slot = slot, .block = block})
                          : slot_on(s, &f->edges[f->by_to[f->in[block]]], slot);
        return s->in[at] = v;
    }
    // Several ways in (or none: code nothing reaches, which is then as the entry): a PHI, there
    // before its writers are asked for, so that a loop finds it.
    uint32_t nargs = npreds + (uint32_t)entry;
    if (!nargs) return s->in[at] = def_new(s, (RcDef){.kind = RC_DEF_ENTRY, .slot = slot, .block = block});
    if (s->nphi_args + nargs > s->phi_args_cap) {
        size_t cap = (s->phi_args_cap + nargs) * 2;
        RcValue *p = realloc(s->phi_args, cap * sizeof *p);
        if (!p) return s->failed = 1, RC_NO_VALUE;
        s->phi_args = p;
        s->phi_args_cap = cap;
    }
    uint32_t args = (uint32_t)s->nphi_args;
    s->nphi_args += nargs;
    for (uint32_t i = 0; i < nargs; ++i) s->phi_args[args + i] = RC_NO_VALUE;
    RcValue phi = def_new(s, (RcDef){.kind = RC_DEF_PHI, .slot = slot, .block = block, .args = args, .nargs = nargs});
    if (phi == RC_NO_VALUE) return phi;
    s->in[at] = phi;
    for (uint32_t i = 0; i < npreds; ++i) {
        RcValue v = slot_on(s, &f->edges[f->by_to[f->in[block] + i]], slot);
        s->phi_args[args + i] = v;
    }
    if (entry) s->phi_args[args + npreds] = def_new(s, (RcDef){.kind = RC_DEF_ENTRY, .slot = slot, .block = block});
    return phi;
}

static RcValue slot_out(RcSsa *s, uint32_t block, uint32_t slot) {
    size_t at = (size_t)block * s->slots->n + slot;
    if (s->out[at] == RC_NO_VALUE) s->out[at] = slot_in(s, block, slot);
    return s->out[at];
}

// The slot's writer along an edge: where the edge's block ends, or, of an edge that leaves at one
// of its operations, there (what the block writes after that operation is not on the edge).
static RcValue slot_on(RcSsa *s, const RcEdge *e, uint32_t slot) {
    if (e->kind != RC_EDGE_EXIT_IF) return slot_out(s, e->from, slot);
    const IrBlock *b = s->f->blocks[e->from];
    for (uint32_t k = e->op < b->nops ? e->op : b->nops; k-- > 0;) {
        const IrOp *op = &b->ops[k];
        if (op->op == IR_PUT && rc_slots_of(s->slots, op) == &s->slots->slots[slot]) return s->base[e->from] + k;
        if (!is_barrier(op)) continue;
        for (size_t d = 0; d < s->ndefs; ++d)
            if (s->defs[d].kind == RC_DEF_AFTER && s->defs[d].block == e->from && s->defs[d].op == k && s->defs[d].slot == slot)
                return s->base[s->f->nblocks] + (uint32_t)d;
    }
    return slot_in(s, e->from, slot);
}

void rc_ssa_before(const RcSsa *s, RcValue *before) {
    const RcSlots *slots = s->slots;
    uint32_t nops = s->base[s->f->nblocks];
    size_t n = slots->n, d = 0;
    for (size_t k = 0; k < s->ndefs; ++k) before[k] = RC_NO_VALUE;
    RcValue *now = malloc((n ? n : 1) * sizeof *now);
    if (!now) return;
    // The definitions after operations are in the order of their blocks and operations (rc_ssa_build).
    for (uint32_t i = 0; i < s->f->nblocks; ++i) {
        const IrBlock *b = s->f->blocks[i];
        memcpy(now, s->in + (size_t)i * n, n * sizeof *now);
        for (uint32_t k = 0; k <= b->nops; ++k) {
            while (d < s->ndefs && (s->defs[d].kind != RC_DEF_AFTER || s->defs[d].block < i || (s->defs[d].block == i && s->defs[d].op < k))) ++d;
            for (; d < s->ndefs && s->defs[d].kind == RC_DEF_AFTER && s->defs[d].block == i && s->defs[d].op == k; ++d) {
                before[d] = now[s->defs[d].slot];
                now[s->defs[d].slot] = nops + (RcValue)d;
            }
            const RcSlot *slot = k < b->nops && b->ops[k].op == IR_PUT ? rc_slots_of(slots, &b->ops[k]) : NULL;
            if (slot) now[slot - slots->slots] = s->base[i] + k;
        }
    }
    free(now);
}

RcValue rc_ssa_writer(const RcSsa *s, RcValue v) {
    uint32_t nops = s->base[s->f->nblocks];
    while (v != RC_NO_VALUE && v >= nops && s->defs[v - nops].kind == RC_DEF_PHI && s->defs[v - nops].same != RC_NO_VALUE)
        v = s->defs[v - nops].same;
    return v;
}

// A PHI all of whose writers are one writer (or itself) is that writer: to a fixed point.
static void simplify(RcSsa *s) {
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t i = 0; i < s->ndefs; ++i) {
            RcDef *d = &s->defs[i];
            if (d->kind != RC_DEF_PHI || d->same != RC_NO_VALUE) continue;
            RcValue self = s->base[s->f->nblocks] + (uint32_t)i, one = RC_NO_VALUE;
            int several = 0;
            for (uint32_t k = 0; k < d->nargs && !several; ++k) {
                RcValue v = rc_ssa_writer(s, s->phi_args[d->args + k]);
                if (v == self || v == one) continue;
                if (one == RC_NO_VALUE) one = v;
                else several = 1;
            }
            if (!several && one != RC_NO_VALUE) d->same = one, changed = 1;
        }
    }
}

int rc_ssa_build(RcSsa *s, const RcFunc *f, const RcSlots *slots) {
    memset(s, 0, sizeof *s);
    s->f = f;
    s->slots = slots;
    size_t n = slots->n ? slots->n : 1, cells = f->nblocks * n;
    s->base = malloc((f->nblocks + 1) * sizeof *s->base);
    if (!s->base) return -1;
    uint32_t nops = 0;
    for (size_t i = 0; i < f->nblocks; ++i) s->base[i] = nops, nops += f->blocks[i]->nops;
    s->base[f->nblocks] = nops;
    s->reach = malloc((nops ? nops : 1) * sizeof *s->reach);
    s->in = malloc(cells * sizeof *s->in);
    s->out = malloc(cells * sizeof *s->out);
    if (!s->reach || !s->in || !s->out) return rc_ssa_destroy(s), -1;
    memset(s->reach, 0xff, (nops ? nops : 1) * sizeof *s->reach);
    memset(s->in, 0xff, cells * sizeof *s->in);
    memset(s->out, 0xff, cells * sizeof *s->out);

    // Each block's last writer of each slot, where it has one.
    for (uint32_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        RcValue *out = s->out + (size_t)i * n;
        RcAfter why;
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            const RcSlot *slot = op->op == IR_PUT ? rc_slots_of(slots, op) : NULL;
            if (slot) out[slot - slots->slots] = s->base[i] + k;
            if (!is_barrier(op)) continue;
            for (uint32_t t = 0; t < slots->n; ++t)
                if (slots->slots[t].local && rc_slot_written_by(&slots->slots[t], b, op))
                    out[t] = def_new(s, (RcDef){.kind = RC_DEF_AFTER, .after = RC_AFTER_HELPER, .slot = t, .block = i, .op = k});
        }
        if (!ends_anew(b, &why)) continue;
        for (uint32_t t = 0; t < slots->n; ++t)
            if (slots->slots[t].local)
                out[t] = def_new(s, (RcDef){.kind = RC_DEF_AFTER, .after = (uint8_t)why, .slot = t, .block = i, .op = b->nops});
    }
    // Each slot's writer where each block starts, and with it each GET's.
    for (uint32_t i = 0; i < f->nblocks && !s->failed; ++i) {
        const IrBlock *b = f->blocks[i];
        RcValue *cur = malloc(n * sizeof *cur);
        if (!cur) {
            s->failed = 1;
            break;
        }
        for (uint32_t t = 0; t < slots->n; ++t) cur[t] = slots->slots[t].local ? slot_in(s, i, t) : RC_NO_VALUE;
        size_t after = 0; // the block's AFTER definitions are in the order they were made: find them again
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            const RcSlot *slot = op->op == IR_GET || op->op == IR_PUT ? rc_slots_of(slots, op) : NULL;
            if (slot && op->op == IR_GET) s->reach[s->base[i] + k] = cur[slot - slots->slots];
            if (slot && op->op == IR_PUT) cur[slot - slots->slots] = s->base[i] + k;
            if (!is_barrier(op)) continue;
            for (after = afters(s, after, i, k); after < s->ndefs && is_after(&s->defs[after], i, k); ++after)
                cur[s->defs[after].slot] = nops + (uint32_t)after;
        }
        free(cur);
    }
    if (s->failed) return rc_ssa_destroy(s), -1;
    simplify(s);
    if (!(s->before = malloc((s->ndefs ? s->ndefs : 1) * sizeof *s->before))) return rc_ssa_destroy(s), -1;
    rc_ssa_before(s, s->before);
    return 0;
}

// ---- What is needed -----------------------------------------------------------------------------

typedef struct Marks {
    RcSsa *s;
    RcValue *work;
    size_t n, cap;
} Marks;

static void need(Marks *m, RcValue v) {
    if (v == RC_NO_VALUE || m->s->live[v]) return;
    m->s->live[v] = 1;
    if (m->n == m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 1024;
        RcValue *p = realloc(m->work, cap * sizeof *p);
        if (!p) {
            m->s->failed = 1;
            return;
        }
        m->work = p;
        m->cap = cap;
    }
    m->work[m->n++] = v;
}

// A leave or a barrier at this point shows the slots' writers: all, or all but the flags.
static void shows(Marks *m, const RcValue *cur, int flags) {
    const RcSlots *slots = m->s->slots;
    for (uint32_t t = 0; t < slots->n; ++t)
        if (slots->slots[t].local && (flags || !slots->slots[t].flag)) need(m, cur[t]);
}

int rc_ssa_live(RcSsa *s, const RcSees *sees) {
    const RcFunc *f = s->f;
    const RcSlots *slots = s->slots;
    uint32_t nops = s->base[f->nblocks];
    size_t n = slots->n ? slots->n : 1, total = nops + s->ndefs;
    int at_fault = !sees || sees->flags_at_fault, at_return = !sees || sees->flags_at_return;
    size_t site = 0; // the block's call, if it ends with one: calls[] is by block
    Marks m = {.s = s};
    free(s->live);
    s->live = calloc(total ? total : 1, 1);
    RcValue *cur = malloc(n * sizeof *cur);
    if (!s->live || !cur) return free(cur), -1;
    for (uint32_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        const IrTerm *t = &b->term;
        RcValue base = s->base[i];
        size_t after = 0;
        memcpy(cur, s->in + (size_t)i * n, n * sizeof *cur);
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            switch ((IrOpcode)op->op) {
            case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG:
                need(&m, base + k); // it may fail, and the registers are then the handler's
                shows(&m, cur, at_fault);
                break;
            case IR_EXIT_IF:
                need(&m, base + k);
                if (op->aux != IR_TRAP_NONE) shows(&m, cur, at_fault);
                else if (!rc_func_block(f, op->imm)) shows(&m, cur, 1);
                break;
            case IR_CALL: case IR_CALL_IF: case IR_LOAD_STATE: case IR_STORE_STATE:
                need(&m, base + k);
                // It shows what it may read, and what it may write: it may write a part, or not.
                for (uint32_t t = 0; t < slots->n; ++t)
                    if (slots->slots[t].local && (rc_slot_read_by(&slots->slots[t], b, op) || rc_slot_written_by(&slots->slots[t], b, op)))
                        need(&m, cur[t]);
                for (after = afters(s, after, i, k); after < s->ndefs && is_after(&s->defs[after], i, k); ++after)
                    cur[s->defs[after].slot] = nops + (uint32_t)after;
                break;
            case IR_PUT: {
                const RcSlot *slot = rc_slots_of(slots, op);
                if (slot) cur[slot - slots->slots] = base + k;
                else need(&m, base + k); // bytes of the state: written where it stands
                break;
            }
            default:
                break;
            }
        }
        int at_call = 1;
        if (site < f->ncalls && f->calls[site].block == i) at_call = !sees || !sees->flags_at_call || sees->flags_at_call[site++];
        if (t->cond != IR_NONE && t->kind == IR_TERM_BRANCH) need(&m, base + t->cond);
        if (t->kind == IR_TERM_JUMP_IND) need(&m, base + t->target);
        switch ((IrTermKind)t->kind) {
        case IR_TERM_JUMP:
            if (t->hint == IR_HINT_CALL) shows(&m, cur, at_call);
            else if (!rc_func_block(f, t->pc)) shows(&m, cur, 1);
            break;
        case IR_TERM_BRANCH:
            if (!rc_func_block(f, t->pc) || !rc_func_block(f, t->pc_false)) shows(&m, cur, 1);
            break;
        case IR_TERM_JUMP_IND:
            shows(&m, cur, t->hint == IR_HINT_CALL ? at_call : t->hint == IR_HINT_RETURN ? at_return : 1);
            break;
        case IR_TERM_TRAP:
            shows(&m, cur, at_fault);
            break;
        default:
            shows(&m, cur, 1);
            break;
        }
    }
    free(cur);
    while (m.n && !s->failed) {
        RcValue v = m.work[--m.n];
        if (v >= nops) {
            const RcDef *d = &s->defs[v - nops];
            for (uint32_t k = 0; d->kind == RC_DEF_PHI && k < d->nargs; ++k) need(&m, s->phi_args[d->args + k]);
            continue;
        }
        // The block of an operation: the last whose base is not above it.
        size_t lo = 0, hi = f->nblocks;
        while (hi - lo > 1) {
            size_t mid = lo + (hi - lo) / 2;
            if (s->base[mid] <= v) lo = mid;
            else hi = mid;
        }
        const IrOp *op = &f->blocks[lo]->ops[v - s->base[lo]];
        if (rc_fixed(op)) continue;
        if (op->a != IR_NONE) need(&m, s->base[lo] + op->a);
        if (op->b != IR_NONE) need(&m, s->base[lo] + op->b);
        if (op->c != IR_NONE) need(&m, s->base[lo] + op->c);
        if (s->reach[v] != RC_NO_VALUE) need(&m, s->reach[v]);
    }
    free(m.work);
    return s->failed ? -1 : 0;
}

int rc_ssa_said_reads(const RcSsa *s, RcSaidRead *read, void *ctx) {
    const RcFunc *f = s->f;
    const RcSlots *slots = s->slots;
    uint32_t nops = s->base[f->nblocks];
    size_t n = slots->n, d = 0;
    RcValue *now = malloc((n ? n : 1) * sizeof *now); // each slot's writer so far
    if (!now) return -1;
    for (uint32_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        memcpy(now, s->in + (size_t)i * n, n * sizeof *now);
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            for (uint32_t t = 0; t < n && rc_slots_said(op); ++t)
                if (now[t] != RC_NO_VALUE && slots->slots[t].local && rc_slot_read_by(&slots->slots[t], b, op))
                    read(ctx, s->base[i] + k, t, now[t], rc_slot_needed_by(&slots->slots[t], b, op));
            const RcSlot *put = op->op == IR_PUT ? rc_slots_of(slots, op) : NULL;
            if (put) now[put - slots->slots] = s->base[i] + k;
            for (d = afters(s, d, i, k); d < s->ndefs && is_after(&s->defs[d], i, k); ++d) now[s->defs[d].slot] = nops + (RcValue)d;
        }
    }
    free(now);
    return 0;
}

// Definitions to be looked at, each once.
typedef struct Seen {
    const RcSsa *s;
    const uint64_t *bits; // or NULL: by s->live
    uint8_t *seen;
    RcValue *work;
    size_t n;
} Seen;
static int counts(const Seen *q, RcValue v) { return q->bits ? q->bits[v] != 0 : q->s->live[v]; }
static void see(Seen *q, RcValue w) {
    uint32_t nops = q->s->base[q->s->f->nblocks];
    if (w != RC_NO_VALUE && w >= nops && !q->seen[w - nops]) q->seen[w - nops] = 1, q->work[q->n++] = w;
}
static void see_said(void *ctx, RcValue op, uint32_t slot, RcValue writer, uint64_t needed) {
    Seen *q = ctx;
    (void)slot;
    if (q->bits ? needed != 0 : q->s->live[op]) see(q, writer); // a helper's call is there for what it does
}

int rc_ssa_reads_outside(const RcSsa *s, const uint64_t *bits, uint64_t *entry, uint64_t *after) {
    const RcFunc *f = s->f;
    uint32_t nops = s->base[f->nblocks];
    size_t words = rc_ssa_words(s);
    memset(entry, 0, words * sizeof *entry);
    if (after) memset(after, 0, (f->ncalls ? f->ncalls : 1) * words * sizeof *after);
    // The definitions a needed GET, or a helper's call, may read, through PHIs (a PHI's writers
    // are its slot's).
    Seen q = {s, bits, calloc(s->ndefs ? s->ndefs : 1, 1), malloc((s->ndefs ? s->ndefs : 1) * sizeof *q.work), 0};
    if (!q.seen || !q.work || rc_ssa_said_reads(s, see_said, &q)) return free(q.seen), free(q.work), -1;
    for (RcValue v = 0; v < nops; ++v)
        if (counts(&q, v)) see(&q, s->reach[v]);
    while (q.n) {
        const RcDef *d = &s->defs[q.work[--q.n] - nops];
        if (d->kind == RC_DEF_ENTRY) entry[d->slot / 64] |= UINT64_C(1) << (d->slot % 64);
        if (d->kind == RC_DEF_AFTER && d->after == RC_AFTER_CALL && after) {
            size_t lo = 0, hi = f->ncalls; // the call of the block
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (f->calls[mid].block < d->block) lo = mid + 1;
                else hi = mid;
            }
            if (lo < f->ncalls) after[lo * words + d->slot / 64] |= UINT64_C(1) << (d->slot % 64);
        }
        if (bits && d->kind == RC_DEF_AFTER && d->after == RC_AFTER_HELPER) { // it leaves a part as it was
            uint64_t made = rc_slot_made_by(&s->slots->slots[d->slot], f->blocks[d->block], &f->blocks[d->block]->ops[d->op]);
            if (made && bits[nops + (size_t)(d - s->defs)] & RC_VECTOR_BYTES & ~made) see(&q, s->before[d - s->defs]);
        }
        for (uint32_t a = 0; d->kind == RC_DEF_PHI && a < d->nargs; ++a)
            if (s->phi_args[d->args + a] != RC_NO_VALUE && counts(&q, s->phi_args[d->args + a])) see(&q, s->phi_args[d->args + a]);
    }
    free(q.seen);
    free(q.work);
    return 0;
}

void rc_ssa_count(const RcSsa *s, size_t *puts, size_t *dead_puts, size_t *phis) {
    *puts = *dead_puts = *phis = 0;
    for (size_t i = 0; i < s->f->nblocks; ++i) {
        const IrBlock *b = s->f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            if (b->ops[k].op != IR_PUT || !rc_slots_of(s->slots, &b->ops[k])) continue;
            ++*puts;
            if (s->live && !s->live[s->base[i] + k]) ++*dead_puts;
        }
    }
    for (size_t i = 0; i < s->ndefs; ++i) *phis += s->defs[i].kind == RC_DEF_PHI && s->defs[i].same == RC_NO_VALUE;
}

#include "records.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static uint32_t find(const RcRecords *r, uint32_t x, int64_t *d) {
    int64_t sum = 0;
    uint32_t root = x;
    while (r->parent[root] != root) sum += r->delta[root], root = r->parent[root];
    // Compress: every node on the way points at the root.
    for (int64_t rest = sum; r->parent[x] != root && x != root;) {
        uint32_t next = r->parent[x];
        int64_t step = r->delta[x];
        r->parent[x] = root, r->delta[x] = rest;
        rest -= step, x = next;
    }
    *d = sum;
    return root;
}

// The value x is the value y plus k.
static void join(RcRecords *r, uint32_t x, uint32_t y, int64_t k) {
    int64_t dx, dy;
    uint32_t rx = find(r, x, &dx), ry = find(r, y, &dy);
    if (rx == ry) return; // (a second distance between the two is not kept: the first stands)
    r->parent[rx] = ry;
    r->delta[rx] = dy + k - dx; // rx = x - dx = y + k - dx = ry + dy + k - dx
}

static uint32_t block_of(const RcSsa *s, RcValue v) {
    uint32_t lo = 0, hi = (uint32_t)s->f->nblocks;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s->base[mid] <= v) lo = mid;
        else hi = mid;
    }
    return lo;
}

// The value v, as a value that is no copy and no sum with a constant, plus *d: through GETs to
// their writers, through PUTs to what they store.
static RcValue origin(const RcSsa *s, RcValue v, int64_t *d) {
    uint32_t nops = s->base[s->f->nblocks];
    for (unsigned steps = 0; v != RC_NO_VALUE && v < nops && steps < 4096; ++steps) {
        uint32_t i = block_of(s, v);
        const IrBlock *b = s->f->blocks[i];
        const IrOp *op = &b->ops[v - s->base[i]];
        if (op->op == IR_GET) {
            if (s->reach[v] == RC_NO_VALUE) return v;
            v = s->reach[v];
            continue;
        }
        if (op->op == IR_PUT) { // a writer: what it stores
            v = s->base[i] + op->a;
            continue;
        }
        if (op->ty != IR_I64 || (op->op != IR_ADD && op->op != IR_SUB)) return v;
        const IrOp *x = &b->ops[op->a], *y = &b->ops[op->b];
        if (ir_is_plain_const(y)) {
            *d += op->op == IR_ADD ? (int64_t)y->imm : -(int64_t)y->imm;
            v = s->base[i] + op->a;
        } else if (op->op == IR_ADD && ir_is_plain_const(x)) {
            *d += (int64_t)x->imm;
            v = s->base[i] + op->b;
        } else {
            return v;
        }
    }
    return v;
}

static int is_stack(const RcSsa *s, RcValue v) {
    uint32_t nops = s->base[s->f->nblocks];
    const IrGuest *g = s->f->guest;
    if (v == RC_NO_VALUE || v < nops) return 0;
    const RcDef *d = &s->defs[v - nops];
    return g->stack_offset_count && s->slots->slots[d->slot].offset == g->stack_offsets[0];
}

static int is_const(const RcSsa *s, RcValue v) {
    if (v == RC_NO_VALUE || v >= s->base[s->f->nblocks]) return 0;
    uint32_t i = block_of(s, v);
    return s->f->blocks[i]->ops[v - s->base[i]].op == IR_CONST;
}

// The node and the distance of the address an access goes through, or 0: not a value plus a
// constant that could be a record's.
static int address(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *node, int64_t *d) {
    const RcSsa *s = &r->s->v->funcs[fi].ssa;
    const IrOp *op = &s->f->blocks[block]->ops[k];
    if (op->op != IR_LOAD && op->op != IR_STORE) return 0;
    *d = 0;
    RcValue v = origin(s, s->base[block] + op->a, d);
    if (v == RC_NO_VALUE || is_const(s, v) || is_stack(s, v)) return 0;
    *node = r->first[fi] + v;
    return 1;
}

static int by_place(const void *a, const void *b) {
    const RcField *x = a, *y = b;
    return x->at != y->at ? (x->at < y->at ? -1 : 1) : x->bytes != y->bytes ? (x->bytes < y->bytes ? -1 : 1) : 0;
}

void rc_records_destroy(RcRecords *r) {
    for (size_t i = 0; i < r->nrecords; ++i) free(r->records[i].fields);
    free(r->records), free(r->first), free(r->parent), free(r->delta), free(r->record), free(r->low);
    memset(r, 0, sizeof *r);
}

int rc_records_build(RcRecords *r, const RcStack *st) {
    const RcProgram *p = st->v->p;
    memset(r, 0, sizeof *r);
    r->s = st;
    r->first = malloc((p->nfuncs + 1) * sizeof *r->first);
    if (!r->first) return -1;
    uint32_t n = 0;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcSsa *s = &st->v->funcs[i].ssa;
        r->first[i] = n;
        n += s->base[s->f->nblocks] + (uint32_t)s->ndefs;
    }
    r->first[p->nfuncs] = n;
    r->parent = malloc((n ? n : 1) * sizeof *r->parent);
    r->delta = calloc(n ? n : 1, sizeof *r->delta);
    r->record = malloc((n ? n : 1) * sizeof *r->record);
    r->low = calloc(n ? n : 1, sizeof *r->low);
    if (!r->parent || !r->delta || !r->record || !r->low) return rc_records_destroy(r), -1;
    for (uint32_t x = 0; x < n; ++x) r->parent[x] = x, r->record[x] = UINT32_MAX;

    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *fv = &st->v->funcs[i];
        const RcSsa *s = &fv->ssa;
        const RcFunc *f = s->f;
        uint32_t nops = s->base[f->nblocks];
        // Every value with what it is a copy of or a sum with; a PHI with what comes together in it.
        for (RcValue v = 0; v < nops; ++v) {
            int64_t d = 0;
            RcValue o = origin(s, v, &d);
            if (o != RC_NO_VALUE && o != v) join(r, r->first[i] + v, r->first[i] + o, d);
        }
        for (size_t k = 0; k < s->ndefs; ++k) {
            const RcDef *def = &s->defs[k];
            if (def->kind != RC_DEF_PHI || fv->slots.slots[def->slot].bytes != 8 || fv->slots.slots[def->slot].flag) continue;
            for (uint32_t a = 0; a < def->nargs; ++a) {
                int64_t d = 0;
                RcValue o = origin(s, s->phi_args[def->args + a], &d);
                // A loop's counter comes together with itself plus a step: that is no record.
                if (o != RC_NO_VALUE && !d) join(r, nops + (uint32_t)k + r->first[i], r->first[i] + o, 0);
            }
        }
        // What a callee takes in a register is what the caller holds in it at the call.
        uint32_t e = p->calls_of[i];
        for (size_t site = 0; site < f->ncalls; ++site) {
            for (; e < p->calls_of[i + 1] && p->calls[e].site < site; ++e) {}
            if (f->calls[site].indirect || e >= p->calls_of[i + 1] || p->calls[e].site != site) continue;
            uint32_t callee = p->calls[e].callee;
            const RcFuncValues *cv = &st->v->funcs[callee];
            const RcSsa *cs = &cv->ssa;
            uint32_t cnops = cs->base[cs->f->nblocks];
            for (size_t k = 0; k < cs->ndefs; ++k) {
                const RcDef *def = &cs->defs[k];
                const RcSlot *slot = &cv->slots.slots[def->slot];
                if (def->kind != RC_DEF_ENTRY || slot->bytes != 8 || slot->v128 || !rc_stack_bit(st->funcs[callee].takes, slot->offset)) continue;
                if (f->guest->stack_offset_count && slot->offset == f->guest->stack_offsets[0]) continue;
                for (size_t t = 0; t < fv->slots.n; ++t) {
                    if (fv->slots.slots[t].offset != slot->offset || fv->slots.slots[t].bytes != 8 || !fv->slots.slots[t].local) continue;
                    int64_t d = 0;
                    RcValue o = origin(s, st->funcs[i].pre[(size_t)f->calls[site].block * fv->slots.n + t], &d);
                    // An address of something inside (a value plus a constant handed on) is of what
                    // is there, which is another record than the one around it: not joined.
                    if (o != RC_NO_VALUE && !is_const(s, o) && !d) join(r, r->first[i] + o, r->first[callee] + cnops + (uint32_t)k, 0);
                }
            }
        }
    }

    // The fields: each access at its place from its root.
    size_t cap = 0, nall = 0;
    struct Access {
        uint32_t root, func;
        RcField f;
    } *all = NULL;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFunc *f = p->funcs[i];
        for (uint32_t b = 0; b < f->nblocks; ++b)
            for (uint32_t k = 0; k < f->blocks[b]->nops; ++k) {
                const IrOp *op = &f->blocks[b]->ops[k];
                uint32_t node;
                int64_t d, dr;
                if (!address(r, i, b, k, &node, &d)) continue;
                if (nall == cap) {
                    cap = cap ? cap * 2 : 1024;
                    struct Access *q = realloc(all, cap * sizeof *q);
                    if (!q) return free(all), rc_records_destroy(r), -1;
                    all = q;
                }
                uint32_t root = find(r, node, &dr);
                IrType ty = (IrType)(op->op == IR_LOAD ? op->ty : op->sty);
                all[nall++] = (struct Access){root, (uint32_t)i, {dr + d, ir_type_bytes(ty), op->op == IR_LOAD, op->op == IR_STORE}};
            }
    }
    r->accesses = nall;
    // Records: the roots with an access, in the order of their first one.
    for (size_t a = 0; a < nall; ++a)
        if (r->record[all[a].root] == UINT32_MAX) r->record[all[a].root] = (uint32_t)r->nrecords++, r->low[all[a].root] = all[a].f.at;
        else if (all[a].f.at < r->low[all[a].root]) r->low[all[a].root] = all[a].f.at;
    r->records = calloc(r->nrecords ? r->nrecords : 1, sizeof *r->records);
    uint32_t *last_func = malloc((r->nrecords ? r->nrecords : 1) * sizeof *last_func);
    if (!r->records || !last_func) return free(all), free(last_func), rc_records_destroy(r), -1;
    memset(last_func, 0xff, (r->nrecords ? r->nrecords : 1) * sizeof *last_func);
    for (size_t a = 0; a < nall; ++a) r->records[r->record[all[a].root]].nfields++;
    for (size_t x = 0; x < r->nrecords; ++x) {
        r->records[x].fields = malloc(r->records[x].nfields * sizeof(RcField));
        if (!r->records[x].fields) return free(all), free(last_func), rc_records_destroy(r), -1;
        r->records[x].nfields = 0;
    }
    for (size_t a = 0; a < nall; ++a) {
        RcRecord *rec = &r->records[r->record[all[a].root]];
        RcField f = all[a].f;
        f.at -= r->low[all[a].root];
        rec->fields[rec->nfields++] = f;
        if (last_func[r->record[all[a].root]] != all[a].func) rec->funcs++, last_func[r->record[all[a].root]] = all[a].func; // accesses are by function
    }
    free(all), free(last_func);
    for (size_t x = 0; x < r->nrecords; ++x) {
        RcRecord *rec = &r->records[x];
        size_t placed = rec->nfields, m = 0;
        qsort(rec->fields, rec->nfields, sizeof *rec->fields, by_place);
        for (size_t k = 0; k < rec->nfields; ++k) {
            if (m && rec->fields[m - 1].at == rec->fields[k].at && rec->fields[m - 1].bytes == rec->fields[k].bytes) {
                rec->fields[m - 1].loads += rec->fields[k].loads, rec->fields[m - 1].stores += rec->fields[k].stores;
                continue;
            }
            if (m && rec->fields[k].at < rec->fields[m - 1].at + rec->fields[m - 1].bytes) rec->mixed = 1;
            rec->fields[m++] = rec->fields[k];
        }
        rec->nfields = m;
        if (m >= 2) r->placed += placed;
    }
    return 0;
}

int rc_records_of(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *record, int64_t *at) {
    uint32_t node;
    int64_t d, dr;
    if (!address(r, fi, block, k, &node, &d)) return 0;
    uint32_t root = find(r, node, &dr);
    if (r->record[root] == UINT32_MAX) return 0;
    *record = r->record[root];
    *at = dr + d - r->low[root];
    return 1;
}

void rc_records_print(const RcRecords *r, FILE *out) {
    for (size_t x = 0; x < r->nrecords; ++x) {
        const RcRecord *rec = &r->records[x];
        fprintf(out, "record %zu: %zu fields, accessed in %" PRIu32 " functions%s\n", x, rec->nfields, rec->funcs,
                rec->mixed ? "; fields overlap" : "");
        for (size_t k = 0; k < rec->nfields; ++k)
            fprintf(out, "  +%#" PRIx64 " %" PRIu32 " bytes: %" PRIu32 " loads, %" PRIu32 " stores\n", (uint64_t)rec->fields[k].at,
                    rec->fields[k].bytes, rec->fields[k].loads, rec->fields[k].stores);
    }
}

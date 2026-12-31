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
static RcValue origin(const RcRecords *r, const RcSsa *s, RcValue v, int64_t *d) {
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
        // What is added to where something of the program's is counts from there: the sum is the address.
        if (op->op == IR_ADD && ((ir_is_plain_const(y) && rc_program_address(r->s->v->p, y->imm)) ||
                                 (ir_is_plain_const(x) && rc_program_address(r->s->v->p, x->imm)))) return v;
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

// Whether the value (one origin() ends at) is an address in the stack: the stack pointer itself, or
// a register that was given such an address and kept it through what ran since (frames()).
static int is_stack(const RcRecords *r, size_t fi, const RcSsa *s, RcValue v) {
    uint32_t nops = s->base[s->f->nblocks];
    const IrGuest *g = s->f->guest;
    if (v == RC_NO_VALUE || v < nops) return 0;
    const RcDef *d = &s->defs[v - nops];
    if (g->stack_offset_count && s->slots->slots[d->slot].offset == g->stack_offsets[0]) return 1;
    return r->framed[r->first[fi] + v];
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
    RcValue v = origin(r, s, s->base[block] + op->a, d);
    if (v == RC_NO_VALUE || is_const(s, v) || is_stack(r, fi, s, v)) return 0;
    *node = r->first[fi] + v;
    return 1;
}

static int by_place(const void *a, const void *b) {
    const RcField *x = a, *y = b;
    return x->at != y->at ? (x->at < y->at ? -1 : 1) : x->bytes != y->bytes ? (x->bytes < y->bytes ? -1 : 1) : 0;
}

static int by_layout(const void *a, const void *b) {
    const RcRecord *x = *(const RcRecord *const *)a, *y = *(const RcRecord *const *)b;
    for (size_t i = 0, k = 0;; ++i, ++k) {
        while (i < x->nfields && !x->fields[i].declared) ++i;
        while (k < y->nfields && !y->fields[k].declared) ++k;
        if (i == x->nfields || k == y->nfields) return (k == y->nfields) - (i == x->nfields);
        int c = by_place(&x->fields[i], &y->fields[k]);
        if (c) return c;
    }
}

// The fields of a record that are its layout's: all of them, or where some overlap, those accessed
// most that do not overlap one taken before (of two accessed as often, the lower, then the smaller).
// A field before the address the places are counted from is never one.
static size_t declare(RcRecord *rec) {
    size_t n = 0;
    for (;;) {
        RcField *best = NULL;
        for (size_t k = 0; k < rec->nfields; ++k) {
            RcField *f = &rec->fields[k];
            int free_ = !f->declared && f->at >= 0; // what lies before the address is not the structure's
            for (size_t o = 0; free_ && o < rec->nfields; ++o)
                free_ = !rec->fields[o].declared || f->at + f->bytes <= rec->fields[o].at || rec->fields[o].at + rec->fields[o].bytes <= f->at;
            if (free_ && (!best || f->loads + f->stores > best->loads + best->stores)) best = f;
        }
        if (!best) return n;
        best->declared = 1, ++n;
    }
}

void rc_records_destroy(RcRecords *r) {
    for (size_t i = 0; r->records && i < r->nrecords + r->nstructs; ++i) free(r->records[i].fields);
    free(r->layouts), free(r->records), free(r->first), free(r->parent), free(r->delta), free(r->record), free(r->held), free(r->framed), free(r->result), free(r->read);
    memset(r, 0, sizeof *r);
}

typedef struct Set {
    RcField *f; // places from the class's root
    size_t n, cap;
    uint32_t funcs, last_func;
} Set;

typedef struct Hand { // what the class `from` (a callee's register at entry) has, the class `to` (the caller's value) has `shift` further on
    uint32_t from, to;
    int64_t shift;
    uint8_t argument; // from is a register a callee takes, to the value a caller hands in it
} Hand;

typedef struct Build {
    Set *sets;
    size_t nsets, sets_cap;
    Hand *hands;
    size_t nhands, hands_cap;
} Build;

static uint32_t set_of(RcRecords *r, Build *b, uint32_t root) {
    if (r->record[root] != UINT32_MAX) return r->record[root];
    if (b->nsets == b->sets_cap) {
        size_t cap = b->sets_cap ? b->sets_cap * 2 : 256;
        Set *q = realloc(b->sets, cap * sizeof *q);
        if (!q) return UINT32_MAX;
        b->sets = q, b->sets_cap = cap;
    }
    b->sets[b->nsets] = (Set){.last_func = UINT32_MAX};
    return r->record[root] = (uint32_t)b->nsets++;
}

// 1 when the field is new, 0 when it was there, -1 without memory.
static int put(Set *s, int64_t at, uint32_t bytes, uint32_t loads, uint32_t stores) {
    for (size_t k = 0; k < s->n; ++k)
        if (s->f[k].at == at && s->f[k].bytes == bytes) return s->f[k].loads += loads, s->f[k].stores += stores, 0;
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 4;
        RcField *q = realloc(s->f, cap * sizeof *q);
        if (!q) return -1;
        s->f = q, s->cap = cap;
    }
    s->f[s->n++] = (RcField){.at = at, .bytes = bytes, .loads = loads, .stores = stores};
    return 1;
}

static void build_free(Build *b) {
    for (size_t x = 0; x < b->nsets; ++x) free(b->sets[x].f);
    free(b->sets), free(b->hands);
}

static int by_size(const void *a, const void *b) { // the most fields first, then as they were
    const Hand *x = a, *y = b;
    if (x->shift != y->shift) return x->shift > y->shift ? -1 : 1;
    return x->from != y->from ? (x->from < y->from ? -1 : 1) : x->to != y->to ? (x->to < y->to ? -1 : 1) : 0;
}

// Whether two records may be one structure: no field of one lies across a different field of the
// other, and they have RC_AGREE fields in common. Without the second a record of which little is
// known (an address only handed on) agrees with every structure and joins them all.
#define RC_AGREE 2
static int agree(const Set *a, const Set *b) {
    unsigned same = 0;
    for (size_t i = 0; i < a->n; ++i)
        for (size_t k = 0; k < b->n; ++k) {
            const RcField *x = &a->f[i], *y = &b->f[k];
            if (x->at == y->at && x->bytes == y->bytes) same++;
            else if (x->at < y->at + y->bytes && y->at < x->at + x->bytes) return 0;
        }
    return same >= RC_AGREE;
}

// Whether no known path leads to the block: one would only if a callee that was never seen to return
// did (stack.h, RC_SP_WEAK). After a call that does not return, what follows is other code, read with
// the registers of code that never gets there: a call there hands nothing on and a read there reads
// nothing. (Its own loads and stores still count: such a block may be reached after all.)
static int unreached(const RcStack *st, size_t fi, uint32_t block) {
    const RcFuncStack *fs = &st->funcs[fi];
    return fs->in && (fs->in[block].kind == RC_SP_WEAK || fs->in[block].kind == RC_SP_UNSEEN);
}

#define RC_RECORD_FIELDS 512 // a class takes no more from its callees: something went round and round

static int results(RcRecords *r);
static int field_types(RcRecords *r);

enum { RC_READ = 1, RC_READ_HERE = 2 };

// Whether the value is made in a block no known path reaches. Where paths meet, what comes from
// there is left out: it is other code's value, which the code that does get there never sees.
static int from_unreached(const RcStack *st, size_t fi, const RcSsa *s, RcValue v) {
    uint32_t nblocks = s->f->nblocks, nops = s->base[nblocks];
    if (v == RC_NO_VALUE) return 0;
    if (v >= nops) return s->defs[v - nops].kind != RC_DEF_ENTRY && unreached(st, fi, s->defs[v - nops].block);
    uint32_t lo = 0, hi = nblocks;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s->base[mid] <= v) lo = mid;
        else hi = mid;
    }
    return unreached(st, fi, lo);
}

// Whether something looks at what the GET `k` of the block reads: any use of it but being put away in
// the function's own frame (a register saved there, or pushed only to keep the stack aligned).
static int looked_at(const RcStack *st, size_t fi, uint32_t block, uint32_t k) {
    const RcSsa *s = &st->v->funcs[fi].ssa;
    const IrBlock *b = s->f->blocks[block];
    const IrGuest *g = s->f->guest;
    for (uint32_t u = k + 1; u < b->nops; ++u) {
        const IrOp *op = &b->ops[u];
        RcSp at = op->a != IR_NONE ? st->funcs[fi].of[s->base[block] + op->a] : (RcSp){RC_SP_NOT, 0, 0};
        int saved = op->op == IR_STORE && at.kind == RC_SP_PLUS && g->stack_offset_count && at.base == g->stack_offsets[0];
        if (op->a == k || op->c == k || (op->b == k && !saved)) return 1;
    }
    return b->term.cond == k || b->term.target == k;
}

int rc_records_build(RcRecords *r, const RcStack *st) {
    const RcProgram *p = st->v->p;
    Build b = {0};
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
    r->nnodes = n;
    r->parent = malloc((n ? n : 1) * sizeof *r->parent);
    r->delta = calloc(n ? n : 1, sizeof *r->delta);
    r->record = malloc((n ? n : 1) * sizeof *r->record);
    r->framed = calloc(n ? n : 1, 1);
    r->read = calloc(n ? n : 1, 1);
    if (!r->parent || !r->delta || !r->record || !r->framed || !r->read) return rc_records_destroy(r), -1;
    for (uint32_t x = 0; x < n; ++x) r->parent[x] = x, r->record[x] = UINT32_MAX;

    // Inside each function: every value with what it is a copy of or a sum with; a PHI with what
    // comes together in it.
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *fv = &st->v->funcs[i];
        const RcSsa *s = &fv->ssa;
        // What a call, a helper or a jump keeps of a register holds after it what it held before
        // (stack.h); where paths meet, a register that held an address in the frame on each still does.
        RcValue *before = malloc((s->ndefs ? s->ndefs : 1) * sizeof *before);
        if (!before) return rc_records_destroy(r), -1;
        rc_ssa_before(s, before);
        uint32_t ndefs0 = s->base[s->f->nblocks];
        for (int more = 1; more;) {
            more = 0;
            for (size_t k = 0; k < s->ndefs; ++k) {
                const RcDef *def = &s->defs[k];
                const RcSp *of = &st->funcs[i].of[ndefs0 + k];
                int64_t d = 0;
                int is = (of->kind == RC_SP_PLUS || of->kind == RC_SP_WEAK) && s->f->guest->stack_offset_count && of->base == s->f->guest->stack_offsets[0];
                if (r->framed[r->first[i] + ndefs0 + k] || fv->slots.slots[def->slot].bytes != 8) continue;
                if (!is && def->kind == RC_DEF_AFTER && rc_stack_carried(st, i, def)) is = is_stack(r, i, s, origin(r, s, before[k], &d));
                if (!is && def->kind == RC_DEF_PHI) {
                    uint32_t n = 0;
                    is = 1;
                    for (uint32_t a = 0; a < def->nargs && is; ++a) {
                        RcValue o = origin(r, s, s->phi_args[def->args + a], &d);
                        if (o == ndefs0 + k) continue;
                        is = is_stack(r, i, s, o), n++;
                    }
                    is = is && n;
                }
                if (is) r->framed[r->first[i] + ndefs0 + k] = 1, more = 1;
            }
        }
        uint32_t nops = s->base[s->f->nblocks];
        for (RcValue v = 0; v < nops; ++v) {
            int64_t d = 0;
            RcValue o = origin(r, s, v, &d);
            if (o != RC_NO_VALUE && o != v) join(r, r->first[i] + v, r->first[i] + o, d);
        }
        // What comes together where paths meet is one thing only where somebody reads it there: a
        // register that held one thing on one path and another on the other, and is dead, is not.
        // (RC_READ_HERE: the function itself or a callee, not only a caller it is returned to.)
        // read[k]: the function reads the definition k, hands it to a callee or returns it; or
        // one that is read is it (where paths meet, or kept through a call).
        const RcFuncStack *fs = &st->funcs[i];
        const RcFunc *f = p->funcs[i];
        uint8_t *read = calloc(s->ndefs + 1, 1);
        if (!read) return free(before), rc_records_destroy(r), -1;
        for (uint32_t bi = 0; bi < f->nblocks; ++bi)
            for (RcValue v = s->base[bi]; !unreached(st, i, bi) && v < s->base[bi] + f->blocks[bi]->nops; ++v)
                if (s->reach[v] != RC_NO_VALUE && s->reach[v] >= nops) read[s->reach[v] - nops] |= looked_at(st, i, bi, v - s->base[bi]) ? RC_READ | RC_READ_HERE : RC_READ;
        for (uint32_t e = p->calls_of[i]; e < p->calls_of[i + 1]; ++e) {
            const RcValue *pre = fs->pre + (size_t)f->calls[p->calls[e].site].block * fv->slots.n;
            if (unreached(st, i, f->calls[p->calls[e].site].block)) continue;
            for (size_t t = 0; t < fv->slots.n; ++t)
                if (pre[t] != RC_NO_VALUE && pre[t] >= nops && rc_stack_bit(st->funcs[p->calls[e].callee].takes, fv->slots.slots[t].offset)) read[pre[t] - nops] = RC_READ | RC_READ_HERE;
        }
        size_t at = 0;
        for (uint32_t bi = 0; bi < f->nblocks; ++bi) {
            RcLeave leave;
            if (!rc_stack_leave(st, i, bi, &at, &leave) || !leave.callers) continue;
            for (size_t t = 0; t < fv->slots.n; ++t) {
                RcValue w = fs->pre[(size_t)bi * fv->slots.n + t];
                if (w != RC_NO_VALUE && w >= nops && rc_stack_bit(fs->gives, fv->slots.slots[t].offset)) read[w - nops] |= RC_READ;
            }
        }
        for (int more = 1; more;) {
            more = 0;
            for (size_t k = 0; k < s->ndefs; ++k) {
                const RcDef *def = &s->defs[k];
                if (!read[k]) continue;
                for (uint32_t a = 0; def->kind == RC_DEF_PHI && a < def->nargs; ++a) {
                    RcValue w = s->phi_args[def->args + a];
                    if (w != RC_NO_VALUE && w >= nops && (read[w - nops] | read[k]) != read[w - nops]) read[w - nops] |= read[k], more = 1;
                }
                RcValue w = def->kind == RC_DEF_AFTER && rc_stack_carried(st, i, def) ? before[k] : RC_NO_VALUE;
                if (w != RC_NO_VALUE && w >= nops && (read[w - nops] | read[k]) != read[w - nops]) read[w - nops] |= read[k], more = 1;
            }
        }
        // A definition that is always one and the same value, whichever path leads to it: what is kept
        // through a call, a helper or a jump is what was there before, and where paths meet with the
        // same value on each it is that value. That is known, not read. is[k]: RC_NO_VALUE not yet
        // known, the definition itself when paths bring different values, else the value.
        RcValue *is = malloc((s->ndefs ? s->ndefs : 1) * sizeof *is);
        if (!is) return free(before), free(read), rc_records_destroy(r), -1;
        for (size_t k = 0; k < s->ndefs; ++k) is[k] = RC_NO_VALUE;
        for (int more = 1; more;) {
            more = 0;
            for (size_t k = 0; k < s->ndefs; ++k) {
                const RcDef *def = &s->defs[k];
                RcValue x = RC_NO_VALUE, self = nops + (RcValue)k;
                if (is[k] == self) continue;
                int kept = def->kind == RC_DEF_AFTER && before[k] != RC_NO_VALUE && rc_stack_carried(st, i, def);
                if (def->kind == RC_DEF_ENTRY || (def->kind == RC_DEF_AFTER && !kept)) x = self;
                for (uint32_t a = 0; a < (kept ? 1u : def->kind == RC_DEF_PHI ? def->nargs : 0u); ++a) {
                    int64_t d = 0;
                    RcValue w = kept ? before[k] : s->phi_args[def->args + a], o = w == RC_NO_VALUE ? w : origin(r, s, w, &d), y;
                    if (w == RC_NO_VALUE || (!kept && from_unreached(st, i, s, w))) continue;
                    y = d || o == RC_NO_VALUE ? w : o >= nops ? is[o - nops] : o;
                    if (y == RC_NO_VALUE || y == self) continue;
                    if (x == RC_NO_VALUE) x = y;
                    else if (x != y) { x = self; break; }
                }
                if (x != is[k]) is[k] = x, more = 1;
            }
        }
        for (size_t k = 0; k < s->ndefs; ++k) {
            RcValue self = nops + (RcValue)k;
            if (is[k] == RC_NO_VALUE || is[k] == self || fv->slots.slots[s->defs[k].slot].bytes != 8 || fv->slots.slots[s->defs[k].slot].flag) continue;
            if (!is_stack(r, i, s, self) && !is_const(s, is[k]) && !is_stack(r, i, s, is[k])) join(r, self + r->first[i], r->first[i] + is[k], 0);
        }
        free(before);
        for (size_t k = 0; k < s->ndefs; ++k) {
            const RcDef *def = &s->defs[k];
            if (def->kind != RC_DEF_PHI || !read[k] || fv->slots.slots[def->slot].bytes != 8 || fv->slots.slots[def->slot].flag) continue;
            // Different values come together here. They are read as one thing where somebody reads it there;
            // not where they come out of more than one jump by address: what the code those jumps go to
            // reads of a register is not what each of them left in it.
            unsigned jumps = 0;
            for (uint32_t a = 0; a < def->nargs; ++a) {
                RcValue w = s->phi_args[def->args + a];
                jumps += w != RC_NO_VALUE && w >= nops && s->defs[w - nops].kind == RC_DEF_AFTER && s->defs[w - nops].after == RC_AFTER_JUMP;
            }
            if (is[k] != nops + (RcValue)k || jumps > 1) continue;
            for (uint32_t a = 0; a < def->nargs; ++a) {
                int64_t d = 0;
                RcValue o = origin(r, s, s->phi_args[def->args + a], &d);
                // A loop's counter comes together with itself plus a step: that is no record.
                if (o != RC_NO_VALUE && !d && !from_unreached(st, i, s, s->phi_args[def->args + a])) join(r, nops + (uint32_t)k + r->first[i], r->first[i] + o, 0);
            }
        }
        for (size_t k = 0; k < s->ndefs; ++k) r->read[r->first[i] + nops + k] = read[k];
        free(read), free(is);
    }
    // The accesses: each a field of its class, at its place from the class's root.
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFunc *f = p->funcs[i];
        for (uint32_t blk = 0; blk < f->nblocks; ++blk)
            for (uint32_t k = 0; k < f->blocks[blk]->nops; ++k) {
                const IrOp *op = &f->blocks[blk]->ops[k];
                uint32_t node;
                int64_t d, dr;
                if (!address(r, i, blk, k, &node, &d)) continue;
                uint32_t x = set_of(r, &b, find(r, node, &dr));
                IrType ty = (IrType)(op->op == IR_LOAD ? op->ty : op->sty);
                if (x == UINT32_MAX || put(&b.sets[x], d, ir_type_bytes(ty), op->op == IR_LOAD, op->op == IR_STORE) < 0)
                    return build_free(&b), rc_records_destroy(r), -1;
                if (b.sets[x].last_func != i) b.sets[x].funcs++, b.sets[x].last_func = (uint32_t)i;
                r->accesses++;
            }
    }
    // Across calls, one way: what a callee reaches through a register it takes, the value the
    // caller hands in it has too. (Not the other way: a callee that takes every kind of record
    // through one parameter would make them one.) An address of something inside (a value plus a
    // constant handed on) is of what is there, another record than the one around it: not handed.
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *fv = &st->v->funcs[i];
        const RcSsa *s = &fv->ssa;
        const RcFunc *f = s->f;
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
                    int64_t d = 0, d1, d2;
                    if (unreached(st, i, f->calls[site].block)) continue;
                    RcValue o = origin(r, s, st->funcs[i].pre[(size_t)f->calls[site].block * fv->slots.n + t], &d);
                    if (o == RC_NO_VALUE || is_const(s, o) || is_stack(r, i, s, o) || d) continue;
                    uint32_t to = set_of(r, &b, find(r, r->first[i] + o, &d1));
                    uint32_t from = set_of(r, &b, find(r, r->first[callee] + cnops + (uint32_t)k, &d2));
                    if (b.nhands == b.hands_cap) {
                        size_t cap = b.hands_cap ? b.hands_cap * 2 : 1024;
                        Hand *q = realloc(b.hands, cap * sizeof *q);
                        if (!q) return build_free(&b), rc_records_destroy(r), -1;
                        b.hands = q, b.hands_cap = cap;
                    }
                    if (to == UINT32_MAX || from == UINT32_MAX) return build_free(&b), rc_records_destroy(r), -1;
                    // The same address: the caller's root + d1 is the callee's root + d2.
                    if (from != to) b.hands[b.nhands++] = (Hand){from, to, 0, 1};
                }
            }
            // And what the callee reaches through an address it returns, the caller's value of
            // the register after the call has too.
            size_t csite = 0;
            for (uint32_t cb = 0; cb < cs->f->nblocks; ++cb) {
                RcLeave leave;
                if (!rc_stack_leave(st, callee, cb, &csite, &leave) || !leave.callers) continue;
                for (size_t ct = 0; ct < cv->slots.n; ++ct) {
                    const RcSlot *slot = &cv->slots.slots[ct];
                    if (slot->bytes != 8 || slot->v128 || !slot->local || !rc_stack_bit(st->funcs[callee].gives, slot->offset)) continue;
                    int64_t d = 0, d1, d2;
                    RcValue o = origin(r, cs, st->funcs[callee].pre[(size_t)cb * cv->slots.n + ct], &d);
                    if (o == RC_NO_VALUE || is_const(cs, o) || is_stack(r, callee, cs, o) || d) continue;
                    for (size_t k = 0; k < s->ndefs; ++k) {
                        const RcDef *def = &s->defs[k];
                        if (def->kind != RC_DEF_AFTER || def->after != RC_AFTER_CALL || def->block != f->calls[site].block || unreached(st, i, def->block)) continue;
                        if (fv->slots.slots[def->slot].offset != slot->offset || fv->slots.slots[def->slot].bytes != 8) continue;
                        uint32_t from = set_of(r, &b, find(r, r->first[callee] + o, &d2));
                        uint32_t to = set_of(r, &b, find(r, r->first[i] + s->base[f->nblocks] + (uint32_t)k, &d1));
                        if (b.nhands == b.hands_cap) {
                            size_t cap = b.hands_cap ? b.hands_cap * 2 : 1024;
                            Hand *q = realloc(b.hands, cap * sizeof *q);
                            if (!q) return build_free(&b), rc_records_destroy(r), -1;
                            b.hands = q, b.hands_cap = cap;
                        }
                        if (to == UINT32_MAX || from == UINT32_MAX) return build_free(&b), rc_records_destroy(r), -1;
                        if (from != to) b.hands[b.nhands++] = (Hand){from, to, 0, 0};
                    }
                }
            }
        }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t h = 0; h < b.nhands; ++h) {
            const Set *from = &b.sets[b.hands[h].from];
            Set *to = &b.sets[b.hands[h].to];
            for (size_t k = 0; k < from->n && to->n < RC_RECORD_FIELDS; ++k) {
                // What the caller's own code reads and writes there stands: a callee that takes the address as
                // bytes (to copy, to clear) says nothing of the fields.
                int64_t at = from->f[k].at + b.hands[h].shift;
                int across = 0;
                for (size_t q = 0; q < to->n && !across; ++q)
                    across = to->f[q].loads + to->f[q].stores && (to->f[q].at != at || to->f[q].bytes != from->f[k].bytes) &&
                             to->f[q].at < at + (int64_t)from->f[k].bytes && at < to->f[q].at + (int64_t)to->f[q].bytes;
                if (across) continue;
                int got = put(to, from->f[k].at + b.hands[h].shift, from->f[k].bytes, 0, 0);
                if (got < 0) return build_free(&b), rc_records_destroy(r), -1;
                changed |= got;
                from = &b.sets[b.hands[h].from];
            }
        }
    }
    // The records: the classes with a field.
    r->records = calloc(b.nsets ? b.nsets : 1, sizeof *r->records);
    if (!r->records) return build_free(&b), rc_records_destroy(r), -1;
    r->nrecords = b.nsets;
    for (size_t x = 0; x < b.nsets; ++x) {
        RcRecord *rec = &r->records[x];
        Set *set = &b.sets[x];
        size_t own = 0, m = 0;
        rec->fields = set->f, rec->nfields = set->n, rec->funcs = set->funcs;
        set->f = NULL;
        if (!rec->nfields) continue;
        qsort(rec->fields, rec->nfields, sizeof *rec->fields, by_place);
        for (size_t k = 0; k < rec->nfields; ++k) {
            own += rec->fields[k].loads + rec->fields[k].stores;
            if (m && rec->fields[k].at < rec->fields[m - 1].at + rec->fields[m - 1].bytes) rec->mixed = 1;
            m++;
        }
        if (rec->nfields >= 2) r->placed += own;
    }
    // The fields of each record that are declared.
    for (size_t x = 0; x < r->nrecords; ++x) {
        r->records[x].layout = UINT32_MAX, r->records[x].as = (uint32_t)x;
        if (r->records[x].nfields) declare(&r->records[x]);
    }
    // The structures: the value a caller hands and the register its callee takes are addresses of
    // one structure where their declared fields agree (none of the one overlaps one of the other
    // that is not the same); where they do not, the callee takes more than one kind there, or the
    // two are something else, and they stay apart. The hands whose records have the most fields
    // come first, so that the big ones find each other before something small stands between.
    uint32_t *kind = malloc((r->nrecords ? r->nrecords : 1) * sizeof *kind);
    Set *has = calloc(r->nrecords ? r->nrecords : 1, sizeof *has);
    if (!kind || !has) return free(kind), free(has), build_free(&b), rc_records_destroy(r), -1;
    int failed = 0;
    for (size_t x = 0; x < r->nrecords; ++x) {
        kind[x] = (uint32_t)x;
        for (size_t k = 0; k < r->records[x].nfields; ++k)
            if (r->records[x].fields[k].declared) failed |= put(&has[x], r->records[x].fields[k].at, r->records[x].fields[k].bytes, 0, 0) < 0;
    }
    size_t nargs = 0;
    for (size_t h = 0; h < b.nhands; ++h)
        if (has[b.hands[h].from].n && has[b.hands[h].to].n) {
            b.hands[nargs] = b.hands[h];
            b.hands[nargs++].shift = (int64_t)(has[b.hands[h].from].n < has[b.hands[h].to].n ? has[b.hands[h].from].n : has[b.hands[h].to].n);
        }
    qsort(b.hands, nargs, sizeof *b.hands, by_size);
    for (size_t h = 0; !failed && h < nargs; ++h) {
        uint32_t x = b.hands[h].from, y = b.hands[h].to;
        while (kind[x] != x) x = kind[x] = kind[kind[x]];
        while (kind[y] != y) y = kind[y] = kind[kind[y]];
        if (x == y || !agree(&has[x], &has[y])) continue;
        kind[x] = y;
        for (size_t k = 0; k < has[x].n; ++k) failed |= put(&has[y], has[x].f[k].at, has[x].f[k].bytes, 0, 0) < 0;
    }
    build_free(&b);
    // A structure of two or more fields is one more record, after the others, that those of its
    // kind are written as.
    size_t nstructs = 0;
    for (size_t x = 0; x < r->nrecords; ++x) nstructs += kind[x] == x && has[x].n >= 2;
    RcRecord *grown = failed ? NULL : realloc(r->records, (r->nrecords + nstructs + 1) * sizeof *grown);
    const RcRecord **order = malloc((nstructs ? nstructs : 1) * sizeof *order);
    r->layouts = malloc((nstructs ? nstructs : 1) * sizeof *r->layouts);
    if (!grown || !order || !r->layouts) {
        for (size_t x = 0; x < r->nrecords; ++x) free(has[x].f);
        return free(kind), free(has), free(order), rc_records_destroy(r), -1;
    }
    r->records = grown;
    for (size_t x = 0; x < r->nrecords; ++x) {
        if (kind[x] != x || has[x].n < 2) continue;
        RcRecord *made = &r->records[r->nrecords + r->nstructs];
        *made = (RcRecord){.fields = has[x].f, .nfields = has[x].n, .layout = UINT32_MAX};
        has[x].f = NULL;
        qsort(made->fields, made->nfields, sizeof *made->fields, by_place);
        for (size_t k = 0; k < made->nfields; ++k) made->fields[k].declared = 1;
        made->as = (uint32_t)(r->nrecords + r->nstructs);
        has[x].funcs = made->as; // (the Set's count is not used here: where its structure is)
        order[r->nstructs++] = made;
    }
    for (size_t x = 0; x < r->nrecords; ++x) {
        uint32_t root = (uint32_t)x;
        while (kind[root] != root) root = kind[root];
        if (has[root].n >= 2 && has[x].n) r->records[x].as = has[root].funcs;
    }
    for (size_t x = 0; x < r->nrecords; ++x) free(has[x].f);
    free(kind), free(has);
    // The layouts: the structures in the order of their fields, the same ones next to each other.
    qsort(order, r->nstructs, sizeof *order, by_layout);
    for (size_t k = 0; k < r->nstructs; ++k) {
        if (!k || by_layout(&order[k - 1], &order[k])) r->layouts[r->nlayouts++] = (uint32_t)(order[k] - r->records);
        r->records[order[k] - r->records].layout = (uint32_t)r->nlayouts - 1;
    }
    free(order);
    if (field_types(r) || results(r)) return rc_records_destroy(r), -1;
    return 0;
}

int rc_records_field(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *layout, int64_t *at) {
    uint32_t record;
    if (!rc_records_of(r, fi, block, k, &record, at)) return 0;
    const RcRecord *rec = &r->records[r->records[record].as];
    if (rec->layout == UINT32_MAX) return 0;
    const IrOp *op = &r->s->v->p->funcs[fi]->blocks[block]->ops[k];
    uint32_t bytes = ir_type_bytes((IrType)(op->op == IR_LOAD ? op->ty : op->sty));
    for (size_t f = 0; f < rec->nfields; ++f)
        if (rec->fields[f].declared && rec->fields[f].at == *at && rec->fields[f].bytes == bytes) return *layout = rec->layout, 1;
    return 0;
}

int rc_records_pointer(const RcRecords *r, size_t fi, uint32_t block, uint32_t v, uint32_t *layout) {
    return rc_records_value(r, fi, r->s->v->funcs[fi].ssa.base[block] + v, layout);
}

int rc_records_value(const RcRecords *r, size_t fi, RcValue v, uint32_t *layout) {
    const RcSsa *s = &r->s->v->funcs[fi].ssa;
    int64_t d = 0, dr;
    RcValue o = origin(r, s, v, &d);
    if (o == RC_NO_VALUE || d || is_const(s, o) || is_stack(r, fi, s, o)) return 0;
    uint32_t root = find(r, r->first[fi] + o, &dr);
    if (r->record[root] == UINT32_MAX) return r->held && r->held[root] ? (*layout = r->held[root] - 1, 1) : 0;
    *layout = r->records[r->records[r->record[root]].as].layout;
    return *layout != UINT32_MAX;
}

void rc_records_declare(const RcRecords *r, uint8_t *used, FILE *out) {
    for (int more = 1; used && more;) { // what a declared field holds an address of
        more = 0;
        for (size_t l = 0; l < r->nlayouts; ++l) {
            const RcRecord *rec = &r->records[r->layouts[l]];
            for (size_t f = 0; used[l] && f < rec->nfields; ++f)
                if (rec->fields[f].declared && rec->fields[f].points && !used[rec->fields[f].points - 1]) used[rec->fields[f].points - 1] = 1, more = 1;
        }
    }
    for (size_t l = 0; l < r->nlayouts; ++l)
        if (!used || used[l]) fprintf(out, "struct s%zu;\n", l);
    fputs("\n", out);
    for (size_t l = 0; l < r->nlayouts; ++l) {
        if (used && !used[l]) continue;
        const RcRecord *rec = &r->records[r->layouts[l]];
        int64_t end = 0;
        fprintf(out, "struct s%zu {\n", l);
        for (size_t f = 0; f < rec->nfields; ++f) {
            const RcField *x = &rec->fields[f];
            if (!x->declared) continue;
            if (x->at > end) fprintf(out, "    unsigned char at_%" PRIx64 "[%" PRId64 "];\n", (uint64_t)end, x->at - end);
            if (x->bytes == 16) fprintf(out, "    IrV128 f_%" PRIx64 ";\n", (uint64_t)x->at);
            else if (x->points) fprintf(out, "    struct s%" PRIu32 " *f_%" PRIx64 ";\n", x->points - 1, (uint64_t)x->at);
            else fprintf(out, "    uint%u_t f_%" PRIx64 ";\n", 8 * x->bytes, (uint64_t)x->at);
            end = x->at + x->bytes;
        }
        fprintf(out, "} __attribute__((packed));\n#define S%zu(address) ((struct s%zu *)(uintptr_t)(address))\n\n", l, l);
    }
}

int rc_records_of(const RcRecords *r, size_t fi, uint32_t block, uint32_t k, uint32_t *record, int64_t *at) {
    uint32_t node;
    int64_t d, dr;
    if (!address(r, fi, block, k, &node, &d)) return 0;
    uint32_t root = find(r, node, &dr);
    if (r->record[root] == UINT32_MAX || !r->records[r->record[root]].nfields) return 0;
    *record = r->record[root];
    *at = d;
    return 1;
}

int rc_records_parameter(const RcRecords *r, size_t fi, uint32_t offset, uint32_t *record, int64_t *at) {
    const RcFuncValues *fv = &r->s->v->funcs[fi];
    const RcSsa *s = &fv->ssa;
    uint32_t nops = s->base[s->f->nblocks];
    for (size_t k = 0; k < s->ndefs; ++k) {
        int64_t d;
        if (s->defs[k].kind != RC_DEF_ENTRY || fv->slots.slots[s->defs[k].slot].offset != offset || fv->slots.slots[s->defs[k].slot].bytes != 8) continue;
        uint32_t root = find(r, r->first[fi] + nops + (uint32_t)k, &d);
        if (r->record[root] == UINT32_MAX || !r->records[r->record[root]].nfields) return 0;
        *record = r->record[root];
        *at = 0;
        return 1;
    }
    return 0;
}

void rc_records_print(const RcRecords *r, FILE *out) {
    const RcProgram *p = r->s->v->p;
    for (size_t x = 0; x < r->nrecords; ++x) {
        const RcRecord *rec = &r->records[x];
        if (!rec->nfields) continue;
        fprintf(out, "record %zu: %zu fields, accessed in %" PRIu32 " functions%s", x, rec->nfields, rec->funcs,
                rec->mixed ? "; fields overlap" : "");
        if (r->records[rec->as].layout != UINT32_MAX) fprintf(out, "; s%" PRIu32, r->records[rec->as].layout);
        fputs("\n", out);
        for (size_t k = 0; k < rec->nfields; ++k) {
            fprintf(out, "  %s%#" PRIx64 " %" PRIu32 " bytes: ", rec->fields[k].at < 0 ? "-" : "+",
                    (uint64_t)(rec->fields[k].at < 0 ? -rec->fields[k].at : rec->fields[k].at), rec->fields[k].bytes);
            if (rec->layout != UINT32_MAX && !rec->fields[k].declared) fputs("not in the layout; ", out);
            if (rec->fields[k].loads + rec->fields[k].stores) fprintf(out, "%" PRIu32 " loads, %" PRIu32 " stores\n", rec->fields[k].loads, rec->fields[k].stores);
            else fputs("a callee's\n", out);
        }
    }
    // The registers a function takes that are addresses of records.
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *fv = &r->s->v->funcs[i];
        for (size_t t = 0; t < fv->slots.n; ++t) {
            const RcSlot *slot = &fv->slots.slots[t];
            uint32_t record;
            int64_t at;
            if (slot->bytes != 8 || slot->v128 || !rc_stack_bit(r->s->funcs[i].takes, slot->offset)) continue;
            if (!rc_records_parameter(r, i, slot->offset, &record, &at)) continue;
            fprintf(out, "function %" PRIx64 " %s: record %" PRIu32 "\n", p->funcs[i]->entry, slot->name + 2, record);
        }
    }
}

uint32_t rc_records_result(const RcRecords *r, size_t fi) { return r && r->result ? r->result[fi] : UINT32_MAX; }

// The register a function's result is in, or UINT32_MAX: the first it gives.
static uint32_t result_register(const RcStack *st, size_t fi) {
    for (uint32_t o = 0; o / 8 < st->words * 64; o += 8)
        if (rc_stack_bit(st->funcs[fi].gives, o)) return o;
    return UINT32_MAX;
}

// One more structure for something: none yet (UINT32_MAX), that one, or more than one (UINT32_MAX - 1).
static void say(uint32_t *what, uint32_t layout) {
    if (*what == UINT32_MAX) *what = layout;
    else if (*what != layout) *what = UINT32_MAX - 1;
}

static int results(RcRecords *r) {
    const RcStack *st = r->s;
    const RcProgram *p = st->v->p;
    uint32_t *own = malloc((p->nfuncs + 1) * sizeof *own), *used = malloc((p->nfuncs + 1) * sizeof *used), layout;
    uint8_t *wanted = calloc(p->nfuncs + 1, 1); // some caller reads the result
    if (!own || !used || !wanted) return free(own), free(used), free(wanted), -1;
    for (size_t i = 0; i < p->nfuncs; ++i) own[i] = used[i] = UINT32_MAX;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFuncValues *fv = &st->v->funcs[i];
        const RcSsa *s = &fv->ssa;
        const RcFunc *f = s->f;
        uint32_t nops = s->base[f->nblocks], reg = result_register(st, i);
        size_t at = 0;
        for (uint32_t bi = 0; reg != UINT32_MAX && bi < f->nblocks; ++bi) {
            RcLeave leave;
            if (!rc_stack_leave(st, i, bi, &at, &leave) || !leave.callers || unreached(st, i, bi)) continue;
            for (size_t t = 0; t < fv->slots.n; ++t) {
                const RcSlot *slot = &fv->slots.slots[t];
                RcValue w = st->funcs[i].pre[(size_t)bi * fv->slots.n + t];
                if (slot->offset == reg && slot->bytes == 8 && !slot->v128 && w != RC_NO_VALUE && rc_records_value(r, i, w, &layout)) say(&own[i], layout);
            }
        }
        // What this function makes of the results of the functions it calls.
        uint32_t e = p->calls_of[i];
        for (size_t site = 0; site < f->ncalls; ++site) {
            for (; e < p->calls_of[i + 1] && p->calls[e].site < site; ++e) {}
            if (f->calls[site].indirect || e >= p->calls_of[i + 1] || p->calls[e].site != site || unreached(st, i, f->calls[site].block)) continue;
            uint32_t callee = p->calls[e].callee, its = result_register(st, callee);
            for (size_t k = 0; its != UINT32_MAX && k < s->ndefs; ++k) {
                const RcDef *def = &s->defs[k];
                const RcSlot *slot = &fv->slots.slots[def->slot];
                if (def->kind != RC_DEF_AFTER || def->after != RC_AFTER_CALL || def->block != f->calls[site].block) continue;
                // Only where the caller reads it: what a callee leaves in the register and nobody looks
                // at is no result, whatever the callee's own record of it says. (Handing it on to
                // its own caller unread is not reading it: every function would then read what its callees leave.)
                if (slot->offset != its || slot->bytes != 8 || slot->v128 || !(r->read[r->first[i] + nops + k] & RC_READ_HERE)) continue;
                wanted[callee] = 1;
                if (rc_records_value(r, i, nops + (RcValue)k, &layout)) say(&used[callee], layout);
            }
        }
    }
    for (size_t i = 0; i < p->nfuncs; ++i) {
        if (own[i] == UINT32_MAX) own[i] = used[i];
        if (own[i] == UINT32_MAX - 1 || !wanted[i]) own[i] = UINT32_MAX;
    }
    free(used), free(wanted);
    r->result = own;
    return 0;
}

int rc_records_declares(const RcRecords *r, uint32_t layout, int64_t at) {
    if (!r || layout >= r->nlayouts) return 0;
    const RcRecord *rec = &r->records[r->layouts[layout]];
    for (size_t f = 0; f < rec->nfields; ++f)
        if (rec->fields[f].declared && rec->fields[f].at == at) return 1;
    return 0;
}

static RcField *layout_field(const RcRecords *r, uint32_t layout, int64_t at) {
    if (!r || layout >= r->nlayouts) return NULL;
    RcRecord *rec = &r->records[r->layouts[layout]];
    for (size_t f = 0; f < rec->nfields; ++f)
        if (rec->fields[f].declared && rec->fields[f].at == at && rec->fields[f].bytes == 8) return &rec->fields[f];
    return NULL;
}

uint32_t rc_records_points(const RcRecords *r, uint32_t layout, int64_t at) {
    const RcField *x = layout_field(r, layout, at);
    return x && x->points ? x->points - 1 : UINT32_MAX;
}

// What each 8-byte field of a layout holds an address of: every load from it and store to it of
// which a structure is known. While a round runs points is 0 (nothing said), 1 + a layout, or
// UINT32_MAX (more than one). A value loaded from such a field, of which nothing else is known, is
// then an address of that structure, which may say what more fields hold: a few rounds, each from
// what the one before found.
static void field_round(RcRecords *r, uint32_t *held) {
    const RcStack *st = r->s;
    const RcProgram *p = st->v->p;
    for (size_t l = 0; l < r->nlayouts; ++l)
        for (size_t f = 0; f < r->records[r->layouts[l]].nfields; ++f) r->records[r->layouts[l]].fields[f].points = 0;
    for (int fill = 0; fill < 2; ++fill) {
        for (size_t i = 0; i < p->nfuncs; ++i) {
            const RcSsa *s = &st->v->funcs[i].ssa;
            const RcFunc *f = s->f;
            for (uint32_t bi = 0; bi < f->nblocks; ++bi) {
                const IrBlock *b = f->blocks[bi];
                for (uint32_t k = 0; !unreached(st, i, bi) && k < b->nops; ++k) {
                    const IrOp *op = &b->ops[k];
                    uint32_t layout, has;
                    int64_t at, d = 0, dr;
                    if (!((op->op == IR_LOAD && op->ty == IR_I64) || (op->op == IR_STORE && op->sty == IR_I64))) continue;
                    if (!rc_records_field(r, i, bi, k, &layout, &at)) continue;
                    RcField *x = layout_field(r, layout, at);
                    if (!x) continue;
                    RcValue v = s->base[bi] + (op->op == IR_LOAD ? k : op->b);
                    if (!fill) {
                        if (!rc_records_value(r, i, v, &has)) continue;
                        if (!x->points) x->points = has + 1;
                        else if (x->points != has + 1) x->points = UINT32_MAX;
                    } else if (op->op == IR_LOAD && x->points) { // the loaded value: of that structure, when it has no record of its own
                        RcValue o = origin(r, s, v, &d);
                        if (o == RC_NO_VALUE || d || is_const(s, o) || is_stack(r, i, s, o)) continue;
                        uint32_t root = find(r, r->first[i] + o, &dr);
                        if (r->record[root] != UINT32_MAX) continue;
                        if (!held[root]) held[root] = x->points;
                        else if (held[root] != x->points) held[root] = UINT32_MAX;
                    }
                }
            }
        }
        for (size_t l = 0; !fill && l < r->nlayouts; ++l) {
            RcRecord *rec = &r->records[r->layouts[l]];
            for (size_t f = 0; f < rec->nfields; ++f)
                if (rec->fields[f].points == UINT32_MAX) rec->fields[f].points = 0;
        }
    }
}

static int field_types(RcRecords *r) {
    uint32_t n = r->nnodes ? r->nnodes : 1;
    uint32_t *next = calloc(n, sizeof *next);
    r->held = calloc(n, sizeof *r->held);
    if (!next || !r->held) return free(next), -1;
    for (int round = 0; round < 6; ++round) {
        memset(next, 0, n * sizeof *next);
        field_round(r, next);
        int same = 1;
        for (uint32_t k = 0; k < n; ++k) {
            if (next[k] == UINT32_MAX) next[k] = 0; // loaded from fields that hold different structures
            same &= next[k] == r->held[k];
        }
        memcpy(r->held, next, n * sizeof *next);
        if (same) break;
    }
    free(next);
    return 0;
}

#include "switch.h"

#include <stdlib.h>
#include <string.h>

#include "arch/ir/ir_ops.h"

enum {
    WAY = 12,         // blocks a way is followed back
    WAYS = 512,       // ways looked at for a jump
    NODES = 1024,     // of the expressions along a way
    VALUES_LOG2 = 12, // x is tried from 0 to 2^this
    CONSTANTS = 48,   // of a way, tried in pairs
};

// An expression: an operation of the IR over others. IR_GET: the register where the way begins;
// IR_NOP: a value nothing is known of but that it is the same one (imm).
typedef struct Node {
    uint8_t op, ty, sty;
    uint32_t a, b, c;
    uint64_t imm;
} Node;
#define NO_NODE UINT32_MAX

typedef struct Step {
    uint32_t block, end; // the operations before `end` have run when the way leaves it
    uint8_t kind;        // RcEdgeKind it leaves by, to the step before; the first step: the jump
} Step;

typedef struct Search {
    const RcFunc *f;
    const RcSource *source;
    Step way[WAY];
    size_t nway;
    uint32_t *made; // the node of each value of the way's blocks, by made_of[step] + value
    uint32_t made_of[WAY + 1];
    Node nodes[NODES];
    uint64_t value[NODES];
    uint32_t stamp[NODES], now; // value[i] is of this trial when stamp[i] is now; now + 1: it has none
    size_t nnodes;
    uint32_t x;
    uint64_t x_is;
    size_t ways;
    int full, oom;
    uint64_t **at;
    size_t *n;
} Search;

static uint32_t node(Search *s, Node n) {
    if ((n.a == NO_NODE && n.op != IR_NOP && n.op != IR_GET && n.op != IR_CONST)) return NO_NODE;
    if (n.op == IR_TRUNC && (s->nodes[n.a].op == IR_ZEXT || s->nodes[n.a].op == IR_SEXT) && s->nodes[n.a].sty == n.ty) return s->nodes[n.a].a;
    if ((n.op == IR_TRUNC || n.op == IR_ZEXT) && n.ty == n.sty) return n.a;
    for (size_t i = 0; i < s->nnodes; ++i) {
        const Node *o = &s->nodes[i];
        if (o->op == n.op && o->ty == n.ty && o->sty == n.sty && o->a == n.a && o->b == n.b && o->c == n.c && o->imm == n.imm) return (uint32_t)i;
    }
    if (s->nnodes == NODES) return s->full = 1, NO_NODE;
    s->nodes[s->nnodes] = n;
    return (uint32_t)s->nnodes++;
}
static uint32_t unknown(Search *s, size_t step, uint32_t op, uint32_t offset, uint8_t ty) {
    return node(s, (Node){.op = IR_NOP, .ty = ty, .a = (uint32_t)step, .b = op, .c = offset});
}

static uint32_t of_value(Search *s, size_t step, IrValue v);

// What the register's bytes hold where operation k of the step's block runs.
static uint32_t of_register(Search *s, size_t step, uint32_t k, uint32_t offset, uint8_t ty) {
    uint32_t bytes = ir_bits((IrType)ty) / 8;
    for (;; k = s->way[++step].end) {
        const IrBlock *b = s->f->blocks[s->way[step].block];
        while (k-- > 0) {
            const IrOp *op = &b->ops[k];
            uint32_t from = 0, to = 0;
            if (op->op == IR_PUT) from = (uint32_t)op->imm, to = from + (op->sty == IR_V128 ? 16 : ir_bits((IrType)op->sty) / 8);
            else if (op->op == IR_LOAD_STATE) from = ir_state_span_offset(op->imm), to = from + ir_state_span_bytes(op->imm);
            else if ((op->op == IR_CALL || op->op == IR_CALL_IF) && ir_call_writes(b, op, offset, bytes)) from = offset, to = offset + bytes;
            if (to <= offset || offset + bytes <= from) continue;
            if (op->op != IR_PUT || op->sty == IR_V128 || from != offset || to < offset + bytes) return unknown(s, step, k, offset, ty);
            uint32_t v = of_value(s, step, op->a);
            return op->sty == ty ? v : node(s, (Node){.op = IR_TRUNC, .ty = ty, .sty = op->sty, .a = v, .b = NO_NODE, .c = NO_NODE});
        }
        if (step + 1 == s->nway) return node(s, (Node){.op = IR_GET, .ty = ty, .a = NO_NODE, .b = NO_NODE, .c = NO_NODE, .imm = offset});
    }
}

static int computes(uint8_t op) { // what trial() computes
    switch (op) {
    case IR_CONST: case IR_ADD: case IR_SUB: case IR_MUL: case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR: case IR_NOT: case IR_NEG: case IR_PARITY8:
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LTS: case IR_LEU: case IR_LES: case IR_SELECT:
    case IR_ZEXT: case IR_SEXT: case IR_TRUNC: case IR_ADDV: case IR_SUBV: return 1;
    default: return 0;
    }
}

static uint32_t of_value(Search *s, size_t step, IrValue v) {
    uint32_t *made = &s->made[s->made_of[step] + v];
    if (*made != NO_NODE) return *made;
    const IrOp *op = &s->f->blocks[s->way[step].block]->ops[v];
    if (op->op == IR_GET && op->ty != IR_V128) return *made = of_register(s, step, v, (uint32_t)op->imm, op->ty);
    int load = op->op == IR_LOAD;
    if (op->ty < IR_I8 || op->ty > IR_I64 || op->sty > IR_I64 || !(load || computes(op->op))) return *made = unknown(s, step, v, UINT32_MAX, op->ty);
    Node n = {.op = op->op, .ty = op->ty, .sty = op->sty, .a = NO_NODE, .b = NO_NODE, .c = NO_NODE, .imm = op->op == IR_CONST ? op->imm : 0};
    // (A load again from the same address may find something else there.)
    if (load) n.imm = (uint64_t)step << 32 | v;
    if (op->op != IR_CONST) {
        if ((op->a != IR_NONE && (n.a = of_value(s, step, op->a)) == NO_NODE) || (!load && op->b != IR_NONE && (n.b = of_value(s, step, op->b)) == NO_NODE) ||
            (!load && op->c != IR_NONE && (n.c = of_value(s, step, op->c)) == NO_NODE))
            return NO_NODE;
    }
    return *made = node(s, n);
}

// The expression's value with x_is for x (NO_NODE: with no x). 0 when it depends on anything else.
static int trial(Search *s, uint32_t i, uint64_t *v) {
    if (i == NO_NODE) return 0;
    if (i == s->x) return *v = s->x_is, 1;
    if (s->stamp[i] == s->now) return *v = s->value[i], 1;
    if (s->stamp[i] == s->now + 1) return 0;
    const Node *n = &s->nodes[i];
    IrType t = (IrType)n->ty, st = (IrType)n->sty;
    uint64_t a = 0, b = 0, c = 0, r = 0;
    s->stamp[i] = s->now + 1;
    if (n->op == IR_NOP || n->op == IR_GET) return 0;
    if ((n->a != NO_NODE && !trial(s, n->a, &a)) || (n->b != NO_NODE && !trial(s, n->b, &b)) || (n->c != NO_NODE && !trial(s, n->c, &c))) return 0;
    switch (n->op) {
    case IR_CONST: r = n->imm & ir_mask(t); break;
    case IR_ADD: r = ir_op_add(t, a, b); break;
    case IR_SUB: r = ir_op_sub(t, a, b); break;
    case IR_MUL: r = ir_op_mul(t, a, b); break;
    case IR_AND: r = ir_op_and(t, a, b); break;
    case IR_OR: r = ir_op_or(t, a, b); break;
    case IR_XOR: r = ir_op_xor(t, a, b); break;
    case IR_ANDN: r = ir_op_andn(t, a, b); break;
    case IR_SHL: r = ir_op_shl(t, a, b); break;
    case IR_SHR: r = ir_op_shr(t, a, b); break;
    case IR_SAR: r = ir_op_sar(t, a, b); break;
    case IR_ROL: r = ir_op_rol(t, a, b); break;
    case IR_ROR: r = ir_op_ror(t, a, b); break;
    case IR_NOT: r = ir_op_not(t, a); break;
    case IR_NEG: r = ir_op_neg(t, a); break;
    case IR_PARITY8: r = ir_op_parity8(a); break;
    case IR_EQ: r = ir_op_eq(st, a, b); break;
    case IR_NE: r = ir_op_ne(st, a, b); break;
    case IR_LTU: r = ir_op_ltu(st, a, b); break;
    case IR_LTS: r = ir_op_lts(st, a, b); break;
    case IR_LEU: r = ir_op_leu(st, a, b); break;
    case IR_LES: r = ir_op_les(st, a, b); break;
    case IR_ADDV: r = ir_op_addv(st, a, b); break;
    case IR_SUBV: r = ir_op_subv(st, a, b); break;
    case IR_SELECT: r = a ? b : c; break;
    case IR_ZEXT: r = ir_op_zext(st, a); break;
    case IR_SEXT: r = ir_op_sext(st, t, a); break;
    case IR_TRUNC: r = ir_op_trunc(t, a); break;
    case IR_LOAD: {
        unsigned char bytes[8];
        size_t size = ir_bits(t) / 8;
        if (!s->source->constant || s->source->constant(s->source->ctx, a, bytes, size) != size) return 0;
        r = ir_load_le(bytes, (unsigned)size);
        break;
    }
    default: return 0;
    }
    s->stamp[i] = s->now, s->value[i] = r;
    return *v = r, 1;
}
static void try_x(Search *s, uint64_t x) { s->now += 2, s->x_is = x; }

// Whether the way's branches let x through; *asked: how many of them ask it.
static int through(Search *s, unsigned *asked) {
    uint64_t v;
    *asked = 0;
    for (size_t i = 0; i < s->nway; ++i) {
        const Step *w = &s->way[i];
        const IrBlock *b = s->f->blocks[w->block];
        for (uint32_t k = 0; k < w->end; ++k) {
            if (b->ops[k].op != IR_EXIT_IF || !trial(s, of_value(s, i, b->ops[k].a), &v)) continue;
            ++*asked;
            if (v) return 0;
        }
        IrValue condition = IR_NONE;
        if (w->kind == RC_EDGE_TAKEN || w->kind == RC_EDGE_NOT_TAKEN) condition = b->term.cond;
        else if (w->kind == RC_EDGE_EXIT_IF) condition = b->ops[w->end].a;
        if (i == 0 || condition == IR_NONE || !trial(s, of_value(s, i, condition), &v)) continue;
        ++*asked;
        if (!v != (w->kind == RC_EDGE_NOT_TAKEN)) return 0;
    }
    return 1;
}

static int add(Search *s, uint64_t pc) {
    for (size_t i = 0; i < *s->n; ++i)
        if ((*s->at)[i] == pc) return 0;
    uint64_t *p = realloc(*s->at, (*s->n + 1) * sizeof *p);
    if (!p) return s->oom = 1, -1;
    *s->at = p;
    p[(*s->n)++] = pc;
    return 0;
}

static int is_code(const Search *s, uint64_t pc) {
    IrBlock b;
    ir_block_init(&b, s->f->guest);
    int is = !s->source->lift(s->source->ctx, &b, pc) && !b.oom;
    ir_block_destroy(&b);
    return is;
}

// The places node `to` gives for every x let through, when there are few and all are code: added
// (`put`), or only looked at. *asked: whether a branch asks x at all.
static int all_of(Search *s, uint32_t to, uint32_t x, int put, int *asked) {
    unsigned bits = ir_bits((IrType)s->nodes[x].ty), n;
    uint64_t v, last = 0, mask = ir_mask((IrType)s->nodes[x].ty);
    s->x = x, *asked = 0;
    try_x(s, 0);
    if (!trial(s, to, &v)) { // it may read past a table with this x and not with others: look at what it is made of
        uint32_t stack[NODES];
        size_t depth = 0;
        static const uint8_t done = 1;
        uint8_t seen[NODES] = {0};
        stack[depth++] = to, seen[to] = done;
        while (depth) {
            uint32_t i = stack[--depth];
            if (i == x) continue;
            const Node *d = &s->nodes[i];
            if (d->op == IR_NOP || d->op == IR_GET) return 0;
            const uint32_t from[3] = {d->a, d->b, d->c};
            for (int k = 0; k < 3; ++k)
                if (from[k] != NO_NODE && !seen[from[k]]) seen[from[k]] = done, stack[depth++] = from[k];
        }
    }
    if (bits > VALUES_LOG2) {
        // None beyond those that are tried one by one: not at a power of two or near it, nor at what
        // the way's constants, by themselves, added or subtracted, come to, or next to that.
        for (unsigned k = VALUES_LOG2; k < bits; ++k)
            for (int d = -1; d <= 1; ++d)
                for (int neg = 0; neg < 2; ++neg) {
                    uint64_t y = ((neg ? 0 - (UINT64_C(1) << k) : UINT64_C(1) << k) + (uint64_t)(int64_t)d) & mask;
                    try_x(s, y);
                    if (y >> VALUES_LOG2 && through(s, &n)) return 0;
                }
        uint64_t constant[CONSTANTS + 1] = {0};
        size_t nconstants = 1;
        for (size_t i = 0; i < s->nnodes; ++i)
            if (s->nodes[i].op == IR_CONST) {
                if (nconstants > CONSTANTS) return 0;
                constant[nconstants++] = s->nodes[i].imm;
            }
        for (size_t i = 0; i < nconstants; ++i)
            for (size_t k = 0; k < nconstants; ++k)
                for (int d = -1; d <= 1; ++d)
                    for (int neg = 0; neg < 4; ++neg) {
                        uint64_t y = ((neg & 1 ? 0 - constant[i] : constant[i]) + (neg & 2 ? 0 - constant[k] : constant[k]) + (uint64_t)(int64_t)d) & mask;
                        try_x(s, y);
                        if (y >> VALUES_LOG2 && through(s, &n)) return 0;
                    }
    }
    uint64_t end = bits > VALUES_LOG2 ? UINT64_C(1) << VALUES_LOG2 : UINT64_C(1) << bits;
    for (uint64_t y = 0; y < end; ++y) {
        try_x(s, y);
        int go = through(s, &n);
        if (n) *asked = 1;
        if (!go) continue;
        if (!trial(s, to, &v)) return 0;
        if (v != last && !put && !is_code(s, v)) return 0;
        if (put && add(s, v)) return 0;
        last = v;
    }
    return 1;
}

// What the way so far says: 1 when it says where the jump goes (*x: by which value), 2 when it
// does and no branch on it asked (one before it may).
static int says(Search *s, uint32_t *to, uint32_t *x) {
    size_t total = 0;
    for (size_t i = 0; i < s->nway; ++i) s->made_of[i] = (uint32_t)total, total += s->f->blocks[s->way[i].block]->nops;
    uint32_t *made = realloc(s->made, (total + 1) * sizeof *made);
    if (!made) return s->oom = 1, 0;
    s->made = made;
    memset(made, 0xff, (total + 1) * sizeof *made);
    memset(s->stamp, 0, sizeof s->stamp);
    s->now = 2, s->nnodes = 0, s->full = 0;
    uint64_t v;
    unsigned n;
    *to = of_value(s, 0, s->f->blocks[s->way[0].block]->term.target);
    if (*to == NO_NODE || s->full) return 0;
    s->x = NO_NODE;
    try_x(s, 0);
    if (trial(s, *to, &v)) return *x = NO_NODE, is_code(s, v);
    size_t targets = s->nnodes; // the nodes the target is made of
    try_x(s, 0);
    through(s, &n); // the conditions' nodes, made before they are tried
    for (size_t i = 0; i < s->nway; ++i) {
        const IrBlock *b = s->f->blocks[s->way[i].block];
        for (uint32_t k = 0; k < s->way[i].end; ++k)
            if (b->ops[k].op == IR_EXIT_IF) of_value(s, i, b->ops[k].a);
        if (i && (s->way[i].kind == RC_EDGE_TAKEN || s->way[i].kind == RC_EDGE_NOT_TAKEN)) of_value(s, i, b->term.cond);
        if (i && s->way[i].kind == RC_EDGE_EXIT_IF) of_value(s, i, b->ops[s->way[i].end].a);
    }
    if (s->full) return 0;
    for (size_t i = targets; i-- > 0;) { // from the target towards what it is made of
        int asked;
        if (s->nodes[i].op == IR_CONST || i == *to || !all_of(s, *to, (uint32_t)i, 0, &asked)) continue;
        *x = (uint32_t)i;
        return asked ? 1 : 2;
    }
    return 0;
}

static int found(Search *s) {
    uint32_t to, x;
    uint64_t v;
    int how = says(s, &to, &x), asked;
    if (!how) return 0;
    if (x != NO_NODE) return all_of(s, to, x, 1, &asked);
    s->x = NO_NODE;
    try_x(s, 0);
    return trial(s, to, &v) && !add(s, v);
}

// Whether every way that ends as s->way does says where the jump goes; what they say is added.
static int follow(Search *s) {
    uint32_t to, x;
    if (++s->ways > WAYS) return 0;
    int how = says(s, &to, &x);
    if (s->oom) return 0;
    if (how == 1) return found(s);
    const Step *last = &s->way[s->nway - 1];
    uint32_t at = last->block;
    int ends = s->nway == WAY || s->f->in[at] == s->f->in[at + 1] || s->f->blocks[at]->pc == s->f->entry;
    for (uint32_t e = s->f->in[at]; !ends && e < s->f->in[at + 1]; ++e) {
        uint8_t kind = s->f->edges[s->f->by_to[e]].kind;
        ends = kind == RC_EDGE_AFTER_CALL || kind == RC_EDGE_AFTER_SYSCALL;
    }
    if (ends) return how ? found(s) : 0;
    int all = 1;
    for (uint32_t e = s->f->in[at]; e < s->f->in[at + 1] && !s->oom; ++e) {
        const RcEdge *g = &s->f->edges[s->f->by_to[e]];
        s->way[s->nway++] = (Step){g->from, g->op, g->kind};
        all &= follow(s);
        s->nway--;
    }
    return all;
}

// The table whose length nothing says: where the jump goes for x from 0 up, as long as that is the
// function's own code, for the value x of the jump's block that gives the most.
static void unchecked(Search *s, const RcRange *own) {
    uint32_t to, none, best = NO_NODE;
    uint64_t v, best_n = 1;
    s->nway = 1;
    says(s, &to, &none);
    if (s->oom || s->full || to == NO_NODE) return;
    for (uint32_t i = to; i-- > 0 && s->nodes[to].op != IR_CONST;) {
        if (s->nodes[i].op == IR_CONST) continue;
        uint64_t y = 0, end = UINT64_C(1) << VALUES_LOG2;
        if (ir_bits((IrType)s->nodes[i].ty) < VALUES_LOG2) end = UINT64_C(1) << ir_bits((IrType)s->nodes[i].ty);
        s->x = i;
        for (; y < end; ++y) {
            try_x(s, y);
            if (!trial(s, to, &v) || v < own->from || v >= own->to || !is_code(s, v)) break;
        }
        if (y > best_n && y < end) best = i, best_n = y;
    }
    s->x = best;
    for (uint64_t y = 0; best != NO_NODE && y < best_n && !s->oom; ++y) {
        try_x(s, y);
        if (trial(s, to, &v)) add(s, v);
    }
}

int rc_switch_targets(const RcFunc *f, uint32_t block, const RcSource *source, const RcRange *own, uint64_t **at, size_t *n) {
    Search *s = calloc(1, sizeof *s);
    if (!s) return -1;
    s->f = f, s->source = source, s->at = at, s->n = n;
    s->way[0] = (Step){block, f->blocks[block]->nops, RC_EDGE_ADDRESS};
    s->nway = 1;
    int all = follow(s);
    if (!all && !s->oom && own) unchecked(s, own);
    if (s->oom) all = -1;
    free(s->made);
    free(s);
    return all;
}

#include "globals.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

// An address a Linux process's objects can have: a small constant, or a negative one, added to a
// scaled value is a distance, not an array.
static int is_address(uint64_t a) { return a >= 0x10000 && a < (UINT64_C(1) << 47); }

int rc_globals_access(const IrBlock *b, uint32_t k, uint64_t *at, uint32_t *bytes, IrValue *index) {
    const IrOp *op = &b->ops[k];
    if (op->op != IR_LOAD && op->op != IR_STORE) return 0;
    *bytes = ir_type_bytes((IrType)(op->op == IR_LOAD ? op->ty : op->sty));
    *index = IR_NONE;
    const IrOp *a = &b->ops[op->a];
    if (a->op == IR_CONST) return *at = a->imm, is_address(a->imm);
    if (a->op != IR_ADD || a->ty != IR_I64) return 0;
    for (int side = 0; side < 2; ++side) {
        const IrOp *base = &b->ops[side ? a->b : a->a], *scaled = &b->ops[side ? a->a : a->b];
        if (base->op != IR_CONST || !is_address(base->imm) || scaled->op != IR_SHL || scaled->ty != IR_I64) continue;
        const IrOp *by = &b->ops[scaled->b];
        if (!ir_is_plain_const(by) || by->imm > 4 || (UINT32_C(1) << by->imm) != *bytes) continue;
        *at = base->imm, *index = scaled->a;
        return 1;
    }
    return 0;
}

static int by_place(const void *a, const void *b) {
    const RcGlobal *x = a, *y = b;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    if (x->bytes != y->bytes) return x->bytes < y->bytes ? -1 : 1;
    return (int)x->array - (int)y->array;
}

void rc_globals_destroy(RcGlobals *g) {
    free(g->all);
    memset(g, 0, sizeof *g);
}

int rc_globals_build(RcGlobals *g, const RcProgram *p) {
    size_t cap = 0;
    memset(g, 0, sizeof *g);
    for (size_t i = 0; i < p->nfuncs; ++i)
        for (uint32_t bi = 0; bi < p->funcs[i]->nblocks; ++bi) {
            const IrBlock *b = p->funcs[i]->blocks[bi];
            for (uint32_t k = 0; k < b->nops; ++k) {
                uint64_t at;
                uint32_t bytes;
                IrValue index;
                if (!rc_globals_access(b, k, &at, &bytes, &index)) continue;
                if (g->n == cap) {
                    cap = cap ? cap * 2 : 256;
                    RcGlobal *q = realloc(g->all, cap * sizeof *q);
                    if (!q) return rc_globals_destroy(g), -1;
                    g->all = q;
                }
                g->all[g->n++] = (RcGlobal){.at = at, .bytes = bytes, .array = index != IR_NONE, .uses = 1};
            }
        }
    if (!g->n) return 0;
    qsort(g->all, g->n, sizeof *g->all, by_place);
    size_t m = 0;
    for (size_t k = 0; k < g->n; ++k) {
        if (m && !by_place(&g->all[m - 1], &g->all[k])) g->all[m - 1].uses++;
        else g->all[m++] = g->all[k];
    }
    g->n = m;
    // An array and a scalar of its element's size at one address are the array.
    for (size_t k = 0; k + 1 < g->n; ++k)
        if (g->all[k].at == g->all[k + 1].at && g->all[k].bytes == g->all[k + 1].bytes) g->all[k + 1].uses += g->all[k].uses, g->all[k].uses = 0;
    // The ones accessed most that overlap none declared before (an array as its first element).
    for (;;) {
        RcGlobal *best = NULL;
        for (size_t k = 0; k < g->n; ++k) {
            RcGlobal *x = &g->all[k];
            int free_ = !x->declared && x->uses;
            for (size_t o = 0; free_ && o < g->n; ++o)
                free_ = !g->all[o].declared || x->at + x->bytes <= g->all[o].at || g->all[o].at + g->all[o].bytes <= x->at;
            if (free_ && (!best || x->uses > best->uses)) best = x;
        }
        if (!best) return 0;
        best->declared = 1, g->declared++;
    }
}

const RcGlobal *rc_globals_at(const RcGlobals *g, uint64_t at, uint32_t bytes) {
    size_t lo = 0, hi = g->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g->all[mid].at < at) lo = mid + 1;
        else hi = mid;
    }
    for (; lo < g->n && g->all[lo].at == at; ++lo)
        if (g->all[lo].declared && g->all[lo].bytes == bytes) return &g->all[lo];
    return NULL;
}

void rc_globals_declare(const RcGlobals *g, FILE *out) {
    for (size_t k = 0; k < g->n; ++k) {
        const RcGlobal *x = &g->all[k];
        if (!x->declared) continue;
        if (x->bytes == 16) fprintf(out, "extern IrV128 g_%" PRIx64 "%s;\n", x->at, x->array ? "[]" : "");
        else fprintf(out, "extern uint%u_t g_%" PRIx64 "%s;\n", 8 * x->bytes, x->at, x->array ? "[]" : "");
    }
    if (g->declared) fputs("\n", out);
}

void rc_globals_place(const RcGlobals *g, FILE *out) {
    for (size_t k = 0; k < g->n; ++k)
        if (g->all[k].declared) fprintf(out, "g_%" PRIx64 " = 0x%" PRIx64 ";\n", g->all[k].at, g->all[k].at);
}

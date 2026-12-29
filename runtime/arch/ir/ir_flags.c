// See ir_flags.h.

#include "ir_flags.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum { BLOCK_OPS = 512, RECIPE_OPS = 32 }; // longer blocks and recipes write their flags

// The bytes of the guest's flags that [offset, offset + bytes) touches, a bit each.
static uint64_t flag_bytes(const IrGuest *g, uint64_t offset, uint32_t bytes) {
    uint64_t low = offset > g->flags_offset ? offset : g->flags_offset;
    uint64_t end = offset + bytes, flags_end = (uint64_t)g->flags_offset + g->flags_size;
    if (end > flags_end) end = flags_end;
    if (low >= end) return 0;
    return (~UINT64_C(0) >> (64u - (uint32_t)(end - low))) << (low - g->flags_offset);
}

static uint64_t all_flags(const IrGuest *g) { return ~UINT64_C(0) >> (64u - g->flags_size); }

static uint64_t op_flags(const IrGuest *g, const IrOp *o) {
    switch ((IrOpcode)o->op) {
    case IR_GET: return flag_bytes(g, o->imm, ir_type_bytes((IrType)o->ty));
    case IR_PUT: return flag_bytes(g, o->imm, ir_type_bytes((IrType)o->sty));
    case IR_LOAD_STATE: case IR_STORE_STATE:
        return flag_bytes(g, ir_state_span_offset(o->imm), ir_state_span_bytes(o->imm));
    case IR_CALL: case IR_CALL_IF: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)o->imm;
        return !helper || (helper->effects & (IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE)) ? all_flags(g) : 0;
    }
    default: return 0;
    }
}

// Whether a PUT sets flags and nothing beside them.
static int flag_put(const IrGuest *g, const IrOp *o) {
    return o->op == IR_PUT && o->imm >= g->flags_offset &&
           o->imm + ir_type_bytes((IrType)o->sty) <= (uint64_t)g->flags_offset + g->flags_size;
}

static int64_t block_at(const IrBlock *const *blocks, const uint32_t *order, size_t count, uint64_t pc) {
    size_t low = 0, high = count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (blocks[order[middle]]->pc < pc) low = middle + 1;
        else high = middle;
    }
    return low < count && blocks[order[low]]->pc == pc ? (int64_t)order[low] : -1;
}

// ---- What a block does with the flags it is entered with ---------------------------------------

enum { ENTRY_READ, ENTRY_PASSED, ENTRY_SET };

static int entry_use(const IrBlock *b, uint32_t *first_write) {
    const IrGuest *g = b->guest;
    uint64_t all = all_flags(g), set = 0;
    *first_write = b->nops;
    if (b->native_fn || b->bulk.kind != IR_BULK_NONE) return ENTRY_READ; // leave by ways of their own
    for (uint32_t i = 0; i < b->nops && set != all; ++i) {
        const IrOp *o = &b->ops[i];
        uint64_t touched = op_flags(g, o);
        if (ir_op_exits(o) && set) return ENTRY_READ; // some set and some not
        if (!touched) continue;
        if (flag_put(g, o)) {
            if (!set) *first_write = i;
            set |= touched;
        } else if (o->op != IR_GET || (touched & ~set)) {
            return ENTRY_READ;
        }
    }
    if (set == all) return ENTRY_SET;
    if (set || (b->term.kind != IR_TERM_JUMP && b->term.kind != IR_TERM_BRANCH)) return ENTRY_READ;
    return ENTRY_PASSED;
}

// ---- A block's recipe ----------------------------------------------------------------------------

// A constant wherever the block runs: a recipe holds it, no leaf does.
static int constant(const IrOp *o) { return o->op == IR_CONST && !ir_is_const_pc(o); }

// A value recomputed where it is needed: an integer of its operands alone, cheap, in no need of an import.
static int recomputable(const IrOp *o) {
    if (o->ty < IR_I8 || o->ty > IR_I64) return 0;
    switch ((IrOpcode)o->op) {
    case IR_CONST: return constant(o);
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR: case IR_NOT: case IR_NEG: case IR_CLZ:
    case IR_CTZ: case IR_POPCNT: case IR_BSWAP: case IR_PARITY8: case IR_SELECT: case IR_ADDV: case IR_SUBV:
        return 1;
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LTS: case IR_LEU: case IR_LES: case IR_ZEXT: case IR_SEXT:
    case IR_TRUNC: return o->sty >= IR_I8 && o->sty <= IR_I64;
    default: return 0;
    }
}

// Marks the PUTs that leave the flags block `b` ends with; 0 when something reads one after it.
static int mark_puts(const IrBlock *b, uint8_t *mark) {
    const IrGuest *g = b->guest;
    uint64_t all = all_flags(g), set = 0;
    for (uint32_t i = b->nops; i-- > 0 && set != all;) {
        const IrOp *o = &b->ops[i];
        uint64_t touched = op_flags(g, o);
        if (!touched) continue;
        if (o->op == IR_GET) {
            if (touched & ~set) return 0;
        } else if (!flag_put(g, o)) {
            return 0;
        } else if (!(touched & set)) {
            mark[i] = IR_FLAGS_PUT;
            set |= touched;
        } else if (touched & ~set) {
            return 0;
        }
    }
    return set == all;
}

// The 8-byte units of the state that [offset, offset + bytes) touches, a bit each: the first 64,
// which hold the guest's general registers. What lies past them is never held.
static uint64_t units(uint64_t offset, uint32_t bytes) {
    uint64_t mask = 0;
    for (uint64_t u = offset / 8; u < 64 && u * 8 < offset + bytes; ++u) mask |= UINT64_C(1) << u;
    return mask;
}

static uint64_t written_units(const IrOp *o) {
    if (o->op == IR_PUT) return units(o->imm, ir_type_bytes((IrType)o->sty));
    if (o->op == IR_LOAD_STATE) return units(ir_state_span_offset(o->imm), ir_state_span_bytes(o->imm));
    if (o->op == IR_CALL || o->op == IR_CALL_IF) {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)o->imm;
        if (!helper || (helper->effects & IR_HELPER_WRITES_STATE)) return ~UINT64_C(0);
    }
    return 0;
}

enum { NOT_HELD = UINT32_MAX };

// For each value, where the state still holds it at the block's end, outside the units `clobbered`.
static void find_held(const IrBlock *b, uint64_t clobbered, uint32_t *held) {
    clobbered |= units(b->guest->flags_offset, b->guest->flags_size); // the flags are what is not there
    for (uint32_t i = 0; i < b->nops; ++i) held[i] = NOT_HELD;
    for (uint32_t i = b->nops; i-- > 0;) {
        const IrOp *o = &b->ops[i];
        if ((o->op == IR_GET || o->op == IR_PUT)) {
            IrValue v = o->op == IR_GET ? i : o->a;
            IrType ty = (IrType)b->ops[v].ty;
            uint32_t bytes = ir_type_bytes((IrType)(o->op == IR_GET ? o->ty : o->sty));
            if (ty >= IR_I8 && ty <= IR_I64 && o->imm + bytes <= 64 * 8 && !(units(o->imm, bytes) & clobbered)) {
                held[v] = (uint32_t)o->imm;
                // The low bytes of a widened value are the value.
                if (o->op == IR_PUT && b->ops[v].op == IR_ZEXT && b->ops[v].sty >= IR_I8 && b->ops[v].sty <= IR_I64)
                    held[b->ops[v].a] = (uint32_t)o->imm;
            }
        }
        clobbered |= written_units(o);
    }
}

typedef struct {
    IrValue open[24]; // the values the recipe so far is computed from
    uint32_t n;
    uint8_t seen[BLOCK_OPS];
} Cut;

static int cut_open(Cut *cut, IrValue v) {
    if (v == IR_NONE || cut->seen[v]) return 1;
    if (cut->n == sizeof cut->open / sizeof cut->open[0]) return 0;
    cut->seen[v] = 1, cut->open[cut->n++] = v;
    return 1;
}

// Takes open value `k` into the recipe: its operands are open instead.
static int cut_take(const IrBlock *b, uint8_t *mark, Cut *cut, uint32_t k) {
    IrValue v = cut->open[k];
    cut->open[k] = cut->open[--cut->n];
    mark[v] |= IR_FLAGS_RECIPE;
    return cut_open(cut, b->ops[v].a) && cut_open(cut, b->ops[v].b) && cut_open(cut, b->ops[v].c);
}

// Takes `steps` values into the recipe of the marked PUTs, each time the latest; *best the number of
// steps after which the fewest values had to be carried.
static int cut_steps(const IrBlock *b, const uint32_t *held, uint8_t *mark, Cut *cut, uint32_t steps, uint32_t *best) {
    uint32_t fewest = UINT32_MAX;
    memset(cut, 0, sizeof *cut);
    for (uint32_t i = 0; i < b->nops; ++i) {
        mark[i] &= (uint8_t)~IR_FLAGS_RECIPE;
        if ((mark[i] & IR_FLAGS_PUT) && !cut_open(cut, b->ops[i].a)) return 0;
    }
    for (uint32_t step = 0;; ++step) {
        uint32_t carried = 0, nheld = 0, latest = UINT32_MAX;
        for (uint32_t k = 0; k < cut->n; ++k) {
            const IrOp *o = &b->ops[cut->open[k]];
            if (constant(o)) continue;
            if (held[cut->open[k]] != NOT_HELD) {
                ++nheld;
                continue;
            }
            ++carried;
            if (recomputable(o) && (latest == UINT32_MAX || cut->open[k] > cut->open[latest])) latest = k;
        }
        if (carried < fewest && nheld <= IR_FLAGS_HELD) fewest = carried, *best = step;
        if (step == steps || latest == UINT32_MAX) return fewest <= IR_FLAGS_LEAVES;
        if (!cut_take(b, mark, cut, latest)) return fewest <= IR_FLAGS_LEAVES;
    }
}

// Cuts what the marked PUTs are computed from where the fewest values have to be carried: the values
// below the cut are the recipe.
static int cut_recipe(const IrBlock *b, uint64_t clobbered, uint8_t *mark, IrFlagsBlock *out) {
    uint32_t held[BLOCK_OPS], best = 0, unused;
    Cut cut;
    find_held(b, clobbered, held);
    if (!cut_steps(b, held, mark, &cut, RECIPE_OPS, &best) || !cut_steps(b, held, mark, &cut, best, &unused)) return 0;
    out->leaves = out->held = 0;
    for (uint32_t k = 0; k < cut.n;) {
        IrValue v = cut.open[k];
        if (constant(&b->ops[v])) {
            if (!cut_take(b, mark, &cut, k)) return 0; // the recipe has the constants
            continue;
        }
        ++k;
    }
    for (IrValue v = 0; v < b->nops; ++v) { // in the block's order, so that equal recipes are found so
        uint32_t k = 0;
        while (k < cut.n && cut.open[k] != v) ++k;
        if (k == cut.n) continue;
        if (held[v] != NOT_HELD) {
            if (out->held == IR_FLAGS_HELD) return 0;
            out->held_at[out->held] = held[v], out->held_value[out->held++] = v;
            continue;
        }
        if (b->ops[v].ty < IR_I8 || b->ops[v].ty > IR_I64 || out->leaves == IR_FLAGS_LEAVES) return 0;
        out->leaf[out->leaves++] = v;
    }
    return 1;
}

// Marks the values that only the marked PUTs need.
static void mark_only(const IrBlock *b, uint8_t *mark, const IrFlagsBlock *flags) {
    uint8_t needed[BLOCK_OPS] = {0};
    if (b->term.cond != IR_NONE) needed[b->term.cond] = 1;
    if (b->term.target != IR_NONE) needed[b->term.target] = 1;
    for (uint32_t k = 0; k < flags->leaves; ++k) needed[flags->leaf[k]] = 1;
    for (uint32_t i = b->nops; i-- > 0;) {
        const IrOp *o = &b->ops[i];
        if (mark[i] & IR_FLAGS_PUT) continue;
        // A cold value has users of its own, where the block leaves early.
        if (!needed[i] && recomputable(o) && !(o->flags & IR_OP_COLD)) {
            mark[i] |= IR_FLAGS_ONLY;
            continue;
        }
        const IrValue operand[] = {o->a, o->b, o->c};
        for (unsigned k = 0; k < 3; ++k)
            if (operand[k] != IR_NONE) needed[operand[k]] = 1;
    }
}

// Whether two recipes compute the same: operation for operation, each operand the same one of the
// recipe's own or the same leaf.
static int same_recipe(const IrBlock *x, const IrFlagsBlock *fx, const IrBlock *y, const IrFlagsBlock *fy) {
    uint8_t place[BLOCK_OPS]; // of x's operations in the recipe: how many come before
    IrValue other[RECIPE_OPS + 64];
    uint32_t n = 0, j = 0;
    assert(fx->mark && fy->mark); // both have a recipe
    if (fx->leaves != fy->leaves || fx->held != fy->held) return 0;
    for (uint32_t k = 0; k < fx->held; ++k)
        if (fx->held_at[k] != fy->held_at[k] || x->ops[fx->held_value[k]].ty != y->ops[fy->held_value[k]].ty) return 0;
    for (uint32_t k = 0; k < fx->leaves; ++k)
        if (x->ops[fx->leaf[k]].ty != y->ops[fy->leaf[k]].ty) return 0;
    for (uint32_t i = 0;; ++i, ++j) {
        while (i < x->nops && !(fx->mark[i] & (IR_FLAGS_RECIPE | IR_FLAGS_PUT))) ++i;
        while (j < y->nops && !(fy->mark[j] & (IR_FLAGS_RECIPE | IR_FLAGS_PUT))) ++j;
        if (i == x->nops || j == y->nops) return i == x->nops && j == y->nops;
        const IrOp *p = &x->ops[i], *q = &y->ops[j];
        if (n == sizeof other / sizeof other[0] || p->op != q->op || p->ty != q->ty || p->sty != q->sty ||
            p->aux != q->aux || p->imm != q->imm)
            return 0;
        const IrValue a[] = {p->a, p->b, p->c}, b[] = {q->a, q->b, q->c};
        for (unsigned k = 0; k < 3; ++k) {
            if (a[k] == IR_NONE || b[k] == IR_NONE) {
                if (a[k] != b[k]) return 0;
            } else if (fx->mark[a[k]] & IR_FLAGS_RECIPE) {
                if (other[place[a[k]]] != b[k]) return 0;
            } else {
                IrValue at = IR_NONE;
                for (uint32_t l = 0; l < fx->leaves; ++l)
                    if (fx->leaf[l] == a[k]) at = fy->leaf[l];
                for (uint32_t l = 0; l < fx->held; ++l)
                    if (fx->held_value[l] == a[k]) at = fy->held_value[l];
                if (at != b[k]) return 0;
            }
        }
        place[i] = (uint8_t)n;
        other[n++] = j;
    }
}

// ---- The module ------------------------------------------------------------------------------------

int ir_flags_plan(IrFlagsPlan *plan, const IrBlock *const *blocks, const uint32_t *order, size_t count) {
    memset(plan, 0, sizeof *plan);
    const IrGuest *g = blocks[0]->guest;
    size_t ops = 0;
    for (size_t i = 0; i < count; ++i) ops += blocks[i]->nops;
    plan->blocks = calloc(count, sizeof *plan->blocks);
    plan->marks = calloc(ops ? ops : 1, 1);
    uint8_t *use = malloc(count);
    if (!plan->blocks || !plan->marks || !use) {
        free(use);
        ir_flags_plan_destroy(plan);
        return -1;
    }
    if (!g->flags_size || g->flags_size > 64) { // a guest that does not say which are its flags
        free(use);
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        use[i] = (uint8_t)entry_use(blocks[i], &plan->blocks[i].first_write);
        plan->blocks[i].pending_in = use[i] != ENTRY_READ;
    }
    // The greatest solution: a block keeps the flags pending while every way on from it that has
    // not set them does. An address outside the module may read them.
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t n = count; n-- > 0;) {
            const IrBlock *b = blocks[n];
            IrFlagsBlock *at = &plan->blocks[n];
            if (!at->pending_in) continue;
            int ok = 1;
            for (uint32_t i = 0; ok && i < at->first_write; ++i) {
                const IrOp *o = &b->ops[i];
                if (o->op != IR_EXIT_IF || o->aux != IR_TRAP_NONE) continue;
                int64_t to = block_at(blocks, order, count, o->imm);
                ok = to >= 0 && plan->blocks[to].pending_in;
            }
            if (ok && use[n] == ENTRY_PASSED) {
                int64_t to = block_at(blocks, order, count, b->term.pc);
                ok = to >= 0 && plan->blocks[to].pending_in;
                if (ok && b->term.kind == IR_TERM_BRANCH) {
                    to = block_at(blocks, order, count, b->term.pc_false);
                    ok = to >= 0 && plan->blocks[to].pending_in;
                }
            }
            if (!ok) at->pending_in = 0, changed = 1;
        }
    }
    // Then what those blocks may have written by the time they are left with the flags pending.
    for (size_t n = 0; n < count; ++n) {
        IrFlagsBlock *at = &plan->blocks[n];
        uint64_t written = 0;
        if (!at->pending_in) continue;
        for (uint32_t i = 0; i < at->first_write; ++i) {
            if (ir_op_exits(&blocks[n]->ops[i])) at->clobbers |= written;
            written |= written_units(&blocks[n]->ops[i]);
        }
        if (use[n] == ENTRY_PASSED) at->clobbers |= written;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t n = count; n-- > 0;) {
            const IrBlock *b = blocks[n];
            IrFlagsBlock *at = &plan->blocks[n];
            uint64_t before = at->clobbers;
            if (!at->pending_in) continue;
            for (uint32_t i = 0; i < at->first_write; ++i)
                if (b->ops[i].op == IR_EXIT_IF && b->ops[i].aux == IR_TRAP_NONE)
                    at->clobbers |= plan->blocks[block_at(blocks, order, count, b->ops[i].imm)].clobbers;
            if (use[n] == ENTRY_PASSED) {
                at->clobbers |= plan->blocks[block_at(blocks, order, count, b->term.pc)].clobbers;
                if (b->term.kind == IR_TERM_BRANCH)
                    at->clobbers |= plan->blocks[block_at(blocks, order, count, b->term.pc_false)].clobbers;
            }
            if (at->clobbers != before) changed = 1;
        }
    }
    free(use);
    uint8_t *mark = plan->marks;
    for (size_t i = 0; i < count; mark += blocks[i]->nops, ++i) {
        const IrBlock *b = blocks[i];
        IrFlagsBlock *at = &plan->blocks[i];
        if (at->pending_in) plan->any_pending = 1;
        // Deferring pays where a way on from the block needs no flags.
        if (b->nops > BLOCK_OPS || b->native_fn || b->bulk.kind != IR_BULK_NONE ||
            (b->term.kind != IR_TERM_JUMP && b->term.kind != IR_TERM_BRANCH)) continue;
        int64_t to = block_at(blocks, order, count, b->term.pc);
        int64_t to_false = b->term.kind == IR_TERM_BRANCH ? block_at(blocks, order, count, b->term.pc_false) : -1;
        const IrFlagsBlock *next = to >= 0 && plan->blocks[to].pending_in ? &plan->blocks[to] : NULL;
        const IrFlagsBlock *other = to_false >= 0 && plan->blocks[to_false].pending_in ? &plan->blocks[to_false] : NULL;
        if (!next && !other) continue;
        uint64_t clobbered = (next ? next->clobbers : 0) | (other ? other->clobbers : 0);
        if (!mark_puts(b, mark) || !cut_recipe(b, clobbered, mark, at)) continue;
        at->mark = mark;
        uint32_t r = 0;
        while (r < plan->recipes &&
               !same_recipe(blocks[plan->recipe_block[r]], &plan->blocks[plan->recipe_block[r]], b, at)) ++r;
        if (r == IR_FLAGS_RECIPES) continue;
        if (r == plan->recipes) plan->recipe_block[plan->recipes++] = (uint32_t)i;
        at->recipe = r + 1;
        mark_only(b, mark, at);
    }
    return 0;
}

void ir_flags_plan_destroy(IrFlagsPlan *plan) {
    free(plan->blocks);
    free(plan->marks);
    memset(plan, 0, sizeof *plan);
}

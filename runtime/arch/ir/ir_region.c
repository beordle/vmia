// See ir_region.h.

#include "ir_region.h"

#include "ir_loop.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum { NONE = UINT32_MAX };

// The module's blocks as a graph of their direct jumps. Node `count` leads to every root.
typedef struct {
    const IrBlock *const *blocks;
    const uint32_t *order;
    size_t count;
    uint8_t *root, *queued;
    uint32_t *first, *next; // each block's first child in the dominator tree, each child's next sibling
    uint32_t *idom;         // by block; `count`: the node above the roots
    uint32_t *post;         // the blocks' numbers in postorder, NONE: not reached yet
    uint32_t *sequence;     // the blocks in postorder
    uint32_t reached;
} Graph;

// A block that keeps to itself: its function does more than its operations say.
static int alone(const IrBlock *b) {
    if (b->native_fn || b->bulk.kind != IR_BULK_NONE || b->spin_hint) return 1;
    // A loop of one block: a region only by itself (single), else the back ends have a form for it, and
    // know the ones that wait.
    return b->term.kind == IR_TERM_BRANCH && (b->term.pc == b->pc || b->term.pc_false == b->pc);
}

// The n-th direct jump of `b`, in the order of its ways out. 0 after the last. A call is none.
static int jump(const IrBlock *b, uint32_t *op, uint64_t *pc) {
    for (; *op < b->nops; ++*op) {
        const IrOp *o = &b->ops[*op];
        if (o->op != IR_EXIT_IF || o->aux != IR_TRAP_NONE) continue;
        *pc = o->imm;
        ++*op;
        return 1;
    }
    uint32_t n = (*op)++ - b->nops;
    if (b->term.kind == IR_TERM_BRANCH && n < 2) {
        *pc = n ? b->term.pc_false : b->term.pc;
        return 1;
    }
    if (b->term.kind == IR_TERM_JUMP && b->term.hint != IR_HINT_CALL && !n) {
        *pc = b->term.pc;
        return 1;
    }
    return 0;
}

static int64_t find(const Graph *g, uint64_t pc) { return ir_find_block(g->blocks, g->order, g->count, pc); }

static void visit(Graph *g, uint32_t root, uint32_t *stack, uint32_t *at) {
    uint32_t depth = 0;
    stack[depth] = root, at[root] = 0, g->post[root] = NONE - 1; // on the way
    ++depth;
    while (depth) {
        uint32_t n = stack[depth - 1];
        uint64_t pc;
        if (!jump(g->blocks[n], &at[n], &pc)) {
            g->sequence[g->reached] = n;
            g->post[n] = g->reached++;
            --depth;
            continue;
        }
        int64_t to = find(g, pc);
        if (to < 0 || g->post[to] != NONE) continue;
        stack[depth++] = (uint32_t)to, at[to] = 0, g->post[to] = NONE - 1;
    }
}

static uint32_t post_of(const Graph *g, uint32_t n) { return n == g->count ? (uint32_t)g->count : g->post[n]; }

static uint32_t common(const Graph *g, uint32_t a, uint32_t b) {
    while (a != b) {
        while (post_of(g, a) < post_of(g, b)) a = g->idom[a];
        while (post_of(g, b) < post_of(g, a)) b = g->idom[b];
    }
    return a;
}

// The dominators under the node above the roots (Cooper, Harvey and Kennedy's way, pushed along the
// edges rather than pulled), then their tree.
static void dominators(Graph *g) {
    size_t n = g->count;
    for (size_t i = 0; i < n; ++i) g->idom[i] = g->root[i] ? (uint32_t)n : NONE;
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t s = g->reached; s-- > 0;) {
            uint32_t from = g->sequence[s], op = 0;
            uint64_t pc;
            if (g->idom[from] == NONE) continue;
            while (jump(g->blocks[from], &op, &pc)) {
                int64_t to = find(g, pc);
                if (to < 0 || g->idom[to] == n) continue;
                uint32_t idom = g->idom[to] == NONE ? from : common(g, from, g->idom[to]);
                if (idom != g->idom[to]) g->idom[to] = idom, changed = 1;
            }
        }
    }
    for (size_t i = 0; i < n; ++i) g->first[i] = NONE;
    // Each block's children, the later in postorder (the earlier to run) first.
    for (uint32_t s = 0; s < g->reached; ++s) {
        uint32_t i = g->sequence[s], up = g->idom[i];
        if (up == n) continue;
        g->next[i] = g->first[up], g->first[up] = i;
    }
}

IrRegionEdge ir_region_edge(const IrRegion *r, uint32_t from, uint32_t to, uint32_t *at) {
    for (uint32_t i = 0; i < r->count; ++i) {
        if (r->block[i] != to) continue;
        *at = i;
        if (i > from) return IR_REGION_ON;
        for (uint32_t up = from;; up = r->idom[up]) {
            if (up == i) return IR_REGION_BACK;
            if (!up) return IR_REGION_LEAVES; // into a loop past its header
        }
    }
    return IR_REGION_LEAVES;
}

// Leaves out of taken[] what only blocks that did not fit lead to: nothing in the region would enter it
// (IR_REGION_ON: from a block that runs before it). What it dominates stays its own region's.
static uint32_t reached_only(Graph *g, uint32_t *taken, uint32_t *where, uint32_t n) {
    uint8_t in[IR_REGION_BLOCKS] = {1};
    uint32_t now[IR_REGION_BLOCKS], kept = 0;
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t op = 0;
            uint64_t pc;
            while (in[i] && jump(g->blocks[taken[i]], &op, &pc)) {
                int64_t to = find(g, pc);
                for (uint32_t k = 0; to >= 0 && k < n; ++k)
                    if (taken[k] == (uint32_t)to && !in[k] && g->post[to] < g->post[taken[i]]) in[k] = 1, changed = 1;
            }
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (!in[i]) {
            if (in[where[i]]) g->root[taken[i]] = 1;
            continue;
        }
        // Its dominator is on every way to it, and before it in taken[].
        now[i] = kept, taken[kept] = taken[i], where[kept] = now[where[i]], ++kept;
    }
    return kept;
}

// The blocks `root` dominates, as many as a region holds. A block that no longer fits becomes a root.
static void grow(Graph *g, uint32_t root, IrRegion *r) {
    uint32_t taken[IR_REGION_BLOCKS], where[IR_REGION_BLOCKS], ops = g->blocks[root]->nops;
    memset(r, 0, sizeof *r);
    taken[0] = root, where[0] = 0;
    uint32_t n = 1;
    for (uint32_t i = 0; i < n; ++i) { // breadth first: what is near the root first
        for (uint32_t c = g->first[taken[i]]; c != NONE; c = g->next[c]) {
            uint32_t size = g->blocks[c]->nops;
            if (g->root[c]) continue;
            if (n < IR_REGION_BLOCKS && ops + size <= IR_REGION_OPS) taken[n] = c, where[n] = i, ops += size, ++n;
            else g->root[c] = 1;
        }
    }
    n = reached_only(g, taken, where, n);
    // In reverse postorder, which a dominator always comes first in.
    uint8_t position[IR_REGION_BLOCKS] = {0};
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t before = 0;
        for (uint32_t j = 0; j < n; ++j) before += g->post[taken[j]] > g->post[taken[i]];
        position[i] = (uint8_t)before;
    }
    assert(position[0] == 0);
    r->count = n;
    for (uint32_t i = 0; i < n; ++i) r->block[position[i]] = taken[i], r->idom[position[i]] = position[where[i]];
    for (uint32_t i = n; i-- > 0;) {
        uint32_t op = 0, at;
        uint64_t pc;
        r->need[i] = 1;
        while (jump(g->blocks[r->block[i]], &op, &pc)) {
            int64_t to = find(g, pc);
            IrRegionEdge edge = to < 0 ? IR_REGION_LEAVES : ir_region_edge(r, i, (uint32_t)to, &at);
            if (edge == IR_REGION_ON) {
                if (r->in[at] < UINT8_MAX) ++r->in[at];
                if (r->need[at] >= r->need[i]) r->need[i] = (uint8_t)(r->need[at] + 1);
            } else if (edge == IR_REGION_BACK && !r->loop[at]) {
                r->loop[at] = 1, ++r->loops;
            }
        }
    }
}

// A loop of one block whose addresses follow from its registers is worth a region: that has the form
// of it that looks at none of them.
static int single(const Graph *g, uint32_t at, IrRegion *r) {
    const IrBlock *b = g->blocks[at];
    IrLoop loop;
    if (b->native_fn || b->bulk.kind != IR_BULK_NONE || b->spin_hint) return 0;
    memset(r, 0, sizeof *r);
    r->count = 1, r->block[0] = at, r->loop[0] = 1, r->need[0] = 1, r->loops = 1;
    return ir_loop_plan(g->blocks, g->order, g->count, r, 0, &loop, NULL);
}

static void mark(Graph *g, uint64_t pc) {
    int64_t to = pc ? find(g, pc) : -1;
    if (to >= 0) g->root[to] = 1;
}

int ir_region_plan(IrRegionPlan *plan, const IrBlock *const *blocks, const uint32_t *order, size_t count) {
    memset(plan, 0, sizeof *plan);
    Graph g = {.blocks = blocks, .order = order, .count = count};
    uint32_t *words = malloc((count + 1) * 8 * sizeof *words);
    g.root = calloc(count + 1, 2);
    plan->rooted = malloc((count + 1) * sizeof *plan->rooted);
    // Every root has at most one region, and so has every header of a loop.
    plan->regions = malloc((count + 1) * sizeof *plan->regions);
    if (!words || !g.root || !plan->rooted || !plan->regions) {
        free(words), free(g.root);
        ir_region_plan_destroy(plan);
        return -1;
    }
    size_t each = count + 1;
    g.queued = g.root + each;
    g.first = words, g.next = words + each, g.idom = words + 2 * each, g.post = words + 3 * each;
    g.sequence = words + 4 * each;
    uint32_t *stack = words + 5 * each, *at = words + 6 * each, *roots = words + 7 * each, nroots = 0;

    // Where the module is entered: at what no jump of it leads to, at calls' targets and returns, and
    // where a block that keeps to itself goes on.
    for (size_t i = 0; i < count; ++i) g.post[i] = NONE, plan->rooted[i] = -1, at[i] = 0;
    for (size_t i = 0; i < count; ++i) {
        const IrBlock *b = blocks[i];
        uint32_t op = 0;
        uint64_t pc;
        while (jump(b, &op, &pc)) {
            int64_t to = find(&g, pc);
            if (to >= 0) at[to] = 1;
            if (alone(b)) mark(&g, pc);
        }
        if (alone(b)) g.root[i] = 1;
        if (b->term.hint == IR_HINT_CALL) {
            mark(&g, b->term.pc_false);
            if (b->term.kind == IR_TERM_JUMP) mark(&g, b->term.pc);
        }
        if (b->term.kind == IR_TERM_SYSCALL) mark(&g, b->term.pc);
    }
    for (size_t i = 0; i < count; ++i)
        if (!at[i]) g.root[i] = 1;
    for (uint32_t i = 0; i < count; ++i)
        if (g.root[i] && g.post[i] == NONE) visit(&g, i, stack, at);
    for (uint32_t i = 0; i < count; ++i) // loops that only a computed jump enters
        if (g.post[i] == NONE) g.root[i] = 1, visit(&g, i, stack, at);
    dominators(&g);

    // A region of every root, then of what the regions' jumps lead to outside of them or back.
    uint8_t *queued = g.queued;
    for (uint32_t i = 0; i < count; ++i)
        if (g.root[i]) roots[nroots++] = i, queued[i] = 1;
    for (uint32_t i = 0; i < nroots; ++i) {
        IrRegion *r = &plan->regions[plan->count];
        if (alone(blocks[roots[i]])) {
            if (single(&g, roots[i], r)) plan->rooted[roots[i]] = (int32_t)plan->count++;
            continue;
        }
        grow(&g, roots[i], r);
        for (uint32_t k = 0; k < r->count; ++k) {
            uint32_t op = 0, to_at;
            uint64_t pc;
            while (jump(blocks[r->block[k]], &op, &pc)) {
                int64_t to = find(&g, pc);
                if (to < 0 || queued[to] || ir_region_edge(r, k, (uint32_t)to, &to_at) == IR_REGION_ON) continue;
                roots[nroots++] = (uint32_t)to, queued[to] = 1;
            }
        }
        if (r->count > 1) plan->rooted[roots[i]] = (int32_t)plan->count++;
    }
    free(words), free(g.root);
    return 0;
}

typedef struct {
    uint64_t to, from;
} Step;

static int by_step(const void *left, const void *right) {
    const Step *a = left, *b = right;
    if (a->to != b->to) return a->to < b->to ? -1 : 1;
    return a->from == b->from ? 0 : a->from < b->from ? -1 : 1;
}

int ir_region_cuts(IrCuts *cuts, const IrBlock *const *blocks, size_t count) {
    size_t most = 1, n = 0;
    for (size_t i = 0; i < count; ++i) most += blocks[i]->ninsns + blocks[i]->nops + 4;
    Step *steps = malloc(most * sizeof *steps);
    *cuts = (IrCuts){.pc = malloc(most * sizeof *cuts->pc)};
    if (!steps || !cuts->pc) {
        free(steps);
        ir_region_cuts_destroy(cuts);
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        const IrBlock *b = blocks[i];
        steps[n++] = (Step){b->pc, 0}, steps[n++] = (Step){b->pc, 1}; // entered from elsewhere: a cut
        if (!b->ninsns) continue;
        for (uint32_t k = 1; k < b->ninsns; ++k) steps[n++] = (Step){b->insn_pc[k], b->insn_pc[k - 1]};
        for (uint32_t k = 0; k < b->nops; ++k)
            if (b->ops[k].op == IR_EXIT_IF && b->ops[k].aux == IR_TRAP_NONE)
                steps[n++] = (Step){b->ops[k].imm, b->insn_pc[b->ops[k].insn]};
        uint64_t last = b->insn_pc[b->ninsns - 1];
        if (b->term.kind == IR_TERM_JUMP || b->term.kind == IR_TERM_BRANCH) steps[n++] = (Step){b->term.pc, last};
        if (b->term.kind == IR_TERM_BRANCH) steps[n++] = (Step){b->term.pc_false, last};
    }
    qsort(steps, n, sizeof *steps, by_step);
    for (size_t i = 1; i < n; ++i)
        if (steps[i].to == steps[i - 1].to && steps[i].from != steps[i - 1].from &&
            (!cuts->count || cuts->pc[cuts->count - 1] != steps[i].to))
            cuts->pc[cuts->count++] = steps[i].to;
    free(steps);
    return 0;
}

void ir_region_cuts_destroy(IrCuts *cuts) {
    free(cuts->pc);
    *cuts = (IrCuts){0};
}

void ir_region_plan_destroy(IrRegionPlan *plan) {
    free(plan->regions);
    free(plan->rooted);
    memset(plan, 0, sizeof *plan);
}

#include "ir_guard.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    IrBlock *b;
    IrValue differs; // an i64, not 0 where the code is another; IR_NONE before the first look
} Guard;

// Looks at `size` (1, 2, 4 or 8) bytes at `address`, which were `was`.
static void look(Guard *g, uint64_t address, uint64_t was, unsigned size) {
    static const IrType types[] = {[1] = IR_I8, [2] = IR_I16, [4] = IR_I32, [8] = IR_I64};
    IrValue now = ir_load(g->b, types[size], ir_const(g->b, IR_I64, address), 0);
    if (size < 8) now = ir_conv(g->b, IR_ZEXT, IR_I64, now);
    IrValue d = ir_bin(g->b, IR_XOR, now, ir_const(g->b, IR_I64, was));
    g->differs = g->differs == IR_NONE ? d : ir_bin(g->b, IR_OR, g->differs, d);
}

static uint64_t bytes_at(const unsigned char *p, unsigned size) {
    uint64_t v = 0;
    memcpy(&v, p, size); // both the guest and every host here are little-endian
    return v;
}

static IrValue moved(IrValue v, uint32_t by) { return v == IR_NONE ? v : v + by; }

int ir_guard_code(IrBlock *b, uint64_t pc_tags, int (*code)(void *ctx, uint64_t pc, unsigned char *out, size_t len),
                  void *ctx, uint64_t stamp) {
    if (b->term.kind == IR_TERM_TRAP && b->term.trap == IR_TRAP_FETCH) return -1;
    const uint32_t before = b->nops;
    Guard g = {b, IR_NONE};
    // The look goes at the end of the operations first, which has the builder give it its values.
    for (uint32_t r = 0; r < b->nranges; ++r) {
        const uint64_t pc = b->ranges[r].pc;
        const uint32_t len = b->ranges[r].len;
        for (uint32_t at = 0; at < len;) {
            unsigned char was[8];
            uint32_t left = len - at;
            unsigned size = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
            if (left < 8 && len >= 8) at = len - 8, size = 8; // some of it again, in one look
            if (code(ctx, pc + at, was, size)) return -1;
            look(&g, (pc + at) & ~pc_tags, bytes_at(was, size), size);
            at += size;
        }
    }
    if (g.differs == IR_NONE) return -1;
    ir_exit_if(b, ir_cmp(b, IR_NE, g.differs, ir_const(b, IR_I64, 0)), IR_TRAP_CHANGED, stamp);
    if (b->oom) return -1;
    // Then before the block's own, whose values move up by as many.
    const uint32_t added = b->nops - before;
    IrOp *guard = malloc(added * sizeof *guard);
    if (!guard) return -1;
    memcpy(guard, b->ops + before, added * sizeof *guard);
    memmove(b->ops + added, b->ops, before * sizeof *b->ops);
    for (uint32_t i = 0; i < before; ++i) {
        IrOp *op = &b->ops[added + i];
        op->a = moved(op->a, added), op->b = moved(op->b, added), op->c = moved(op->c, added);
    }
    for (uint32_t i = 0; i < added; ++i) {
        IrOp *op = &guard[i];
        op->a = moved(op->a, 0u - before), op->b = moved(op->b, 0u - before), op->c = moved(op->c, 0u - before);
        op->insn = 0;
    }
    memcpy(b->ops, guard, added * sizeof *guard);
    free(guard);
    b->term.cond = moved(b->term.cond, added), b->term.target = moved(b->term.target, added);
    b->bulk = (IrBulkRep){0};
    b->native_fn = IR_NATIVE_NONE;
    b->relocatable = 0; // it reads the code where it is
    return b->full ? ir_guard_code(b->full, pc_tags, code, ctx, stamp) : 0;
}

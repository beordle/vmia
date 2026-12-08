// The optimizations every tier shares (ir.h, ir_optimize). Within one block, since a block is all
// the IR knows: dead PUTs (most are flags a later instruction sets again: refactor/37-ir.md,
// "标志位"), then dead values, then compaction.

#include "ir.h"

#include <stdlib.h>
#include <string.h>

static int helper_reads_state(const IrOp *op) {
    const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
    return helper && (helper->effects & IR_HELPER_READS_STATE);
}

// Backwards, with the bytes of the state that a later PUT writes before anything can see them:
// a PUT whose every byte is such is dead.
static uint32_t remove_dead_puts(IrBlock *b) {
    uint32_t size = b->guest->state_size, removed = 0;
    unsigned char *overwritten = calloc(size ? size : 1, 1);
    if (!overwritten) return 0;
    for (uint32_t i = b->nops; i-- > 0;) {
        IrOp *op = &b->ops[i];
        if (ir_op_exits(op) || ((op->op == IR_CALL || op->op == IR_CALL_IF) && helper_reads_state(op))) {
            memset(overwritten, 0, size);
            continue;
        }
        if (op->op != IR_GET && op->op != IR_PUT) continue;
        unsigned bytes = ir_type_bytes((IrType)(op->op == IR_GET ? op->ty : op->sty));
        if (op->imm + bytes > size) continue; // not well formed: left to ir_check
        unsigned char *at = overwritten + op->imm;
        if (op->op == IR_GET) {
            memset(at, 0, bytes);
            continue;
        }
        unsigned k = 0;
        while (k < bytes && at[k]) ++k;
        if (k == bytes) {
            op->op = IR_NOP;
            ++removed;
        } else {
            memset(at, 1, bytes);
        }
    }
    free(overwritten);
    return removed;
}

static int has_effect(const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_PUT: case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_EXIT_IF:
    case IR_LOAD_STATE: case IR_STORE_STATE: return 1;
    case IR_CALL: case IR_CALL_IF: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        return !helper || (helper->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH));
    }
    default: return 0;
    }
}

static uint32_t remove_dead_values(IrBlock *b) {
    uint32_t removed = 0;
    unsigned char *needed = calloc(b->nops ? b->nops : 1, 1);
    if (!needed) return 0;
    if (b->term.cond != IR_NONE && b->term.cond < b->nops) needed[b->term.cond] = 1;
    if (b->term.target != IR_NONE && b->term.target < b->nops) needed[b->term.target] = 1;
    for (uint32_t i = b->nops; i-- > 0;) {
        IrOp *op = &b->ops[i];
        if (op->op == IR_NOP) continue;
        if (!needed[i] && !has_effect(op)) {
            op->op = IR_NOP;
            ++removed;
            continue;
        }
        const IrValue operands[3] = {op->a, op->b, op->c};
        for (int k = 0; k < 3; ++k)
            if (operands[k] != IR_NONE && operands[k] < i) needed[operands[k]] = 1;
    }
    free(needed);
    return removed;
}

static void compact(IrBlock *b) {
    uint32_t *index = malloc((b->nops ? b->nops : 1) * sizeof *index);
    if (!index) return; // the NOPs stay: correct, only slower
    uint32_t n = 0;
    for (uint32_t i = 0; i < b->nops; ++i) {
        if (b->ops[i].op == IR_NOP) {
            index[i] = IR_NONE;
            continue;
        }
        IrOp op = b->ops[i];
        if (op.a != IR_NONE) op.a = index[op.a];
        if (op.b != IR_NONE) op.b = index[op.b];
        if (op.c != IR_NONE) op.c = index[op.c];
        index[i] = n;
        b->ops[n++] = op;
    }
    if (b->term.cond != IR_NONE && b->term.cond < b->nops) b->term.cond = index[b->term.cond];
    if (b->term.target != IR_NONE && b->term.target < b->nops) b->term.target = index[b->term.target];
    b->nops = n;
    free(index);
}

uint32_t ir_optimize(IrBlock *b) {
    if (b->oom || !b->guest) return 0;
    uint32_t removed = remove_dead_puts(b);
    removed += remove_dead_values(b);
    if (removed) compact(b);
    return removed;
}

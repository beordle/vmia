// The optimizations every tier shares (ir.h, ir_optimize). Within one block, since a block is all
// the IR knows: dead PUTs (most are flags a later instruction sets again: refactor/37-ir.md,
// "标志位"), then dead values, then compaction, and last the cold operations.

#include "ir.h"

#include <stdlib.h>
#include <string.h>

static int helper_reads_state(const IrOp *op) {
    const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
    return helper && (helper->effects & IR_HELPER_READS_STATE);
}

// Backwards passes over the state keep, for each of its bytes, the index of the operation that
// last said something of it (IR_NONE: nothing), which holds only below `floor`: an operation that
// reads all of the state forgets everything by setting the floor to its own index, rather than
// writing every byte (an exit point every few operations, a state of kilobytes).
static uint32_t *state_marks(const IrBlock *b) {
    uint32_t size = b->guest->state_size ? b->guest->state_size : 1;
    uint32_t *marks = malloc(size * sizeof *marks);
    if (marks)
        for (uint32_t k = 0; k < size; ++k) marks[k] = IR_NONE;
    return marks;
}

static uint32_t mark_at(const uint32_t *marks, uint32_t k, uint32_t floor) { return marks[k] < floor ? marks[k] : IR_NONE; }

// Backwards, with the bytes of the state that a later PUT writes before anything can see them:
// a PUT whose every byte is such is dead.
static uint32_t remove_dead_puts(IrBlock *b) {
    uint32_t size = b->guest->state_size, removed = 0, floor = b->nops;
    uint32_t *overwritten = state_marks(b); // the PUT that writes the byte later
    if (!overwritten) return 0;
    for (uint32_t i = b->nops; i-- > 0;) {
        IrOp *op = &b->ops[i];
        if (ir_op_exits(op) || (op->op == IR_CALL && helper_reads_state(op))) {
            floor = i;
            continue;
        }
        if (op->op != IR_GET && op->op != IR_PUT) continue;
        unsigned bytes = ir_type_bytes((IrType)(op->op == IR_GET ? op->ty : op->sty));
        if (op->imm + bytes > size) continue; // not well formed: left to ir_check
        uint32_t *at = overwritten + op->imm;
        if (op->op == IR_GET) {
            for (unsigned k = 0; k < bytes; ++k) at[k] = IR_NONE;
            continue;
        }
        unsigned k = 0;
        while (k < bytes && mark_at(at, k, floor) != IR_NONE) ++k;
        if (k == bytes) {
            op->op = IR_NOP;
            ++removed;
        } else {
            for (k = 0; k < bytes; ++k) at[k] = i;
        }
    }
    free(overwritten);
    return removed;
}

static int has_effect(const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_PUT: case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_EXIT_IF:
    case IR_LOAD_STATE: case IR_STORE_STATE: return 1;
    case IR_CALL: {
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

// Whether an operation may be a cold value: pure, and computed from its operands alone.
static int may_be_cold(const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_NOP: case IR_GET: case IR_PUT: case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG:
    case IR_LOAD_STATE: case IR_STORE_STATE: case IR_CALL: case IR_EXIT_IF: case IR_OPCODE_COUNT: return 0;
    default: return 1;
    }
}

// The bytes [offset, offset + bytes) of the state that an operation writes or reads, other than by
// PUT and GET: 0 when it touches none, 1 for the span, -1 for all of the state (a helper).
static int touches(const IrOp *op, uint32_t *offset, uint32_t *bytes) {
    if (op->op == IR_LOAD_STATE || op->op == IR_STORE_STATE) {
        *offset = ir_state_span_offset(op->imm), *bytes = ir_state_span_bytes(op->imm);
        return 1;
    }
    if (op->op == IR_CALL) {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        return !helper || helper->effects ? -1 : 0;
    }
    return 0;
}

// Marks the cold operations (IR_OP_COLD, ir.h). Backwards, `writer` holds for each byte of the
// state the nearest later PUT that writes it before anything reads it (IR_NONE: none, or read
// first): a PUT whose every byte has one PUT there, which covers it, is cold. Exit points do not
// read here, but EXIT_IFs to an address: that is what makes the PUT cold rather than dead
// (ir_optimize removed the dead ones), and leaving by a fault or a trap rare enough to pay for it.
static void mark_cold(IrBlock *b) {
    uint32_t size = b->guest->state_size, floor = b->nops; // the block's end reads everything
    uint32_t *writer = state_marks(b);
    unsigned char *hot = calloc(b->nops ? b->nops : 1, 1);
    if (!writer || !hot) {
        free(writer), free(hot);
        return;
    }
    if (b->term.cond != IR_NONE && b->term.cond < b->nops) hot[b->term.cond] = 1;
    if (b->term.target != IR_NONE && b->term.target < b->nops) hot[b->term.target] = 1;
    for (uint32_t i = b->nops; i-- > 0;) {
        IrOp *op = &b->ops[i];
        op->flags &= (uint8_t)~IR_OP_COLD;
        uint32_t offset = 0, bytes = 0;
        if (op->op == IR_GET || op->op == IR_PUT) {
            offset = (uint32_t)op->imm, bytes = ir_type_bytes((IrType)(op->op == IR_GET ? op->ty : op->sty));
            if ((uint64_t)offset + bytes > size) bytes = 0; // not well formed: left to ir_check
        }
        if (op->op == IR_PUT && bytes) {
            uint32_t killer = mark_at(writer, offset, floor);
            int cold = killer != IR_NONE;
            for (uint32_t k = 1; cold && k < bytes; ++k) cold = mark_at(writer, offset + k, floor) == killer;
            if (cold) {
                // The killer covers these bytes; it must also be the first later write of each.
                op->flags |= IR_OP_COLD;
            }
            for (uint32_t k = 0; k < bytes; ++k) writer[offset + k] = i;
        } else if (op->op == IR_GET && bytes) {
            for (uint32_t k = 0; k < bytes; ++k) writer[offset + k] = IR_NONE;
        } else if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE) {
            // A branch out of the block, which may be taken as often as not: it reads everything,
            // so that leaving there costs no more than the end.
            floor = i;
        } else {
            int t = touches(op, &offset, &bytes);
            if (t < 0) {
                floor = i;
            } else if (t > 0 && (uint64_t)offset + bytes <= size) {
                for (uint32_t k = 0; k < bytes; ++k) writer[offset + k] = IR_NONE;
            }
        }
        if (op->op != IR_PUT && !hot[i] && may_be_cold(op) && op->ty != IR_VOID) op->flags |= IR_OP_COLD;
        if (op->flags & IR_OP_COLD) continue;
        const IrValue operands[3] = {op->a, op->b, op->c};
        for (int k = 0; k < 3; ++k)
            if (operands[k] != IR_NONE && operands[k] < i) hot[operands[k]] = 1;
    }
    free(writer);
    free(hot);
}

int ir_op_cold_put_applies(const IrBlock *b, uint32_t put, uint32_t at) {
    const IrOp *p = &b->ops[put];
    uint32_t offset = (uint32_t)p->imm, end = offset + ir_type_bytes((IrType)p->sty);
    for (uint32_t i = put + 1; i < at && i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (op->op != IR_PUT) continue;
        uint32_t o = (uint32_t)op->imm, e = o + ir_type_bytes((IrType)op->sty);
        if (o < end && offset < e) return 0; // its killer
    }
    return 1;
}

uint32_t ir_optimize(IrBlock *b) {
    if (b->oom || !b->guest) return 0;
    uint32_t removed = remove_dead_puts(b);
    removed += remove_dead_values(b);
    if (removed) compact(b);
    mark_cold(b);
    return removed;
}

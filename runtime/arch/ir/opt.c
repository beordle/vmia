// The optimizations every tier shares (ir.h, ir_optimize). Within one block, since a block is all
// the IR knows: integer operations of constants and identities, dead PUTs (most are flags a later
// instruction sets again: refactor/37-ir.md, "标志位"), then dead values, then compaction, and last
// the cold operations.

#include "ir.h"
#include "ir_ops.h"

#include <stdlib.h>
#include <string.h>

static int integer(IrType ty) { return ty >= IR_I8 && ty <= IR_I64; }

// The value of a pure integer operation of constants `x`, `y` (an operation of one operand ignores
// `y`): 1, or 0 when it is not one this folds.
static int fold(const IrOp *op, uint64_t x, uint64_t y, uint64_t *out) {
    IrType t = (IrType)op->ty, s = (IrType)op->sty;
    switch ((IrOpcode)op->op) {
    case IR_ADD: *out = ir_op_add(t, x, y); return 1;
    case IR_SUB: *out = ir_op_sub(t, x, y); return 1;
    case IR_MUL: *out = ir_op_mul(t, x, y); return 1;
    case IR_AND: *out = ir_op_and(t, x, y); return 1;
    case IR_OR: *out = ir_op_or(t, x, y); return 1;
    case IR_XOR: *out = ir_op_xor(t, x, y); return 1;
    case IR_ANDN: *out = ir_op_andn(t, x, y); return 1;
    case IR_SHL: *out = ir_op_shl(t, x, y); return 1;
    case IR_SHR: *out = ir_op_shr(t, x, y); return 1;
    case IR_SAR: *out = ir_op_sar(t, x, y); return 1;
    case IR_NOT: *out = ir_op_not(t, x); return 1;
    case IR_NEG: *out = ir_op_neg(t, x); return 1;
    case IR_EQ: *out = ir_op_eq(s, x, y); return integer(s);
    case IR_NE: *out = ir_op_ne(s, x, y); return integer(s);
    case IR_LTU: *out = ir_op_ltu(s, x, y); return integer(s);
    case IR_LTS: *out = ir_op_lts(s, x, y); return integer(s);
    case IR_LEU: *out = ir_op_leu(s, x, y); return integer(s);
    case IR_LES: *out = ir_op_les(s, x, y); return integer(s);
    case IR_ZEXT: *out = ir_op_zext(s, x); return integer(s);
    case IR_SEXT: *out = ir_op_sext(s, t, x); return integer(s);
    case IR_TRUNC: *out = ir_op_trunc(t, x); return integer(s);
    default: return 0;
    }
}

// The value an integer operation is equal to without computing anything (x + 0, x & x, the
// truncation of x extended to x's own type...), or IR_NONE.
static IrValue identity(const IrBlock *b, const IrOp *op) {
    const IrOp *ops = b->ops;
    int cb = op->b != IR_NONE && ops[op->b].op == IR_CONST && integer((IrType)ops[op->b].ty);
    uint64_t y = cb ? ops[op->b].imm & ir_mask((IrType)ops[op->b].ty) : 0, m = ir_mask((IrType)op->ty);
    switch ((IrOpcode)op->op) {
    case IR_ADD: case IR_SUB: case IR_OR: case IR_XOR: return (op->op == IR_OR && op->a == op->b) || (cb && y == 0) ? op->a : IR_NONE;
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
        // The count is modulo the width (ir.h): a multiple of it shifts nothing.
        return cb && (y & (ir_bits((IrType)op->ty) - 1)) == 0 ? op->a : IR_NONE;
    case IR_AND: return op->a == op->b || (cb && (y & m) == m) ? op->a : IR_NONE;
    case IR_MUL: return cb && y == 1 ? op->a : IR_NONE;
    case IR_ZEXT: case IR_SEXT: case IR_TRUNC: {
        if (op->sty == op->ty) return op->a;
        if (op->op != IR_TRUNC) return IR_NONE;
        const IrOp *in = &ops[op->a];
        // Truncating what was extended back to the type it was extended from.
        return (in->op == IR_ZEXT || in->op == IR_SEXT) && in->sty == op->ty ? in->a : IR_NONE;
    }
    default: return IR_NONE;
    }
}

static int cse_pure(IrOpcode k) {
    switch (k) {
    case IR_CONST: case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
    case IR_NOT: case IR_NEG: case IR_ZEXT: case IR_SEXT: case IR_TRUNC:
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LTS: case IR_LEU: case IR_LES:
        return 1;
    default: return 0;
    }
}

static int cse_commutes(IrOpcode k) {
    return k == IR_ADD || k == IR_MUL || k == IR_AND || k == IR_OR || k == IR_XOR || k == IR_EQ || k == IR_NE;
}

static uint32_t opt_state_bytes(IrType ty) {
    switch (ty) {
    case IR_I8: return 1;
    case IR_I16: return 2;
    case IR_I32: return 4;
    case IR_I64: return 8;
    default: return 16;
    }
}

// Forwards: folds integer operations of constants into constants, eliminates identities, performs
// intra-block Local CSE (value numbering) for pure integer ops and state GET/PUT forwarding so
// repeated base+index address expressions (e.g. rbp + r8*4) collapse into one SSA root; what is
// left unused is for remove_dead_values.
static void simplify(IrBlock *b) {
    IrValue *same = malloc((b->nops ? b->nops : 1) * sizeof *same);
    if (!same) return;
    enum { CSE_SLOTS = 256, REG_SLOTS = 24 };
    IrValue cse_tab[CSE_SLOTS];
    memset(cse_tab, 0xff, sizeof(cse_tab)); // IR_NONE
    typedef struct {
        uint32_t off;
        uint32_t bytes;
        uint8_t ty;
        IrValue val;
    } RegVal;
    RegVal regs[REG_SLOTS];
    uint32_t nregs = 0;

    for (uint32_t i = 0; i < b->nops; ++i) {
        IrOp *op = &b->ops[i];
        same[i] = i;
        if (op->a != IR_NONE && op->a < i) op->a = same[op->a];
        if (op->b != IR_NONE && op->b < i) op->b = same[op->b];
        if (op->c != IR_NONE && op->c < i) op->c = same[op->c];

        // State GET/PUT value forwarding (exact offset + type match; invalidated on overlap/helper).
        if (op->op == IR_GET) {
            uint32_t off = (uint32_t)op->imm, bytes = opt_state_bytes((IrType)op->ty);
            int hit = 0;
            for (uint32_t r = 0; r < nregs; ++r) {
                if (regs[r].off == off && regs[r].ty == op->ty) {
                    same[i] = regs[r].val;
                    hit = 1;
                    break;
                }
            }
            if (!hit) {
                if (nregs == REG_SLOTS) {
                    memmove(&regs[0], &regs[1], (REG_SLOTS - 1) * sizeof(regs[0]));
                    nregs = REG_SLOTS - 1;
                }
                regs[nregs++] = (RegVal){off, bytes, op->ty, i};
            }
            continue;
        }
        if (op->op == IR_PUT) {
            uint32_t off = (uint32_t)op->imm, bytes = opt_state_bytes((IrType)op->sty);
            uint32_t kept = 0;
            for (uint32_t r = 0; r < nregs; ++r)
                if (regs[r].off + regs[r].bytes <= off || off + bytes <= regs[r].off) regs[kept++] = regs[r];
            nregs = kept;
            if (op->a < i && integer((IrType)op->sty) && b->ops[op->a].ty == op->sty) {
                if (nregs == REG_SLOTS) {
                    memmove(&regs[0], &regs[1], (REG_SLOTS - 1) * sizeof(regs[0]));
                    nregs = REG_SLOTS - 1;
                }
                regs[nregs++] = (RegVal){off, bytes, op->sty, op->a};
            }
            continue;
        }
        if (op->op == IR_LOAD_STATE) {
            uint32_t off = ir_state_span_offset(op->imm), bytes = ir_state_span_bytes(op->imm);
            uint32_t kept = 0;
            for (uint32_t r = 0; r < nregs; ++r)
                if (regs[r].off + regs[r].bytes <= off || off + bytes <= regs[r].off) regs[kept++] = regs[r];
            nregs = kept;
            continue;
        }
        if (op->op == IR_CALL || op->op == IR_CALL_IF) {
            const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
            if (!helper || (helper->effects & IR_HELPER_WRITES_STATE)) nregs = 0;
            continue;
        }

        if (integer((IrType)op->ty) && op->a != IR_NONE && op->a < i && op->c == IR_NONE &&
            (op->b == IR_NONE || op->b < i)) {
            const IrOp *x = &b->ops[op->a], *y = op->b != IR_NONE ? &b->ops[op->b] : NULL;
            uint64_t value;
            if (x->op == IR_CONST && integer((IrType)x->ty) &&
                (!y || (y->op == IR_CONST && integer((IrType)y->ty))) &&
                fold(op, x->imm & ir_mask((IrType)x->ty), y ? y->imm & ir_mask((IrType)y->ty) : 0, &value)) {
                op->op = IR_CONST, op->imm = value, op->a = op->b = IR_NONE, op->aux = 0;
            } else {
                IrValue v = identity(b, op);
                if (v != IR_NONE) {
                    same[i] = v;
                    continue;
                }
            }
        }

        // Local CSE (direct-mapped value numbering) for pure integer ops and constants.
        if (integer((IrType)op->ty) && op->c == IR_NONE && cse_pure((IrOpcode)op->op)) {
            IrValue ka = op->a, kb = op->b;
            if (cse_commutes((IrOpcode)op->op) && kb != IR_NONE && ka > kb) {
                IrValue tmp = ka;
                ka = kb, kb = tmp;
            }
            uint64_t h = (uint64_t)op->op * 2654435761u ^ ((uint64_t)op->ty << 8) ^ ((uint64_t)op->sty << 16);
            if (op->op == IR_CONST) h ^= op->imm ^ (op->imm >> 32);
            else h ^= (uint64_t)ka * 2246822519u ^ (uint64_t)kb * 3266489917u;
            uint32_t slot = (uint32_t)((h ^ (h >> 8) ^ (h >> 16)) & (CSE_SLOTS - 1));
            IrValue prev = cse_tab[slot];
            if (prev != IR_NONE && prev < i) {
                const IrOp *p = &b->ops[prev];
                IrValue pa = p->a, pb = p->b;
                if (cse_commutes((IrOpcode)p->op) && pb != IR_NONE && pa > pb) {
                    IrValue tmp = pa;
                    pa = pb, pb = tmp;
                }
                if (p->op == op->op && p->ty == op->ty && p->sty == op->sty &&
                    (op->op == IR_CONST ? p->imm == op->imm : (pa == ka && pb == kb))) {
                    same[i] = prev;
                    continue;
                }
            }
            cse_tab[slot] = i;
        }
    }
    if (b->term.cond != IR_NONE && b->term.cond < b->nops) b->term.cond = same[b->term.cond];
    if (b->term.target != IR_NONE && b->term.target < b->nops) b->term.target = same[b->term.target];
    if (b->term.kind == IR_TERM_JUMP_IND && !b->term.no_chain && b->term.target != IR_NONE &&
        b->term.target < b->nops && b->ops[b->term.target].op == IR_CONST) {
        b->term.kind = IR_TERM_JUMP;
        b->term.pc = b->ops[b->term.target].imm;
        b->term.target = IR_NONE;
    }
    free(same);
}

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
        if (ir_op_exits(op) || ((op->op == IR_CALL || op->op == IR_CALL_IF) && helper_reads_state(op))) {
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

// Whether an operation may be a cold value: pure, and computed from its operands alone.
static int may_be_cold(const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_NOP: case IR_GET: case IR_PUT: case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG:
    case IR_LOAD_STATE: case IR_STORE_STATE: case IR_CALL: case IR_CALL_IF: case IR_EXIT_IF: case IR_OPCODE_COUNT:
        return 0;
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
    if (op->op == IR_CALL || op->op == IR_CALL_IF) {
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
    simplify(b);
    uint32_t removed = remove_dead_puts(b);
    removed += remove_dead_values(b);
    if (removed) compact(b);
    mark_cold(b);
    return removed;
}

typedef struct {
    uint64_t pc;
    uint32_t index;
} ModBlockOrder;

static int mod_by_pc(const void *x, const void *y) {
    uint64_t a = ((const ModBlockOrder *)x)->pc, b = ((const ModBlockOrder *)y)->pc;
    return a < b ? -1 : a > b ? 1 : 0;
}

static int32_t mod_find_pc(const ModBlockOrder *order, size_t count, uint64_t pc) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (order[mid].pc < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && order[lo].pc == pc ? (int32_t)order[lo].index : -1;
}

uint32_t ir_optimize_module(IrBlock *blocks, size_t count) {
    if (count < 2 || !blocks[0].guest) return 0;
    enum { MOD_SLOTS = 32 };
    struct {
        uint32_t off;
        uint32_t bytes;
    } slots[MOD_SLOTS];
    uint32_t nslots = 0;

    // Pass 1: prioritize 4-byte state slots (x86 flags cf/pf/af/zf/sf/of), then 8-byte slots (GPRs).
    for (int pass = 0; pass < 2 && nslots < MOD_SLOTS; ++pass) {
        uint32_t want_bytes = pass == 0 ? 4u : 8u;
        for (size_t b = 0; b < count && nslots < MOD_SLOTS; ++b) {
            const IrBlock *blk = &blocks[b];
            for (uint32_t i = 0; i < blk->nops && nslots < MOD_SLOTS; ++i) {
                const IrOp *op = &blk->ops[i];
                if (op->op != IR_PUT) continue;
                uint32_t bytes = ir_type_bytes((IrType)op->sty);
                if (bytes != want_bytes) continue;
                uint32_t off = (uint32_t)op->imm;
                if (off == blk->guest->pc_offset) continue;
                int overlap = 0;
                for (uint32_t s = 0; s < nslots; ++s) {
                    if (!(off + bytes <= slots[s].off || slots[s].off + slots[s].bytes <= off)) {
                        overlap = 1;
                        break;
                    }
                }
                if (!overlap) slots[nslots].off = off, slots[nslots].bytes = bytes, ++nslots;
            }
        }
    }
    if (!nslots) return 0;
    uint32_t all_mask = nslots == 32 ? ~0u : ((1u << nslots) - 1u);
    uint32_t flag_mask = 0;
    if (blocks[0].guest->flags_size) {
        uint32_t f_off = blocks[0].guest->flags_offset;
        uint32_t f_end = f_off + blocks[0].guest->flags_size;
        for (uint32_t s = 0; s < nslots; ++s) {
            if (slots[s].off >= f_off && slots[s].off + slots[s].bytes <= f_end)
                flag_mask |= 1u << s;
        }
    }

    enum { MOD_MAX_EXITS = 4 };
    ModBlockOrder *order = malloc(count * sizeof(*order));
    uint32_t *use = calloc(count, sizeof(*use));
    uint32_t *def = calloc(count, sizeof(*def));
    uint32_t *live_in = malloc(count * sizeof(*live_in));
    uint32_t *live_out = malloc(count * sizeof(*live_out));
    int32_t *succ0 = malloc(count * sizeof(*succ0));
    int32_t *succ1 = malloc(count * sizeof(*succ1));
    int32_t (*exit_t)[MOD_MAX_EXITS] = malloc(count * sizeof(*exit_t));
    uint32_t (*exit_undef)[MOD_MAX_EXITS] = malloc(count * sizeof(*exit_undef));
    uint8_t *nexit = calloc(count, sizeof(*nexit));
    if (!order || !use || !def || !live_in || !live_out || !succ0 || !succ1 || !exit_t || !exit_undef || !nexit) {
        free(order); free(use); free(def); free(live_in); free(live_out); free(succ0); free(succ1);
        free(exit_t); free(exit_undef); free(nexit);
        return 0;
    }
    for (size_t b = 0; b < count; ++b) {
        order[b].pc = blocks[b].pc;
        order[b].index = (uint32_t)b;
        live_in[b] = all_mask;
        live_out[b] = all_mask;
    }
    qsort(order, count, sizeof(*order), mod_by_pc);

    for (size_t b = 0; b < count; ++b) {
        const IrBlock *blk = &blocks[b];
        if (blk->native_fn) {
            succ0[b] = -1;
            succ1[b] = -1;
            use[b] = all_mask;
            def[b] = 0;
            continue;
        }
        if (blk->term.kind == IR_TERM_JUMP) {
            succ0[b] = mod_find_pc(order, count, blk->term.pc);
            succ1[b] = succ0[b];
        } else if (blk->term.kind == IR_TERM_BRANCH) {
            succ0[b] = mod_find_pc(order, count, blk->term.pc);
            succ1[b] = mod_find_pc(order, count, blk->term.pc_false);
        } else {
            succ0[b] = -1;
            succ1[b] = -1;
        }
        uint32_t u = 0, d = 0;
        for (uint32_t i = 0; i < blk->nops; ++i) {
            const IrOp *op = &blk->ops[i];
            if (flag_mask && (op->op == IR_LOAD || op->op == IR_STORE)) {
                u |= (~d) & (all_mask & ~flag_mask);
                continue;
            }
            if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE && nexit[b] < MOD_MAX_EXITS) {
                int32_t target = mod_find_pc(order, count, op->imm);
                if (target >= 0) {
                    uint8_t idx = nexit[b]++;
                    exit_t[b][idx] = target;
                    exit_undef[b][idx] = (~d) & all_mask;
                    continue;
                }
            }
            if (ir_op_exits(op) || ((op->op == IR_CALL || op->op == IR_CALL_IF) && helper_reads_state(op))) {
                u |= (~d) & all_mask;
                break;
            }
            if (op->op != IR_GET && op->op != IR_PUT) continue;
            uint32_t off = (uint32_t)op->imm;
            uint32_t bytes = ir_type_bytes((IrType)(op->op == IR_GET ? op->ty : op->sty));
            for (uint32_t s = 0; s < nslots; ++s) {
                if (off + bytes <= slots[s].off || slots[s].off + slots[s].bytes <= off) continue;
                uint32_t bit = 1u << s;
                if (op->op == IR_GET) {
                    if (!(d & bit)) u |= bit;
                } else if (off <= slots[s].off && off + bytes >= slots[s].off + slots[s].bytes) {
                    d |= bit;
                } else {
                    if (!(d & bit)) u |= bit;
                }
            }
        }
        use[b] = u;
        def[b] = d;
    }

    for (int iter = 0; iter < 16; ++iter) {
        int changed = 0;
        for (size_t b = count; b-- > 0;) {
            uint32_t out_m = (succ0[b] >= 0 && succ1[b] >= 0) ? (live_in[succ0[b]] | live_in[succ1[b]]) : all_mask;
            uint32_t in_m = use[b] | (out_m & ~def[b]);
            for (uint8_t e = 0; e < nexit[b]; ++e)
                in_m |= live_in[exit_t[b][e]] & exit_undef[b][e];
            if (out_m != live_out[b] || in_m != live_in[b]) {
                live_out[b] = out_m;
                live_in[b] = in_m;
                changed = 1;
            }
        }
        if (!changed) break;
    }

    uint32_t total_killed = 0;
    for (size_t b = 0; b < count; ++b) {
        IrBlock *blk = &blocks[b];
        if (blk->native_fn) continue;
        uint32_t live = live_out[b];
        uint32_t killed = 0;
        for (uint32_t i = blk->nops; i-- > 0;) {
            IrOp *op = &blk->ops[i];
            if (flag_mask && (op->op == IR_LOAD || op->op == IR_STORE)) {
                live |= (all_mask & ~flag_mask);
                continue;
            }
            if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE) {
                int32_t target = mod_find_pc(order, count, op->imm);
                if (target >= 0) {
                    live |= live_in[target];
                    continue;
                }
                break;
            }
            if (ir_op_exits(op) || ((op->op == IR_CALL || op->op == IR_CALL_IF) && helper_reads_state(op))) break;
            if (op->op != IR_GET && op->op != IR_PUT) continue;
            uint32_t off = (uint32_t)op->imm;
            uint32_t bytes = ir_type_bytes((IrType)(op->op == IR_GET ? op->ty : op->sty));
            if (op->op == IR_GET) {
                for (uint32_t s = 0; s < nslots; ++s) {
                    if (!(off + bytes <= slots[s].off || slots[s].off + slots[s].bytes <= off)) live |= 1u << s;
                }
            } else {
                int exact = -1;
                for (uint32_t s = 0; s < nslots; ++s) {
                    if (off == slots[s].off && bytes == slots[s].bytes) {
                        exact = (int)s;
                        break;
                    }
                }
                if (exact >= 0) {
                    uint32_t bit = 1u << exact;
                    if (!(live & bit)) {
                        op->op = IR_NOP;
                        ++killed;
                    } else {
                        live &= ~bit;
                    }
                } else {
                    for (uint32_t s = 0; s < nslots; ++s) {
                        if (!(off + bytes <= slots[s].off || slots[s].off + slots[s].bytes <= off)) live |= 1u << s;
                    }
                }
            }
        }
        if (killed) {
            ir_optimize(blk);
            total_killed += killed;
        }
    }

    free(order); free(use); free(def); free(live_in); free(live_out); free(succ0); free(succ1);
    free(exit_t); free(exit_undef); free(nexit);
    return total_killed;
}

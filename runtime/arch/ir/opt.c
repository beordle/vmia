// The optimizations every tier shares (ir.h, ir_optimize). Within one block, since a block is all
// the IR knows: integer operations of constants and identities, dead PUTs (most are flags a later
// instruction sets again: refactor/37-ir.md, "标志位"), then dead values, then compaction, and last
// the cold operations.

#include "ir.h"
#include "ir_ops.h"

#include <assert.h>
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
    case IR_ADDV: *out = ir_op_addv(s, x, y); return s == IR_I32 || s == IR_I64;
    case IR_SUBV: *out = ir_op_subv(s, x, y); return s == IR_I32 || s == IR_I64;
    case IR_ZEXT: *out = ir_op_zext(s, x); return integer(s);
    case IR_SEXT: *out = ir_op_sext(s, t, x); return integer(s);
    case IR_TRUNC: *out = ir_op_trunc(t, x); return integer(s);
    default: return 0;
    }
}

// Whether an operation of constants `x`, `y` may be folded where either is an address that moves
// with the block (IR_CONST_PC): only where the result moves with it by the same distance (an
// address plus or minus a number: *moves IR_CONST_PC) or not at all (the difference of two
// addresses). Anything else of such an address stays an operation, computed where the block runs.
static int pc_fold(const IrOp *op, const IrOp *x, const IrOp *y, unsigned *moves) {
    int px = ir_is_const_pc(x), py = y && ir_is_const_pc(y);
    *moves = 0;
    if (!px && !py) return 1;
    if (op->ty != IR_I64) return 0;
    if (op->op == IR_ADD && px != py) return *moves = IR_CONST_PC, 1;
    if (op->op == IR_SUB && px && !py) return *moves = IR_CONST_PC, 1;
    if (op->op == IR_SUB && px && py) return 1;
    return 0;
}

// The value an integer operation is equal to without computing anything (x + 0, x & x, the
// truncation of x extended to x's own type...), or IR_NONE.
static IrValue identity(const IrBlock *b, const IrOp *op) {
    const IrOp *ops = b->ops;
    int cb = op->b != IR_NONE && ir_is_plain_const(&ops[op->b]) && integer((IrType)ops[op->b].ty);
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
    case IR_ADDV: case IR_SUBV:
        return 1;
    default: return 0;
    }
}

static int cse_commutes(IrOpcode k) {
    return k == IR_ADD || k == IR_MUL || k == IR_AND || k == IR_OR || k == IR_XOR || k == IR_EQ || k == IR_NE ||
           k == IR_ADDV;
}

// The comparison that is 1 where integer comparison `k` is 0: of the same operands, or of them
// exchanged (*exchange).
static int opposite(IrOpcode k, IrOpcode *out, int *exchange) {
    *exchange = k != IR_EQ && k != IR_NE;
    switch (k) {
    case IR_EQ: *out = IR_NE; return 1;
    case IR_NE: *out = IR_EQ; return 1;
    case IR_LTU: *out = IR_LEU; return 1;
    case IR_LEU: *out = IR_LTU; return 1;
    case IR_LTS: *out = IR_LES; return 1;
    case IR_LES: *out = IR_LTS; return 1;
    default: return 0;
    }
}

static int is_zero(const IrBlock *b, IrValue v) {
    return ir_is_plain_const(&b->ops[v]) && (b->ops[v].imm & ir_mask((IrType)b->ops[v].ty)) == 0;
}

// Is `v` the test that x - y (integers) is zero (want_ne: is not), as a flag is written: of the
// difference with zero. The operands in *x and *y.
static int zero_of_difference(const IrBlock *b, IrValue v, int want_ne, IrValue *x, IrValue *y) {
    const IrOp *z = &b->ops[v];
    if (z->op != (want_ne ? IR_NE : IR_EQ) || !integer((IrType)z->sty) || !is_zero(b, z->b)) return 0;
    const IrOp *d = &b->ops[z->a];
    if (d->op != IR_SUB) return 0;
    *x = d->a, *y = d->b;
    return 1;
}

// The conditions of a subtraction's flags that take two of them are one comparison of its
// operands. With n = (x - y < 0), z = (x - y == 0), c = (y <=u x) and v = IR_SUBV(x, y), which is
// how the ARM front ends write the flags of SUBS and CMP (arch/aarch64/lift.h):
//   n == v is y <=s x (GE), n != v is x <s y (LT), c and not z is y <u x (HI),
//   (y <=s x) and not z is y <s x (GT).
// Their opposites (LS, LE) are these inverted, which simplify() does next. Rewrites `op` in place.
static void flags_condition(const IrBlock *b, IrOp *op) {
    uint32_t at = (uint32_t)(op - b->ops);
    if (op->ty != IR_I32 || op->a >= at || op->b >= at || op->c != IR_NONE) return;
    const IrOp *p = &b->ops[op->a], *q = &b->ops[op->b];
    IrValue x, y;
    if ((op->op == IR_EQ || op->op == IR_NE || op->op == IR_XOR) && p->ty == IR_I32 && q->ty == IR_I32 &&
        (op->op == IR_XOR || op->sty == IR_I32)) {
        if (p->op == IR_SUBV) {
            const IrOp *t = p;
            p = q, q = t;
        }
        if (p->op != IR_LTS || q->op != IR_SUBV || p->sty != q->sty || !is_zero(b, p->b)) return;
        const IrOp *d = &b->ops[p->a];
        if (d->op != IR_SUB || d->a != q->a || d->b != q->b) return;
        IrType sty = (IrType)q->sty;
        x = q->a, y = q->b;
        if (op->op == IR_EQ) op->op = IR_LES, op->a = y, op->b = x;
        else op->op = IR_LTS, op->a = x, op->b = y;
        op->sty = (uint8_t)sty;
        return;
    }
    // not z and k: IR_ANDN(z, k), or IR_AND of k and the opposite of z, either way round.
    IrValue k;
    if (op->op == IR_ANDN && zero_of_difference(b, op->a, 0, &x, &y)) k = op->b;
    else if (op->op == IR_AND && zero_of_difference(b, op->a, 1, &x, &y)) k = op->b;
    else if (op->op == IR_AND && zero_of_difference(b, op->b, 1, &x, &y)) k = op->a;
    else return;
    const IrOp *c = &b->ops[k];
    if ((c->op != IR_LEU && c->op != IR_LES) || c->a != y || c->b != x) return;
    op->op = c->op == IR_LEU ? IR_LTU : IR_LTS, op->sty = c->sty;
    op->a = y, op->b = x;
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
    IrValue same_inline[512];
    uint32_t alloc_n = b->nops ? b->nops : 1u;
    IrValue *same = alloc_n <= 512u ? same_inline : malloc(alloc_n * sizeof *same);
    if (!same) return;
    enum { CSE_SLOTS = 256, REG_SLOTS = 48 };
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
            if (op->a < i && (integer((IrType)op->sty) || (IrType)op->sty == IR_V128) && b->ops[op->a].ty == op->sty) {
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
            // CALL_IF can update scratch on just one arm. A later GET in the
            // same instruction must observe the helper's result on that arm.
            if (!helper || (helper->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH))) nregs = 0;
            continue;
        }

        // A commutative operation's constant goes second: identity() and every back end's
        // immediates look for it there (x | 0 is x whichever side the front end put the 0 on).
        if (integer((IrType)op->ty) && cse_commutes((IrOpcode)op->op) && op->a < i && op->b < i &&
            b->ops[op->a].op == IR_CONST && b->ops[op->b].op != IR_CONST) {
            IrValue tmp = op->a;
            op->a = op->b, op->b = tmp;
        }

        // A choice that is made already: of a constant (a shift by an immediate keeps the flags when its
        // count is 0, and reads them all for that), or between a value and itself.
        if (op->op == IR_SELECT && op->a < i && op->b < i && op->c < i &&
            (op->b == op->c || ir_is_plain_const(&b->ops[op->a]))) {
            int first = op->b == op->c || (b->ops[op->a].imm & ir_mask((IrType)b->ops[op->a].ty));
            same[i] = first ? op->b : op->c;
            continue;
        }

        flags_condition(b, op);

        // What a front end makes of a condition and its opposite (a flag's slot read back, then
        // inverted): c ^ 1 and c == 0 of a comparison c are the opposite comparison, c != 0 is c.
        if ((op->op == IR_XOR || op->op == IR_EQ || op->op == IR_NE) && op->ty == IR_I32 && op->a < i && op->b < i &&
            b->ops[op->a].ty == IR_I32 && ir_is_plain_const(&b->ops[op->b]) && b->ops[op->b].ty == IR_I32 &&
            (uint32_t)b->ops[op->b].imm == (op->op == IR_XOR ? 1u : 0u)) {
            const IrOp *c = &b->ops[op->a];
            IrOpcode to;
            int exchange;
            int has = opposite((IrOpcode)c->op, &to, &exchange);
            if (integer((IrType)c->sty) && op->op == IR_NE && (has || c->op == IR_ADDV || c->op == IR_SUBV)) {
                same[i] = op->a;
                continue;
            }
            if (integer((IrType)c->sty) && op->op != IR_NE && has) {
                op->op = (uint8_t)to, op->sty = c->sty;
                op->a = exchange ? c->b : c->a, op->b = exchange ? c->a : c->b;
            }
        }

        if (integer((IrType)op->ty) && op->a != IR_NONE && op->a < i && op->c == IR_NONE &&
            (op->b == IR_NONE || op->b < i)) {
            const IrOp *x = &b->ops[op->a], *y = op->b != IR_NONE ? &b->ops[op->b] : NULL;
            uint64_t value;
            unsigned moves = 0;
            if (x->op == IR_CONST && integer((IrType)x->ty) &&
                (!y || (y->op == IR_CONST && integer((IrType)y->ty))) &&
                pc_fold(op, x, y, &moves) &&
                fold(op, x->imm & ir_mask((IrType)x->ty), y ? y->imm & ir_mask((IrType)y->ty) : 0, &value)) {
                op->op = IR_CONST, op->imm = value, op->a = op->b = IR_NONE, op->aux = (uint8_t)moves;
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
            if (op->op == IR_CONST) h ^= op->imm ^ (op->imm >> 32) ^ op->aux;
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
                    (op->op == IR_CONST ? p->imm == op->imm && p->aux == op->aux : (pa == ka && pb == kb))) {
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
        b->term.target < b->nops && b->ops[b->term.target].op == IR_CONST &&
        // A term's pc moves with a relocatable block: only an address that moves with it can be one.
        (!b->relocatable || ir_is_const_pc(&b->ops[b->term.target]))) {
        b->term.kind = IR_TERM_JUMP;
        b->term.pc = b->ops[b->term.target].imm;
        b->term.target = IR_NONE;
    }
    if (same != same_inline) free(same);
}

static int helper_reads_state(const IrOp *op) {
    const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
    return helper && (helper->effects & IR_HELPER_READS_STATE);
}

// Backwards passes over the state keep, for each of its bytes, the index of the operation that
// last said something of it (IR_NONE: nothing), which holds only below `floor`: an operation that
// reads all of the state forgets everything by setting the floor to its own index, rather than
// writing every byte (an exit point every few operations, a state of kilobytes).
enum { OPT_INLINE_STATE = 2048u };

static uint32_t *state_marks(const IrBlock *b, uint32_t inline_buf[OPT_INLINE_STATE]) {
    uint32_t size = b->guest->state_size ? b->guest->state_size : 1u;
    uint32_t *marks = size <= OPT_INLINE_STATE ? inline_buf : malloc(size * sizeof *marks);
    if (marks) memset(marks, 0xff, size * sizeof *marks); // IR_NONE == UINT32_MAX
    return marks;
}

static uint32_t mark_at(const uint32_t *marks, uint32_t k, uint32_t floor) { return marks[k] < floor ? marks[k] : IR_NONE; }

// Backwards, with the bytes of the state that a later PUT writes before anything can see them:
// a PUT whose every byte is such is dead.
static uint32_t remove_dead_puts(IrBlock *b) {
    uint32_t size = b->guest->state_size, removed = 0, floor = b->nops;
    uint32_t marks_inline[OPT_INLINE_STATE];
    uint32_t *overwritten = state_marks(b, marks_inline); // the PUT that writes the byte later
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
    if (overwritten != marks_inline) free(overwritten);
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
    unsigned char needed_inline[512];
    uint32_t alloc_n = b->nops ? b->nops : 1u;
    unsigned char *needed = alloc_n <= 512u ? (memset(needed_inline, 0, alloc_n), needed_inline) : calloc(alloc_n, 1);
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
    if (needed != needed_inline) free(needed);
    return removed;
}

static void compact(IrBlock *b) {
    uint32_t index_inline[512];
    uint32_t alloc_n = b->nops ? b->nops : 1u;
    uint32_t *index = alloc_n <= 512u ? index_inline : malloc(alloc_n * sizeof *index);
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
    if (index != index_inline) free(index);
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
static int touches(const IrBlock *b, const IrOp *op, uint32_t *offset, uint32_t *bytes) {
    if (op->op == IR_LOAD_STATE || op->op == IR_STORE_STATE) {
        *offset = ir_state_span_offset(op->imm), *bytes = ir_state_span_bytes(op->imm);
        return 1;
    }
    if (op->op == IR_CALL || op->op == IR_CALL_IF) {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        if (!helper || (helper->effects & (IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE))) return -1;
        *offset = b->guest->scratch_offset, *bytes = b->guest->scratch_size;
        return helper->effects ? 1 : 0;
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
    uint32_t marks_inline[OPT_INLINE_STATE];
    unsigned char hot_inline[512];
    uint32_t alloc_n = b->nops ? b->nops : 1u;
    uint32_t *writer = state_marks(b, marks_inline);
    unsigned char *hot = alloc_n <= 512u ? (memset(hot_inline, 0, alloc_n), hot_inline) : calloc(alloc_n, 1);
    if (!writer || !hot) {
        // A repeated pass may have changed the uses of previously cold values.
        for (uint32_t i = 0; i < b->nops; ++i) b->ops[i].flags &= (uint8_t)~IR_OP_COLD;
        if (writer != marks_inline) free(writer);
        if (hot != hot_inline) free(hot);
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
            for (uint32_t k = 0; k < bytes; ++k) {
                assert(offset + k < size);
                writer[offset + k] = IR_NONE;
            }
        } else if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE) {
            // A branch out of the block, which may be taken as often as not: it reads everything,
            // so that leaving there costs no more than the end.
            floor = i;
        } else {
            int t = touches(b, op, &offset, &bytes);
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
    if (writer != marks_inline) free(writer);
    if (hot != hot_inline) free(hot);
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

// ---- The canonical order (ir_canonical_order) ----------------------------------------------------

// Operations that keep their place: those with an effect, and every call (one that only reads the
// state is ordered against the PUTs as one that writes it).
static int anchored(const IrOp *op) { return has_effect(op) || op->op == IR_CALL || op->op == IR_CALL_IF; }

// Those after which a GET of the same bytes may read something else.
static int writes_state(const IrOp *op) {
    return op->op == IR_PUT || op->op == IR_LOAD_STATE || op->op == IR_CALL || op->op == IR_CALL_IF;
}

static uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    return h * UINT64_C(0xff51afd7ed558ccd);
}

typedef struct {
    const IrBlock *b;
    const uint32_t *epoch;   // of each operation: how many writers of the state come before it
    const uint64_t *shape;   // of each: what it computes, from what (its operands' shapes), not where
    IrValue *map;            // an operation's index in `out` (IR_NONE: not placed yet)
    IrOp *out;
    uint32_t *out_epoch;
    uint32_t count;
    IrValue *table;          // the values of `out` without effect, by what they compute
    uint32_t table_mask;
    IrValue *stack;
    uint32_t insn;           // the instruction being placed
} Canon;

// Places operation `v`, whose operands are placed: one without effect that computes what a placed
// one does (a GET of the same bytes with no writer between them) is that one.
static void canon_place(Canon *k, IrValue v) {
    const IrOp *src = &k->b->ops[v];
    IrOp op = *src;
    if (op.a != IR_NONE) op.a = k->map[op.a];
    if (op.b != IR_NONE) op.b = k->map[op.b];
    if (op.c != IR_NONE) op.c = k->map[op.c];
    op.insn = k->insn;
    uint32_t epoch = op.op == IR_GET ? k->epoch[v] : 0;
    if (!anchored(src)) {
        uint64_t h = mix(mix(mix(mix(mix(mix(op.op, op.ty), op.sty), op.aux), op.imm), op.a), epoch);
        h = mix(mix(h, op.b), op.c);
        uint32_t slot = (uint32_t)(h ^ (h >> 32)) & k->table_mask;
        for (;; slot = (slot + 1) & k->table_mask) {
            IrValue at = k->table[slot];
            if (at == IR_NONE) {
                k->table[slot] = k->count;
                break;
            }
            assert(at < k->count); // the table holds placed operations
            const IrOp *p = &k->out[at];
            if (p->op == op.op && p->ty == op.ty && p->sty == op.sty && p->aux == op.aux && p->imm == op.imm &&
                p->a == op.a && p->b == op.b && p->c == op.c && p->flags == op.flags && k->out_epoch[at] == epoch) {
                k->map[v] = at;
                return;
            }
        }
    }
    k->out_epoch[k->count] = epoch;
    k->map[v] = k->count;
    k->out[k->count++] = op;
}

// Places `root` after what it uses that is not placed yet, operands a, b, c, depth first.
static void canon_tree(Canon *k, IrValue root) {
    if (root == IR_NONE || k->map[root] != IR_NONE) return;
    uint32_t depth = 0;
    k->stack[depth++] = root;
    while (depth) {
        IrValue v = k->stack[depth - 1];
        if (k->map[v] != IR_NONE) {
            --depth;
            continue;
        }
        const IrOp *op = &k->b->ops[v];
        const IrValue operands[3] = {op->a, op->b, op->c};
        int pushed = 0;
        for (int i = 0; i < 3 && !pushed; ++i)
            if (operands[i] != IR_NONE && k->map[operands[i]] == IR_NONE) {
                // Operands come before their operation: the stack holds each operation at most once.
                assert(depth < k->b->nops);
                k->stack[depth++] = operands[i], pushed = 1;
            }
        if (!pushed) {
            canon_place(k, v);
            --depth;
        }
    }
}

typedef struct {
    uint64_t shape;
    IrValue v;
} CanonRest;

static int canon_by_shape(const void *x, const void *y) {
    const CanonRest *a = x, *b = y;
    return a->shape != b->shape ? (a->shape < b->shape ? -1 : 1) : (a->v > b->v) - (a->v < b->v);
}

// Places what is used of the operations [from, to) without effect (of epoch `epoch` only, unless it
// is UINT32_MAX), by their shapes.
static void canon_rest(Canon *k, const unsigned char *used, uint32_t from, uint32_t to, uint32_t epoch,
                       CanonRest *list) {
    uint32_t n = 0;
    for (uint32_t i = from; i < to; ++i)
        if (used[i] && k->map[i] == IR_NONE && !anchored(&k->b->ops[i]) && (epoch == UINT32_MAX || k->epoch[i] == epoch))
            list[n++] = (CanonRest){k->shape[i], i};
    qsort(list, n, sizeof *list, canon_by_shape);
    for (uint32_t i = 0; i < n; ++i) canon_tree(k, list[i].v);
}

int ir_canonical_order(IrBlock *b) {
    if (b->oom || !b->nops) return b->oom ? -1 : 0;
    uint32_t n = b->nops, size = 2;
    while (size < 2 * n) size *= 2;
    // Pack all 9 arrays into a single slab (stack for n <= 256, 1 malloc otherwise).
    size_t sz_out = (size_t)n * sizeof(IrOp);
    size_t sz_shape = (size_t)n * sizeof(uint64_t);
    size_t sz_list = (size_t)n * sizeof(CanonRest);
    size_t sz_u32 = (size_t)n * sizeof(uint32_t);
    size_t sz_tab = (size_t)size * sizeof(IrValue);
    size_t total = sz_out + sz_shape + sz_list + 4u * sz_u32 + sz_tab + (size_t)n;
    _Alignas(8) unsigned char slab_inline[256u * (sizeof(IrOp) + sizeof(uint64_t) + sizeof(CanonRest) + 4u * sizeof(uint32_t) + 1u) + 512u * sizeof(IrValue)];
    unsigned char *slab = total <= sizeof(slab_inline) ? slab_inline : malloc(total);
    if (!slab) return -1;
    unsigned char *p = slab;
    IrOp *out = (IrOp *)p; p += sz_out;
    uint64_t *shape = (uint64_t *)p; p += sz_shape;
    CanonRest *list = (CanonRest *)p; p += sz_list;
    uint32_t *epoch = (uint32_t *)p; p += sz_u32;
    IrValue *map = (IrValue *)p; p += sz_u32;
    IrValue *stack = (IrValue *)p; p += sz_u32;
    uint32_t *out_epoch = (uint32_t *)p; p += sz_u32;
    IrValue *table = (IrValue *)p; p += sz_tab;
    unsigned char *used = p;
    memset(used, 0, n);
    int result = -1;
    uint32_t writers = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &b->ops[i];
        const IrValue operands[3] = {op->a, op->b, op->c};
        uint64_t h = mix(mix(mix(mix(op->op, op->ty), op->sty), op->aux), op->op == IR_GET ? writers : 0);
        // A call's imm is its helper's address: what it is, not where, is its id.
        if (op->op == IR_CALL || op->op == IR_CALL_IF) {
            const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
            h = mix(h, helper ? helper->id : UINT64_MAX);
        } else {
            h = mix(h, op->imm);
        }
        for (int k = 0; k < 3; ++k) {
            if (operands[k] != IR_NONE && operands[k] >= i) goto done; // not well formed: left as it is
            h = mix(h, operands[k] == IR_NONE ? UINT64_MAX : shape[operands[k]]);
            if (operands[k] != IR_NONE) used[operands[k]] = 1;
        }
        shape[i] = h, epoch[i] = writers, map[i] = IR_NONE;
        if (writes_state(op)) ++writers;
    }
    if (b->term.cond != IR_NONE && b->term.cond < n) used[b->term.cond] = 1;
    if (b->term.target != IR_NONE && b->term.target < n) used[b->term.target] = 1;
    for (uint32_t i = 0; i < size; ++i) table[i] = IR_NONE;
    Canon k = {.b = b, .epoch = epoch, .shape = shape, .map = map, .out = out, .out_epoch = out_epoch,
               .table = table, .table_mask = size - 1, .stack = stack};
    // Instruction by instruction, its operations with effect in their order, each after what it uses;
    // before a writer of the state, the GETs that come before it; at the instruction's end (before an
    // EXIT_IF that ends it, which must stay last), what it computes that a later one uses.
    for (uint32_t first = 0; first < n;) {
        uint32_t end = first;
        while (end < n && b->ops[end].insn == b->ops[first].insn) ++end;
        k.insn = b->ops[first].insn;
        uint32_t last = IR_NONE;
        for (uint32_t i = first; i < end; ++i)
            if (anchored(&b->ops[i])) last = i;
        int rest_done = 0;
        for (uint32_t i = first; i < end; ++i) {
            const IrOp *op = &b->ops[i];
            if (!anchored(op)) continue;
            if (i == last && op->op == IR_EXIT_IF) {
                canon_rest(&k, used, first, end, UINT32_MAX, list);
                rest_done = 1;
            }
            const IrValue operands[3] = {op->a, op->b, op->c};
            for (int o = 0; o < 3; ++o) canon_tree(&k, operands[o]);
            if (writes_state(op)) canon_rest(&k, used, first, i, epoch[i], list);
            canon_place(&k, i);
        }
        if (!rest_done) canon_rest(&k, used, first, end, UINT32_MAX, list);
        first = end;
    }
    if (b->term.cond != IR_NONE && b->term.cond < n) b->term.cond = map[b->term.cond];
    if (b->term.target != IR_NONE && b->term.target < n) b->term.target = map[b->term.target];
    memcpy(b->ops, out, k.count * sizeof *out);
    b->nops = k.count;
    result = 0;
done:
    if (slab != slab_inline) free(slab);
    return result;
}

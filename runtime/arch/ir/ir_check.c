// The IR's well-formedness (ir.h, ir_check): every front end's output and every optimization's
// goes through it in the tests.

#include "ir.h"

#include <stdarg.h>
#include <stdio.h>

static int fail(char *why, size_t size, uint32_t at, const char *fmt, ...) {
    if (why && size) {
        int n = snprintf(why, size, "op %u: ", at);
        if (n >= 0 && (size_t)n < size) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(why + n, size - (size_t)n, fmt, ap);
            va_end(ap);
        }
    }
    return -1;
}

static int is_int(IrType t) { return t >= IR_I8 && t <= IR_I64; }
static int is_float(IrType t) { return t == IR_I32 || t == IR_I64; } // the bits of a binary32, binary64

static int in_scratch(const IrBlock *b, uint64_t offset, uint64_t bytes) {
    return b->guest->scratch_size && offset >= b->guest->scratch_offset &&
           offset + bytes <= (uint64_t)b->guest->scratch_offset + b->guest->scratch_size;
}

static int check_one(const IrBlock *b, char *why, size_t why_size) {
    if (b->oom) return fail(why, why_size, 0, "the block ran out of memory");
    if (!b->guest) return fail(why, why_size, 0, "no guest layout");
    if (!b->ninsns) return fail(why, why_size, 0, "no guest instruction");
    uint32_t insn = 0;
    int put = 0, stored = 0;
    IrValue swapped = IR_NONE; // the instruction's CMPXCHG, when that is its store
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
        IrType ta = IR_VOID, tb = IR_VOID, tc = IR_VOID;
        const IrValue operands[3] = {op->a, op->b, op->c};
        IrType *types[3] = {&ta, &tb, &tc};
        for (int k = 0; k < 3; ++k) {
            if (operands[k] == IR_NONE) continue;
            if (operands[k] >= i) return fail(why, why_size, i, "operand %d is not an earlier value", k);
            *types[k] = (IrType)b->ops[operands[k]].ty;
            if (*types[k] == IR_VOID) return fail(why, why_size, i, "operand %d has no value", k);
        }
        if (op->insn >= b->ninsns || op->insn < insn)
            return fail(why, why_size, i, "instruction %u out of order", op->insn);
        if (op->insn != insn) insn = op->insn, put = stored = 0, swapped = IR_NONE;
        if (ir_op_exits(op)) {
            // An EXIT_IF to an address that is its instruction's last operation leaves with the
            // instruction done (a superblock's conditional branch): it may follow the PUTs.
            int last = op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE && (i + 1 == b->nops || b->ops[i + 1].insn != insn);
            if (put && !last) return fail(why, why_size, i, "an exit point after a PUT of its instruction");
            // After a store only one exit: back to the instruction itself when its CMPXCHG found
            // another value than it expected, which wrote nothing (a locked instruction's retry).
            if (stored && !(swapped != IR_NONE && op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE &&
                            op->imm == b->insn_pc[insn] && b->ops[op->a].op == IR_NE &&
                            ((b->ops[op->a].a == swapped && b->ops[op->a].b == b->ops[swapped].b) ||
                             (b->ops[op->a].b == swapped && b->ops[op->a].a == b->ops[swapped].b))))
                return fail(why, why_size, i, "an exit point after a STORE of its instruction");
        }
        const char *bad = NULL;
        switch ((IrOpcode)op->op) {
        case IR_NOP: break;
        case IR_CONST: if (!is_int(ty)) bad = "a constant must be an integer"; break;
        case IR_GET:
        case IR_PUT: {
            IrType slot = op->op == IR_GET ? ty : sty;
            if (op->op == IR_PUT && (ta != sty || ty != IR_VOID)) bad = "PUT's operand type";
            else if (slot == IR_VOID || op->imm + ir_type_bytes(slot) > b->guest->state_size) bad = "a slot outside the state";
            if (op->op == IR_PUT && !in_scratch(b, op->imm, ir_type_bytes(slot))) put = 1;
            break;
        }
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_UDIV: case IR_UREM: case IR_SDIV: case IR_SREM:
            if (!is_int(ty) || ta != ty || tb != ty) bad = "operands of the result's integer type";
            break;
        case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
            if ((!is_int(ty) && ty != IR_V128) || ta != ty || tb != ty) bad = "operands of the result's type";
            break;
        case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
            if (!is_int(ty) || ta != ty || !is_int(tb)) bad = "an integer and a count";
            break;
        case IR_NOT: if ((!is_int(ty) && ty != IR_V128) || ta != ty) bad = "an operand of the result's type"; break;
        case IR_NEG: case IR_CLZ: case IR_CTZ: case IR_POPCNT:
            if (!is_int(ty) || ta != ty) bad = "an integer operand of the result's type";
            break;
        case IR_BSWAP: if ((ty != IR_I16 && ty != IR_I32 && ty != IR_I64) || ta != ty) bad = "i16, i32 or i64"; break;
        case IR_PARITY8: if (ty != IR_I32 || !is_int(ta)) bad = "i32 of an integer"; break;
        case IR_UMULH: case IR_SMULH: if (ty != IR_I64 || ta != IR_I64 || tb != IR_I64) bad = "i64 operands"; break;
        case IR_UDIV2: case IR_UREM2: case IR_SDIV2: case IR_SREM2: case IR_UDIV2_FAULTS: case IR_SDIV2_FAULTS: {
            IrType want = op->op == IR_UDIV2_FAULTS || op->op == IR_SDIV2_FAULTS ? IR_I32 : IR_I64;
            if (ty != want || ta != IR_I64 || tb != IR_I64 || tc != IR_I64) bad = "three i64 operands";
            break;
        }
        case IR_EQ: case IR_NE: case IR_LTU: case IR_LTS: case IR_LEU: case IR_LES:
            if (ty != IR_I32 || ta != sty || tb != sty || (!is_int(sty) && !(sty == IR_V128 && op->op <= IR_NE)))
                bad = "i32 of two operands of type sty";
            break;
        case IR_ADDV: case IR_SUBV:
            if (ty != IR_I32 || ta != sty || tb != sty || (sty != IR_I32 && sty != IR_I64))
                bad = "i32 of two i32 or two i64 operands";
            break;
        case IR_SELECT: if (ta != IR_I32 || tb != ty || tc != ty || ty == IR_VOID) bad = "an i32 and two of the result's type"; break;
        case IR_ZEXT:
            if (ta != sty || !is_int(sty) || !((is_int(ty) && ir_type_bytes(ty) > ir_type_bytes(sty)) ||
                                               (ty == IR_V128 && ir_type_bytes(sty) >= 4)))
                bad = "a wider integer, or v128 of i32 or i64";
            break;
        case IR_SEXT:
            if (ta != sty || !is_int(sty) || !is_int(ty) || ir_type_bytes(ty) <= ir_type_bytes(sty)) bad = "a wider integer";
            break;
        case IR_TRUNC:
            if (ta != sty || !is_int(ty) || !(is_int(sty) || sty == IR_V128) || ir_type_bytes(ty) >= ir_type_bytes(sty))
                bad = "a narrower integer";
            break;
        case IR_LOAD: if ((!is_int(ty) && ty != IR_V128) || ta != IR_I64) bad = "an integer or v128 at an i64 address"; break;
        case IR_STORE:
            if (ty != IR_VOID || tb != sty || (!is_int(sty) && sty != IR_V128) || ta != IR_I64) bad = "a value at an i64 address";
            stored = 1;
            break;
        case IR_ATOMIC_RMW:
            if (!is_int(ty) || ta != IR_I64 || tb != ty || op->imm > IR_RMW_XOR) bad = "an integer at an i64 address";
            stored = 1;
            break;
        case IR_CMPXCHG:
            if ((!is_int(ty) && ty != IR_V128) || ta != IR_I64 || tb != ty || tc != ty)
                bad = "two integers or v128s at an i64 address";
            swapped = stored ? IR_NONE : i;
            stored = 1;
            break;
        case IR_LOAD_STATE: case IR_STORE_STATE: {
            uint64_t offset = ir_state_span_offset(op->imm), bytes = ir_state_span_bytes(op->imm);
            if (ty != IR_VOID || ta != IR_I64 || (op->aux & IR_MEM_ALIGNED)) bad = "an i64 address, no alignment";
            else if (bytes == 0 || bytes > 4096 || offset + bytes > b->guest->state_size) bad = "a span of the state";
            else if (op->op == IR_LOAD_STATE && (tb != IR_VOID || !in_scratch(b, offset, bytes))) bad = "a span of the scratch";
            else if (op->op == IR_STORE_STATE && tb != IR_VOID && tb != IR_I32) bad = "an i32 condition";
            if (op->op == IR_STORE_STATE) stored = 1;
            break;
        }
        case IR_VADD: case IR_VSUB: case IR_VCMPEQ: case IR_VCMPGT:
        case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
        case IR_VUNPCKL: case IR_VUNPCKH:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128 || op->aux > 3) bad = "two v128 and a lane size";
            break;
        case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128 || op->aux > 1)
                bad = "two v128 and a lane size 0..1";
            break;
        case IR_VSWIZZLE:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128) bad = "two v128";
            break;
        case IR_VMUL:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128 || op->aux < 1 || op->aux > 3)
                bad = "two v128 and a lane size 1..3";
            break;
        case IR_VEXTMUL:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128 || (op->aux & 3) > 2 || op->aux >= 16)
                bad = "two v128 and extmul aux";
            break;
        case IR_VSPLAT:
            if (ty != IR_V128 || op->aux > 3 || (op->aux == 3 ? ta != IR_I64 : ta != IR_I32))
                bad = "scalar and lane size for splat";
            break;
        case IR_VSHLI: case IR_VSHRI: case IR_VSARI:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_I64 || op->aux > 3) bad = "a v128, an i64 count and a lane size";
            break;
        case IR_VSHLV: case IR_VSHRV: case IR_VSARV:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128 || op->aux < 2 || op->aux > 3)
                bad = "two v128 and a lane size 2..3";
            break;
        case IR_VPACKSS: case IR_VPACKUS:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128 || op->aux < 1 || op->aux > 2)
                bad = "two v128 and a source lane size 1..2";
            break;
        case IR_VPMADDWD: case IR_VPSADBW:
            if (ty != IR_V128 || ta != IR_V128 || tb != IR_V128) bad = "two v128";
            break;
        case IR_VBSHL: case IR_VBSHR: case IR_VSHUF32: if (ty != IR_V128 || ta != IR_V128) bad = "a v128"; break;
        case IR_VMOVMSK8: if (ty != IR_I32 || ta != IR_V128) bad = "i32 of a v128"; break;
        case IR_CALL:
            if (!op->imm) bad = "no helper";
            else if ((ta != IR_VOID && ta != IR_I64) || (tb != IR_VOID && tb != IR_I64) || (tc != IR_VOID && tc != IR_I64))
                bad = "i64 arguments";
            else if (ty != IR_VOID && !is_int(ty)) bad = "an integer result";
            // A helper that writes the state is one of its instruction's writes (ir.h).
            if (op->imm && (((const IrHelper *)(uintptr_t)op->imm)->effects & IR_HELPER_WRITES_STATE)) put = 1;
            break;
        case IR_CALL_IF:
            if (!op->imm) bad = "no helper";
            else if ((ta != IR_I32 && ta != IR_I64) || (tb != IR_VOID && tb != IR_I64) || (tc != IR_VOID && tc != IR_I64))
                bad = "an i32 or i64 condition and i64 arguments";
            else if (ty != IR_VOID && !is_int(ty)) bad = "an integer result";
            if (op->imm && (((const IrHelper *)(uintptr_t)op->imm)->effects & IR_HELPER_WRITES_STATE)) put = 1;
            break;
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
            if (!is_float(ty) || ta != ty || tb != ty) bad = "two floats (i32, i64) of the result's type";
            break;
        case IR_FSQRT: if (!is_float(ty) || ta != ty) bad = "a float (i32, i64) of the result's type"; break;
        case IR_FEQ: case IR_FLT: case IR_FLE:
            if (ty != IR_I32 || !is_float(sty) || ta != sty || tb != sty) bad = "i32 of two floats of type sty";
            break;
        case IR_FTOSI: case IR_SITOF:
            if (!is_float(ty) || !is_float(sty) || ta != sty) bad = "i32 or i64 of i32 or i64";
            break;
        case IR_FCVT: if (!is_float(ty) || !is_float(sty) || ta != sty || ty == sty) bad = "a float of the other width"; break;
        case IR_EXIT_IF: if (ta != IR_I32 || op->aux >= IR_TRAP_COUNT) bad = "an i32 condition and a trap kind"; break;
        default: bad = "an unknown operation"; break;
        }
        if (bad) return fail(why, why_size, i, "%s: %s", ir_opcode_name((IrOpcode)op->op), bad);
    }
    const IrTerm *t = &b->term;
    uint32_t end = b->nops;
    if (t->insn >= b->ninsns || t->insn < insn) return fail(why, why_size, end, "terminator's instruction");
    switch ((IrTermKind)t->kind) {
    case IR_TERM_JUMP: case IR_TERM_SYSCALL: return 0;
    case IR_TERM_BRANCH:
        if (t->cond >= end || b->ops[t->cond].ty != IR_I32) return fail(why, why_size, end, "a branch on an i32");
        return 0;
    case IR_TERM_JUMP_IND:
        if (t->target >= end || b->ops[t->target].ty != IR_I64) return fail(why, why_size, end, "a jump to an i64");
        if (t->no_chain && (t->cond >= end || b->ops[t->cond].ty != IR_I32)) return fail(why, why_size, end, "a mode that is an i32");
        return 0;
    case IR_TERM_TRAP:
        if (t->trap == IR_TRAP_NONE || t->trap >= IR_TRAP_COUNT) return fail(why, why_size, end, "a trap kind");
        return 0;
    default: return fail(why, why_size, end, "no terminator");
    }
}

int ir_check(const IrBlock *b, char *why, size_t why_size) {
    if (check_one(b, why, why_size)) return -1;
    if (!b->full) return 0;
    if (b->full->pc != b->pc || b->full->full) return fail(why, why_size, 0, "the full version is another block's");
    return check_one(b->full, why, why_size);
}

// The operations both of ARM's instruction sets share (lift_ops.h), as IR.

#include "lift_ops.h"

// ---- Values --------------------------------------------------------------------------------------

IrValue arm_const(ArmLift *l, uint32_t v) { return ir_const(l->b, IR_I32, v); }
IrValue arm_const64(ArmLift *l, uint64_t v) { return ir_const(l->b, IR_I64, v); }
IrValue arm_zext(ArmLift *l, IrValue v32) { return ir_conv(l->b, IR_ZEXT, IR_I64, v32); }
IrValue arm_sext(ArmLift *l, IrValue v32) { return ir_conv(l->b, IR_SEXT, IR_I64, v32); }
IrValue arm_low(ArmLift *l, IrValue v64) { return ir_conv(l->b, IR_TRUNC, IR_I32, v64); }
IrValue arm_high(ArmLift *l, IrValue v64) {
    return arm_low(l, ir_bin(l->b, IR_SHR, v64, arm_const64(l, 32)));
}
IrValue arm_pair(ArmLift *l, IrValue lo, IrValue hi) {
    IrValue high = ir_bin(l->b, IR_SHL, arm_zext(l, hi), arm_const64(l, 32));
    return ir_bin(l->b, IR_OR, arm_zext(l, lo), high);
}
IrValue arm_extend(ArmLift *l, IrValue v32, unsigned bits, int is_signed) {
    IrValue narrow = ir_conv(l->b, IR_TRUNC, bits == 8 ? IR_I8 : IR_I16, v32);
    return ir_conv(l->b, is_signed ? IR_SEXT : IR_ZEXT, IR_I32, narrow);
}
IrValue arm_bin(ArmLift *l, IrOpcode op, IrValue x, IrValue y) { return ir_bin(l->b, op, x, y); }
IrValue arm_bini(ArmLift *l, IrOpcode op, IrValue x, uint32_t imm) { return ir_bin(l->b, op, x, arm_const(l, imm)); }

static IrValue flag(ArmLift *l, uint32_t slot) { return ir_get(l->b, IR_I32, slot); }

IrValue arm_cond(ArmLift *l, unsigned cond) {
    IrBlock *b = l->b;
    IrValue v;
    switch (cond >> 1) {
    case 0: v = flag(l, ARM_SLOT(z)); break;
    case 1: v = flag(l, ARM_SLOT(c)); break;
    case 2: v = flag(l, ARM_SLOT(n)); break;
    case 3: v = flag(l, ARM_SLOT(v)); break;
    case 4: v = ir_bin(b, IR_AND, flag(l, ARM_SLOT(c)), arm_bini(l, IR_XOR, flag(l, ARM_SLOT(z)), 1)); break;
    case 5: v = ir_cmp(b, IR_EQ, flag(l, ARM_SLOT(n)), flag(l, ARM_SLOT(v))); break;
    case 6: {
        IrValue ge = ir_cmp(b, IR_EQ, flag(l, ARM_SLOT(n)), flag(l, ARM_SLOT(v)));
        v = ir_bin(b, IR_AND, ge, arm_bini(l, IR_XOR, flag(l, ARM_SLOT(z)), 1));
        break;
    }
    default: return arm_const(l, 1);
    }
    return cond & 1 ? arm_bini(l, IR_XOR, v, 1) : v;
}

void arm_put_slot(ArmLift *l, uint32_t offset, IrValue v) {
    if (l->pred != IR_NONE) v = ir_select(l->b, l->pred, v, ir_get(l->b, ir_value_type(l->b, v), offset));
    ir_put(l->b, offset, v);
}

IrValue arm_get(ArmLift *l, unsigned r) {
    if (r == 15) return arm_const(l, l->at + (l->thumb ? 4 : 8));
    return arm_low(l, ir_get(l->b, IR_I64, ARM_SLOT_R(r)));
}
IrValue arm_address(ArmLift *l, unsigned r) {
    if (r == 15) return arm_const64(l, l->at + (l->thumb ? 4u : 8u));
    return ir_get(l->b, IR_I64, ARM_SLOT_R(r));
}
void arm_put(ArmLift *l, unsigned r, IrValue v) { arm_put_slot(l, ARM_SLOT_R(r), arm_zext(l, v)); }

// ---- Control -------------------------------------------------------------------------------------

void arm_gate(ArmLift *l) {
    if (l->pred == IR_NONE) return;
    ir_exit_if(l->b, arm_bini(l, IR_XOR, l->pred, 1), IR_TRAP_NONE, l->next);
    l->pred = IR_NONE;
}

static void trap(ArmLift *l, IrTrapKind kind, uint64_t pc, uint64_t info) {
    arm_gate(l);
    ir_term_trap(l->b, kind, pc, info);
    l->ended = 1;
}
static uint64_t here(const ArmLift *l) { return arm_pc(l->at, l->thumb, l->it); }

// Three undefined instructions are what debuggers and compilers' traps use for a breakpoint, which
// Linux makes of them (arm64's aarch32_break_handler).
void arm_undefined(ArmLift *l, uint32_t insn) {
    int breakpoint = l->thumb ? insn == 0xde01 || insn == 0xf7f0a000 : (insn & 0x0fffffff) == 0x07f001f0;
    trap(l, breakpoint ? IR_TRAP_BREAKPOINT : IR_TRAP_ILLEGAL, here(l), insn);
}
void arm_unimplemented(ArmLift *l, uint32_t insn) { trap(l, IR_TRAP_UNIMPLEMENTED, here(l), insn); }
// Linux reports a BKPT at the instruction itself.
void arm_breakpoint(ArmLift *l, uint32_t imm) { trap(l, IR_TRAP_BREAKPOINT, here(l), imm); }

void arm_syscall(ArmLift *l, uint32_t insn, uint32_t imm) {
    if (imm) { // the old ABI's numbers, which a kernel without CONFIG_OABI_COMPAT refuses
        arm_undefined(l, insn);
        return;
    }
    arm_gate(l);
    ir_term_syscall(l->b, l->next);
    l->ended = 1;
}

uint64_t arm_return_address(const ArmLift *l) { return (uint32_t)l->next | (l->thumb ? 1u : 0u); }

void arm_branch(ArmLift *l, uint32_t target, int thumb, int link) {
    uint64_t to = arm_pc(target, thumb, 0);
    if (link) {
        arm_gate(l);
        ir_put(l->b, ARM_SLOT_R(14), arm_const64(l, arm_return_address(l)));
        ir_term_jump(l->b, to);
        l->b->term.hint = IR_HINT_CALL;
        l->b->term.pc_false = arm_return_address(l);
        l->ended = 1;
    } else if (l->pred != IR_NONE) {
        ir_term_branch(l->b, l->pred, to, l->next);
        l->ended = 1;
    } else if (l->can_follow) {
        l->follow = to;
        l->followed = 1;
    } else {
        ir_term_jump(l->b, to);
        l->ended = 1;
    }
}

void arm_branch_reg(ArmLift *l, IrValue v, int interwork, IrJumpHint hint) {
    arm_gate(l);
    IrValue target;
    if (interwork) {
        // Bit 0 is the state; an A32 address has its bit 1 clear (else UNPREDICTABLE).
        target = v;
    } else {
        target = l->thumb ? arm_bini(l, IR_OR, v, 1) : arm_bini(l, IR_AND, v, ~3u);
    }
    ir_term_jump_ind(l->b, arm_zext(l, target), hint);
    if (hint == IR_HINT_CALL) l->b->term.pc_false = arm_return_address(l);
    l->ended = 1;
}

// ---- Data processing ------------------------------------------------------------------------------

static IrValue bit(ArmLift *l, IrValue v, unsigned n) {
    return arm_bini(l, IR_AND, arm_bini(l, IR_SHR, v, n), 1);
}

ArmOperand arm_shift_imm(ArmLift *l, IrValue v, unsigned type, unsigned imm5, int want_carry) {
    ArmOperand o = {.v = v, .carry = IR_NONE};
    switch (type) {
    case 0:
        if (!imm5) return o;
        o.v = arm_bini(l, IR_SHL, v, imm5);
        if (want_carry) o.carry = bit(l, v, 32 - imm5);
        return o;
    case 1:
        o.v = imm5 ? arm_bini(l, IR_SHR, v, imm5) : arm_const(l, 0);
        if (want_carry) o.carry = bit(l, v, imm5 ? imm5 - 1 : 31);
        return o;
    case 2:
        o.v = arm_bini(l, IR_SAR, v, imm5 ? imm5 : 31);
        if (want_carry) o.carry = bit(l, v, imm5 ? imm5 - 1 : 31);
        return o;
    default:
        if (imm5) {
            o.v = arm_bini(l, IR_ROR, v, imm5);
            if (want_carry) o.carry = bit(l, v, imm5 - 1);
        } else { // RRX
            IrValue c = arm_bini(l, IR_SHL, flag(l, ARM_SLOT(c)), 31);
            o.v = arm_bin(l, IR_OR, arm_bini(l, IR_SHR, v, 1), c);
            if (want_carry) o.carry = bit(l, v, 0);
        }
        return o;
    }
}

ArmOperand arm_shift_reg(ArmLift *l, IrValue v, unsigned type, IrValue amount, int want_carry) {
    IrBlock *b = l->b;
    ArmOperand o = {.carry = IR_NONE};
    IrValue n = arm_bini(l, IR_AND, amount, 0xff);
    IrValue none = ir_cmp(b, IR_EQ, n, arm_const(l, 0));
    IrValue carry;
    if (type == 3) {
        o.v = arm_bin(l, IR_ROR, v, n);
        carry = arm_bini(l, IR_SHR, o.v, 31);
    } else {
        // In 64 bits, with room for the bit shifted out last; past 33 nothing changes.
        IrValue small = ir_cmp(b, IR_LTU, n, arm_const(l, 33));
        IrValue count = arm_zext(l, ir_select(b, small, n, arm_const(l, 33)));
        if (type == 0) {
            IrValue wide = ir_bin(b, IR_SHL, arm_zext(l, v), count);
            o.v = arm_low(l, wide);
            carry = arm_bini(l, IR_AND, arm_high(l, wide), 1);
        } else {
            IrValue wide = ir_bin(b, IR_SHL, type == 1 ? arm_zext(l, v) : arm_sext(l, v), arm_const64(l, 1));
            wide = ir_bin(b, type == 1 ? IR_SHR : IR_SAR, wide, count);
            o.v = arm_low(l, ir_bin(b, IR_SHR, wide, arm_const64(l, 1)));
            carry = arm_bini(l, IR_AND, arm_low(l, wide), 1);
        }
    }
    if (want_carry) o.carry = ir_select(b, none, flag(l, ARM_SLOT(c)), carry);
    return o;
}

static void put_nz(ArmLift *l, IrValue r) {
    arm_put_slot(l, ARM_SLOT(n), arm_bini(l, IR_SHR, r, 31));
    arm_put_slot(l, ARM_SLOT(z), ir_cmp(l->b, IR_EQ, r, arm_const(l, 0)));
}

// x + y + carry (`carry` IR_NONE for none, else 0 or 1), with C and V.
static IrValue add_carry(ArmLift *l, IrValue x, IrValue y, IrValue carry, IrValue *c, IrValue *v) {
    IrBlock *b = l->b;
    IrValue r = arm_bin(l, IR_ADD, x, y);
    *c = ir_cmp(b, IR_LTU, r, x);
    if (carry != IR_NONE) {
        IrValue sum = arm_bin(l, IR_ADD, r, carry);
        *c = arm_bin(l, IR_OR, *c, ir_cmp(b, IR_LTU, sum, r));
        r = sum;
    }
    IrValue over = arm_bin(l, IR_AND, arm_bin(l, IR_XOR, x, r), arm_bin(l, IR_XOR, y, r));
    *v = arm_bini(l, IR_SHR, over, 31);
    return r;
}

static IrValue subtract(ArmLift *l, IrValue x, IrValue y, IrValue *c, IrValue *v) {
    IrValue r = arm_bin(l, IR_SUB, x, y);
    *c = ir_cmp(l->b, IR_LEU, y, x);
    IrValue over = arm_bin(l, IR_AND, arm_bin(l, IR_XOR, x, y), arm_bin(l, IR_XOR, x, r));
    *v = arm_bini(l, IR_SHR, over, 31);
    return r;
}

void arm_alu(ArmLift *l, ArmAlu op, int set_flags, unsigned rd, IrValue rn, ArmOperand m, uint32_t insn) {
    IrBlock *b = l->b;
    IrValue r, c = m.carry, v = IR_NONE;
    int writes = 1;
    if (op >= ARM_TST && op <= ARM_CMN) writes = 0, set_flags = 1;
    // Exception returns (SUBS PC, LR and its kin) do not exist in user mode.
    if (writes && rd == 15 && set_flags) {
        arm_undefined(l, insn);
        return;
    }
    switch (op) {
    case ARM_AND: case ARM_TST: r = arm_bin(l, IR_AND, rn, m.v); break;
    case ARM_EOR: case ARM_TEQ: r = arm_bin(l, IR_XOR, rn, m.v); break;
    case ARM_ORR: r = arm_bin(l, IR_OR, rn, m.v); break;
    case ARM_ORN: r = arm_bin(l, IR_OR, rn, ir_un(b, IR_NOT, m.v)); break;
    case ARM_BIC: r = ir_bin(b, IR_ANDN, m.v, rn); break;
    case ARM_MOV: r = m.v; break;
    case ARM_MVN: r = ir_un(b, IR_NOT, m.v); break;
    case ARM_SUB: case ARM_CMP: r = subtract(l, rn, m.v, &c, &v); break;
    case ARM_RSB: r = subtract(l, m.v, rn, &c, &v); break;
    case ARM_ADD: case ARM_CMN: r = add_carry(l, rn, m.v, IR_NONE, &c, &v); break;
    case ARM_ADC: r = add_carry(l, rn, m.v, flag(l, ARM_SLOT(c)), &c, &v); break;
    case ARM_SBC: r = add_carry(l, rn, ir_un(b, IR_NOT, m.v), flag(l, ARM_SLOT(c)), &c, &v); break;
    default: r = add_carry(l, m.v, ir_un(b, IR_NOT, rn), flag(l, ARM_SLOT(c)), &c, &v); break; // RSC
    }
    if (writes && rd == 15) {
        // In A32 every one of them interworks (ALUWritePC), in T32 none.
        arm_branch_reg(l, r, !l->thumb, IR_HINT_NONE);
        return;
    }
    if (writes) arm_put(l, rd, r);
    if (!set_flags) return;
    put_nz(l, r);
    if (c != IR_NONE) arm_put_slot(l, ARM_SLOT(c), c);
    if (v != IR_NONE) arm_put_slot(l, ARM_SLOT(v), v);
}

void arm_multiply(ArmLift *l, ArmMul op, int set_flags, unsigned lo, unsigned hi, unsigned rn, unsigned rm, unsigned ra) {
    IrBlock *b = l->b;
    IrValue n = arm_get(l, rn), m = arm_get(l, rm);
    if (op <= ARM_MLS) {
        IrValue r = arm_bin(l, IR_MUL, n, m);
        if (op == ARM_MLA) r = arm_bin(l, IR_ADD, arm_get(l, ra), r);
        if (op == ARM_MLS) r = arm_bin(l, IR_SUB, arm_get(l, ra), r);
        arm_put(l, lo, r);
        if (set_flags) put_nz(l, r);
        return;
    }
    int is_signed = op == ARM_SMULL || op == ARM_SMLAL;
    IrValue wide = ir_bin(b, IR_MUL, is_signed ? arm_sext(l, n) : arm_zext(l, n), is_signed ? arm_sext(l, m) : arm_zext(l, m));
    if (op == ARM_UMAAL) {
        wide = ir_bin(b, IR_ADD, wide, arm_zext(l, arm_get(l, lo)));
        wide = ir_bin(b, IR_ADD, wide, arm_zext(l, arm_get(l, hi)));
    } else if (op == ARM_UMLAL || op == ARM_SMLAL) {
        wide = ir_bin(b, IR_ADD, wide, arm_pair(l, arm_get(l, lo), arm_get(l, hi)));
    }
    IrValue high = arm_high(l, wide);
    arm_put(l, lo, arm_low(l, wide));
    arm_put(l, hi, high);
    if (set_flags) {
        arm_put_slot(l, ARM_SLOT(n), arm_bini(l, IR_SHR, high, 31));
        arm_put_slot(l, ARM_SLOT(z), ir_cmp(b, IR_EQ, wide, arm_const64(l, 0)));
    }
}

static IrValue half(ArmLift *l, IrValue v, int top) {
    return top ? arm_bini(l, IR_SAR, v, 16) : arm_extend(l, v, 16, 1);
}

static void or_q(ArmLift *l, IrValue q) {
    arm_put_slot(l, ARM_SLOT(q), arm_bin(l, IR_OR, flag(l, ARM_SLOT(q)), q));
}

// The 64-bit sum of a 32-bit result, which wraps, setting Q when it does not fit.
static void put_accumulated(ArmLift *l, unsigned rd, IrValue wide) {
    IrValue r = arm_low(l, wide);
    arm_put(l, rd, r);
    or_q(l, ir_cmp(l->b, IR_NE, arm_sext(l, r), wide));
}

void arm_smlaxy(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int x, int y) {
    IrValue p = arm_bin(l, IR_MUL, half(l, arm_get(l, rn), x), half(l, arm_get(l, rm), y));
    if (ra == 15) arm_put(l, rd, p);
    else put_accumulated(l, rd, ir_bin(l->b, IR_ADD, arm_sext(l, p), arm_sext(l, arm_get(l, ra))));
}

void arm_smlawy(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int y) {
    IrValue p = ir_bin(l->b, IR_MUL, arm_sext(l, arm_get(l, rn)), arm_sext(l, half(l, arm_get(l, rm), y)));
    p = ir_bin(l->b, IR_SAR, p, arm_const64(l, 16));
    if (ra == 15) arm_put(l, rd, arm_low(l, p));
    else put_accumulated(l, rd, ir_bin(l->b, IR_ADD, p, arm_sext(l, arm_get(l, ra))));
}

void arm_smlalxy(ArmLift *l, unsigned lo, unsigned hi, unsigned rn, unsigned rm, int x, int y) {
    IrValue p = arm_bin(l, IR_MUL, half(l, arm_get(l, rn), x), half(l, arm_get(l, rm), y));
    IrValue wide = ir_bin(l->b, IR_ADD, arm_sext(l, p), arm_pair(l, arm_get(l, lo), arm_get(l, hi)));
    arm_put(l, lo, arm_low(l, wide));
    arm_put(l, hi, arm_high(l, wide));
}

static IrValue dual(ArmLift *l, unsigned rn, unsigned rm, int swap, int sub) {
    IrValue n = arm_get(l, rn), m = arm_get(l, rm);
    IrValue p0 = arm_sext(l, arm_bin(l, IR_MUL, half(l, n, 0), half(l, m, swap)));
    IrValue p1 = arm_sext(l, arm_bin(l, IR_MUL, half(l, n, 1), half(l, m, !swap)));
    return ir_bin(l->b, sub ? IR_SUB : IR_ADD, p0, p1);
}
void arm_smlad(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int swap, int sub) {
    IrValue sum = dual(l, rn, rm, swap, sub);
    if (ra != 15) sum = ir_bin(l->b, IR_ADD, sum, arm_sext(l, arm_get(l, ra)));
    put_accumulated(l, rd, sum);
}
void arm_smlald(ArmLift *l, unsigned lo, unsigned hi, unsigned rn, unsigned rm, int swap, int sub) {
    IrValue wide = ir_bin(l->b, IR_ADD, dual(l, rn, rm, swap, sub), arm_pair(l, arm_get(l, lo), arm_get(l, hi)));
    arm_put(l, lo, arm_low(l, wide));
    arm_put(l, hi, arm_high(l, wide));
}

void arm_smmla(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int round, int sub) {
    IrBlock *b = l->b;
    IrValue p = ir_bin(b, IR_MUL, arm_sext(l, arm_get(l, rn)), arm_sext(l, arm_get(l, rm)));
    if (ra != 15) {
        IrValue acc = arm_pair(l, arm_const(l, 0), arm_get(l, ra));
        p = ir_bin(b, sub ? IR_SUB : IR_ADD, acc, p);
    }
    if (round) p = ir_bin(b, IR_ADD, p, arm_const64(l, UINT64_C(0x80000000)));
    arm_put(l, rd, arm_high(l, p));
}

void arm_divide(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, int is_signed) {
    // Division by zero gives 0 and MIN / -1 gives MIN, as the IR's does.
    arm_put(l, rd, arm_bin(l, is_signed ? IR_SDIV : IR_UDIV, arm_get(l, rn), arm_get(l, rm)));
}

void arm_saturate(ArmLift *l, unsigned rd, IrValue x, IrValue y, unsigned kind, unsigned width) {
    IrValue r = ir_call(l->b, arm_ir_helpers[ARM_HELPER_SATURATE], IR_I64, arm_zext(l, x),
                        y == IR_NONE ? arm_const64(l, 0) : arm_zext(l, y), arm_const64(l, kind | width << 8));
    arm_put(l, rd, arm_low(l, r));
    or_q(l, arm_high(l, r));
}

int arm_parallel(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned kind, unsigned op) {
    if (kind == 0 || kind == 4 || op == 5 || op == 6) return 0;
    IrValue r = ir_call(l->b, arm_ir_helpers[ARM_HELPER_PARALLEL], IR_I64, arm_zext(l, arm_get(l, rn)),
                        arm_zext(l, arm_get(l, rm)), arm_const64(l, kind << 4 | op));
    arm_put(l, rd, arm_low(l, r));
    if (kind == 1 || kind == 5) arm_put_slot(l, ARM_SLOT(ge), arm_high(l, r));
    return 1;
}

void arm_select_bytes(ArmLift *l, unsigned rd, unsigned rn, unsigned rm) {
    // GE's four bits to the low bit of each byte, then to whole bytes.
    IrValue spread = arm_bin(l, IR_MUL, flag(l, ARM_SLOT(ge)), arm_const(l, 0x00204081));
    IrValue mask = arm_bin(l, IR_MUL, arm_bini(l, IR_AND, spread, 0x01010101), arm_const(l, 0xff));
    IrValue n = arm_bin(l, IR_AND, arm_get(l, rn), mask);
    arm_put(l, rd, arm_bin(l, IR_OR, n, ir_bin(l->b, IR_ANDN, mask, arm_get(l, rm))));
}

void arm_usad8(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    IrValue r = arm_low(l, ir_call(l->b, arm_ir_helpers[ARM_HELPER_USAD8], IR_I64, arm_zext(l, arm_get(l, rn)),
                                   arm_zext(l, arm_get(l, rm)), IR_NONE));
    if (ra != 15) r = arm_bin(l, IR_ADD, r, arm_get(l, ra));
    arm_put(l, rd, r);
}

void arm_extend_add(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned rotate, unsigned kind) {
    // kind: bit 2 unsigned; 0 ..TAB16, 2 ..TAB, 3 ..TAH.
    int is_signed = !(kind & 4);
    IrValue m = arm_get(l, rm), r;
    if (rotate) m = arm_bini(l, IR_ROR, m, rotate);
    if ((kind & 3) == 0) {
        IrValue lo = arm_extend(l, m, 8, is_signed);
        IrValue hi = arm_extend(l, arm_bini(l, IR_SHR, m, 16), 8, is_signed);
        if (rn != 15) {
            IrValue n = arm_get(l, rn);
            lo = arm_bin(l, IR_ADD, lo, n);
            hi = arm_bin(l, IR_ADD, hi, arm_bini(l, IR_SHR, n, 16));
        }
        r = arm_bin(l, IR_OR, arm_bini(l, IR_AND, lo, 0xffff), arm_bini(l, IR_SHL, hi, 16));
    } else {
        r = arm_extend(l, m, (kind & 3) == 2 ? 8 : 16, is_signed);
        if (rn != 15) r = arm_bin(l, IR_ADD, r, arm_get(l, rn));
    }
    arm_put(l, rd, r);
}

static IrValue swap_bits(ArmLift *l, IrValue v, unsigned by, uint32_t mask) {
    IrValue down = arm_bini(l, IR_AND, arm_bini(l, IR_SHR, v, by), mask);
    return arm_bin(l, IR_OR, down, arm_bini(l, IR_SHL, arm_bini(l, IR_AND, v, mask), by));
}

void arm_reverse(ArmLift *l, unsigned rd, unsigned rm, unsigned kind) {
    IrValue m = arm_get(l, rm), r = ir_un(l->b, IR_BSWAP, m);
    if (kind == 1) r = arm_bini(l, IR_ROR, r, 16);
    if (kind == 2) {
        r = swap_bits(l, r, 4, 0x0f0f0f0f);
        r = swap_bits(l, r, 2, 0x33333333);
        r = swap_bits(l, r, 1, 0x55555555);
    }
    if (kind == 3) r = arm_bini(l, IR_SAR, r, 16);
    arm_put(l, rd, r);
}

void arm_clz(ArmLift *l, unsigned rd, unsigned rm) { arm_put(l, rd, ir_un(l->b, IR_CLZ, arm_get(l, rm))); }

void arm_bitfield_extract(ArmLift *l, unsigned rd, unsigned rn, unsigned lsb, unsigned width, int is_signed) {
    IrValue v = arm_get(l, rn);
    if (lsb + width < 32) v = arm_bini(l, IR_SHL, v, 32 - lsb - width);
    if (width < 32) v = arm_bini(l, is_signed ? IR_SAR : IR_SHR, v, 32 - width);
    arm_put(l, rd, v);
}

void arm_bitfield_insert(ArmLift *l, unsigned rd, unsigned rn, unsigned lsb, unsigned msb) {
    uint32_t mask = (msb - lsb == 31 ? ~0u : (1u << (msb - lsb + 1)) - 1) << lsb;
    IrValue r = arm_bini(l, IR_AND, arm_get(l, rd), ~mask);
    if (rn != 15) {
        IrValue n = arm_get(l, rn);
        if (lsb) n = arm_bini(l, IR_SHL, n, lsb);
        r = arm_bin(l, IR_OR, r, arm_bini(l, IR_AND, n, mask));
    }
    arm_put(l, rd, r);
}

void arm_pack(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned imm5, int tb) {
    IrValue n = arm_get(l, rn), m = arm_shift_imm(l, arm_get(l, rm), tb ? 2 : 0, imm5, 0).v;
    IrValue top = arm_bini(l, IR_AND, tb ? n : m, 0xffff0000u);
    arm_put(l, rd, arm_bin(l, IR_OR, top, arm_bini(l, IR_AND, tb ? m : n, 0xffff)));
}

void arm_crc32(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned size, int castagnoli) {
    IrValue r = ir_call(l->b, arm_ir_helpers[ARM_HELPER_CRC32], IR_I64, arm_zext(l, arm_get(l, rn)),
                        arm_zext(l, arm_get(l, rm)), arm_const64(l, size | (unsigned)castagnoli << 4));
    arm_put(l, rd, arm_low(l, r));
}

void arm_movt(ArmLift *l, unsigned rd, uint32_t imm16) {
    arm_put(l, rd, arm_bini(l, IR_OR, arm_bini(l, IR_AND, arm_get(l, rd), 0xffff), imm16 << 16));
}

static IrValue flags_word(ArmLift *l, uint32_t n, uint32_t z, uint32_t c, uint32_t v) {
    IrValue r = arm_bini(l, IR_SHL, flag(l, n), 31);
    r = arm_bin(l, IR_OR, r, arm_bini(l, IR_SHL, flag(l, z), 30));
    r = arm_bin(l, IR_OR, r, arm_bini(l, IR_SHL, flag(l, c), 29));
    return arm_bin(l, IR_OR, r, arm_bini(l, IR_SHL, flag(l, v), 28));
}

void arm_mrs(ArmLift *l, unsigned rd) {
    // User mode reads the application's bits and its own mode; T and IT read as zero.
    IrValue r = flags_word(l, ARM_SLOT(n), ARM_SLOT(z), ARM_SLOT(c), ARM_SLOT(v));
    r = arm_bin(l, IR_OR, r, arm_bini(l, IR_SHL, flag(l, ARM_SLOT(q)), 27));
    r = arm_bin(l, IR_OR, r, arm_bini(l, IR_SHL, flag(l, ARM_SLOT(ge)), 16));
    arm_put(l, rd, arm_bini(l, IR_OR, r, ARM_CPSR_USER));
}

void arm_msr(ArmLift *l, IrValue v, unsigned mask) {
    if (mask & 8) {
        arm_put_slot(l, ARM_SLOT(n), bit(l, v, 31));
        arm_put_slot(l, ARM_SLOT(z), bit(l, v, 30));
        arm_put_slot(l, ARM_SLOT(c), bit(l, v, 29));
        arm_put_slot(l, ARM_SLOT(v), bit(l, v, 28));
        arm_put_slot(l, ARM_SLOT(q), bit(l, v, 27));
    }
    if (mask & 4) arm_put_slot(l, ARM_SLOT(ge), arm_bini(l, IR_AND, arm_bini(l, IR_SHR, v, 16), 0xf));
}

// ---- Memory --------------------------------------------------------------------------------------

static unsigned memory_flags(unsigned rn) { return rn == 13 ? IR_MEM_STACK : 0; }

ArmAddress arm_offset(ArmLift *l, unsigned rn, IrValue offset, int add, int index, int writeback) {
    arm_gate(l);
    ArmAddress a = {.rn = rn, .back = IR_NONE, .flags = memory_flags(rn)};
    // A literal's base is the pc rounded down to a word.
    IrValue base = rn == 15 ? arm_const(l, (l->at + (l->thumb ? 4 : 8)) & ~3u) : arm_get(l, rn);
    IrValue moved = offset == IR_NONE ? base : arm_bin(l, add ? IR_ADD : IR_SUB, base, offset);
    a.addr = index && offset != IR_NONE ? arm_zext(l, moved) : rn == 15 ? arm_zext(l, base) : arm_address(l, rn);
    if (writeback) a.back = moved;
    return a;
}

static void write_back(ArmLift *l, const ArmAddress *a) {
    if (a->back != IR_NONE) arm_put(l, a->rn, a->back);
}

static IrType access_type(unsigned bytes) {
    return bytes == 1 ? IR_I8 : bytes == 2 ? IR_I16 : bytes == 4 ? IR_I32 : IR_I64;
}

void arm_load(ArmLift *l, unsigned rt, unsigned bytes, int is_signed, ArmAddress a) {
    IrValue v = ir_load(l->b, access_type(bytes), a.addr, a.flags);
    if (bytes < 4) v = ir_conv(l->b, is_signed ? IR_SEXT : IR_ZEXT, IR_I32, v);
    write_back(l, &a);
    if (rt == 15) arm_branch_reg(l, v, 1, a.rn == 13 ? IR_HINT_RETURN : IR_HINT_NONE);
    else arm_put(l, rt, v);
}

void arm_store(ArmLift *l, unsigned rt, unsigned bytes, ArmAddress a) {
    IrValue v = arm_get(l, rt);
    if (bytes < 4) v = ir_conv(l->b, IR_TRUNC, access_type(bytes), v);
    ir_store(l->b, a.addr, v, a.flags);
    write_back(l, &a);
}

void arm_load_dual(ArmLift *l, unsigned rt, unsigned rt2, ArmAddress a) {
    IrValue v = ir_load(l->b, IR_I64, a.addr, a.flags);
    write_back(l, &a);
    arm_put(l, rt, arm_low(l, v));
    arm_put(l, rt2, arm_high(l, v));
}

void arm_store_dual(ArmLift *l, unsigned rt, unsigned rt2, ArmAddress a) {
    ir_store(l->b, a.addr, arm_pair(l, arm_get(l, rt), arm_get(l, rt2)), a.flags);
    write_back(l, &a);
}

static IrValue multiple_start(ArmLift *l, unsigned rn, unsigned count, int increment, int before, IrValue *end) {
    IrValue base = arm_get(l, rn);
    *end = arm_bini(l, increment ? IR_ADD : IR_SUB, base, 4 * count);
    if (increment) return before ? arm_bini(l, IR_ADD, base, 4) : base;
    return before ? *end : arm_bini(l, IR_ADD, *end, 4);
}

void arm_load_multiple(ArmLift *l, unsigned rn, unsigned list, int writeback, int increment, int before) {
    if (!list) { // UNPREDICTABLE; T32 decodes push {} so
        arm_undefined(l, 0);
        return;
    }
    arm_gate(l);
    IrBlock *b = l->b;
    unsigned regs[16], n = 0, flags = memory_flags(rn);
    for (unsigned r = 0; r < 16; ++r)
        if (list >> r & 1) regs[n++] = r;
    IrValue end, at = multiple_start(l, rn, n, increment, before, &end), loaded[16];
    for (unsigned i = 0; i < n; i += 2) { // two registers an access
        IrValue addr = arm_zext(l, i ? arm_bini(l, IR_ADD, at, 4 * i) : at);
        if (i + 1 == n) {
            loaded[i] = ir_load(b, IR_I32, addr, flags);
        } else {
            IrValue pair = ir_load(b, IR_I64, addr, flags);
            loaded[i] = arm_low(l, pair), loaded[i + 1] = arm_high(l, pair);
        }
    }
    if (writeback && !(list >> rn & 1)) arm_put(l, rn, end);
    for (unsigned i = 0; i < n && regs[i] != 15; ++i) arm_put(l, regs[i], loaded[i]);
    if (list >> 15 & 1) arm_branch_reg(l, loaded[n - 1], 1, IR_HINT_RETURN);
}

void arm_store_multiple(ArmLift *l, unsigned rn, unsigned list, int writeback, int increment, int before) {
    if (!list) { // UNPREDICTABLE; T32 decodes push {} so
        arm_undefined(l, 0);
        return;
    }
    arm_gate(l);
    IrBlock *b = l->b;
    unsigned regs[16], n = 0, flags = memory_flags(rn);
    for (unsigned r = 0; r < 16; ++r)
        if (list >> r & 1) regs[n++] = r;
    IrValue end, at = arm_zext(l, multiple_start(l, rn, n, increment, before, &end));
    if (n == 1) {
        ir_store(b, at, arm_get(l, regs[0]), flags);
    } else if (n == 2) {
        ir_store(b, at, arm_pair(l, arm_get(l, regs[0]), arm_get(l, regs[1])), flags);
    } else {
        // One access (ir.h: an instruction stores once), through the scratch.
        for (unsigned i = 0; i < n; ++i) ir_put(b, ARM_SLOT(scratch) + 4 * i, arm_get(l, regs[i]));
        ir_store_state(b, at, ARM_SLOT(scratch), 4 * n, IR_NONE, flags);
    }
    if (writeback) arm_put(l, rn, end);
}

// The exclusives as the AArch64 front end has them: the store is a compare-and-swap with what the
// load saw, which writes the same value back when the monitor is not armed.
void arm_load_exclusive(ArmLift *l, unsigned rt, unsigned rt2, unsigned rn, unsigned bytes, uint32_t offset) {
    arm_gate(l);
    IrBlock *b = l->b;
    IrValue addr = offset ? arm_zext(l, arm_bini(l, IR_ADD, arm_get(l, rn), offset)) : arm_address(l, rn);
    IrValue v = ir_load(b, access_type(bytes), addr, memory_flags(rn));
    ir_put(b, ARM_SLOT(excl_addr), addr);
    ir_put(b, ARM_SLOT(excl_val), bytes == 8 ? v : arm_zext(l, v));
    ir_put(b, ARM_SLOT(excl_size), arm_const(l, bytes));
    if (bytes == 8) {
        arm_put(l, rt, arm_low(l, v));
        arm_put(l, rt2, arm_high(l, v));
    } else {
        arm_put(l, rt, bytes < 4 ? ir_conv(b, IR_ZEXT, IR_I32, v) : v);
    }
}

void arm_store_exclusive(ArmLift *l, unsigned rd, unsigned rt, unsigned rt2, unsigned rn, unsigned bytes, uint32_t offset) {
    arm_gate(l);
    IrBlock *b = l->b;
    IrType ty = access_type(bytes);
    IrValue addr = offset ? arm_zext(l, arm_bini(l, IR_ADD, arm_get(l, rn), offset)) : arm_address(l, rn);
    IrValue armed = arm_bin(l, IR_AND, ir_cmp(b, IR_EQ, addr, ir_get(b, IR_I64, ARM_SLOT(excl_addr))),
                            ir_cmp(b, IR_EQ, flag(l, ARM_SLOT(excl_size)), arm_const(l, bytes)));
    IrValue seen = ir_get(b, IR_I64, ARM_SLOT(excl_val));
    IrValue v = bytes == 8 ? arm_pair(l, arm_get(l, rt), arm_get(l, rt2)) : arm_zext(l, arm_get(l, rt));
    IrValue to = ir_select(b, armed, v, seen);
    if (ty != IR_I64) seen = ir_conv(b, IR_TRUNC, ty, seen), to = ir_conv(b, IR_TRUNC, ty, to);
    IrValue old = ir_cmpxchg(b, addr, seen, to, memory_flags(rn));
    IrValue done = arm_bin(l, IR_AND, armed, ir_cmp(b, IR_EQ, old, seen));
    ir_put(b, ARM_SLOT(excl_size), arm_const(l, 0));
    arm_put(l, rd, arm_bini(l, IR_XOR, done, 1));
}

void arm_clrex(ArmLift *l) { arm_put_slot(l, ARM_SLOT(excl_size), arm_const(l, 0)); }

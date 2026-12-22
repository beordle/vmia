// T32 (Thumb-2) decoding (lift_ops.h).

#include "lift_ops.h"

static inline unsigned field(uint32_t insn, unsigned at, unsigned bits) { return insn >> at & ((1u << bits) - 1); }

static uint32_t sign(uint32_t v, unsigned bits) {
    uint32_t m = 1u << (bits - 1);
    return (v ^ m) - m;
}

static ArmOperand plain(IrValue v) { return (ArmOperand){.v = v, .carry = IR_NONE}; }

// ---- 16 bits ------------------------------------------------------------------------------------

static void data_register(ArmLift *l, uint32_t insn, int s) {
    unsigned op = field(insn, 6, 4), rm = field(insn, 3, 3), rd = insn & 7;
    IrValue d = arm_get(l, rd), m = arm_get(l, rm);
    static const ArmAlu alu[16] = {
        [0] = ARM_AND, [1] = ARM_EOR, [5] = ARM_ADC, [6] = ARM_SBC, [8] = ARM_TST, [10] = ARM_CMP,
        [11] = ARM_CMN, [12] = ARM_ORR, [14] = ARM_BIC, [15] = ARM_MVN,
    };
    switch (op) {
    case 2: case 3: case 4: case 7: // LSL, LSR, ASR, ROR by a register
        arm_alu(l, ARM_MOV, s, rd, IR_NONE, arm_shift_reg(l, d, op == 7 ? 3 : op - 2, m, s), insn);
        return;
    case 9: arm_alu(l, ARM_RSB, s, rd, m, plain(arm_const(l, 0)), insn); return; // RSB #0
    case 13: arm_multiply(l, ARM_MUL, s, rd, 0, rm, rd, 0); return;
    default: arm_alu(l, alu[op], s, rd, d, plain(m), insn); return;
    }
}

static void miscellaneous16(ArmLift *l, uint32_t insn) {
    unsigned rd = insn & 7, rm = field(insn, 3, 3);
    switch (field(insn, 8, 4)) {
    case 0: // ADD, SUB sp
        arm_alu(l, insn & 0x80 ? ARM_SUB : ARM_ADD, 0, 13, arm_get(l, 13), plain(arm_const(l, (insn & 0x7f) * 4)), insn);
        return;
    case 1: case 3: case 9: case 11: { // CBZ, CBNZ
        uint32_t to = l->at + 4 + (field(insn, 9, 1) << 6 | field(insn, 3, 5) << 1);
        l->pred = ir_cmp(l->b, insn & 0x800 ? IR_NE : IR_EQ, arm_get(l, rd), arm_const(l, 0));
        arm_branch(l, to, 1, 0);
        return;
    }
    case 2: {
        static const uint8_t kinds[4] = {3, 2, 7, 6}; // SXTH, SXTB, UXTH, UXTB
        arm_extend_add(l, rd, 15, rm, 0, kinds[field(insn, 6, 2)]);
        return;
    }
    case 4: case 5: arm_store_multiple(l, 13, (insn & 0xff) | (insn & 0x100) << 6, 1, 0, 1); return;
    case 12: case 13: arm_load_multiple(l, 13, (insn & 0xff) | (insn & 0x100) << 7, 1, 1, 0); return;
    case 10:
        if (field(insn, 6, 2) != 2) {
            arm_reverse(l, rd, rm, field(insn, 6, 2));
            return;
        }
        break;
    case 14: arm_breakpoint(l, insn & 0xff); return;
    case 15:
        if (insn & 15) { // IT: the state of the next instructions, which the pc carries
            l->next = arm_pc(l->at + 2, 1, insn & 0xff);
        } else if ((insn >> 4 & 15) == 1 || (insn >> 4 & 15) == 2) {
            l->b->spin_hint = 1; // YIELD, WFE
        }
        return;
    default: break; // SETEND (no big-endian data), CPS
    }
    arm_undefined(l, insn);
}

void arm_lift_thumb16(ArmLift *l, uint32_t insn) {
    int s = !l->it; // in an IT block the 16-bit forms do not set the flags
    unsigned rd = insn & 7, rn = field(insn, 3, 3), rm = field(insn, 6, 3), imm8 = insn & 0xff, high = field(insn, 8, 3);
    switch (insn >> 12) {
    case 0: case 1:
        if (field(insn, 11, 2) != 3) {
            arm_alu(l, ARM_MOV, s, rd, IR_NONE, arm_shift_imm(l, arm_get(l, rn), field(insn, 11, 2), field(insn, 6, 5), s), insn);
        } else {
            IrValue m = insn & 0x400 ? arm_const(l, rm) : arm_get(l, rm);
            arm_alu(l, insn & 0x200 ? ARM_SUB : ARM_ADD, s, rd, arm_get(l, rn), plain(m), insn);
        }
        return;
    case 2: case 3: {
        static const ArmAlu ops[4] = {ARM_MOV, ARM_CMP, ARM_ADD, ARM_SUB};
        arm_alu(l, ops[field(insn, 11, 2)], s, high, arm_get(l, high), plain(arm_const(l, imm8)), insn);
        return;
    }
    case 4:
        if (insn & 0x800) { // LDR (literal)
            arm_load(l, high, 4, 0, arm_offset(l, 15, arm_const(l, imm8 * 4), 1, 1, 0));
        } else if (!(insn & 0x400)) {
            data_register(l, insn, s);
        } else {
            unsigned d = rd | (insn >> 4 & 8), m = field(insn, 3, 4);
            switch (field(insn, 8, 2)) {
            case 0: arm_alu(l, ARM_ADD, 0, d, arm_get(l, d), plain(arm_get(l, m)), insn); return;
            case 1: arm_alu(l, ARM_CMP, 1, d, arm_get(l, d), plain(arm_get(l, m)), insn); return;
            case 2:
                if (d == 15) arm_branch_reg(l, arm_get(l, m), 0, m == 14 ? IR_HINT_RETURN : IR_HINT_NONE);
                else arm_put(l, d, arm_get(l, m));
                return;
            default: {
                IrValue to = arm_get(l, m);
                if (!(insn & 0x80)) {
                    arm_branch_reg(l, to, 1, m == 14 ? IR_HINT_RETURN : IR_HINT_NONE);
                    return;
                }
                arm_gate(l);
                arm_put(l, 14, arm_const(l, (uint32_t)arm_return_address(l)));
                arm_branch_reg(l, to, 1, IR_HINT_CALL);
                return;
            }
            }
        }
        return;
    case 5: {
        static const struct { uint8_t load, bytes, is_signed; } ops[8] = {
            {0, 4, 0}, {0, 2, 0}, {0, 1, 0}, {1, 1, 1}, {1, 4, 0}, {1, 2, 0}, {1, 1, 0}, {1, 2, 1},
        };
        unsigned op = field(insn, 9, 3);
        ArmAddress a = arm_offset(l, rn, arm_get(l, rm), 1, 1, 0);
        if (ops[op].load) arm_load(l, rd, ops[op].bytes, ops[op].is_signed, a);
        else arm_store(l, rd, ops[op].bytes, a);
        return;
    }
    case 6: case 7: case 8: {
        unsigned bytes = insn >> 12 == 6 ? 4 : insn >> 12 == 7 ? 1 : 2;
        ArmAddress a = arm_offset(l, rn, arm_const(l, field(insn, 6, 5) * bytes), 1, 1, 0);
        if (insn & 0x800) arm_load(l, rd, bytes, 0, a);
        else arm_store(l, rd, bytes, a);
        return;
    }
    case 9: {
        ArmAddress a = arm_offset(l, 13, arm_const(l, imm8 * 4), 1, 1, 0);
        if (insn & 0x800) arm_load(l, high, 4, 0, a);
        else arm_store(l, high, 4, a);
        return;
    }
    case 10: { // ADR, ADD rd, sp
        IrValue base = insn & 0x800 ? arm_get(l, 13) : arm_const(l, (l->at + 4) & ~3u);
        arm_put(l, high, arm_bini(l, IR_ADD, base, imm8 * 4));
        return;
    }
    case 11: miscellaneous16(l, insn); return;
    case 12:
        if (!imm8) arm_undefined(l, insn);
        else if (insn & 0x800) arm_load_multiple(l, high, imm8, 1, 1, 0);
        else arm_store_multiple(l, high, imm8, 1, 1, 0);
        return;
    case 13: {
        unsigned cond = field(insn, 8, 4);
        if (cond == 15) {
            arm_gate(l);
            ir_term_syscall(l->b, l->next); // EABI: the number is r7, the immediate ignored
            l->ended = 1;
        } else if (cond == 14) {
            arm_undefined(l, insn); // UDF
        } else {
            l->pred = arm_cond(l, cond);
            arm_branch(l, l->at + 4 + sign(imm8, 8) * 2, 1, 0);
        }
        return;
    }
    default: arm_branch(l, l->at + 4 + sign(insn & 0x7ff, 11) * 2, 1, 0); return;
    }
}

// ---- 32 bits ------------------------------------------------------------------------------------

static void multiple(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned op = field(hw1, 7, 2), rn = hw1 & 15, w = field(hw1, 5, 1);
    if (op == 0 || op == 3 || !hw2) arm_undefined(l, insn); // RFE, SRS
    else if (hw1 & 0x10) arm_load_multiple(l, rn, hw2, w, op == 1, op == 2);
    else arm_store_multiple(l, rn, hw2, w, op == 1, op == 2);
}

static void dual_or_exclusive(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned rn = hw1 & 15, rt = hw2 >> 12, rt2 = field(hw2, 8, 4), imm8 = hw2 & 0xff, load = hw1 >> 4 & 1;
    int p = hw1 >> 8 & 1, u = hw1 >> 7 & 1, w = hw1 >> 5 & 1;
    if (p || w) {
        ArmAddress a = arm_offset(l, rn, arm_const(l, imm8 * 4), u, p, w);
        if (load) arm_load_dual(l, rt, rt2, a);
        else arm_store_dual(l, rt, rt2, a);
        return;
    }
    if (!u) {
        if (load) arm_load_exclusive(l, rt, 15, rn, 4, imm8 * 4);
        else arm_store_exclusive(l, rt2, rt, 15, rn, 4, imm8 * 4);
        return;
    }
    unsigned op = field(hw2, 4, 4);
    if (op < 2 && load) { // TBB, TBH
        IrValue index = arm_get(l, hw2 & 15);
        arm_gate(l);
        IrValue base = rn == 15 ? arm_const(l, l->at + 4) : arm_get(l, rn);
        IrValue at = arm_zext(l, arm_bin(l, IR_ADD, base, op ? arm_bini(l, IR_SHL, index, 1) : index));
        IrValue half = ir_conv(l->b, IR_ZEXT, IR_I32, ir_load(l->b, op ? IR_I16 : IR_I8, at, 0));
        IrValue to = arm_bini(l, IR_ADD, arm_bini(l, IR_SHL, half, 1), l->at + 4);
        arm_branch_reg(l, to, 0, IR_HINT_NONE);
        return;
    }
    unsigned size = op & 3, bytes = 1u << size;
    switch (op >> 2) {
    case 1: // LDREXB, H, D
        if (size == 2) break;
        if (load) arm_load_exclusive(l, rt, rt2, rn, bytes, 0);
        else arm_store_exclusive(l, hw2 & 15, rt, rt2, rn, bytes, 0);
        return;
    case 2: { // LDA, STL
        if (size == 3) break;
        ArmAddress a = arm_offset(l, rn, IR_NONE, 1, 1, 0);
        if (load) arm_load(l, rt, bytes, 0, a);
        else arm_store(l, rt, bytes, a);
        return;
    }
    case 3: // LDAEX, STLEX
        if (load) arm_load_exclusive(l, rt, rt2, rn, bytes, 0);
        else arm_store_exclusive(l, hw2 & 15, rt, rt2, rn, bytes, 0);
        return;
    default: break;
    }
    arm_undefined(l, insn);
}

// The operation of T32's data processing with a modified immediate or a shifted register; rn 15
// (MOV, MVN) and rd 15 with S (TST, TEQ, CMP, CMN) make others of them. -1: none.
static int alu_of(unsigned op, unsigned rn, unsigned rd, int s) {
    int test = rd == 15 && s;
    switch (op) {
    case 0: return test ? ARM_TST : ARM_AND;
    case 1: return ARM_BIC;
    case 2: return rn == 15 ? ARM_MOV : ARM_ORR;
    case 3: return rn == 15 ? ARM_MVN : ARM_ORN;
    case 4: return test ? ARM_TEQ : ARM_EOR;
    case 8: return test ? ARM_CMN : ARM_ADD;
    case 10: return ARM_ADC;
    case 11: return ARM_SBC;
    case 13: return test ? ARM_CMP : ARM_SUB;
    case 14: return ARM_RSB;
    default: return -1;
    }
}

static void data_shifted(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned op = field(hw1, 5, 4), rn = hw1 & 15, rd = field(hw2, 8, 4), rm = hw2 & 15;
    unsigned imm5 = field(hw2, 12, 3) << 2 | field(hw2, 6, 2), type = field(hw2, 4, 2);
    int s = hw1 >> 4 & 1;
    if (op == 6) {
        if (s || (type & 1)) arm_undefined(l, insn);
        else arm_pack(l, rd, rn, rm, imm5, type >> 1);
        return;
    }
    int alu = alu_of(op, rn, rd, s);
    if (alu < 0) {
        arm_undefined(l, insn);
        return;
    }
    int logical = op < 8;
    ArmOperand m = arm_shift_imm(l, arm_get(l, rm), type, imm5, s && logical);
    arm_alu(l, (ArmAlu)alu, s, rd, alu == ARM_MOV || alu == ARM_MVN ? IR_NONE : arm_get(l, rn), m, insn);
}

static ArmOperand expand_immediate(ArmLift *l, uint32_t imm12) {
    uint32_t b = imm12 & 0xff;
    if (!(imm12 >> 10)) {
        static const uint32_t spread[4] = {1, 0x00010001, 0x01000100, 0x01010101};
        return plain(arm_const(l, b * spread[imm12 >> 8 & 3]));
    }
    unsigned rotate = imm12 >> 7;
    uint32_t v = 0x80 | (imm12 & 0x7f);
    v = v >> rotate | v << (32 - rotate);
    return (ArmOperand){.v = arm_const(l, v), .carry = arm_const(l, v >> 31)};
}

static void data_immediate(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned rn = hw1 & 15, rd = field(hw2, 8, 4);
    uint32_t imm12 = field(hw1, 10, 1) << 11 | field(hw2, 12, 3) << 8 | (hw2 & 0xff);
    if (!(hw1 & 0x200)) {
        int s = hw1 >> 4 & 1, alu = alu_of(field(hw1, 5, 4), rn, rd, s);
        if (alu < 0) arm_undefined(l, insn);
        else arm_alu(l, (ArmAlu)alu, s, rd, alu == ARM_MOV || alu == ARM_MVN ? IR_NONE : arm_get(l, rn), expand_immediate(l, imm12), insn);
        return;
    }
    unsigned op = field(hw1, 4, 5), lsb = field(hw2, 12, 3) << 2 | field(hw2, 6, 2), low5 = hw2 & 31;
    uint32_t imm16 = rn << 12 | imm12;
    switch (op) {
    case 0: case 10: { // ADDW, SUBW, ADR
        IrValue n = rn == 15 ? arm_const(l, (l->at + 4) & ~3u) : arm_get(l, rn);
        arm_put(l, rd, arm_bini(l, op ? IR_SUB : IR_ADD, n, imm12));
        return;
    }
    case 4: arm_put(l, rd, arm_const(l, imm16)); return;
    case 12: arm_movt(l, rd, imm16); return;
    case 16: case 18: case 24: case 26: { // SSAT, USAT (16)
        int u = op >= 24;
        if ((op & 2) && !lsb) {
            arm_saturate(l, rd, arm_get(l, rn), IR_NONE, u ? ARM_SAT_USAT16 : ARM_SAT_SSAT16, (hw2 & 15) + !u);
        } else {
            IrValue v = arm_shift_imm(l, arm_get(l, rn), op & 2, lsb, 0).v;
            arm_saturate(l, rd, v, IR_NONE, u ? ARM_SAT_USAT : ARM_SAT_SSAT, low5 + !u);
        }
        return;
    }
    case 20: case 28:
        if (lsb + low5 >= 32) break;
        arm_bitfield_extract(l, rd, rn, lsb, low5 + 1, op == 20);
        return;
    case 22:
        if (low5 < lsb) break;
        arm_bitfield_insert(l, rd, rn, lsb, low5);
        return;
    default: break;
    }
    arm_undefined(l, insn);
}

static void branch_or_misc(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    uint32_t s = field(hw1, 10, 1), j1 = field(hw2, 13, 1), j2 = field(hw2, 11, 1);
    if (hw2 & 0x5000) { // B (T4), BL, BLX
        uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
        uint32_t offset = sign(s << 24 | i1 << 23 | i2 << 22 | (hw1 & 0x3ff) << 12 | (hw2 & 0x7ff) << 1, 25);
        if ((hw2 & 0x5000) == 0x1000) arm_branch(l, l->at + 4 + offset, 1, 0);
        else if (hw2 & 0x1000) arm_branch(l, l->at + 4 + offset, 1, 1);
        else if (hw2 & 1) arm_undefined(l, insn);
        else arm_branch(l, ((l->at + 4) & ~3u) + offset, 0, 1);
        return;
    }
    unsigned op = field(hw1, 4, 7);
    if ((op & 0x38) != 0x38) { // B<c> (T3)
        uint32_t offset = sign(s << 20 | j2 << 19 | j1 << 18 | (hw1 & 0x3f) << 12 | (hw2 & 0x7ff) << 1, 21);
        l->pred = arm_cond(l, field(hw1, 6, 4));
        arm_branch(l, l->at + 4 + offset, 1, 0);
        return;
    }
    switch (op) {
    case 0x38:
        if (hw2 & 0x20) break;
        arm_msr(l, arm_get(l, hw1 & 15), field(hw2, 8, 4));
        return;
    case 0x3a:
        if (hw2 & 0x700) break; // CPS
        if ((hw2 & 0xff) == 1 || (hw2 & 0xff) == 2) l->b->spin_hint = 1;
        return;
    case 0x3b:
        switch (field(hw2, 4, 4)) {
        case 2: arm_clrex(l); return;
        case 4: case 5: case 6: return;
        default: break;
        }
        break;
    case 0x3c: arm_branch_reg(l, arm_get(l, hw1 & 15), 1, IR_HINT_NONE); return; // BXJ
    case 0x3e:
        if (hw2 & 0x20) break;
        arm_mrs(l, field(hw2, 8, 4));
        return;
    default: break;
    }
    arm_undefined(l, insn);
}

static void single(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned rn = hw1 & 15, rt = hw2 >> 12, size = field(hw1, 5, 2), load = hw1 >> 4 & 1, is_signed = hw1 >> 8 & 1;
    if (size == 3 || (is_signed && (!load || size == 2)) || (!load && rn == 15)) {
        arm_undefined(l, insn);
        return;
    }
    // A byte or halfword loaded into the pc is a preload hint.
    int hint = load && rt == 15 && size != 2;
    IrValue offset;
    int add = 1, index = 1, writeback = 0;
    if (rn == 15) {
        offset = arm_const(l, hw2 & 0xfff), add = hw1 >> 7 & 1;
    } else if (hw1 & 0x80) {
        offset = arm_const(l, hw2 & 0xfff);
    } else if (hw2 & 0x800) {
        index = hw2 >> 10 & 1, add = hw2 >> 9 & 1, writeback = hw2 >> 8 & 1;
        if (!index && !writeback) {
            arm_undefined(l, insn);
            return;
        }
        if (writeback) hint = 0;
        offset = arm_const(l, hw2 & 0xff);
    } else if (hw2 & 0x7c0) {
        arm_undefined(l, insn);
        return;
    } else {
        offset = arm_shift_imm(l, arm_get(l, hw2 & 15), 0, field(hw2, 4, 2), 0).v;
    }
    if (hint) return;
    ArmAddress a = arm_offset(l, rn, offset, add, index, writeback);
    if (load) arm_load(l, rt, 1u << size, (int)is_signed, a);
    else arm_store(l, rt, 1u << size, a);
}

static void data_register32(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned op = field(hw1, 4, 4), op2 = field(hw2, 4, 4), rn = hw1 & 15, rd = field(hw2, 8, 4), rm = hw2 & 15;
    if (op < 8 && op2 == 0) {
        int s = op & 1;
        arm_alu(l, ARM_MOV, s, rd, IR_NONE, arm_shift_reg(l, arm_get(l, rn), op >> 1, arm_get(l, rm), s), insn);
        return;
    }
    if (op < 6 && (op2 & 8)) {
        static const uint8_t kinds[6] = {3, 7, 0, 4, 2, 6}; // SXTAH, UXTAH, SXTAB16, UXTAB16, SXTAB, UXTAB
        arm_extend_add(l, rd, rn, rm, 8 * (op2 & 3), kinds[op]);
        return;
    }
    if (op >= 8 && op2 < 8) { // T32's order of the parallel operations to A32's
        static const uint8_t ops[8] = {4, 0, 1, 8, 7, 3, 2, 8}, kinds[8] = {1, 2, 3, 0, 5, 6, 7, 0};
        if (ops[op & 7] < 8 && arm_parallel(l, rd, rn, rm, kinds[op2 & 7], ops[op & 7])) return;
    } else if (op >= 8 && op2 < 12) {
        unsigned kind = op2 & 3;
        switch (op) {
        case 8: {
            static const uint8_t sat[4] = {ARM_SAT_QADD, ARM_SAT_QDADD, ARM_SAT_QSUB, ARM_SAT_QDSUB};
            arm_saturate(l, rd, arm_get(l, rm), arm_get(l, rn), sat[kind], 32);
            return;
        }
        case 9: arm_reverse(l, rd, rm, kind); return;
        case 10:
            if (kind) break;
            arm_select_bytes(l, rd, rn, rm);
            return;
        case 11:
            if (kind) break;
            arm_clz(l, rd, rm);
            return;
        case 12: case 13:
            if (kind == 3) break;
            arm_crc32(l, rd, rn, rm, kind, op == 13);
            return;
        default: break;
        }
    }
    arm_undefined(l, insn);
}

static void multiply(ArmLift *l, uint32_t hw1, uint32_t hw2, uint32_t insn) {
    unsigned op = field(hw1, 4, 3), op2 = field(hw2, 4, 4);
    unsigned rn = hw1 & 15, ra = hw2 >> 12, rd = field(hw2, 8, 4), rm = hw2 & 15;
    if (hw1 & 0x80) { // long: ra is the low register
        switch (op << 4 | op2) {
        case 0x00: arm_multiply(l, ARM_SMULL, 0, ra, rd, rn, rm, 0); return;
        case 0x1f: arm_divide(l, rd, rn, rm, 1); return;
        case 0x20: arm_multiply(l, ARM_UMULL, 0, ra, rd, rn, rm, 0); return;
        case 0x3f: arm_divide(l, rd, rn, rm, 0); return;
        case 0x40: arm_multiply(l, ARM_SMLAL, 0, ra, rd, rn, rm, 0); return;
        case 0x48: case 0x49: case 0x4a: case 0x4b: arm_smlalxy(l, ra, rd, rn, rm, op2 >> 1 & 1, op2 & 1); return;
        case 0x4c: case 0x4d: arm_smlald(l, ra, rd, rn, rm, op2 & 1, 0); return;
        case 0x5c: case 0x5d: arm_smlald(l, ra, rd, rn, rm, op2 & 1, 1); return;
        case 0x60: arm_multiply(l, ARM_UMLAL, 0, ra, rd, rn, rm, 0); return;
        case 0x66: arm_multiply(l, ARM_UMAAL, 0, ra, rd, rn, rm, 0); return;
        default: arm_undefined(l, insn); return;
        }
    }
    if (op == 1 && op2 < 4) arm_smlaxy(l, rd, rn, rm, ra, op2 >> 1, op2 & 1);
    else if (op2 > 1) arm_undefined(l, insn);
    else if (op == 0) arm_multiply(l, op2 ? ARM_MLS : ra == 15 ? ARM_MUL : ARM_MLA, 0, rd, 0, rn, rm, ra);
    else if (op == 2 || op == 4) arm_smlad(l, rd, rn, rm, ra, (int)op2, op == 4);
    else if (op == 3) arm_smlawy(l, rd, rn, rm, ra, (int)op2);
    else if (op == 5 || op == 6) arm_smmla(l, rd, rn, rm, ra, (int)op2, op == 6);
    else if (op2 == 0) arm_usad8(l, rd, rn, rm, ra);
    else arm_undefined(l, insn);
}

void arm_lift_thumb32(ArmLift *l, uint32_t hw1, uint32_t hw2) {
    uint32_t insn = hw1 << 16 | hw2;
    if ((hw1 & 0xfe40) == 0xe800) multiple(l, hw1, hw2, insn);
    else if ((hw1 & 0xfe40) == 0xe840) dual_or_exclusive(l, hw1, hw2, insn);
    else if ((hw1 & 0xfe00) == 0xea00) data_shifted(l, hw1, hw2, insn);
    else if ((hw1 & 0xef00) == 0xef00) arm_neon(l, 0xf2000000u | (insn >> 4 & 0x01000000u) | (insn & 0xffffffu));
    else if ((hw1 & 0xfc00) == 0xec00) arm_coprocessor(l, insn); // cond AL's bits, as it happens
    else if ((hw1 & 0xfc00) == 0xfc00) arm_coprocessor_uncond(l, insn);
    else if ((hw1 & 0xf800) == 0xf000) (hw2 & 0x8000 ? branch_or_misc : data_immediate)(l, hw1, hw2, insn);
    else if ((hw1 & 0xff10) == 0xf900) arm_neon_memory(l, 0xf4000000u | (insn & 0xffffffu));
    else if ((hw1 & 0xfe00) == 0xf800) single(l, hw1, hw2, insn);
    else if ((hw1 & 0xff00) == 0xfa00) data_register32(l, hw1, hw2, insn);
    else multiply(l, hw1, hw2, insn);
}

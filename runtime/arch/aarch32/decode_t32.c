// The T32 decoder (lift_internal.h): ARM DDI 0406C, chapter A6 ("Thumb Instruction Set
// Encoding"), 16-bit and 32-bit (Thumb-2), as ARMv8's AArch32 has it at EL0. The block loop
// (lift.c) has set the IT block's condition; the decoders here turn each encoding into the
// semantics lift.c shares with A32.

#include "lift_internal.h"

static uint32_t bits(uint32_t v, unsigned hi, unsigned lo) { return (v >> lo) & ((1u << (hi - lo + 1)) - 1u); }
static uint32_t bit(uint32_t v, unsigned n) { return (v >> n) & 1u; }
static int in_it(const A32Lift *L) { return L->it != 0; }
static int last_in_it(const A32Lift *L) { return (L->it & 0xfu) == 8u; }

static int branch_to(A32Lift *L, uint32_t target, int thumb) { return a32_jump(L, aarch32_key(target, thumb, 0)); }

// BL and BLX (immediate): LR is the next instruction's address with the T bit.
static int call_to(A32Lift *L, uint32_t target, int thumb) {
    if (in_it(L) && !last_in_it(L)) return a32_undefined(L);
    int always = L->cond == IR_NONE;
    a32_wr_reg(L, 14, a32_code_address(L, (L->addr + L->size) | 1u));
    branch_to(L, target, thumb);
    if (always) {
        L->b->term.hint = IR_HINT_CALL;
        L->b->term.pc_false = L->next_key;
    }
    return A32_ENDED;
}

// ---- 16-bit --------------------------------------------------------------------------------------

static int shift_add_sub_mov_cmp(A32Lift *L, uint32_t hw) {
    unsigned opc = bits(hw, 13, 9), rd = bits(hw, 2, 0), rm = bits(hw, 5, 3);
    int s = !in_it(L);
    IrValue carry;
    if (opc < 12) { // LSL, LSR, ASR (immediate); LSL #0 is MOV(S) Rd, Rm
        IrValue r = a32_shift_imm(L, opc >> 2, bits(hw, 10, 6), a32_rd(L, rm), &carry);
        return a32_dp(L, A32_MOV, s, rd, IR_NONE, r, carry);
    }
    switch (opc) {
    case 12: return a32_dp(L, A32_ADD, s, rd, a32_rd(L, rm), a32_rd(L, bits(hw, 8, 6)), IR_NONE);
    case 13: return a32_dp(L, A32_SUB, s, rd, a32_rd(L, rm), a32_rd(L, bits(hw, 8, 6)), IR_NONE);
    case 14: return a32_dp(L, A32_ADD, s, rd, a32_rd(L, rm), a32_c32(L, bits(hw, 8, 6)), IR_NONE);
    case 15: return a32_dp(L, A32_SUB, s, rd, a32_rd(L, rm), a32_c32(L, bits(hw, 8, 6)), IR_NONE);
    default: break;
    }
    unsigned rdn = bits(hw, 10, 8);
    IrValue imm = a32_c32(L, bits(hw, 7, 0));
    switch (opc >> 2) {
    case 4: return a32_dp(L, A32_MOV, s, rdn, IR_NONE, imm, IR_NONE);
    case 5: return a32_dp(L, A32_CMP, 1, rdn, a32_rd(L, rdn), imm, IR_NONE);
    case 6: return a32_dp(L, A32_ADD, s, rdn, a32_rd(L, rdn), imm, IR_NONE);
    default: return a32_dp(L, A32_SUB, s, rdn, a32_rd(L, rdn), imm, IR_NONE);
    }
}

static int data_processing16(A32Lift *L, uint32_t hw) {
    unsigned op = bits(hw, 9, 6), rm = bits(hw, 5, 3), rdn = bits(hw, 2, 0);
    int s = !in_it(L);
    IrValue a = a32_rd(L, rdn), m = a32_rd(L, rm), carry;
    switch (op) {
    case 2: case 3: case 4: case 7: { // LSL, LSR, ASR, ROR (register)
        static const unsigned type[8] = {0, 0, A32_LSL, A32_LSR, A32_ASR, 0, 0, A32_ROR};
        IrValue r = a32_shift_reg(L, type[op], m, a, &carry);
        return a32_dp(L, A32_MOV, s, rdn, IR_NONE, r, carry);
    }
    case 8: return a32_dp(L, A32_TST, 1, rdn, a, m, IR_NONE);
    case 9: return a32_dp(L, A32_RSB, s, rdn, m, a32_c32(L, 0), IR_NONE); // RSB Rd, Rn, #0
    case 10: return a32_dp(L, A32_CMP, 1, rdn, a, m, IR_NONE);
    case 11: return a32_dp(L, A32_CMN, 1, rdn, a, m, IR_NONE);
    case 13: return a32_mul(L, A32_MUL, s, rdn, rm, rdn, 0);
    default: {
        static const unsigned ops[16] = {A32_AND, A32_EOR, 0, 0, 0, A32_ADC, A32_SBC, 0,
                                         0, 0, 0, 0, A32_ORR, 0, A32_BIC, A32_MVN};
        return a32_dp(L, ops[op], s, rdn, a, m, IR_NONE);
    }
    }
}

static int special_data_branch(A32Lift *L, uint32_t hw) {
    unsigned op = bits(hw, 9, 6), rm = bits(hw, 6, 3), rdn = bit(hw, 7) << 3 | bits(hw, 2, 0);
    switch (op >> 2) {
    case 0: // ADD Rdn, Rm (high registers); to PC: a branch
        if (rdn == 15 && in_it(L) && !last_in_it(L)) return a32_undefined(L);
        return a32_dp(L, A32_ADD, 0, rdn, a32_rd(L, rdn), a32_rd(L, rm), IR_NONE);
    case 1:
        if (op == 4) return a32_undefined(L);
        return a32_dp(L, A32_CMP, 1, rdn, a32_rd(L, rdn), a32_rd(L, rm), IR_NONE);
    case 2:
        if (rdn == 15 && in_it(L) && !last_in_it(L)) return a32_undefined(L);
        return a32_dp(L, A32_MOV, 0, rdn, IR_NONE, a32_rd(L, rm), IR_NONE);
    default:
        if (bits(hw, 2, 0) || (in_it(L) && !last_in_it(L))) return a32_undefined(L);
        if (!bit(hw, 7)) return a32_bx(L, a32_rd(L, rm), rm == 14 ? IR_HINT_RETURN : IR_HINT_NONE); // BX
        if (rm == 15) return a32_undefined(L);
        { // BLX register
            IrValue target = a32_rd(L, rm);
            a32_skip_unless(L);
            a32_wr_reg(L, 14, a32_code_address(L, (L->addr + 2) | 1u));
            a32_bx(L, target, IR_HINT_CALL);
            L->b->term.pc_false = L->next_key;
            return A32_ENDED;
        }
    }
}

static int load_store16(A32Lift *L, uint32_t hw) {
    unsigned rt = bits(hw, 2, 0), rn = bits(hw, 5, 3);
    if (bits(hw, 15, 12) == 5) { // register offset
        static const struct { unsigned char load, size, sign; } f[8] = {
            {0, 4, 0}, {0, 2, 0}, {0, 1, 0}, {1, 1, 1}, {1, 4, 0}, {1, 2, 0}, {1, 1, 0}, {1, 2, 1},
        };
        unsigned o = bits(hw, 11, 9);
        return a32_ls(L, f[o].load, f[o].size, f[o].sign, rt, rn, a32_rd(L, bits(hw, 8, 6)), 1, 1, 0);
    }
    unsigned imm5 = bits(hw, 10, 6), load = bit(hw, 11);
    if (bits(hw, 15, 13) == 3) { // word (B 0) or byte (B 1), immediate
        unsigned byte = bit(hw, 12);
        return a32_ls(L, (int)load, byte ? 1u : 4u, 0, rt, rn, a32_c32(L, byte ? imm5 : imm5 << 2), 1, 1, 0);
    }
    if (bits(hw, 15, 12) == 8) return a32_ls(L, (int)load, 2, 0, rt, rn, a32_c32(L, imm5 << 1), 1, 1, 0);
    // SP-relative
    return a32_ls(L, (int)load, 4, 0, bits(hw, 10, 8), 13, a32_c32(L, bits(hw, 7, 0) << 2), 1, 1, 0);
}

static int it_or_hint(A32Lift *L, uint32_t hw) {
    unsigned firstcond = bits(hw, 7, 4), mask = bits(hw, 3, 0);
    if (!mask) { // NOP, YIELD, WFE, WFI, SEV
        if (firstcond == 1 || firstcond == 2) L->b->spin_hint = 1;
        return A32_NEXT;
    }
    if (in_it(L) || firstcond == 15 || (firstcond == 14 && __builtin_popcount(mask) != 1)) return a32_undefined(L);
    L->next_it = bits(hw, 7, 0);
    L->next_key = aarch32_key(L->addr + 2, 1, L->next_it);
    return A32_NEXT;
}

static int misc16(A32Lift *L, uint32_t hw) {
    unsigned op = bits(hw, 11, 5);
    if ((op >> 3) == 0) { // ADD/SUB SP, SP, #imm7 << 2 (bit 7: SUB)
        IrValue imm = a32_c32(L, bits(hw, 6, 0) << 2);
        return a32_dp(L, bit(hw, 7) ? A32_SUB : A32_ADD, 0, 13, a32_rd(L, 13), imm, IR_NONE);
    }
    if ((hw & 0xf500u) == 0xb100u) { // CBZ, CBNZ
        if (in_it(L)) return a32_undefined(L);
        uint32_t target = L->addr + 4 + (bit(hw, 9) << 6 | bits(hw, 7, 3) << 1);
        IrValue zero = ir_cmp(L->b, IR_EQ, a32_rd(L, bits(hw, 2, 0)), a32_c32(L, 0));
        L->cond = bit(hw, 11) ? ir_bin(L->b, IR_XOR, zero, a32_c32(L, 1)) : zero;
        return branch_to(L, target, 1);
    }
    if ((op >> 3) == 2) { // SXTH, SXTB, UXTH, UXTB
        static const unsigned kind[4] = {A32_SXTH, A32_SXTB, A32_UXTH, A32_UXTB};
        return a32_extend(L, kind[bits(hw, 7, 6)], bits(hw, 2, 0), 15, bits(hw, 5, 3), 0);
    }
    if ((op >> 4) == 2) // PUSH: STMDB SP!
        return a32_ldm_stm(L, 0, 13, bits(hw, 7, 0) | bit(hw, 8) << 14, 0, 1, 1);
    if ((op >> 4) == 6) { // POP: LDMIA SP!
        if (bit(hw, 8) && in_it(L) && !last_in_it(L)) return a32_undefined(L);
        return a32_ldm_stm(L, 1, 13, bits(hw, 7, 0) | bit(hw, 8) << 15, 1, 0, 1);
    }
    if ((op >> 3) == 10) {
        static const int kind[4] = {A32_REV, A32_REV16, -1, A32_REVSH};
        int k = kind[bits(hw, 7, 6)];
        if (k < 0) return a32_undefined(L); // HLT
        return a32_bitop(L, (unsigned)k, bits(hw, 2, 0), bits(hw, 5, 3));
    }
    if ((op >> 3) == 14) return a32_bkpt(L, bits(hw, 7, 0));
    if ((op >> 3) == 15) return it_or_hint(L, hw);
    return a32_undefined(L); // SETEND, CPS
}

int a32_lift_thumb16(A32Lift *L, uint32_t hw) {
    unsigned op = bits(hw, 15, 10);
    if ((op >> 4) == 0) return shift_add_sub_mov_cmp(L, hw);
    if (op == 0x10) return data_processing16(L, hw);
    if (op == 0x11) return special_data_branch(L, hw);
    if ((op >> 1) == 0x09) // LDR (literal)
        return a32_ls(L, 1, 4, 0, bits(hw, 10, 8), 15, a32_c32(L, bits(hw, 7, 0) << 2), 1, 1, 0);
    if ((op >> 2) == 0x5 || (op >> 3) == 0x3 || (op >> 3) == 0x4) return load_store16(L, hw);
    if ((op >> 1) == 0x14) // ADR
        return a32_dp(L, A32_ADD, 0, bits(hw, 10, 8), a32_pc_align(L), a32_c32(L, bits(hw, 7, 0) << 2), IR_NONE);
    if ((op >> 1) == 0x15) // ADD Rd, SP, #imm8 << 2
        return a32_dp(L, A32_ADD, 0, bits(hw, 10, 8), a32_rd(L, 13), a32_c32(L, bits(hw, 7, 0) << 2), IR_NONE);
    if ((op >> 2) == 0xb) return misc16(L, hw);
    if ((op >> 1) == 0x18) // STM Rn!
        return a32_ldm_stm(L, 0, bits(hw, 10, 8), bits(hw, 7, 0), 1, 0, 1);
    if ((op >> 1) == 0x19) { // LDM Rn(!): write-back unless Rn is in the list
        unsigned rn = bits(hw, 10, 8);
        return a32_ldm_stm(L, 1, rn, bits(hw, 7, 0), 1, 0, !bit(hw, rn));
    }
    if ((op >> 2) == 0xd) { // B<c>, UDF, SVC
        unsigned cond = bits(hw, 11, 8);
        if (cond == 14) return a32_undefined(L); // UDF
        if (cond == 15) return a32_svc(L);
        if (in_it(L)) return a32_undefined(L);
        a32_set_cond(L, cond);
        return branch_to(L, L->addr + 4 + (uint32_t)((int32_t)(bits(hw, 7, 0) << 24) >> 23), 1);
    }
    if ((op >> 1) == 0x1c) { // B
        if (in_it(L) && !last_in_it(L)) return a32_undefined(L);
        return branch_to(L, L->addr + 4 + (uint32_t)((int32_t)(bits(hw, 10, 0) << 21) >> 20), 1);
    }
    return a32_undefined(L);
}

// ---- 32-bit --------------------------------------------------------------------------------------

// ThumbExpandImm_C (i:imm3:imm8): the value, and its carry (IR_NONE: C).
static uint32_t thumb_expand_imm(uint32_t imm12, int *rotated) {
    uint32_t imm8 = imm12 & 0xffu;
    *rotated = 0;
    switch (imm12 >> 8) {
    case 0: return imm8;
    case 1: return imm8 << 16 | imm8;
    case 2: return imm8 << 24 | imm8 << 8;
    case 3: return imm8 << 24 | imm8 << 16 | imm8 << 8 | imm8;
    default: {
        unsigned rot = imm12 >> 7;
        uint32_t v = 0x80u | (imm12 & 0x7fu);
        *rotated = 1;
        return (v >> rot) | (v << (32 - rot));
    }
    }
}

// The data processing operations of the modified-immediate and shifted-register encodings, with
// their aliases (TST, TEQ, CMN, CMP for Rd 15 and S; MOV, MVN for Rn 15).
static int dp32(A32Lift *L, unsigned op, int s, unsigned rd, unsigned rn, IrValue b, IrValue carry) {
    static const signed char ops[16] = {A32_AND, A32_BIC, A32_ORR, A32_ORN, A32_EOR, -1, -1, -1,
                                        A32_ADD, -1, A32_ADC, A32_SBC, -1, A32_SUB, A32_RSB, -1};
    if (ops[op] < 0) return a32_undefined(L);
    unsigned o = (unsigned)ops[op];
    if (rd == 15 && s) {
        if (o == A32_AND) o = A32_TST;
        else if (o == A32_EOR) o = A32_TEQ;
        else if (o == A32_ADD) o = A32_CMN;
        else if (o == A32_SUB) o = A32_CMP;
        else return a32_undefined(L);
    } else if (rd == 15) {
        return a32_undefined(L);
    }
    if (rn == 15 && o == A32_ORR) return a32_dp(L, A32_MOV, s, rd, IR_NONE, b, carry);
    if (rn == 15 && o == A32_ORN) return a32_dp(L, A32_MVN, s, rd, IR_NONE, b, carry);
    if (rn == 15) return a32_undefined(L);
    return a32_dp(L, o, s, rd, a32_rd(L, rn), b, carry);
}

static int load_store_multiple(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op = bits(hw1, 8, 7), w = bit(hw1, 5), load = bit(hw1, 4), rn = bits(hw1, 3, 0);
    if (op == 0 || op == 3 || rn == 15) return a32_undefined(L); // SRS, RFE
    if (load && (hw2 & 0xc000u) == 0xc000u) return a32_undefined(L); // PC and LR
    if ((load && (hw2 & 0x8000u)) && in_it(L) && !last_in_it(L)) return a32_undefined(L);
    if (!load && (hw2 & 0xa000u)) return a32_undefined(L); // SP or PC stored
    return a32_ldm_stm(L, (int)load, rn, hw2, op == 1, op == 2, (int)w);
}

static int dual_exclusive_table(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op1 = bits(hw1, 8, 7), op2 = bits(hw1, 5, 4), op3 = bits(hw2, 7, 4);
    unsigned rn = bits(hw1, 3, 0), rt = bits(hw2, 15, 12), rt2 = bits(hw2, 11, 8), rd = bits(hw2, 3, 0);
    if (op1 == 0 && op2 == 0) return a32_strex(L, 4, rt2, rt, 0, rn, bits(hw2, 7, 0) << 2);
    if (op1 == 0 && op2 == 1) return a32_ldrex(L, 4, rt, 0, rn, bits(hw2, 7, 0) << 2);
    if (op1 >= 2 || op2 >= 2) { // LDRD, STRD (immediate; LDRD literal)
        unsigned p = bit(hw1, 8), u = bit(hw1, 7), w = bit(hw1, 5), load = bit(hw1, 4);
        if (!load && rn == 15) return a32_undefined(L);
        return a32_ls_dual(L, (int)load, rt, rt2, rn, a32_c32(L, bits(hw2, 7, 0) << 2), (int)u, (int)p, (int)w);
    }
    if (op1 == 1 && op2 == 1 && op3 < 2) { // TBB, TBH
        if (in_it(L) && !last_in_it(L)) return a32_undefined(L);
        a32_skip_unless(L);
        IrBlock *b = L->b;
        IrValue m = a32_rd(L, rd);
        if (op3) m = ir_bin(b, IR_SHL, m, a32_c32(L, 1));
        IrValue address = ir_conv(b, IR_ZEXT, IR_I64, ir_bin(b, IR_ADD, a32_rd(L, rn), m));
        IrValue v = ir_conv(b, IR_ZEXT, IR_I32, ir_load(b, op3 ? IR_I16 : IR_I8, address, 0));
        IrValue target = ir_bin(b, IR_ADD, a32_pc_value(L), ir_bin(b, IR_SHL, v, a32_c32(L, 1)));
        return a32_bx(L, ir_bin(b, IR_OR, target, a32_c32(L, 1)), IR_HINT_NONE);
    }
    // op1 01: the exclusives of other sizes and the acquire/release forms; op3: size in bits 1:0
    // (0 byte, 1 halfword, 2 word, 3 doubleword), bits 3:2 01 exclusive, 10 acquire/release, 11 both.
    unsigned kind = op3 >> 2, size = op3 & 3u, bytes = 1u << size;
    int load = op2 == 1;
    if (kind == 0 || (kind == 2 && size == 3) || (kind == 1 && size == 2)) return a32_undefined(L);
    if (kind == 2) // LDA{B,H}, STL{B,H}
        return a32_ls(L, load, bytes, 0, rt, rn, a32_c32(L, 0), 1, 1, 0);
    if (load) return a32_ldrex(L, bytes, rt, rt2, rn, 0);
    return a32_strex(L, bytes, rd, rt, rt2, rn, 0);
}

static int shifted_register(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op = bits(hw1, 8, 5), s = bit(hw1, 4), rn = bits(hw1, 3, 0), rd = bits(hw2, 11, 8), rm = bits(hw2, 3, 0);
    unsigned imm5 = bits(hw2, 14, 12) << 2 | bits(hw2, 7, 6), type = bits(hw2, 5, 4);
    if (op == 6) { // PKHBT, PKHTB
        if (s || bit(hw2, 4)) return a32_undefined(L);
        return a32_pkh(L, (int)bit(hw2, 5), rd, rn, rm, imm5);
    }
    if (rm == 15) return a32_undefined(L);
    IrValue carry;
    IrValue b = a32_shift_imm(L, type, imm5, a32_rd(L, rm), &carry);
    return dp32(L, op, (int)s, rd, rn, b, carry);
}

static int coprocessor(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned coproc = bits(hw2, 11, 8);
    if ((hw1 & 0xef00u) == 0xef00u) // Advanced SIMD data processing, as A32's (1111 001U)
        return a32_lift_neon(L, 0xf2000000u | bit(hw1, 12) << 24 | (hw1 & 0xffu) << 16 | hw2);
    if ((coproc & 0xeu) == 0xau) return a32_lift_vfp(L, hw1 << 16 | hw2); // VFP: A32's word, 111x for cond
    if ((hw1 & 0xff00u) == 0xee00u && bit(hw2, 4) && coproc == 15)
        return a32_cp15(L, (int)bit(hw1, 4), bits(hw2, 15, 12), bits(hw1, 7, 5), bits(hw1, 3, 0), bits(hw2, 3, 0),
                        bits(hw2, 7, 5));
    if ((hw1 & 0xfff0u) == 0xec50u && coproc == 15)
        return a32_mrrc(L, bits(hw2, 7, 4), bits(hw2, 3, 0), bits(hw2, 15, 12), bits(hw1, 3, 0));
    return a32_undefined(L);
}

static int modified_immediate(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    uint32_t imm12 = bit(hw1, 10) << 11 | bits(hw2, 14, 12) << 8 | bits(hw2, 7, 0);
    int rotated;
    uint32_t imm = thumb_expand_imm(imm12, &rotated);
    IrValue carry = rotated ? a32_c32(L, imm >> 31) : IR_NONE;
    return dp32(L, bits(hw1, 8, 5), (int)bit(hw1, 4), bits(hw2, 11, 8), bits(hw1, 3, 0), a32_c32(L, imm), carry);
}

static int plain_immediate(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op = bits(hw1, 8, 4), rn = bits(hw1, 3, 0), rd = bits(hw2, 11, 8);
    uint32_t imm12 = bit(hw1, 10) << 11 | bits(hw2, 14, 12) << 8 | bits(hw2, 7, 0);
    unsigned imm5 = bits(hw2, 14, 12) << 2 | bits(hw2, 7, 6);
    if (rd == 15 || (rd == 13 && op != 0 && op != 10)) return a32_undefined(L);
    switch (op) {
    case 0: // ADDW, ADR
        return a32_dp(L, A32_ADD, 0, rd, rn == 15 ? a32_pc_align(L) : a32_rd(L, rn), a32_c32(L, imm12), IR_NONE);
    case 10: // SUBW, ADR
        return a32_dp(L, A32_SUB, 0, rd, rn == 15 ? a32_pc_align(L) : a32_rd(L, rn), a32_c32(L, imm12), IR_NONE);
    case 4: case 12: // MOVW, MOVT
        return a32_movw(L, op == 12, rd, rn << 12 | imm12);
    case 16: case 18: // SSAT, SSAT16
        if (op == 18 && !imm5) return a32_sat16(L, 0, rd, rn, bits(hw2, 3, 0));
        return a32_sat(L, 0, rd, rn, bits(hw2, 4, 0), bit(hw1, 5), imm5);
    case 24: case 26: // USAT, USAT16
        if (op == 26 && !imm5) return a32_sat16(L, 1, rd, rn, bits(hw2, 3, 0));
        return a32_sat(L, 1, rd, rn, bits(hw2, 4, 0), bit(hw1, 5), imm5);
    case 20: return a32_bitfield_extract(L, 1, rd, rn, imm5, bits(hw2, 4, 0));
    case 28: return a32_bitfield_extract(L, 0, rd, rn, imm5, bits(hw2, 4, 0));
    case 22: return a32_bfi(L, rd, rn, imm5, bits(hw2, 4, 0));
    default: return a32_undefined(L);
    }
}

static int branch_misc(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op1 = bits(hw2, 14, 12), op = bits(hw1, 10, 4);
    uint32_t s = bit(hw1, 10), j1 = bit(hw2, 13), j2 = bit(hw2, 11);
    if ((op1 & 5) == 0) {
        if ((op & 0x38u) != 0x38u) { // B<c> T3
            if (in_it(L)) return a32_undefined(L);
            uint32_t imm = s << 20 | j2 << 19 | j1 << 18 | bits(hw1, 5, 0) << 12 | bits(hw2, 10, 0) << 1;
            a32_set_cond(L, bits(hw1, 9, 6));
            return branch_to(L, L->addr + 4 + (uint32_t)((int32_t)(imm << 11) >> 11), 1);
        }
        if (op1 == 2 && op == 0x7f) return a32_undefined(L); // UDF T2
        if (op1 != 0) return a32_undefined(L);
        switch (op) {
        case 0x38: case 0x39: { // MSR APSR_<fields>, Rn
            unsigned mask = bits(hw2, 11, 10);
            if (bit(hw1, 4) || !mask || bits(hw2, 9, 8) || bits(hw2, 7, 0)) return a32_undefined(L);
            return a32_msr(L, (int)(mask >> 1), (int)(mask & 1u), a32_rd(L, bits(hw1, 3, 0)));
        }
        case 0x3a: // hints (CPS when bits 10:8 are not 0)
            if (bits(hw2, 10, 8)) return a32_undefined(L);
            if (bits(hw2, 7, 0) == 1 || bits(hw2, 7, 0) == 2) L->b->spin_hint = 1;
            return A32_NEXT;
        case 0x3b: // CLREX, DSB, DMB, ISB
            switch (bits(hw2, 7, 4)) {
            case 2: return a32_clrex(L);
            case 4: case 6: return a32_barrier(L, 1);
            case 5: return A32_NEXT;
            default: return a32_undefined(L);
            }
        case 0x3c: // BXJ: BX
            if (in_it(L) && !last_in_it(L)) return a32_undefined(L);
            return a32_bx(L, a32_rd(L, bits(hw1, 3, 0)), IR_HINT_NONE);
        case 0x3e: case 0x3f: // MRS Rd, APSR
            if (bit(hw1, 4) || bit(hw2, 5)) return a32_undefined(L);
            return a32_mrs(L, bits(hw2, 11, 8));
        default: return a32_undefined(L); // SUBS PC, LR (ERET), SMC, HVC
        }
    }
    uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
    uint32_t imm = s << 24 | i1 << 23 | i2 << 22 | bits(hw1, 9, 0) << 12 | bits(hw2, 10, 0) << 1;
    int32_t off = (int32_t)(imm << 7) >> 7;
    if ((op1 & 5) == 1) { // B T4
        if (in_it(L) && !last_in_it(L)) return a32_undefined(L);
        return branch_to(L, L->addr + 4 + (uint32_t)off, 1);
    }
    if ((op1 & 5) == 5) return call_to(L, L->addr + 4 + (uint32_t)off, 1); // BL
    if (hw2 & 1u) return a32_undefined(L);
    return call_to(L, ((L->addr + 4) & ~3u) + (uint32_t)off, 0); // BLX (immediate): to A32
}

// Loads and stores of one item: size 1, 2, 4.
static int load_store_single(A32Lift *L, uint32_t hw1, uint32_t hw2, int load, unsigned size, int sign) {
    unsigned rn = bits(hw1, 3, 0), rt = bits(hw2, 15, 12);
    if (rt == 15 && load && size < 4) { // PLD, PLDW, PLI and the unallocated hints
        int written_back = rn != 15 && !bit(hw1, 7) && bit(hw2, 11) && bits(hw2, 10, 8) != 4;
        return written_back ? a32_undefined(L) : A32_NEXT; // UNPREDICTABLE: no hint has the form
    }
    if (rn == 15) {
        if (!load) return a32_undefined(L);
        return a32_ls(L, 1, size, sign, rt, 15, a32_c32(L, bits(hw2, 11, 0)), (int)bit(hw1, 7), 1, 0);
    }
    if (rt == 15 && in_it(L) && !last_in_it(L)) return a32_undefined(L);
    if (bit(hw1, 7)) // imm12
        return a32_ls(L, load, size, sign, rt, rn, a32_c32(L, bits(hw2, 11, 0)), 1, 1, 0);
    if (bit(hw2, 11)) { // imm8, P U W (1110: the unprivileged form, the same here)
        unsigned p = bit(hw2, 10), u = bit(hw2, 9), w = bit(hw2, 8);
        if (!p && !w) return a32_undefined(L);
        return a32_ls(L, load, size, sign, rt, rn, a32_c32(L, bits(hw2, 7, 0)), (int)u, (int)p, (int)w);
    }
    if (bits(hw2, 11, 6)) return a32_undefined(L);
    IrValue m = a32_rd(L, bits(hw2, 3, 0));
    unsigned shift = bits(hw2, 5, 4);
    if (shift) m = ir_bin(L->b, IR_SHL, m, a32_c32(L, shift));
    return a32_ls(L, load, size, sign, rt, rn, m, 1, 1, 0);
}

static int data_processing_register(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op1 = bits(hw1, 7, 4), op2 = bits(hw2, 7, 4);
    unsigned rn = bits(hw1, 3, 0), rd = bits(hw2, 11, 8), rm = bits(hw2, 3, 0);
    if (bits(hw2, 15, 12) != 15) return a32_undefined(L);
    if ((op1 >> 3) == 0 && op2 == 0) { // LSL, LSR, ASR, ROR (register)
        IrValue carry;
        IrValue r = a32_shift_reg(L, bits(hw1, 6, 5), a32_rd(L, rm), a32_rd(L, rn), &carry);
        return a32_dp(L, A32_MOV, (int)bit(hw1, 4), rd, IR_NONE, r, carry);
    }
    if ((op1 >> 3) == 0 && (op2 >> 3) == 1) { // the extends, with add unless Rn is 15
        static const signed char kind[8] = {A32_SXTH, A32_UXTH, A32_SXTB16, A32_UXTB16, A32_SXTB, A32_UXTB, -1, -1};
        if (kind[op1] < 0) return a32_undefined(L);
        return a32_extend(L, (unsigned)kind[op1], rd, rn, rm, bits(hw2, 5, 4) * 8);
    }
    if ((op1 >> 3) == 1 && (op2 >> 3) == 0) { // parallel add/subtract
        static const signed char kind[8] = {4, 0, 1, -1, 7, 3, 2, -1};
        static const signed char family[8] = {0, 1, 2, -1, 3, 4, 5, -1};
        int k = kind[op1 & 7], f = family[op2 & 7];
        if (k < 0 || f < 0) return a32_undefined(L);
        return a32_dsp(L, A32_DSP_PARALLEL + (unsigned)f * 8 + (unsigned)k, rd, a32_rd(L, rn), a32_rd(L, rm), 0);
    }
    if ((op1 >> 1) == 6 && (op2 >> 2) == 2) return a32_crc32(L, op2 & 3u, op1 & 1u, rd, rn, rm); // CRC32{C}
    if ((op1 >> 2) == 2 && (op2 >> 2) == 2) { // miscellaneous
        unsigned a = bits(hw1, 5, 4), b = bits(hw2, 5, 4);
        switch (a) {
        case 0: { // QADD Rd, Rm, Rn; QDADD; QSUB; QDSUB
            static const unsigned ops[4] = {A32_DSP_QADD, A32_DSP_QDADD, A32_DSP_QSUB, A32_DSP_QDSUB};
            return a32_dsp(L, ops[b], rd, a32_rd(L, rm), a32_rd(L, rn), 0);
        }
        case 1: {
            static const unsigned kind[4] = {A32_REV, A32_REV16, A32_RBIT, A32_REVSH};
            return a32_bitop(L, kind[b], rd, rm);
        }
        case 2:
            if (b) return a32_undefined(L);
            return a32_dsp(L, A32_DSP_SEL, rd, a32_rd(L, rn), a32_rd(L, rm), 0);
        default:
            if (b) return a32_undefined(L);
            return a32_bitop(L, A32_CLZ, rd, rm);
        }
    }
    return a32_undefined(L);
}

static int multiply32(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op1 = bits(hw1, 6, 4), op2 = bits(hw2, 5, 4);
    unsigned rn = bits(hw1, 3, 0), ra = bits(hw2, 15, 12), rd = bits(hw2, 11, 8), rm = bits(hw2, 3, 0);
    if (bits(hw2, 7, 6)) return a32_undefined(L);
    switch (op1) {
    case 0:
        if (op2 == 0) return a32_mul(L, ra == 15 ? A32_MUL : A32_MLA, 0, rd, rn, rm, ra);
        if (op2 == 1) return a32_mul(L, A32_MLS, 0, rd, rn, rm, ra);
        return a32_undefined(L);
    case 1: return a32_smla_xy(L, ra != 15, rd, rn, rm, ra, op2 >> 1, op2 & 1u);
    case 2: case 4:
        if (op2 >> 1) return a32_undefined(L);
        return a32_smlad(L, op1 == 4, (int)(op2 & 1u), ra != 15, rd, rn, rm, ra);
    case 3:
        if (op2 >> 1) return a32_undefined(L);
        return a32_smlaw(L, ra != 15, rd, rn, rm, ra, op2 & 1u);
    case 5: case 6:
        if (op2 >> 1) return a32_undefined(L);
        if (op1 == 6 && ra == 15) return a32_undefined(L);
        if (op1 == 6 && ra == 15) return a32_undefined(L);
        return a32_smmul(L, op1 == 6 ? 2u : ra == 15 ? 0u : 1u, (int)(op2 & 1u), rd, rn, rm, ra);
    default:
        if (op2) return a32_undefined(L);
        return a32_usada8(L, rd, rn, rm, ra);
    }
}

static int long_multiply(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op1 = bits(hw1, 6, 4), op2 = bits(hw2, 7, 4);
    unsigned rn = bits(hw1, 3, 0), lo = bits(hw2, 15, 12), hi = bits(hw2, 11, 8), rm = bits(hw2, 3, 0);
    switch (op1) {
    case 0: return op2 == 0 ? a32_mul_long(L, A32_SMULL, 0, lo, hi, rn, rm) : a32_undefined(L);
    case 1: return op2 == 15 && lo == 15 ? a32_div(L, 1, hi, rn, rm) : a32_undefined(L);
    case 2: return op2 == 0 ? a32_mul_long(L, A32_UMULL, 0, lo, hi, rn, rm) : a32_undefined(L);
    case 3: return op2 == 15 && lo == 15 ? a32_div(L, 0, hi, rn, rm) : a32_undefined(L);
    case 4:
        if (op2 == 0) return a32_mul_long(L, A32_SMLAL, 0, lo, hi, rn, rm);
        if ((op2 >> 2) == 2) return a32_smlal_xy(L, lo, hi, rn, rm, bit(op2, 1), bit(op2, 0));
        if ((op2 >> 1) == 6) return a32_smlald(L, 0, (int)(op2 & 1u), lo, hi, rn, rm);
        return a32_undefined(L);
    case 5: return (op2 >> 1) == 6 ? a32_smlald(L, 1, (int)(op2 & 1u), lo, hi, rn, rm) : a32_undefined(L);
    case 6:
        if (op2 == 0) return a32_mul_long(L, A32_UMLAL, 0, lo, hi, rn, rm);
        if (op2 == 6) return a32_mul_long(L, A32_UMAAL, 0, lo, hi, rn, rm);
        return a32_undefined(L);
    default: return a32_undefined(L);
    }
}

int a32_lift_thumb32(A32Lift *L, uint32_t hw1, uint32_t hw2) {
    unsigned op1 = bits(hw1, 12, 11), op2 = bits(hw1, 10, 4);
    if (op1 == 1) {
        if ((op2 & 0x64u) == 0x00u) return load_store_multiple(L, hw1, hw2);
        if ((op2 & 0x64u) == 0x04u) return dual_exclusive_table(L, hw1, hw2);
        if ((op2 & 0x60u) == 0x20u) return shifted_register(L, hw1, hw2);
        return coprocessor(L, hw1, hw2);
    }
    if (op1 == 2) {
        if (bit(hw2, 15)) return branch_misc(L, hw1, hw2);
        if (!(op2 & 0x20u)) return modified_immediate(L, hw1, hw2);
        return plain_immediate(L, hw1, hw2);
    }
    // op1 3
    if ((op2 & 0x71u) == 0x00u) {
        if (bits(hw1, 6, 5) == 3) return a32_undefined(L);
        return load_store_single(L, hw1, hw2, 0, 1u << bits(hw1, 6, 5), 0);
    }
    if ((op2 & 0x67u) == 0x01u) return load_store_single(L, hw1, hw2, 1, 1, (int)bit(hw1, 8));
    if ((op2 & 0x67u) == 0x03u) return load_store_single(L, hw1, hw2, 1, 2, (int)bit(hw1, 8));
    if ((op2 & 0x67u) == 0x05u) {
        if (bit(hw1, 8)) return a32_undefined(L);
        return load_store_single(L, hw1, hw2, 1, 4, 0);
    }
    if ((op2 & 0x71u) == 0x10u) // Advanced SIMD element or structure load/store, as A32's (1111 0100)
        return a32_lift_neon_ls(L, 0xf4000000u | (hw1 & 0xffu) << 16 | hw2);
    if ((op2 & 0x70u) == 0x20u) return data_processing_register(L, hw1, hw2);
    if ((op2 & 0x78u) == 0x30u) return multiply32(L, hw1, hw2);
    if ((op2 & 0x78u) == 0x38u) return long_multiply(L, hw1, hw2);
    if (op2 & 0x40u) return coprocessor(L, hw1, hw2);
    return a32_undefined(L);
}

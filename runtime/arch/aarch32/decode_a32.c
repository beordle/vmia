// The A32 decoder (lift_internal.h): ARM DDI 0406C, chapter A5 ("ARM Instruction Set Encoding"),
// as ARMv8's AArch32 has it at EL0. Each encoding goes to the semantics lift.c shares with T32.

#include "lift_internal.h"

#define F(hi, lo) ((insn >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1u))
#define BIT(n) ((insn >> (n)) & 1u)

static uint32_t ror32(uint32_t v, unsigned r) { return r ? (v >> r) | (v << (32 - r)) : v; }

// Data processing: register (shift by immediate), register-shifted register, immediate.
static int dp(A32Lift *L, uint32_t insn) {
    unsigned op = F(24, 21), s = BIT(20), rn = F(19, 16), rd = F(15, 12);
    if (op >= A32_TST && op <= A32_CMN && !s) return a32_undefined(L); // the misc space, decoded before
    IrValue b, carry;
    if (BIT(25)) {
        unsigned rot = 2 * F(11, 8);
        uint32_t imm = ror32(F(7, 0), rot);
        b = a32_c32(L, imm);
        carry = a32_imm_carry(L, imm, rot);
    } else if (!BIT(4)) {
        b = a32_shift_imm(L, F(6, 5), F(11, 7), a32_rd(L, F(3, 0)), &carry);
    } else {
        if (rd == 15 || rn == 15 || F(3, 0) == 15 || F(11, 8) == 15) return a32_undefined(L); // UNPREDICTABLE
        b = a32_shift_reg(L, F(6, 5), a32_rd(L, F(11, 8)), a32_rd(L, F(3, 0)), &carry);
    }
    // ADR is ADD/SUB of PC, which reads Align(PC, 4): A32's PC (+8) is aligned already.
    IrValue a = (op == A32_MOV || op == A32_MVN) ? IR_NONE : a32_rd(L, rn);
    return a32_dp(L, op, (int)s, rd, a, b, carry);
}

// Multiply and multiply accumulate (bits 27:24 0000, 7:4 1001).
static int multiply(A32Lift *L, uint32_t insn) {
    unsigned op = F(23, 20), rd = F(19, 16), ra = F(15, 12), rm = F(11, 8), rn = F(3, 0);
    int s = (int)BIT(20);
    switch (op >> 1) {
    case 0: return a32_mul(L, A32_MUL, s, rd, rn, rm, 0);
    case 1: return a32_mul(L, A32_MLA, s, rd, rn, rm, ra);
    case 2: return op == 4 ? a32_mul_long(L, A32_UMAAL, 0, ra, rd, rn, rm) : a32_undefined(L);
    case 3: return op == 6 ? a32_mul(L, A32_MLS, 0, rd, rn, rm, ra) : a32_undefined(L);
    case 4: return a32_mul_long(L, A32_UMULL, s, ra, rd, rn, rm);
    case 5: return a32_mul_long(L, A32_UMLAL, s, ra, rd, rn, rm);
    case 6: return a32_mul_long(L, A32_SMULL, s, ra, rd, rn, rm);
    default: return a32_mul_long(L, A32_SMLAL, s, ra, rd, rn, rm);
    }
}

// Synchronization primitives (bits 27:24 0001, 7:4 1001): the exclusives and, in ARMv8, the
// load-acquire/store-release forms (bits 9:8: 11 exclusive, 10 acquire exclusive, 00 plain).
static int sync_primitive(A32Lift *L, uint32_t insn) {
    unsigned op = F(23, 20), rn = F(19, 16), rd = F(15, 12), rt = F(3, 0), kind = F(9, 8);
    if (!BIT(23)) return a32_undefined(L); // SWP, SWPB: not in ARMv8
    unsigned size = (op >> 1) & 3u; // 0 word, 1 doubleword, 2 byte, 3 halfword
    unsigned bytes = size == 0 ? 4u : size == 1 ? 8u : size == 2 ? 1u : 2u;
    int load = (int)BIT(20);
    if (kind == 1) return a32_undefined(L);
    if (kind == 0) { // LDA/STL{B,H}: the plain access (ordering is the host's: a strong one)
        if (size == 1) return a32_undefined(L);
        return a32_ls(L, load, bytes, 0, load ? rd : rt, rn, a32_c32(L, 0), 1, 1, 0);
    }
    if (load) {
        if (size == 1 && (rd & 1u || rd == 14)) return a32_undefined(L);
        return a32_ldrex(L, bytes, rd, rd + 1u, rn, 0);
    }
    if (size == 1 && (rt & 1u || rt == 14)) return a32_undefined(L);
    if (rd == rn || rd == rt || (size == 1 && rd == rt + 1u)) return a32_undefined(L); // UNPREDICTABLE
    return a32_strex(L, bytes, rd, rt, rt + 1u, rn, 0);
}

// Extra load/store: LDRH, STRH, LDRSB, LDRSH, LDRD, STRD (and the unprivileged forms, the same at EL0).
static int extra_load_store(A32Lift *L, uint32_t insn) {
    unsigned op2 = F(6, 5), p = BIT(24), u = BIT(23), imm = BIT(22), w = BIT(21), l = BIT(20);
    unsigned rn = F(19, 16), rt = F(15, 12);
    IrValue offset = imm ? a32_c32(L, F(11, 8) << 4 | F(3, 0)) : a32_rd(L, F(3, 0));
    int wback = !p || w;
    int index = (int)p;
    if (op2 == 1) return a32_ls(L, (int)l, 2, 0, rt, rn, offset, (int)u, index, wback);
    if (l) return a32_ls(L, 1, op2 == 2 ? 1u : 2u, 1, rt, rn, offset, (int)u, index, wback);
    // LDRD (op2 10), STRD (op2 11): Rt even, not 14.
    if ((rt & 1u) || rt == 14 || (!p && w)) return a32_undefined(L);
    return a32_ls_dual(L, op2 == 2, rt, rt + 1u, rn, offset, (int)u, index, wback);
}

// Miscellaneous instructions (op1 10xx0, bit 7 0).
static int misc(A32Lift *L, uint32_t insn) {
    unsigned op2 = F(6, 4), op = F(22, 21), rd = F(15, 12), rm = F(3, 0);
    switch (op2) {
    case 0:
        if (op == 0 || op == 2) { // MRS Rd, APSR (op 2: SPSR, UNPREDICTABLE in User mode)
            if (op == 2 || BIT(9)) return a32_undefined(L);
            return a32_mrs(L, rd);
        }
        if (op == 1) { // MSR APSR_<fields>, Rn
            if (BIT(9) || !F(19, 18)) return a32_undefined(L);
            return a32_msr(L, (int)BIT(19), (int)BIT(18), a32_rd(L, rm));
        }
        return a32_undefined(L);
    case 1:
        if (op == 1) return a32_bx(L, a32_rd(L, rm), rm == 14 ? IR_HINT_RETURN : IR_HINT_NONE); // BX
        if (op == 3) return a32_bitop(L, A32_CLZ, rd, rm);
        return a32_undefined(L);
    case 2:
        if (op == 1) return a32_bx(L, a32_rd(L, rm), IR_HINT_NONE); // BXJ: BX, without Jazelle
        return a32_undefined(L);
    case 3:
        if (op == 1) { // BLX register
            if (rm == 15) return a32_undefined(L);
            IrValue target = a32_rd(L, rm);
            a32_skip_unless(L);
            a32_wr_reg(L, 14, a32_code_address(L, L->addr + 4));
            a32_bx(L, target, IR_HINT_CALL);
            L->b->term.pc_false = L->next_key;
            return A32_ENDED;
        }
        return a32_undefined(L);
    case 4: // CRC32{C}<B,H,W> Rd, Rn, Rm
        if (F(11, 10) || BIT(8)) return a32_undefined(L);
        return a32_crc32(L, op, BIT(9), rd, F(19, 16), rm);
    case 5: { // QADD, QSUB, QDADD, QDSUB: Rd, Rm, Rn
        static const unsigned ops[] = {A32_DSP_QADD, A32_DSP_QSUB, A32_DSP_QDADD, A32_DSP_QDSUB};
        return a32_dsp(L, ops[op], rd, a32_rd(L, rm), a32_rd(L, F(19, 16)), 0);
    }
    case 7:
        if (op == 1 && F(31, 28) == 14) return a32_bkpt(L, F(19, 8) << 4 | F(3, 0)); // BKPT
        return a32_undefined(L); // HVC, SMC
    default: return a32_undefined(L); // ERET and the rest
    }
}

// Halfword multiply and multiply accumulate (op1 10xx0, bit 7 1, bit 4 0).
static int halfword_multiply(A32Lift *L, uint32_t insn) {
    unsigned op = F(22, 21), rd = F(19, 16), ra = F(15, 12), rm = F(11, 8), rn = F(3, 0), x = BIT(5), y = BIT(6);
    switch (op) {
    case 0: return a32_smla_xy(L, 1, rd, rn, rm, ra, x, y);
    case 1: return a32_smlaw(L, !x, rd, rn, rm, ra, y); // SMLAW<y> (bit 5 0), SMULW<y>
    case 2: return a32_smlal_xy(L, ra, rd, rn, rm, x, y);
    default: return a32_smla_xy(L, 0, rd, rn, rm, 0, x, y);
    }
}

static int data_processing_and_misc(A32Lift *L, uint32_t insn) {
    unsigned op1 = F(24, 20);
    if (BIT(25)) {
        if (op1 == 0x10 || op1 == 0x14) return a32_movw(L, op1 == 0x14, F(15, 12), F(19, 16) << 12 | F(11, 0));
        if (op1 == 0x12 || op1 == 0x16) { // MSR immediate, and the hints
            if (op1 == 0x12 && F(19, 16) == 0) { // NOP, YIELD, WFE, WFI, SEV, CSDB...: nothing here
                if (F(7, 0) == 1 || F(7, 0) == 2) L->b->spin_hint = 1; // YIELD, WFE
                return A32_NEXT;
            }
            if (op1 == 0x16 || !F(19, 18)) return a32_undefined(L);
            unsigned rot = 2 * F(11, 8);
            return a32_msr(L, (int)BIT(19), (int)BIT(18), a32_c32(L, ror32(F(7, 0), rot)));
        }
        return dp(L, insn);
    }
    unsigned op2 = F(7, 4);
    if ((op1 & 0x19) == 0x10) { // 10xx0
        if (!BIT(7)) return misc(L, insn);
        if (!BIT(4)) return halfword_multiply(L, insn);
    }
    if (op2 == 9) return BIT(24) ? sync_primitive(L, insn) : multiply(L, insn);
    if ((op2 & 9) == 9) return extra_load_store(L, insn); // 1011, 1101, 1111
    return dp(L, insn);
}

// Load/store word and unsigned byte (op1 010, and 011 with bit 4 0).
static int load_store(A32Lift *L, uint32_t insn) {
    unsigned p = BIT(24), u = BIT(23), byte = BIT(22), w = BIT(21), l = BIT(20), rn = F(19, 16), rt = F(15, 12);
    IrValue offset;
    if (BIT(25)) {
        IrValue carry;
        if (F(3, 0) == 15) return a32_undefined(L);
        offset = a32_shift_imm(L, F(6, 5), F(11, 7), a32_rd(L, F(3, 0)), &carry);
    } else {
        offset = a32_c32(L, F(11, 0));
    }
    if (byte && rt == 15) return a32_undefined(L);
    return a32_ls(L, (int)l, byte ? 1u : 4u, 0, rt, rn, offset, (int)u, (int)p, !p || w);
}

// Media instructions (op1 011, bit 4 1).
static int media(A32Lift *L, uint32_t insn) {
    unsigned op1 = F(24, 20), op2 = F(7, 5), rd = F(15, 12), rn = F(19, 16), rm = F(3, 0), ra = F(15, 12);
    if ((op1 >> 3) == 0) { // parallel add/subtract
        static const signed char family[8] = {-1, 0, 1, 2, -1, 3, 4, 5};
        int fam = family[op1 & 7];
        if (fam < 0 || op2 == 5 || op2 == 6) return a32_undefined(L);
        return a32_dsp(L, A32_DSP_PARALLEL + (unsigned)fam * 8 + op2, rd, a32_rd(L, rn), a32_rd(L, rm), 0);
    }
    if ((op1 >> 3) == 1) { // packing, unpacking, saturation and reversal
        unsigned o = op1 & 7;
        rd = F(15, 12);
        unsigned rot = F(11, 10) * 8;
        if (o == 0 && !(op2 & 1)) return a32_pkh(L, (int)BIT(6), rd, rn, rm, F(11, 7));
        if (o == 0 && op2 == 3) return a32_extend(L, A32_SXTB16, rd, rn, rm, rot);
        if (o == 0 && op2 == 5) return a32_dsp(L, A32_DSP_SEL, rd, a32_rd(L, rn), a32_rd(L, rm), 0);
        if ((o & 6) == 2 && !(op2 & 1)) return a32_sat(L, 0, rd, rm, F(20, 16), BIT(6), F(11, 7));
        if ((o & 6) == 6 && !(op2 & 1)) return a32_sat(L, 1, rd, rm, F(20, 16), BIT(6), F(11, 7));
        if (o == 2 && op2 == 1) return a32_sat16(L, 0, rd, rm, F(19, 16));
        if (o == 6 && op2 == 1) return a32_sat16(L, 1, rd, rm, F(19, 16));
        if (op2 == 3) {
            static const signed char ext[8] = {-1, -1, A32_SXTB, A32_SXTH, A32_UXTB16, -1, A32_UXTB, A32_UXTH};
            if (ext[o] < 0) return a32_undefined(L);
            return a32_extend(L, (unsigned)ext[o], rd, rn, rm, rot);
        }
        if (o == 3 && op2 == 1) return a32_bitop(L, A32_REV, rd, rm);
        if (o == 3 && op2 == 5) return a32_bitop(L, A32_REV16, rd, rm);
        if (o == 7 && op2 == 1) return a32_bitop(L, A32_RBIT, rd, rm);
        if (o == 7 && op2 == 5) return a32_bitop(L, A32_REVSH, rd, rm);
        return a32_undefined(L);
    }
    if ((op1 >> 3) == 2) { // signed multiplies, divides: Rd 19:16, Ra 15:12, Rm 11:8, Rn 3:0
        unsigned o = op1 & 7, mrd = F(19, 16), mra = F(15, 12), mrm = F(11, 8), mrn = F(3, 0);
        int swap = (int)BIT(5);
        if (o == 0 && op2 < 4) return a32_smlad(L, (op2 >> 1) & 1, swap, mra != 15, mrd, mrn, mrm, mra);
        if (o == 1 && op2 == 0) return a32_div(L, 1, mrd, mrn, mrm);
        if (o == 3 && op2 == 0) return a32_div(L, 0, mrd, mrn, mrm);
        if (o == 4 && op2 < 4) return a32_smlald(L, (op2 >> 1) & 1, swap, mra, mrd, mrn, mrm);
        if (o == 5 && op2 < 2) return a32_smmul(L, mra == 15 ? 0u : 1u, swap, mrd, mrn, mrm, mra);
        if (o == 5 && (op2 == 6 || op2 == 7) && mra != 15) return a32_smmul(L, 2, swap, mrd, mrn, mrm, mra);
        return a32_undefined(L);
    }
    // op1 11xxx
    if (op1 == 0x18 && op2 == 0) return a32_usada8(L, F(19, 16), rm, F(11, 8), ra);
    if ((op1 & 0x1e) == 0x1a && (op2 & 3) == 2) return a32_bitfield_extract(L, 1, rd, rm, F(11, 7), F(20, 16));
    if ((op1 & 0x1e) == 0x1e && (op2 & 3) == 2) return a32_bitfield_extract(L, 0, rd, rm, F(11, 7), F(20, 16));
    if ((op1 & 0x1e) == 0x1c && (op2 & 3) == 0) return a32_bfi(L, rd, rm, F(11, 7), F(20, 16));
    return a32_undefined(L); // UDF among them (op1 11111, op2 111)
}

// Coprocessor instructions and SVC (op1 11x).
static int coprocessor(A32Lift *L, uint32_t insn) {
    if (F(27, 24) == 15) return a32_svc(L);
    unsigned coproc = F(11, 8);
    if ((coproc & 0xeu) == 0xau) return a32_lift_vfp(L, insn); // VFP and its Advanced SIMD transfers
    if (F(27, 24) == 14 && BIT(4) && coproc == 15)
        return a32_cp15(L, (int)BIT(20), F(15, 12), F(23, 21), F(19, 16), F(3, 0), F(7, 5));
    if (F(27, 20) == 0xc5 && coproc == 15) return a32_mrrc(L, F(7, 4), F(3, 0), F(15, 12), F(19, 16));
    return a32_undefined(L); // LDC/STC, CDP and the other coprocessors
}

// cond 1111: the unconditional instructions.
static int unconditional(A32Lift *L, uint32_t insn) {
    if (F(27, 25) == 5) { // BLX immediate: to T32, H is the halfword
        int32_t off = (int32_t)(F(23, 0) << 8) >> 6;
        uint32_t target = (L->addr + 8u + (uint32_t)off + (BIT(24) << 1));
        a32_wr_reg(L, 14, a32_code_address(L, L->addr + 4));
        a32_jump(L, aarch32_key(target, 1, 0));
        L->b->term.hint = IR_HINT_CALL;
        L->b->term.pc_false = L->next_key;
        return A32_ENDED;
    }
    if (F(27, 25) == 1) return a32_lift_neon(L, insn);                  // Advanced SIMD data processing
    if (F(27, 24) == 4 && !BIT(20)) return a32_lift_neon_ls(L, insn);   // ... element or structure load/store
    if (F(27, 24) == 14 && (F(11, 8) & 0xeu) == 0xau) return a32_lift_vfp(L, insn); // VSEL, VMAXNM, VRINT{A,N,P,M} ...
    if ((insn & 0x0f700000u) == 0x04100000u) return A32_NEXT;     // unallocated memory hints: NOP
    if ((insn & 0x0ffffff0u) == 0x057ff010u) return a32_clrex(L); // CLREX (option ignored)
    if ((insn & 0x0ffffff0u) == 0x057ff040u) return a32_barrier(L, 1); // DSB
    if ((insn & 0x0ffffff0u) == 0x057ff050u) return A32_NEXT;           // DMB
    if ((insn & 0x0ffffff0u) == 0x057ff060u) return a32_barrier(L, 1); // ISB
    if ((insn & 0x0f30f000u) == 0x0510f000u || (insn & 0x0f30f010u) == 0x0710f000u) return A32_NEXT; // PLD, PLDW (imm, reg)
    if ((insn & 0x0f70f000u) == 0x0450f000u || (insn & 0x0f70f010u) == 0x0650f000u) return A32_NEXT; // PLI (imm, reg)
    return a32_undefined(L); // SETEND, CPS, SRS, RFE and the rest
}

int a32_lift_arm(A32Lift *L, uint32_t insn) {
    unsigned cond = F(31, 28);
    if (cond == 15) return unconditional(L, insn);
    a32_set_cond(L, cond);
    switch (F(27, 25)) {
    case 0: case 1: return data_processing_and_misc(L, insn);
    case 2: return load_store(L, insn);
    case 3:
        if (!BIT(4)) return load_store(L, insn);
        if (F(24, 20) == 0x1f && F(7, 5) == 7) return a32_undefined(L); // UDF
        return media(L, insn);
    case 4: { // LDM/STM; S (bit 22): user registers or exception return, UNPREDICTABLE in User mode
        if (BIT(22) || F(19, 16) == 15) return a32_undefined(L);
        return a32_ldm_stm(L, (int)BIT(20), F(19, 16), F(15, 0), (int)BIT(23), (int)BIT(24), (int)BIT(21));
    }
    case 5: { // B, BL
        int32_t off = (int32_t)(F(23, 0) << 8) >> 6;
        uint32_t target = L->addr + 8u + (uint32_t)off;
        if (BIT(24)) {
            int always = L->cond == IR_NONE;
            a32_wr_reg(L, 14, a32_code_address(L, L->addr + 4));
            a32_jump(L, aarch32_key(target, 0, 0));
            if (always) { // a conditional one ends in a branch, whose pc_false is the same
                L->b->term.hint = IR_HINT_CALL;
                L->b->term.pc_false = L->next_key;
            }
            return A32_ENDED;
        }
        return a32_jump(L, aarch32_key(target, 0, 0));
    }
    default: return coprocessor(L, insn);
    }
}

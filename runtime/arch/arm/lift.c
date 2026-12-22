// The ARM front end (lift.h): the block, and A32's decoder. T32's is lift_thumb.c, VFP and NEON
// are lift_vfp.c; what instructions do is lift_ops.c.

#include "lift.h"
#include "lift_ops.h"

static inline unsigned field(uint32_t insn, unsigned at, unsigned bits) { return insn >> at & ((1u << bits) - 1); }

static int32_t sign(uint32_t v, unsigned bits) {
    uint32_t m = 1u << (bits - 1);
    return (int32_t)((v ^ m) - m);
}

// The modified immediate: 8 bits rotated right by twice 4 bits; its carry is bit 31 when rotated.
static ArmOperand immediate(ArmLift *l, uint32_t insn) {
    unsigned rotate = 2 * field(insn, 8, 4);
    uint32_t v = insn & 0xff;
    if (rotate) v = v >> rotate | v << (32 - rotate);
    return (ArmOperand){.v = arm_const(l, v), .carry = rotate ? arm_const(l, v >> 31) : IR_NONE};
}

// Bits 27:25 000 with bits 7 and 4: multiplies, exclusives, halfwords, doublewords.
static void multiply_or_extra(ArmLift *l, uint32_t insn) {
    unsigned rn = field(insn, 16, 4), rd = field(insn, 12, 4), rs = field(insn, 8, 4), rm = insn & 15;
    unsigned op = field(insn, 20, 5), kind = field(insn, 5, 2);
    if (kind == 0) {
        if (op < 16) {
            static const ArmMul muls[8] = {ARM_MUL, ARM_MLA, ARM_UMAAL, ARM_MLS, ARM_UMULL, ARM_UMLAL, ARM_SMULL, ARM_SMLAL};
            ArmMul m = muls[op >> 1];
            int s = op & 1;
            if (s && (m == ARM_UMAAL || m == ARM_MLS)) arm_undefined(l, insn);
            // In A32 the high (or only) destination is bits 19:16, the accumulator or low one 15:12.
            else if (m <= ARM_MLS) arm_multiply(l, m, s, rn, 0, rm, rs, rd);
            else arm_multiply(l, m, s, rd, rn, rm, rs, 0);
            return;
        }
        if (!(op & 8)) { // SWP, SWPB: gone in ARMv8, and Linux does not emulate them by default
            arm_undefined(l, insn);
            return;
        }
        // 0001 1szL: exclusives (bits 9:8 11), load-acquire and store-release (00), both (10).
        static const uint8_t sizes[4] = {4, 8, 1, 2};
        unsigned bytes = sizes[op >> 1 & 3], how = field(insn, 8, 2);
        if (how == 1 || (bytes == 8 && how == 0)) {
            arm_undefined(l, insn);
            return;
        }
        if (how == 0) {
            ArmAddress a = arm_offset(l, rn, IR_NONE, 1, 1, 0);
            if (op & 1) arm_load(l, rd, bytes, 0, a);
            else arm_store(l, rm, bytes, a);
        } else if (op & 1) {
            arm_load_exclusive(l, rd, rd + 1, rn, bytes, 0);
        } else {
            arm_store_exclusive(l, rd, rm, rm + 1, rn, bytes, 0);
        }
        return;
    }
    int p = op >> 4 & 1, u = op >> 3 & 1, imm = op >> 2 & 1, w = op >> 1 & 1, load = op & 1;
    IrValue offset = imm ? arm_const(l, rs << 4 | rm) : arm_get(l, rm);
    // P 0 with W 1 are the unprivileged ones (LDRHT ..), which user mode has as the others.
    if (!load && kind >= 2 && (rd & 1)) {
        arm_undefined(l, insn);
        return;
    }
    ArmAddress a = arm_offset(l, rn, offset, u, p, !p || w);
    if (load) arm_load(l, rd, kind == 2 ? 1 : 2, kind >= 2, a);
    else if (kind == 1) arm_store(l, rd, 2, a);
    else if (kind == 2) arm_load_dual(l, rd, rd + 1, a);
    else arm_store_dual(l, rd, rd + 1, a);
}

// Bits 27:23 00010 with S 0: moves to and from the status register, BX, and the signed halfword multiplies.
static void miscellaneous(ArmLift *l, uint32_t insn) {
    unsigned op = field(insn, 21, 2), op2 = field(insn, 4, 4);
    unsigned rn = field(insn, 16, 4), rd = field(insn, 12, 4), rs = field(insn, 8, 4), rm = insn & 15;
    if (op2 & 8) { // bit 7: the halfword multiplies
        int x = op2 >> 1 & 1, y = op2 >> 2 & 1;
        if (op == 0) arm_smlaxy(l, rn, rm, rs, rd, x, y);
        else if (op == 1) arm_smlawy(l, rn, rm, rs, x ? 15 : rd, y);
        else if (op == 2) arm_smlalxy(l, rd, rn, rm, rs, x, y);
        else arm_smlaxy(l, rn, rm, rs, 15, x, y);
        return;
    }
    switch (op2) {
    case 0:
        if (insn & 0x200) arm_undefined(l, insn); // the banked registers' (hypervisor)
        else if (op & 2) arm_undefined(l, insn);  // SPSR
        else if (op == 0) arm_mrs(l, rd);
        else arm_msr(l, arm_get(l, rm), rn);
        return;
    case 1:
        if (op == 1) {
            arm_branch_reg(l, arm_get(l, rm), 1, rm == 14 ? IR_HINT_RETURN : IR_HINT_NONE);
            return;
        }
        if (op == 3) {
            arm_clz(l, rd, rm);
            return;
        }
        break;
    case 2: // BXJ: Jazelle is not there, so it is BX
        if (op == 1) {
            arm_branch_reg(l, arm_get(l, rm), 1, IR_HINT_NONE);
            return;
        }
        break;
    case 3:
        if (op == 1) { // BLX
            IrValue to = arm_get(l, rm);
            arm_gate(l);
            arm_put(l, 14, arm_const(l, (uint32_t)arm_return_address(l)));
            arm_branch_reg(l, to, 1, IR_HINT_CALL);
            return;
        }
        break;
    case 4: // CRC32; its size is op, and 3 is not one
        if (op == 3) break;
        arm_crc32(l, rd, rn, rm, op, insn >> 9 & 1);
        return;
    case 5: arm_saturate(l, rd, arm_get(l, rm), arm_get(l, rn), ARM_SAT_QADD + op, 32); return;
    case 7:
        if (op == 1) {
            arm_breakpoint(l, field(insn, 8, 12) << 4 | rm);
            return;
        }
        break;
    default: break;
    }
    arm_undefined(l, insn);
}

static void media(ArmLift *l, uint32_t insn) {
    unsigned op = field(insn, 20, 5), op2 = field(insn, 5, 3);
    unsigned rn = field(insn, 16, 4), rd = field(insn, 12, 4), rs = field(insn, 8, 4), rm = insn & 15;
    switch (op >> 3) {
    case 0:
        if (!arm_parallel(l, rd, rn, rm, op & 7, op2)) arm_undefined(l, insn);
        return;
    case 1:
        if (op2 == 3) {
            if ((op & 7) != 1 && (op & 7) != 5) {
                arm_extend_add(l, rd, rn, rm, 8 * (rs >> 2), op & 7);
                return;
            }
        }
        if ((op2 & 1) == 0) {
            if (op == 8) {
                arm_pack(l, rd, rn, rm, field(insn, 7, 5), insn >> 6 & 1);
                return;
            }
            if (op & 2) { // SSAT, USAT: the width's five bits, the shift
                IrValue v = arm_shift_imm(l, arm_get(l, rm), insn >> 5 & 2, field(insn, 7, 5), 0).v;
                int u = op >> 2 & 1;
                arm_saturate(l, rd, v, IR_NONE, u ? ARM_SAT_USAT : ARM_SAT_SSAT, field(insn, 16, 5) + !u);
                return;
            }
        }
        if (op == 8 && op2 == 5) arm_select_bytes(l, rd, rn, rm);
        else if (op == 10 && op2 == 1) arm_saturate(l, rd, arm_get(l, rm), IR_NONE, ARM_SAT_SSAT16, rn + 1);
        else if (op == 14 && op2 == 1) arm_saturate(l, rd, arm_get(l, rm), IR_NONE, ARM_SAT_USAT16, rn);
        else if (op == 11 && op2 == 1) arm_reverse(l, rd, rm, 0);
        else if (op == 11 && op2 == 5) arm_reverse(l, rd, rm, 1);
        else if (op == 15 && op2 == 1) arm_reverse(l, rd, rm, 2);
        else if (op == 15 && op2 == 5) arm_reverse(l, rd, rm, 3);
        else break;
        return;
    case 2: // here the destination is bits 19:16
        if (op == 16 && op2 < 4) arm_smlad(l, rn, rm, rs, rd, op2 & 1, op2 >> 1);
        else if (op == 20 && op2 < 4) arm_smlald(l, rd, rn, rm, rs, op2 & 1, op2 >> 1);
        else if (op == 21 && op2 < 2) arm_smmla(l, rn, rm, rs, rd, op2, 0);
        else if (op == 21 && op2 >= 6) arm_smmla(l, rn, rm, rs, rd, op2 & 1, 1);
        else if ((op == 17 || op == 19) && op2 == 0) arm_divide(l, rn, rm, rs, op == 17);
        else break;
        return;
    default: {
        unsigned lsb = field(insn, 7, 5), top = field(insn, 16, 5);
        if (op == 24 && op2 == 0) arm_usad8(l, rn, rm, rs, rd);
        else if ((op & 6) == 2 && (op2 & 3) == 2 && lsb + top < 32) arm_bitfield_extract(l, rd, rm, lsb, top + 1, 1);
        else if ((op & 6) == 6 && (op2 & 3) == 2 && lsb + top < 32) arm_bitfield_extract(l, rd, rm, lsb, top + 1, 0);
        else if ((op & 6) == 4 && (op2 & 3) == 0 && top >= lsb) arm_bitfield_insert(l, rd, rm, lsb, top);
        else break;
        return;
    }
    }
    arm_undefined(l, insn);
}

static void unconditional(ArmLift *l, uint32_t insn) {
    if ((insn & 0xfe000000u) == 0xf2000000u) {
        arm_neon(l, insn);
    } else if ((insn & 0xff100000u) == 0xf4000000u || (insn & 0xff300000u) == 0xf4200000u) {
        arm_neon_memory(l, insn);
    } else if ((insn & 0xfd70f000u) == 0xf550f000u || (insn & 0xfd70f000u) == 0xf510f000u ||
               (insn & 0xfd70f000u) == 0xf450f000u) {
        // PLD, PLDW, PLI: hints
    } else if ((insn & 0xfffffff0u) == 0xf57ff040u || (insn & 0xffffff80u) == 0xf57ff000u) {
        switch (insn >> 4 & 15) {
        case 1: arm_clrex(l); break;
        case 4: case 5: case 6: break; // DSB, DMB, ISB: every access of the IR's is ordered as the host's
        default: arm_undefined(l, insn); break;
        }
    } else if ((insn & 0xfe000000u) == 0xfa000000u) { // BLX to T32
        uint32_t to = l->at + 8 + (uint32_t)sign(insn & 0xffffff, 24) * 4 + (insn >> 23 & 2);
        arm_branch(l, to, 1, 1);
    } else if ((insn & 0xff000000u) == 0xfe000000u || (insn & 0xfe000000u) == 0xfc000000u) {
        arm_coprocessor_uncond(l, insn);
    } else {
        arm_undefined(l, insn);
    }
}

static void lift_a32(ArmLift *l, uint32_t insn) {
    unsigned cond = insn >> 28;
    if (cond == 15) {
        unconditional(l, insn);
        return;
    }
    if (cond != 14) l->pred = arm_cond(l, cond);
    unsigned rn = field(insn, 16, 4), rd = field(insn, 12, 4), rm = insn & 15;
    switch (field(insn, 25, 3)) {
    case 0:
        if ((insn & 0x90) == 0x90) {
            multiply_or_extra(l, insn);
            return;
        }
        if ((insn & 0x01900000u) == 0x01000000u) {
            miscellaneous(l, insn);
            return;
        }
        break;
    case 1:
        if ((insn & 0x01900000u) != 0x01000000u) break;
        switch (field(insn, 21, 2)) {
        case 0: arm_put(l, rd, arm_const(l, rn << 12 | (insn & 0xfff))); return;
        case 2: arm_movt(l, rd, rn << 12 | (insn & 0xfff)); return;
        case 1:
            if (rn) arm_msr(l, immediate(l, insn).v, rn);
            else if ((insn & 0xff) <= 5) l->b->spin_hint |= (insn & 0xff) == 1 || (insn & 0xff) == 2; // YIELD, WFE
            return; // the other hints do nothing
        default: arm_undefined(l, insn); return;
        }
    case 2: case 3: {
        if ((insn & 0x02000010u) == 0x02000010u) {
            media(l, insn);
            return;
        }
        int p = insn >> 24 & 1, u = insn >> 23 & 1, byte = insn >> 22 & 1, w = insn >> 21 & 1;
        IrValue offset = insn >> 25 & 1 ? arm_shift_imm(l, arm_get(l, rm), field(insn, 5, 2), field(insn, 7, 5), 0).v
                                        : arm_const(l, insn & 0xfff);
        ArmAddress a = arm_offset(l, rn, offset, u, p, !p || w);
        if (insn >> 20 & 1) arm_load(l, rd, byte ? 1 : 4, 0, a);
        else arm_store(l, rd, byte ? 1 : 4, a);
        return;
    }
    case 4: {
        int before = insn >> 24 & 1, up = insn >> 23 & 1, w = insn >> 21 & 1;
        if ((insn >> 22 & 1) || !(insn & 0xffff)) arm_undefined(l, insn); // the user-mode banks, exception returns
        else if (insn >> 20 & 1) arm_load_multiple(l, rn, insn & 0xffff, w, up, before);
        else arm_store_multiple(l, rn, insn & 0xffff, w, up, before);
        return;
    }
    case 5: arm_branch(l, l->at + 8 + (uint32_t)sign(insn & 0xffffff, 24) * 4, 0, insn >> 24 & 1); return;
    default:
        if ((insn & 0x0f000000u) == 0x0f000000u) arm_syscall(l, insn, insn & 0xffffff);
        else arm_coprocessor(l, insn);
        return;
    }
    // Data processing.
    ArmAlu op = (ArmAlu)field(insn, 21, 4);
    int s = insn >> 20 & 1;
    int logical = op <= ARM_EOR || op == ARM_TST || op == ARM_TEQ || op >= ARM_ORR;
    ArmOperand m;
    if (insn >> 25 & 1) {
        m = immediate(l, insn);
    } else if (insn & 0x10) {
        m = arm_shift_reg(l, arm_get(l, rm), field(insn, 5, 2), arm_get(l, field(insn, 8, 4)), s && logical);
    } else {
        m = arm_shift_imm(l, arm_get(l, rm), field(insn, 5, 2), field(insn, 7, 5), s && logical);
    }
    if (op == ARM_MOV && rd == 15 && !s && (insn & 0x02000ff0u) == 0 && rm == 14) {
        arm_branch_reg(l, m.v, 1, IR_HINT_RETURN);
        return;
    }
    arm_alu(l, op, s, rd, op == ARM_MOV || op == ARM_MVN ? IR_NONE : arm_get(l, rn), m, insn);
}

// ITSTATE after an instruction of an IT block.
static unsigned it_advance(unsigned it) { return it & 7 ? (it & 0xe0) | (it << 1 & 0x1f) : 0; }

static int add_range(IrBlock *b, uint32_t at, uint32_t len) {
    uint32_t last = b->nranges - 1;
    if (at == b->ranges[last].pc + b->ranges[last].len) {
        b->ranges[last].len += len;
        return 1;
    }
    if (b->nranges == IR_BLOCK_RANGES) return 0;
    b->ranges[b->nranges].pc = at;
    b->ranges[b->nranges++].len = len;
    return 1;
}

int arm_lift_block(IrBlock *b, uint64_t pc, const ArmLiftSource *src, const ArmLiftOptions *options) {
    unsigned max = options && options->max_insns ? options->max_insns : ARM_LIFT_MAX_INSNS;
    int superblock = options && options->superblock;
    ir_block_reset(b, pc);
    b->compat = 1;
    b->nranges = 1;
    b->ranges[0].pc = arm_pc_address(pc);
    b->ranges[0].len = 0;
    uint64_t cur = pc;
    for (unsigned count = 0; b->term.kind == IR_TERM_NONE; ++count) {
        uint32_t at = arm_pc_address(cur);
        int thumb = arm_pc_thumb(cur);
        unsigned it = arm_pc_itstate(cur);
        unsigned char raw[4];
        if (count == max) {
            ir_term_jump(b, cur);
            break;
        }
        ir_begin_insn(b, cur);
        if (!thumb && (at & 2)) { // an A32 address between words: a prefetch abort for alignment
            ir_term_trap(b, IR_TRAP_GENERAL, cur, at);
            break;
        }
        // A T32 instruction is one halfword or two; the second is fetched only when there is one.
        size_t need = thumb ? 2 : 4, got = src->fetch(src->ctx, at, raw, need);
        uint32_t hw1 = 0, insn = 0;
        if (got == need && thumb) {
            hw1 = (uint32_t)raw[0] | (uint32_t)raw[1] << 8;
            if (hw1 >> 11 >= 0x1d) {
                need = 4;
                got = 2 + src->fetch(src->ctx, at + 2, raw + 2, 2);
            }
        }
        if (got < need) {
            // Alone it faults; after others it is left to a block of its own.
            if (count) ir_term_jump(b, cur);
            else ir_term_trap(b, IR_TRAP_FETCH, cur, at + (uint32_t)got);
            break;
        }
        insn = (uint32_t)raw[0] | (uint32_t)raw[1] << 8;
        if (need == 4) insn |= (uint32_t)raw[2] << 16 | (uint32_t)raw[3] << 24;
        if (!add_range(b, at, (uint32_t)need)) {
            ir_term_jump(b, cur);
            break;
        }
        ArmLift l = {
            .b = b, .at = at, .thumb = thumb, .it = it,
            .next = arm_pc(at + (uint32_t)need, thumb, it_advance(it)),
            .can_follow = superblock && b->nranges < IR_BLOCK_RANGES,
            .pred = IR_NONE,
        };
        if (!thumb) {
            lift_a32(&l, insn);
        } else {
            if (it && it >> 4 != 14) l.pred = arm_cond(&l, it >> 4);
            if (need == 4) arm_lift_thumb32(&l, hw1, insn >> 16);
            else arm_lift_thumb16(&l, hw1);
        }
        if (l.ended) break;
        cur = l.followed ? l.follow : l.next;
        if (l.followed) { // never round a loop within one block
            for (uint32_t i = 0; i < b->ninsns; ++i)
                if (b->insn_pc[i] == cur) {
                    ir_term_jump(b, cur);
                    break;
                }
        }
    }
    b->len = b->ranges[0].len;
    if (!(options && options->no_optimize) && !b->oom) ir_optimize(b);
    return b->oom ? -1 : 0;
}

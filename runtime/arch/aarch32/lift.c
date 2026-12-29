// The AArch32 front end of the SSA IR (lift.h): the block loop, and the semantics that the A32
// (decode_a32.c) and T32 (decode_t32.c) decoders share (lift_internal.h), each after the Arm ARM's
// pseudocode (ARM DDI 0487, part F: "Shared pseudocode", and DDI 0406C for ARMv7's).

#include "lift_internal.h"

#include <string.h>

#define B (L->b)

static IrValue zx64(A32Lift *L, IrValue v) { return ir_conv(B, IR_ZEXT, IR_I64, v); }
static IrValue sx64(A32Lift *L, IrValue v) { return ir_conv(B, IR_SEXT, IR_I64, v); }
static IrValue tr32(A32Lift *L, IrValue v) { return ir_conv(B, IR_TRUNC, IR_I32, v); }
static IrValue c64(A32Lift *L, uint64_t v) { return ir_const(B, IR_I64, v); }
static IrValue bin(A32Lift *L, IrOpcode op, IrValue x, IrValue y) { return ir_bin(B, op, x, y); }
static IrValue bini(A32Lift *L, IrOpcode op, IrValue x, uint32_t y) { return ir_bin(B, op, x, a32_c32(L, y)); }
static IrValue bit(A32Lift *L, IrValue v, unsigned n) { return bini(L, IR_AND, bini(L, IR_SHR, v, n), 1); }
// The low `bits` bits of v (an i32) sign-extended to 32.
static IrValue sext_bits(A32Lift *L, IrValue v, unsigned bits) {
    IrType ty = bits == 8 ? IR_I8 : IR_I16;
    return ir_conv(B, IR_SEXT, IR_I32, ir_conv(B, IR_TRUNC, ty, v));
}

IrValue a32_c32(A32Lift *L, uint32_t v) { return ir_const(B, IR_I32, v); }

static uint32_t pc_read(const A32Lift *L) { return L->addr + (L->thumb ? 4u : 8u); }
// The constant keeps the block's key's upper half, so that it lies near the key also where the block
// starts inside an IT block (ir_block_movable); the truncation takes it off.
IrValue a32_code_address(A32Lift *L, uint32_t address) {
    return tr32(L, ir_const_pc(B, IR_I64, (B->pc & ~(uint64_t)UINT32_MAX) | address));
}
IrValue a32_pc_value(A32Lift *L) { return a32_code_address(L, pc_read(L)); }
IrValue a32_pc_align(A32Lift *L) { return a32_code_address(L, pc_read(L) & ~3u); }

IrValue a32_rd(A32Lift *L, unsigned r) {
    if (r == 15) return a32_pc_value(L);
    return tr32(L, ir_get(B, IR_I64, AARCH64_SLOT_X(r)));
}

IrValue a32_flag(A32Lift *L, uint32_t slot) { return ir_get(B, IR_I32, slot); }

IrValue a32_cond(A32Lift *L, unsigned cc) {
    IrValue res;
    switch (cc & 0xeu) {
    case 0x0: res = a32_flag(L, AARCH64_SLOT_Z); break;
    case 0x2: res = a32_flag(L, AARCH64_SLOT_C); break;
    case 0x4: res = a32_flag(L, AARCH64_SLOT_N); break;
    case 0x6: res = a32_flag(L, AARCH64_SLOT_V); break;
    case 0x8: // HI: C and not Z
        res = ir_bin(B, IR_ANDN, a32_flag(L, AARCH64_SLOT_Z), a32_flag(L, AARCH64_SLOT_C));
        break;
    case 0xa: res = ir_cmp(B, IR_EQ, a32_flag(L, AARCH64_SLOT_N), a32_flag(L, AARCH64_SLOT_V)); break;
    case 0xc: { // GT: not Z and N == V
        IrValue nv = ir_cmp(B, IR_EQ, a32_flag(L, AARCH64_SLOT_N), a32_flag(L, AARCH64_SLOT_V));
        res = ir_bin(B, IR_ANDN, a32_flag(L, AARCH64_SLOT_Z), nv);
        break;
    }
    default: return a32_c32(L, 1);
    }
    return (cc & 1u) ? bini(L, IR_XOR, res, 1) : res;
}

void a32_set_cond(A32Lift *L, unsigned cc) { L->cond = cc >= 14 ? IR_NONE : a32_cond(L, cc); }

void a32_skip_unless(A32Lift *L) {
    if (L->cond == IR_NONE) return;
    ir_exit_if(B, bini(L, IR_XOR, L->cond, 1), IR_TRAP_NONE, L->next_key);
    L->cond = IR_NONE;
}

static void wr_slot(A32Lift *L, uint32_t slot, IrType ty, IrValue v) {
    if (L->cond != IR_NONE) v = ir_select(B, L->cond, v, ir_get(B, ty, slot));
    ir_put(B, slot, v);
}

void a32_wr_reg(A32Lift *L, unsigned r, IrValue v) {
    if (L->cond != IR_NONE) v = ir_select(B, L->cond, v, a32_rd(L, r));
    ir_put(B, AARCH64_SLOT_X(r), zx64(L, v));
}

void a32_wr_flag(A32Lift *L, uint32_t slot, IrValue v) { wr_slot(L, slot, IR_I32, v); }

void a32_wr_nz(A32Lift *L, IrValue res) {
    a32_wr_flag(L, AARCH64_SLOT_N, ir_cmp(B, IR_LTS, res, a32_c32(L, 0)));
    a32_wr_flag(L, AARCH64_SLOT_Z, ir_cmp(B, IR_EQ, res, a32_c32(L, 0)));
}

void a32_q_or(A32Lift *L, IrValue overflow) {
    a32_wr_flag(L, AARCH64_SLOT_Q, bin(L, IR_OR, a32_flag(L, AARCH64_SLOT_Q), overflow));
}

// ---- Ends of a block -------------------------------------------------------------------------------

int a32_jump(A32Lift *L, uint64_t key) {
    if (L->cond != IR_NONE) ir_term_branch(B, L->cond, key, L->next_key);
    else ir_term_jump(B, key);
    return A32_ENDED;
}

int a32_bx(A32Lift *L, IrValue target, IrJumpHint hint) {
    a32_skip_unless(L);
    // BXWritePC: bit 0 selects T32, and is the key's T bit; an A32 address keeps bit 1 (an
    // A32 block at such a key is UNDEFINED: lift.c's loop).
    ir_term_jump_ind(B, zx64(L, target), hint);
    return A32_ENDED;
}

int a32_branch_write_pc(A32Lift *L, IrValue target) {
    a32_skip_unless(L);
    IrValue key = L->thumb ? bini(L, IR_OR, target, 1) : bini(L, IR_AND, target, ~3u);
    ir_term_jump_ind(B, zx64(L, key), IR_HINT_NONE);
    return A32_ENDED;
}

int a32_alu_write_pc(A32Lift *L, IrValue target) {
    return L->thumb ? a32_branch_write_pc(L, target) : a32_bx(L, target, IR_HINT_NONE);
}

// An UNDEFINED encoding whose condition fails goes on as a NOP, as qemu-arm has it (it tests the
// condition before it decodes; the architecture allows either).
//
// Three of the undefined instructions are breakpoints to Linux, which debuggers write and compilers'
// traps use (arm64's try_handle_aarch32_break): SIGTRAP with TRAP_BRKPT, as BKPT's.
int a32_undefined(A32Lift *L) {
    int thumb = aarch32_key_thumb(L->key);
    int breakpoint = thumb ? L->word == 0xde01u || L->word == 0xf7f0a000u : (L->word & 0x0fffffffu) == 0x07f001f0u;
    a32_skip_unless(L);
    ir_term_trap(B, breakpoint ? IR_TRAP_BREAKPOINT : IR_TRAP_ILLEGAL, L->key, L->word);
    return A32_ENDED;
}

int a32_unimplemented(A32Lift *L) {
    a32_skip_unless(L);
    ir_term_trap(B, IR_TRAP_UNIMPLEMENTED, L->key, L->word);
    return A32_ENDED;
}

int a32_svc(A32Lift *L) {
    a32_skip_unless(L);
    ir_term_syscall(B, L->next_key);
    return A32_ENDED;
}

// As AArch64's BRK: the trap's pc is the BKPT itself, which Linux reports.
int a32_bkpt(A32Lift *L, uint32_t imm) {
    ir_term_trap(B, IR_TRAP_BREAKPOINT, L->key, imm);
    return A32_ENDED;
}

// ---- The shifter -------------------------------------------------------------------------------------

IrValue a32_shift_imm(A32Lift *L, unsigned type, unsigned imm5, IrValue v, IrValue *carry) {
    switch (type) {
    case A32_LSL:
        if (!imm5) {
            *carry = IR_NONE;
            return v;
        }
        *carry = bit(L, v, 32 - imm5);
        return bini(L, IR_SHL, v, imm5);
    case A32_LSR:
        if (!imm5) {
            *carry = bini(L, IR_SHR, v, 31);
            return a32_c32(L, 0);
        }
        *carry = bit(L, v, imm5 - 1);
        return bini(L, IR_SHR, v, imm5);
    case A32_ASR:
        if (!imm5) {
            *carry = bini(L, IR_SHR, v, 31);
            return bini(L, IR_SAR, v, 31);
        }
        *carry = bit(L, v, imm5 - 1);
        return bini(L, IR_SAR, v, imm5);
    default:
        if (!imm5) { // RRX
            *carry = bini(L, IR_AND, v, 1);
            return bin(L, IR_OR, bini(L, IR_SHL, a32_flag(L, AARCH64_SLOT_C), 31), bini(L, IR_SHR, v, 1));
        }
        IrValue r = bini(L, IR_ROR, v, imm5);
        *carry = bini(L, IR_SHR, r, 31);
        return r;
    }
}

// By a register: its bottom byte, 0 to 255. A shift of 32 or more is done in 64 bits, with the
// count held where the 64-bit result still gives the 32-bit one (40, past which LSL and LSR give
// 0 and carry 0; 63 for ASR, which gives the sign).
IrValue a32_shift_reg(A32Lift *L, unsigned type, IrValue amount, IrValue v, IrValue *carry) {
    IrValue amt = bini(L, IR_AND, amount, 0xffu);
    IrValue none = ir_cmp(B, IR_EQ, amt, a32_c32(L, 0));
    IrValue res, out;
    if (type == A32_ROR) {
        res = bin(L, IR_ROR, v, bini(L, IR_AND, amt, 31));
        out = bini(L, IR_SHR, res, 31);
    } else {
        unsigned clamp = type == A32_ASR ? 63 : 40;
        IrValue n = ir_select(B, ir_cmp(B, IR_LTU, a32_c32(L, clamp), amt), a32_c32(L, clamp), amt);
        if (type == A32_LSL) {
            IrValue wide = ir_bin(B, IR_SHL, zx64(L, v), n);
            res = tr32(L, wide);
            out = bini(L, IR_AND, tr32(L, ir_bin(B, IR_SHR, wide, c64(L, 32))), 1);
        } else {
            IrValue x = ir_bin(B, IR_SHL, zx64(L, v), c64(L, 32));
            IrValue wide = ir_bin(B, type == A32_ASR ? IR_SAR : IR_SHR, x, n);
            res = tr32(L, ir_bin(B, IR_SHR, wide, c64(L, 32)));
            out = bini(L, IR_AND, tr32(L, ir_bin(B, IR_SHR, wide, c64(L, 31))), 1);
        }
    }
    *carry = ir_select(B, none, a32_flag(L, AARCH64_SLOT_C), out);
    return res;
}

IrValue a32_imm_carry(A32Lift *L, uint32_t value, unsigned rotation) {
    return rotation ? a32_c32(L, value >> 31) : IR_NONE;
}

// AddWithCarry(x, y, carry_in): the sum and its C and V.
static IrValue add_with_carry(A32Lift *L, IrValue x, IrValue y, IrValue cin, IrValue *c, IrValue *v) {
    IrValue sum = ir_bin(B, IR_ADD, ir_bin(B, IR_ADD, zx64(L, x), zx64(L, y)), zx64(L, cin));
    IrValue res = tr32(L, sum);
    *c = tr32(L, ir_bin(B, IR_SHR, sum, c64(L, 32)));
    *v = bini(L, IR_SHR, bin(L, IR_AND, bin(L, IR_XOR, x, res), bin(L, IR_XOR, y, res)), 31);
    return res;
}

// An addition or a subtraction with no carry in: the flags in the form every back end selects a
// compare for (arch/aarch64/lift.h), shared with AArch64.
static IrValue add_sub(A32Lift *L, int is_sub, IrValue x, IrValue y, IrValue *c, IrValue *v) {
    AArch64Flags f;
    IrValue res = aarch64_lift_addsub(B, is_sub, x, y, &f);
    *c = f.c, *v = f.v;
    return res;
}

int a32_dp(A32Lift *L, unsigned op, int s, unsigned rd, IrValue a, IrValue b, IrValue carry) {
    int test = op >= A32_TST && op <= A32_CMN;
    if (s && rd == 15 && !test) return a32_undefined(L); // SUBS PC, LR and the like: exception returns
    IrValue res, c = carry, v = IR_NONE;
    switch (op) {
    case A32_AND: case A32_TST: res = bin(L, IR_AND, a, b); break;
    case A32_EOR: case A32_TEQ: res = bin(L, IR_XOR, a, b); break;
    case A32_ORR: res = bin(L, IR_OR, a, b); break;
    case A32_ORN: res = bin(L, IR_OR, a, ir_un(B, IR_NOT, b)); break;
    case A32_MOV: res = b; break;
    case A32_BIC: res = ir_bin(B, IR_ANDN, b, a); break;
    case A32_MVN: res = ir_un(B, IR_NOT, b); break;
    case A32_ADD: case A32_CMN: res = s ? add_sub(L, 0, a, b, &c, &v) : bin(L, IR_ADD, a, b); break;
    case A32_SUB: case A32_CMP: res = s ? add_sub(L, 1, a, b, &c, &v) : bin(L, IR_SUB, a, b); break;
    case A32_RSB: res = s ? add_sub(L, 1, b, a, &c, &v) : bin(L, IR_SUB, b, a); break;
    case A32_ADC: res = add_with_carry(L, a, b, a32_flag(L, AARCH64_SLOT_C), &c, &v); break;
    case A32_SBC: res = add_with_carry(L, a, ir_un(B, IR_NOT, b), a32_flag(L, AARCH64_SLOT_C), &c, &v); break;
    default: res = add_with_carry(L, b, ir_un(B, IR_NOT, a), a32_flag(L, AARCH64_SLOT_C), &c, &v); break; // RSC
    }
    if (!test && rd == 15) return a32_alu_write_pc(L, res);
    if (s) {
        a32_wr_nz(L, res);
        if (c != IR_NONE) a32_wr_flag(L, AARCH64_SLOT_C, c);
        if (v != IR_NONE) a32_wr_flag(L, AARCH64_SLOT_V, v);
    }
    if (!test) a32_wr_reg(L, rd, res);
    return A32_NEXT;
}

// ---- Multiplies ----------------------------------------------------------------------------------------

static IrValue half(A32Lift *L, IrValue v, unsigned top) { // the signed half, as an i32
    return sext_bits(L, top ? bini(L, IR_SHR, v, 16) : v, 16);
}
static IrValue hi64(A32Lift *L, IrValue v) { return tr32(L, ir_bin(B, IR_SHR, v, c64(L, 32))); }
static IrValue pair64(A32Lift *L, unsigned lo, unsigned hi) {
    return ir_bin(B, IR_OR, zx64(L, a32_rd(L, lo)), ir_bin(B, IR_SHL, zx64(L, a32_rd(L, hi)), c64(L, 32)));
}
static void wr_pair(A32Lift *L, unsigned lo, unsigned hi, IrValue v) {
    a32_wr_reg(L, lo, tr32(L, v));
    a32_wr_reg(L, hi, hi64(L, v));
}
// Whether an i64 is not the sign extension of its low 32 bits: the Q flag's overflow.
static IrValue overflows32(A32Lift *L, IrValue v) { return ir_cmp(B, IR_NE, v, sx64(L, tr32(L, v))); }

int a32_mul(A32Lift *L, unsigned kind, int s, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    IrValue p = bin(L, IR_MUL, a32_rd(L, rn), a32_rd(L, rm));
    if (kind == A32_MLA) p = bin(L, IR_ADD, p, a32_rd(L, ra));
    else if (kind == A32_MLS) p = bin(L, IR_SUB, a32_rd(L, ra), p);
    if (s) a32_wr_nz(L, p);
    a32_wr_reg(L, rd, p);
    return A32_NEXT;
}

int a32_mul_long(A32Lift *L, unsigned kind, int s, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm) {
    int sign = kind == A32_SMULL || kind == A32_SMLAL;
    IrValue n = a32_rd(L, rn), m = a32_rd(L, rm);
    IrValue p = ir_bin(B, IR_MUL, sign ? sx64(L, n) : zx64(L, n), sign ? sx64(L, m) : zx64(L, m));
    if (kind == A32_UMLAL || kind == A32_SMLAL) p = ir_bin(B, IR_ADD, p, pair64(L, rdlo, rdhi));
    if (kind == A32_UMAAL)
        p = ir_bin(B, IR_ADD, p, ir_bin(B, IR_ADD, zx64(L, a32_rd(L, rdlo)), zx64(L, a32_rd(L, rdhi))));
    if (s) {
        a32_wr_flag(L, AARCH64_SLOT_N, tr32(L, ir_bin(B, IR_SHR, p, c64(L, 63))));
        a32_wr_flag(L, AARCH64_SLOT_Z, ir_cmp(B, IR_EQ, p, c64(L, 0)));
    }
    wr_pair(L, rdlo, rdhi, p);
    return A32_NEXT;
}

int a32_smla_xy(A32Lift *L, int accumulate, unsigned rd, unsigned rn, unsigned rm, unsigned ra, unsigned x, unsigned y) {
    IrValue p = bin(L, IR_MUL, half(L, a32_rd(L, rn), x), half(L, a32_rd(L, rm), y));
    if (accumulate) {
        IrValue sum = ir_bin(B, IR_ADD, sx64(L, p), sx64(L, a32_rd(L, ra)));
        a32_q_or(L, overflows32(L, sum));
        p = tr32(L, sum);
    }
    a32_wr_reg(L, rd, p);
    return A32_NEXT;
}

int a32_smlaw(A32Lift *L, int accumulate, unsigned rd, unsigned rn, unsigned rm, unsigned ra, unsigned y) {
    IrValue p = ir_bin(B, IR_MUL, sx64(L, a32_rd(L, rn)), sx64(L, half(L, a32_rd(L, rm), y)));
    p = ir_bin(B, IR_SAR, p, c64(L, 16));
    if (accumulate) {
        p = ir_bin(B, IR_ADD, p, sx64(L, a32_rd(L, ra)));
        a32_q_or(L, overflows32(L, p));
    }
    a32_wr_reg(L, rd, tr32(L, p));
    return A32_NEXT;
}

int a32_smlal_xy(A32Lift *L, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm, unsigned x, unsigned y) {
    IrValue p = sx64(L, bin(L, IR_MUL, half(L, a32_rd(L, rn), x), half(L, a32_rd(L, rm), y)));
    wr_pair(L, rdlo, rdhi, ir_bin(B, IR_ADD, p, pair64(L, rdlo, rdhi)));
    return A32_NEXT;
}

// The two products of SMLAD and its family: n.lo * m'.lo and n.hi * m'.hi, m' = m swapped by X.
static void dual_products(A32Lift *L, unsigned rn, unsigned rm, int swap, IrValue *p1, IrValue *p2) {
    IrValue n = a32_rd(L, rn), m = a32_rd(L, rm);
    if (swap) m = bini(L, IR_ROR, m, 16);
    *p1 = sx64(L, bin(L, IR_MUL, half(L, n, 0), half(L, m, 0)));
    *p2 = sx64(L, bin(L, IR_MUL, half(L, n, 1), half(L, m, 1)));
}

int a32_smlad(A32Lift *L, int sub, int swap, int accumulate, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    IrValue p1, p2;
    dual_products(L, rn, rm, swap, &p1, &p2);
    IrValue r = ir_bin(B, sub ? IR_SUB : IR_ADD, p1, p2);
    if (accumulate) r = ir_bin(B, IR_ADD, r, sx64(L, a32_rd(L, ra)));
    if (accumulate || !sub) a32_q_or(L, overflows32(L, r)); // SMUSD cannot overflow, and leaves Q
    a32_wr_reg(L, rd, tr32(L, r));
    return A32_NEXT;
}

int a32_smlald(A32Lift *L, int sub, int swap, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm) {
    IrValue p1, p2;
    dual_products(L, rn, rm, swap, &p1, &p2);
    IrValue r = ir_bin(B, IR_ADD, ir_bin(B, sub ? IR_SUB : IR_ADD, p1, p2), pair64(L, rdlo, rdhi));
    wr_pair(L, rdlo, rdhi, r);
    return A32_NEXT;
}

int a32_smmul(A32Lift *L, unsigned kind, int round, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    IrValue p = ir_bin(B, IR_MUL, sx64(L, a32_rd(L, rn)), sx64(L, a32_rd(L, rm)));
    if (kind) {
        IrValue acc = ir_bin(B, IR_SHL, zx64(L, a32_rd(L, ra)), c64(L, 32));
        p = ir_bin(B, kind == 1 ? IR_ADD : IR_SUB, acc, p);
    }
    if (round) p = ir_bin(B, IR_ADD, p, c64(L, 0x80000000u));
    a32_wr_reg(L, rd, hi64(L, p));
    return A32_NEXT;
}

int a32_div(A32Lift *L, int is_signed, unsigned rd, unsigned rn, unsigned rm) {
    // Division by 0 gives 0, and INT_MIN / -1 INT_MIN: the IR's own definitions.
    a32_wr_reg(L, rd, bin(L, is_signed ? IR_SDIV : IR_UDIV, a32_rd(L, rn), a32_rd(L, rm)));
    return A32_NEXT;
}

// ---- The DSP helper ------------------------------------------------------------------------------------

static IrValue dsp_call(A32Lift *L, unsigned op, IrValue a, IrValue b, unsigned field) {
    IrValue c = c64(L, op | (uint64_t)field << 16);
    if (op == A32_DSP_SEL) c = ir_bin(B, IR_OR, c, ir_bin(B, IR_SHL, zx64(L, a32_flag(L, AARCH64_SLOT_GE)), c64(L, 8)));
    return ir_call(B, aarch32_ir_helpers[AARCH32_HELPER_DSP], IR_I64, zx64(L, a), zx64(L, b), c);
}

int a32_dsp(A32Lift *L, unsigned op, unsigned rd, IrValue a, IrValue b, unsigned field) {
    IrValue r = dsp_call(L, op, a, b, field);
    if (op < A32_DSP_SEL && (op / 8 == 0 || op / 8 == 3)) // S and U: GE
        a32_wr_flag(L, AARCH64_SLOT_GE, bini(L, IR_AND, hi64(L, r), 0xfu));
    if (op > A32_DSP_SEL && op != A32_DSP_USAD8) a32_q_or(L, bit(L, hi64(L, r), 4));
    a32_wr_reg(L, rd, tr32(L, r));
    return A32_NEXT;
}

int a32_usada8(A32Lift *L, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    IrValue r = tr32(L, dsp_call(L, A32_DSP_USAD8, a32_rd(L, rn), a32_rd(L, rm), 0));
    if (ra != 15) r = bin(L, IR_ADD, r, a32_rd(L, ra));
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

// ---- Bits ---------------------------------------------------------------------------------------------

int a32_extend(A32Lift *L, unsigned kind, unsigned rd, unsigned rn, unsigned rm, unsigned rotate) {
    IrValue m = a32_rd(L, rm);
    if (rotate) m = bini(L, IR_ROR, m, rotate);
    IrValue r;
    if (kind == A32_SXTB16 || kind == A32_UXTB16) {
        IrValue lo = bini(L, IR_AND, m, 0xffu), hi = bini(L, IR_AND, bini(L, IR_SHR, m, 16), 0xffu);
        if (kind == A32_SXTB16) {
            lo = sext_bits(L, lo, 8);
            hi = sext_bits(L, hi, 8);
        }
        if (rn != 15) {
            IrValue n = a32_rd(L, rn);
            lo = bin(L, IR_ADD, lo, n);
            hi = bin(L, IR_ADD, hi, bini(L, IR_SHR, n, 16));
        }
        r = bin(L, IR_OR, bini(L, IR_AND, lo, 0xffffu), bini(L, IR_SHL, hi, 16));
    } else {
        switch (kind) {
        case A32_SXTB: r = sext_bits(L, m, 8); break;
        case A32_SXTH: r = sext_bits(L, m, 16); break;
        case A32_UXTB: r = bini(L, IR_AND, m, 0xffu); break;
        default: r = bini(L, IR_AND, m, 0xffffu); break;
        }
        if (rn != 15) r = bin(L, IR_ADD, a32_rd(L, rn), r);
    }
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

int a32_bitfield_extract(A32Lift *L, int is_signed, unsigned rd, unsigned rn, unsigned lsb, unsigned widthm1) {
    if (lsb + widthm1 > 31) return a32_undefined(L); // UNPREDICTABLE
    IrValue n = a32_rd(L, rn), r;
    if (is_signed) r = bini(L, IR_SAR, bini(L, IR_SHL, n, 31 - (lsb + widthm1)), 31 - widthm1);
    else r = bini(L, IR_AND, bini(L, IR_SHR, n, lsb), (uint32_t)(UINT64_C(0xffffffff) >> (31 - widthm1)));
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

int a32_bfi(A32Lift *L, unsigned rd, unsigned rn, unsigned lsb, unsigned msb) {
    if (msb < lsb) return a32_undefined(L); // UNPREDICTABLE
    uint32_t mask = (uint32_t)((UINT64_C(0xffffffff) >> (31 - (msb - lsb))) << lsb);
    IrValue ins = rn == 15 ? a32_c32(L, 0) : bini(L, IR_AND, bini(L, IR_SHL, a32_rd(L, rn), lsb), mask);
    a32_wr_reg(L, rd, bin(L, IR_OR, bini(L, IR_AND, a32_rd(L, rd), ~mask), ins));
    return A32_NEXT;
}

int a32_bitop(A32Lift *L, unsigned kind, unsigned rd, unsigned rm) {
    IrValue m = a32_rd(L, rm), r;
    switch (kind) {
    case A32_REV: r = ir_un(B, IR_BSWAP, m); break;
    case A32_REV16:
        r = bin(L, IR_OR, bini(L, IR_SHR, bini(L, IR_AND, m, 0xff00ff00u), 8), bini(L, IR_SHL, bini(L, IR_AND, m, 0x00ff00ffu), 8));
        break;
    case A32_REVSH:
        r = ir_conv(B, IR_SEXT, IR_I32, ir_un(B, IR_BSWAP, ir_conv(B, IR_TRUNC, IR_I16, m)));
        break;
    case A32_RBIT: {
        static const uint32_t masks[] = {0x55555555u, 0x33333333u, 0x0f0f0f0fu};
        r = m;
        for (unsigned i = 0; i < 3; ++i) {
            unsigned s = 1u << i;
            r = bin(L, IR_OR, bini(L, IR_AND, bini(L, IR_SHR, r, s), masks[i]), bini(L, IR_SHL, bini(L, IR_AND, r, masks[i]), s));
        }
        r = ir_un(B, IR_BSWAP, r);
        break;
    }
    default: r = ir_un(B, IR_CLZ, m); break;
    }
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

int a32_pkh(A32Lift *L, int tb, unsigned rd, unsigned rn, unsigned rm, unsigned imm5) {
    IrValue carry;
    IrValue m = a32_shift_imm(L, tb ? A32_ASR : A32_LSL, imm5, a32_rd(L, rm), &carry);
    IrValue n = a32_rd(L, rn);
    IrValue r = tb ? bin(L, IR_OR, bini(L, IR_AND, n, 0xffff0000u), bini(L, IR_AND, m, 0xffffu))
                   : bin(L, IR_OR, bini(L, IR_AND, n, 0xffffu), bini(L, IR_AND, m, 0xffff0000u));
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

int a32_sat(A32Lift *L, int is_unsigned, unsigned rd, unsigned rn, unsigned sat_field, unsigned sh, unsigned imm5) {
    IrValue carry;
    IrValue v = a32_shift_imm(L, sh ? A32_ASR : A32_LSL, imm5, a32_rd(L, rn), &carry);
    return a32_dsp(L, is_unsigned ? A32_DSP_USAT : A32_DSP_SSAT, rd, v, a32_c32(L, 0), sat_field);
}

int a32_sat16(A32Lift *L, int is_unsigned, unsigned rd, unsigned rn, unsigned sat_field) {
    return a32_dsp(L, is_unsigned ? A32_DSP_USAT16 : A32_DSP_SSAT16, rd, a32_rd(L, rn), a32_c32(L, 0), sat_field);
}

int a32_movw(A32Lift *L, int top, unsigned rd, uint32_t imm16) {
    IrValue r = top ? bini(L, IR_OR, bini(L, IR_AND, a32_rd(L, rd), 0xffffu), imm16 << 16) : a32_c32(L, imm16);
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

// MRS reads the APSR: NZCVQ and GE; the rest of the CPSR reads as User mode's (0x10), as the
// Linux kernel's own compat tasks see it.
int a32_mrs(A32Lift *L, unsigned rd) {
    static const struct { uint32_t slot; unsigned shift; } bits[] = {
        {AARCH64_SLOT_N, 31}, {AARCH64_SLOT_Z, 30}, {AARCH64_SLOT_C, 29}, {AARCH64_SLOT_V, 28},
        {AARCH64_SLOT_Q, 27}, {AARCH64_SLOT_GE, 16},
    };
    IrValue r = a32_c32(L, 0x10u);
    for (unsigned i = 0; i < sizeof bits / sizeof bits[0]; ++i)
        r = bin(L, IR_OR, r, bini(L, IR_SHL, a32_flag(L, bits[i].slot), bits[i].shift));
    a32_wr_reg(L, rd, r);
    return A32_NEXT;
}

int a32_msr(A32Lift *L, int nzcvq, int g, IrValue value) {
    if (nzcvq) {
        a32_wr_flag(L, AARCH64_SLOT_N, bit(L, value, 31));
        a32_wr_flag(L, AARCH64_SLOT_Z, bit(L, value, 30));
        a32_wr_flag(L, AARCH64_SLOT_C, bit(L, value, 29));
        a32_wr_flag(L, AARCH64_SLOT_V, bit(L, value, 28));
        a32_wr_flag(L, AARCH64_SLOT_Q, bit(L, value, 27));
    }
    if (g) a32_wr_flag(L, AARCH64_SLOT_GE, bini(L, IR_AND, bini(L, IR_SHR, value, 16), 0xfu));
    return A32_NEXT;
}

// ---- Memory -------------------------------------------------------------------------------------------

static unsigned mem_flags(unsigned rn) { return rn == 13 ? IR_MEM_STACK : 0u; }
unsigned a32_mem_flags(unsigned rn) { return mem_flags(rn); }

// The base register's value for an address: PC is Align(PC, 4) there (literal loads, ADR).
static IrValue base_value(A32Lift *L, unsigned rn) { return rn == 15 ? a32_pc_align(L) : a32_rd(L, rn); }
IrValue a32_base(A32Lift *L, unsigned rn) { return base_value(L, rn); }

// LoadWritePC: interworking, as BX; a load from the stack is a return.
static int load_write_pc(A32Lift *L, IrValue v, unsigned rn) {
    return a32_bx(L, v, rn == 13 ? IR_HINT_RETURN : IR_HINT_NONE);
}

// What a store of PC stores: the PC's value (+8 in A32; T32 cannot).
static IrValue store_value(A32Lift *L, unsigned rt) { return a32_rd(L, rt); }

int a32_ls(A32Lift *L, int load, unsigned size, int sign, unsigned rt, unsigned rn, IrValue offset, int add, int index,
           int wback) {
    a32_skip_unless(L);
    IrValue base, moved;
    if (rn == 15 && index && ir_is_plain_const(&B->ops[offset])) { // a literal: its address is known
        uint32_t off = (uint32_t)B->ops[offset].imm, from = pc_read(L) & ~3u;
        base = moved = a32_code_address(L, add ? from + off : from - off);
    } else {
        base = base_value(L, rn);
        moved = bin(L, add ? IR_ADD : IR_SUB, base, offset);
    }
    IrValue address = zx64(L, index ? moved : base);
    IrType ty = size == 1 ? IR_I8 : size == 2 ? IR_I16 : IR_I32;
    unsigned fl = mem_flags(rn);
    if (load) {
        IrValue v = ir_load(B, ty, address, fl);
        if (size < 4) v = ir_conv(B, sign ? IR_SEXT : IR_ZEXT, IR_I32, v);
        if (wback) a32_wr_reg(L, rn, moved);
        if (rt == 15) return load_write_pc(L, v, rn);
        a32_wr_reg(L, rt, v);
    } else {
        IrValue v = store_value(L, rt);
        if (size < 4) v = ir_conv(B, IR_TRUNC, ty, v);
        ir_store(B, address, v, fl);
        if (wback) a32_wr_reg(L, rn, moved);
    }
    return A32_NEXT;
}

// An alignment fault where the access must be word aligned (LDRD, STRD, LDM, STM): a load says so
// with IR_MEM_ALIGNED (IR_FAULT_GENERAL); a store of several words, which cannot, leaves with
// IR_TRAP_GENERAL first (info 0: an EXIT_IF's is a constant). The engine makes SIGBUS
// (BUS_ADRALN) of both.
void a32_check_aligned(A32Lift *L, IrValue address, uint32_t mask) {
    ir_exit_if(B, ir_cmp(B, IR_NE, ir_bin(B, IR_AND, address, c64(L, mask)), c64(L, 0)), IR_TRAP_GENERAL, 0);
}
static void check_word_aligned(A32Lift *L, IrValue address) { a32_check_aligned(L, address, 3); }

int a32_ls_dual(A32Lift *L, int load, unsigned rt, unsigned rt2, unsigned rn, IrValue offset, int add, int index,
                int wback) {
    a32_skip_unless(L);
    IrValue base = base_value(L, rn);
    IrValue moved = bin(L, add ? IR_ADD : IR_SUB, base, offset);
    IrValue a32 = index ? moved : base;
    IrValue address = zx64(L, a32);
    IrValue address2 = zx64(L, bini(L, IR_ADD, a32, 4));
    unsigned fl = mem_flags(rn);
    if (load) {
        IrValue v1 = ir_load(B, IR_I32, address, fl | IR_MEM_ALIGNED);
        IrValue v2 = ir_load(B, IR_I32, address2, fl | IR_MEM_ALIGNED);
        if (wback) a32_wr_reg(L, rn, moved);
        a32_wr_reg(L, rt, v1);
        a32_wr_reg(L, rt2, v2);
    } else {
        check_word_aligned(L, address);
        IrValue v = ir_bin(B, IR_OR, zx64(L, store_value(L, rt)), ir_bin(B, IR_SHL, zx64(L, store_value(L, rt2)), c64(L, 32)));
        // Two words: one store, which happens whole or faults (a word each is the architecture's
        // single-copy atomicity; one access gives no less).
        ir_store(B, address, v, fl);
        if (wback) a32_wr_reg(L, rn, moved);
    }
    return A32_NEXT;
}

int a32_ldm_stm(A32Lift *L, int load, unsigned rn, uint32_t list, int increment, int before, int wback) {
    unsigned n = (unsigned)__builtin_popcount(list & 0xffffu);
    if (!n || (load && (list & (1u << 13)) && L->thumb)) return a32_undefined(L);
    a32_skip_unless(L);
    IrValue base = a32_rd(L, rn);
    IrValue start = increment ? (before ? bini(L, IR_ADD, base, 4) : base)
                              : bini(L, IR_SUB, base, 4u * n - (before ? 0u : 4u));
    IrValue moved = increment ? bini(L, IR_ADD, base, 4u * n) : bini(L, IR_SUB, base, 4u * n);
    IrValue address = zx64(L, start);
    unsigned fl = mem_flags(rn);
    if (load) {
        IrValue v[16];
        unsigned i = 0;
        for (unsigned r = 0; r < 16; ++r)
            if (list & (1u << r)) v[r] = ir_load(B, IR_I32, ir_bin(B, IR_ADD, address, c64(L, 4u * i++)), fl | IR_MEM_ALIGNED);
        // With the base in the list, the loaded value wins (UNPREDICTABLE with write-back).
        if (wback) a32_wr_reg(L, rn, moved);
        for (unsigned r = 0; r < 15; ++r)
            if (list & (1u << r)) a32_wr_reg(L, r, v[r]);
        if (list & (1u << 15)) return load_write_pc(L, v[15], rn);
    } else {
        check_word_aligned(L, address);
        unsigned i = 0;
        // The base stored is its value before the instruction (UNPREDICTABLE unless it is the lowest).
        for (unsigned r = 0; r < 16; ++r)
            if (list & (1u << r)) ir_put(B, AARCH64_SLOT_SCRATCH + 4u * i++, store_value(L, r));
        ir_store_state(B, address, AARCH64_SLOT_SCRATCH, 4u * n, IR_NONE, fl);
        if (wback) a32_wr_reg(L, rn, moved);
    }
    return A32_NEXT;
}

// The exclusive monitor is AArch64's (lift.c): LDREX arms it with the address, the value and
// the size; STREX stores with a compare-and-swap against the value loaded, so that a store of
// another thread in between makes it fail, as on the hardware it would have cleared the monitor.
int a32_ldrex(A32Lift *L, unsigned size, unsigned rt, unsigned rt2, unsigned rn, uint32_t offset) {
    a32_skip_unless(L);
    IrValue address = zx64(L, offset ? bini(L, IR_ADD, a32_rd(L, rn), offset) : a32_rd(L, rn));
    unsigned fl = mem_flags(rn) | IR_MEM_ALIGNED;
    IrType ty = size == 1 ? IR_I8 : size == 2 ? IR_I16 : size == 4 ? IR_I32 : IR_I64;
    IrValue v = ir_load(B, ty, address, fl);
    IrValue v64 = size == 8 ? v : ir_conv(B, IR_ZEXT, IR_I64, v);
    ir_put(B, AARCH64_SLOT_EXCL_ADDR, address);
    ir_put(B, AARCH64_SLOT_EXCL_VAL0, v64);
    ir_put(B, AARCH64_SLOT_EXCL_SIZE, a32_c32(L, size));
    if (size == 8) {
        a32_wr_reg(L, rt, tr32(L, v64));
        a32_wr_reg(L, rt2, hi64(L, v64));
    } else {
        a32_wr_reg(L, rt, tr32(L, v64));
    }
    return A32_NEXT;
}

int a32_strex(A32Lift *L, unsigned size, unsigned rd, unsigned rt, unsigned rt2, unsigned rn, uint32_t offset) {
    a32_skip_unless(L);
    IrValue address = zx64(L, offset ? bini(L, IR_ADD, a32_rd(L, rn), offset) : a32_rd(L, rn));
    unsigned fl = mem_flags(rn) | IR_MEM_ALIGNED;
    IrType ty = size == 1 ? IR_I8 : size == 2 ? IR_I16 : size == 4 ? IR_I32 : IR_I64;
    IrValue same_addr = ir_cmp(B, IR_EQ, address, ir_get(B, IR_I64, AARCH64_SLOT_EXCL_ADDR));
    IrValue same_size = ir_cmp(B, IR_EQ, a32_flag(L, AARCH64_SLOT_EXCL_SIZE), a32_c32(L, size));
    IrValue armed = bin(L, IR_AND, same_addr, same_size);
    IrValue expected = ir_get(B, IR_I64, AARCH64_SLOT_EXCL_VAL0);
    IrValue repl = size == 8 ? ir_bin(B, IR_OR, zx64(L, a32_rd(L, rt)), ir_bin(B, IR_SHL, zx64(L, a32_rd(L, rt2)), c64(L, 32)))
                             : zx64(L, a32_rd(L, rt));
    if (size < 8) {
        expected = ir_conv(B, IR_TRUNC, ty, expected);
        repl = ir_conv(B, IR_TRUNC, ty, repl);
    }
    IrValue old = ir_cmpxchg(B, address, expected, ir_select(B, armed, repl, expected), fl);
    IrValue ok = bin(L, IR_AND, armed, ir_cmp(B, IR_EQ, old, expected));
    ir_put(B, AARCH64_SLOT_EXCL_SIZE, a32_c32(L, 0));
    a32_wr_reg(L, rd, bini(L, IR_XOR, ok, 1));
    return A32_NEXT;
}

int a32_crc32(A32Lift *L, unsigned sz, unsigned c, unsigned rd, unsigned rn, unsigned rm) {
    if (sz == 3 || rd == 15 || rn == 15 || rm == 15) return a32_undefined(L);
    IrValue crc = ir_conv(L->b, IR_ZEXT, IR_I64, a32_rd(L, rn)), data = ir_conv(L->b, IR_ZEXT, IR_I64, a32_rd(L, rm));
    IrValue v = ir_call(L->b, &aarch64_helper_crc32, IR_I64, crc, data, ir_const(L->b, IR_I64, sz | c << 2));
    a32_wr_reg(L, rd, ir_conv(L->b, IR_TRUNC, IR_I32, v));
    return A32_NEXT;
}

int a32_clrex(A32Lift *L) {
    a32_wr_flag(L, AARCH64_SLOT_EXCL_SIZE, a32_c32(L, 0));
    return A32_NEXT;
}

// DSB and ISB complete what the guest named as changed code (IrGuest.code_sync_offset: in
// AArch32 the cacheflush call names it) and leave the block when there is any, as AArch64's do.
int a32_barrier(A32Lift *L, int sync) {
    if (!sync) return A32_NEXT;
    IrValue named = ir_cmp(B, IR_NE, ir_get(B, IR_I64, AARCH64_SLOT_SYNC_HI), c64(L, 0));
    if (L->cond != IR_NONE) named = bin(L, IR_AND, named, L->cond);
    ir_exit_if(B, named, IR_TRAP_NONE, L->next_key);
    return A32_NEXT;
}

static IrValue counter(A32Lift *L, unsigned which) {
    return ir_call(B, aarch32_ir_helpers[AARCH32_HELPER_COUNTER], IR_I64, c64(L, which), c64(L, 0), c64(L, 0));
}

int a32_mrrc(A32Lift *L, unsigned opc1, unsigned crm, unsigned rt, unsigned rt2) {
    if (opc1 != 1 || crm != 14 || rt == 15 || rt2 == 15 || rt == rt2) return a32_undefined(L);
    wr_pair(L, rt, rt2, counter(L, 0)); // CNTVCT
    return A32_NEXT;
}

int a32_cp15(A32Lift *L, int read, unsigned rt, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2) {
    if (opc1 == 0 && crn == 13 && crm == 0 && (opc2 == 2 || opc2 == 3) && rt != 15) {
        uint32_t slot = opc2 == 2 ? AARCH64_SLOT_TPIDR : AARCH64_SLOT_TPIDRRO;
        if (read) {
            a32_wr_reg(L, rt, tr32(L, ir_get(B, IR_I64, slot)));
            return A32_NEXT;
        }
        if (opc2 == 2) { // TPIDRURW is the low half of TPIDR_EL0; TPIDRURO is read-only here
            wr_slot(L, AARCH64_SLOT_TPIDR, IR_I64, zx64(L, a32_rd(L, rt)));
            return A32_NEXT;
        }
    }
    if (read && opc1 == 0 && crn == 14 && crm == 0 && opc2 == 0 && rt != 15) { // CNTFRQ
        a32_wr_reg(L, rt, tr32(L, counter(L, 1)));
        return A32_NEXT;
    }
    // The CP15 barriers (CP15DMB, CP15DSB, CP15ISB), which arm64 Linux lets a compat task use.
    if (!read && opc1 == 0 && crn == 7 && ((crm == 10 && (opc2 == 4 || opc2 == 5)) || (crm == 5 && opc2 == 4)))
        return a32_barrier(L, !(crm == 10 && opc2 == 5));
    return a32_undefined(L);
}

// ---- The block -------------------------------------------------------------------------------------

static unsigned it_advance(unsigned it) { return (it & 7u) == 0 ? 0u : (it & 0xe0u) | ((it << 1) & 0x1fu); }

static int thumb32_prefix(uint32_t hw) { return (hw >> 11) >= 0x1du; }

int aarch32_lift_block(IrBlock *b, uint64_t pc, const AArch64LiftSource *src, const AArch64LiftOptions *options) {
    unsigned max_insns = (options && options->max_insns) ? options->max_insns : AARCH64_LIFT_MAX_INSNS;
    int no_opt = options ? options->no_optimize : 0;
    int thumb = aarch32_key_thumb(pc);
    unsigned it = thumb ? aarch32_key_itstate(pc) : 0;
    uint32_t addr = thumb ? aarch32_key_address(pc) : (uint32_t)pc;

    ir_block_reset(b, pc);
    b->compat = 1;
    // Every address this front end derives from the PC is an IR_CONST_PC constant (a32_code_address)
    // or a key the block holds relative to its own: a branch's target, a return address.
    b->relocatable = 1;
    b->nranges = 1;
    b->ranges[0].pc = addr;
    b->ranges[0].len = 0;

    for (unsigned count = 0; count < max_insns; ++count) {
        uint64_t key = aarch32_key(addr, thumb, it);
        // An A32 key with bit 1 set (BX to such an address) is a PC alignment fault: Linux's
        // SIGBUS (BUS_ADRALN) at that address, as qemu-arm gives. One with ITSTATE, or a key past
        // ITSTATE's bits, has no instruction.
        if (!thumb && (addr & 3u) && !(pc >> 32)) {
            ir_begin_insn(b, key);
            ir_term_trap(b, IR_TRAP_GENERAL, key, 0);
            break;
        }
        if ((pc >> 32 && !thumb) || (pc >> 40)) {
            ir_begin_insn(b, key);
            ir_term_trap(b, IR_TRAP_ILLEGAL, key, 0);
            break;
        }
        unsigned char raw[4];
        unsigned size = thumb ? 2u : 4u;
        size_t got = src->fetch(src->ctx, addr, raw, size);
        if (got == size && thumb) {
            uint32_t hw = (uint32_t)raw[0] | (uint32_t)raw[1] << 8;
            if (thumb32_prefix(hw)) {
                size = 4;
                got += src->fetch(src->ctx, addr + 2u, raw + 2, 2);
            }
        }
        if (got < size) {
            if (count == 0) {
                ir_begin_insn(b, key);
                ir_term_trap(b, IR_TRAP_FETCH, key, (uint64_t)addr + got);
            } else {
                ir_term_jump(b, key);
            }
            break;
        }
        uint32_t ri = b->nranges - 1u;
        if (addr == b->ranges[ri].pc + b->ranges[ri].len) {
            b->ranges[ri].len += size;
        } else if (b->nranges < IR_BLOCK_RANGES) {
            b->ranges[b->nranges].pc = addr;
            b->ranges[b->nranges].len = size;
            b->nranges++;
        } else {
            ir_term_jump(b, key);
            break;
        }
        ir_begin_insn(b, key);

        A32Lift L = {.b = b, .addr = addr, .size = size, .thumb = thumb, .it = it, .key = key, .cond = IR_NONE};
        L.next_it = thumb ? it_advance(it) : 0;
        L.next_key = aarch32_key(addr + size, thumb, L.next_it);
        int res;
        if (!thumb) {
            uint32_t insn;
            memcpy(&insn, raw, 4);
            L.word = insn;
            res = a32_lift_arm(&L, insn);
        } else {
            uint32_t hw1 = (uint32_t)raw[0] | (uint32_t)raw[1] << 8;
            if (it) a32_set_cond(&L, it >> 4);
            if (size == 2) {
                L.word = hw1;
                res = a32_lift_thumb16(&L, hw1);
            } else {
                uint32_t hw2 = (uint32_t)raw[2] | (uint32_t)raw[3] << 8;
                L.word = hw1 << 16 | hw2;
                res = a32_lift_thumb32(&L, hw1, hw2);
            }
        }
        if (res == A32_ENDED) break;
        addr += size;
        it = L.next_it; // an IT instruction set it
        if (count + 1 == max_insns || (addr & (AARCH64_LIFT_PAGE - 1u)) == 0 ||
            ir_cut_at(options ? options->cuts : NULL, aarch32_key(addr, thumb, it))) {
            ir_term_jump(b, aarch32_key(addr, thumb, it));
            break;
        }
    }

    b->len = b->ranges[0].len;
    if (b->term.kind == IR_TERM_NONE) ir_term_jump(b, aarch32_key(addr, thumb, it));
    if (!no_opt && !b->oom) ir_optimize(b);
    return b->oom ? -1 : 0;
}

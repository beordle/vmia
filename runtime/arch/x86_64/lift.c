// The x86-64 front end of the IR (lift.h): the block, operands, the flags, and the integer,
// control-flow and string instructions. SSE is lift_sse.c's, the x87 lift_x87.c's.
//
// Every instruction keeps the precise-state order of ir.h by construction: its loads, stores and
// EXIT_IFs are emitted as it reads and writes memory, and what it writes to the state waits in
// Lift.pending until it ends (end_insn), so that a fault at any of its exit points leaves the state
// as it was before it. An instruction stores at most once, after its loads (RMW instructions read,
// then store; MOVS loads, then stores).

#include "lift_internal.h"
#include "../../abi/x86_64/user_desc.h"
#include "bcd.h"
#include "compat.h"
#include "insn_isa.h"
#include "avx.h"
#include "sse.h"
#include "x87.h"

#include <string.h>

// ---- The state, through the instruction's pending writes and what the block knows ---------------

IrValue lift_const(Lift *l, IrType ty, uint64_t v) { return ir_const(l->b, ty, v); }

static void remember(Lift *l, uint32_t slot, IrValue v) {
    for (unsigned i = 0; i < l->nknown; ++i)
        if (l->known[i].slot == slot) {
            l->known[i].v = v;
            return;
        }
    if (l->nknown == LIFT_KNOWN) l->nknown = 0; // forget everything: only costs GETs
    l->known[l->nknown].slot = slot;
    l->known[l->nknown++].v = v;
}

IrValue lift_get(Lift *l, IrType ty, uint32_t slot) {
    for (unsigned i = l->npending; i-- > 0;)
        if (l->pending[i].slot == slot && ir_value_type(l->b, l->pending[i].v) == ty) return l->pending[i].v;
    for (unsigned i = 0; i < l->nknown; ++i)
        if (l->known[i].slot == slot && ir_value_type(l->b, l->known[i].v) == ty) return l->known[i].v;
    IrValue v = ir_get(l->b, ty, slot);
    if (v != IR_NONE) remember(l, slot, v);
    return v;
}

void lift_put(Lift *l, uint32_t slot, IrValue v) {
    for (unsigned i = 0; i < l->npending; ++i)
        if (l->pending[i].slot == slot) {
            l->pending[i].v = v;
            return;
        }
    if (l->npending == LIFT_PENDING) {
        l->b->oom = 1; // no instruction writes this many slots
        return;
    }
    l->pending[l->npending].slot = slot;
    l->pending[l->npending++].v = v;
}

// Whether the slot has v already.
static int is_known(const Lift *l, uint32_t slot, IrValue v) {
    for (unsigned i = 0; i < l->nknown; ++i)
        if (l->known[i].slot == slot) return l->known[i].v == v;
    return 0;
}

static void flush(Lift *l) {
    for (unsigned i = 0; i < l->npending; ++i) {
        if (is_known(l, l->pending[i].slot, l->pending[i].v)) continue;
        ir_put(l->b, l->pending[i].slot, l->pending[i].v);
        remember(l, l->pending[i].slot, l->pending[i].v);
    }
    l->npending = 0;
}

void lift_sync(Lift *l) {
    flush(l);
    l->nknown = 0;
    lift_x87_learnt(l);
    l->x87.on = 0;
    l->synced = 1;
}

void lift_flush(Lift *l) { flush(l); }

void lift_forget(Lift *l, uint32_t slot) {
    for (unsigned i = 0; i < l->nknown; ++i)
        if (l->known[i].slot == slot) {
            l->known[i] = l->known[--l->nknown];
            return;
        }
}

static IrValue C(Lift *l, IrType ty, uint64_t v) { return ir_const(l->b, ty, v); }
static IrValue C64(Lift *l, uint64_t v) { return ir_const(l->b, IR_I64, v); }
static IrValue PC64(Lift *l, uint64_t v) { return ir_const_pc(l->b, IR_I64, v); }
static IrValue PC32(Lift *l, uint32_t v) { return ir_const_pc(l->b, IR_I32, v); }
static IrValue C32(Lift *l, uint64_t v) { return ir_const(l->b, IR_I32, v); }
static IrType T(Lift *l, IrValue v) { return ir_value_type(l->b, v); }
static IrValue bin(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_bin(l->b, op, x, y); }
static IrValue cmp(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_cmp(l->b, op, x, y); }
static IrValue sel(Lift *l, IrValue c, IrValue x, IrValue y) { return ir_select(l->b, c, x, y); }

IrValue lift_zext(Lift *l, IrValue v, IrType to) {
    IrType from = T(l, v);
    if (from == to) return v;
    return ir_conv(l->b, ir_type_bytes(to) > ir_type_bytes(from) ? IR_ZEXT : IR_TRUNC, to, v);
}

IrValue lift_sext(Lift *l, IrValue v, IrType to) {
    IrType from = T(l, v);
    if (from == to) return v;
    return ir_conv(l->b, ir_type_bytes(to) > ir_type_bytes(from) ? IR_SEXT : IR_TRUNC, to, v);
}

static unsigned bits_of(Lift *l, IrValue v) { return 8 * ir_type_bytes(T(l, v)); }

// ---- Traps ---------------------------------------------------------------------------------

static void trap(Lift *l, IrTrapKind kind, uint64_t pc, uint64_t info) {
    l->npending = 0; // the instruction writes nothing
    ir_term_trap(l->b, kind, pc, info);
    l->ended = 1;
}

void lift_unimplemented(Lift *l) { trap(l, IR_TRAP_UNIMPLEMENTED, l->pc, 0); }
void lift_illegal(Lift *l) { trap(l, IR_TRAP_ILLEGAL, l->pc, 0); }
void lift_general(Lift *l) { trap(l, IR_TRAP_GENERAL, l->pc, 0); }

// ---- Registers and operands ----------------------------------------------------------------

static uint32_t gpr(unsigned r) { return X86_SLOT_GPR(r); }

IrValue lift_read_reg(Lift *l, unsigned reg, unsigned size) {
    if (reg >= 16) {
        IrValue v = lift_get(l, IR_I64, gpr(reg - 16));
        return lift_zext(l, bin(l, IR_SHR, v, C64(l, 8)), IR_I8);
    }
    return lift_zext(l, lift_get(l, IR_I64, gpr(reg)), lift_type(size));
}

void lift_write_reg(Lift *l, unsigned reg, unsigned size, IrValue v) {
    if (size == 8 || size == 4) {
        lift_put(l, gpr(reg), lift_zext(l, v, IR_I64));
        return;
    }
    unsigned r = reg >= 16 ? reg - 16 : reg, shift = reg >= 16 ? 8 : 0;
    uint64_t mask = (size == 1 ? UINT64_C(0xff) : UINT64_C(0xffff)) << shift;
    IrValue old = lift_get(l, IR_I64, gpr(r));
    IrValue part = bin(l, IR_SHL, lift_zext(l, v, IR_I64), C64(l, shift));
    lift_put(l, gpr(r), bin(l, IR_OR, bin(l, IR_AND, old, C64(l, ~mask)), part));
}

// A register number of an operand of `size` bytes: without a REX prefix, byte registers 4 to 7
// are AH, CH, DH and BH.
static unsigned sized_reg(const Lift *l, unsigned n, unsigned size) {
    return size == 1 && !l->d.has_rex && n >= 4 && n < 8 ? 16 + (n - 4) : n;
}

unsigned lift_modrm_reg(const Lift *l) { return ((l->d.modrm >> 3) & 7u) | ((l->d.ext & 4u) << 1); }
static unsigned modrm_rm(const Lift *l) { return (l->d.modrm & 7u) | ((l->d.ext & 1u) << 3); }
static unsigned modrm_op(const Lift *l) { return (l->d.modrm >> 3) & 7u; }
static int modrm_is_reg(const Lift *l) { return (l->d.modrm >> 6) == 3; }

static uint64_t field(const Lift *l, size_t pos, unsigned size) {
    uint64_t v = 0;
    for (unsigned i = 0; i < size; ++i) v |= (uint64_t)l->code[pos + i] << (8 * i);
    return v;
}

static uint64_t sext_bytes(uint64_t v, unsigned size) {
    if (!size || size >= 8) return v; // no bytes to extend, or all of them
    uint64_t sign = UINT64_C(1) << (8 * size - 1);
    v &= (sign << 1) - 1;
    return (v ^ sign) - sign;
}

// The immediate, sign-extended to 64 bits.
static uint64_t imm(const Lift *l) { return sext_bytes(field(l, l->d.imm_pos, l->d.imm_size), l->d.imm_size); }

static IrValue segment(Lift *l, IrValue a) {
    if (l->d.has_fs) return bin(l, IR_ADD, a, lift_get(l, IR_I64, X86_SLOT_FS_BASE));
    if (l->d.has_gs) return bin(l, IR_ADD, a, lift_get(l, IR_I64, X86_SLOT_GS_BASE));
    return a;
}

static IrValue address_size(Lift *l, IrValue a) {
    return l->asz == 4 ? lift_zext(l, lift_zext(l, a, IR_I32), IR_I64) : a;
}

// ModRM's memory operand's effective address, with the segment's base unless `lea`.
static IrValue effective_address(Lift *l, int lea) {
    const X86Decoded *d = &l->d;
    uint64_t disp = d->disp_size ? sext_bytes(field(l, d->disp_pos, d->disp_size), d->disp_size) : 0;
    IrValue a;
    if (d->is_rip_rel) {
        a = PC64(l, l->next + disp);
    } else if (l->asz == 4) {
        unsigned mod = d->modrm >> 6;
        int base = -1, index = -1, scale = 0;
        if (d->has_sib) {
            unsigned b = (d->sib & 7u) | ((d->ext & 1u) << 3), x = ((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2);
            if (!((d->sib & 7u) == 5 && mod == 0)) base = (int)b;
            if (x != 4) index = (int)x;
            scale = d->sib >> 6;
        } else {
            unsigned rm = (unsigned)modrm_rm(l);
            if (!(l->compat && mod == 0 && (d->modrm & 7u) == 5u)) base = (int)rm;
        }
        a = C32(l, (uint32_t)disp);
        if (base >= 0) a = bin(l, IR_ADD, lift_read_reg(l, (unsigned)base, 4), a);
        if (index >= 0) {
            IrValue x = lift_read_reg(l, (unsigned)index, 4);
            if (scale) x = bin(l, IR_SHL, x, C32(l, (uint64_t)scale));
            a = bin(l, IR_ADD, a, x);
        }
        a = lift_zext(l, a, IR_I64);
        return lea ? a : segment(l, a);
    } else {
        unsigned mod = d->modrm >> 6;
        int base = -1, index = -1, scale = 0;
        if (d->has_sib) {
            unsigned b = (d->sib & 7u) | ((d->ext & 1u) << 3), x = ((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2);
            if (!((d->sib & 7u) == 5 && mod == 0)) base = (int)b;
            if (x != 4) index = (int)x;
            scale = d->sib >> 6;
        } else {
            unsigned rm = (unsigned)modrm_rm(l);
            if (!(l->compat && mod == 0 && (d->modrm & 7u) == 5u)) base = (int)rm;
        }
        a = C64(l, disp);
        if (base >= 0) a = bin(l, IR_ADD, lift_get(l, IR_I64, gpr((unsigned)base)), a);
        if (index >= 0) {
            IrValue x = lift_get(l, IR_I64, gpr((unsigned)index));
            if (scale) x = bin(l, IR_SHL, x, C64(l, (uint64_t)scale));
            a = bin(l, IR_ADD, a, x);
        }
    }
    a = address_size(l, a);
    return lea ? a : segment(l, a);
}

// Whether ModRM's memory operand is in SS (its base is RSP or RBP, and no FS or GS): a
// non-canonical address there is #SS (SIGBUS), elsewhere #GP (SIGSEGV). VSIB's too (gathers).
unsigned lift_stack_segment(const Lift *l) {
    const X86Decoded *d = &l->d;
    if (d->has_fs || d->has_gs) return IR_MEM_TLS;
    if (d->is_rip_rel) return 0;
    unsigned mod = d->modrm >> 6, base;
    if (d->has_sib) {
        if ((d->sib & 7u) == 5 && mod == 0) return 0;
        base = (d->sib & 7u) | ((d->ext & 1u) << 3);
    } else {
        base = modrm_rm(l);
    }
    return base == X86_RSP || base == X86_RBP ? IR_MEM_STACK : 0;
}

LiftOperand lift_rm(Lift *l, unsigned size) {
    LiftOperand o = {0, 0, IR_NONE, size, 0};
    if (modrm_is_reg(l)) {
        o.reg = sized_reg(l, modrm_rm(l), size);
    } else {
        o.mem = 1;
        o.addr = effective_address(l, 0);
        o.flags = lift_stack_segment(l);
    }
    return o;
}

static LiftOperand reg_operand(const Lift *l, unsigned n, unsigned size) {
    LiftOperand o = {0, sized_reg(l, n, size), IR_NONE, size, 0};
    return o;
}

IrValue lift_load(Lift *l, IrType ty, IrValue addr, unsigned flags) { return ir_load(l->b, ty, addr, flags); }
void lift_store(Lift *l, IrValue addr, IrValue v) { ir_store(l->b, addr, v, 0); }

IrValue lift_read(Lift *l, const LiftOperand *o) {
    return o->mem ? lift_load(l, lift_type(o->size), o->addr, o->flags) : lift_read_reg(l, o->reg, o->size);
}

// The instruction goes on to write at `addr`: to the CPU what it read there was a write as well, as the
// error code of its page fault says.
static void reads_update(Lift *l, IrValue addr) {
    for (uint32_t i = l->b->nops; i-- > 0 && l->b->ops[i].insn == l->b->ninsns - 1;)
        if (l->b->ops[i].op == IR_LOAD && l->b->ops[i].a == addr) l->b->ops[i].aux |= IR_MEM_UPDATE;
}

static void store_update(Lift *l, IrValue addr, IrValue v, unsigned flags) {
    reads_update(l, addr);
    ir_store(l->b, addr, v, flags);
}

void lift_write(Lift *l, const LiftOperand *o, IrValue v) {
    if (o->mem) store_update(l, o->addr, v, o->flags);
    else lift_write_reg(l, o->reg, o->size, v);
}

// ---- Flags ---------------------------------------------------------------------------------

static IrValue flag(Lift *l, uint32_t slot) { return lift_get(l, IR_I32, slot); }
static void set_flag(Lift *l, uint32_t slot, IrValue v) { lift_put(l, slot, v); }
static IrValue to_i32(Lift *l, IrValue v) { return lift_zext(l, v, IR_I32); }
static IrValue not1(Lift *l, IrValue v) { return bin(l, IR_XOR, v, C32(l, 1)); }

static IrValue bit(Lift *l, IrValue v, unsigned n) {
    return to_i32(l, bin(l, IR_AND, bin(l, IR_SHR, v, C(l, T(l, v), n)), C(l, T(l, v), 1)));
}
static IrValue msb(Lift *l, IrValue v) { return bit(l, v, bits_of(l, v) - 1); }

// FLAG_R, FLAG_A, FLAG_B or FLAG_Z.
static IrValue flag_value(Lift *l, uint32_t slot) { return lift_get(l, IR_I64, slot); }
static IrValue extended(Lift *l, IrValue v) { return lift_sext(l, v, IR_I64); }
enum { FLAG_VALUES = 4 };
static const uint32_t flag_slots[FLAG_VALUES] = {X86_SLOT_FLAG_Z, X86_SLOT_FLAG_R, X86_SLOT_FLAG_A, X86_SLOT_FLAG_B};

static uint64_t sign(IrType ty) { return UINT64_C(1) << (8 * ir_type_bytes(ty) - 1); }

// ZF, SF and PF of r.
static IrValue flags_szp(Lift *l, IrValue r) {
    IrValue v = extended(l, r);
    lift_put(l, X86_SLOT_FLAG_Z, v);
    lift_put(l, X86_SLOT_FLAG_R, v);
    return v;
}

// OF where a and FLAG_R differ in sign, with AF undefined: OF's rule with b = r.
static void flags_overflow(Lift *l, IrValue a) {
    lift_put(l, X86_SLOT_FLAG_A, a);
    lift_put(l, X86_SLOT_FLAG_B, flag_value(l, X86_SLOT_FLAG_R));
}

// OF from an i32 0 or 1, and no other flag.
static void flags_only_overflow(Lift *l, IrValue of) {
    IrValue r = flag_value(l, X86_SLOT_FLAG_R);
    IrValue carries = bin(l, IR_XOR, bin(l, IR_XOR, flag_value(l, X86_SLOT_FLAG_A), flag_value(l, X86_SLOT_FLAG_B)), r);
    lift_put(l, X86_SLOT_FLAG_A, bin(l, IR_XOR, r, bin(l, IR_SHL, lift_zext(l, of, IR_I64), C64(l, 63))));
    lift_put(l, X86_SLOT_FLAG_B, bin(l, IR_OR, bin(l, IR_AND, r, C64(l, sign(IR_I64))),
                                     bin(l, IR_AND, carries, C64(l, X86_FLAG_AF))));
}

// r = a + b (+ carry, an i32, or IR_NONE); CF is `cf`, or the sum's when it is IR_NONE.
static void flags_add(Lift *l, IrValue a, IrValue b, IrValue r, IrValue carry, IrValue cf) {
    if (cf == IR_NONE) {
        cf = cmp(l, IR_LTU, r, a);
        if (carry != IR_NONE) cf = sel(l, carry, cmp(l, IR_LEU, r, a), cf);
    }
    IrType t = T(l, b);
    set_flag(l, X86_SLOT_CF, cf);
    lift_put(l, X86_SLOT_FLAG_A, extended(l, a));
    lift_put(l, X86_SLOT_FLAG_B, extended(l, bin(l, IR_XOR, b, C(l, t, sign(t)))));
    flags_szp(l, r);
}

static void remember_compared(Lift *l, IrValue p, IrValue q, IrValue r, IrValue a, IrValue b, IrValue cf) {
    l->compared.p = p, l->compared.q = q;
    l->compared.r = r, l->compared.a = a, l->compared.b = b, l->compared.cf = cf;
    l->compared.set = 1;
}

// r = a - b (- borrow); CF as flags_add's. With a CF of the caller's (DEC keeps the one there was),
// the unsigned conditions are not a comparison of a and b: no CF is remembered for them.
static void flags_sub(Lift *l, IrValue a, IrValue b, IrValue r, IrValue borrow, IrValue cf) {
    int own_cf = cf == IR_NONE;
    if (cf == IR_NONE) {
        cf = cmp(l, IR_LTU, a, b);
        if (borrow != IR_NONE) cf = sel(l, borrow, cmp(l, IR_LEU, a, b), cf);
    }
    IrValue ra = extended(l, a), rb = extended(l, b);
    set_flag(l, X86_SLOT_CF, cf);
    lift_put(l, X86_SLOT_FLAG_A, ra);
    lift_put(l, X86_SLOT_FLAG_B, rb);
    IrValue rr = flags_szp(l, r);
    if (borrow == IR_NONE) remember_compared(l, a, b, rr, ra, rb, own_cf ? cf : IR_NONE);
}

// AND, OR, XOR, TEST: the flags of r - 0, but AF, which is undefined and left 0.
void lift_flags_logic(Lift *l, IrValue r, IrValue cf) {
    IrValue rr = flags_szp(l, r), zero = C64(l, 0);
    set_flag(l, X86_SLOT_CF, cf);
    lift_put(l, X86_SLOT_FLAG_A, rr);
    lift_put(l, X86_SLOT_FLAG_B, zero);
    remember_compared(l, r, C(l, T(l, r), 0), rr, rr, zero, cf);
}
static void flags_logic(Lift *l, IrValue r) { lift_flags_logic(l, r, C32(l, 0)); }

void lift_flag_z(Lift *l, IrValue zf) { lift_put(l, X86_SLOT_FLAG_Z, lift_zext(l, not1(l, zf), IR_I64)); }

// The value a flag's slot was extended from, whose zero, sign and low byte are its own.
static IrValue narrowed(const Lift *l, IrValue v) {
    const IrOp *o = &l->b->ops[v];
    return o->op == IR_SEXT ? o->a : v;
}

static IrValue zero_of(Lift *l, IrValue v) { return C(l, T(l, v), 0); }
static IrValue flag_zf(Lift *l) {
    IrValue v = narrowed(l, flag_value(l, X86_SLOT_FLAG_Z));
    return cmp(l, IR_EQ, v, zero_of(l, v));
}
static IrValue flag_sf(Lift *l) {
    IrValue v = narrowed(l, flag_value(l, X86_SLOT_FLAG_R));
    return cmp(l, IR_LTS, v, zero_of(l, v));
}
static IrValue flag_pf(Lift *l) { return ir_un(l->b, IR_PARITY8, narrowed(l, flag_value(l, X86_SLOT_FLAG_R))); }
// OF in bit 63.
static IrValue overflow_value(Lift *l) {
    IrValue a = flag_value(l, X86_SLOT_FLAG_A);
    return bin(l, IR_AND, bin(l, IR_XOR, a, flag_value(l, X86_SLOT_FLAG_R)), bin(l, IR_XOR, a, flag_value(l, X86_SLOT_FLAG_B)));
}

IrValue lift_condition(Lift *l, unsigned cc) {
    IrValue v;
    unsigned kind = cc >> 1;
    IrValue p = l->compared.p, q = l->compared.q;
    int compared = l->compared.set && (kind == 3 || kind >= 6) && flag_value(l, X86_SLOT_FLAG_R) == l->compared.r &&
                   (kind == 3 ? flag(l, X86_SLOT_CF) == l->compared.cf && flag_value(l, X86_SLOT_FLAG_Z) == l->compared.r
                              : flag_value(l, X86_SLOT_FLAG_A) == l->compared.a &&
                                    flag_value(l, X86_SLOT_FLAG_B) == l->compared.b &&
                                    (kind == 6 || flag_value(l, X86_SLOT_FLAG_Z) == l->compared.r));
    switch (kind) {
    case 0: v = msb(l, overflow_value(l)); break;
    case 1: v = flag(l, X86_SLOT_CF); break;
    case 2: v = flag_zf(l); break;
    case 3: v = compared ? cmp(l, IR_LEU, p, q) : bin(l, IR_OR, flag(l, X86_SLOT_CF), flag_zf(l)); break;
    case 4: v = flag_sf(l); break;
    case 5: v = flag_pf(l); break;
    default: // SF and OF differ: the difference without its overflow is negative
        v = compared ? cmp(l, kind == 6 ? IR_LTS : IR_LES, p, q)
                     : msb(l, bin(l, IR_XOR, flag_value(l, X86_SLOT_FLAG_R), overflow_value(l)));
        if (kind == 7 && !compared) v = bin(l, IR_OR, flag_zf(l), v);
        break;
    }
    return cc & 1 ? not1(l, v) : v;
}

// CF, PF, AF, ZF, SF and OF as RFLAGS' bits.
IrValue lift_flags_bits(Lift *l) {
    IrValue r = flag_value(l, X86_SLOT_FLAG_R), a = flag_value(l, X86_SLOT_FLAG_A), b = flag_value(l, X86_SLOT_FLAG_B);
    IrValue v = bin(l, IR_AND, bin(l, IR_XOR, bin(l, IR_XOR, a, b), r), C64(l, X86_FLAG_AF));
    const struct {
        IrValue f;
        unsigned bit;
    } bits[] = {{flag(l, X86_SLOT_CF), 0}, {flag_pf(l), 2}, {flag_zf(l), 6}, {flag_sf(l), 7}, {msb(l, overflow_value(l)), 11}};
    for (unsigned i = 0; i < sizeof bits / sizeof bits[0]; ++i)
        v = bin(l, IR_OR, v, bin(l, IR_SHL, lift_zext(l, bits[i].f, IR_I64), C64(l, bits[i].bit)));
    return v;
}

// RFLAGS as the guest sees it.
static IrValue rflags(Lift *l) {
    IrValue v = bin(l, IR_OR, lift_get(l, IR_I64, X86_SLOT_RFLAGS_REST), lift_flags_bits(l));
    return bin(l, IR_OR, v, bin(l, IR_SHL, lift_zext(l, flag(l, X86_SLOT_DF), IR_I64), C64(l, 10)));
}

void lift_set_flags_bits(Lift *l, IrValue packed) {
    IrValue only[] = {bin(l, IR_AND, packed, C64(l, X86_FLAG_SF)), bin(l, IR_AND, packed, C64(l, X86_FLAG_OF)),
                      bin(l, IR_AND, packed, C64(l, X86_FLAG_AF))};
    IrValue r = bin(l, IR_OR, bin(l, IR_SHL, only[0], C64(l, 56)), bin(l, IR_ANDN, packed, C64(l, X86_FLAG_PF)));
    set_flag(l, X86_SLOT_CF, bit(l, packed, 0));
    lift_put(l, X86_SLOT_FLAG_Z, bin(l, IR_ANDN, packed, C64(l, X86_FLAG_ZF)));
    lift_put(l, X86_SLOT_FLAG_R, r);
    lift_put(l, X86_SLOT_FLAG_A, bin(l, IR_XOR, r, bin(l, IR_SHL, only[1], C64(l, 52))));
    lift_put(l, X86_SLOT_FLAG_B, bin(l, IR_OR, bin(l, IR_AND, r, C64(l, sign(IR_I64))), only[2]));
}

// ---- Stack ---------------------------------------------------------------------------------

static void push(Lift *l, IrValue v) {
    unsigned size = ir_type_bytes(T(l, v));
    IrValue sp = bin(l, IR_SUB, lift_get(l, IR_I64, gpr(X86_RSP)), C64(l, size));
    ir_store(l->b, sp, v, IR_MEM_STACK);
    lift_put(l, gpr(X86_RSP), sp);
}

static IrValue pop(Lift *l, unsigned size) {
    IrValue sp = lift_get(l, IR_I64, gpr(X86_RSP));
    IrValue v = lift_load(l, lift_type(size), sp, IR_MEM_STACK);
    lift_put(l, gpr(X86_RSP), bin(l, IR_ADD, sp, C64(l, size)));
    return v;
}

// The size of PUSH and POP: 8, or 2 with a 66 prefix.
static unsigned stack_size(const Lift *l) { return l->d.has_66 && !(l->d.ext & 8u) ? 2 : 8; }

// ---- Arithmetic ----------------------------------------------------------------------------

// Writes r to the destination whose value was a: under LOCK, a compare-and-swap that runs the
// instruction again when another writer came between (an exit before anything is put).
static void rmw_write(Lift *l, const LiftOperand *dst, IrValue a, IrValue r) {
    if (l->lock && dst->mem) {
        reads_update(l, dst->addr);
        IrValue got = ir_cmpxchg(l->b, dst->addr, a, r, dst->flags | IR_MEM_UPDATE);
        ir_exit_if(l->b, cmp(l, IR_NE, got, a), IR_TRAP_NONE, l->pc);
        return;
    }
    lift_write(l, dst, r);
}

static void alu(Lift *l, unsigned op, const LiftOperand *dst, IrValue b) {
    IrValue a = lift_read(l, dst), r;
    switch (op) {
    case 0: r = bin(l, IR_ADD, a, b); flags_add(l, a, b, r, IR_NONE, IR_NONE); break;
    case 1: r = bin(l, IR_OR, a, b); flags_logic(l, r); break;
    case 2: {
        IrValue c = flag(l, X86_SLOT_CF);
        r = bin(l, IR_ADD, bin(l, IR_ADD, a, b), lift_zext(l, c, T(l, a)));
        flags_add(l, a, b, r, c, IR_NONE);
        break;
    }
    case 3: {
        IrValue c = flag(l, X86_SLOT_CF);
        r = bin(l, IR_SUB, bin(l, IR_SUB, a, b), lift_zext(l, c, T(l, a)));
        flags_sub(l, a, b, r, c, IR_NONE);
        break;
    }
    case 4: r = bin(l, IR_AND, a, b); flags_logic(l, r); break;
    case 5: case 7: r = bin(l, IR_SUB, a, b); flags_sub(l, a, b, r, IR_NONE, IR_NONE); break;
    default: r = bin(l, IR_XOR, a, b); flags_logic(l, r); break;
    }
    if (op != 7) rmw_write(l, dst, a, r);
}

static void inc_dec(Lift *l, const LiftOperand *dst, int dec) {
    IrValue a = lift_read(l, dst), one = C(l, T(l, a), 1), cf = flag(l, X86_SLOT_CF);
    IrValue r = bin(l, dec ? IR_SUB : IR_ADD, a, one);
    if (dec) flags_sub(l, a, one, r, IR_NONE, cf);
    else flags_add(l, a, one, r, IR_NONE, cf);
    rmw_write(l, dst, a, r);
}

// The values of the flags but CF, and what puts them back where `kept` (an i32 0 or 1) holds: a
// shift by a count only known when it runs may change no flag.
static void flags_before(Lift *l, IrValue old[FLAG_VALUES]) {
    for (unsigned i = 0; i < FLAG_VALUES; ++i) old[i] = flag_value(l, flag_slots[i]);
}
static void flags_unless(Lift *l, IrValue kept, const IrValue old[FLAG_VALUES]) {
    for (unsigned i = 0; i < FLAG_VALUES; ++i) {
        IrValue v = flag_value(l, flag_slots[i]);
        if (v != old[i]) lift_put(l, flag_slots[i], sel(l, kept, old[i], v));
    }
}

// Shifts and rotates of group 2 (`op` is ModRM's reg) by `count` (an i8, not yet masked).
static const IrHelper rcl_helper, rcr_helper;

static void shift(Lift *l, unsigned op, const LiftOperand *dst, IrValue count) {
    unsigned bits = 8 * dst->size;
    IrType t = lift_type(dst->size);
    IrValue a = lift_read(l, dst);
    IrValue c = lift_zext(l, bin(l, IR_AND, count, C(l, IR_I8, bits == 64 ? 63 : 31)), IR_I64);
    IrValue zero = cmp(l, IR_EQ, c, C64(l, 0));
    IrValue r, cf = IR_NONE, of = IR_NONE;
    IrValue before = IR_NONE; // a shift's OF: this value and the result differ in sign
    if (op == 2 || op == 3) {
        IrValue info = bin(l, IR_OR, bin(l, IR_OR, c, C64(l, (uint64_t)dst->size << 16)),
                           bin(l, IR_SHL, lift_zext(l, flag(l, X86_SLOT_CF), IR_I64), C64(l, 8)));
        IrValue a64 = lift_zext(l, a, IR_I64);
        const IrHelper *h = op == 2 ? &rcl_helper : &rcr_helper;
        IrValue both = ir_call(l->b, h, IR_I64, a64, info, IR_NONE);
        IrValue info_cf = bin(l, IR_OR, info, C64(l, UINT64_C(1) << 32));
        cf = lift_zext(l, ir_call(l->b, h, IR_I64, a64, info_cf, IR_NONE), IR_I32);
        r = lift_zext(l, both, t);
        of = op == 2 ? bin(l, IR_XOR, msb(l, r), cf) : bin(l, IR_XOR, msb(l, a), flag(l, X86_SLOT_CF));
        // The rotation through CF by a count that is a multiple of the width plus one changes nothing.
    } else if (op == 0 || op == 1) {
        r = bin(l, op == 0 ? IR_ROL : IR_ROR, a, c);
        if (op == 0) {
            cf = bit(l, r, 0);
            of = bin(l, IR_XOR, msb(l, r), cf);
        } else {
            cf = msb(l, r);
            of = bin(l, IR_XOR, msb(l, r), bit(l, r, bits - 2));
        }
    } else {
        int arith = op == 7, left = op == 4 || op == 6;
        IrValue w = arith ? lift_sext(l, a, IR_I64) : lift_zext(l, a, IR_I64);
        IrValue cm1 = bin(l, IR_SUB, c, C64(l, 1));
        if (left) {
            IrValue r64 = bin(l, IR_SHL, w, c);
            r = lift_zext(l, r64, t);
            if (bits == 64) cf = bit(l, bin(l, IR_SHR, w, bin(l, IR_SUB, C64(l, 64), c)), 0);
            else cf = bit(l, r64, bits);
            before = extended(l, lift_zext(l, bin(l, IR_SHL, w, cm1), t)); // CF is its sign
        } else {
            r = lift_zext(l, bin(l, arith ? IR_SAR : IR_SHR, w, c), t);
            cf = bit(l, bin(l, arith ? IR_SAR : IR_SHR, w, cm1), 0);
            before = extended(l, arith ? r : a);
        }
    }
    // A masked count of 0 changes no flag.
    IrValue old[FLAG_VALUES];
    flags_before(l, old);
    set_flag(l, X86_SLOT_CF, sel(l, zero, flag(l, X86_SLOT_CF), cf));
    if (of != IR_NONE) { // a rotation: CF and OF alone
        flags_only_overflow(l, of);
    } else {
        flags_szp(l, r);
        flags_overflow(l, before);
    }
    flags_unless(l, zero, old);
    rmw_write(l, dst, a, r);
}

// RCL and RCR: a is the operand (zero-extended), info is count | CF << 8 | size << 16, and bit
// 32 of info asks for the CF after the rotation rather than the result.
static uint64_t rotate_through_carry(uint64_t a, uint64_t info, int left) {
    unsigned bits = 8 * (unsigned)((info >> 16) & 0xff), count = (unsigned)(info & 0xff);
    uint64_t cf = (info >> 8) & 1, mask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
    if (bits < 32) count %= bits + 1;
    a &= mask;
    for (unsigned i = 0; i < count; ++i) {
        if (left) {
            uint64_t out = (a >> (bits - 1)) & 1;
            a = ((a << 1) | cf) & mask;
            cf = out;
        } else {
            uint64_t out = a & 1;
            a = (a >> 1) | (cf << (bits - 1));
            cf = out;
        }
    }
    return (info >> 32) & 1 ? cf : a;
}
static uint64_t rcl_fn(void *state, uint64_t a, uint64_t info, uint64_t unused) {
    (void)state, (void)unused;
    return rotate_through_carry(a, info, 1);
}
static uint64_t rcr_fn(void *state, uint64_t a, uint64_t info, uint64_t unused) {
    (void)state, (void)unused;
    return rotate_through_carry(a, info, 0);
}
static const IrHelper rcl_helper = {"rcl", rcl_fn, 0, X86_HELPER_RCL, 1};
static const IrHelper rcr_helper = {"rcr", rcr_fn, 0, X86_HELPER_RCR, 1};

// SHLD (left) and SHRD of dst by count with bits from src.
static void double_shift(Lift *l, int left, IrValue count) {
    LiftOperand dst = lift_rm(l, l->osz);
    unsigned bits = 8 * l->osz;
    IrType t = lift_type(l->osz);
    IrValue a = lift_read(l, &dst), s = lift_read_reg(l, lift_modrm_reg(l), l->osz);
    IrValue c = lift_zext(l, bin(l, IR_AND, count, C(l, IR_I8, bits == 64 ? 63 : 31)), IR_I64);
    IrValue zero = cmp(l, IR_EQ, c, C64(l, 0));
    IrValue a64 = lift_zext(l, a, IR_I64), s64 = lift_zext(l, s, IR_I64), r, cf;
    if (bits == 64) {
        IrValue rc = bin(l, IR_SUB, C64(l, 64), c);
        if (left) {
            r = bin(l, IR_OR, bin(l, IR_SHL, a64, c), bin(l, IR_SHR, s64, rc));
            cf = bit(l, bin(l, IR_SHR, a64, rc), 0);
        } else {
            r = bin(l, IR_OR, bin(l, IR_SHR, a64, c), bin(l, IR_SHL, s64, rc));
            cf = bit(l, bin(l, IR_SHR, a64, bin(l, IR_SUB, c, C64(l, 1))), 0);
        }
    } else if (left) {
        IrValue x = bin(l, IR_OR, bin(l, IR_SHL, a64, C64(l, bits)), s64);
        r = lift_zext(l, bin(l, IR_SHR, bin(l, IR_SHL, x, c), C64(l, bits)), t);
        cf = bit(l, bin(l, IR_SHR, a64, bin(l, IR_SUB, C64(l, bits), c)), 0);
    } else {
        IrValue x = bin(l, IR_OR, bin(l, IR_SHL, s64, C64(l, bits)), a64);
        r = lift_zext(l, bin(l, IR_SHR, x, c), t);
        cf = bit(l, bin(l, IR_SHR, a64, bin(l, IR_SUB, c, C64(l, 1))), 0);
    }
    if (bits == 64) r = sel(l, zero, a64, r); // the IR's shifts take the count modulo 64
    r = lift_zext(l, r, t);
    IrValue old[FLAG_VALUES];
    flags_before(l, old);
    set_flag(l, X86_SLOT_CF, sel(l, zero, flag(l, X86_SLOT_CF), cf));
    flags_szp(l, r);
    flags_overflow(l, extended(l, a)); // OF: the sign changed
    flags_unless(l, zero, old);
    rmw_write(l, &dst, a, r);
}

// CF and OF as `over` (an i32 0 or 1). SF, ZF, AF and PF are undefined: SF, ZF and PF as a CPU of
// this family leaves them, from the product's low half.
static void flags_multiply(Lift *l, IrValue lo, IrValue over) {
    IrValue r = flags_szp(l, lo);
    set_flag(l, X86_SLOT_CF, over);
    flags_overflow(l, bin(l, IR_XOR, r, bin(l, IR_SHL, lift_zext(l, over, IR_I64), C64(l, 63))));
}

// MUL and IMUL of group 3: rDX:rAX (AX for bytes) = rAX * src.
static void widening_multiply(Lift *l, int is_signed, IrValue src) {
    unsigned size = ir_type_bytes(T(l, src)), bits = 8 * size;
    IrValue a = lift_read_reg(l, X86_RAX, size), lo, hi, over;
    if (size == 8) {
        lo = bin(l, IR_MUL, a, src);
        hi = bin(l, is_signed ? IR_SMULH : IR_UMULH, a, src);
        over = is_signed ? cmp(l, IR_NE, hi, bin(l, IR_SAR, lo, C64(l, 63))) : cmp(l, IR_NE, hi, C64(l, 0));
    } else {
        IrValue x = is_signed ? lift_sext(l, a, IR_I64) : lift_zext(l, a, IR_I64);
        IrValue y = is_signed ? lift_sext(l, src, IR_I64) : lift_zext(l, src, IR_I64);
        IrValue p = bin(l, IR_MUL, x, y);
        lo = lift_zext(l, p, lift_type(size));
        hi = lift_zext(l, bin(l, IR_SHR, p, C64(l, bits)), lift_type(size));
        IrValue back = is_signed ? lift_sext(l, lo, IR_I64) : lift_zext(l, lo, IR_I64);
        over = cmp(l, IR_NE, p, back);
    }
    if (size == 1) {
        lift_write_reg(l, X86_RAX, 2, bin(l, IR_OR, lift_zext(l, lo, IR_I16),
                                          bin(l, IR_SHL, lift_zext(l, hi, IR_I16), C(l, IR_I16, 8))));
    } else {
        lift_write_reg(l, X86_RAX, size, lo);
        lift_write_reg(l, X86_RDX, size, hi);
    }
    flags_multiply(l, lo, over);
}

// IMUL with a truncated result: dst = a * b.
static void truncating_multiply(Lift *l, unsigned reg, IrValue a, IrValue b) {
    unsigned size = ir_type_bytes(T(l, a));
    IrValue r, over;
    if (size == 8) {
        r = bin(l, IR_MUL, a, b);
        over = cmp(l, IR_NE, bin(l, IR_SMULH, a, b), bin(l, IR_SAR, r, C64(l, 63)));
    } else {
        IrValue p = bin(l, IR_MUL, lift_sext(l, a, IR_I64), lift_sext(l, b, IR_I64));
        r = lift_zext(l, p, T(l, a));
        over = cmp(l, IR_NE, p, lift_sext(l, r, IR_I64));
    }
    lift_write_reg(l, reg, size, r);
    flags_multiply(l, r, over);
}

static void divide(Lift *l, int is_signed, IrValue d) {
    unsigned size = ir_type_bytes(T(l, d)), bits = 8 * size;
    IrValue q, rem;
    if (size == 8) {
        IrValue hi = lift_read_reg(l, X86_RDX, 8), lo = lift_read_reg(l, X86_RAX, 8);
        ir_exit_if(l->b, ir_div2(l->b, is_signed ? IR_SDIV2_FAULTS : IR_UDIV2_FAULTS, hi, lo, d), IR_TRAP_DIVIDE, 0);
        q = ir_div2(l->b, is_signed ? IR_SDIV2 : IR_UDIV2, hi, lo, d);
        rem = ir_div2(l->b, is_signed ? IR_SREM2 : IR_UREM2, hi, lo, d);
    } else {
        IrValue n;
        if (size == 1) {
            n = lift_read_reg(l, X86_RAX, 2);
            n = is_signed ? lift_sext(l, n, IR_I64) : lift_zext(l, n, IR_I64);
        } else {
            IrValue hi = lift_zext(l, lift_read_reg(l, X86_RDX, size), IR_I64);
            IrValue lo = lift_zext(l, lift_read_reg(l, X86_RAX, size), IR_I64);
            n = bin(l, IR_OR, bin(l, IR_SHL, hi, C64(l, bits)), lo);
            if (is_signed && size < 4) n = lift_sext(l, lift_zext(l, n, lift_type(2 * size)), IR_I64);
        }
        IrValue d64 = is_signed ? lift_sext(l, d, IR_I64) : lift_zext(l, d, IR_I64);
        IrValue dz = cmp(l, IR_EQ, d64, C64(l, 0));
        IrValue q64 = bin(l, is_signed ? IR_SDIV : IR_UDIV, n, d64);
        IrValue r64 = bin(l, is_signed ? IR_SREM : IR_UREM, n, d64);
        IrValue qt = lift_zext(l, q64, lift_type(size));
        IrValue fits = is_signed ? cmp(l, IR_EQ, lift_sext(l, qt, IR_I64), q64) : cmp(l, IR_EQ, lift_zext(l, qt, IR_I64), q64);
        ir_exit_if(l->b, bin(l, IR_OR, dz, not1(l, fits)), IR_TRAP_DIVIDE, 0);
        q = qt;
        rem = lift_zext(l, r64, lift_type(size));
    }
    if (size == 1) {
        lift_write_reg(l, X86_RAX, 2, bin(l, IR_OR, lift_zext(l, q, IR_I16),
                                          bin(l, IR_SHL, lift_zext(l, rem, IR_I16), C(l, IR_I16, 8))));
    } else {
        lift_write_reg(l, X86_RAX, size, q);
        lift_write_reg(l, X86_RDX, size, rem);
    }
    // Every flag is undefined: left as they were.
}

// BT, BTS, BTR, BTC (op 0..3) of dst's bit `index` (an immediate when `imm_index`).
static void bit_test(Lift *l, unsigned op, IrValue index, int imm_index) {
    unsigned size = l->osz, bits = 8 * size;
    IrType t = lift_type(size);
    LiftOperand dst = {0, 0, IR_NONE, size, 0};
    if (modrm_is_reg(l)) {
        dst.reg = modrm_rm(l);
    } else {
        dst.mem = 1;
        if (imm_index) {
            dst.addr = effective_address(l, 0);
        } else {
            // A register's index reaches outside the operand, signed. Its displacement belongs to
            // the offset, which an address size of 32 bits cuts before FS/GS's 64-bit base is
            // added (x86_insn_operand_address); 32-bit code wraps the whole linear address.
            IrValue off = bin(l, IR_SAR, lift_sext(l, index, IR_I64), C64(l, size == 8 ? 6 : size == 4 ? 5 : 4));
            IrValue offset = address_size(l, bin(l, IR_ADD, effective_address(l, 1), bin(l, IR_MUL, off, C64(l, size))));
            dst.addr = l->compat ? address_size(l, segment(l, offset)) : segment(l, offset);
        }
    }
    IrValue n = bin(l, IR_AND, lift_zext(l, index, t), C(l, t, bits - 1));
    IrValue a = lift_read(l, &dst);
    IrValue m = bin(l, IR_SHL, C(l, t, 1), n);
    set_flag(l, X86_SLOT_CF, to_i32(l, cmp(l, IR_NE, bin(l, IR_AND, a, m), C(l, t, 0))));
    if (op == 0) return;
    IrValue r = op == 1 ? bin(l, IR_OR, a, m) : op == 2 ? bin(l, IR_AND, a, ir_un(l->b, IR_NOT, m)) : bin(l, IR_XOR, a, m);
    rmw_write(l, &dst, a, r);
}

// ---- Strings ---------------------------------------------------------------------------------

static IrValue string_step(Lift *l, unsigned size) {
    return sel(l, flag(l, X86_SLOT_DF), C64(l, (uint64_t)0 - size), C64(l, size));
}

static IrValue string_reg(Lift *l, unsigned reg) { return address_size(l, lift_get(l, IR_I64, gpr(reg))); }

static void string_advance(Lift *l, unsigned reg, IrValue step) {
    IrValue v = bin(l, IR_ADD, lift_get(l, IR_I64, gpr(reg)), step);
    lift_write_reg(l, reg, l->asz, lift_zext(l, v, l->asz == 4 ? IR_I32 : IR_I64));
}

// One iteration of MOVS, CMPS, STOS, LODS, SCAS; with a REP prefix, the whole block is that
// iteration and a branch back to the instruction (lift.h).
static void string_op(Lift *l, uint8_t op) {
    unsigned size = op & 1 ? l->osz : 1;
    IrType t = lift_type(size);
    IrValue count = IR_NONE;
    if (l->rep) {
        count = string_reg(l, X86_RCX);
        ir_exit_if(l->b, cmp(l, IR_EQ, count, C64(l, 0)), IR_TRAP_NONE, l->next);
    }
    IrValue step = string_step(l, size);
    switch (op & ~1u) {
    case 0xa4: { // MOVS
        IrValue v = lift_load(l, t, segment(l, string_reg(l, X86_RSI)), 0);
        lift_store(l, string_reg(l, X86_RDI), v);
        string_advance(l, X86_RSI, step);
        string_advance(l, X86_RDI, step);
        break;
    }
    case 0xa6: { // CMPS
        IrValue a = lift_load(l, t, segment(l, string_reg(l, X86_RSI)), 0);
        IrValue b = lift_load(l, t, string_reg(l, X86_RDI), 0);
        flags_sub(l, a, b, bin(l, IR_SUB, a, b), IR_NONE, IR_NONE);
        string_advance(l, X86_RSI, step);
        string_advance(l, X86_RDI, step);
        break;
    }
    case 0xaa: // STOS
        lift_store(l, string_reg(l, X86_RDI), lift_read_reg(l, X86_RAX, size));
        string_advance(l, X86_RDI, step);
        break;
    case 0xac: // LODS
        lift_write_reg(l, X86_RAX, size, lift_load(l, t, segment(l, string_reg(l, X86_RSI)), 0));
        string_advance(l, X86_RSI, step);
        break;
    default: { // SCAS
        IrValue a = lift_read_reg(l, X86_RAX, size), b = lift_load(l, t, string_reg(l, X86_RDI), 0);
        flags_sub(l, a, b, bin(l, IR_SUB, a, b), IR_NONE, IR_NONE);
        string_advance(l, X86_RDI, step);
        break;
    }
    }
    if (!l->rep) return;
    IrValue left = bin(l, IR_SUB, count, C64(l, 1));
    lift_write_reg(l, X86_RCX, l->asz, lift_zext(l, left, l->asz == 4 ? IR_I32 : IR_I64));
    IrValue go = cmp(l, IR_NE, left, C64(l, 0));
    if ((op & ~1u) == 0xa6 || (op & ~1u) == 0xae) {
        IrValue zf = flag_zf(l);
        go = bin(l, IR_AND, go, l->rep == 0xf3 ? zf : not1(l, zf));
    }
    flush(l); // the instruction's writes, then where it goes
    if (l->asz >= 4 && ((op & ~1u) == 0xaa || ((op & ~1u) == 0xa4 && !l->d.has_fs && !l->d.has_gs))) {
        l->b->bulk = (IrBulkRep){
            .kind = (op & ~1u) == 0xaa ? IR_BULK_FILL : IR_BULK_COPY,
            .size = (uint8_t)size,
            .half = l->asz == 4,
            .df_off = (uint16_t)X86_SLOT_DF,
            .count_off = (uint16_t)gpr(X86_RCX),
            .dst_off = (uint16_t)gpr(X86_RDI),
            .src_off = (uint16_t)gpr((op & ~1u) == 0xaa ? X86_RAX : X86_RSI),
        };
    }
    ir_term_branch(l->b, go, l->pc, l->next);
    l->ended = 1;
}

static int is_string(const X86Decoded *d) {
    return d->map == 0 && !d->has_vex && ((d->opcode >= 0xa4 && d->opcode <= 0xa7) || (d->opcode >= 0xaa && d->opcode <= 0xaf));
}

// ---- Helpers of the system instructions --------------------------------------------------------

static uint64_t cpuid_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)a, (void)b, (void)c;
    X86CpuState *s = state;
    uint32_t regs[4] = {0, 0, 0, 0};
    uint32_t leaf = (uint32_t)s->gpr[X86_RAX], subleaf = (uint32_t)s->gpr[X86_RCX];
    if (s->env && s->env->host_cpuid) s->env->host_cpuid(s->env->ctx, leaf, subleaf, regs);
    if (s->env && s->env->cpu) guest_cpu_x86_cpuid(s->env->cpu, leaf, subleaf, regs);
    s->gpr[X86_RAX] = regs[0], s->gpr[X86_RBX] = regs[1], s->gpr[X86_RCX] = regs[2], s->gpr[X86_RDX] = regs[3];
    return 0;
}
static const IrHelper cpuid_helper = {"cpuid", cpuid_fn, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, X86_HELPER_CPUID,
                                      1};

static uint64_t rdtsc_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)a, (void)b, (void)c;
    const X86CpuState *s = state;
    return s->env && s->env->tsc ? s->env->tsc(s->env->ctx) : 0;
}
static const IrHelper rdtsc_helper = {"rdtsc", rdtsc_fn, IR_HELPER_READS_STATE, X86_HELPER_RDTSC, 1};

// 1 when the guest's CPU is AMD's (x86_cpu_vendor), else 0: asked when the code runs, so that a
// block lifted once (cached, or made ahead of time on another host) follows the guest it runs for,
// a restored one's included (GuestCpuModel.vendor is the recorded one).
static uint64_t vendor_amd_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)a, (void)b, (void)c;
    return x86_cpu_vendor(state) == GUEST_CPU_VENDOR_AMD;
}
static const IrHelper vendor_amd_helper = {"vendor_amd", vendor_amd_fn, IR_HELPER_READS_STATE, X86_HELPER_VENDOR_AMD,
                                           1};

static const IrHelper segment_helper, bcd_helper, enter_helper;

const IrHelper *const x86_ir_helpers[X86_HELPER_COUNT] = {
    [X86_HELPER_RCL] = &rcl_helper,         [X86_HELPER_RCR] = &rcr_helper,
    [X86_HELPER_CPUID] = &cpuid_helper,     [X86_HELPER_RDTSC] = &rdtsc_helper,
    [X86_HELPER_SSE] = &x86_sse_helper,     [X86_HELPER_X87] = &x86_x87_helper,
    [X86_HELPER_X87_STORE] = &x86_x87_store_helper, [X86_HELPER_SSE_EXACT] = &x86_sse_exact_helper,
    [X86_HELPER_AVX] = &x86_avx_helper,     [X86_HELPER_AVX_SCRATCH] = &x86_avx_scratch_helper,
    [X86_HELPER_VENDOR_AMD] = &vendor_amd_helper, [X86_HELPER_SEGMENT] = &segment_helper,
    [X86_HELPER_BCD] = &bcd_helper,         [X86_HELPER_X87_VALUE] = &x86_x87_value_helper,
    [X86_HELPER_ENTER] = &enter_helper,
};

// ---- One instruction -------------------------------------------------------------------------

static void jump(Lift *l, uint64_t target) {
    flush(l); // the instruction's writes, then where it goes
    ir_term_jump(l->b, target);
    l->ended = 1;
    l->direct = 1;
}

static void jump_ind(Lift *l, IrValue target, IrJumpHint hint) {
    flush(l); // the instruction's writes, then where it goes
    ir_term_jump_ind(l->b, target, hint);
    if (hint == IR_HINT_CALL) l->b->term.pc_false = l->next;
    l->ended = 1;
}

static void branch(Lift *l, IrValue c, uint64_t target) {
    flush(l); // the instruction's writes, then where it goes
    ir_term_branch(l->b, c, target, l->next);
    l->ended = 1;
    l->direct = 1;
}

static int lockable(const Lift *l) {
    const X86Decoded *d = &l->d;
    if (modrm_is_reg(l) || !d->has_modrm) return 0;
    unsigned op = d->opcode, reg = (d->modrm >> 3) & 7u;
    if (d->map == 0) {
        if (op < 0x40 && (op & 7) < 2) return (op >> 3) != 7;
        if (op == 0x80 || op == 0x81 || op == 0x83) return reg != 7;
        if (op == 0x86 || op == 0x87) return 1;
        if (op == 0xf6 || op == 0xf7) return reg == 2 || reg == 3;
        if (op == 0xfe || op == 0xff) return reg < 2;
        return 0;
    }
    if (d->map == 1) {
        if (op == 0xab || op == 0xb3 || op == 0xbb || op == 0xb0 || op == 0xb1 || op == 0xc0 || op == 0xc1) return 1;
        if (op == 0xba) return reg >= 5;
        if (op == 0xc7) return reg == 1;
    }
    return 0;
}

static void lift_map1(Lift *l);

static int lift_segments(Lift *l);

static void lift_insn(Lift *l) {
    if (lift_segments(l)) return;
    const X86Decoded *d = &l->d;
    uint8_t op = d->opcode;
    unsigned v = l->osz;
    if (d->map == 1) {
        lift_map1(l);
        return;
    }
    if (d->map != 0) {
        if (d->map == 2 && (op == 0xf0 || op == 0xf1) && l->rep != 0xf2) lift_movbe(l);
        else if (lift_sse(l)) lift_unimplemented(l);
        return;
    }
    if (op < 0x40) {
        unsigned form = op & 7;
        if (form >= 6) { // segment pushes and pops, DAA and the like: not in 64-bit mode
            lift_illegal(l);
            return;
        }
        unsigned size = form & 1 ? v : 1, aop = op >> 3;
        if (form < 2) {
            LiftOperand dst = lift_rm(l, size);
            alu(l, aop, &dst, lift_read_reg(l, sized_reg(l, lift_modrm_reg(l), size), size));
        } else if (form < 4) {
            LiftOperand src = lift_rm(l, size);
            LiftOperand dst = reg_operand(l, lift_modrm_reg(l), size);
            alu(l, aop, &dst, lift_read(l, &src));
        } else {
            LiftOperand dst = reg_operand(l, X86_RAX, size);
            alu(l, aop, &dst, C(l, lift_type(size), imm(l)));
        }
        return;
    }
    if (op >= 0x50 && op <= 0x57) {
        push(l, lift_read_reg(l, (op & 7u) | ((d->ext & 1u) << 3), stack_size(l)));
        return;
    }
    if (op >= 0x58 && op <= 0x5f) {
        unsigned size = stack_size(l);
        IrValue x = pop(l, size);
        lift_write_reg(l, (op & 7u) | ((d->ext & 1u) << 3), size, x);
        return;
    }
    if (op >= 0x70 && op <= 0x7f) {
        branch(l, lift_condition(l, op & 15u), l->next + imm(l));
        return;
    }
    if (op >= 0x91 && op <= 0x97) {
        unsigned r = (op & 7u) | ((d->ext & 1u) << 3);
        IrValue a = lift_read_reg(l, X86_RAX, v), b = lift_read_reg(l, r, v);
        lift_write_reg(l, X86_RAX, v, b);
        lift_write_reg(l, r, v, a);
        return;
    }
    if (op >= 0xb0 && op <= 0xb7) {
        lift_write_reg(l, sized_reg(l, (op & 7u) | ((d->ext & 1u) << 3), 1), 1, C(l, IR_I8, imm(l)));
        return;
    }
    if (op >= 0xb8 && op <= 0xbf) {
        lift_write_reg(l, (op & 7u) | ((d->ext & 1u) << 3), v, C(l, lift_type(v), imm(l)));
        return;
    }
    if (is_string(d)) {
        string_op(l, op);
        return;
    }
    switch (op) {
    case 0x63: { // MOVSXD: of 16 and 32 bits, a move of that size
        LiftOperand src = lift_rm(l, v == 8 ? 4 : v);
        IrValue x = lift_read(l, &src);
        lift_write_reg(l, lift_modrm_reg(l), v, v == 8 ? lift_sext(l, x, IR_I64) : lift_zext(l, x, lift_type(v)));
        return;
    }
    case 0x68: case 0x6a:
        push(l, C(l, lift_type(stack_size(l)), imm(l)));
        return;
    case 0x69: case 0x6b: {
        LiftOperand src = lift_rm(l, v);
        truncating_multiply(l, lift_modrm_reg(l), lift_read(l, &src), C(l, lift_type(v), imm(l)));
        return;
    }
    case 0x80: case 0x81: case 0x83: {
        unsigned size = op == 0x80 ? 1 : v;
        LiftOperand dst = lift_rm(l, size);
        alu(l, modrm_op(l), &dst, C(l, lift_type(size), imm(l)));
        return;
    }
    case 0x84: case 0x85: {
        unsigned size = op == 0x84 ? 1 : v;
        LiftOperand a = lift_rm(l, size);
        flags_logic(l, bin(l, IR_AND, lift_read(l, &a), lift_read_reg(l, sized_reg(l, lift_modrm_reg(l), size), size)));
        return;
    }
    case 0x86: case 0x87: {
        unsigned size = op == 0x86 ? 1 : v;
        LiftOperand a = lift_rm(l, size);
        unsigned r = sized_reg(l, lift_modrm_reg(l), size);
        IrValue b = lift_read_reg(l, r, size), old;
        if (a.mem) {
            old = ir_rmw(l->b, IR_RMW_XCHG, a.addr, b, a.flags | IR_MEM_UPDATE);
        } else {
            old = lift_read(l, &a);
            lift_write(l, &a, b);
        }
        lift_write_reg(l, r, size, old);
        return;
    }
    case 0x88: case 0x89: {
        unsigned size = op == 0x88 ? 1 : v;
        LiftOperand dst = lift_rm(l, size);
        lift_write(l, &dst, lift_read_reg(l, sized_reg(l, lift_modrm_reg(l), size), size));
        return;
    }
    case 0x8a: case 0x8b: {
        unsigned size = op == 0x8a ? 1 : v;
        LiftOperand src = lift_rm(l, size);
        lift_write_reg(l, sized_reg(l, lift_modrm_reg(l), size), size, lift_read(l, &src));
        return;
    }
    case 0x8d:
        if (modrm_is_reg(l)) {
            lift_illegal(l);
            return;
        }
        lift_write_reg(l, lift_modrm_reg(l), v, lift_zext(l, effective_address(l, 1), lift_type(v)));
        return;
    case 0x8f: {
        if (modrm_op(l) != 0) {
            lift_unimplemented(l); // (never: the decoder refuses 8F /1 to /7, XOP or not)
            return;
        }
        unsigned size = stack_size(l);
        IrValue x = pop(l, size); // the address is computed with RSP as it is after the pop
        LiftOperand dst = lift_rm(l, size);
        lift_write(l, &dst, x);
        return;
    }
    case 0x90:
        if (d->ext & 1u) { // XCHG r8, rAX
            IrValue a = lift_read_reg(l, X86_RAX, v), b = lift_read_reg(l, 8, v);
            lift_write_reg(l, X86_RAX, v, b);
            lift_write_reg(l, 8, v, a);
        } else if (l->rep == 0xf3u) { // PAUSE
            l->b->spin_hint = 1;
        }
        return; // NOP, PAUSE
    case 0x98:
        lift_write_reg(l, X86_RAX, v, lift_sext(l, lift_read_reg(l, X86_RAX, v / 2), lift_type(v)));
        return;
    case 0x99: {
        IrValue a = lift_read_reg(l, X86_RAX, v);
        lift_write_reg(l, X86_RDX, v, bin(l, IR_SAR, a, C(l, lift_type(v), 8 * v - 1)));
        return;
    }
    case 0x9b: case 0xd8: case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf:
        lift_x87(l); // FWAIT and the x87
        return;
    case 0x9c: {
        IrValue f = rflags(l);
        push(l, lift_zext(l, f, lift_type(stack_size(l))));
        return;
    }
    case 0x9d: {
        unsigned size = stack_size(l);
        IrValue f = lift_zext(l, pop(l, size), IR_I64);
        if (size == 2) // the upper bits stay
            f = bin(l, IR_OR, f, bin(l, IR_AND, rflags(l), C64(l, ~UINT64_C(0xffff))));
        lift_set_flags_bits(l, f);
        set_flag(l, X86_SLOT_DF, bit(l, f, 10));
        lift_put(l, X86_SLOT_RFLAGS_REST,
                 bin(l, IR_OR, bin(l, IR_AND, f, C64(l, X86_FLAGS_KEPT)), C64(l, X86_FLAGS_FIXED)));
        return;
    }
    case 0x9e: { // SAHF
        IrValue ah = lift_zext(l, lift_read_reg(l, 16, 1), IR_I64);
        IrValue of = bin(l, IR_SHL, lift_zext(l, lift_condition(l, 0), IR_I64), C64(l, 11));
        lift_set_flags_bits(l, bin(l, IR_OR, ah, of));
        return;
    }
    case 0x9f: // LAHF
        lift_write_reg(l, 16, 1, lift_zext(l, bin(l, IR_OR, bin(l, IR_AND, rflags(l), C64(l, 0xd5)), C64(l, 2)), IR_I8));
        return;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        unsigned size = op & 1 ? v : 1;
        uint64_t moffs = field(l, d->imm_pos, d->imm_size);
        IrValue addr = segment(l, C64(l, moffs));
        if (op < 0xa2) lift_write_reg(l, X86_RAX, size, lift_load(l, lift_type(size), addr, 0));
        else lift_store(l, addr, lift_read_reg(l, X86_RAX, size));
        return;
    }
    case 0xa8: case 0xa9: {
        unsigned size = op == 0xa8 ? 1 : v;
        flags_logic(l, bin(l, IR_AND, lift_read_reg(l, X86_RAX, size), C(l, lift_type(size), imm(l))));
        return;
    }
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        unsigned size = op & 1 ? v : 1;
        LiftOperand dst = lift_rm(l, size);
        IrValue count = op <= 0xc1 ? C(l, IR_I8, imm(l)) : op <= 0xd1 ? C(l, IR_I8, 1) : lift_read_reg(l, X86_RCX, 1);
        shift(l, modrm_op(l), &dst, count);
        return;
    }
    case 0xc2: case 0xc3: {
        IrValue sp = lift_get(l, IR_I64, gpr(X86_RSP));
        IrValue target = lift_load(l, IR_I64, sp, IR_MEM_STACK);
        uint64_t extra = op == 0xc2 ? field(l, d->imm_pos, 2) : 0;
        lift_put(l, gpr(X86_RSP), bin(l, IR_ADD, sp, C64(l, 8 + extra)));
        jump_ind(l, target, IR_HINT_RETURN);
        return;
    }
    case 0xc6: case 0xc7: {
        unsigned size = op == 0xc6 ? 1 : v;
        if (modrm_op(l) != 0) {
            lift_unimplemented(l); // XABORT, XBEGIN (forbidden by the policy first)
            return;
        }
        LiftOperand dst = lift_rm(l, size);
        lift_write(l, &dst, C(l, lift_type(size), imm(l)));
        return;
    }
    case 0xc9: { // LEAVE
        IrValue bp = lift_get(l, IR_I64, gpr(X86_RBP));
        unsigned size = stack_size(l);
        IrValue x = lift_load(l, lift_type(size), bp, IR_MEM_STACK);
        lift_put(l, gpr(X86_RSP), bin(l, IR_ADD, bp, C64(l, size)));
        lift_write_reg(l, X86_RBP, size, x);
        return;
    }
    case 0xcc:
        trap(l, IR_TRAP_BREAKPOINT, l->next, 3);
        return;
    case 0xcd: { // INT n through the IDT as Linux sets it up for a 64-bit process (cpu_state.c, x86_cpu_exit)
        uint64_t vec = field(l, d->imm_pos, 1);
        if (vec == 3 || vec == 4) { // gates open to user mode: #BP, #OF, after the instruction
            trap(l, IR_TRAP_BREAKPOINT, l->next, vec);
        } else if (vec == 0x80) {
            flush(l);
            ir_term_syscall(l->b, l->next);
            l->ended = 1;
        } else { // a gate user mode may not use: #GP whose error code names the IDT entry (IDT bit)
            trap(l, IR_TRAP_GENERAL, l->pc, vec << 3 | 2);
        }
        return;
    }
    case 0xd7: { // XLAT
        IrValue a = bin(l, IR_ADD, lift_get(l, IR_I64, gpr(X86_RBX)), lift_zext(l, lift_read_reg(l, X86_RAX, 1), IR_I64));
        lift_write_reg(l, X86_RAX, 1, lift_load(l, IR_I8, segment(l, address_size(l, a)), 0));
        return;
    }
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: {
        IrValue count = string_reg(l, X86_RCX), c;
        if (op == 0xe3) {
            c = cmp(l, IR_EQ, count, C64(l, 0));
        } else {
            IrValue left = bin(l, IR_SUB, count, C64(l, 1));
            lift_write_reg(l, X86_RCX, l->asz, lift_zext(l, left, l->asz == 4 ? IR_I32 : IR_I64));
            c = cmp(l, IR_NE, address_size(l, left), C64(l, 0));
            if (op != 0xe2) c = bin(l, IR_AND, c, op == 0xe1 ? flag_zf(l) : not1(l, flag_zf(l)));
        }
        branch(l, c, l->next + imm(l));
        return;
    }
    case 0xe8:
        push(l, PC64(l, l->next));
        jump(l, l->next + imm(l));
        l->b->term.hint = IR_HINT_CALL;
        l->b->term.pc_false = l->next;
        return;
    case 0xe9: case 0xeb:
        jump(l, l->next + imm(l));
        return;
    case 0xf1: // INT1 (ICEBP): #DB after the instruction
        trap(l, IR_TRAP_BREAKPOINT, l->next, 1);
        return;
    case 0xf4: case 0xfa: case 0xfb: case 0x6c: case 0x6d: case 0x6e: case 0x6f:
    case 0xe4: case 0xe5: case 0xe6: case 0xe7: case 0xec: case 0xed: case 0xee: case 0xef:
        lift_general(l); // HLT, CLI, STI, IN, OUT, INS, OUTS: privileged
        return;
    case 0xf5: set_flag(l, X86_SLOT_CF, not1(l, flag(l, X86_SLOT_CF))); return;
    case 0xf8: case 0xf9: set_flag(l, X86_SLOT_CF, C32(l, op & 1)); return;
    case 0xfc: case 0xfd: set_flag(l, X86_SLOT_DF, C32(l, op & 1)); return;
    case 0xf6: case 0xf7: {
        unsigned size = op == 0xf6 ? 1 : v, reg = modrm_op(l);
        LiftOperand dst = lift_rm(l, size);
        IrValue a = lift_read(l, &dst);
        switch (reg) {
        case 0: case 1: flags_logic(l, bin(l, IR_AND, a, C(l, lift_type(size), imm(l)))); break;
        case 2: rmw_write(l, &dst, a, ir_un(l->b, IR_NOT, a)); break;
        case 3: {
            IrValue zero = C(l, lift_type(size), 0), r = bin(l, IR_SUB, zero, a);
            flags_sub(l, zero, a, r, IR_NONE, IR_NONE);
            rmw_write(l, &dst, a, r);
            break;
        }
        case 4: case 5: widening_multiply(l, reg == 5, a); break;
        default: divide(l, reg == 7, a); break;
        }
        return;
    }
    case 0xfe: case 0xff: {
        unsigned size = op == 0xfe ? 1 : v, reg = modrm_op(l);
        if (op == 0xfe && reg > 1) {
            lift_illegal(l);
            return;
        }
        if (reg < 2) {
            LiftOperand dst = lift_rm(l, size);
            inc_dec(l, &dst, reg == 1);
            return;
        }
        if (reg == 2 || reg == 4) {
            LiftOperand src = lift_rm(l, 8);
            IrValue target = lift_read(l, &src);
            if (reg == 2) push(l, PC64(l, l->next));
            jump_ind(l, target, reg == 2 ? IR_HINT_CALL : IR_HINT_NONE);
            return;
        }
        if (reg == 6) {
            unsigned ssize = stack_size(l);
            LiftOperand src = lift_rm(l, ssize);
            push(l, lift_read(l, &src));
            return;
        }
        if (reg == 7) lift_illegal(l);
        else lift_illegal(l); // (never: /3 and /5 are far branches, lift_segments)
        return;
    }
    default:
        break;
    }
    // 06, 07, 0E, 16, 17, 1E, 1F, 27, 2F, 37, 3F, 60-62, 82, 9A, C4, C5, CE, D4-D6, EA: not in
    // 64-bit mode (the decoder refuses some first). The rest: segment registers, ENTER, far
    // returns, IRET and x87.
    if (op == 0x60 || op == 0x61 || op == 0x62 || op == 0x82 || op == 0x9a || op == 0xce || op == 0xd6 || op == 0xea)
        lift_illegal(l);
    else
        lift_unimplemented(l);
}

// RDFSBASE, RDGSBASE, WRFSBASE, WRGSBASE (F3 0F AE /0 to /3, 64-bit code's): the selector stays.
static void lift_base(Lift *l, unsigned op) {
    const uint32_t slot = op & 1u ? X86_SLOT_GS_BASE : X86_SLOT_FS_BASE;
    const unsigned size = l->d.ext & 8u ? 8 : 4;
    if (op < 2) {
        lift_write_reg(l, modrm_rm(l), size, lift_zext(l, lift_get(l, IR_I64, slot), lift_type(size)));
        return;
    }
    IrValue base = lift_zext(l, lift_read_reg(l, modrm_rm(l), size), IR_I64);
    if (size == 8) {
        IrValue canonical = bin(l, IR_SAR, bin(l, IR_SHL, base, C64(l, 16)), C64(l, 16));
        ir_exit_if(l->b, cmp(l, IR_NE, base, canonical), IR_TRAP_GENERAL, 0);
    }
    lift_put(l, slot, base);
}

static void lift_map1(Lift *l) {
    const X86Decoded *d = &l->d;
    uint8_t op = d->opcode;
    unsigned v = l->osz;
    if (op >= 0x40 && op <= 0x4f) { // CMOVcc: the source is read and the destination written either way
        LiftOperand src = lift_rm(l, v);
        IrValue x = lift_read(l, &src);
        unsigned r = lift_modrm_reg(l);
        lift_write_reg(l, r, v, sel(l, lift_condition(l, op & 15u), x, lift_read_reg(l, r, v)));
        return;
    }
    if (op >= 0x80 && op <= 0x8f) {
        branch(l, lift_condition(l, op & 15u), l->next + imm(l));
        return;
    }
    if (op >= 0x90 && op <= 0x9f) {
        LiftOperand dst = lift_rm(l, 1);
        lift_write(l, &dst, lift_zext(l, lift_condition(l, op & 15u), IR_I8));
        return;
    }
    if (op >= 0xc8 && op <= 0xcf) {
        unsigned r = (op & 7u) | ((d->ext & 1u) << 3);
        if (v == 2) lift_write_reg(l, r, 2, C(l, IR_I16, 0)); // undefined; what CPUs of the family do
        else lift_write_reg(l, r, v, ir_un(l->b, IR_BSWAP, lift_read_reg(l, r, v)));
        return;
    }
    switch (op) {
    case 0x05: { // SYSCALL
        lift_write_reg(l, X86_RCX, 8, PC64(l, l->next));
        lift_write_reg(l, 11, 8, rflags(l));
        flush(l); // the instruction's writes, then where it goes
        ir_term_syscall(l->b, l->next);
        l->ended = 1;
        return;
    }
    case 0x0b: lift_illegal(l); return; // UD2
    case 0x0d: return;                  // PREFETCH, PREFETCHW
    case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        return; // hint NOPs: PREFETCHh, ENDBR64, multi-byte NOP
    case 0x31: { // RDTSC
        IrValue t = ir_call(l->b, &rdtsc_helper, IR_I64, IR_NONE, IR_NONE, IR_NONE);
        lift_write_reg(l, X86_RAX, 4, lift_zext(l, t, IR_I32));
        lift_write_reg(l, X86_RDX, 4, lift_zext(l, bin(l, IR_SHR, t, C64(l, 32)), IR_I32));
        return;
    }
    case 0xa2: // CPUID
        lift_sync(l);
        ir_call(l->b, &cpuid_helper, IR_I64, IR_NONE, IR_NONE, IR_NONE);
        lift_sync(l);
        return;
    case 0xa3: case 0xab: case 0xb3: case 0xbb:
        bit_test(l, op == 0xa3 ? 0 : op == 0xab ? 1 : op == 0xb3 ? 2 : 3, lift_read_reg(l, lift_modrm_reg(l), v), 0);
        return;
    case 0xba:
        if (modrm_op(l) < 4) {
            lift_illegal(l);
            return;
        }
        bit_test(l, modrm_op(l) - 4, C(l, IR_I8, imm(l)), 1);
        return;
    case 0xa4: case 0xa5: case 0xac: case 0xad:
        double_shift(l, op < 0xa8, op & 1 ? lift_read_reg(l, X86_RCX, 1) : C(l, IR_I8, imm(l)));
        return;
    case 0xaf: {
        LiftOperand src = lift_rm(l, v);
        IrValue b = lift_read(l, &src);
        truncating_multiply(l, lift_modrm_reg(l), lift_read_reg(l, lift_modrm_reg(l), v), b);
        return;
    }
    case 0xb0: case 0xb1: { // CMPXCHG
        unsigned size = op == 0xb0 ? 1 : v;
        LiftOperand dst = lift_rm(l, size);
        IrValue acc = lift_read_reg(l, X86_RAX, size), src = lift_read_reg(l, sized_reg(l, lift_modrm_reg(l), size), size);
        IrValue old;
        if (dst.mem) {
            old = ir_cmpxchg(l->b, dst.addr, acc, src, dst.flags | IR_MEM_UPDATE);
        } else {
            old = lift_read(l, &dst);
        }
        IrValue eq = cmp(l, IR_EQ, acc, old);
        flags_sub(l, acc, old, bin(l, IR_SUB, acc, old), IR_NONE, IR_NONE);
        // Equal: the destination is written, the accumulator not (RAX keeps its upper half);
        // different: the accumulator is loaded, and a register destination is not written (keeps
        // its upper half). The accumulator first: when it is the destination, they are equal.
        if (size == 4) {
            IrValue rax = lift_get(l, IR_I64, gpr(X86_RAX));
            lift_put(l, gpr(X86_RAX), sel(l, eq, rax, lift_zext(l, old, IR_I64)));
        } else {
            lift_write_reg(l, X86_RAX, size, old); // equal: the same value
        }
        if (!dst.mem && size == 4) {
            uint32_t slot = gpr(dst.reg);
            IrValue whole = lift_get(l, IR_I64, slot);
            lift_put(l, slot, sel(l, eq, lift_zext(l, src, IR_I64), whole));
        } else if (!dst.mem) {
            lift_write(l, &dst, sel(l, eq, src, old));
        }
        return;
    }
    case 0xb6: case 0xb7: case 0xbe: case 0xbf: {
        unsigned size = op & 1 ? 2 : 1;
        LiftOperand src = lift_rm(l, size);
        IrValue x = lift_read(l, &src);
        lift_write_reg(l, lift_modrm_reg(l), v, op >= 0xbe ? lift_sext(l, x, lift_type(v)) : lift_zext(l, x, lift_type(v)));
        return;
    }
    case 0xb8: { // POPCNT (F3)
        if (l->rep != 0xf3) {
            lift_illegal(l); // JMPE
            return;
        }
        LiftOperand src = lift_rm(l, v);
        IrValue x = lift_read(l, &src);
        lift_write_reg(l, lift_modrm_reg(l), v, ir_un(l->b, IR_POPCNT, x));
        lift_flags_logic(l, C64(l, 1), C32(l, 0)); // every flag clear, but ZF
        lift_put(l, X86_SLOT_FLAG_Z, lift_zext(l, x, IR_I64));
        return;
    }
    case 0xbc: case 0xbd: {
        LiftOperand src = lift_rm(l, v);
        IrValue x = lift_read(l, &src);
        IrType t = lift_type(v);
        IrValue z = cmp(l, IR_EQ, x, C(l, t, 0));
        unsigned r = lift_modrm_reg(l);
        if (l->rep == 0xf3 && !l->legacy) { // TZCNT, LZCNT
            IrValue n = ir_un(l->b, op == 0xbc ? IR_CTZ : IR_CLZ, x);
            lift_write_reg(l, r, v, n);
            set_flag(l, X86_SLOT_CF, z);
            lift_put(l, X86_SLOT_FLAG_Z, lift_zext(l, n, IR_I64));
            return;
        }
        IrValue n = op == 0xbc ? ir_un(l->b, IR_CTZ, x) : bin(l, IR_SUB, C(l, t, 8 * v - 1), ir_un(l->b, IR_CLZ, x));
        if (v == 4) { // a zero source leaves the whole register as it was
            IrValue old = lift_get(l, IR_I64, gpr(r));
            lift_put(l, gpr(r), sel(l, z, old, lift_zext(l, n, IR_I64)));
        } else {
            lift_write_reg(l, r, v, sel(l, z, lift_read_reg(l, r, v), n));
        }
        lift_flag_z(l, z);
        return;
    }
    case 0xc0: case 0xc1: { // XADD
        unsigned size = op == 0xc0 ? 1 : v;
        LiftOperand dst = lift_rm(l, size);
        unsigned r = sized_reg(l, lift_modrm_reg(l), size);
        IrValue b = lift_read_reg(l, r, size), a;
        if (dst.mem && l->lock) {
            a = ir_rmw(l->b, IR_RMW_ADD, dst.addr, b, dst.flags | IR_MEM_UPDATE);
        } else {
            a = lift_read(l, &dst);
        }
        IrValue sum = bin(l, IR_ADD, a, b);
        flags_add(l, a, b, sum, IR_NONE, IR_NONE);
        lift_write_reg(l, r, size, a);
        if (!(dst.mem && l->lock)) lift_write(l, &dst, sum);
        return;
    }
    case 0xc7: { // CMPXCHG8B, CMPXCHG16B
        if (modrm_op(l) != 1 || modrm_is_reg(l)) {
            lift_unimplemented(l); // RDRAND, RDSEED, RDPID (forbidden by the policy first)
            return;
        }
        IrValue addr = effective_address(l, 0);
        if (d->ext & 8u) {
            IrValue m = lift_load(l, IR_V128, addr, IR_MEM_ALIGNED | lift_stack_segment(l));
            IrValue lo = lift_zext(l, m, IR_I64), hi = lift_zext(l, ir_vec_imm(l->b, IR_VBSHR, m, 8), IR_I64);
            IrValue rax = lift_get(l, IR_I64, gpr(X86_RAX)), rdx = lift_get(l, IR_I64, gpr(X86_RDX));
            IrValue eq = bin(l, IR_AND, cmp(l, IR_EQ, lo, rax), cmp(l, IR_EQ, hi, rdx));
            IrValue repl = bin(l, IR_OR, ir_conv(l->b, IR_ZEXT, IR_V128, lift_get(l, IR_I64, gpr(X86_RBX))),
                               ir_vec_imm(l->b, IR_VBSHL, ir_conv(l->b, IR_ZEXT, IR_V128, lift_get(l, IR_I64, gpr(X86_RCX))), 8));
            store_update(l, addr, sel(l, eq, repl, m), lift_stack_segment(l));
            lift_put(l, gpr(X86_RAX), sel(l, eq, rax, lo));
            lift_put(l, gpr(X86_RDX), sel(l, eq, rdx, hi));
            lift_flag_z(l, eq);
            return;
        }
        IrValue rax = lift_get(l, IR_I64, gpr(X86_RAX)), rdx = lift_get(l, IR_I64, gpr(X86_RDX));
        IrValue expected = bin(l, IR_OR, bin(l, IR_SHL, rdx, C64(l, 32)), lift_zext(l, lift_zext(l, rax, IR_I32), IR_I64));
        IrValue repl = bin(l, IR_OR, bin(l, IR_SHL, lift_get(l, IR_I64, gpr(X86_RCX)), C64(l, 32)),
                           lift_zext(l, lift_zext(l, lift_get(l, IR_I64, gpr(X86_RBX)), IR_I32), IR_I64));
        IrValue old = ir_cmpxchg(l->b, addr, expected, repl, lift_stack_segment(l) | IR_MEM_UPDATE);
        IrValue eq = cmp(l, IR_EQ, old, expected);
        lift_put(l, gpr(X86_RAX), sel(l, eq, rax, lift_zext(l, lift_zext(l, old, IR_I32), IR_I64)));
        lift_put(l, gpr(X86_RDX), sel(l, eq, rdx, bin(l, IR_SHR, old, C64(l, 32))));
        lift_flag_z(l, eq);
        return;
    }
    case 0xae:
        if (modrm_is_reg(l)) {
            unsigned reg = modrm_op(l);
            if (reg >= 5 && l->rep == 0 && !d->has_66) return; // LFENCE, MFENCE, SFENCE
            if (reg <= 3 && l->rep == 0xf3 && !l->compat) lift_base(l, reg);
            else lift_unimplemented(l);
            return;
        }
        if (modrm_op(l) == 7 && !d->has_66 && !l->rep) return; // CLFLUSH
        l->mmx = 0; // FXRSTOR and XRSTOR load another x87 state
        if (modrm_op(l) <= 1 && !d->has_66 && !l->rep) {       // FXSAVE, FXRSTOR
            lift_fxsave(l, modrm_op(l));
            return;
        }
        if (modrm_op(l) >= 4 && modrm_op(l) <= 6 && !d->has_66 && !l->rep) { // XSAVE, XRSTOR, XSAVEOPT
            lift_xsave(l, modrm_op(l));
            return;
        }
        if (lift_sse(l)) lift_unimplemented(l); // LDMXCSR, STMXCSR; CLWB and the rest are not lifted
        return;
    case 0x01:
        if (d->modrm == 0xd0 && !d->has_66 && !l->rep) { // XGETBV
            lift_xgetbv(l);
            return;
        }
        lift_general(l); // system instructions; RDTSCP is not lifted
        return;
    case 0x00: case 0x02: case 0x03: case 0x06: case 0x07: case 0x08: case 0x09: case 0x20: case 0x21:
    case 0x22: case 0x23: case 0x30: case 0x32: case 0x33: case 0x34: case 0x35:
        lift_general(l); // system instructions
        return;
    case 0xf7:
        if (d->has_66 && !l->rep) { // MASKMOVDQU
            lift_maskmovdqu(l);
            return;
        }
        break;
    default:
        break;
    }
    if (lift_sse(l)) lift_unimplemented(l);
}

// ---- Blocks ----------------------------------------------------------------------------------

static void begin(Lift *l, uint64_t pc, const unsigned char *code, const X86Decoded *d) {
    l->d = *d;
    l->code = code;
    l->pc = pc;
    l->next = pc + d->len;
    l->osz = (d->ext & 8u) ? 8 : d->has_66 ? 2 : 4;
    l->asz = d->has_67 ? 4 : 8;
    l->lock = 0;
    l->rep = 0;
    l->legacy = 0;
    for (size_t i = 0; i < d->prefix_end; ++i) {
        if (code[i] == 0xf0) l->lock = 1;
        if (code[i] == 0xf2 || code[i] == 0xf3) l->rep = code[i];
    }
    l->npending = 0;
    l->ended = 0;
    l->direct = 0;
}

static void end_insn(Lift *l) {
    flush(l); // nothing, when a terminator ended the instruction (it flushed, or a trap dropped them)
}

// Whether the block has an instruction at `pc` already.
static int lifted(const IrBlock *b, uint64_t pc) {
    for (uint32_t i = 0; i < b->ninsns; ++i)
        if (b->insn_pc[i] == pc) return 1;
    return 0;
}

// A superblock goes on after a direct jump or conditional branch that ended the instruction just
// lifted: at the jump's target, or at a branch's fall-through, with an EXIT_IF to its target in
// place of the terminator, but for a branch back. 1 when it does (`*cur` is where), 0 when the block ends there. It
// does not go where it has been (a block has no loops) nor where one is cut (`cuts`), stays with code
// that does not change (X86LiftOptions.writable), and keeps to IR_BLOCK_RANGES runs of code.
static int go_on(Lift *l, const X86LiftSource *src, const X86LiftOptions *options, uint64_t *cur) {
    IrBlock *b = l->b;
    IrTerm t = b->term;
    uint64_t next = t.kind == IR_TERM_JUMP ? t.pc : t.pc_false;
    if (!l->direct || (t.kind != IR_TERM_JUMP && t.kind != IR_TERM_BRANCH) || b->nranges == IR_BLOCK_RANGES ||
        lifted(b, next) || ir_cut_at(options->cuts, next))
        return 0;
    if (options->writable && (options->writable(src->ctx, l->pc, 1) || options->writable(src->ctx, next, 1))) return 0;
    // A branch back is a loop's, taken more often than not: the block ends there.
    if (t.kind == IR_TERM_BRANCH && t.pc <= l->pc) return 0;
    memset(&b->term, 0, sizeof b->term);
    b->term.cond = b->term.target = IR_NONE;
    if (t.kind == IR_TERM_BRANCH) ir_exit_if(b, t.cond, IR_TRAP_NONE, t.pc);
    l->ended = 0;
    *cur = next;
    return 1;
}

// Branches go to whole 64-bit addresses; nothing truncates a target (no 66 on a branch changes
// the size in 64-bit mode on the CPUs this models).
static void compat_push(Lift *l, unsigned size, IrValue val) {
    IrValue sp = bin(l, IR_SUB, lift_read_reg(l, X86_RSP, 4), C32(l, size));
    IrValue sp64 = lift_zext(l, sp, IR_I64);
    ir_store(l->b, sp64, lift_zext(l, val, lift_type(size)), IR_MEM_STACK);
    lift_write_reg(l, X86_RSP, 4, sp);
}

// Where an instruction with several pushes puts its first: if that page is not there, the fault is this
// push's (IR_MEM_UPDATE), as the CPU does them one by one from the top. (Where only a lower one's is
// not, the address reported is the store's, in the same page.)
static void first_push(Lift *l, IrValue at, unsigned size) {
    lift_load(l, lift_type(size), at, IR_MEM_STACK | IR_MEM_UPDATE);
}

// Several pushes of one instruction: one store of all of them, so that none is done when another
// faults. They go through the scratch, where pushed_slot is the k-th one's.
static uint32_t pushed_slot(unsigned size, unsigned n, unsigned k) { return X86_SLOT_SCRATCH + size * (n - 1 - k); }

static void compat_push_all(Lift *l, unsigned size, unsigned n) {
    IrValue sp = bin(l, IR_SUB, lift_read_reg(l, X86_RSP, 4), C32(l, size * n));
    ir_store_state(l->b, lift_zext(l, sp, IR_I64), X86_SLOT_SCRATCH, size * n, IR_NONE, IR_MEM_STACK);
    lift_write_reg(l, X86_RSP, 4, sp);
}

// ENTER with a nesting level pushes EBP, `level` - 1 frame pointers it reads below EBP, each after
// the pushes before it, and its own frame. The scratch has them as they are to lie on the stack, the
// ones it read as memory was before; where EBP is no more than that above the frame, some of the
// bytes read are pushed ones: these are taken from there.
static uint64_t enter_fn(void *state, uint64_t above, uint64_t level, uint64_t c) {
    (void)c;
    unsigned char *image = (unsigned char *)state + X86_SLOT_SCRATCH;
    uint32_t top = 4 * (uint32_t)level; // where EBP's image is
    if (!(uint32_t)above || (uint32_t)above >= top + 4) return 0;
    for (uint32_t i = 1; i < level; ++i)
        for (uint32_t k = 0; k < 4; ++k) {
            uint32_t to = top - 4 * i + k, from = to + (uint32_t)above;
            if (from >= top - 4 * i + 4 && from < top + 4) image[to] = image[from];
        }
    return 0;
}
static const IrHelper enter_helper = {"enter", enter_fn, IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH, X86_HELPER_ENTER, 1};

// ---- Segment registers and far branches ------------------------------------------------------------
//
// The same instructions in 64-bit and in 32-bit code (l->compat), but for the stack's width. Their
// operands are read first, then the selector is asked about (x86_cpu_segment), which may raise #GP;
// only then is anything written.

static uint64_t segment_fn(void *state, uint64_t index, uint64_t selector, uint64_t c) {
    (void)c;
    return x86_cpu_segment(state, (unsigned)index, (uint16_t)selector);
}
static const IrHelper segment_helper = {"segment", segment_fn, IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH,
                                        X86_HELPER_SEGMENT, 1};

// The base `selector` (i64) gives segment register `index`; #GP when it may not be loaded.
static IrValue segment_base(Lift *l, unsigned index, IrValue selector) {
    IrValue base = ir_call(l->b, &segment_helper, IR_I64, C64(l, index), selector, C64(l, 0));
    ir_exit_if(l->b, cmp(l, IR_EQ, base, C64(l, X86_SEGMENT_REFUSED)), IR_TRAP_GENERAL, X86_TRAP_SELECTOR);
    return base;
}

static void load_segment(Lift *l, unsigned index, IrValue selector) {
    selector = bin(l, IR_AND, lift_zext(l, selector, IR_I64), C64(l, 0xffff));
    IrValue base = segment_base(l, index, selector);
    lift_put(l, X86_SLOT_SELECTOR(index), lift_zext(l, selector, IR_I32));
    if (index >= 4) lift_put(l, index == 4 ? X86_SLOT_FS_BASE : X86_SLOT_GS_BASE, base);
}

static IrValue read_segment(Lift *l, unsigned index) {
    return index == 1 ? C32(l, l->compat ? X86_USER32_CS : X86_USER_CS) : lift_get(l, IR_I32, X86_SLOT_SELECTOR(index));
}

// The stack pointer moved by `delta`, as the stack addresses memory: 32-bit code's wraps at 4 GiB.
static IrValue stack_at(Lift *l, int64_t delta) {
    IrValue sp = bin(l, IR_ADD, lift_get(l, IR_I64, gpr(X86_RSP)), C64(l, (uint64_t)delta));
    return l->compat ? bin(l, IR_AND, sp, C64(l, 0xffffffffu)) : sp;
}

static IrValue stack_read(Lift *l, int64_t at, unsigned width) {
    return lift_zext(l, lift_load(l, lift_type(width), stack_at(l, at), IR_MEM_STACK), IR_I64);
}

// The thread goes on at cs:offset, which segment_base allowed, with the stack pointer `rsp`; into
// 32-bit code both are 32 bits wide.
static void far_transfer(Lift *l, IrValue cs, IrValue offset, IrValue rsp, unsigned hint) {
    IrValue compat = cmp(l, IR_EQ, cs, C64(l, X86_USER32_CS)), low = C64(l, 0xffffffffu);
    lift_put(l, X86_SLOT_COMPAT, compat);
    lift_put(l, gpr(X86_RSP), sel(l, compat, bin(l, IR_AND, rsp, low), rsp));
    jump_ind(l, sel(l, compat, bin(l, IR_AND, offset, low), offset), hint);
    l->b->term.no_chain = 1;
    l->b->term.cond = compat;
}

// CALL and JMP to selector:offset, `width` bytes of offset: a call pushes CS and the return address.
static void far_branch(Lift *l, int call, unsigned width, IrValue offset, IrValue selector) {
    IrValue cs = bin(l, IR_OR, selector, C64(l, 3)); // the CPU puts in the privilege level, 3
    segment_base(l, 1, cs);
    if (!call) {
        far_transfer(l, cs, offset, lift_get(l, IR_I64, gpr(X86_RSP)), IR_HINT_NONE);
        return;
    }
    // Both at once: where the lower one cannot be written, the other is not either.
    first_push(l, stack_at(l, -(int64_t)width), width);
    IrType both = lift_type(2 * width);
    IrValue from = lift_zext(l, read_segment(l, 1), both), next = lift_zext(l, lift_zext(l, PC64(l, l->next), lift_type(width)), both);
    from = width == 8 ? ir_vec_imm(l->b, IR_VBSHL, from, 8) : bin(l, IR_SHL, from, lift_const(l, both, 8 * width));
    ir_store(l->b, stack_at(l, -2 * (int64_t)width), bin(l, IR_OR, from, next), IR_MEM_STACK);
    far_transfer(l, cs, offset, stack_at(l, -2 * (int64_t)width), IR_HINT_CALL);
}

static void far_return(Lift *l, unsigned width) {
    IrValue offset = stack_read(l, 0, width);
    IrValue cs = bin(l, IR_AND, stack_read(l, width, width), C64(l, 0xffff));
    segment_base(l, 1, cs);
    uint64_t release = l->d.opcode == 0xca ? field(l, l->d.imm_pos, 2) : 0;
    far_transfer(l, cs, offset, stack_at(l, (int64_t)(2 * width + release)), IR_HINT_RETURN);
}

// 64-bit mode's IRET pops RIP, CS, RFLAGS, RSP and SS; 32-bit code's, which stays at its privilege
// level, only EIP, CS and EFLAGS.
static void interrupt_return(Lift *l, unsigned width) {
    IrValue offset = stack_read(l, 0, width);
    IrValue cs = bin(l, IR_AND, stack_read(l, width, width), C64(l, 0xffff));
    IrValue flags = stack_read(l, 2 * width, width);
    IrValue rsp = l->compat ? stack_at(l, 3 * width) : stack_read(l, 3 * width, width);
    IrValue ss = l->compat ? C64(l, X86_USER_DS) : bin(l, IR_AND, stack_read(l, 4 * width, width), C64(l, 0xffff));
    segment_base(l, 1, cs);
    if (!l->compat) segment_base(l, 2, ss);
    lift_set_flags_bits(l, flags);
    set_flag(l, X86_SLOT_DF, bit(l, flags, 10));
    lift_put(l, X86_SLOT_RFLAGS_REST,
             bin(l, IR_OR, bin(l, IR_AND, flags, C64(l, X86_FLAGS_KEPT)), C64(l, X86_FLAGS_FIXED)));
    far_transfer(l, cs, offset, rsp, IR_HINT_NONE);
}

// Lifts the instruction when it is one of these, and returns 1; else 0.
static int lift_segments(Lift *l) {
    const X86Decoded *d = &l->d;
    unsigned v = l->osz, reg = modrm_op(l);
    if (d->has_vex || d->map > 1) return 0;
    unsigned op = d->opcode | d->map << 8;
    switch (op) {
    case 0x8c: { // MOV r/m, Sreg: 16 bits to memory, zero-extended into a register
        if (reg >= 6) break;
        LiftOperand dst = lift_rm(l, modrm_is_reg(l) ? v : 2);
        lift_write(l, &dst, lift_zext(l, read_segment(l, reg), lift_type(modrm_is_reg(l) ? v : 2)));
        return 1;
    }
    case 0x8e: { // MOV Sreg, r/m16
        if (reg == 1 || reg >= 6) break;
        LiftOperand src = lift_rm(l, 2);
        load_segment(l, reg, lift_read(l, &src));
        return 1;
    }
    case 0x07: case 0x17: case 0x1f: case 0x1a1: case 0x1a9: { // POP ES, SS, DS, FS, GS
        if (op < 0x100 && !l->compat) return 0;
        unsigned width = d->has_66 ? 2 : l->compat ? 4 : 8;
        IrValue selector = stack_read(l, 0, 2), sp = stack_at(l, width);
        load_segment(l, op == 0x1a1 ? 4 : op == 0x1a9 ? 5 : op >> 3, selector);
        lift_put(l, gpr(X86_RSP), sp);
        return 1;
    }
    case 0xc4: case 0xc5: case 0x1b2: case 0x1b4: case 0x1b5: { // LES, LDS, LSS, LFS, LGS r, m16:width
        if (op < 0x100 && !l->compat) return 0;
        LiftOperand m = lift_rm(l, v);
        if (!m.mem) break;
        IrValue offset = lift_read(l, &m);
        IrValue selector = lift_load(l, IR_I16, bin(l, IR_ADD, m.addr, C64(l, v)), 0);
        load_segment(l, op == 0xc4 ? 0 : op == 0xc5 ? 3 : op & 7u, selector);
        lift_write_reg(l, lift_modrm_reg(l), v, offset);
        return 1;
    }
    case 0x9a: case 0xea: // CALL and JMP ptr16:width
        if (!l->compat) break;
        far_branch(l, op == 0x9a, v, C64(l, field(l, d->imm_pos, v)), C64(l, field(l, d->imm_pos + v, 2)));
        return 1;
    case 0xff: { // CALL and JMP m16:width
        if (reg != 3 && reg != 5) return 0;
        LiftOperand m = lift_rm(l, v);
        if (!m.mem) break;
        IrValue offset = lift_zext(l, lift_read(l, &m), IR_I64);
        IrValue selector = lift_load(l, IR_I16, bin(l, IR_ADD, m.addr, C64(l, v)), 0);
        far_branch(l, reg == 3, v, offset, lift_zext(l, selector, IR_I64));
        return 1;
    }
    case 0xca: case 0xcb: far_return(l, v); return 1;
    case 0xcf: interrupt_return(l, v); return 1;
    default: return 0;
    }
    lift_illegal(l);
    return 1;
}

// PUSH of a segment register: ESP moves by the operand's size, and a 32-bit slot gets the selector
// as the guest's vendor's CPU puts it there, which the SDM leaves to it (refactor/37-ir.md, 11.6):
// Intel's with a 16-bit store, which leaves the upper half as it was, AMD's zero-extended. One store
// of the slot, with what is there in the upper half or 0 (two stores could leave one done as the other
// faults); the vendor is asked when the code runs (vendor_amd_helper).
static void compat_push_selector(Lift *l, unsigned size, IrValue selector) {
    if (size != 4) {
        compat_push(l, size, selector);
        return;
    }
    IrValue sp = bin(l, IR_SUB, lift_read_reg(l, X86_RSP, 4), C32(l, 4));
    IrValue sp64 = lift_zext(l, sp, IR_I64);
    IrValue amd = ir_call(l->b, &vendor_amd_helper, IR_I32, IR_NONE, IR_NONE, IR_NONE);
    IrValue value = lift_zext(l, lift_zext(l, selector, IR_I16), IR_I32);
    IrValue upper = bin(l, IR_AND, lift_load(l, IR_I32, sp64, IR_MEM_STACK), C32(l, 0xffff0000u));
    store_update(l, sp64, sel(l, amd, value, bin(l, IR_OR, upper, value)), IR_MEM_STACK);
    lift_write_reg(l, X86_RSP, 4, sp);
}

static IrValue compat_pop(Lift *l, unsigned size) {
    IrValue sp = lift_read_reg(l, X86_RSP, 4);
    IrValue sp64 = lift_zext(l, sp, IR_I64);
    IrValue val = lift_load(l, lift_type(size), sp64, IR_MEM_STACK);
    lift_write_reg(l, X86_RSP, 4, bin(l, IR_ADD, sp, C32(l, size)));
    return val;
}

static uint64_t bcd_fn(void *state, uint64_t ax_flags, uint64_t op_imm, uint64_t c) {
    (void)c;
    uint16_t ax = (uint16_t)ax_flags;
    uint32_t flags = (uint32_t)(ax_flags >> 32);
    x86_bcd((uint8_t)op_imm, (uint8_t)(op_imm >> 8), x86_cpu_vendor(state) == GUEST_CPU_VENDOR_AMD, &ax, &flags);
    return ax | (uint64_t)flags << 32;
}
static const IrHelper bcd_helper = {"bcd", bcd_fn, IR_HELPER_READS_STATE, X86_HELPER_BCD, 1};

// What 64-bit mode does not have (X86_COMPAT_EMULATED), but the loads of segment registers.
static void lift_compat_only(Lift *l) {
    const X86Decoded *d = &l->d;
    unsigned v = l->osz, op = d->opcode;
    if (d->map == 1) {
        if (op == 0xa0 || op == 0xa8) compat_push_selector(l, v, read_segment(l, op == 0xa0 ? 4 : 5)); // PUSH FS, GS
        else if (op == 0xae && modrm_op(l) <= 1) lift_fxsave(l, modrm_op(l));
        else if (op == 0xae) lift_xsave(l, modrm_op(l));
        else lift_unimplemented(l); // XSAVEC, which no guest here has
        return;
    }
    switch (op) {
    case 0x06: case 0x0e: case 0x16: case 0x1e: // PUSH ES, CS, SS, DS
        compat_push_selector(l, v, read_segment(l, op >> 3));
        return;
    case 0x27: case 0x2f: case 0x37: case 0x3f: case 0xd4: case 0xd5: { // DAA DAS AAA AAS AAM AAD
        uint64_t base = d->imm_size ? field(l, d->imm_pos, 1) : 0;
        if (op == 0xd4 && !base) {
            trap(l, IR_TRAP_DIVIDE, l->pc, 0);
            return;
        }
        IrValue in = bin(l, IR_OR, lift_zext(l, lift_read_reg(l, X86_RAX, 2), IR_I64),
                         bin(l, IR_SHL, rflags(l), C64(l, 32)));
        IrValue out = ir_call(l->b, &bcd_helper, IR_I64, in, C64(l, op | base << 8), C64(l, 0));
        lift_write_reg(l, X86_RAX, 2, lift_zext(l, out, IR_I16));
        lift_set_flags_bits(l, bin(l, IR_SHR, out, C64(l, 32)));
        return;
    }
    case 0xd6: // SALC
        lift_write_reg(l, X86_RAX, 1, lift_zext(l, bin(l, IR_SUB, C32(l, 0), flag(l, X86_SLOT_CF)), IR_I8));
        return;
    case 0xce: // INTO
        ir_exit_if(l->b, lift_condition(l, 1), IR_TRAP_NONE, l->next);
        trap(l, IR_TRAP_BREAKPOINT, l->next, 4);
        return;
    case 0x62: { // BOUND r, m&m: #BR at the instruction
        LiftOperand m = lift_rm(l, v);
        if (!m.mem) {
            lift_illegal(l);
            return;
        }
        IrValue low = lift_read(l, &m), high = lift_load(l, lift_type(v), bin(l, IR_ADD, m.addr, C64(l, v)), 0);
        IrValue x = lift_read_reg(l, lift_modrm_reg(l), v);
        ir_exit_if(l->b, bin(l, IR_AND, cmp(l, IR_LES, low, x), cmp(l, IR_LES, x, high)), IR_TRAP_NONE, l->next);
        trap(l, IR_TRAP_BREAKPOINT, l->pc, 5);
        return;
    }
    case 0x63: { // ARPL r/m16, r16
        LiftOperand dst = lift_rm(l, 2);
        IrValue x = lift_read(l, &dst), three = C(l, IR_I16, 3);
        IrValue want = bin(l, IR_AND, lift_read_reg(l, lift_modrm_reg(l), 2), three);
        IrValue less = cmp(l, IR_LTU, bin(l, IR_AND, x, three), want);
        IrValue adjusted = bin(l, IR_OR, bin(l, IR_AND, x, C(l, IR_I16, 0xfffc)), want);
        // The CPU's read is no write yet: it writes when there is something to change.
        IrValue value = sel(l, less, adjusted, x);
        if (dst.mem) ir_store(l->b, dst.addr, value, dst.flags);
        else lift_write(l, &dst, value);
        lift_flag_z(l, less);
        return;
    }
    default:
        lift_unimplemented(l);
        return;
    }
}

static void lift_compat_insn(Lift *l, X86CompatKind ck) {
    const X86Decoded *d = &l->d;
    unsigned v = l->osz; // 2 or 4
    if (lift_segments(l)) return;
    switch (ck) {
    case X86_COMPAT_PUSH_REG: {
        unsigned r = d->opcode == 0xff ? modrm_rm(l) : (d->opcode & 7u);
        compat_push(l, v, lift_read_reg(l, r, v));
        return;
    }
    case X86_COMPAT_PUSH_IMM: {
        uint64_t val = d->opcode == 0x6a ? sext_bytes(field(l, d->imm_pos, 1), 1) : field(l, d->imm_pos, v);
        compat_push(l, v, lift_const(l, lift_type(v), val));
        return;
    }
    case X86_COMPAT_PUSH_MEM: {
        LiftOperand src = lift_rm(l, v);
        compat_push(l, v, lift_read(l, &src));
        return;
    }
    case X86_COMPAT_POP_REG: {
        unsigned r = d->opcode == 0x8f ? modrm_rm(l) : (d->opcode & 7u);
        lift_write_reg(l, r, v, compat_pop(l, v));
        return;
    }
    case X86_COMPAT_POP_MEM: {
        IrValue x = compat_pop(l, v); // the address is computed with ESP as it is after the pop
        LiftOperand dst = lift_rm(l, v);
        lift_write(l, &dst, x);
        return;
    }
    case X86_COMPAT_PUSHA: {
        IrValue orig_sp = lift_read_reg(l, X86_RSP, v);
        first_push(l, lift_zext(l, bin(l, IR_SUB, lift_read_reg(l, X86_RSP, 4), C32(l, v)), IR_I64), v);
        for (unsigned r = 0; r < 8; ++r)
            ir_put(l->b, pushed_slot(v, 8, r), r == X86_RSP ? orig_sp : lift_read_reg(l, r, v));
        compat_push_all(l, v, 8);
        return;
    }
    case X86_COMPAT_POPA: {
        IrValue vals[8];
        for (int r = 7; r >= 0; --r) vals[r] = compat_pop(l, v);
        for (unsigned r = 0; r < 8; ++r)
            if (r != X86_RSP) lift_write_reg(l, r, v, vals[r]);
        return;
    }
    case X86_COMPAT_PUSHF:
        compat_push(l, v, lift_zext(l, rflags(l), lift_type(v)));
        return;
    case X86_COMPAT_POPF: {
        IrValue f = lift_zext(l, compat_pop(l, v), IR_I64);
        if (v == 2) f = bin(l, IR_OR, f, bin(l, IR_AND, rflags(l), C64(l, ~UINT64_C(0xffff))));
        lift_set_flags_bits(l, f);
        set_flag(l, X86_SLOT_DF, bit(l, f, 10));
        lift_put(l, X86_SLOT_RFLAGS_REST,
                 bin(l, IR_OR, bin(l, IR_AND, f, C64(l, X86_FLAGS_KEPT)), C64(l, X86_FLAGS_FIXED)));
        return;
    }
    case X86_COMPAT_ENTER: {
        uint64_t alloc = field(l, d->imm_pos, 2);
        unsigned level = (unsigned)field(l, d->imm_pos + 2, 1) & 31u, n = level + 1;
        IrValue bp = lift_read_reg(l, X86_RBP, 4);
        IrValue frame = bin(l, IR_SUB, lift_read_reg(l, X86_RSP, 4), C32(l, 4));
        if (!level) {
            compat_push(l, 4, bp);
        } else {
            first_push(l, lift_zext(l, frame, IR_I64), 4);
            ir_put(l->b, pushed_slot(4, n, 0), bp);
            for (unsigned i = 1; i < level; ++i) {
                IrValue at = lift_zext(l, bin(l, IR_SUB, bp, C32(l, 4 * i)), IR_I64);
                ir_put(l->b, pushed_slot(4, n, i), lift_load(l, IR_I32, at, IR_MEM_STACK));
            }
            ir_put(l->b, pushed_slot(4, n, level), frame);
            if (level > 1)
                ir_call(l->b, &enter_helper, IR_VOID, lift_zext(l, bin(l, IR_SUB, bp, frame), IR_I64), C64(l, level), C64(l, 0));
            compat_push_all(l, 4, n);
        }
        lift_write_reg(l, X86_RBP, 4, frame);
        if (alloc) lift_write_reg(l, X86_RSP, 4, bin(l, IR_SUB, lift_read_reg(l, X86_RSP, 4), C32(l, alloc)));
        return;
    }
    case X86_COMPAT_LEAVE: {
        IrValue bp = lift_read_reg(l, X86_RBP, 4);
        lift_write_reg(l, X86_RSP, 4, bp);
        lift_write_reg(l, X86_RBP, v, compat_pop(l, v));
        return;
    }
    case X86_COMPAT_JMP_REL:
        jump(l, (uint32_t)(l->next + imm(l)));
        return;
    case X86_COMPAT_CALL_REL:
        compat_push(l, 4, PC32(l, (uint32_t)l->next));
        jump(l, (uint32_t)(l->next + imm(l)));
        return;
    case X86_COMPAT_JCC:
        branch(l, lift_condition(l, d->opcode & 15u), (uint32_t)(l->next + imm(l)));
        return;
    case X86_COMPAT_LOOP: {
        IrValue count = lift_read_reg(l, X86_RCX, 4), c;
        if (d->opcode == 0xe3) {
            c = cmp(l, IR_EQ, count, C32(l, 0));
        } else {
            IrValue left = bin(l, IR_SUB, count, C32(l, 1));
            lift_write_reg(l, X86_RCX, 4, left);
            c = cmp(l, IR_NE, left, C32(l, 0));
            if (d->opcode != 0xe2)
                c = bin(l, IR_AND, c, d->opcode == 0xe1 ? flag_zf(l) : not1(l, flag_zf(l)));
        }
        branch(l, c, (uint32_t)(l->next + imm(l)));
        return;
    }
    case X86_COMPAT_RET: {
        IrValue target = lift_zext(l, compat_pop(l, 4), IR_I64);
        if (d->opcode == 0xc2) {
            uint64_t extra = field(l, d->imm_pos, 2);
            lift_write_reg(l, X86_RSP, 4, bin(l, IR_ADD, lift_read_reg(l, X86_RSP, 4), C32(l, extra)));
        }
        jump_ind(l, target, IR_HINT_RETURN);
        return;
    }
    case X86_COMPAT_CALL_RM: {
        LiftOperand op = lift_rm(l, 4);
        IrValue target = lift_zext(l, lift_read(l, &op), IR_I64);
        compat_push(l, 4, PC32(l, (uint32_t)l->next));
        jump_ind(l, target, IR_HINT_CALL);
        return;
    }
    case X86_COMPAT_JMP_RM: {
        LiftOperand op = lift_rm(l, 4);
        IrValue target = lift_zext(l, lift_read(l, &op), IR_I64);
        jump_ind(l, target, 0);
        return;
    }
    case X86_COMPAT_EMULATED:
        lift_compat_only(l);
        return;
    case X86_COMPAT_INVALID:
        lift_illegal(l);
        return;
    default:
        lift_unimplemented(l);
        return;
    }
}

// One version of a block: `learns` is told what it needs, `assumes` is what it looks at first (NULL: neither).
static int lift_version(IrBlock *b, uint64_t pc, const X86LiftSource *src, const X86LiftOptions *options,
                        LiftX87Needs *learns, const LiftX87Needs *assumes) {
    ir_block_reset(b, pc);
    b->compat = options->compat ? 1 : 0;
    Lift l;
    memset(&l, 0, sizeof l);
    l.b = b;
    l.policy = options->policy;
    l.inline_float = options->inline_float != 0;
    l.inline_x87 = l.inline_float && options->may_retry;
    l.needs = learns;
    unsigned max = options->max_insns ? options->max_insns : X86_LIFT_MAX_INSNS;
    uint64_t cur = pc, start = pc; // the run of code (IrBlock.ranges) goes on from `start`
    int joined = 0;                // the instruction at cur is where a jump or branch went on
    for (unsigned n = 0;; ++n) {
        unsigned char code[16], lowered[16];
        size_t got = src->fetch(src->ctx, cur, code, 15);
        X86Decoded d, ld;
        int status = got == 0             ? X86_DECODE_CUT
                     : options->compat    ? x86_decode_compat(code, got, &d)
                                          : x86_decode(code, got, &d);
        int bad = status != 0;
        int rep_string = !bad && is_string(&d) && (memchr(code, 0xf3, d.prefix_end) || memchr(code, 0xf2, d.prefix_end));
        int new_page = ((cur ^ start) >> 12) != 0;
        if (n > 0 && (bad || rep_string || (new_page && (!options->superblock || b->nranges == IR_BLOCK_RANGES)))) {
            // A block ends before an instruction it cannot read whole, one on another page (but a
            // superblock's, which starts a run of code there), and a REP string instruction, which
            // is a block of its own; each starts the next block.
            ir_term_jump(b, cur);
            break;
        }
        if (n > 0 && (joined || new_page)) { // a run of code of its own
            b->ranges[b->nranges].pc = start = cur;
            b->ranges[b->nranges++].len = 0;
        }
        joined = 0;
        ir_begin_insn(b, cur);
        if (!n && assumes) lift_x87_assume(&l, assumes);
        if (bad) {
            l.pc = cur;
            // The length first, as the CPU: longer than 15 bytes is #GP(0) at the instruction,
            // whatever its prefixes (LOCK too); readable bytes that end before it a page fault at
            // the first one that is not (the worker says what is there, x86_cpu_fetch_fault); and
            // only then an instruction that is none #UD. Of one longer than 15 bytes whose 16th
            // cannot be fetched, a fetch fault there: x86_cpu_exit makes it the #GP(0) but on a
            // CPU that fetches that byte first (guest_cpu_x86_fetches_16th_byte), as the block
            // runs; the byte is in the block's code, so that the block is lifted again when it changes.
            if (status == X86_DECODE_TOO_LONG && (got = src->fetch(src->ctx, cur, code, 16)) < 16)
                trap(&l, IR_TRAP_FETCH, cur, cur + got);
            else if (status == X86_DECODE_TOO_LONG) trap(&l, IR_TRAP_GENERAL, cur, 0);
            else if (status == X86_DECODE_CUT) trap(&l, IR_TRAP_FETCH, cur, cur + got);
            else trap(&l, IR_TRAP_ILLEGAL, cur, 0);
            b->ranges[b->nranges - 1].len += (uint32_t)(got ? got : 1);
            break;
        }
        if (options->compat) {
            X86CompatKind ck = x86_compat_kind(&d);
            if (ck == X86_COMPAT_PLAIN && x86_compat_lower(code, &d, lowered, &ld) == 0) {
                begin(&l, cur, lowered, &ld);
                l.next = cur + d.len;
                l.compat = 1;
                GuestIsaRequirement req = x86_isa_requirement(&ld);
                GuestIsaAction action = guest_isa_action(l.policy, &req);
                if (action == GUEST_ISA_FORBID) lift_illegal(&l);
                else if (l.lock && !lockable(&l)) lift_illegal(&l);
                else if (ld.has_vex) lift_vex(&l);
                else {
                    l.legacy = action == GUEST_ISA_LEGACY;
                    lift_insn(&l);
                }
            } else {
                begin(&l, cur, code, &d);
                l.compat = 1;
                l.asz = d.has_67 ? 2 : 4;
                l.osz = d.has_66 ? 2 : 4;
                // VZEROUPPER and VZEROALL have no 64-bit form that leaves registers 8 to 15 alone:
                // their lift clears the ones 32-bit code has.
                GuestIsaRequirement req = x86_isa_requirement(&d);
                if (ck != X86_COMPAT_VZERO) lift_compat_insn(&l, ck);
                else if (guest_isa_action(l.policy, &req) == GUEST_ISA_FORBID) lift_illegal(&l);
                else lift_vex(&l);
            }
        } else {
            begin(&l, cur, code, &d);
            GuestIsaRequirement req = x86_isa_requirement(&d);
            GuestIsaAction action = guest_isa_action(l.policy, &req);
            if (action == GUEST_ISA_FORBID) lift_illegal(&l);
            else if (l.lock && !lockable(&l)) lift_illegal(&l);
            else if (d.has_vex) lift_vex(&l); // AVX, AVX2, FMA, F16C, BMI1, BMI2 (lift_avx.c)
            else {
                l.legacy = action == GUEST_ISA_LEGACY;
                lift_insn(&l);
            }
        }
        end_insn(&l);
        b->ranges[b->nranges - 1].len += (uint32_t)(l.next - cur);
        cur = l.next;
        if (b->oom) break;
        if (l.ended) {
            if (!options->superblock || (options->stop_at_call && b->term.hint == IR_HINT_CALL) ||
                n + 1 >= max || !go_on(&l, src, options, &cur))
                break;
            joined = 1;
            continue;
        }
        if (n + 1 >= max || ir_cut_at(options->cuts, cur)) {
            ir_term_jump(b, cur);
            break;
        }
    }
    lift_x87_learnt(&l);
    b->len = b->ranges[0].len;
    if (b->oom) return -1;
    if (!options->no_optimize) ir_optimize(b);
    return b->oom ? -1 : 0;
}

int x86_lift_block(IrBlock *b, uint64_t pc, const X86LiftSource *src, const X86LiftOptions *options) {
    static const X86LiftOptions defaults = {0};
    if (!options) options = &defaults;
    if (!options->versions || !options->inline_float || !options->may_retry) return lift_version(b, pc, src, options, NULL, NULL);
    LiftX87Needs needs = {0};
    if (lift_version(b, pc, src, options, &needs, NULL)) return -1;
    if (!needs.known) return 0;
    IrBlock *full = ir_block_full_room(b);
    if (!full) return -1;
    // The version there is becomes the full one, and b has the other's room.
    IrBlock learnt = *b;
    *b = *full, *full = learnt;
    b->full_room = full, full->full_room = NULL;
    if (lift_version(b, pc, src, options, NULL, &needs)) return -1;
    b->full = full;
    return 0;
}

// ---- Undefined flags -------------------------------------------------------------------------

enum { CF = X86_FLAG_CF, PF = X86_FLAG_PF, AF = X86_FLAG_AF, ZF = X86_FLAG_ZF, SF = X86_FLAG_SF, OF = X86_FLAG_OF };

uint32_t x86_lift_undefined_flags(const unsigned char *bytes, const X86Decoded *d) {
    unsigned op = d->opcode, reg = (d->modrm >> 3) & 7u;
    unsigned osz = (d->ext & 8u) ? 8 : d->has_66 ? 2 : 4;
    if (d->has_vex) { // BMI1, BMI2
        if (d->map != 2 || d->pp != X86_PP_NONE) return 0;
        if (op == 0xf2 || op == 0xf3 || op == 0xf5) return AF | PF; // ANDN; BLSR, BLSMSK, BLSI; BZHI
        if (op == 0xf7) return AF | SF | PF;                        // BEXTR
        return 0;
    }
    if (d->map == 0) {
        if (op < 0x40 && (op & 7) < 6) {
            unsigned a = op >> 3;
            return a == 1 || a == 4 || a == 6 ? AF : 0;
        }
        if (op == 0x80 || op == 0x81 || op == 0x83) return reg == 1 || reg == 4 || reg == 6 ? AF : 0;
        if (op == 0x84 || op == 0x85 || op == 0xa8 || op == 0xa9) return AF;
        if (op == 0x69 || op == 0x6b) return SF | ZF | AF | PF;
        if (op == 0xf6 || op == 0xf7) {
            if (reg <= 1) return AF;
            if (reg == 4 || reg == 5) return SF | ZF | AF | PF;
            if (reg >= 6) return CF | PF | AF | ZF | SF | OF;
            return 0;
        }
        if (op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3)) {
            unsigned size = op & 1 ? osz : 1;
            int known = op == 0xd0 || op == 0xd1 || op == 0xc0 || op == 0xc1;
            unsigned count = op == 0xd0 || op == 0xd1 ? 1 : op <= 0xc1 ? bytes[d->imm_pos] : 2;
            count &= size == 8 ? 63 : 31;
            if (known && count == 0) return 0;
            uint32_t u = count == 1 ? 0 : OF;
            if (reg >= 4) u |= AF;
            if (reg >= 4 && reg != 7 && (!known || count > 8 * size)) u |= CF; // shifted past the operand
            if (reg >= 4 && reg != 7 && !known && size < 4) u |= CF;
            return u;
        }
        return 0;
    }
    if (d->map == 1) {
        if (op == 0xaf) return SF | ZF | AF | PF;
        if (op == 0xa3 || op == 0xab || op == 0xb3 || op == 0xbb || op == 0xba) return OF | SF | AF | PF;
        if (op == 0xbc || op == 0xbd) return (d->pp == X86_PP_F3 ? 0 : CF) | OF | SF | AF | PF; // TZCNT, LZCNT; BSF, BSR
        if (op == 0xa4 || op == 0xa5 || op == 0xac || op == 0xad) {
            int known = op == 0xa4 || op == 0xac;
            unsigned count = known ? bytes[d->imm_pos] & (osz == 8 ? 63 : 31) : 2;
            if (known && count == 0) return 0;
            uint32_t u = AF | (count == 1 ? 0 : OF);
            if (osz == 2 && (!known || count > 16)) u |= CF | PF | ZF | SF | OF;
            return u;
        }
    }
    return 0;
}

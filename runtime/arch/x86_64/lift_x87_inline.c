// The common x87 instructions as IR operations, for the tiers that compile (lift_internal.h,
// X86LiftOptions.may_retry; refactor/37-ir.md, section 11.7). Within a block the registers are
// values of the IR: a payload and a tag each (x87.h, "Values"), so that a push, a pop or FXCH only
// renames them, and what the state's image has is put as any other slot, at the end of each
// instruction (most of those PUTs are cold: ir.h, IR_OP_COLD).
//
// Arithmetic is the IR's on doubles, where that gives the bits, the exceptions and C1 the x87 gives
// (each instruction says when below), and else the value helpers' (x87.h), behind CALL_IFs. What
// is neither (a stack fault, an exception that is not masked) leaves the block before the
// instruction (IR_TRAP_RETRY), which the interpreter then runs through x86_x87_helper.
//
// All that is much for each instruction, and hardly ever needed. So a block can be lifted twice
// (X86LiftOptions.versions; refactor/37-ir.md, section 11.8): as above, which also says what the block
// needs of the registers it finds, and assuming that and the usual control word (LiftX87.assumes).
// The second looks at both once, at its start. All its values are doubles then, an operation is one
// on doubles and a look at the result's exponent, and a value that does not fit leaves the block
// before the instruction (fits), rather than being computed another way beside it.

#include "lift_internal.h"
#include "x87.h"

enum {
    FLAG_PE = 0x20, FLAGS = 0x3f, FLAG_SF = 0x40, FLAG_PENDING = 0x8080, // ES and B
    CC_C0 = 0x100, CC_C1 = 0x200, CC_C2 = 0x400, CC_C3 = 0x4000, CC = CC_C0 | CC_C1 | CC_C2 | CC_C3,
    TOP = 0x3800, TOP_SHIFT = 11,
    CONTROL_KEPT = 0x1f3f, CONTROL_ONE = 0x40, // FLDCW's (x87.c)
    CONTROL_PC = 0x300, PC_24 = 0, PC_53 = 0x200, CONTROL_RC = 0xc00, RC_DOWN = 0x400, RC_UP = 0x800, RC_ZERO = 0xc00,
};
#define SIGN (UINT64_C(1) << 63)
#define HIDDEN (UINT64_C(1) << 52)
#define TWO52 UINT64_C(0x4330000000000000)
#define ONE UINT64_C(0x3ff0000000000000)

typedef struct {
    IrValue payload, tag; // i64; IR_NONE: still in the state only (LiftX87.reg)
    int is_double;        // the tag is TAG_DOUBLE, known as the block is lifted
    uint8_t from, is_short; // LiftX87.reg's
} Value;

static IrValue K32(Lift *l, uint32_t v) { return lift_const(l, IR_I32, v); }
static IrValue K64(Lift *l, uint64_t v) { return lift_const(l, IR_I64, v); }
static IrValue bin(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_bin(l->b, op, x, y); }
static IrValue cmp(Lift *l, IrOpcode op, IrValue x, IrValue y) { return ir_cmp(l->b, op, x, y); }
static IrValue sel(Lift *l, IrValue c, IrValue x, IrValue y) { return ir_select(l->b, c, x, y); }
static IrValue conv(Lift *l, IrOpcode op, IrType to, IrValue x) { return ir_conv(l->b, op, to, x); }

// Conditions (i32, 0 or 1), where IR_NONE is one that always holds.
static IrValue both(Lift *l, IrValue x, IrValue y) { return x == IR_NONE ? y : y == IR_NONE ? x : bin(l, IR_AND, x, y); }
static IrValue either(Lift *l, IrValue x, IrValue y) { return x == IR_NONE || y == IR_NONE ? IR_NONE : bin(l, IR_OR, x, y); }
static IrValue masked_is(Lift *l, IrValue v, uint32_t mask, uint32_t want) {
    return cmp(l, IR_EQ, bin(l, IR_AND, v, K32(l, mask)), K32(l, want));
}

// ---- The state in the block ------------------------------------------------------------------------

static unsigned place(const LiftX87 *x, unsigned i) { return (i + x->turned) & 7; }

static void operands_of(Lift *l, IrValue all) {
    l->x87.all_operands = all;
    l->x87.fop = lift_get(l, IR_I16, X86_SLOT_FOP);
    l->x87.fdp = lift_get(l, IR_I64, X86_SLOT_FDP);
}

static LiftX87 *start(Lift *l, IrValue fcw, IrValue fsw) {
    LiftX87 *x = &l->x87;
    *x = (LiftX87){0};
    x->on = 1;
    x->fcw = fcw;
    x->top = bin(l, IR_AND, fsw, K32(l, TOP));
    x->cc = bin(l, IR_AND, fsw, K32(l, CC & ~CC_C1)), x->c1 = bin(l, IR_AND, fsw, K32(l, CC_C1));
    x->flags = bin(l, IR_AND, fsw, K32(l, FLAGS | FLAG_SF | FLAG_PENDING));
    x->ftw = lift_zext(l, lift_get(l, IR_I8, X86_SLOT_FTW), IR_I32);
    x->valid_bits = x->exact_control = x->pc24 = x->pc53 = x->least = x->count = IR_NONE;
    for (unsigned p = 0; p < 8; ++p) x->reg[p].payload = IR_NONE;
    return x;
}

// Before an instruction: the control and status words, as this block has them.
static LiftX87 *open(Lift *l) {
    LiftX87 *x = &l->x87;
    if (x->on) return x;
    IrValue fsw = lift_zext(l, lift_get(l, IR_I16, X86_SLOT_FSW), IR_I32);
    start(l, lift_zext(l, lift_get(l, IR_I16, X86_SLOT_FCW), IR_I32), fsw);
    operands_of(l, lift_get(l, IR_I32, X86_SLOT_X87_OPERANDS));
    if (l->needs && !l->synced) {
        x->learns = 1;
        IrValue hold = lift_get(l, IR_I32, X86_SLOT_X87_HOLD);
        lift_put(l, X86_SLOT_X87_HOLD, bin(l, IR_SUB, hold, cmp(l, IR_NE, hold, K32(l, 0))));
    }
    return x;
}

static void load_register(Lift *l, unsigned p) { // which is where it was: no turn before every one is loaded
    if (l->x87.reg[p].payload != IR_NONE) return;
    l->x87.reg[p].payload = lift_get(l, IR_I64, X86_SLOT_MM(p));
    l->x87.reg[p].tag = lift_get(l, IR_I64, X86_SLOT_MM(p) + 8);
    l->x87.reg[p].is_double = 0;
    l->x87.reg[p].from = (uint8_t)(p + 1), l->x87.reg[p].is_short = 0;
}

static Value get(Lift *l, unsigned i) {
    unsigned p = place(&l->x87, i);
    load_register(l, p);
    return (Value){l->x87.reg[p].payload, l->x87.reg[p].tag, l->x87.reg[p].is_double, l->x87.reg[p].from, l->x87.reg[p].is_short};
}
// ST(i) for an instruction that looks at the number, not only moves it: a double is what it assumes.
static Value read(Lift *l, unsigned i) {
    Value v = get(l, i);
    if (l->x87.learns && v.from) l->needs->doubles |= (uint8_t)(1u << (v.from - 1));
    return v;
}

static void set(Lift *l, unsigned i, Value v) {
    unsigned p = place(&l->x87, i);
    l->x87.reg[p].payload = v.payload, l->x87.reg[p].tag = v.tag, l->x87.reg[p].is_double = (uint8_t)v.is_double;
    l->x87.reg[p].from = v.from, l->x87.reg[p].is_short = v.is_short;
}

// Every register's number changes. A block that assumes knows which are empty: what is left in those
// is then not kept in its place (close).
static void turn(Lift *l, unsigned by) {
    l->x87.moved = 1;
    for (unsigned p = 0; p < 8; ++p)
        if (!l->x87.assumes || (l->x87.valid & 1u << p)) load_register(l, p);
    l->x87.turned = (l->x87.turned + by) & 7;
}

static void push(Lift *l, Value v) { // onto an empty register
    turn(l, 7);
    set(l, 0, v);
    unsigned bit = 1u << place(&l->x87, 0);
    l->x87.valid |= bit, l->x87.empty &= ~bit, l->x87.changed ^= bit;
}

static void pop(Lift *l) { // a valid one
    unsigned bit = 1u << place(&l->x87, 0);
    l->x87.valid &= ~bit, l->x87.empty |= bit, l->x87.changed ^= bit;
    turn(l, 1);
}

// Whether the block knows ST(i) not to be what an instruction needs: a stack fault for certain.
static int faults(Lift *l, unsigned i, int empty) {
    unsigned bit = 1u << place(&l->x87, i);
    return ((empty ? l->x87.valid : l->x87.empty) & bit) != 0;
}

// What an instruction needs of the stack: registers that are valid, and one that is empty (-1:
// none), else it leaves the block. -1 when they are known not to be so.
static int need(Lift *l, int valid0, int valid1, int empty) {
    LiftX87 *x = &l->x87;
    unsigned mask = 0, want = 0;
    const struct {
        int i, valid;
    } needs[3] = {{valid0, 1}, {valid1, 1}, {empty, 0}};
    for (unsigned k = 0; k < 3; ++k)
        if (needs[k].i >= 0 && faults(l, (unsigned)needs[k].i, !needs[k].valid)) return -1;
    for (unsigned k = 0; k < 3; ++k) {
        if (needs[k].i < 0) continue;
        unsigned bit = 1u << place(x, (unsigned)needs[k].i);
        if ((x->valid | x->empty) & bit) continue;
        mask |= bit;
        if (needs[k].valid) want |= bit, x->valid |= bit;
        else x->empty |= bit;
    }
    if (!mask) return 0;
    if (x->learns) l->needs->valid |= (uint8_t)want, l->needs->empty |= (uint8_t)(mask & ~want);
    if (x->valid_bits == IR_NONE) { // the tag word from the top of the stack on, as the block found it
        IrValue twice = bin(l, IR_OR, x->ftw, bin(l, IR_SHL, x->ftw, K32(l, 8)));
        x->valid_bits = bin(l, IR_SHR, twice, bin(l, IR_SHR, x->top, K32(l, TOP_SHIFT)));
    }
    ir_exit_if(l->b, cmp(l, IR_NE, bin(l, IR_AND, x->valid_bits, K32(l, mask)), K32(l, want)), IR_TRAP_RETRY, 0);
    return 0;
}

// After an instruction: what it changed, to be put. A control instruction leaves FIP, FOP and FDP.
static void close(Lift *l, int control, unsigned fop, IrValue addr) {
    LiftX87 *x = &l->x87;
    IrValue top = x->top, ftw = x->ftw;
    if (x->turned) top = bin(l, IR_AND, bin(l, IR_ADD, top, K32(l, x->turned << TOP_SHIFT)), K32(l, TOP));
    if (x->changed) {
        IrValue shift = bin(l, IR_SHR, x->top, K32(l, TOP_SHIFT));
        ftw = bin(l, IR_XOR, ftw, bin(l, IR_SHR, bin(l, IR_SHL, K32(l, x->changed * 0x101u), shift), K32(l, 8)));
    }
    lift_put(l, X86_SLOT_FSW, lift_zext(l, bin(l, IR_OR, bin(l, IR_OR, bin(l, IR_OR, x->flags, x->cc), x->c1), top), IR_I16));
    lift_put(l, X86_SLOT_FTW, lift_zext(l, ftw, IR_I8));
    for (unsigned i = 0; i < 8; ++i) {
        unsigned p = place(x, i);
        if (x->reg[p].payload == IR_NONE || (x->assumes && !(x->valid & 1u << p))) continue;
        lift_put(l, X86_SLOT_MM(i), x->reg[p].payload);
        lift_put(l, X86_SLOT_MM(i) + 8, x->reg[p].tag);
    }
    if (control) return;
    lift_put(l, X86_SLOT_FIP, K64(l, l->pc));
    if (x->assumes) return; // X86CpuState.x87_operands is 0
    lift_put(l, X86_SLOT_FOP, sel(l, x->all_operands, lift_const(l, IR_I16, fop), x->fop));
    if (addr != IR_NONE) x->fdp = sel(l, x->all_operands, addr, x->fdp);
    lift_put(l, X86_SLOT_FDP, x->fdp);
}

// C1: `up`, a condition, or IR_NONE for 0. Apart from the other condition codes, which most instructions
// leave as they are: each sets C1, so that one's is cold, needed only where the block ends before the next.
static void set_c1(Lift *l, IrValue up) { l->x87.c1 = up == IR_NONE ? K32(l, 0) : bin(l, IR_SHL, up, K32(l, 9)); }
// Of a comparison: C1 0.
static void set_cc(Lift *l, IrValue cc) { l->x87.cc = cc, set_c1(l, IR_NONE); }

// ---- The control word --------------------------------------------------------------------------------

// Whether an inexact result to nearest changes nothing but C1: RC to nearest, PE masked, and set
// already (it is sticky; the value helpers set it the first time).
static IrValue rounds_quietly(Lift *l) {
    LiftX87 *x = &l->x87;
    if (x->assumes) return IR_NONE;
    if (x->exact_control == IR_NONE)
        x->exact_control = both(l, masked_is(l, x->fcw, CONTROL_RC | FLAG_PE, FLAG_PE), masked_is(l, x->flags, FLAG_PE, FLAG_PE));
    return x->exact_control;
}
static IrValue to_single(Lift *l) {
    if (l->x87.pc24 == IR_NONE) l->x87.pc24 = masked_is(l, l->x87.fcw, CONTROL_PC, PC_24);
    return l->x87.pc24;
}
static IrValue to_double(Lift *l) {
    if (l->x87.pc53 == IR_NONE) l->x87.pc53 = masked_is(l, l->x87.fcw, CONTROL_PC, PC_53);
    return l->x87.pc53;
}
// The control word or the exceptions' flags change: what was assumed of them does not hold on.
static void control_changes(Lift *l) {
    LiftX87 *x = &l->x87;
    if (x->assumes) operands_of(l, K32(l, 0));
    x->assumes = 0;
    x->exact_control = x->pc24 = x->pc53 = IR_NONE;
}

// ---- Doubles ------------------------------------------------------------------------------------------

static IrValue is_double(Lift *l, Value v) { return v.is_double ? IR_NONE : cmp(l, IR_EQ, v.tag, K64(l, X86_X87_TAG_DOUBLE)); }
static Value a_double(Lift *l, IrValue bits) { return (Value){bits, K64(l, X86_X87_TAG_DOUBLE), 1, 0, 0}; }

static IrValue twice(Lift *l, IrValue bits) { return bin(l, IR_SHL, bits, K64(l, 1)); } // without the sign
static IrValue is_zero(Lift *l, IrValue bits) { return cmp(l, IR_EQ, twice(l, bits), K64(l, 0)); }
// An exponent within TAG_DOUBLE's.
static IrValue in_range(Lift *l, IrValue bits) {
    const uint64_t least = (uint64_t)(X86_X87_DOUBLE_MIN - 0x3c00) << 53, count = X86_X87_DOUBLE_MAX - X86_X87_DOUBLE_MIN + 1;
    return cmp(l, IR_LTU, bin(l, IR_SUB, twice(l, bits), K64(l, least)), K64(l, count << 53));
}
static IrValue fits_tag(Lift *l, IrValue bits) { return bin(l, IR_OR, in_range(l, bits), is_zero(l, bits)); }
static IrValue magnitude(Lift *l, IrValue bits) { return bin(l, IR_AND, bits, K64(l, SIGN - 1)); }
static IrValue sign(Lift *l, IrValue bits) { return bin(l, IR_AND, bits, K64(l, SIGN)); }
static IrValue mantissa(Lift *l, IrValue bits) { return bin(l, IR_OR, bin(l, IR_AND, bits, K64(l, HIDDEN - 1)), K64(l, HIDDEN)); }
static IrValue exponent(Lift *l, IrValue bits) { return bin(l, IR_SHR, twice(l, bits), K64(l, 53)); } // biased

// ---- The exact path ------------------------------------------------------------------------------------

typedef struct {
    IrValue payload, tag; // zeros where it did not run
} Exact;

// The value helper (x87.h) of `op` where `when` holds. An exception that is not masked leaves.
static Exact exact(Lift *l, IrValue when, unsigned op, Value a, Value b) {
    IrValue zero = K64(l, 0), desc = K64(l, X86_X87_VALUE_CALL | op), outcome;
    desc = bin(l, IR_OR, desc, bin(l, IR_SHL, lift_zext(l, l->x87.fcw, IR_I64), K64(l, X86_X87_VALUE_FCW_SHIFT)));
    desc = bin(l, IR_OR, desc, bin(l, IR_SHL, a.tag, K64(l, X86_X87_VALUE_TAG_A_SHIFT)));
    desc = bin(l, IR_OR, desc, bin(l, IR_SHL, b.tag, K64(l, X86_X87_VALUE_TAG_B_SHIFT)));
    Exact e;
    if (when == IR_NONE) {
        e.payload = ir_call(l->b, &x86_x87_value_helper, IR_I64, a.payload, b.payload, desc);
        outcome = ir_get(l->b, IR_I64, X86_SLOT_X87_OUTCOME);
    } else {
        e.payload = ir_call_if(l->b, sel(l, when, desc, zero), &x86_x87_value_helper, IR_I64, a.payload, b.payload);
        outcome = sel(l, when, ir_get(l->b, IR_I64, X86_SLOT_X87_OUTCOME), zero);
    }
    ir_exit_if(l->b, cmp(l, IR_LTS, outcome, zero), IR_TRAP_RETRY, 0); // X86_X87_OUTCOME_STOPS
    IrValue status = conv(l, IR_TRUNC, IR_I32, bin(l, IR_SHR, outcome, K64(l, X86_X87_OUTCOME_STATUS_SHIFT)));
    e.tag = bin(l, IR_AND, outcome, K64(l, X86_X87_OUTCOME_TAG));
    l->x87.flags = bin(l, IR_OR, l->x87.flags, bin(l, IR_AND, status, K32(l, FLAGS)));
    l->x87.status = bin(l, IR_AND, status, K32(l, CC));
    return e;
}

// C1 after an exact path that ran where `slow` (IR_NONE: always), else as set_c1.
static void set_c1_exact(Lift *l, IrValue slow, IrValue up) {
    set_c1(l, up);
    IrValue c1 = bin(l, IR_AND, l->x87.status, K32(l, CC_C1));
    l->x87.c1 = slow == IR_NONE ? c1 : sel(l, slow, c1, l->x87.c1);
}
static IrValue unless(Lift *l, IrValue fast) { return cmp(l, IR_EQ, fast, K32(l, 0)); }

static Value nothing(Lift *l) { return (Value){K64(l, 0), K64(l, 0), 0, 0, 0}; }

// Where the block assumes: it leaves before the instruction where `a` and `b` (IR_NONE: always) hold.
// The rarer goes first: a back end need not look at the other then.
static void leave_where(Lift *l, IrValue a, IrValue b) { ir_exit_if(l->b, both(l, a, b), IR_TRAP_RETRY, 0); }

// The result of an instruction: `fast`, a double, where `holds`, else op's of a and b. Sets C1.
static Value result(Lift *l, IrValue holds, IrValue fast, IrValue up, unsigned op, Value a, Value b) {
    if (holds == IR_NONE) {
        set_c1(l, up);
        return a_double(l, fast);
    }
    IrValue slow = unless(l, holds);
    Exact e = exact(l, slow, op, a, b);
    set_c1_exact(l, slow, up);
    return (Value){sel(l, slow, e.payload, fast), sel(l, slow, e.tag, K64(l, X86_X87_TAG_DOUBLE)), 0, 0, 0};
}
static Value exact_result(Lift *l, unsigned op, Value a, Value b) {
    Exact e = exact(l, IR_NONE, op, a, b);
    set_c1_exact(l, IR_NONE, IR_NONE);
    return (Value){e.payload, e.tag, 0, 0, 0};
}

// ---- Memory operands -------------------------------------------------------------------------------------

typedef struct {
    Value value;     // as the exact path takes it
    IrValue bits;    // the double it is, where `holds`
    IrValue holds;
    int single;      // it has a single's digits
} Operand;

// The exponent of `bits` is not in TAG_DOUBLE's range, and it is no zero: two conditions.
static void leave_unless_fits(Lift *l, IrValue bits) {
    const uint64_t least = (uint64_t)(X86_X87_DOUBLE_MIN - 0x3c00) << 53, count = X86_X87_DOUBLE_MAX - X86_X87_DOUBLE_MIN + 1;
    IrValue v = twice(l, bits);
    leave_where(l, cmp(l, IR_LEU, K64(l, count << 53), bin(l, IR_SUB, v, K64(l, least))), cmp(l, IR_NE, v, K64(l, 0)));
}

// memory_operand's where the block assumes: a double, or the block leaves.
static Operand assumed_operand(Lift *l, const LiftOperand *m, unsigned op, int wide_integer) {
    Operand o = {.holds = IR_NONE};
    if (wide_integer) {
        IrValue v = lift_load(l, IR_I64, m->addr, m->flags);
        leave_where(l, cmp(l, IR_LTU, K64(l, UINT64_C(1) << 54), bin(l, IR_ADD, v, K64(l, UINT64_C(1) << 53))), IR_NONE);
        o.bits = conv(l, IR_SITOF, IR_I64, v);
    } else if ((op & 6) == 0) {
        IrValue v = lift_load(l, IR_I32, m->addr, m->flags), v2 = bin(l, IR_SHL, v, K32(l, 1));
        leave_where(l, cmp(l, IR_LEU, K32(l, 254u << 24), bin(l, IR_SUB, v2, K32(l, 1u << 24))), cmp(l, IR_NE, v2, K32(l, 0)));
        o.bits = conv(l, IR_FCVT, IR_I64, v);
        o.single = 1;
    } else if ((op & 6) == 4) {
        o.bits = lift_load(l, IR_I64, m->addr, m->flags);
        leave_unless_fits(l, o.bits);
    } else {
        o.single = (op & 6) == 6;
        IrValue v = lift_load(l, o.single ? IR_I16 : IR_I32, m->addr, m->flags);
        o.bits = conv(l, IR_SITOF, IR_I64, o.single ? lift_sext(l, v, IR_I32) : v);
    }
    o.value = a_double(l, o.bits), o.value.is_short = (uint8_t)o.single;
    return o;
}

// The operand of D8, DA, DC and DE, and of FLD and FILD: opcode bits 1 and 2, and FILD's m64.
static Operand memory_operand(Lift *l, const LiftOperand *m, unsigned op, int wide_integer) {
    if (l->x87.assumes) return assumed_operand(l, m, op, wide_integer);
    Operand o = {0};
    o.holds = IR_NONE;
    if (wide_integer) {
        IrValue v = lift_load(l, IR_I64, m->addr, m->flags);
        o.value = (Value){v, K64(l, X86_X87_TAG_DOUBLE), 0, 0, 0}; // LOAD_INTEGER's
        o.bits = conv(l, IR_SITOF, IR_I64, v);
        o.holds = cmp(l, IR_LEU, bin(l, IR_ADD, v, K64(l, UINT64_C(1) << 53)), K64(l, UINT64_C(1) << 54));
        return o;
    }
    switch (op & 6) {
    case 0: { // a single: any normal one is a double of TAG_DOUBLE's range
        IrValue v = lift_load(l, IR_I32, m->addr, m->flags), v2 = bin(l, IR_SHL, v, K32(l, 1));
        o.value = (Value){lift_zext(l, v, IR_I64), K64(l, X86_X87_TAG_SINGLE), 0, 0, 0};
        o.bits = conv(l, IR_FCVT, IR_I64, v);
        o.holds = bin(l, IR_OR, cmp(l, IR_LTU, bin(l, IR_SUB, v2, K32(l, 1u << 24)), K32(l, 254u << 24)),
                      cmp(l, IR_EQ, v2, K32(l, 0)));
        o.single = 1;
        return o;
    }
    case 4: {
        IrValue v = lift_load(l, IR_I64, m->addr, m->flags);
        o.value = (Value){v, K64(l, X86_X87_TAG_LOADED), 0, 0, 0};
        o.bits = v;
        o.holds = fits_tag(l, v);
        return o;
    }
    default: { // an integer of 32 (DA, DB) or 16 bits (DE, DF): exact
        int half = (op & 6) == 6;
        IrValue v = lift_load(l, half ? IR_I16 : IR_I32, m->addr, m->flags);
        o.bits = conv(l, IR_SITOF, IR_I64, half ? lift_sext(l, v, IR_I32) : v);
        o.value = a_double(l, o.bits);
        o.single = half;
        return o;
    }
    }
}

static Operand register_operand(Lift *l, unsigned i) {
    Value v = read(l, i);
    return (Operand){v, v.payload, is_double(l, v), v.is_short};
}

// ---- Arithmetic --------------------------------------------------------------------------------------------

// Whether sum r = x + y, rounded to nearest, is larger in magnitude than x + y: the error, exactly
// (Knuth's TwoSum), has the other sign.
static IrValue sum_up(Lift *l, IrValue x, IrValue y, IrValue r) {
    IrValue y1 = bin(l, IR_FSUB, r, x), x1 = bin(l, IR_FSUB, r, y1);
    IrValue error = bin(l, IR_FADD, bin(l, IR_FSUB, x, x1), bin(l, IR_FSUB, y, y1));
    return both(l, cmp(l, IR_NE, twice(l, error), K64(l, 0)), cmp(l, IR_LTS, bin(l, IR_XOR, error, r), K64(l, 0)));
}
// Whether p1 * p2, a product of significands, is above m << (52 + shift): their difference is less
// than 2^63, so that 64 bits say it.
static IrValue product_above(Lift *l, IrValue p1, IrValue p2, IrValue m, IrValue shift) {
    IrValue scaled = bin(l, IR_SHL, m, bin(l, IR_ADD, shift, K64(l, 52)));
    return cmp(l, IR_LTS, K64(l, 0), bin(l, IR_SUB, bin(l, IR_MUL, p1, p2), scaled));
}

// The double of r's digits rounded to 24, as the precision control does; right where within_single.
static IrValue to_24_digits(Lift *l, IrValue r) { return conv(l, IR_FCVT, IR_I64, conv(l, IR_FCVT, IR_I32, r)); }
// r is a zero, or has the exponent of a normal single, below the largest.
static IrValue within_single(Lift *l, IrValue r) {
    IrValue inside = cmp(l, IR_LTU, bin(l, IR_SUB, twice(l, r), K64(l, (uint64_t)(1023 - 126) << 53)), K64(l, UINT64_C(253) << 53));
    return bin(l, IR_OR, inside, is_zero(l, r));
}
// Whether rounding a result to a double, of the exact one of operands with these `digits`, gives
// what the precision control asks for: to 53 digits, or to 24 of operands that have no more, when
// rounding to 53 first changes nothing (53 >= 2 * 24 + 2). `exact`: of such operands there is
// nothing to round to 53, so to 64 digits it is the same (their product).
static IrValue rounded_once(Lift *l, IrValue digits, IrValue r, int exact) {
    IrValue narrow = cmp(l, IR_EQ, bin(l, IR_SHL, digits, K64(l, 35)), K64(l, 0));
    IrValue single = to_single(l), within = within_single(l, r);
    return either(l, to_double(l), both(l, narrow, exact ? either(l, unless(l, single), within) : both(l, single, within)));
}

// Where the block assumes. r, an operation on doubles rounded to 53 digits, is what the precision
// control asks for, or `v`, r rounded to 24, when it does for 24: but where the exact result is a tie
// between two numbers of 24 digits, or was so near one that rounding to 53 made it one. A tie is so
// itself where r has all of its digits, as of operands of 24 digits each (rounded_once; what a sum of
// such loses is no tie's), so that only for `wide` ones (IR_NONE: they are not) the two are not told
// apart. And its exponent: within a single's normal ones or TAG_DOUBLE's.
static void leave_unless_rounded_once(Lift *l, IrValue r, IrValue wide) {
    LiftX87 *x = &l->x87;
    const uint64_t least = (uint64_t)(X86_X87_DOUBLE_MIN - 0x3c00) << 53, count = X86_X87_DOUBLE_MAX - X86_X87_DOUBLE_MIN + 1;
    if (x->least == IR_NONE) {
        x->least = sel(l, to_single(l), K64(l, (uint64_t)(1023 - 126) << 53), K64(l, least));
        x->count = sel(l, to_single(l), K64(l, UINT64_C(253) << 53), K64(l, count << 53));
    }
    IrValue v = twice(l, r);
    leave_where(l, cmp(l, IR_LEU, x->count, bin(l, IR_SUB, v, x->least)), cmp(l, IR_NE, v, K64(l, 0)));
    if (wide == IR_NONE) return;
    const uint64_t below = (UINT64_C(1) << 29) - 1; // the digits 24 do not have
    leave_where(l, cmp(l, IR_EQ, bin(l, IR_AND, r, K64(l, below)), K64(l, UINT64_C(1) << 28)),
                both(l, to_single(l), cmp(l, IR_NE, bin(l, IR_AND, wide, K64(l, below)), K64(l, 0))));
}

// Where the operation on doubles gives the x87's result: operands of TAG_DOUBLE, a result of it,
// to nearest with PE masked and set, and rounded_once.
static Value arithmetic(Lift *l, unsigned op, Operand a, Operand b) {
    IrValue x = a.bits, y = b.bits, r, up;
    if (op == X86_X87_SUBR || op == X86_X87_DIVR) x = b.bits, y = a.bits;
    IrValue ex = exponent(l, x), ey = exponent(l, y), bias = K64(l, 1023);
    switch (op) {
    case X86_X87_ADD: r = bin(l, IR_FADD, x, y); break;
    case X86_X87_MUL: r = bin(l, IR_FMUL, x, y); break;
    case X86_X87_DIV: case X86_X87_DIVR: r = bin(l, IR_FDIV, x, y); break;
    default: r = bin(l, IR_FSUB, x, y); break;
    }
    IrValue v = sel(l, to_single(l), to_24_digits(l, r), r);
    // C1: which way it was rounded. Mostly cold.
    IrValue er = exponent(l, r);
    switch (op) {
    case X86_X87_ADD: up = sum_up(l, x, y, r); break;
    case X86_X87_SUB: case X86_X87_SUBR: up = sum_up(l, x, bin(l, IR_XOR, y, K64(l, SIGN)), r); break;
    case X86_X87_MUL: // r's significand << (52 or 53) against the product
        up = cmp(l, IR_LTS, bin(l, IR_SUB, bin(l, IR_MUL, mantissa(l, x), mantissa(l, y)),
                                bin(l, IR_SHL, mantissa(l, r),
                                    bin(l, IR_ADD, bin(l, IR_SUB, bin(l, IR_SUB, bin(l, IR_ADD, er, bias), ex), ey), K64(l, 52)))),
                 K64(l, 0));
        up = both(l, up, cmp(l, IR_NE, twice(l, r), K64(l, 0)));
        break;
    default:
        up = product_above(l, mantissa(l, r), mantissa(l, y), mantissa(l, x),
                           bin(l, IR_SUB, bin(l, IR_SUB, bin(l, IR_ADD, ex, bias), er), ey));
        up = both(l, up, cmp(l, IR_NE, twice(l, r), K64(l, 0)));
        break;
    }
    up = sel(l, cmp(l, IR_EQ, v, r), up, cmp(l, IR_LTU, magnitude(l, r), magnitude(l, v)));

    if (l->x87.assumes) {
        IrValue wide = a.single && b.single ? IR_NONE : a.single ? b.bits : b.single ? a.bits : bin(l, IR_OR, a.bits, b.bits);
        leave_unless_rounded_once(l, r, wide);
        set_c1(l, up);
        Value short_one = a_double(l, v);
        short_one.is_short = 1;
        return short_one;
    }
    IrValue holds = both(l, both(l, a.holds, b.holds), rounds_quietly(l));
    holds = both(l, holds, rounded_once(l, b.single ? a.bits : bin(l, IR_OR, a.bits, b.bits), r, op == X86_X87_MUL));
    holds = both(l, holds, fits_tag(l, v));
    return result(l, holds, v, up, op, a.value, b.value);
}

// FSQRT: as arithmetic, of a positive number.
static Value square_root(Lift *l, Value a) {
    IrValue x = a.payload, r = ir_un(l->b, IR_FSQRT, x);
    IrValue v = sel(l, to_single(l), to_24_digits(l, r), r);
    IrValue m = mantissa(l, r), er = exponent(l, r);
    IrValue up = product_above(l, m, m, mantissa(l, x),
                               bin(l, IR_ADD, bin(l, IR_SUB, exponent(l, x), twice(l, er)), K64(l, 1023)));
    up = sel(l, cmp(l, IR_EQ, v, r), up, cmp(l, IR_LTU, r, v));
    if (l->x87.assumes) {
        leave_where(l, cmp(l, IR_LTS, x, K64(l, 0)), IR_NONE);
        leave_unless_rounded_once(l, r, a.is_short ? IR_NONE : x);
        set_c1(l, up);
        Value short_one = a_double(l, v);
        short_one.is_short = 1;
        return short_one;
    }
    IrValue holds = both(l, both(l, is_double(l, a), cmp(l, IR_LTS, K64(l, 0), x)), rounds_quietly(l));
    holds = both(l, holds, rounded_once(l, x, r, 0));
    return result(l, holds, v, up, X86_X87_SQRT, a, nothing(l));
}

// x rounded to an integer by the control word, of |x| < 2^51.
static IrValue to_integral(Lift *l, IrValue x, int truncate) {
    IrValue s = sign(l, x);
    IrValue toward0 = conv(l, IR_SITOF, IR_I64, conv(l, IR_FTOSI, IR_I64, x));
    if (truncate) return bin(l, IR_OR, toward0, s);
    if (l->x87.assumes) return bin(l, IR_OR, bin(l, IR_FSUB, bin(l, IR_FADD, magnitude(l, x), K64(l, TWO52)), K64(l, TWO52)), s);
    IrValue rc = bin(l, IR_AND, l->x87.fcw, K32(l, CONTROL_RC)), two52 = K64(l, TWO52), one = K64(l, ONE);
    IrValue nearest = bin(l, IR_FSUB, bin(l, IR_FADD, magnitude(l, x), two52), two52);
    IrValue down = sel(l, cmp(l, IR_FLT, x, toward0), bin(l, IR_FSUB, toward0, one), toward0);
    IrValue above = sel(l, cmp(l, IR_FLT, toward0, x), bin(l, IR_FADD, toward0, one), toward0);
    IrValue r = sel(l, cmp(l, IR_EQ, rc, K32(l, RC_DOWN)), down, sel(l, cmp(l, IR_EQ, rc, K32(l, RC_UP)), above, toward0));
    return bin(l, IR_OR, sel(l, cmp(l, IR_EQ, rc, K32(l, 0)), nearest, r), s);
}
static IrValue below_2_51(Lift *l, IrValue x) { return cmp(l, IR_LTU, twice(l, x), K64(l, (uint64_t)(1023 + 51) << 53)); }

// PE of a conversion that gave r of x, where `holds`; returns the condition it adds: PE masked, or
// nothing lost.
static IrValue inexact_masked(Lift *l, IrValue x, IrValue r, IrValue *inexact) {
    *inexact = cmp(l, IR_NE, r, x);
    return bin(l, IR_OR, masked_is(l, l->x87.fcw, FLAG_PE, FLAG_PE), cmp(l, IR_EQ, r, x));
}
static void raise_inexact(Lift *l, IrValue holds, IrValue inexact) {
    l->x87.flags = bin(l, IR_OR, l->x87.flags, bin(l, IR_SHL, both(l, holds, inexact), K32(l, 5)));
}

static Value round_to_integer(Lift *l, Value a) { // FRNDINT
    IrValue x = a.payload, r = to_integral(l, x, 0), inexact;
    if (l->x87.assumes) {
        leave_where(l, unless(l, below_2_51(l, x)), IR_NONE);
        set_c1(l, cmp(l, IR_LTU, magnitude(l, x), magnitude(l, r)));
        return a_double(l, r);
    }
    IrValue holds = both(l, both(l, is_double(l, a), below_2_51(l, x)), inexact_masked(l, x, r, &inexact));
    IrValue up = cmp(l, IR_LTU, magnitude(l, x), magnitude(l, r));
    Value v = result(l, holds, r, up, X86_X87_ROUND, a, nothing(l));
    raise_inexact(l, holds, inexact);
    return v;
}

// ---- Stores ------------------------------------------------------------------------------------------------

// ST(0) as FST, FIST and FISTTP store it (`kind`, x87.h's), an i16, i32 or i64. Sets C1.
static IrValue stored(Lift *l, Value a, unsigned kind) {
    static const IrType types[5] = {IR_I32, IR_I64, IR_I16, IR_I32, IR_I64};
    IrType ty = types[kind & 7];
    IrValue x = a.payload, fast, holds = is_double(l, a), up = IR_NONE, inexact = IR_NONE;
    if (l->x87.assumes && kind == 0) { // a zero, or within_single's exponents
        IrValue v = twice(l, x);
        leave_where(l, cmp(l, IR_LEU, K64(l, UINT64_C(253) << 53), bin(l, IR_SUB, v, K64(l, (uint64_t)(1023 - 126) << 53))),
                    cmp(l, IR_NE, v, K64(l, 0)));
        fast = conv(l, IR_FCVT, IR_I32, x);
        set_c1(l, cmp(l, IR_LTU, magnitude(l, x), magnitude(l, conv(l, IR_FCVT, IR_I64, fast))));
        return fast;
    }
    if (l->x87.assumes && kind != 1) {
        IrValue r = to_integral(l, x, (kind & 8) != 0), n = conv(l, IR_FTOSI, IR_I64, r);
        leave_where(l, unless(l, below_2_51(l, x)), IR_NONE);
        if (ty != IR_I64) {
            uint64_t half = UINT64_C(1) << (ty == IR_I16 ? 15 : 31);
            leave_where(l, cmp(l, IR_LEU, K64(l, 2 * half), bin(l, IR_ADD, n, K64(l, half))), IR_NONE);
        }
        set_c1(l, cmp(l, IR_LTU, magnitude(l, x), magnitude(l, r)));
        return lift_zext(l, n, ty);
    }
    if (kind == 1) {
        fast = x;
        if (holds == IR_NONE) {
            set_c1(l, IR_NONE);
            return fast;
        }
    } else if (kind == 0) { // a normal single, not one that rounded up to the least or to infinity
        fast = conv(l, IR_FCVT, IR_I32, x);
        holds = both(l, both(l, holds, within_single(l, x)), rounds_quietly(l));
        up = cmp(l, IR_LTU, magnitude(l, x), magnitude(l, conv(l, IR_FCVT, IR_I64, fast)));
    } else {
        IrValue r = to_integral(l, x, (kind & 8) != 0), n = conv(l, IR_FTOSI, IR_I64, r);
        holds = both(l, both(l, holds, below_2_51(l, x)), inexact_masked(l, x, r, &inexact));
        if (ty != IR_I64) {
            uint64_t half = UINT64_C(1) << (ty == IR_I16 ? 15 : 31);
            holds = both(l, holds, cmp(l, IR_LTU, bin(l, IR_ADD, n, K64(l, half)), K64(l, 2 * half)));
        }
        up = cmp(l, IR_LTU, magnitude(l, x), magnitude(l, r));
        fast = lift_zext(l, n, ty);
    }
    IrValue slow = unless(l, holds);
    Exact e = exact(l, slow, X86_X87_STORE + kind, a, nothing(l));
    if (inexact != IR_NONE) raise_inexact(l, holds, inexact);
    set_c1_exact(l, slow, up);
    return sel(l, slow, lift_zext(l, e.payload, ty), fast);
}

// ---- Comparisons ----------------------------------------------------------------------------------------------

// The condition codes of ST(0) against b (C1 0), and into *flags, when asked for, RFLAGS' bits.
static IrValue compared(Lift *l, Operand a, Operand b, int quiet, IrValue *flags) {
    IrValue less = cmp(l, IR_FLT, a.bits, b.bits), equal = cmp(l, IR_FEQ, a.bits, b.bits);
    IrValue cc = bin(l, IR_OR, bin(l, IR_SHL, less, K32(l, 8)), bin(l, IR_SHL, equal, K32(l, 14)));
    IrValue holds = both(l, a.holds, b.holds), slow = IR_NONE, packed = IR_NONE;
    if (flags) packed = lift_zext(l, bin(l, IR_OR, less, bin(l, IR_SHL, equal, K32(l, 6))), IR_I64);
    if (holds != IR_NONE) {
        slow = unless(l, holds);
        Exact e = exact(l, slow, quiet ? X86_X87_COMPARE_QUIET : X86_X87_COMPARE, a.value, b.value);
        if (flags) packed = sel(l, slow, e.payload, packed);
        cc = sel(l, slow, bin(l, IR_AND, l->x87.status, K32(l, CC & ~CC_C1)), cc);
    }
    if (flags) *flags = packed;
    return cc;
}

// ---- The instructions -------------------------------------------------------------------------------------------

static void change_sign(Lift *l, int clear) { // FCHS, FABS
    Value v = read(l, 0);
    if (v.is_double) {
        v.payload = clear ? magnitude(l, v.payload) : bin(l, IR_XOR, v.payload, K64(l, SIGN));
    } else {
        IrValue d = is_double(l, v), zero = K64(l, 0), extended = K64(l, 0x8000);
        IrValue in_payload = sel(l, d, K64(l, SIGN), zero), in_tag = sel(l, d, zero, extended);
        v.payload = clear ? bin(l, IR_ANDN, in_payload, v.payload) : bin(l, IR_XOR, v.payload, in_payload);
        v.tag = clear ? bin(l, IR_ANDN, in_tag, v.tag) : bin(l, IR_XOR, v.tag, in_tag);
    }
    v.from = 0;
    set(l, 0, v);
    set_c1(l, IR_NONE);
}

static int lift_memory(Lift *l, unsigned op, unsigned reg, unsigned fop) {
    enum { NONE = -1 };
    // Loads and stores: what D9, DB, DD and DF do, by ModRM.reg. Store kinds are x87.h's.
    static const signed char store_kind[4][8] = {
        {NONE, NONE, 0, 0, NONE, NONE, NONE, NONE},
        {NONE, 3 | 8, 3, 3, NONE, NONE, NONE, NONE},
        {NONE, 4 | 8, 1, 1, NONE, NONE, NONE, NONE},
        {NONE, 2 | 8, 2, 2, NONE, NONE, NONE, 4},
    };
    LiftX87 *x = &l->x87;
    if (!(op & 1)) { // arithmetic and comparisons
        if (need(l, 0, -1, -1)) return -1;
        LiftOperand m = lift_rm(l, 1);
        Operand b = memory_operand(l, &m, op, 0);
        if (reg == 2 || reg == 3) {
            set_cc(l, compared(l, register_operand(l, 0), b, 0, NULL));
            if (reg == 3) pop(l);
        } else {
            set(l, 0, arithmetic(l, reg, register_operand(l, 0), b));
        }
        close(l, 0, fop, m.addr);
        return 0;
    }
    if (op == 1 && reg == 5) { // FLDCW
        LiftOperand m = lift_rm(l, 1);
        IrValue v = lift_zext(l, lift_load(l, IR_I16, m.addr, m.flags), IR_I32);
        x->fcw = bin(l, IR_OR, bin(l, IR_AND, v, K32(l, CONTROL_KEPT)), K32(l, CONTROL_ONE));
        IrValue flags = bin(l, IR_AND, x->flags, K32(l, FLAGS | FLAG_SF));
        IrValue unmasked = bin(l, IR_AND, bin(l, IR_ANDN, x->fcw, flags), K32(l, FLAGS));
        x->flags = sel(l, cmp(l, IR_NE, unmasked, K32(l, 0)), bin(l, IR_OR, flags, K32(l, FLAG_PENDING)), flags);
        x->none_pending = 0;
        control_changes(l);
        lift_put(l, X86_SLOT_FCW, lift_zext(l, x->fcw, IR_I16));
        close(l, 1, 0, IR_NONE);
        return 0;
    }
    int wide_integer = op == 7 && reg == 5;
    if (reg == 0 || wide_integer) { // FLD, FILD
        if (need(l, -1, -1, 7)) return -1;
        LiftOperand m = lift_rm(l, 1);
        Operand o = memory_operand(l, &m, op == 3 ? 2 : op - 1, wide_integer);
        Value none = nothing(l);
        Value v = result(l, o.holds, o.bits, IR_NONE, wide_integer ? X86_X87_LOAD_INTEGER : X86_X87_LOAD, none, o.value);
        v.is_short = (uint8_t)o.single;
        push(l, v);
        close(l, 0, fop, m.addr);
        return 0;
    }
    int kind = store_kind[op >> 1][reg];
    if (kind == NONE || need(l, 0, -1, -1)) return -1;
    LiftOperand m = lift_rm(l, 1);
    IrValue v = stored(l, read(l, 0), (unsigned)kind);
    ir_store(l->b, m.addr, v, m.flags);
    if (reg != 2) pop(l);
    close(l, 0, fop, m.addr);
    return 0;
}

static int lift_registers(Lift *l, unsigned op, unsigned modrm, unsigned fop, IrValue condition) {
    LiftX87 *x = &l->x87;
    unsigned reg = modrm >> 3 & 7, i = modrm & 7;
    int control = 0;
    if (op == 1 && reg >= 4) {
        switch (modrm) {
        case 0xe0: case 0xe1:
            if (need(l, 0, -1, -1)) return -1;
            change_sign(l, modrm == 0xe1);
            break;
        case 0xe4: // FTST
            if (need(l, 0, -1, -1)) return -1;
            {
                Operand zero = {a_double(l, K64(l, 0)), K64(l, 0), IR_NONE, 1};
                set_cc(l, compared(l, register_operand(l, 0), zero, 0, NULL));
            }
            break;
        case 0xe8: case 0xe9: case 0xea: case 0xeb: case 0xec: case 0xed: case 0xee: {
            if (need(l, -1, -1, 7)) return -1;
            Value which = {K64(l, modrm - 0xe8), K64(l, X86_X87_TAG_DOUBLE), 0, 0, 0};
            if (modrm != 0xe8 && modrm != 0xee) x->unfit = 1; // not a double
            Value v = modrm == 0xe8 ? a_double(l, K64(l, ONE)) : modrm == 0xee ? a_double(l, K64(l, 0))
                                                              : exact_result(l, X86_X87_CONSTANT, nothing(l), which);
            set_c1(l, IR_NONE);
            push(l, v);
            break;
        }
        case 0xfa: case 0xfc:
            if (need(l, 0, -1, -1)) return -1;
            set(l, 0, modrm == 0xfa ? square_root(l, read(l, 0)) : round_to_integer(l, read(l, 0)));
            break;
        default: return -1;
        }
        close(l, 0, fop, IR_NONE);
        return 0;
    }
    if (op == 1 && reg == 0) { // FLD ST(i)
        if (i == 7 || need(l, (int)i, -1, 7)) return -1; // ST(7) both valid and empty: a stack fault
        Value v = get(l, i);
        push(l, v);
        set_c1(l, IR_NONE);
    } else if ((op == 1 || op == 5 || op == 7) && reg == 1) { // FXCH
        if (need(l, 0, (int)i, -1)) return -1;
        Value a = get(l, 0), b = get(l, i);
        set(l, 0, b), set(l, i, a);
        set_c1(l, IR_NONE);
    } else if ((op == 1 && reg == 3) || ((op == 5 || op == 7) && (reg == 2 || reg == 3))) { // FST, FSTP ST(i)
        if (need(l, 0, (int)i, -1)) return -1;
        Value v = get(l, 0);
        set(l, i, v);
        set_c1(l, IR_NONE);
        if (op != 5 || reg == 3) pop(l);
    } else if ((op == 2 || op == 3) && reg < 4) { // FCMOVcc
        if (need(l, 0, (int)i, -1)) return -1;
        Value a = read(l, 0), b = read(l, i);
        set(l, 0, (Value){sel(l, condition, b.payload, a.payload), sel(l, condition, b.tag, a.tag), a.is_double && b.is_double, 0,
                          a.is_short && b.is_short});
    } else if ((op == 3 || op == 7) && (reg == 5 || reg == 6)) { // FCOMI and its kind: C1 as it was
        if (need(l, 0, (int)i, -1)) return -1;
        IrValue packed;
        compared(l, register_operand(l, 0), register_operand(l, i), reg == 5, &packed);
        lift_set_flags_bits(l, packed);
        if (op == 7) pop(l);
    } else if (op == 3 && modrm == 0xe2) { // FNCLEX
        x->flags = K32(l, 0);
        x->none_pending = 1;
        control_changes(l);
        control = 1;
    } else if (op == 5 && (reg == 4 || reg == 5)) { // FUCOM, FUCOMP
        if (need(l, 0, (int)i, -1)) return -1;
        set_cc(l, compared(l, register_operand(l, 0), register_operand(l, i), 1, NULL));
        if (reg == 5) pop(l);
    } else if (op == 2 && modrm == 0xe9) { // FUCOMPP
        if (need(l, 0, 1, -1)) return -1;
        set_cc(l, compared(l, register_operand(l, 0), register_operand(l, 1), 1, NULL));
        pop(l), pop(l);
    } else if (op == 0 || op == 4 || op == 6) {
        if (reg == 2 || reg == 3) { // FCOM, FCOMP and their aliases, FCOMPP (DE D9)
            unsigned with = op == 6 && reg == 3 ? 1 : i;
            if (need(l, 0, (int)with, -1)) return -1;
            set_cc(l, compared(l, register_operand(l, 0), register_operand(l, with), 0, NULL));
            if (reg == 3 || op == 6) pop(l);
            if (reg == 3 && op == 6) pop(l);
        } else {
            if (need(l, 0, (int)i, -1)) return -1;
            Value r = arithmetic(l, reg, register_operand(l, 0), register_operand(l, i));
            set(l, op ? i : 0, r);
            if (op == 6) pop(l);
        }
    } else {
        return -1;
    }
    close(l, control, fop, IR_NONE);
    return 0;
}

// ---- What a block assumes ----------------------------------------------------------------------------------------

void lift_x87_learnt(Lift *l) {
    LiftX87 *x = &l->x87;
    if (!x->learns) return;
    x->learns = 0;
    LiftX87Needs *n = l->needs;
    n->doubles &= n->valid;
    if (x->moved) n->empty = (uint8_t)~n->valid;
    n->known = !x->unfit && (n->valid | n->empty) != 0;
}

void lift_x87_assume(Lift *l, const LiftX87Needs *needs) {
    // FCW and FSW: RC to nearest, 24 or 53 digits (not 64, nor the reserved 01), PE masked; PE set,
    // no unmasked exception pending.
    enum { FCW_LOOKED = CONTROL_RC | 0x100 | FLAG_PE, FSW_LOOKED = FLAG_PE | 0x80 };
    IrValue words = ir_get(l->b, IR_I32, X86_SLOT_FCW);
    LiftX87 *x = start(l, bin(l, IR_AND, words, K32(l, 0xffff)), bin(l, IR_SHR, words, K32(l, 16)));
    IrValue off = bin(l, IR_XOR, bin(l, IR_AND, words, K32(l, (uint32_t)FSW_LOOKED << 16 | FCW_LOOKED)),
                      K32(l, (uint32_t)FLAG_PE << 16 | FLAG_PE));
    // The tag word from the top of the stack on, as need() has it.
    IrValue all = bin(l, IR_OR, x->ftw, bin(l, IR_SHL, x->ftw, K32(l, 8)));
    x->valid_bits = bin(l, IR_SHR, all, bin(l, IR_SHR, x->top, K32(l, TOP_SHIFT)));
    off = bin(l, IR_OR, off, bin(l, IR_XOR, bin(l, IR_AND, x->valid_bits, K32(l, needs->valid | needs->empty)), K32(l, needs->valid)));
    IrValue rest = ir_get(l->b, IR_I64, X86_SLOT_X87_OPERANDS); // and X86_SLOT_X87_HOLD
    for (unsigned p = 0; p < 8; ++p) {
        if (!(needs->doubles & 1u << p)) continue;
        load_register(l, p);
        rest = bin(l, IR_OR, rest, bin(l, IR_XOR, x->reg[p].tag, K64(l, X86_X87_TAG_DOUBLE)));
        x->reg[p].tag = K64(l, X86_X87_TAG_DOUBLE), x->reg[p].is_double = 1;
    }
    ir_exit_if(l->b, bin(l, IR_OR, cmp(l, IR_NE, off, K32(l, 0)), cmp(l, IR_NE, rest, K64(l, 0))), IR_TRAP_ASSUMED, 0);
    x->assumes = x->none_pending = 1;
    x->valid = needs->valid, x->empty = needs->empty;
}

int lift_x87_inline(Lift *l, unsigned op, unsigned modrm, int waits, IrValue condition) {
    LiftX87 *x = open(l);
    if (waits && !x->none_pending) {
        ir_exit_if(l->b, cmp(l, IR_NE, bin(l, IR_AND, x->flags, K32(l, FLAG_PENDING)), K32(l, 0)), IR_TRAP_FLOAT, 0);
        x->none_pending = 1; // an unmasked exception leaves the block
    }
    unsigned fop = op << 8 | modrm;
    return modrm < 0xc0 ? lift_memory(l, op, modrm >> 3 & 7, fop) : lift_registers(l, op, modrm, fop, condition);
}

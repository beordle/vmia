// The x87 instructions (D8..DF, FWAIT) and FXSAVE, FXRSTOR in the IR (lift_internal.h). Each is a
// call of x86_x87_helper (x87.h), which decodes it from its FOP: the front end only loads its
// memory operand, checks for a pending exception first (#MF, IR_TRAP_FLOAT) where the instruction
// waits, stores what x86_x87_store_helper prepared, and sets FIP. FNSTSW and FNSTCW are IR
// operations of their own.

#include "lift_internal.h"
#include "x87.h"

static IrValue C64(Lift *l, uint64_t v) { return lift_const(l, IR_I64, v); }

// The arithmetic flags as RFLAGS bits.
static IrValue packed_flags(Lift *l) {
    static const struct {
        uint32_t slot;
        unsigned bit;
    } bits[] = {{X86_SLOT_CF, 0}, {X86_SLOT_PF, 2}, {X86_SLOT_AF, 4}, {X86_SLOT_ZF, 6}, {X86_SLOT_SF, 7}, {X86_SLOT_OF, 11}};
    IrValue v = C64(l, 0);
    for (unsigned i = 0; i < sizeof bits / sizeof bits[0]; ++i) {
        IrValue f = lift_zext(l, lift_get(l, IR_I32, bits[i].slot), IR_I64);
        v = ir_bin(l->b, IR_OR, v, ir_bin(l->b, IR_SHL, f, C64(l, bits[i].bit)));
    }
    return v;
}

void lift_x87_pending(Lift *l) {
    IrValue fsw = lift_get(l, IR_I16, X86_SLOT_FSW), fcw = lift_get(l, IR_I16, X86_SLOT_FCW);
    IrValue pending = ir_bin(l->b, IR_AND, ir_bin(l->b, IR_ANDN, fcw, fsw), lift_const(l, IR_I16, 0x3f));
    ir_exit_if(l->b, ir_cmp(l->b, IR_NE, pending, lift_const(l, IR_I16, 0)), IR_TRAP_FLOAT, 0);
}

// FCMOVcc's condition (DA: B, E, BE, U; DB: their negations).
static IrValue fcmov_condition(Lift *l, unsigned op, unsigned reg) {
    IrValue c;
    switch (reg & 3) {
    case 0: c = lift_get(l, IR_I32, X86_SLOT_CF); break;
    case 1: c = lift_get(l, IR_I32, X86_SLOT_ZF); break;
    case 2: c = ir_bin(l->b, IR_OR, lift_get(l, IR_I32, X86_SLOT_CF), lift_get(l, IR_I32, X86_SLOT_ZF)); break;
    default: c = lift_get(l, IR_I32, X86_SLOT_PF); break;
    }
    if (op == 3) c = ir_bin(l->b, IR_XOR, c, lift_const(l, IR_I32, 1));
    return lift_zext(l, c, IR_I64);
}

// The helper's call, its store before it, and FIP after it.
static void call(Lift *l, uint64_t a, IrValue addr, IrValue value, unsigned store, unsigned flags, int control) {
    IrValue av = C64(l, a);
    if (addr == IR_NONE) addr = C64(l, 0);
    if (value == IR_NONE) value = C64(l, 0);
    if (store) {
        IrValue go = ir_call(l->b, &x86_x87_store_helper, IR_I64, av, addr, value);
        ir_store_state(l->b, addr, X86_SLOT_SCRATCH, store, lift_zext(l, go, IR_I32), flags);
    }
    ir_call(l->b, &x86_x87_helper, IR_I64, av, addr, value);
    lift_sync(l); // the helper changed the x87 state
    if (!control) lift_put(l, X86_SLOT_FIP, C64(l, l->pc));
}

int lift_x87(Lift *l) {
    l->mmx = 0;
    const X86Decoded *d = &l->d;
    if (d->map == 0 && d->opcode == 0x9b) { // FWAIT
        lift_x87_pending(l);
        return 0;
    }
    if (d->map != 0 || d->opcode < 0xd8 || d->opcode > 0xdf) return -1;
    unsigned op = d->opcode & 7u, modrm = d->modrm, fop = op << 8 | modrm, reg = modrm >> 3 & 7u;
    int mem = modrm < 0xc0, o16 = d->has_66 && !(d->ext & 8u); // REX.W wins over 66
    unsigned load_bytes, store_bytes;
    if (x86_x87_memory_bytes(fop, mem, o16, &load_bytes, &store_bytes)) {
        lift_illegal(l);
        return 0;
    }
    int waits = x86_x87_waits(fop, mem);
    if (l->inline_x87 && !(op == 7 && modrm == 0xe0) && !(mem && reg == 7 && (op == 1 || op == 5))) { // FNSTSW, FNSTCW
        int moves = !mem && (op == 2 || op == 3) && reg < 4;
        if (!lift_x87_inline(l, op, modrm, waits, moves ? lift_zext(l, fcmov_condition(l, op, reg), IR_I32) : IR_NONE)) return 0;
        waits = 0;
    }
    if (waits) lift_x87_pending(l);
    int control = x86_x87_is_control(fop, mem);
    uint64_t a = fop | (mem ? X86_X87_MEM : 0) | (o16 ? X86_X87_O16 : 0);
    if (!mem) {
        if (op == 7 && modrm == 0xe0) { // FNSTSW AX
            lift_write_reg(l, X86_RAX, 2, lift_get(l, IR_I16, X86_SLOT_FSW));
            return 0;
        }
        IrValue value = IR_NONE;
        if ((op == 2 || op == 3) && reg < 4) value = fcmov_condition(l, op, reg);
        if ((op == 3 || op == 7) && (reg == 5 || reg == 6)) value = packed_flags(l);
        IrValue av = C64(l, a), zero = C64(l, 0);
        if (value == IR_NONE) value = zero;
        IrValue r = ir_call(l->b, &x86_x87_helper, IR_I64, av, zero, value);
        lift_sync(l);
        if ((op == 3 || op == 7) && (reg == 5 || reg == 6)) lift_set_flags_bits(l, r);
        if (!control) lift_put(l, X86_SLOT_FIP, C64(l, l->pc));
        return 0;
    }
    LiftOperand m = lift_rm(l, 1);
    if (op == 1 && reg == 7) { // FNSTCW
        ir_store(l->b, m.addr, lift_get(l, IR_I16, X86_SLOT_FCW), m.flags);
        return 0;
    }
    if (op == 5 && reg == 7) { // FNSTSW m16
        ir_store(l->b, m.addr, lift_get(l, IR_I16, X86_SLOT_FSW), m.flags);
        return 0;
    }
    IrValue value = IR_NONE;
    if (load_bytes > 8) ir_load_state(l->b, m.addr, X86_SLOT_SCRATCH, load_bytes, m.flags);
    else if (load_bytes) value = lift_zext(l, lift_load(l, lift_type(load_bytes), m.addr, m.flags), IR_I64);
    call(l, a, m.addr, value, store_bytes, m.flags, control);
    return 0;
}

// FXSAVE and FXRSTOR (0F AE /0 and /1, memory): 512 bytes at a 16-byte boundary (#GP otherwise);
// FXRSTOR also faults (#GP) on an MXCSR with reserved bits set.
int lift_fxsave(Lift *l, unsigned reg) {
    LiftOperand m = lift_rm(l, 1);
    ir_exit_if(l->b, ir_cmp(l->b, IR_NE, ir_bin(l->b, IR_AND, m.addr, C64(l, 15)), C64(l, 0)), IR_TRAP_GENERAL, 0);
    uint64_t a = X86_X87_FXSAVE | reg << 3 | ((l->d.ext & 8u) ? X86_X87_REX_W : 0);
    if (reg == 0) {
        IrValue go = ir_call(l->b, &x86_x87_store_helper, IR_I64, C64(l, a), m.addr, C64(l, 0));
        // up to the last XMM register's in 32-bit code, whose image has 8 of them
        ir_store_state(l->b, m.addr, X86_SLOT_SCRATCH, l->compat ? X86_FX_XMM + 8 * 16 : 464, lift_zext(l, go, IR_I32), m.flags);
        return 0;
    }
    ir_load_state(l->b, m.addr, X86_SLOT_SCRATCH, 512, m.flags);
    IrValue mxcsr = ir_get(l->b, IR_I32, X86_SLOT_SCRATCH + X86_FX_MXCSR);
    ir_exit_if(l->b, ir_cmp(l->b, IR_NE, ir_bin(l->b, IR_AND, mxcsr, lift_const(l, IR_I32, 0xffff0000u)), lift_const(l, IR_I32, 0)),
               IR_TRAP_GENERAL, 0);
    ir_call(l->b, &x86_x87_helper, IR_I64, C64(l, a), m.addr, C64(l, 0));
    lift_sync(l);
    return 0;
}

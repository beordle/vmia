#include "emit_aarch64.h"

#include "arch/emit/aarch64_asm.h"
#include "arch/window.h"
#include "ir_ops.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Fixed register assignment inside a compiled AArch64 block:
//   x19 : void *state
//   x20 : const IrMemory *mem
//   x21 : IrExit *exit
//   x22 : uint64_t *values  (2 uint64_t slots = 16 bytes per SSA value)
//   x23 : uintptr_t delta   (cached mem->delta)
//   x24 : uint64_t limit    (cached mem->limit when mem->paged == NULL, else 0)
enum {
    R_STATE = 19,
    R_MEM = 20,
    R_EXIT = 21,
    R_VALS = 22,
    R_DELTA = 23,
    R_LIMIT = 24,
};

// ---- Runtime C helpers (called from JIT code via BLR) ---------------------------------------

static void set_state_pc(const IrBlock *b, void *state, uint64_t pc) {
    memcpy((unsigned char *)state + b->guest->pc_offset, &pc, sizeof(pc));
}

static void *mem_direct_ptr(const IrMemory *m, uint64_t addr, size_t size, int write) {
    if (m->paged) {
        unsigned need = write ? (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE) : GUEST_WINDOW_PAGE_READ;
        return (void *)guest_window_paged_access(m->paged, addr, (unsigned)size, need);
    }
    if (m->limit && size <= m->limit && addr <= m->limit - size) {
        return (void *)(m->delta + (uintptr_t)addr);
    }
    return NULL;
}

static int mem_read_slow(const IrMemory *m, uint64_t addr, void *out, size_t size) {
    void *p = mem_direct_ptr(m, addr, size, 0);
    if (p) {
        memcpy(out, p, size);
        return 0;
    }
    return m->read(m->ctx, addr, out, size);
}

static int mem_write_slow(const IrMemory *m, uint64_t addr, const void *in, size_t size) {
    void *p = mem_direct_ptr(m, addr, size, 1);
    if (p) {
        memcpy(p, in, size);
        return 0;
    }
    return m->write(m->ctx, addr, in, size);
}

static uint64_t host_atomic_rmw(void *p, unsigned size, IrOpcode op, IrRmw rmw_op, uint64_t v, uint64_t expected,
                                int *done) {
    *done = 1;
    if (((uintptr_t)p & (size - 1u)) != 0) {
        *done = 0;
        return 0;
    }
#define A64_ATOMIC_CASE(T)                                                                    \
    {                                                                                         \
        T *q = (T *)p, x = (T)v, e = (T)expected;                                             \
        if (op == IR_CMPXCHG) {                                                               \
            __atomic_compare_exchange_n(q, &e, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);     \
            return (uint64_t)e;                                                               \
        }                                                                                     \
        switch (rmw_op) {                                                                     \
        case IR_RMW_ADD: return (uint64_t)__atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);         \
        case IR_RMW_AND: return (uint64_t)__atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);         \
        case IR_RMW_OR: return (uint64_t)__atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);           \
        case IR_RMW_XOR: return (uint64_t)__atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);         \
        default: return (uint64_t)__atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);                \
        }                                                                                     \
    }
    switch (size) {
    case 1: A64_ATOMIC_CASE(uint8_t);
    case 2: A64_ATOMIC_CASE(uint16_t);
    case 4: A64_ATOMIC_CASE(uint32_t);
    case 8: A64_ATOMIC_CASE(uint64_t);
    default: *done = 0; return 0;
    }
#undef A64_ATOMIC_CASE
}

static void fill_fault(const IrBlock *b, const IrOp *op, void *state, int fault, uint64_t addr, int write,
                       IrExit *exit) {
    uint64_t pc = b->insn_pc[op->insn];
    memset(exit, 0, sizeof(*exit));
    exit->kind = IR_EXIT_FAULT;
    exit->fault = (uint8_t)fault;
    exit->write = (uint8_t)(write != 0);
    exit->stack = (uint8_t)((op->aux & IR_MEM_STACK) != 0);
    exit->insn = op->insn;
    exit->pc = pc;
    exit->info = addr;
    set_state_pc(b, state, pc);
}

static void ir_a64_helper_exit_trap(const IrBlock *b, uint32_t op_idx, void *state, IrExit *exit) {
    const IrOp *op = &b->ops[op_idx];
    uint64_t pc = b->insn_pc[op->insn];
    memset(exit, 0, sizeof(*exit));
    exit->kind = IR_EXIT_TRAP;
    exit->trap = op->aux;
    exit->insn = op->insn;
    exit->pc = pc;
    exit->info = op->imm;
    set_state_pc(b, state, pc);
}

static void ir_a64_helper_exit_jump(const IrBlock *b, void *state, IrExit *exit, uint64_t target, uint8_t hint,
                                    uint32_t insn) {
    memset(exit, 0, sizeof(*exit));
    exit->kind = IR_EXIT_JUMP;
    exit->hint = hint;
    exit->insn = insn;
    exit->pc = target;
    set_state_pc(b, state, target);
}

static void ir_a64_helper_term(const IrBlock *b, void *state, IrExit *exit, uint64_t aux_val) {
    const IrTerm *t = &b->term;
    memset(exit, 0, sizeof(*exit));
    exit->insn = t->insn;
    switch (t->kind) {
    case IR_TERM_JUMP:
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = t->pc;
        break;
    case IR_TERM_BRANCH:
        exit->kind = IR_EXIT_JUMP;
        exit->pc = aux_val ? t->pc : t->pc_false;
        break;
    case IR_TERM_JUMP_IND:
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = aux_val;
        break;
    case IR_TERM_SYSCALL:
        exit->kind = IR_EXIT_SYSCALL;
        exit->pc = t->pc;
        break;
    case IR_TERM_TRAP:
    default:
        exit->kind = IR_EXIT_TRAP;
        exit->trap = t->trap;
        exit->pc = t->pc;
        exit->info = t->info;
        break;
    }
    set_state_pc(b, state, exit->pc);
}

static IrV128 val_get_v128(const uint64_t *values, IrValue v) {
    IrV128 r = {values[2u * v], values[2u * v + 1u]};
    return r;
}

static void val_set_v128(uint64_t *values, IrValue v, IrV128 x) {
    values[2u * v] = x.lo;
    values[2u * v + 1u] = x.hi;
}

// Slow-path / complex-op executor. Returns 0 on success, 1 if the block exited early (fault).
static int ir_a64_helper_op(const IrBlock *b, uint32_t op_idx, void *state, const IrMemory *mem, IrExit *exit,
                            uint64_t *values) {
    const IrOp *op = &b->ops[op_idx];
    IrType ty = (IrType)op->ty;
    IrType sty = (IrType)op->sty;
    uint64_t a = op->a != IR_NONE ? values[2u * op->a] : 0;
    uint64_t bv = op->b != IR_NONE ? values[2u * op->b] : 0;
    uint64_t c = op->c != IR_NONE ? values[2u * op->c] : 0;
    uint64_t r = 0;

    switch (op->op) {
    case IR_POPCNT:
        r = ir_op_popcnt(ty, a);
        break;
    case IR_PARITY8:
        r = ir_op_parity8(a);
        break;
    case IR_UDIV2:
        r = ir_op_udiv2(a, bv, c);
        break;
    case IR_UREM2:
        r = ir_op_urem2(a, bv, c);
        break;
    case IR_SDIV2:
        r = ir_op_sdiv2(a, bv, c);
        break;
    case IR_SREM2:
        r = ir_op_srem2(a, bv, c);
        break;
    case IR_UDIV2_FAULTS:
        r = ir_op_udiv2_faults(a, bv, c);
        break;
    case IR_SDIV2_FAULTS:
        r = ir_op_sdiv2_faults(a, bv, c);
        break;
    case IR_GET:
        if (ty == IR_V128) {
            IrV128 v = ir_v128_from((const unsigned char *)state + op->imm);
            val_set_v128(values, op_idx, v);
            return 0;
        }
        r = ir_load_le((const unsigned char *)state + op->imm, ir_type_bytes(ty));
        break;
    case IR_EQ: {
        IrV128 va = val_get_v128(values, op->a), vb = val_get_v128(values, op->b);
        r = (sty == IR_V128) ? (va.lo == vb.lo && va.hi == vb.hi) : ir_op_eq(sty, a, bv);
        break;
    }
    case IR_NE: {
        IrV128 va = val_get_v128(values, op->a), vb = val_get_v128(values, op->b);
        r = (sty == IR_V128) ? (va.lo != vb.lo || va.hi != vb.hi) : ir_op_ne(sty, a, bv);
        break;
    }
    case IR_PUT:
        if (sty == IR_V128) {
            unsigned char buf[16];
            ir_v128_bytes(val_get_v128(values, op->a), buf);
            memcpy((unsigned char *)state + op->imm, buf, 16);
            return 0;
        }
        ir_store_le((unsigned char *)state + op->imm, a, ir_type_bytes(sty));
        return 0;
    case IR_ZEXT:
        if (ty == IR_V128) {
            IrV128 v = {ir_op_zext(sty, a), 0};
            val_set_v128(values, op_idx, v);
            return 0;
        }
        r = ir_op_zext(sty, a);
        break;
    case IR_TRUNC:
        if (sty == IR_V128) {
            r = val_get_v128(values, op->a).lo & ir_mask(ty);
        } else {
            r = ir_op_trunc(ty, a);
        }
        break;
    case IR_LOAD: {
        unsigned bytes = ir_type_bytes(ty);
        unsigned char buf[16] = {0};
        int f = ((op->aux & IR_MEM_ALIGNED) && bytes > 1 && (a & (bytes - 1u)) != 0)
                    ? IR_FAULT_GENERAL
                    : mem_read_slow(mem, a, buf, bytes);
        if (f) {
            fill_fault(b, op, state, f, a, 0, exit);
            return 1;
        }
        if (ty == IR_V128) {
            val_set_v128(values, op_idx, ir_v128_from(buf));
            return 0;
        }
        r = ir_load_le(buf, bytes);
        break;
    }
    case IR_STORE: {
        unsigned bytes = ir_type_bytes(sty);
        unsigned char buf[16];
        if (sty == IR_V128) ir_v128_bytes(val_get_v128(values, op->b), buf);
        else ir_store_le(buf, bv, bytes);
        int f = ((op->aux & IR_MEM_ALIGNED) && bytes > 1 && (a & (bytes - 1u)) != 0)
                    ? IR_FAULT_GENERAL
                    : mem_write_slow(mem, a, buf, bytes);
        if (f) {
            fill_fault(b, op, state, f, a, 1, exit);
            return 1;
        }
        return 0;
    }
    case IR_LOAD_STATE: {
        uint32_t off = ir_state_span_offset(op->imm);
        uint32_t bytes = ir_state_span_bytes(op->imm);
        int f = mem_read_slow(mem, a, (unsigned char *)state + off, bytes);
        if (f) {
            fill_fault(b, op, state, f, a, 0, exit);
            return 1;
        }
        return 0;
    }
    case IR_STORE_STATE: {
        if (op->b != IR_NONE && bv == 0) return 0;
        uint32_t off = ir_state_span_offset(op->imm);
        uint32_t bytes = ir_state_span_bytes(op->imm);
        int f = mem_write_slow(mem, a, (const unsigned char *)state + off, bytes);
        if (f) {
            fill_fault(b, op, state, f, a, 1, exit);
            return 1;
        }
        return 0;
    }
    case IR_ATOMIC_RMW:
    case IR_CMPXCHG: {
        unsigned bytes = ir_type_bytes(ty);
        if ((op->aux & IR_MEM_ALIGNED) && bytes > 1 && (a & (bytes - 1u)) != 0) {
            fill_fault(b, op, state, IR_FAULT_GENERAL, a, 1, exit);
            return 1;
        }
        void *direct = mem_direct_ptr(mem, a, bytes, 1);
        if (direct) {
            int done = 0;
            uint64_t old = op->op == IR_CMPXCHG
                               ? host_atomic_rmw(direct, bytes, IR_CMPXCHG, IR_RMW_XCHG, c, bv, &done)
                               : host_atomic_rmw(direct, bytes, IR_ATOMIC_RMW, (IrRmw)op->imm, bv, 0, &done);
            if (done) {
                r = old & ir_mask(ty);
                break;
            }
        }
        unsigned char buf[8] = {0};
        int f = mem_read_slow(mem, a, buf, bytes);
        if (f) {
            fill_fault(b, op, state, f, a, 0, exit);
            return 1;
        }
        uint64_t old = ir_load_le(buf, bytes);
        uint64_t nw;
        if (op->op == IR_CMPXCHG) {
            nw = (old == (bv & ir_mask(ty))) ? (c & ir_mask(ty)) : old;
        } else {
            switch ((IrRmw)op->imm) {
            case IR_RMW_XCHG: nw = bv; break;
            case IR_RMW_ADD: nw = ir_op_add(ty, old, bv); break;
            case IR_RMW_AND: nw = ir_op_and(ty, old, bv); break;
            case IR_RMW_OR: nw = ir_op_or(ty, old, bv); break;
            case IR_RMW_XOR: nw = ir_op_xor(ty, old, bv); break;
            default: nw = bv; break;
            }
        }
        ir_store_le(buf, nw, bytes);
        f = mem_write_slow(mem, a, buf, bytes);
        if (f) {
            fill_fault(b, op, state, f, a, 1, exit);
            return 1;
        }
        r = old & ir_mask(ty);
        break;
    }
    case IR_AND:
    case IR_OR:
    case IR_XOR:
    case IR_ANDN:
    case IR_NOT:
        val_set_v128(values, op_idx,
                     ir_op_v128_bitwise((IrOpcode)op->op, val_get_v128(values, op->a),
                                        op->b != IR_NONE ? val_get_v128(values, op->b) : (IrV128){0, 0}));
        return 0;
    case IR_SELECT:
        val_set_v128(values, op_idx, a ? val_get_v128(values, op->b) : val_get_v128(values, op->c));
        return 0;
    case IR_VADD:
    case IR_VSUB:
    case IR_VMUL:
    case IR_VCMPEQ:
    case IR_VMINU:
    case IR_VMAXU:
        val_set_v128(values, op_idx,
                     ir_op_vlanes((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a),
                                  val_get_v128(values, op->b)));
        return 0;
    case IR_VEXTMUL:
        val_set_v128(values, op_idx,
                     ir_op_vextmul(op->aux, val_get_v128(values, op->a), val_get_v128(values, op->b)));
        return 0;
    case IR_VSPLAT:
        val_set_v128(values, op_idx, ir_op_vsplat(1u << op->aux, a));
        return 0;
    case IR_VSHLI:
    case IR_VSHRI:
    case IR_VSARI:
        val_set_v128(values, op_idx, ir_op_vshift((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a), bv));
        return 0;
    case IR_VBSHL:
    case IR_VBSHR:
        val_set_v128(values, op_idx, ir_op_vbshift((IrOpcode)op->op, val_get_v128(values, op->a), op->imm));
        return 0;
    case IR_VSHUF32:
        val_set_v128(values, op_idx, ir_op_vshuf32(val_get_v128(values, op->a), op->imm));
        return 0;
    case IR_VUNPCKL:
    case IR_VUNPCKH:
        val_set_v128(values, op_idx,
                     ir_op_vunpack((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a),
                                   val_get_v128(values, op->b)));
        return 0;
    case IR_VSWIZZLE:
        val_set_v128(values, op_idx, ir_op_vswizzle(val_get_v128(values, op->a), val_get_v128(values, op->b)));
        return 0;
    case IR_VMOVMSK8:
        r = ir_op_vmovmsk8(val_get_v128(values, op->a));
        break;
    case IR_FADD:
    case IR_FSUB:
    case IR_FMUL:
    case IR_FDIV:
        r = ir_op_farith((IrOpcode)op->op, ty, a, bv);
        break;
    case IR_FSQRT:
        r = ir_op_fsqrt(ty, a);
        break;
    case IR_FEQ:
    case IR_FLT:
    case IR_FLE:
        r = ir_op_fcmp((IrOpcode)op->op, sty, a, bv);
        break;
    case IR_FTOSI:
        r = ir_op_ftosi(ty, sty, a);
        break;
    case IR_SITOF:
        r = ir_op_sitof(ty, sty, a);
        break;
    case IR_FCVT:
        r = ir_op_fcvt(ty, a);
        break;
    default:
        break;
    }

    if (ty != IR_VOID) values[2u * op_idx] = r;
    return 0;
}

// ---- Emitter helpers ------------------------------------------------------------------------

typedef struct {
    A64Buf buf;
    A64Fixup *exits;
    size_t exit_len;
    size_t exit_cap;
    int oom;
} EmitState;

static void push_exit(EmitState *e, A64Fixup fx) {
    if (e->oom) return;
    if (e->exit_len == e->exit_cap) {
        size_t ncap = e->exit_cap ? e->exit_cap * 2 : 32;
        A64Fixup *p = (A64Fixup *)realloc(e->exits, ncap * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        e->exits = p;
        e->exit_cap = ncap;
    }
    e->exits[e->exit_len++] = fx;
}

static void emit_load_val(A64Buf *b, unsigned reg, IrValue v) {
    if (v == IR_NONE) {
        a64_mov_imm64(b, reg, 0);
        return;
    }
    uint64_t off = (uint64_t)v * 16u;
    if (off <= 0xfffu * 8u) {
        a64_ldr_uimm(b, 3, reg, R_VALS, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_ldr_reg(b, 3, reg, R_VALS, 16);
    }
}

static void emit_store_val(A64Buf *b, unsigned reg, IrValue v) {
    uint64_t off = (uint64_t)v * 16u;
    if (off <= 0xfffu * 8u) {
        a64_str_uimm(b, 3, reg, R_VALS, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_str_reg(b, 3, reg, R_VALS, 16);
    }
}

static unsigned type_size_log2(IrType ty) {
    switch (ty) {
    case IR_I8: return 0;
    case IR_I16: return 1;
    case IR_I32: return 2;
    case IR_I64: return 3;
    default: return 3;
    }
}

static void emit_mask_int(A64Buf *b, IrType ty, unsigned reg) {
    if (ty == IR_I8) a64_uxtb(b, reg, reg);
    else if (ty == IR_I16) a64_uxth(b, reg, reg);
    else if (ty == IR_I32) a64_uxtw(b, reg, reg);
}

static void emit_sext_for_cmp(A64Buf *b, IrType ty, unsigned reg) {
    if (ty == IR_I8) a64_sxtb(b, 1, reg, reg);
    else if (ty == IR_I16) a64_sxth(b, 1, reg, reg);
    else if (ty == IR_I32) a64_sxtw(b, reg, reg);
}

static void emit_call_op_helper(EmitState *e, const IrBlock *block, uint32_t op_idx, int can_fault) {
    A64Buf *b = &e->buf;
    a64_mov_imm64(b, 0, (uint64_t)(uintptr_t)block);
    a64_mov_imm32(b, 1, op_idx);
    a64_mov_reg(b, 1, 2, R_STATE);
    a64_mov_reg(b, 1, 3, R_MEM);
    a64_mov_reg(b, 1, 4, R_EXIT);
    a64_mov_reg(b, 1, 5, R_VALS);
    a64_mov_imm64(b, 16, (uint64_t)(uintptr_t)&ir_a64_helper_op);
    a64_blr(b, 16);
    if (can_fault) push_exit(e, a64_cbnz_placeholder(b, 0, 0));
}

static void emit_state_load(A64Buf *b, IrType ty, unsigned reg, uint64_t off) {
    unsigned sz = type_size_log2(ty);
    uint32_t align = 1u << sz;
    if ((off & (align - 1u)) == 0 && (off >> sz) <= 0xfffu) {
        a64_ldr_uimm(b, sz, reg, R_STATE, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_ldr_reg(b, sz, reg, R_STATE, 16);
    }
}

static void emit_state_store(A64Buf *b, IrType ty, unsigned reg, uint64_t off) {
    unsigned sz = type_size_log2(ty);
    uint32_t align = 1u << sz;
    if ((off & (align - 1u)) == 0 && (off >> sz) <= 0xfffu) {
        a64_str_uimm(b, sz, reg, R_STATE, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_str_reg(b, sz, reg, R_STATE, 16);
    }
}

int ir_a64_emit(const IrBlock *block, uint32_t *out, size_t cap_words, size_t *out_words) {
    if (!block || !out || !out_words) return -1;

    EmitState st;
    memset(&st, 0, sizeof(st));
    a64_buf_init(&st.buf, out, cap_words);
    A64Buf *b = &st.buf;

    // Prologue: save FP, LR, x19-x24 (64 bytes, 16-byte aligned).
    a64_stp_pre(b, A64_FP, A64_LR, A64_SP, -64);
    a64_mov_sp(b, A64_FP, A64_SP);
    a64_stp(b, R_STATE, R_MEM, A64_SP, 16);
    a64_stp(b, R_EXIT, R_VALS, A64_SP, 32);
    a64_stp(b, R_DELTA, R_LIMIT, A64_SP, 48);

    a64_mov_reg(b, 1, R_STATE, 0);
    a64_mov_reg(b, 1, R_MEM, 1);
    a64_mov_reg(b, 1, R_EXIT, 2);
    a64_mov_reg(b, 1, R_VALS, 3);

    // Cache linear direct path: delta = mem->delta; limit = mem->paged ? 0 : mem->limit.
    a64_ldr_uimm(b, 3, R_DELTA, R_MEM, (uint32_t)offsetof(IrMemory, delta));
    a64_ldr_uimm(b, 3, R_LIMIT, R_MEM, (uint32_t)offsetof(IrMemory, limit));
    a64_ldr_uimm(b, 3, 9, R_MEM, (uint32_t)offsetof(IrMemory, paged));
    a64_cmp_imm(b, 1, 9, 0);
    a64_csel(b, 1, R_LIMIT, R_LIMIT, A64_ZR, A64_EQ);

    for (uint32_t i = 0; i < block->nops; ++i) {
        const IrOp *op = &block->ops[i];
        IrType ty = (IrType)op->ty;
        IrType sty = (IrType)op->sty;
        int is64 = (ty == IR_I64);

        switch (op->op) {
        case IR_NOP:
            break;

        case IR_CONST:
            a64_mov_imm64(b, 9, op->imm & ir_mask(ty));
            emit_store_val(b, 9, i);
            break;

        case IR_GET:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                emit_state_load(b, ty, 9, op->imm);
                emit_store_val(b, 9, i);
            }
            break;

        case IR_PUT:
            if (sty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                emit_load_val(b, 9, op->a);
                emit_state_store(b, sty, 9, op->imm);
            }
            break;

        case IR_ADD:
        case IR_SUB:
        case IR_MUL:
        case IR_AND:
        case IR_OR:
        case IR_XOR:
        case IR_ANDN:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            switch (op->op) {
            case IR_ADD: a64_add_reg(b, is64, 9, 9, 10); break;
            case IR_SUB: a64_sub_reg(b, is64, 9, 9, 10); break;
            case IR_MUL: a64_mul(b, is64, 9, 9, 10); break;
            case IR_AND: a64_and_reg(b, is64, 9, 9, 10); break;
            case IR_OR: a64_orr_reg(b, is64, 9, 9, 10); break;
            case IR_XOR: a64_eor_reg(b, is64, 9, 9, 10); break;
            case IR_ANDN: a64_bic_reg(b, is64, 9, 10, 9); break; // ~a & b = bic(b, a)
            default: break;
            }
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, 9);
            emit_store_val(b, 9, i);
            break;

        case IR_NOT:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, 9, op->a);
            a64_mvn_reg(b, is64, 9, 9);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, 9);
            emit_store_val(b, 9, i);
            break;

        case IR_NEG:
            emit_load_val(b, 9, op->a);
            a64_neg(b, is64, 9, 9);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, 9);
            emit_store_val(b, 9, i);
            break;

        case IR_SHL:
        case IR_SHR:
        case IR_SAR:
        case IR_ROL:
        case IR_ROR:
            if (ty == IR_I32 || ty == IR_I64) {
                emit_load_val(b, 9, op->a);
                emit_load_val(b, 10, op->b);
                switch (op->op) {
                case IR_SHL: a64_lslv(b, is64, 9, 9, 10); break;
                case IR_SHR: a64_lsrv(b, is64, 9, 9, 10); break;
                case IR_SAR: a64_asrv(b, is64, 9, 9, 10); break;
                case IR_ROR: a64_rorv(b, is64, 9, 9, 10); break;
                case IR_ROL:
                    a64_neg(b, is64, 10, 10); // ror by (-n) mod width == rol by n
                    a64_rorv(b, is64, 9, 9, 10);
                    break;
                default: break;
                }
                emit_store_val(b, 9, i);
            } else {
                // i8 / i16: mask count to width-1, shift/rotate cleanly in 32-bit.
                unsigned bits = ir_bits(ty);
                emit_load_val(b, 9, op->a);
                emit_load_val(b, 10, op->b);
                a64_mov_imm32(b, 11, bits - 1u);
                a64_and_reg(b, 0, 10, 10, 11);
                if (op->op == IR_SHL) {
                    a64_lslv(b, 0, 9, 9, 10);
                    emit_mask_int(b, ty, 9);
                } else if (op->op == IR_SHR) {
                    a64_lsrv(b, 0, 9, 9, 10);
                } else if (op->op == IR_SAR) {
                    if (ty == IR_I8) a64_sxtb(b, 0, 9, 9);
                    else a64_sxth(b, 0, 9, 9);
                    a64_asrv(b, 0, 9, 9, 10);
                    emit_mask_int(b, ty, 9);
                } else if (op->op == IR_ROR) {
                    a64_lsrv(b, 0, 11, 9, 10);
                    a64_mov_imm32(b, 12, bits);
                    a64_sub_reg(b, 0, 12, 12, 10);
                    a64_lslv(b, 0, 13, 9, 12);
                    a64_orr_reg(b, 0, 11, 11, 13);
                    a64_cmp_imm(b, 0, 10, 0);
                    a64_csel(b, 0, 9, 9, 11, A64_EQ);
                    emit_mask_int(b, ty, 9);
                } else { // IR_ROL
                    a64_lslv(b, 0, 11, 9, 10);
                    a64_mov_imm32(b, 12, bits);
                    a64_sub_reg(b, 0, 12, 12, 10);
                    a64_lsrv(b, 0, 13, 9, 12);
                    a64_orr_reg(b, 0, 11, 11, 13);
                    a64_cmp_imm(b, 0, 10, 0);
                    a64_csel(b, 0, 9, 9, 11, A64_EQ);
                    emit_mask_int(b, ty, 9);
                }
                emit_store_val(b, 9, i);
            }
            break;

        case IR_CLZ:
            emit_load_val(b, 9, op->a);
            if (ty == IR_I32 || ty == IR_I64) {
                a64_clz(b, is64, 9, 9);
            } else {
                a64_clz(b, 0, 9, 9);
                a64_sub_imm(b, 0, 9, 9, 32u - ir_bits(ty), 0);
            }
            emit_store_val(b, 9, i);
            break;

        case IR_CTZ:
            emit_load_val(b, 9, op->a);
            if (ty == IR_I32 || ty == IR_I64) {
                a64_rbit(b, is64, 9, 9);
                a64_clz(b, is64, 9, 9);
            } else {
                // Set bit `width` so ctz(0) == width.
                a64_mov_imm32(b, 10, 1u << ir_bits(ty));
                a64_orr_reg(b, 0, 9, 9, 10);
                a64_rbit(b, 0, 9, 9);
                a64_clz(b, 0, 9, 9);
            }
            emit_store_val(b, 9, i);
            break;

        case IR_BSWAP:
            emit_load_val(b, 9, op->a);
            if (ty == IR_I16) {
                a64_rev16(b, 0, 9, 9);
                a64_uxth(b, 9, 9);
            } else {
                a64_rev(b, is64, 9, 9);
            }
            emit_store_val(b, 9, i);
            break;

        case IR_UMULH:
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            a64_umulh(b, 9, 9, 10);
            emit_store_val(b, 9, i);
            break;

        case IR_SMULH:
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            a64_smulh(b, 9, 9, 10);
            emit_store_val(b, 9, i);
            break;

        case IR_UDIV:
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            a64_udiv(b, is64, 9, 9, 10);
            emit_store_val(b, 9, i);
            break;

        case IR_UREM:
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            a64_udiv(b, is64, 11, 9, 10);
            a64_msub(b, is64, 11, 11, 10, 9);
            a64_cmp_imm(b, is64, 10, 0);
            a64_csel(b, is64, 9, A64_ZR, 11, A64_EQ);
            emit_store_val(b, 9, i);
            break;

        case IR_SDIV:
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            if (ty == IR_I8) {
                a64_sxtb(b, 0, 9, 9);
                a64_sxtb(b, 0, 10, 10);
            } else if (ty == IR_I16) {
                a64_sxth(b, 0, 9, 9);
                a64_sxth(b, 0, 10, 10);
            }
            a64_sdiv(b, is64, 9, 9, 10);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, 9);
            emit_store_val(b, 9, i);
            break;

        case IR_SREM:
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            if (ty == IR_I8) {
                a64_sxtb(b, 0, 9, 9);
                a64_sxtb(b, 0, 10, 10);
            } else if (ty == IR_I16) {
                a64_sxth(b, 0, 9, 9);
                a64_sxth(b, 0, 10, 10);
            }
            a64_sdiv(b, is64, 11, 9, 10);
            a64_msub(b, is64, 11, 11, 10, 9);
            a64_cmp_imm(b, is64, 10, 0);
            a64_csel(b, is64, 9, A64_ZR, 11, A64_EQ);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, 9);
            emit_store_val(b, 9, i);
            break;

        case IR_EQ:
        case IR_NE:
        case IR_LTU:
        case IR_LEU:
        case IR_LTS:
        case IR_LES: {
            if (sty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            A64Cond cond = A64_EQ;
            if (op->op == IR_LTS || op->op == IR_LES) {
                emit_sext_for_cmp(b, sty, 9);
                emit_sext_for_cmp(b, sty, 10);
                a64_cmp_reg(b, 1, 9, 10);
                cond = op->op == IR_LTS ? A64_LT : A64_LE;
            } else {
                a64_cmp_reg(b, 1, 9, 10);
                if (op->op == IR_EQ) cond = A64_EQ;
                else if (op->op == IR_NE) cond = A64_NE;
                else if (op->op == IR_LTU) cond = A64_LO;
                else cond = A64_LS;
            }
            a64_cset(b, 0, 9, cond);
            emit_store_val(b, 9, i);
            break;
        }

        case IR_SELECT:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            emit_load_val(b, 11, op->c);
            a64_cmp_imm(b, 1, 9, 0);
            a64_csel(b, 1, 9, 10, 11, A64_NE);
            emit_store_val(b, 9, i);
            break;

        case IR_ZEXT:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                // Values are already zero-extended to their width.
                emit_load_val(b, 9, op->a);
                emit_mask_int(b, sty, 9);
                emit_store_val(b, 9, i);
            }
            break;

        case IR_SEXT:
            emit_load_val(b, 9, op->a);
            emit_sext_for_cmp(b, sty, 9);
            emit_mask_int(b, ty, 9);
            emit_store_val(b, 9, i);
            break;

        case IR_TRUNC:
            if (sty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                emit_load_val(b, 9, op->a);
                emit_mask_int(b, ty, 9);
                emit_store_val(b, 9, i);
            }
            break;

        case IR_LOAD:
            if (ty == IR_V128 || (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else {
                unsigned sz = type_size_log2(ty);
                uint32_t bytes = 1u << sz;
                emit_load_val(b, 9, op->a); // addr
                a64_adds_imm(b, 1, 10, 9, bytes, 0);
                A64Fixup f_wrap = a64_b_cond_placeholder(b, A64_CS);
                a64_cmp_reg(b, 1, 10, R_LIMIT);
                A64Fixup f_oob = a64_b_cond_placeholder(b, A64_HI);
                // Fast linear load
                a64_ldr_reg(b, sz, 9, R_DELTA, 9);
                emit_store_val(b, 9, i);
                A64Fixup f_done = a64_b_placeholder(b);
                // Slow path
                size_t slow = a64_pos(b);
                a64_patch_fixup(b, f_wrap, slow);
                a64_patch_fixup(b, f_oob, slow);
                emit_call_op_helper(&st, block, i, 1);
                a64_patch_fixup(b, f_done, a64_pos(b));
            }
            break;

        case IR_STORE:
            if (sty == IR_V128 || (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else {
                unsigned sz = type_size_log2(sty);
                uint32_t bytes = 1u << sz;
                emit_load_val(b, 9, op->a);  // addr
                emit_load_val(b, 11, op->b); // val
                a64_adds_imm(b, 1, 10, 9, bytes, 0);
                A64Fixup f_wrap = a64_b_cond_placeholder(b, A64_CS);
                a64_cmp_reg(b, 1, 10, R_LIMIT);
                A64Fixup f_oob = a64_b_cond_placeholder(b, A64_HI);
                // Fast linear store
                a64_str_reg(b, sz, 11, R_DELTA, 9);
                A64Fixup f_done = a64_b_placeholder(b);
                // Slow path
                size_t slow = a64_pos(b);
                a64_patch_fixup(b, f_wrap, slow);
                a64_patch_fixup(b, f_oob, slow);
                emit_call_op_helper(&st, block, i, 1);
                a64_patch_fixup(b, f_done, a64_pos(b));
            }
            break;

        case IR_CALL: {
            const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
            a64_mov_reg(b, 1, 0, R_STATE);
            emit_load_val(b, 1, op->a);
            emit_load_val(b, 2, op->b);
            emit_load_val(b, 3, op->c);
            a64_mov_imm64(b, 16, (uint64_t)(uintptr_t)h->fn);
            a64_blr(b, 16);
            if (ty != IR_VOID) {
                emit_mask_int(b, ty, 0);
                emit_store_val(b, 0, i);
            }
            break;
        }

        case IR_CALL_IF: {
            const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
            emit_load_val(b, 9, op->a);
            A64Fixup f_skip = a64_cbz_placeholder(b, 1, 9);
            a64_mov_reg(b, 1, 0, R_STATE);
            emit_load_val(b, 1, op->b);
            emit_load_val(b, 2, op->c);
            a64_mov_imm64(b, 3, 0);
            a64_mov_imm64(b, 16, (uint64_t)(uintptr_t)h->fn);
            a64_blr(b, 16);
            if (ty != IR_VOID) emit_mask_int(b, ty, 0);
            A64Fixup f_done = a64_b_placeholder(b);
            a64_patch_fixup(b, f_skip, a64_pos(b));
            if (ty != IR_VOID) a64_mov_imm64(b, 0, 0);
            a64_patch_fixup(b, f_done, a64_pos(b));
            if (ty != IR_VOID) emit_store_val(b, 0, i);
            break;
        }

        case IR_EXIT_IF: {
            emit_load_val(b, 9, op->a);
            A64Fixup f_not_taken = a64_cbz_placeholder(b, 1, 9);
            if (op->aux == IR_TRAP_NONE) {
                a64_mov_imm64(b, 0, (uint64_t)(uintptr_t)block);
                a64_mov_reg(b, 1, 1, R_STATE);
                a64_mov_reg(b, 1, 2, R_EXIT);
                a64_mov_imm64(b, 3, op->imm);
                a64_mov_imm32(b, 4, IR_HINT_NONE);
                a64_mov_imm32(b, 5, op->insn);
                a64_mov_imm64(b, 16, (uint64_t)(uintptr_t)&ir_a64_helper_exit_jump);
                a64_blr(b, 16);
            } else {
                a64_mov_imm64(b, 0, (uint64_t)(uintptr_t)block);
                a64_mov_imm32(b, 1, i);
                a64_mov_reg(b, 1, 2, R_STATE);
                a64_mov_reg(b, 1, 3, R_EXIT);
                a64_mov_imm64(b, 16, (uint64_t)(uintptr_t)&ir_a64_helper_exit_trap);
                a64_blr(b, 16);
            }
            push_exit(&st, a64_b_placeholder(b));
            a64_patch_fixup(b, f_not_taken, a64_pos(b));
            break;
        }

        default: {
            int can_fault = ir_op_exits(op);
            emit_call_op_helper(&st, block, i, can_fault);
            break;
        }
        }
    }

    // Terminator
    a64_mov_imm64(b, 0, (uint64_t)(uintptr_t)block);
    a64_mov_reg(b, 1, 1, R_STATE);
    a64_mov_reg(b, 1, 2, R_EXIT);
    if (block->term.kind == IR_TERM_BRANCH) emit_load_val(b, 3, block->term.cond);
    else if (block->term.kind == IR_TERM_JUMP_IND) emit_load_val(b, 3, block->term.target);
    else a64_mov_imm64(b, 3, 0);
    a64_mov_imm64(b, 16, (uint64_t)(uintptr_t)&ir_a64_helper_term);
    a64_blr(b, 16);

    // Epilogue
    size_t epilogue = a64_pos(b);
    for (size_t k = 0; k < st.exit_len; ++k) a64_patch_fixup(b, st.exits[k], epilogue);
    free(st.exits);

    a64_ldp(b, R_DELTA, R_LIMIT, A64_SP, 48);
    a64_ldp(b, R_EXIT, R_VALS, A64_SP, 32);
    a64_ldp(b, R_STATE, R_MEM, A64_SP, 16);
    a64_ldp_post(b, A64_FP, A64_LR, A64_SP, 64);
    a64_ret(b);

    if (st.oom || !a64_ok(b)) return -1;
    *out_words = a64_pos(b);
    return 0;
}

#include "emit_x86_64.h"

#include "arch/emit/x86_64_asm.h"
#include "arch/window.h"
#include "ir_ops.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Fixed callee-saved register assignment (System V AMD64 ABI):
//   RBX : void *state
//   R12 : const IrMemory *mem
//   R13 : IrExit *exit
//   R14 : uint64_t *values (16 bytes per SSA value)
//   R15 : uintptr_t delta  (cached mem->delta)
//   RBP : uint64_t limit   (cached mem->limit when mem->paged == NULL, else 0)
enum {
    RX_STATE = X64_RBX,
    RX_MEM = X64_R12,
    RX_EXIT = X64_R13,
    RX_VALS = X64_R14,
    RX_DELTA = X64_R15,
    RX_LIMIT = X64_RBP,
};

// ---- Runtime C helpers (identical semantics to emit_aarch64.c & ir_interp.c) ----------------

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
#define X64_ATOMIC_CASE(T)                                                                    \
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
    case 1: X64_ATOMIC_CASE(uint8_t);
    case 2: X64_ATOMIC_CASE(uint16_t);
    case 4: X64_ATOMIC_CASE(uint32_t);
    case 8: X64_ATOMIC_CASE(uint64_t);
    default: *done = 0; return 0;
    }
#undef X64_ATOMIC_CASE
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

static void ir_x64_helper_exit_trap(const IrBlock *b, uint32_t op_idx, void *state, IrExit *exit) {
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

static void ir_x64_helper_exit_jump(const IrBlock *b, void *state, IrExit *exit, uint64_t target, uint8_t hint,
                                    uint32_t insn) {
    memset(exit, 0, sizeof(*exit));
    exit->kind = IR_EXIT_JUMP;
    exit->hint = hint;
    exit->insn = insn;
    exit->pc = target;
    set_state_pc(b, state, target);
}

static void ir_x64_helper_term(const IrBlock *b, void *state, IrExit *exit, uint64_t aux_val) {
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

static int ir_x64_helper_op(const IrBlock *b, uint32_t op_idx, void *state, const IrMemory *mem, IrExit *exit,
                            uint64_t *values) {
    const IrOp *op = &b->ops[op_idx];
    IrType ty = (IrType)op->ty;
    IrType sty = (IrType)op->sty;
    uint64_t a = op->a != IR_NONE ? values[2u * op->a] : 0;
    uint64_t bv = op->b != IR_NONE ? values[2u * op->b] : 0;
    uint64_t c = op->c != IR_NONE ? values[2u * op->c] : 0;
    uint64_t r = 0;

    switch (op->op) {
    case IR_POPCNT: r = ir_op_popcnt(ty, a); break;
    case IR_PARITY8: r = ir_op_parity8(a); break;
    case IR_CLZ: r = ir_op_clz(ty, a); break;
    case IR_CTZ: r = ir_op_ctz(ty, a); break;
    case IR_UDIV: r = ir_op_udiv(ty, a, bv); break;
    case IR_UREM: r = ir_op_urem(ty, a, bv); break;
    case IR_SDIV: r = ir_op_sdiv(ty, a, bv); break;
    case IR_SREM: r = ir_op_srem(ty, a, bv); break;
    case IR_UDIV2: r = ir_op_udiv2(a, bv, c); break;
    case IR_UREM2: r = ir_op_urem2(a, bv, c); break;
    case IR_SDIV2: r = ir_op_sdiv2(a, bv, c); break;
    case IR_SREM2: r = ir_op_srem2(a, bv, c); break;
    case IR_UDIV2_FAULTS: r = ir_op_udiv2_faults(a, bv, c); break;
    case IR_SDIV2_FAULTS: r = ir_op_sdiv2_faults(a, bv, c); break;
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
    case IR_GET:
        if (ty == IR_V128) {
            val_set_v128(values, op_idx, ir_v128_from((const unsigned char *)state + op->imm));
            return 0;
        }
        r = ir_load_le((const unsigned char *)state + op->imm, ir_type_bytes(ty));
        break;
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
        r = sty == IR_V128 ? (val_get_v128(values, op->a).lo & ir_mask(ty)) : ir_op_trunc(ty, a);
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
    case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN: case IR_NOT:
        val_set_v128(values, op_idx,
                     ir_op_v128_bitwise((IrOpcode)op->op, val_get_v128(values, op->a),
                                        op->b != IR_NONE ? val_get_v128(values, op->b) : (IrV128){0, 0}));
        return 0;
    case IR_SELECT:
        val_set_v128(values, op_idx, a ? val_get_v128(values, op->b) : val_get_v128(values, op->c));
        return 0;
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VMINU: case IR_VMAXU:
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
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI:
        val_set_v128(values, op_idx, ir_op_vshift((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a), bv));
        return 0;
    case IR_VBSHL: case IR_VBSHR:
        val_set_v128(values, op_idx, ir_op_vbshift((IrOpcode)op->op, val_get_v128(values, op->a), op->imm));
        return 0;
    case IR_VSHUF32:
        val_set_v128(values, op_idx, ir_op_vshuf32(val_get_v128(values, op->a), op->imm));
        return 0;
    case IR_VUNPCKL: case IR_VUNPCKH:
        val_set_v128(values, op_idx,
                     ir_op_vunpack((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a),
                                   val_get_v128(values, op->b)));
        return 0;
    case IR_VSWIZZLE:
        val_set_v128(values, op_idx, ir_op_vswizzle(val_get_v128(values, op->a), val_get_v128(values, op->b)));
        return 0;
    case IR_VMOVMSK8: r = ir_op_vmovmsk8(val_get_v128(values, op->a)); break;
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        r = ir_op_farith((IrOpcode)op->op, ty, a, bv);
        break;
    case IR_FSQRT: r = ir_op_fsqrt(ty, a); break;
    case IR_FEQ: case IR_FLT: case IR_FLE: r = ir_op_fcmp((IrOpcode)op->op, sty, a, bv); break;
    case IR_FTOSI: r = ir_op_ftosi(ty, sty, a); break;
    case IR_SITOF: r = ir_op_sitof(ty, sty, a); break;
    case IR_FCVT: r = ir_op_fcvt(ty, a); break;
    default: break;
    }

    if (ty != IR_VOID) values[2u * op_idx] = r;
    return 0;
}

// ---- Emitter helpers ------------------------------------------------------------------------

typedef struct {
    X64Buf buf;
    X64Fixup *exits;
    size_t exit_len;
    size_t exit_cap;
    int oom;
} X64EmitState;

static void push_exit(X64EmitState *e, X64Fixup fx) {
    if (e->oom) return;
    if (e->exit_len == e->exit_cap) {
        size_t nc = e->exit_cap ? e->exit_cap * 2 : 32;
        X64Fixup *p = (X64Fixup *)realloc(e->exits, nc * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        e->exits = p;
        e->exit_cap = nc;
    }
    e->exits[e->exit_len++] = fx;
}

static void emit_load_val(X64Buf *b, unsigned reg, IrValue v) {
    if (v == IR_NONE) {
        x64_mov_ri32(b, reg, 0);
        return;
    }
    x64_load_disp(b, 3, reg, RX_VALS, (int32_t)(v * 16u));
}

static void emit_store_val(X64Buf *b, unsigned reg, IrValue v) {
    x64_store_disp(b, 3, RX_VALS, (int32_t)(v * 16u), reg);
}

static unsigned type_size_log2(IrType ty) {
    return ty == IR_I8 ? 0u : ty == IR_I16 ? 1u : ty == IR_I32 ? 2u : 3u;
}

static void emit_mask_int(X64Buf *b, IrType ty, unsigned reg) {
    if (ty == IR_I8) x64_movzx8(b, reg, reg);
    else if (ty == IR_I16) x64_movzx16(b, reg, reg);
    else if (ty == IR_I32) x64_mov_rr(b, 0, reg, reg);
}

static void emit_sext64(X64Buf *b, IrType ty, unsigned reg) {
    if (ty == IR_I8) x64_movsx8(b, 1, reg, reg);
    else if (ty == IR_I16) x64_movsx16(b, 1, reg, reg);
    else if (ty == IR_I32) x64_movsxd(b, reg, reg);
}

static void emit_call_op_helper(X64EmitState *e, const IrBlock *block, uint32_t op_idx, int can_fault) {
    X64Buf *b = &e->buf;
    x64_mov_ri64(b, X64_RDI, (uint64_t)(uintptr_t)block);
    x64_mov_ri32(b, X64_RSI, op_idx);
    x64_mov_rr(b, 1, X64_RDX, RX_STATE);
    x64_mov_rr(b, 1, X64_RCX, RX_MEM);
    x64_mov_rr(b, 1, X64_R8, RX_EXIT);
    x64_mov_rr(b, 1, X64_R9, RX_VALS);
    x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_op);
    x64_call_reg(b, X64_RAX);
    if (can_fault) {
        x64_test_rr(b, 0, X64_RAX, X64_RAX);
        push_exit(e, x64_jcc_placeholder(b, X64_NE));
    }
}

int ir_x64_emit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes) {
    if (!block || !out || !out_bytes) return -1;

    X64EmitState st;
    memset(&st, 0, sizeof(st));
    x64_buf_init(&st.buf, out, cap_bytes);
    X64Buf *b = &st.buf;

    // Prologue: save 6 callee-saved regs (48B) + sub rsp, 8 -> 16-byte aligned RSP before calls.
    x64_push(b, X64_RBP);
    x64_push(b, X64_RBX);
    x64_push(b, X64_R12);
    x64_push(b, X64_R13);
    x64_push(b, X64_R14);
    x64_push(b, X64_R15);
    x64_sub_ri(b, 1, X64_RSP, 8);

    x64_mov_rr(b, 1, RX_STATE, X64_RDI);
    x64_mov_rr(b, 1, RX_MEM, X64_RSI);
    x64_mov_rr(b, 1, RX_EXIT, X64_RDX);
    x64_mov_rr(b, 1, RX_VALS, X64_RCX);

    // Cache linear direct path: delta = mem->delta; limit = mem->paged ? 0 : mem->limit.
    x64_load_disp(b, 3, RX_DELTA, RX_MEM, (int32_t)offsetof(IrMemory, delta));
    x64_load_disp(b, 3, RX_LIMIT, RX_MEM, (int32_t)offsetof(IrMemory, limit));
    x64_load_disp(b, 3, X64_RAX, RX_MEM, (int32_t)offsetof(IrMemory, paged));
    x64_mov_ri32(b, X64_RCX, 0);
    x64_test_rr(b, 1, X64_RAX, X64_RAX);
    x64_cmovcc(b, X64_NE, 1, RX_LIMIT, X64_RCX);

    for (uint32_t i = 0; i < block->nops; ++i) {
        const IrOp *op = &block->ops[i];
        IrType ty = (IrType)op->ty;
        IrType sty = (IrType)op->sty;
        int is64 = (ty == IR_I64);

        switch (op->op) {
        case IR_NOP:
            break;

        case IR_CONST:
            x64_mov_ri64(b, X64_RAX, op->imm & ir_mask(ty));
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_GET:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                x64_load_disp(b, type_size_log2(ty), X64_RAX, RX_STATE, (int32_t)op->imm);
                emit_store_val(b, X64_RAX, i);
            }
            break;

        case IR_PUT:
            if (sty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                emit_load_val(b, X64_RAX, op->a);
                x64_store_disp(b, type_size_log2(sty), RX_STATE, (int32_t)op->imm, X64_RAX);
            }
            break;

        case IR_ADD: case IR_SUB: case IR_MUL:
        case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            switch (op->op) {
            case IR_ADD: x64_add_rr(b, is64, X64_RAX, X64_RCX); break;
            case IR_SUB: x64_sub_rr(b, is64, X64_RAX, X64_RCX); break;
            case IR_MUL: x64_imul_rr(b, is64, X64_RAX, X64_RCX); break;
            case IR_AND: x64_and_rr(b, is64, X64_RAX, X64_RCX); break;
            case IR_OR:  x64_or_rr(b, is64, X64_RAX, X64_RCX); break;
            case IR_XOR: x64_xor_rr(b, is64, X64_RAX, X64_RCX); break;
            case IR_ANDN:
                x64_not_r(b, is64, X64_RAX);
                x64_and_rr(b, is64, X64_RAX, X64_RCX);
                break;
            default: break;
            }
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_NOT:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, X64_RAX, op->a);
            x64_not_r(b, is64, X64_RAX);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_NEG:
            emit_load_val(b, X64_RAX, op->a);
            x64_neg_r(b, is64, X64_RAX);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
            if (ty == IR_I32 || ty == IR_I64) {
                emit_load_val(b, X64_RAX, op->a);
                emit_load_val(b, X64_RCX, op->b);
                if (op->op == IR_SHL) x64_shl_cl(b, is64, X64_RAX);
                else if (op->op == IR_SHR) x64_shr_cl(b, is64, X64_RAX);
                else if (op->op == IR_SAR) x64_sar_cl(b, is64, X64_RAX);
                else if (op->op == IR_ROL) x64_rol_cl(b, is64, X64_RAX);
                else x64_ror_cl(b, is64, X64_RAX);
                emit_store_val(b, X64_RAX, i);
            } else {
                unsigned bits = ir_bits(ty);
                emit_load_val(b, X64_RAX, op->a);
                emit_load_val(b, X64_RCX, op->b);
                x64_and_ri(b, 0, X64_RCX, (int32_t)(bits - 1u));
                if (op->op == IR_SHL) {
                    x64_shl_cl(b, 0, X64_RAX);
                    emit_mask_int(b, ty, X64_RAX);
                } else if (op->op == IR_SHR) {
                    x64_shr_cl(b, 0, X64_RAX);
                } else if (op->op == IR_SAR) {
                    if (ty == IR_I8) x64_movsx8(b, 0, X64_RAX, X64_RAX);
                    else x64_movsx16(b, 0, X64_RAX, X64_RAX);
                    x64_sar_cl(b, 0, X64_RAX);
                    emit_mask_int(b, ty, X64_RAX);
                } else {
                    x64_mov_rr(b, 0, X64_RDX, X64_RAX);
                    if (op->op == IR_ROR) x64_shr_cl(b, 0, X64_RDX);
                    else x64_shl_cl(b, 0, X64_RDX);
                    x64_mov_ri32(b, X64_R8, bits);
                    x64_sub_rr(b, 0, X64_R8, X64_RCX);
                    x64_mov_rr(b, 0, X64_R9, X64_RAX);
                    x64_mov_rr(b, 0, X64_R10, X64_RCX);
                    x64_mov_rr(b, 0, X64_RCX, X64_R8);
                    if (op->op == IR_ROR) x64_shl_cl(b, 0, X64_R9);
                    else x64_shr_cl(b, 0, X64_R9);
                    x64_or_rr(b, 0, X64_RDX, X64_R9);
                    x64_test_rr(b, 0, X64_R10, X64_R10);
                    x64_cmovcc(b, X64_NE, 0, X64_RAX, X64_RDX);
                    emit_mask_int(b, ty, X64_RAX);
                }
                emit_store_val(b, X64_RAX, i);
            }
            break;

        case IR_BSWAP:
            emit_load_val(b, X64_RAX, op->a);
            if (ty == IR_I16) {
                x64_bswap(b, 0, X64_RAX);
                x64_shr_imm(b, 0, X64_RAX, 16);
            } else {
                x64_bswap(b, is64, X64_RAX);
            }
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_UMULH:
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            x64_mul_r(b, 1, X64_RCX);
            emit_store_val(b, X64_RDX, i);
            break;

        case IR_SMULH:
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            x64_imul_r(b, 1, X64_RCX);
            emit_store_val(b, X64_RDX, i);
            break;

        case IR_EQ: case IR_NE: case IR_LTU: case IR_LEU: case IR_LTS: case IR_LES: {
            if (sty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            X64Cond cc = X64_E;
            if (op->op == IR_LTS || op->op == IR_LES) {
                emit_sext64(b, sty, X64_RAX);
                emit_sext64(b, sty, X64_RCX);
                x64_cmp_rr(b, 1, X64_RAX, X64_RCX);
                cc = op->op == IR_LTS ? X64_L : X64_LE;
            } else {
                x64_cmp_rr(b, 1, X64_RAX, X64_RCX);
                cc = op->op == IR_EQ ? X64_E : op->op == IR_NE ? X64_NE : op->op == IR_LTU ? X64_B : X64_BE;
            }
            x64_setcc(b, cc, X64_RAX);
            x64_movzx8(b, X64_RAX, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;
        }

        case IR_SELECT:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            emit_load_val(b, X64_RDX, op->c);
            x64_test_rr(b, 1, X64_RAX, X64_RAX);
            x64_cmovcc(b, X64_NE, 1, X64_RDX, X64_RCX);
            emit_store_val(b, X64_RDX, i);
            break;

        case IR_ZEXT:
            if (ty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                emit_load_val(b, X64_RAX, op->a);
                emit_mask_int(b, sty, X64_RAX);
                emit_store_val(b, X64_RAX, i);
            }
            break;

        case IR_SEXT:
            emit_load_val(b, X64_RAX, op->a);
            emit_sext64(b, sty, X64_RAX);
            emit_mask_int(b, ty, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_TRUNC:
            if (sty == IR_V128) {
                emit_call_op_helper(&st, block, i, 0);
            } else {
                emit_load_val(b, X64_RAX, op->a);
                emit_mask_int(b, ty, X64_RAX);
                emit_store_val(b, X64_RAX, i);
            }
            break;

        case IR_LOAD:
            if (ty == IR_V128 || (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else {
                unsigned sz = type_size_log2(ty);
                int32_t bytes = (int32_t)(1u << sz);
                emit_load_val(b, X64_RAX, op->a); // addr
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_ri(b, 1, X64_RCX, bytes);
                X64Fixup f_wrap = x64_jcc_placeholder(b, X64_B); // CF=1
                x64_cmp_rr(b, 1, X64_RCX, RX_LIMIT);
                X64Fixup f_oob = x64_jcc_placeholder(b, X64_A);
                x64_load_sib(b, sz, X64_RAX, RX_DELTA, X64_RAX);
                emit_store_val(b, X64_RAX, i);
                X64Fixup f_done = x64_jmp_placeholder(b);
                size_t slow = x64_pos(b);
                x64_patch_fixup(b, f_wrap, slow);
                x64_patch_fixup(b, f_oob, slow);
                emit_call_op_helper(&st, block, i, 1);
                x64_patch_fixup(b, f_done, x64_pos(b));
            }
            break;

        case IR_STORE:
            if (sty == IR_V128 || (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else {
                unsigned sz = type_size_log2(sty);
                int32_t bytes = (int32_t)(1u << sz);
                emit_load_val(b, X64_RAX, op->a); // addr
                emit_load_val(b, X64_RDX, op->b); // val
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_ri(b, 1, X64_RCX, bytes);
                X64Fixup f_wrap = x64_jcc_placeholder(b, X64_B);
                x64_cmp_rr(b, 1, X64_RCX, RX_LIMIT);
                X64Fixup f_oob = x64_jcc_placeholder(b, X64_A);
                x64_store_sib(b, sz, RX_DELTA, X64_RAX, X64_RDX);
                X64Fixup f_done = x64_jmp_placeholder(b);
                size_t slow = x64_pos(b);
                x64_patch_fixup(b, f_wrap, slow);
                x64_patch_fixup(b, f_oob, slow);
                emit_call_op_helper(&st, block, i, 1);
                x64_patch_fixup(b, f_done, x64_pos(b));
            }
            break;

        case IR_CALL: {
            const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
            x64_mov_rr(b, 1, X64_RDI, RX_STATE);
            emit_load_val(b, X64_RSI, op->a);
            emit_load_val(b, X64_RDX, op->b);
            emit_load_val(b, X64_RCX, op->c);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)h->fn);
            x64_call_reg(b, X64_RAX);
            if (ty != IR_VOID) {
                emit_mask_int(b, ty, X64_RAX);
                emit_store_val(b, X64_RAX, i);
            }
            break;
        }

        case IR_CALL_IF: {
            const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
            emit_load_val(b, X64_RAX, op->a);
            x64_test_rr(b, 1, X64_RAX, X64_RAX);
            X64Fixup f_skip = x64_jcc_placeholder(b, X64_E);
            x64_mov_rr(b, 1, X64_RDI, RX_STATE);
            emit_load_val(b, X64_RSI, op->b);
            emit_load_val(b, X64_RDX, op->c);
            x64_mov_ri32(b, X64_RCX, 0);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)h->fn);
            x64_call_reg(b, X64_RAX);
            if (ty != IR_VOID) emit_mask_int(b, ty, X64_RAX);
            X64Fixup f_done = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_skip, x64_pos(b));
            if (ty != IR_VOID) x64_mov_ri32(b, X64_RAX, 0);
            x64_patch_fixup(b, f_done, x64_pos(b));
            if (ty != IR_VOID) emit_store_val(b, X64_RAX, i);
            break;
        }

        case IR_EXIT_IF: {
            emit_load_val(b, X64_RAX, op->a);
            x64_test_rr(b, 1, X64_RAX, X64_RAX);
            X64Fixup f_skip = x64_jcc_placeholder(b, X64_E);
            if (op->aux == IR_TRAP_NONE) {
                x64_mov_ri64(b, X64_RDI, (uint64_t)(uintptr_t)block);
                x64_mov_rr(b, 1, X64_RSI, RX_STATE);
                x64_mov_rr(b, 1, X64_RDX, RX_EXIT);
                x64_mov_ri64(b, X64_RCX, op->imm);
                x64_mov_ri32(b, X64_R8, IR_HINT_NONE);
                x64_mov_ri32(b, X64_R9, op->insn);
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_exit_jump);
                x64_call_reg(b, X64_RAX);
            } else {
                x64_mov_ri64(b, X64_RDI, (uint64_t)(uintptr_t)block);
                x64_mov_ri32(b, X64_RSI, i);
                x64_mov_rr(b, 1, X64_RDX, RX_STATE);
                x64_mov_rr(b, 1, X64_RCX, RX_EXIT);
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_exit_trap);
                x64_call_reg(b, X64_RAX);
            }
            push_exit(&st, x64_jmp_placeholder(b));
            x64_patch_fixup(b, f_skip, x64_pos(b));
            break;
        }

        default:
            emit_call_op_helper(&st, block, i, ir_op_exits(op));
            break;
        }
    }

    // Terminator
    x64_mov_ri64(b, X64_RDI, (uint64_t)(uintptr_t)block);
    x64_mov_rr(b, 1, X64_RSI, RX_STATE);
    x64_mov_rr(b, 1, X64_RDX, RX_EXIT);
    if (block->term.kind == IR_TERM_BRANCH) emit_load_val(b, X64_RCX, block->term.cond);
    else if (block->term.kind == IR_TERM_JUMP_IND) emit_load_val(b, X64_RCX, block->term.target);
    else x64_mov_ri32(b, X64_RCX, 0);
    x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_term);
    x64_call_reg(b, X64_RAX);

    // Epilogue
    size_t epilogue = x64_pos(b);
    for (size_t k = 0; k < st.exit_len; ++k) x64_patch_fixup(b, st.exits[k], epilogue);
    free(st.exits);

    x64_add_ri(b, 1, X64_RSP, 8);
    x64_pop(b, X64_R15);
    x64_pop(b, X64_R14);
    x64_pop(b, X64_R13);
    x64_pop(b, X64_R12);
    x64_pop(b, X64_RBX);
    x64_pop(b, X64_RBP);
    x64_ret(b);

    if (st.oom || !x64_ok(b)) return -1;
    *out_bytes = x64_pos(b);
    return 0;
}

#include "emit_aarch64.h"

#include "arch/emit/aarch64_asm.h"
#include "arch/window.h"
#include "ir_jit_fast.h"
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
//   x23 : IrJitFastCtx *fast (in ir_a64_emit_jit mode), or uintptr_t delta (in 4-arg ir_a64_emit mode)
//   x24 : self-loop budget counter (when has_self_loop), SSA pool reg (otherwise in ir_a64_emit_jit), or limit (4-arg)
//   x25..x28 (callee-saved) + x14..x15 (caller-saved) : linear-scan scalar SSA value register pool & GPR pins
//   v8..v15 (128-bit Q regs, low d8..d15 saved in outer frame) : cross-block pinned guest vector slots
//   v16..v31 (caller-saved 128-bit Q regs) : linear-scan IR_V128 vector SSA value register pool
enum {
    R_STATE = 19,
    R_MEM = 20,
    R_EXIT = 21,
    R_VALS = 22,
    R_FAST = 23,
    R_DELTA = 23,
    R_LIMIT = 24,
    R_LOOP_B = 24,
    R_ENV = 17,
};

static inline int a64_host_has_crypto(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return 1;
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && defined(__ARM_FEATURE_AES)
    return 1;
#else
    return 0;
#endif
}

static inline int a64_host_has_sha2(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return 1;
#elif defined(__aarch64__) && (defined(__ARM_FEATURE_SHA2) || defined(__ARM_FEATURE_CRYPTO))
    return 1;
#else
    return 0;
#endif
}

static inline int a64_host_has_crc32(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return 1;
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    return 1;
#else
    return 0;
#endif
}

// ---- Runtime C helpers (called from JIT code via BLR) ---------------------------------------

static uint32_t g_a64_unaligned_atomic_lock;

static inline void a64_unaligned_atomic_lock(void) {
    uint32_t expected = 0;
    while (!__atomic_compare_exchange_n(&g_a64_unaligned_atomic_lock, &expected, 1u, 1,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        expected = 0;
    }
}

static inline void a64_unaligned_atomic_unlock(void) {
    __atomic_store_n(&g_a64_unaligned_atomic_lock, 0u, __ATOMIC_RELEASE);
}

static int mem_read_slow(const IrMemory *m, IrJitFastCtx *fast, uint64_t addr, void *out, size_t size) {
    void *p = ir_jit_direct_ptr(m, fast, addr, size, 0);
    if (p) {
        memcpy(out, p, size);
        return 0;
    }
    return m->read(m->ctx, addr, out, size);
}

static int mem_write_slow(const IrMemory *m, IrJitFastCtx *fast, uint64_t addr, const void *in, size_t size) {
    void *p = ir_jit_direct_ptr(m, fast, addr, size, 1);
    if (p) {
        memcpy(p, in, size);
        return 0;
    }
    if (fast) ir_jit_tlb_flush(fast);
    return m->write(m->ctx, addr, in, size);
}

static uint64_t host_atomic_rmw(void *p, unsigned size, IrOpcode op, IrRmw rmw_op, uint64_t v, uint64_t expected,
                                int *done) {
    *done = 1;
    if (((uintptr_t)p & (size - 1u)) != 0) {
        *done = 0;
        return 0;
    }
    if (size == 1) {
        uint8_t *q = (uint8_t *)p, x = (uint8_t)v, e = (uint8_t)expected;
        if (op == IR_CMPXCHG) {
            __atomic_compare_exchange_n(q, &e, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return (uint64_t)e;
        }
        switch (rmw_op) {
        case IR_RMW_ADD: return (uint64_t)__atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_AND: return (uint64_t)__atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_OR: return (uint64_t)__atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_XOR: return (uint64_t)__atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);
        default: return (uint64_t)__atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);
        }
    }
    if (size == 2) {
        uint16_t *q = (uint16_t *)p, x = (uint16_t)v, e = (uint16_t)expected;
        if (op == IR_CMPXCHG) {
            __atomic_compare_exchange_n(q, &e, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return (uint64_t)e;
        }
        switch (rmw_op) {
        case IR_RMW_ADD: return (uint64_t)__atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_AND: return (uint64_t)__atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_OR: return (uint64_t)__atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_XOR: return (uint64_t)__atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);
        default: return (uint64_t)__atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);
        }
    }
    if (size == 4) {
        uint32_t *q = (uint32_t *)p, x = (uint32_t)v, e = (uint32_t)expected;
        if (op == IR_CMPXCHG) {
            __atomic_compare_exchange_n(q, &e, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return (uint64_t)e;
        }
        switch (rmw_op) {
        case IR_RMW_ADD: return (uint64_t)__atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_AND: return (uint64_t)__atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_OR: return (uint64_t)__atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_XOR: return (uint64_t)__atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);
        default: return (uint64_t)__atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);
        }
    }
    if (size == 8) {
        uint64_t *q = (uint64_t *)p, x = (uint64_t)v, e = (uint64_t)expected;
        if (op == IR_CMPXCHG) {
            __atomic_compare_exchange_n(q, &e, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return (uint64_t)e;
        }
        switch (rmw_op) {
        case IR_RMW_ADD: return (uint64_t)__atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_AND: return (uint64_t)__atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_OR: return (uint64_t)__atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);
        case IR_RMW_XOR: return (uint64_t)__atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);
        default: return (uint64_t)__atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);
        }
    }
    *done = 0;
    return 0;
}

static void fill_fault(const IrBlock *b, const IrOp *op, void *state, uint64_t *values,
                       int fault, uint64_t addr, int write, IrExit *exit) {
    ir_jit_exit_fault(b, op, state, values, fault, addr, write, exit);
}

static void ir_a64_helper_exit_trap(const IrBlock *b, uint32_t op_idx, void *state, IrExit *exit, uint64_t *values) {
    ir_jit_exit_trap(b, op_idx, state, exit, values);
}

// 6-argument C slow-path helpers for inline 4 KiB software TLB misses (fit completely in x0..x5).
static uint64_t ir_a64_tlb_load_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                     IrJitFastCtx *fast, uint64_t addr, uint32_t op_and_size) {
    uint32_t op_idx = op_and_size & 0xffffffu;
    uint32_t size = op_and_size >> 24;
    int fault = 0;
    fast->exit->kind = 0;
    uint64_t val = ir_jit_tlb_load_slow(mem, fast, addr, size, ir_jit_op_is_stack(b, op_idx), &fault);
    if (fault != 0) fill_fault(b, &b->ops[op_idx], state, fast->values, fault, addr, 0, fast->exit);
    return val;
}

static int ir_a64_tlb_store_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                 IrJitFastCtx *fast, uint64_t addr, uint64_t val) {
    uint32_t info = fast->cur_op_info;
    uint32_t op_idx = info & 0xffffffu;
    uint32_t size = info >> 24;
    int fault = ir_jit_tlb_store_slow(mem, fast, addr, val, size, ir_jit_op_is_stack(b, op_idx));
    if (fault != 0) {
        fill_fault(b, &b->ops[op_idx], state, fast->values, fault, addr, 1, fast->exit);
        return 1;
    }
    return 0;
}

static int ir_a64_tlb_v128_load_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                     IrJitFastCtx *fast, uint64_t addr, uint32_t op_idx) {
    const IrOp *op = &b->ops[op_idx];
    int fault = 0;
    IrV128 v = ir_jit_tlb_load_v128_slow(mem, fast, addr, op->aux, ir_jit_op_is_stack(b, op_idx), &fault);
    if (fault != 0) {
        fill_fault(b, op, state, fast->values, fault, addr, 0, fast->exit);
        return 1;
    }
    fast->values[2u * op_idx] = v.lo;
    fast->values[2u * op_idx + 1u] = v.hi;
    return 0;
}

static int ir_a64_tlb_v128_store_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                      IrJitFastCtx *fast, uint64_t addr, uint32_t op_idx) {
    const IrOp *op = &b->ops[op_idx];
    IrV128 v = {fast->values[2u * op->b], fast->values[2u * op->b + 1u]};
    int fault = ir_jit_tlb_store_v128_slow(mem, fast, addr, v, op->aux, ir_jit_op_is_stack(b, op_idx));
    if (fault != 0) {
        fill_fault(b, op, state, fast->values, fault, addr, 1, fast->exit);
        return 1;
    }
    return 0;
}

static int ir_a64_tlb_store_state_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                       IrJitFastCtx *fast, uint64_t addr, uint32_t op_idx) {
    const IrOp *op = &b->ops[op_idx];
    uint32_t off = ir_state_span_offset(op->imm);
    uint32_t bytes = ir_state_span_bytes(op->imm);
    int fault = mem_write_slow(mem, fast, addr, (const unsigned char *)state + off, bytes);
    if (fault != 0) {
        fill_fault(b, op, state, fast->values, fault, addr, 1, fast->exit);
        return 1;
    }
    ir_jit_tlb_try_fill_extent(mem, fast, addr, ir_jit_op_is_stack(b, op_idx));
    return 0;
}

static void ir_a64_helper_term(const IrBlock *b, void *state, IrExit *exit, uint64_t aux_val) {
    ir_jit_exit_term(b, state, exit, aux_val);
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
                            uint64_t *values, IrJitFastCtx *fast) {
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
                    : mem_read_slow(mem, fast, a, buf, bytes);
        if (f) {
            fill_fault(b, op, state, values, f, a, 0, exit);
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
                    : mem_write_slow(mem, fast, a, buf, bytes);
        if (f) {
            fill_fault(b, op, state, values, f, a, 1, exit);
            return 1;
        }
        return 0;
    }
    case IR_LOAD_STATE: {
        uint32_t off = ir_state_span_offset(op->imm);
        uint32_t bytes = ir_state_span_bytes(op->imm);
        int f = mem_read_slow(mem, fast, a, (unsigned char *)state + off, bytes);
        if (f) {
            fill_fault(b, op, state, values, f, a, 0, exit);
            return 1;
        }
        return 0;
    }
    case IR_STORE_STATE: {
        if (op->b != IR_NONE && bv == 0) return 0;
        uint32_t off = ir_state_span_offset(op->imm);
        uint32_t bytes = ir_state_span_bytes(op->imm);
        int f = mem_write_slow(mem, fast, a, (const unsigned char *)state + off, bytes);
        if (f) {
            fill_fault(b, op, state, values, f, a, 1, exit);
            return 1;
        }
        return 0;
    }
    case IR_ATOMIC_RMW:
    case IR_CMPXCHG: {
        unsigned bytes = ir_type_bytes(ty);
        if ((op->aux & IR_MEM_ALIGNED) && bytes > 1 && (a & (bytes - 1u)) != 0) {
            fill_fault(b, op, state, values, IR_FAULT_GENERAL, a, 1, exit);
            return 1;
        }
        if (op->op == IR_CMPXCHG && ty == IR_V128) {
            IrV128 exp = val_get_v128(values, op->b);
            IrV128 rep = val_get_v128(values, op->c);
            void *direct = ir_jit_direct_ptr(mem, fast, a, 16, 1);
            if (direct && ((uintptr_t)direct & 15u) == 0) {
#if defined(__aarch64__)
                uint64_t old_lo, old_hi;
                uint32_t st_fail;
                __asm__ __volatile__("1:\n\t"
                                     "ldaxp %0, %1, [%3]\n\t"
                                     "cmp %0, %4\n\t"
                                     "ccmp %1, %5, #0, eq\n\t"
                                     "b.ne 2f\n\t"
                                     "stlxp %w2, %6, %7, [%3]\n\t"
                                     "cbnz %w2, 1b\n\t"
                                     "b 3f\n\t"
                                     "2:\n\t"
                                     "clrex\n\t"
                                     "3:\n\t"
                                     : "=&r"(old_lo), "=&r"(old_hi), "=&r"(st_fail)
                                     : "r"(direct), "r"(exp.lo), "r"(exp.hi), "r"(rep.lo), "r"(rep.hi)
                                     : "cc", "memory");
                val_set_v128(values, op_idx, (IrV128){old_lo, old_hi});
                return 0;
#endif
            }
            unsigned char buf[16] = {0};
            a64_unaligned_atomic_lock();
            int f = mem_read_slow(mem, fast, a, buf, 16);
            if (f) {
                a64_unaligned_atomic_unlock();
                fill_fault(b, op, state, values, f, a, 0, exit);
                return 1;
            }
            IrV128 old = ir_v128_from(buf);
            if (old.lo == exp.lo && old.hi == exp.hi) {
                ir_v128_bytes(rep, buf);
                f = mem_write_slow(mem, fast, a, buf, 16);
            }
            a64_unaligned_atomic_unlock();
            if (f) {
                fill_fault(b, op, state, values, f, a, 1, exit);
                return 1;
            }
            val_set_v128(values, op_idx, old);
            return 0;
        }
        void *direct = ir_jit_direct_ptr(mem, fast, a, bytes, 1);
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
        a64_unaligned_atomic_lock();
        int f = mem_read_slow(mem, fast, a, buf, bytes);
        if (f) {
            a64_unaligned_atomic_unlock();
            fill_fault(b, op, state, values, f, a, 0, exit);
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
        f = mem_write_slow(mem, fast, a, buf, bytes);
        a64_unaligned_atomic_unlock();
        if (f) {
            fill_fault(b, op, state, values, f, a, 1, exit);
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
    case IR_VCMPGT:
    case IR_VMINU:
    case IR_VMAXU:
    case IR_VMINS:
    case IR_VMAXS:
    case IR_VADDS:
    case IR_VSUBS:
    case IR_VADDUS:
    case IR_VSUBUS:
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
    case IR_VSHLV:
    case IR_VSHRV:
    case IR_VSARV:
        val_set_v128(values, op_idx,
                     ir_op_vshiftv((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a),
                                   val_get_v128(values, op->b)));
        return 0;
    case IR_VPACKSS:
    case IR_VPACKUS:
        val_set_v128(values, op_idx,
                     ir_op_vpack((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a),
                                 val_get_v128(values, op->b)));
        return 0;
    case IR_VPMADDWD:
        val_set_v128(values, op_idx, ir_op_vpmaddwd(val_get_v128(values, op->a), val_get_v128(values, op->b)));
        return 0;
    case IR_VPSADBW:
        val_set_v128(values, op_idx, ir_op_vpsadbw(val_get_v128(values, op->a), val_get_v128(values, op->b)));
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

// ---- Linear-scan SSA Register Allocator & Emitter helpers -----------------------------------

enum {
    A64_CALLER_POOL_CAP = 10, // x14, x15 (survive IR_CALL) + x0..x7 (survive inline ops & fast mem stubs)
    A64_CALLEE_POOL_CAP = 5,  // x24..x28 (or x25..x28 in !with_fast mode)
    A64_VEC_POOL_CAP = 16,    // v16..v31 (100% caller-saved 128-bit AdvSIMD Q registers)
};

typedef struct {
    int8_t *reg_of;          // host GPR for scalar SSA value i, or -1 if memory/const
    int8_t *vreg_of;         // host AdvSIMD Q reg (16..31) for IR_V128 SSA value i, or -1 if memory
    uint8_t *need_mem;       // 1 if value i is read from values[] by a C helper or IR_OP_COLD recovery
    uint8_t *dead;           // 1 if pure hot op i has no remaining hot/cold consumers (e.g. FOLLOWER addr)
    uint32_t *last_use;      // last op index (or nops for terminator) consuming value i
    uint16_t *vreg_live_mask;// bitmask of v16..v31 live across op i (for out-of-line mem slow stubs)
    uint8_t *x07_live_mask;  // bitmask of x0..x7 live across op i (for out-of-line mem slow stubs)
    uint8_t caller_busy[A64_CALLER_POOL_CAP];
    uint8_t callee_busy[A64_CALLEE_POOL_CAP];
    uint8_t vreg_busy[A64_VEC_POOL_CAP];
    uint8_t caller_regs[A64_CALLER_POOL_CAP];
    uint8_t callee_regs[A64_CALLEE_POOL_CAP];
    unsigned ncaller;
    unsigned ncallee;
} A64RegAlloc;

// Returns 1 iff op is lowered via `ir_a64_helper_op` (which reads inputs from values[] and writes output to values[]).
static int a64_op_uses_val_helper(const IrOp *op, int with_fast) {
    IrType ty = (IrType)op->ty;
    IrType sty = (IrType)op->sty;
    switch (op->op) {
    case IR_NOP:
    case IR_CONST:
    case IR_GET:
    case IR_PUT:
    case IR_NEG:
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
    case IR_CLZ: case IR_CTZ: case IR_BSWAP: case IR_PARITY8: case IR_POPCNT:
    case IR_UMULH: case IR_SMULH:
    case IR_UDIV: case IR_UREM: case IR_SDIV: case IR_SREM:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN: case IR_NOT:
    case IR_EQ: case IR_NE: case IR_ADDV: case IR_SUBV:
    case IR_SELECT:
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: case IR_FSQRT:
    case IR_FEQ: case IR_FLT: case IR_FLE:
    case IR_FTOSI: case IR_SITOF: case IR_FCVT:
    case IR_VBSHL: case IR_VBSHR: case IR_VSPLAT: case IR_VSHUF32: case IR_VMOVMSK8:
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI:
    case IR_VADD: case IR_VSUB: case IR_VCMPEQ: case IR_VCMPGT:
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
    case IR_VPMADDWD: case IR_VPSADBW:
    case IR_VUNPCKL: case IR_VUNPCKH: case IR_VSWIZZLE: case IR_VEXTMUL:
    case IR_CALL: case IR_CALL_IF: case IR_EXIT_IF:
        return 0;
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV:
        return op->aux < 2 || op->aux > 3;
    case IR_VPACKSS: case IR_VPACKUS:
        return op->aux < 1 || op->aux > 2;
    case IR_ADD: case IR_SUB: case IR_MUL:
        return ty == IR_V128;
    case IR_VMUL: case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
        return op->aux > 2;
    case IR_LTU: case IR_LEU: case IR_LTS: case IR_LES:
        return sty == IR_V128;
    case IR_LOAD:
        if (!with_fast) return 1;
        return ty != IR_V128 && (op->aux & IR_MEM_ALIGNED) != 0;
    case IR_STORE:
        if (!with_fast) return 1;
        return sty != IR_V128 && (op->aux & IR_MEM_ALIGNED) != 0;
    case IR_STORE_STATE:
        return !ir_jit_is_fast_store_state(op, with_fast);
    default:
        return 1;
    }
}

// Returns 1 iff op may execute a BLR that clobbers caller-saved x14..x15 on a path continuing in the block.
static int a64_op_may_call_c(const IrOp *op, int with_fast) {
    if (op->flags & IR_OP_COLD) return 0;
    if (a64_op_uses_val_helper(op, with_fast)) return 1;
    if (!with_fast && (op->op == IR_LOAD || op->op == IR_STORE)) return 1;
    return 0;
}

// Returns 1 iff op may execute a BLR that clobbers v16..v31 without saving them.
// In with_fast mode, IR_LOAD/IR_STORE save live v16..v31 inside their out-of-line cold stubs.
static int a64_op_may_clobber_vregs(const IrOp *op, int with_fast) {
    if (op->flags & IR_OP_COLD) return 0;
    if (a64_op_uses_val_helper(op, with_fast)) return 1;
    if (!with_fast && (op->op == IR_LOAD || op->op == IR_STORE)) return 1;
    return op->op == IR_CALL || op->op == IR_CALL_IF;
}

// Returns 1 iff op is a pure-inline IrSimdCall that never invokes C and never touches x0..x7.
static int a64_call_is_pure_inline_simd(const IrBlock *block, const IrOp *op,
                                        const uint16_t *pin_off, unsigned npinned,
                                        const uint16_t *vpin_off, unsigned nvpinned) {
    if (op->op != IR_CALL || !block->guest || !block->guest->simd_call) return 0;
    if (op->a >= block->nops || op->b >= block->nops || op->c >= block->nops ||
        block->ops[op->a].op != IR_CONST || block->ops[op->b].op != IR_CONST || block->ops[op->c].op != IR_CONST)
        return 0;
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    IrSimdCall sc;
    if (!block->guest->simd_call(h->id, block->ops[op->a].imm, block->ops[op->b].imm, block->ops[op->c].imm, &sc))
        return 0;
    if (sc.op == IR_SIMD_SHA256) {
        if (!a64_host_has_sha2() || sc.sha_kind > IR_SHA256_SU1) return 0;
        const uint32_t slots[3] = {sc.dst, sc.lhs, sc.src};
        for (unsigned k = 0; k < 3u; ++k) {
            if ((slots[k] & 15u) != 0 || (slots[k] >> 4) > 0xfffu) return 0;
            for (unsigned p = 0; p < npinned; ++p)
                if (slots[k] < pin_off[p] + 8u && slots[k] + 16u > pin_off[p]) return 0;
            for (unsigned p = 0; p < nvpinned; ++p)
                if (slots[k] < vpin_off[p] + 16u && slots[k] + 16u > vpin_off[p] && slots[k] != vpin_off[p])
                    return 0;
        }
        return 1;
    }
    if (ir_simd_call_extended(&sc)) return 0;
    if ((sc.dst & 15u) != 0 || (sc.dst >> 4) > 0xfffu || (sc.src & 15u) != 0 || (sc.src >> 4) > 0xfffu)
        return 0;
    for (unsigned p = 0; p < npinned; ++p) {
        uint64_t base = pin_off[p];
        if ((sc.dst < base + 8u && sc.dst + 16u > base) || (sc.src < base + 8u && sc.src + 16u > base))
            return 0;
    }
    for (unsigned p = 0; p < nvpinned; ++p) {
        uint64_t base = vpin_off[p];
        if ((sc.dst < base + 16u && sc.dst + 16u > base && sc.dst != base) ||
            (sc.src < base + 16u && sc.src + 16u > base && sc.src != base))
            return 0;
    }
    if (sc.op == IR_SIMD_CRC32) {
        if (!a64_host_has_crc32() || sc.blend_shift > 3u || ((sc.src + 8u) >> 2) > 0xfffu) return 0;
        for (unsigned p = 0; p < nvpinned; ++p) {
            uint64_t base = vpin_off[p];
            if (sc.src < base + 16u && sc.src + 16u > base) return 0;
        }
        return 1;
    }
    if (sc.op == IR_SIMD_AES) return a64_host_has_crypto() && sc.aes_kind <= 4u;
    if (sc.op == IR_SIMD_CLMUL) return a64_host_has_crypto();
    if (sc.op == IR_SIMD_SHUFFLE || sc.op == IR_SIMD_SWIZZLE) return 1;
    if (sc.op == IR_SIMD_BLEND) {
        if ((sc.mask_reg & 15u) != 0 || (sc.mask_reg >> 4) > 0xfffu || sc.blend_shift > 3u) return 0;
        for (unsigned p = 0; p < npinned; ++p) {
            uint64_t base = pin_off[p];
            if (sc.mask_reg < base + 8u && sc.mask_reg + 16u > base) return 0;
        }
        for (unsigned p = 0; p < nvpinned; ++p) {
            uint64_t base = vpin_off[p];
            if (sc.mask_reg < base + 16u && sc.mask_reg + 16u > base && sc.mask_reg != base) return 0;
        }
        return 1;
    }
    return 0;
}

// Returns 1 iff op may execute a BLR or inline path that clobbers x0..x7 without saving them.
// In with_fast mode, IR_LOAD/IR_STORE/IR_STORE_STATE save live x0..x7 inside out-of-line cold stubs.
static int a64_op_may_clobber_x07(const IrBlock *block, const IrOp *op, int with_fast,
                                  const uint16_t *pin_off, unsigned npinned,
                                  const uint16_t *vpin_off, unsigned nvpinned) {
    if (op->flags & IR_OP_COLD) return 0;
    if (a64_op_uses_val_helper(op, with_fast)) return 1;
    if (!with_fast && (op->op == IR_LOAD || op->op == IR_STORE)) return 1;
    if (op->op == IR_CALL_IF) return 1;
    if (op->op == IR_CALL) {
        return !a64_call_is_pure_inline_simd(block, op, pin_off, npinned, vpin_off, nvpinned);
    }
    return 0;
}

static int a64_ra_init(A64RegAlloc *ra, const IrBlock *block, int with_fast,
                       const uint16_t *pin_off, unsigned npinned,
                       const uint16_t *vpin_off, unsigned nvpinned,
                       int has_self_loop, const IrJitMemEnv *env) {
    memset(ra, 0, sizeof(*ra));
    uint32_t n = block->nops;
    size_t alloc_n = n ? n : 1u;
    ra->reg_of = (int8_t *)malloc(alloc_n * sizeof(int8_t));
    ra->vreg_of = (int8_t *)malloc(alloc_n * sizeof(int8_t));
    ra->need_mem = (uint8_t *)calloc(alloc_n, sizeof(uint8_t));
    ra->dead = (uint8_t *)calloc(alloc_n, sizeof(uint8_t));
    ra->last_use = (uint32_t *)calloc(alloc_n, sizeof(uint32_t));
    ra->vreg_live_mask = (uint16_t *)calloc(alloc_n, sizeof(uint16_t));
    ra->x07_live_mask = (uint8_t *)calloc(alloc_n, sizeof(uint8_t));
    uint32_t *call_pfx = (uint32_t *)calloc(alloc_n + 2u, sizeof(uint32_t));
    uint32_t *x07_pfx = (uint32_t *)calloc(alloc_n + 2u, sizeof(uint32_t));
    uint32_t *vcall_pfx = (uint32_t *)calloc(alloc_n + 2u, sizeof(uint32_t));
    if (!ra->reg_of || !ra->vreg_of || !ra->need_mem || !ra->dead || !ra->last_use ||
        !ra->vreg_live_mask || !ra->x07_live_mask || !call_pfx || !x07_pfx || !vcall_pfx) {
        free(vcall_pfx);
        free(x07_pfx);
        free(call_pfx);
        free(ra->reg_of);
        free(ra->vreg_of);
        free(ra->need_mem);
        free(ra->dead);
        free(ra->last_use);
        free(ra->vreg_live_mask);
        free(ra->x07_live_mask);
        memset(ra, 0, sizeof(*ra));
        return -1;
    }
    memset(ra->reg_of, -1, alloc_n);
    memset(ra->vreg_of, -1, alloc_n);
    ir_jit_mark_dead_ops(block, env, ra->dead);

    ra->caller_regs[0] = 14;
    ra->caller_regs[1] = 15;
    for (unsigned r = 0; r < 8u; ++r) ra->caller_regs[2u + r] = (uint8_t)r;
    ra->ncaller = A64_CALLER_POOL_CAP;
    if (with_fast) {
        unsigned base = has_self_loop ? 25u : 24u;
        unsigned cap = has_self_loop ? 4u : 5u;
        unsigned ncallee = cap > npinned ? (cap - npinned) : 0u;
        for (unsigned r = 0; r < ncallee; ++r) ra->callee_regs[r] = (uint8_t)(base + r);
        ra->ncallee = ncallee;
    } else {
        ra->callee_regs[0] = 25;
        ra->callee_regs[1] = 26;
        ra->callee_regs[2] = 27;
        ra->callee_regs[3] = 28;
        ra->ncallee = 4;
    }

    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        IrValue args[3] = {op->a, op->b, op->c};
        if (op->flags & IR_OP_COLD) {
            // Cold ops are skipped on the hot path; if a cold op reads a hot non-const SSA
            // value `u` (scalar or V128), spill `u` to values[] so `ir_jit_recover_cold()` can reconstruct state.
            for (int k = 0; k < 3; ++k) {
                IrValue u = args[k];
                if (u < n && !(block->ops[u].flags & IR_OP_COLD) && block->ops[u].op != IR_CONST) {
                    ra->need_mem[u] = 1;
                }
            }
            call_pfx[i + 1u] = call_pfx[i];
            x07_pfx[i + 1u] = x07_pfx[i];
            vcall_pfx[i + 1u] = vcall_pfx[i];
            continue;
        }
        if (ra->dead[i]) {
            call_pfx[i + 1u] = call_pfx[i];
            x07_pfx[i + 1u] = x07_pfx[i];
            vcall_pfx[i + 1u] = vcall_pfx[i];
            continue;
        }
        int uses_h = a64_op_uses_val_helper(op, with_fast);
        int skip_a = (env && env[i].role == IR_JIT_ENV_FOLLOWER &&
                      (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE));
        for (int k = 0; k < 3; ++k) {
            if (k == 0 && skip_a) continue;
            IrValue u = args[k];
            if (u < n) {
                if (i > ra->last_use[u]) ra->last_use[u] = i;
                if (uses_h) ra->need_mem[u] = 1;
            }
        }
        call_pfx[i + 1u] = call_pfx[i] + (uint32_t)a64_op_may_call_c(op, with_fast);
        x07_pfx[i + 1u] = x07_pfx[i] + (uint32_t)a64_op_may_clobber_x07(block, op, with_fast,
                                                                        pin_off, npinned, vpin_off, nvpinned);
        vcall_pfx[i + 1u] = vcall_pfx[i] + (uint32_t)a64_op_may_clobber_vregs(op, with_fast);
    }
    call_pfx[n + 1u] = call_pfx[n];
    x07_pfx[n + 1u] = x07_pfx[n];
    vcall_pfx[n + 1u] = vcall_pfx[n];
    if (block->term.kind == IR_TERM_BRANCH && block->term.cond < n) {
        ra->last_use[block->term.cond] = n;
    } else if (block->term.kind == IR_TERM_JUMP_IND && block->term.target < n) {
        ra->last_use[block->term.target] = n;
    }

    // Linear-scan forward pass (skipping IR_OP_COLD and dead pure operations).
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        if ((op->flags & IR_OP_COLD) || ra->dead[i]) continue;
        uint16_t vmask = 0;
        for (unsigned r = 0; r < A64_VEC_POOL_CAP; ++r) {
            if (ra->vreg_busy[r]) vmask |= (uint16_t)(1u << r);
        }
        ra->vreg_live_mask[i] = vmask;
        uint8_t xmask = 0;
        for (unsigned r = 0; r < 8u; ++r) {
            if (ra->caller_busy[2u + r]) xmask |= (uint8_t)(1u << r);
        }
        ra->x07_live_mask[i] = xmask;
        IrType ty = (IrType)op->ty;
        if (ty == IR_V128 && !a64_op_uses_val_helper(op, with_fast) && ra->last_use[i] > i) {
            uint32_t lu = ra->last_use[i];
            if (vcall_pfx[lu + 1u] == vcall_pfx[i + 1u]) {
                for (unsigned r = 0; r < A64_VEC_POOL_CAP; ++r) {
                    if (!ra->vreg_busy[r]) {
                        ra->vreg_busy[r] = 1;
                        ra->vreg_of[i] = (int8_t)(16u + r);
                        break;
                    }
                }
            }
        } else if (ty != IR_VOID && ty != IR_V128 && op->op != IR_CONST &&
                   !a64_op_uses_val_helper(op, with_fast) && ra->last_use[i] > i) {
            uint32_t lu = ra->last_use[i];
            int no_calls = (call_pfx[lu + 1u] == call_pfx[i + 1u]);
            int no_x07 = (x07_pfx[lu + 1u] == x07_pfx[i + 1u]);
            int picked = -1;
            if (no_calls) {
                // First try x14..x15 (survive IR_CALL/IR_CALL_IF), then x0..x7 if no x0..x7 clobbers.
                unsigned limit = no_x07 ? ra->ncaller : 2u;
                for (unsigned r = 0; r < limit; ++r) {
                    if (!ra->caller_busy[r]) {
                        ra->caller_busy[r] = 1;
                        picked = (int)ra->caller_regs[r];
                        break;
                    }
                }
            }
            if (picked < 0) {
                for (unsigned r = 0; r < ra->ncallee; ++r) {
                    if (!ra->callee_busy[r]) {
                        ra->callee_busy[r] = 1;
                        picked = (int)ra->callee_regs[r];
                        break;
                    }
                }
            }
            ra->reg_of[i] = (int8_t)picked;
        }
        // Expire operands whose last use is op `i`.
        int skip_a = (env && env[i].role == IR_JIT_ENV_FOLLOWER &&
                      (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE));
        IrValue args[3] = {op->a, op->b, op->c};
        for (int k = 0; k < 3; ++k) {
            if (k == 0 && skip_a) continue;
            IrValue u = args[k];
            if (u < i && ra->last_use[u] == i) {
                if (ra->reg_of[u] >= 0) {
                    int hr = ra->reg_of[u];
                    for (unsigned r = 0; r < ra->ncaller; ++r)
                        if ((int)ra->caller_regs[r] == hr) ra->caller_busy[r] = 0;
                    for (unsigned r = 0; r < ra->ncallee; ++r)
                        if ((int)ra->callee_regs[r] == hr) ra->callee_busy[r] = 0;
                }
                if (ra->vreg_of[u] >= 16) {
                    ra->vreg_busy[(unsigned)ra->vreg_of[u] - 16u] = 0;
                }
            }
        }
    }

    free(vcall_pfx);
    free(x07_pfx);
    free(call_pfx);
    return 0;
}

static void a64_ra_destroy(A64RegAlloc *ra) {
    free(ra->reg_of);
    free(ra->vreg_of);
    free(ra->need_mem);
    free(ra->dead);
    free(ra->last_use);
    free(ra->vreg_live_mask);
    free(ra->x07_live_mask);
}

typedef struct {
    uint32_t op_idx;
    uint8_t is_store;
    uint8_t is_v128;
    uint8_t is_store_state;
    uint8_t state_bytes;
    uint8_t is_aligned;
    uint8_t sz;
    uint8_t has_entry2;
    uint32_t state_off;
    IrJitMemEnv env;
    A64Fixup f_entry;
    A64Fixup f_entry2;
    size_t resume_pos;
} A64MemStub;

typedef struct {
    A64Buf buf;
    A64Fixup *exits;
    size_t exit_len;
    size_t exit_cap;
    A64Fixup *no_spill_exits;
    size_t no_spill_len;
    size_t no_spill_cap;
    A64MemStub *stubs;
    size_t stub_len;
    size_t stub_cap;
    int oom;
    const IrBlock *block;
    A64RegAlloc ra;
    IrJitMemEnv *env;
    uint16_t pin_off[4];
    uint8_t pin_reg[4];
    unsigned npinned;
    uint16_t vpin_off[8];
    uint8_t vpin_reg[8];
    unsigned nvpinned;
    int with_fast;
    int has_self_loop;
    int track_relocs;
    IrJitReloc *relocs;
    size_t nrelocs;
    size_t max_relocs;
} EmitState;

static void emit_a64_ptr(EmitState *e, unsigned rd, uint64_t val, uint32_t reloc_kind) {
    if (!e->track_relocs) {
        a64_mov_imm64(&e->buf, rd, val);
        return;
    }
    if (e->nrelocs >= e->max_relocs) {
        e->oom = 1;
        return;
    }
    uint32_t byte_off = (uint32_t)(a64_pos(&e->buf) * 4u);
    e->relocs[e->nrelocs++] = (IrJitReloc){.code_off = byte_off, .kind = reloc_kind};
    a64_movz(&e->buf, 1, rd, (uint16_t)(val >> 0), 0);
    a64_movk(&e->buf, 1, rd, (uint16_t)(val >> 16), 16);
    a64_movk(&e->buf, 1, rd, (uint16_t)(val >> 32), 32);
    a64_movk(&e->buf, 1, rd, (uint16_t)(val >> 48), 48);
}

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

static void push_exit_no_spill(EmitState *e, A64Fixup fx) {
    if (e->oom) return;
    if (e->no_spill_len == e->no_spill_cap) {
        size_t ncap = e->no_spill_cap ? e->no_spill_cap * 2 : 16;
        A64Fixup *p = (A64Fixup *)realloc(e->no_spill_exits, ncap * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        e->no_spill_exits = p;
        e->no_spill_cap = ncap;
    }
    e->no_spill_exits[e->no_spill_len++] = fx;
}

static void push_mem_stub(EmitState *e, A64MemStub stub) {
    if (e->oom) return;
    if (e->stub_len == e->stub_cap) {
        size_t ncap = e->stub_cap ? e->stub_cap * 2 : 16;
        A64MemStub *p = (A64MemStub *)realloc(e->stubs, ncap * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        e->stubs = p;
        e->stub_cap = ncap;
    }
    e->stubs[e->stub_len++] = stub;
}

static void emit_gpins_load(EmitState *e) {
    for (unsigned p = 0; p < e->npinned; ++p)
        a64_ldr_uimm(&e->buf, 3, e->pin_reg[p], R_STATE, e->pin_off[p]);
}

static void emit_gpins_spill(EmitState *e) {
    for (unsigned p = 0; p < e->npinned; ++p)
        a64_str_uimm(&e->buf, 3, e->pin_reg[p], R_STATE, e->pin_off[p]);
}

static void emit_vpins_load(EmitState *e) {
    for (unsigned p = 0; p < e->nvpinned; ++p)
        a64_ldr_q_uimm(&e->buf, e->vpin_reg[p], R_STATE, e->vpin_off[p]);
}

static void emit_vpins_spill(EmitState *e) {
    for (unsigned p = 0; p < e->nvpinned; ++p)
        a64_str_q_uimm(&e->buf, e->vpin_reg[p], R_STATE, e->vpin_off[p]);
}

static void emit_pins_load(EmitState *e) {
    emit_gpins_load(e);
    emit_vpins_load(e);
}

static void emit_pins_spill(EmitState *e) {
    emit_gpins_spill(e);
    emit_vpins_spill(e);
}

static int find_exact_pin(const EmitState *e, uint64_t off, unsigned bytes) {
    if (bytes == 0 || bytes > 8u) return -1;
    for (unsigned p = 0; p < e->npinned; ++p) {
        uint64_t base = e->pin_off[p];
        if (off >= base && off + bytes <= base + 8u) return (int)p;
    }
    return -1;
}

static int has_partial_pin_overlap(const EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->npinned; ++p) {
        uint64_t base = e->pin_off[p];
        if (off < base + 8u && off + bytes > base) return 1;
    }
    return 0;
}

static int find_exact_vpin(const EmitState *e, uint64_t off) {
    for (unsigned p = 0; p < e->nvpinned; ++p) {
        if (off == e->vpin_off[p]) return (int)p;
    }
    return -1;
}

static int has_any_vpin_overlap(const EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->nvpinned; ++p) {
        uint64_t base = e->vpin_off[p];
        if (off < base + 16u && off + bytes > base) return 1;
    }
    return 0;
}

static int has_partial_vpin_overlap(const EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->nvpinned; ++p) {
        uint64_t base = e->vpin_off[p];
        if (off < base + 16u && off + bytes > base) {
            if (bytes == 16u && off == base) continue;
            return 1;
        }
    }
    return 0;
}

static void emit_raw_store_val(A64Buf *b, unsigned reg, IrValue v) {
    uint64_t off = (uint64_t)v * 16u;
    if (off <= 0xfffu * 8u) {
        a64_str_uimm(b, 3, reg, R_VALS, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_str_reg(b, 3, reg, R_VALS, 16);
    }
}

static void emit_load_val_st(EmitState *st, unsigned reg, IrValue v) {
    A64Buf *b = &st->buf;
    if (v == IR_NONE || v >= st->block->nops) {
        a64_mov_imm64(b, reg, 0);
        return;
    }
    const IrOp *def = &st->block->ops[v];
    if (def->op == IR_CONST) {
        a64_mov_imm64(b, reg, def->imm & ir_mask((IrType)def->ty));
        return;
    }
    if (st->ra.reg_of[v] >= 0) {
        unsigned hr = (unsigned)st->ra.reg_of[v];
        if (hr != reg) a64_mov_reg(b, 1, reg, hr);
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

static void emit_store_val_st(EmitState *st, unsigned reg, IrValue v) {
    A64Buf *b = &st->buf;
    int hr = st->ra.reg_of[v];
    if (hr >= 0) {
        if ((unsigned)hr != reg) a64_mov_reg(b, 1, (unsigned)hr, reg);
        if (st->ra.need_mem[v]) emit_raw_store_val(b, (unsigned)hr, v);
        return;
    }
    if (st->ra.last_use[v] > v || st->ra.need_mem[v]) {
        emit_raw_store_val(b, reg, v);
    }
}

static unsigned a64_src_gpr(EmitState *st, IrValue v, unsigned scratch) {
    if (v < st->block->nops && st->block->ops[v].op != IR_CONST && st->ra.reg_of[v] >= 0) {
        return (unsigned)st->ra.reg_of[v];
    }
    emit_load_val_st(st, scratch, v);
    return scratch;
}

static unsigned a64_dst_gpr(const EmitState *st, uint32_t op_idx, unsigned scratch) {
    return st->ra.reg_of[op_idx] >= 0 ? (unsigned)st->ra.reg_of[op_idx] : scratch;
}

static int a64_const_val(const IrBlock *block, IrValue v, uint64_t *out) {
    if (v < block->nops && block->ops[v].op == IR_CONST) {
        *out = block->ops[v].imm & ir_mask((IrType)block->ops[v].ty);
        return 1;
    }
    return 0;
}

static unsigned a64_low_bitmask_width(uint64_t mask, int is64) {
    if (mask == 0) return 0;
    unsigned max_k = is64 ? 63u : 31u;
    if ((mask & (mask + 1u)) != 0) return 0;
    unsigned k = 0;
    while (mask && k <= max_k) {
        mask >>= 1;
        ++k;
    }
    return (mask == 0 && k >= 1u && k <= max_k) ? k : 0u;
}

static void emit_mask_int_dst(A64Buf *b, IrType ty, unsigned dst, unsigned src) {
    if (ty == IR_I8) a64_uxtb(b, dst, src);
    else if (ty == IR_I16) a64_uxth(b, dst, src);
    else if (ty == IR_I32) a64_uxtw(b, dst, src);
    else if (dst != src) a64_mov_reg(b, 1, dst, src);
}

#define emit_load_val(b_unused, reg, v)  emit_load_val_st(&st, (reg), (v))
#define emit_store_val(b_unused, reg, v) emit_store_val_st(&st, (reg), (v))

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
    const IrOp *op = &block->ops[op_idx];
    emit_pins_spill(e);
    emit_a64_ptr(e, 0, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_A64);
    a64_mov_imm32(b, 1, op_idx);
    a64_mov_reg(b, 1, 2, R_STATE);
    a64_mov_reg(b, 1, 3, R_MEM);
    a64_mov_reg(b, 1, 4, R_EXIT);
    a64_mov_reg(b, 1, 5, R_VALS);
    if (e->with_fast) a64_mov_reg(b, 1, 6, R_FAST);
    else a64_mov_imm64(b, 6, 0);
    emit_a64_ptr(e, 16, (uint64_t)(uintptr_t)&ir_a64_helper_op, IR_JIT_RELOC_EXE_A64);
    a64_blr(b, 16);
    if (can_fault) push_exit_no_spill(e, a64_cbnz_placeholder(b, 0, 0));
    // AAPCS64 only preserves the low 64 bits (d8..d15) of v8..v15 across C calls: always reload vpins.
    if (op->op == IR_LOAD_STATE || op->op == IR_PUT) emit_pins_load(e);
    else emit_vpins_load(e);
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

// Inline jump exit + 16-entry Return Address Stack (RAS) + 1024-entry direct block-chaining dispatch.
// When `const_target` is 1, `target_pc` is a compile-time constant; otherwise `target_reg` holds the dynamic target PC.
static void emit_a64_jump_or_chain(EmitState *st, const IrBlock *block, int with_fast,
                                   int const_target, uint64_t target_pc, unsigned target_reg,
                                   uint8_t hint, uint64_t ret_pc, uint32_t insn) {
    A64Buf *b = &st->buf;
    unsigned pc_reg = target_reg;
    if (const_target) {
        pc_reg = 9;
        a64_mov_imm64(b, pc_reg, target_pc);
    }
    emit_state_store(b, IR_I64, pc_reg, block->guest->pc_offset);

    if (with_fast) {
        if (hint == IR_HINT_CALL && ret_pc != 0) {
            uint32_t ret_idx = ir_jit_chain_index(ret_pc);
            uint32_t ret_off = (uint32_t)offsetof(IrJitFastCtx, chain) + ret_idx * 16u;
            a64_mov_imm32(b, 11, ret_off);
            a64_add_reg(b, 1, 11, R_FAST, 11);
            a64_ldp(b, 12, 16, 11, 0); // x12 = chain.pc, x16 = chain.body
            a64_mov_imm64(b, 13, ret_pc);
            a64_cmp_reg(b, 1, 12, 13);
            a64_csel(b, 1, 16, 16, A64_ZR, A64_EQ);
            a64_ldr_uimm(b, 2, 11, R_FAST, (uint32_t)offsetof(IrJitFastCtx, ras_top));
            a64_add_imm(b, 0, 11, 11, 1, 0);
            a64_ubfm(b, 0, 11, 11, 0, IR_JIT_RAS_BITS - 1);
            a64_str_uimm(b, 2, 11, R_FAST, (uint32_t)offsetof(IrJitFastCtx, ras_top));
            a64_lsl_imm(b, 1, 11, 11, 4);
            a64_mov_imm32(b, 12, (uint32_t)offsetof(IrJitFastCtx, ras));
            a64_add_reg(b, 1, 11, 11, 12);
            a64_add_reg(b, 1, 11, R_FAST, 11);
            a64_stp(b, 13, 16, 11, 0);
        }

        // Check budget > 0 before probing RAS / chain table.
        a64_ldr_uimm(b, 3, 10, R_FAST, (uint32_t)offsetof(IrJitFastCtx, budget));
        A64Fixup f_no_budget = a64_cbz_placeholder(b, 1, 10);
        if (!const_target && hint == IR_HINT_RETURN) {
            a64_ldr_uimm(b, 2, 13, R_FAST, (uint32_t)offsetof(IrJitFastCtx, ras_top));
            a64_ubfm(b, 0, 13, 13, 0, IR_JIT_RAS_BITS - 1);
            a64_lsl_imm(b, 1, 11, 13, 4);
            a64_mov_imm32(b, 12, (uint32_t)offsetof(IrJitFastCtx, ras));
            a64_add_reg(b, 1, 11, 11, 12);
            a64_add_reg(b, 1, 11, R_FAST, 11);
            a64_ldp(b, 12, 16, 11, 0); // x12 = ras.pc, x16 = ras.body
            a64_cmp_reg(b, 1, 12, pc_reg);
            A64Fixup f_ras_pc_miss = a64_b_cond_placeholder(b, A64_NE);
            a64_sub_imm(b, 0, 13, 13, 1, 0);
            a64_ubfm(b, 0, 13, 13, 0, IR_JIT_RAS_BITS - 1);
            a64_str_uimm(b, 2, 13, R_FAST, (uint32_t)offsetof(IrJitFastCtx, ras_top));
            A64Fixup f_ras_no_body = a64_cbz_placeholder(b, 1, 16);
            a64_sub_imm(b, 1, 10, 10, 1, 0);
            a64_str_uimm(b, 3, 10, R_FAST, (uint32_t)offsetof(IrJitFastCtx, budget));
            a64_br(b, 16);
            size_t ras_fallback = a64_pos(b);
            a64_patch_fixup(b, f_ras_pc_miss, ras_fallback);
            a64_patch_fixup(b, f_ras_no_body, ras_fallback);
        }
        if (const_target) {
            uint32_t idx = ir_jit_chain_index(target_pc);
            uint32_t off = (uint32_t)offsetof(IrJitFastCtx, chain) + idx * 16u;
            a64_mov_imm32(b, 11, off);
            a64_add_reg(b, 1, 11, R_FAST, 11);
        } else {
            // idx = ((pc ^ (pc >> IR_JIT_CHAIN_BITS)) & (IR_JIT_CHAIN_SIZE - 1))
            a64_lsr_imm(b, 1, 11, pc_reg, IR_JIT_CHAIN_BITS);
            a64_eor_reg(b, 1, 11, pc_reg, 11);
            a64_ubfm(b, 0, 11, 11, 0, IR_JIT_CHAIN_BITS - 1);
            a64_lsl_imm(b, 1, 11, 11, 4);
            a64_mov_imm32(b, 16, (uint32_t)offsetof(IrJitFastCtx, chain));
            a64_add_reg(b, 1, 11, 11, 16);
            a64_add_reg(b, 1, 11, R_FAST, 11);
        }
        a64_ldp(b, 12, 16, 11, 0); // x12 = entry.pc, x16 = entry.body
        a64_cmp_reg(b, 1, 12, pc_reg);
        A64Fixup f_miss = a64_b_cond_placeholder(b, A64_NE);
        // Chain hit! Decrement budget and branch directly into target block's inner body.
        a64_sub_imm(b, 1, 10, 10, 1, 0);
        a64_str_uimm(b, 3, 10, R_FAST, (uint32_t)offsetof(IrJitFastCtx, budget));
        a64_br(b, 16);

        size_t miss_pos = a64_pos(b);
        a64_patch_fixup(b, f_no_budget, miss_pos);
        a64_patch_fixup(b, f_miss, miss_pos);
    }

    // Inline IrExit fill (no C helper call!).
    uint64_t hdr = (uint64_t)IR_EXIT_JUMP | ((uint64_t)hint << 16);
    if (hdr == 0) {
        a64_str_uimm(b, 3, A64_ZR, R_EXIT, 0);
    } else {
        a64_mov_imm64(b, 10, hdr);
        a64_str_uimm(b, 3, 10, R_EXIT, 0);
    }
    if (insn == 0) {
        a64_str_uimm(b, 2, A64_ZR, R_EXIT, (uint32_t)offsetof(IrExit, insn));
    } else {
        a64_mov_imm32(b, 10, insn);
        a64_str_uimm(b, 2, 10, R_EXIT, (uint32_t)offsetof(IrExit, insn));
    }
    a64_str_uimm(b, 3, pc_reg, R_EXIT, (uint32_t)offsetof(IrExit, pc));
    a64_str_uimm(b, 3, A64_ZR, R_EXIT, (uint32_t)offsetof(IrExit, info));
}

// Flushes R_LOOP_B (when >= 0) back into fast->budget and disarms it to -2 before leaving a self-looping block.
static void emit_a64_sync_loop_budget(EmitState *st) {
    if (!st->has_self_loop) return;
    A64Buf *b = &st->buf;
    A64Fixup f_neg = a64_tbnz_placeholder(b, R_LOOP_B, 63);
    a64_str_uimm(b, 3, R_LOOP_B, R_FAST, (uint32_t)offsetof(IrJitFastCtx, budget));
    a64_movn(b, 1, R_LOOP_B, 1, 0); // R_LOOP_B = -2
    a64_patch_fixup(b, f_neg, a64_pos(b));
}

// Zero-memory-traffic native self-loop back-edge: decrements register-resident R_LOOP_B and branches
// directly to `loop_top` while R_LOOP_B >= 0, falling through only on budget exhaustion or unchained SMC blocks.
static void emit_a64_self_loop_latch(EmitState *st, const IrBlock *block, size_t loop_top,
                                     uint8_t hint, uint32_t insn) {
    A64Buf *b = &st->buf;
    a64_subs_imm(b, 1, R_LOOP_B, R_LOOP_B, 1, 0);
    a64_b_cond_to(b, A64_GE, loop_top);

    // Only when R_LOOP_B == -1 did we exhaust fast->budget down to 0 (R_LOOP_B == -3 means !chain_ok).
    a64_adds_imm(b, 1, A64_ZR, R_LOOP_B, 1, 0);
    A64Fixup f_skip_zero = a64_b_cond_placeholder(b, A64_NE);
    a64_str_uimm(b, 3, A64_ZR, R_FAST, (uint32_t)offsetof(IrJitFastCtx, budget));
    a64_patch_fixup(b, f_skip_zero, a64_pos(b));

    a64_mov_imm64(b, 9, block->pc);
    emit_state_store(b, IR_I64, 9, block->guest->pc_offset);
    uint64_t hdr = (uint64_t)IR_EXIT_JUMP | ((uint64_t)hint << 16);
    if (hdr == 0) {
        a64_str_uimm(b, 3, A64_ZR, R_EXIT, 0);
    } else {
        a64_mov_imm64(b, 10, hdr);
        a64_str_uimm(b, 3, 10, R_EXIT, 0);
    }
    if (insn == 0) {
        a64_str_uimm(b, 2, A64_ZR, R_EXIT, (uint32_t)offsetof(IrExit, insn));
    } else {
        a64_mov_imm32(b, 10, insn);
        a64_str_uimm(b, 2, 10, R_EXIT, (uint32_t)offsetof(IrExit, insn));
    }
    a64_str_uimm(b, 3, 9, R_EXIT, (uint32_t)offsetof(IrExit, pc));
    a64_str_uimm(b, 3, A64_ZR, R_EXIT, (uint32_t)offsetof(IrExit, info));
}

static void emit_a64_raw_load_v128_q(A64Buf *b, unsigned vt, IrValue v) {
    uint64_t off = (uint64_t)v * 16u;
    if ((off >> 4) <= 0xfffu) {
        a64_ldr_q_uimm(b, vt, R_VALS, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_ldr_q_reg(b, vt, R_VALS, 16);
    }
}

static void emit_a64_raw_store_v128_q(A64Buf *b, unsigned vt, IrValue v) {
    uint64_t off = (uint64_t)v * 16u;
    if ((off >> 4) <= 0xfffu) {
        a64_str_q_uimm(b, vt, R_VALS, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_str_q_reg(b, vt, R_VALS, 16);
    }
}

static unsigned emit_a64_get_v128(EmitState *st, unsigned scratch_vt, IrValue v) {
    if (v < st->block->nops && st->ra.vreg_of[v] >= 0) return (unsigned)st->ra.vreg_of[v];
    emit_a64_raw_load_v128_q(&st->buf, scratch_vt, v);
    return scratch_vt;
}

static unsigned emit_a64_dst_v128(const EmitState *st, unsigned fallback_vt, IrValue v) {
    return (v < st->block->nops && st->ra.vreg_of[v] >= 0) ? (unsigned)st->ra.vreg_of[v] : fallback_vt;
}

static void emit_a64_put_v128(EmitState *st, unsigned src_vt, IrValue v) {
    A64Buf *b = &st->buf;
    int vr = (v < st->block->nops) ? st->ra.vreg_of[v] : -1;
    if (vr >= 0) {
        if ((unsigned)vr != src_vt) a64_vorr(b, (unsigned)vr, src_vt, src_vt);
        if (st->ra.need_mem[v]) emit_a64_raw_store_v128_q(b, (unsigned)vr, v);
        return;
    }
    if (st->ra.last_use[v] > v || st->ra.need_mem[v]) {
        emit_a64_raw_store_v128_q(b, src_vt, v);
    }
}

static void emit_a64_state_load_q(A64Buf *b, unsigned vt, uint64_t off) {
    if ((off & 15u) == 0 && (off >> 4) <= 0xfffu) {
        a64_ldr_q_uimm(b, vt, R_STATE, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_ldr_q_reg(b, vt, R_STATE, 16);
    }
}

static void emit_a64_state_store_q(A64Buf *b, unsigned vt, uint64_t off) {
    if ((off & 15u) == 0 && (off >> 4) <= 0xfffu) {
        a64_str_q_uimm(b, vt, R_STATE, (uint32_t)off);
    } else {
        a64_mov_imm64(b, 16, off);
        a64_str_q_reg(b, vt, R_STATE, 16);
    }
}

static void emit_a64_fp_nan_canon(A64Buf *b, int is64, unsigned dst_gpr, unsigned fp_reg) {
    a64_fcmp(b, is64, fp_reg, fp_reg);
    a64_fmov_to_gpr(b, is64, dst_gpr, fp_reg);
    if (is64) a64_mov_imm64(b, 10, IR_F64_NAN);
    else a64_mov_imm32(b, 10, (uint32_t)IR_F32_NAN);
    a64_csel(b, is64, dst_gpr, 10, dst_gpr, A64_VS);
}

static void emit_a64_simd_load_q(const EmitState *st, A64Buf *b, unsigned vt, uint32_t off) {
    int vp = find_exact_vpin(st, off);
    if (vp >= 0) {
        unsigned pr = st->vpin_reg[vp];
        if (vt != pr) a64_vorr(b, vt, pr, pr);
    } else {
        a64_ldr_q_uimm(b, vt, R_STATE, off);
    }
}

static void emit_a64_simd_store_q(const EmitState *st, A64Buf *b, unsigned vt, uint32_t off) {
    int vp = find_exact_vpin(st, off);
    if (vp >= 0) {
        unsigned pr = st->vpin_reg[vp];
        if (pr != vt) a64_vorr(b, pr, vt, vt);
    } else {
        a64_str_q_uimm(b, vt, R_STATE, off);
    }
}

// Fast guarded AdvSIMD / Crypto / CRC32 lowering of constant-argument guest SIMD helpers (`IrGuest.simd_call`).
// Uses only caller-saved `v0..v7` (reading/writing `v8..v15` pins directly) and falls back to the exact C helper when any guard fails.
static int emit_a64_try_simd_call(EmitState *st, const IrBlock *block, uint32_t op_idx, const IrOp *op) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    IrSimdCall sc;
    if (!block->guest || !block->guest->simd_call ||
        op->a >= block->nops || op->b >= block->nops || op->c >= block->nops ||
        block->ops[op->a].op != IR_CONST || block->ops[op->b].op != IR_CONST || block->ops[op->c].op != IR_CONST ||
        !block->guest->simd_call(h->id, block->ops[op->a].imm, block->ops[op->b].imm, block->ops[op->c].imm, &sc))
        return 0;
    A64Buf *b = &st->buf;
    IrType ty = (IrType)op->ty;

    // SHA-256 (IR_SIMD_SHA256): the host's own instruction, which is the guest's; v0..v2 only.
    if (sc.op == IR_SIMD_SHA256) {
        const uint32_t slots[3] = {sc.dst, sc.lhs, sc.src};
        if (!a64_host_has_sha2() || sc.sha_kind > IR_SHA256_SU1) return 0;
        for (unsigned k = 0; k < 3u; ++k)
            if ((slots[k] & 15u) != 0 || (slots[k] >> 4) > 0xfffu || has_partial_pin_overlap(st, slots[k], 16u) ||
                has_partial_vpin_overlap(st, slots[k], 16u))
                return 0;
        emit_a64_simd_load_q(st, b, 0, sc.dst);
        emit_a64_simd_load_q(st, b, 1, sc.lhs);
        if (sc.sha_kind == IR_SHA256_SU0) {
            a64_vsha256su0(b, 0, 1);
        } else {
            emit_a64_simd_load_q(st, b, 2, sc.src);
            if (sc.sha_kind == IR_SHA256_HASH) a64_vsha256h(b, 0, 1, 2);
            else if (sc.sha_kind == IR_SHA256_HASH2) a64_vsha256h2(b, 0, 1, 2);
            else a64_vsha256su1(b, 0, 1, 2);
        }
        emit_a64_simd_store_q(st, b, 0, sc.dst);
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (ir_simd_call_extended(&sc)) return 0; // the AArch64 front end's forms: not here yet
    if ((sc.dst & 15u) != 0 || (sc.dst >> 4) > 0xfffu || (sc.src & 15u) != 0 || (sc.src >> 4) > 0xfffu)
        return 0;
    if (has_partial_pin_overlap(st, sc.dst, 16u) || has_partial_pin_overlap(st, sc.src, 16u) ||
        has_partial_vpin_overlap(st, sc.dst, 16u) || has_partial_vpin_overlap(st, sc.src, 16u))
        return 0;

    if (sc.op == IR_SIMD_CRC32) {
        if (!a64_host_has_crc32() || sc.blend_shift > 3u || ((sc.src + 8u) >> 2) > 0xfffu ||
            has_any_vpin_overlap(st, sc.src, 16u))
            return 0;
        unsigned dst_gpr = st->ra.reg_of[op_idx] >= 0 ? (unsigned)st->ra.reg_of[op_idx] : 9u;
        a64_ldr_uimm(b, 2, 9, R_STATE, sc.src + 8u);
        a64_ldr_uimm(b, sc.blend_shift, 10, R_STATE, sc.src);
        a64_crc32c(b, sc.blend_shift, dst_gpr, 9, 10);
        if (ty != IR_VOID) {
            emit_mask_int(b, ty, dst_gpr);
            emit_store_val_st(st, dst_gpr, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_AES) {
        if (!a64_host_has_crypto() || sc.aes_kind > 4u) return 0;
        if (sc.aes_kind == 4u) { // AESIMC
            emit_a64_simd_load_q(st, b, 1, sc.src);
            a64_vaesimc(b, 0, 1);
            emit_a64_simd_store_q(st, b, 0, sc.dst);
        } else {
            emit_a64_simd_load_q(st, b, 0, sc.dst);
            emit_a64_simd_load_q(st, b, 1, sc.src);
            a64_veor(b, 2, 2, 2);
            if (sc.aes_kind == 0u || sc.aes_kind == 1u) {
                a64_vaese(b, 0, 2);
                if (sc.aes_kind == 0u) a64_vaesmc(b, 0, 0);
            } else {
                a64_vaesd(b, 0, 2);
                if (sc.aes_kind == 2u) a64_vaesimc(b, 0, 0);
            }
            a64_veor(b, 0, 0, 1);
            emit_a64_simd_store_q(st, b, 0, sc.dst);
        }
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_CLMUL) {
        if (!a64_host_has_crypto()) return 0;
        unsigned a_hi = sc.clmul_imm & 1u;
        unsigned b_hi = (sc.clmul_imm >> 4) & 1u;
        emit_a64_simd_load_q(st, b, 0, sc.dst);
        emit_a64_simd_load_q(st, b, 1, sc.src);
        if (a_hi && b_hi) {
            a64_vpmull(b, 1, 0, 0, 1);
        } else {
            if (a_hi) a64_vext(b, 0, 0, 0, 8);
            if (b_hi) a64_vext(b, 1, 1, 1, 8);
            a64_vpmull(b, 0, 0, 0, 1);
        }
        emit_a64_simd_store_q(st, b, 0, sc.dst);
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_SHUFFLE) {
        uint64_t idx_lo = 0, idx_hi = 0;
        for (unsigned k = 0; k < 8u; ++k) {
            uint64_t b0 = (sc.clear & (1u << k)) ? 32u : (uint64_t)sc.lanes[k];
            uint64_t b1 = (sc.clear & (1u << (k + 8u))) ? 32u : (uint64_t)sc.lanes[k + 8u];
            idx_lo |= b0 << (k * 8u);
            idx_hi |= b1 << (k * 8u);
        }
        emit_a64_simd_load_q(st, b, 0, sc.dst);
        emit_a64_simd_load_q(st, b, 1, sc.src);
        a64_mov_imm64(b, 9, idx_lo);
        a64_mov_imm64(b, 10, idx_hi);
        a64_fmov_to_fp(b, 1, 2, 9);
        a64_vins_d1_gpr(b, 2, 10);
        a64_vtbl2(b, 0, 0, 2);
        emit_a64_simd_store_q(st, b, 0, sc.dst);
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_BLEND) {
        if ((sc.mask_reg & 15u) != 0 || (sc.mask_reg >> 4) > 0xfffu || sc.blend_shift > 3u ||
            has_partial_pin_overlap(st, sc.mask_reg, 16u) || has_partial_vpin_overlap(st, sc.mask_reg, 16u))
            return 0;
        emit_a64_simd_load_q(st, b, 0, sc.dst);
        emit_a64_simd_load_q(st, b, 1, sc.src);
        emit_a64_simd_load_q(st, b, 2, sc.mask_reg);
        a64_vcmlt_zero(b, sc.blend_shift, 2, 2);
        a64_vbsl(b, 2, 1, 0);
        emit_a64_simd_store_q(st, b, 2, sc.dst);
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_SWIZZLE) {
        emit_a64_simd_load_q(st, b, 0, sc.dst);
        emit_a64_simd_load_q(st, b, 1, sc.src);
        a64_mov_imm32(b, 9, sc.index_mask);
        a64_vdup_16b(b, 2, 9);
        a64_vand(b, 1, 1, 2);
        a64_vtbl1(b, 0, 0, 1);
        emit_a64_simd_store_q(st, b, 0, sc.dst);
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (!sc.scalar && sc.op == IR_SIMD_FROM_INT && sc.lane64) {
        // CVTDQ2PD / VCVTDQ2PD: every int32 is exact in IEEE-754 binary64 (no rounding or MXCSR flags).
        emit_a64_simd_load_q(st, b, 1, sc.src);
        a64_vsxtl_2s(b, 1, 1);
        a64_vscvtf(b, 1, 0, 1);
        emit_a64_simd_store_q(st, b, 0, sc.dst);
        if (ty != IR_VOID) {
            a64_mov_imm64(b, 9, 0);
            emit_store_val_st(st, 9, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_FMA) {
        if ((sc.mask_reg & 15u) != 0 || (sc.mask_reg >> 4) > 0xfffu ||
            has_partial_pin_overlap(st, sc.mask_reg, 16u) || has_partial_vpin_overlap(st, sc.mask_reg, 16u))
            return 0;
        if ((sc.control & 3u) != 0 || (sc.control >> 2) > 0xfffu ||
            has_partial_pin_overlap(st, sc.control, 4u) || has_any_vpin_overlap(st, sc.control, 4u))
            return 0;
        a64_ldr_uimm(b, 2, 9, R_STATE, sc.control);
        a64_mov_imm32(b, 10, sc.mask);
        a64_and_reg(b, 0, 9, 9, 10);
        a64_mov_imm32(b, 10, sc.expected);
        a64_cmp_reg(b, 0, 9, 10);
        A64Fixup f_fma_mx = a64_b_cond_placeholder(b, A64_NE);

        int fd = sc.lane64 != 0;
        unsigned fll = fd ? 3u : 2u;
        uint32_t m1_off = sc.fma_order == 0 ? sc.dst : sc.mask_reg;
        uint32_t m2_off = sc.fma_order == 1 ? sc.dst : sc.src;
        uint32_t add_off = sc.fma_order == 0 ? sc.mask_reg : sc.fma_order == 1 ? sc.src : sc.dst;

        a64_mov_imm64(b, 9, fd ? UINT64_C(0x0010000000000000) : UINT64_C(0x00800000));
        a64_vdup_gpr(b, fll, 6, 9); // v6 = least_normal
        a64_mov_imm64(b, 9, fd ? UINT64_C(0x7ff0000000000000) : UINT64_C(0x7f800000));
        a64_vdup_gpr(b, fll, 7, 9); // v7 = +inf

        emit_a64_simd_load_q(st, b, 0, m1_off);
        emit_a64_simd_load_q(st, b, 1, m2_off);
        emit_a64_simd_load_q(st, b, 2, add_off);

        // v4 = normal_or_zero(v0) & normal_or_zero(v1) & normal_or_zero(v2)
        a64_vfabs(b, fd, 5, 0);
        a64_vcmge(b, fll, 4, 5, 6);
        a64_vcmeq_zero(b, fll, 3, 5);
        a64_vorr(b, 4, 4, 3);
        a64_vcmge(b, fll, 3, 5, 7);
        a64_vbic(b, 4, 4, 3);

        for (unsigned k = 1; k <= 2u; ++k) {
            a64_vfabs(b, fd, 5, k);
            a64_vcmge(b, fll, 3, 5, 6);
            a64_vcmge(b, fll, 5, 5, 7);
            a64_vbic(b, 3, 3, 5);
            a64_vfabs(b, fd, 5, k);
            a64_vcmeq_zero(b, fll, 5, 5);
            a64_vorr(b, 3, 3, 5);
            a64_vand(b, 4, 4, 3);
        }

        // v3 = is_zero(m1) | is_zero(m2) (guarantees zero product without residual underflow!)
        a64_vfabs(b, fd, 3, 0);
        a64_vcmeq_zero(b, fll, 3, 3);
        a64_vfabs(b, fd, 5, 1);
        a64_vcmeq_zero(b, fll, 5, 5);
        a64_vorr(b, 3, 3, 5);

        if (sc.fma_kind == 2u || sc.fma_kind == 3u) a64_vfneg(b, fd, 0, 0);
        if (sc.fma_kind == 1u || sc.fma_kind == 3u) {
            a64_vfneg(b, fd, 2, 2);
        } else if (sc.fma_kind == 4u || sc.fma_kind == 5u) {
            if (!fd) {
                a64_mov_imm64(b, 9, sc.fma_kind == 4u ? UINT64_C(0x0000000080000000) : UINT64_C(0x8000000000000000));
                a64_vdup_gpr(b, 3, 5, 9);
            } else {
                a64_mov_imm64(b, 9, UINT64_C(1) << 63);
                if (sc.fma_kind == 4u) {
                    a64_fmov_to_fp(b, 1, 5, 9);
                } else {
                    a64_fmov_to_fp(b, 1, 5, A64_ZR);
                    a64_vins_d1_gpr(b, 5, 9);
                }
            }
            a64_veor(b, 2, 2, 5);
        }

        if (sc.scalar) a64_fmadd(b, fd, 2, 0, 1, 2);
        else a64_vfmla(b, fd, 2, 0, 1);

        a64_vfabs(b, fd, 5, 2);
        a64_vcmgt(b, fll, 6, 5, 6);
        a64_vcmge(b, fll, 7, 5, 7);
        a64_vbic(b, 6, 6, 7);
        a64_vcmeq_zero(b, fll, 5, 5);
        a64_vand(b, 5, 5, 3);
        a64_vorr(b, 6, 6, 5);
        a64_vand(b, 4, 4, 6);

        A64Fixup f_fma_lanes;
        if (sc.scalar) {
            a64_fmov_to_gpr(b, fd, 9, 4);
            a64_adds_imm(b, fd, A64_ZR, 9, 1, 0);
            f_fma_lanes = a64_b_cond_placeholder(b, A64_NE);
            emit_a64_simd_load_q(st, b, 0, sc.dst);
            a64_vins_lane0(b, fd, 0, 2);
            emit_a64_simd_store_q(st, b, 0, sc.dst);
        } else {
            a64_fmov_to_gpr(b, 1, 9, 4);
            a64_vumov_d1(b, 10, 4);
            a64_and_reg(b, 1, 9, 9, 10);
            a64_adds_imm(b, 1, A64_ZR, 9, 1, 0);
            f_fma_lanes = a64_b_cond_placeholder(b, A64_NE);
            emit_a64_simd_store_q(st, b, 2, sc.dst);
        }
        if (ty != IR_VOID) a64_mov_imm64(b, 0, 0);
        A64Fixup f_fma_done = a64_b_placeholder(b);

        size_t fma_slow = a64_pos(b);
        a64_patch_fixup(b, f_fma_mx, fma_slow);
        a64_patch_fixup(b, f_fma_lanes, fma_slow);
        a64_stp_pre(b, 14, 15, A64_SP, -16);
        emit_pins_spill(st);
        a64_mov_reg(b, 1, 0, R_STATE);
        a64_mov_imm64(b, 1, block->ops[op->a].imm);
        a64_mov_imm64(b, 2, block->ops[op->b].imm);
        a64_mov_imm64(b, 3, block->ops[op->c].imm);
        emit_a64_ptr(st, 16, (uint64_t)(uintptr_t)h->fn, IR_JIT_RELOC_EXE_A64);
        a64_blr(b, 16);
        emit_pins_load(st);
        a64_ldp_post(b, 14, 15, A64_SP, 16);
        if (ty != IR_VOID) emit_mask_int(b, ty, 0);

        a64_patch_fixup(b, f_fma_done, a64_pos(b));
        if (ty != IR_VOID) emit_store_val_st(st, 0, op_idx);
        return 1;
    }

    if (sc.scalar || (sc.op != IR_SIMD_ADD && sc.op != IR_SIMD_SUB &&
                      sc.op != IR_SIMD_MUL && sc.op != IR_SIMD_DIV && sc.op != IR_SIMD_SQRT &&
                      sc.op != IR_SIMD_MIN && sc.op != IR_SIMD_MAX && sc.op != IR_SIMD_CMP &&
                      sc.op != IR_SIMD_FROM_INT))
        return 0;
    if ((sc.control & 3u) != 0 || (sc.control >> 2) > 0xfffu ||
        has_partial_pin_overlap(st, sc.control, 4u) || has_any_vpin_overlap(st, sc.control, 4u))
        return 0;

    int need_mxcsr = (sc.op != IR_SIMD_MIN && sc.op != IR_SIMD_MAX && sc.op != IR_SIMD_CMP);
    A64Fixup f_slow_mx = {0};
    if (need_mxcsr) {
        // 1. Control + sticky PE check: (state->mxcsr & sc.mask) == sc.expected.
        a64_ldr_uimm(b, 2, 9, R_STATE, sc.control);
        a64_mov_imm32(b, 10, sc.mask);
        a64_and_reg(b, 0, 9, 9, 10);
        a64_mov_imm32(b, 10, sc.expected);
        a64_cmp_reg(b, 0, 9, 10);
        f_slow_mx = a64_b_cond_placeholder(b, A64_NE);
    }

    int d = sc.lane64 != 0;
    unsigned ll = d ? 3u : 2u;
    if (sc.op == IR_SIMD_FROM_INT) {
        // CVTDQ2PS / VCVTDQ2PS: with nearest rounding + sticky PE=1, SCVTF v.4s is exact on all int32s.
        emit_a64_simd_load_q(st, b, 1, sc.src);
        a64_vscvtf(b, 0, 2, 1);
        emit_a64_simd_store_q(st, b, 2, sc.dst);
        if (ty != IR_VOID) a64_mov_imm64(b, 0, 0);
        A64Fixup f_cvtdone = a64_b_placeholder(b);
        a64_patch_fixup(b, f_slow_mx, a64_pos(b));
        a64_stp_pre(b, 14, 15, A64_SP, -16);
        emit_pins_spill(st);
        a64_mov_reg(b, 1, 0, R_STATE);
        a64_mov_imm64(b, 1, block->ops[op->a].imm);
        a64_mov_imm64(b, 2, block->ops[op->b].imm);
        a64_mov_imm64(b, 3, block->ops[op->c].imm);
        emit_a64_ptr(st, 16, (uint64_t)(uintptr_t)h->fn, IR_JIT_RELOC_EXE_A64);
        a64_blr(b, 16);
        emit_pins_load(st);
        a64_ldp_post(b, 14, 15, A64_SP, 16);
        if (ty != IR_VOID) emit_mask_int(b, ty, 0);
        a64_patch_fixup(b, f_cvtdone, a64_pos(b));
        if (ty != IR_VOID) emit_store_val_st(st, 0, op_idx);
        return 1;
    }

    a64_mov_imm64(b, 9, d ? (UINT64_C(1) << 63) : UINT64_C(0x80000000));
    a64_vdup_gpr(b, ll, 3, 9); // v3 = sign_mask
    a64_mov_imm64(b, 9, d ? UINT64_C(0x0010000000000000) : UINT64_C(0x00800000));
    a64_vdup_gpr(b, ll, 6, 9); // v6 = least_normal
    a64_mov_imm64(b, 9, d ? UINT64_C(0x7ff0000000000000) : UINT64_C(0x7f800000));
    a64_vdup_gpr(b, ll, 7, 9); // v7 = +inf

    emit_a64_simd_load_q(st, b, 1, sc.src);
    if (sc.op == IR_SIMD_SQRT) {
        a64_vbic(b, 5, 1, 3);         // v5 = |src|
        a64_vcmge(b, ll, 4, 1, 6);    // signed(src) >= least
        a64_vcmeq_zero(b, ll, 0, 5);  // |src| == 0 (±0.0)
        a64_vorr(b, 4, 4, 0);
        a64_vcmge(b, ll, 0, 5, 7);    // |src| >= inf
        a64_vbic(b, 4, 4, 0);         // v4 = lane_ok
        a64_vfsqrt(b, d, 2, 1);       // v2 = fsqrt(src)
    } else {
        emit_a64_simd_load_q(st, b, 0, sc.dst);
        // v4 = normal_or_zero(v0)
        a64_vbic(b, 5, 0, 3);
        a64_vcmge(b, ll, 4, 5, 6);
        a64_vcmeq_zero(b, ll, 2, 5);
        a64_vorr(b, 4, 4, 2);
        a64_vcmge(b, ll, 2, 5, 7);
        a64_vbic(b, 4, 4, 2);
        // v4 &= normal_or_zero(v1) (or normal_nonzero(v1) for DIV)
        a64_vbic(b, 5, 1, 3);
        a64_vcmge(b, ll, 2, 5, 6);
        if (sc.op != IR_SIMD_DIV) {
            a64_vcmeq_zero(b, ll, 5, 5);
            a64_vorr(b, 2, 2, 5);
            a64_vbic(b, 5, 1, 3);
        }
        a64_vand(b, 4, 4, 2);
        a64_vcmge(b, ll, 2, 5, 7);
        a64_vbic(b, 4, 4, 2);

        if (sc.op == IR_SIMD_MIN || sc.op == IR_SIMD_MAX || sc.op == IR_SIMD_CMP) {
            if (sc.op == IR_SIMD_MIN) {
                a64_vfcmgt(b, d, 2, 1, 0); // src > dst <=> dst < src (equal/+0/-0 picks second operand v1)
                a64_vbsl(b, 2, 0, 1);
            } else if (sc.op == IR_SIMD_MAX) {
                a64_vfcmgt(b, d, 2, 0, 1); // dst > src (equal/+0/-0 picks second operand v1)
                a64_vbsl(b, 2, 0, 1);
            } else {
                switch (sc.predicate & 7u) {
                case 0: a64_vfcmeq(b, d, 2, 0, 1); break;
                case 1: a64_vfcmgt(b, d, 2, 1, 0); break;
                case 2: a64_vfcmge(b, d, 2, 1, 0); break;
                case 3: a64_veor(b, 2, 0, 0); break;
                case 4: a64_vfcmeq(b, d, 2, 0, 1); a64_vnot(b, 2, 2); break;
                case 5: a64_vfcmge(b, d, 2, 0, 1); break;
                case 6: a64_vfcmgt(b, d, 2, 0, 1); break;
                default: a64_veor(b, 2, 0, 0); a64_vnot(b, 2, 2); break;
                }
            }
        } else {
            if (sc.op == IR_SIMD_ADD) a64_vfadd(b, d, 2, 0, 1);
            else if (sc.op == IR_SIMD_SUB) a64_vfsub(b, d, 2, 0, 1);
            else if (sc.op == IR_SIMD_MUL) a64_vfmul(b, d, 2, 0, 1);
            else a64_vfdiv(b, d, 2, 0, 1);

            // Result check: big_normal(v2) || exact_zero(v2)
            a64_vbic(b, 5, 2, 3);         // v5 = |res|
            a64_vcmgt(b, ll, 6, 5, 6);    // |res| > least
            a64_vcmge(b, ll, 7, 5, 7);    // |res| >= inf
            a64_vbic(b, 6, 6, 7);         // v6 = big_normal(res)
            a64_vcmeq_zero(b, ll, 5, 5);  // v5 = (|res| == 0)
            if (sc.op == IR_SIMD_MUL) {
                a64_vbic(b, 0, 0, 3);
                a64_vcmeq_zero(b, ll, 0, 0);
                a64_vbic(b, 1, 1, 3);
                a64_vcmeq_zero(b, ll, 1, 1);
                a64_vorr(b, 0, 0, 1);
                a64_vand(b, 5, 5, 0);
            } else if (sc.op == IR_SIMD_DIV) {
                a64_vbic(b, 0, 0, 3);
                a64_vcmeq_zero(b, ll, 0, 0);
                a64_vand(b, 5, 5, 0);
            }
            a64_vorr(b, 6, 6, 5);
            a64_vand(b, 4, 4, 6);
        }
    }

    a64_fmov_to_gpr(b, 1, 9, 4);
    a64_vumov_d1(b, 10, 4);
    a64_and_reg(b, 1, 9, 9, 10);
    a64_adds_imm(b, 1, A64_ZR, 9, 1, 0); // Z=1 iff (lo & hi) == ~0ULL
    A64Fixup f_slow_lanes = a64_b_cond_placeholder(b, A64_NE);

    emit_a64_simd_store_q(st, b, 2, sc.dst);
    if (ty != IR_VOID) a64_mov_imm64(b, 0, 0);
    A64Fixup f_done = a64_b_placeholder(b);

    size_t slow_pos = a64_pos(b);
    if (need_mxcsr) a64_patch_fixup(b, f_slow_mx, slow_pos);
    a64_patch_fixup(b, f_slow_lanes, slow_pos);
    a64_stp_pre(b, 14, 15, A64_SP, -16);
    emit_pins_spill(st);
    a64_mov_reg(b, 1, 0, R_STATE);
    a64_mov_imm64(b, 1, block->ops[op->a].imm);
    a64_mov_imm64(b, 2, block->ops[op->b].imm);
    a64_mov_imm64(b, 3, block->ops[op->c].imm);
    emit_a64_ptr(st, 16, (uint64_t)(uintptr_t)h->fn, IR_JIT_RELOC_EXE_A64);
    a64_blr(b, 16);
    emit_pins_load(st);
    a64_ldp_post(b, 14, 15, A64_SP, 16);
    if (ty != IR_VOID) emit_mask_int(b, ty, 0);

    a64_patch_fixup(b, f_done, a64_pos(b));
    if (ty != IR_VOID) emit_store_val_st(st, 0, op_idx);
    return 1;
}

static void emit_a64_env_mem_scalar(A64Buf *b, int is_store, unsigned sz, unsigned reg,
                                    unsigned base, uint16_t off) {
    uint32_t align = 1u << sz;
    if ((off & (align - 1u)) == 0) {
        if (is_store) a64_str_uimm(b, sz, reg, base, off);
        else a64_ldr_uimm(b, sz, reg, base, off);
    } else {
        if (is_store) a64_stur(b, sz, reg, base, (int32_t)off);
        else a64_ldur(b, sz, reg, base, (int32_t)off);
    }
}

static void emit_a64_env_mem_q(A64Buf *b, int is_store, unsigned qreg, unsigned base, uint16_t off) {
    if ((off & 15u) == 0) {
        if (is_store) a64_str_q_uimm(b, qreg, base, off);
        else a64_ldr_q_uimm(b, qreg, base, off);
    } else {
        if (is_store) a64_stur_q(b, qreg, base, (int32_t)off);
        else a64_ldur_q(b, qreg, base, (int32_t)off);
    }
}

static void emit_a64_store_state_body(A64Buf *b, unsigned base, uint16_t env_off,
                                      uint32_t state_off, uint8_t state_bytes) {
    emit_a64_state_load_q(b, 0, state_off);
    emit_a64_env_mem_q(b, 1, 0, base, env_off);
    if (state_bytes == 32u) {
        emit_a64_state_load_q(b, 1, state_off + 16u);
        emit_a64_env_mem_q(b, 1, 1, base, (uint16_t)(env_off + 16u));
    }
}

static void emit_a64_mem_stubs(EmitState *st, const IrBlock *block, size_t epilogue_restore) {
    A64Buf *b = &st->buf;
    for (size_t si = 0; si < st->stub_len; ++si) {
        const A64MemStub *s = &st->stubs[si];
        uint32_t i = s->op_idx;
        const IrOp *op = &block->ops[i];
        IrJitMemEnv env = s->env;

        size_t stub_start = a64_pos(b);
        a64_patch_fixup(b, s->f_entry, stub_start);
        if (s->has_entry2) a64_patch_fixup(b, s->f_entry2, stub_start);

        // 1. Pre-C fallback: FOLLOWER reconstructs guest addr from LEADER's saved `env_guest_base + env.off`;
        //    LEADER / STANDALONE try the inline 4 KiB TLB before calling C.
        if (!s->is_aligned) {
            if (env.role == IR_JIT_ENV_FOLLOWER) {
                a64_ldr_uimm(b, 3, 9, R_FAST, (uint32_t)offsetof(IrJitFastCtx, env_guest_base));
                if (env.off) a64_add_imm(b, 1, 9, 9, env.off, 0);
                if (s->is_store && !s->is_v128 && !s->is_store_state) emit_load_val_st(st, 13, op->b);
            } else if (env.role == IR_JIT_ENV_LEADER) {
                A64Fixup f_cross = {0};
                if (env.span > 1u) {
                    a64_ubfm(b, 0, 10, R_ENV, 0, 11);
                    a64_cmp_imm(b, 0, 10, 4096u - (uint32_t)env.span);
                    f_cross = a64_b_cond_placeholder(b, A64_HI);
                }
                a64_lsr_imm(b, 1, 10, R_ENV, 12);
                a64_uxtb(b, 11, 10);
                a64_lsl_imm(b, 1, 11, 11, 5);
                a64_add_reg(b, 1, 11, R_FAST, 11);
                int32_t tlb_off = (int32_t)offsetof(IrJitFastCtx, tlb) + ((s->is_store || env.env_write) ? 16 : 0);
                a64_ldp(b, 12, 16, 11, tlb_off);
                a64_cmp_reg(b, 1, 12, 10);
                A64Fixup f_miss = a64_b_cond_placeholder(b, A64_NE);
                a64_add_reg(b, 1, R_ENV, 16, R_ENV);
                if (s->is_store_state) {
                    emit_a64_store_state_body(b, R_ENV, env.off, s->state_off, s->state_bytes);
                } else if (s->is_v128) {
                    if (s->is_store) {
                        unsigned vb = emit_a64_get_v128(st, 0, op->b);
                        emit_a64_env_mem_q(b, 1, vb, R_ENV, env.off);
                    } else {
                        unsigned vd = emit_a64_dst_v128(st, 0, i);
                        emit_a64_env_mem_q(b, 0, vd, R_ENV, env.off);
                        emit_a64_put_v128(st, vd, i);
                    }
                } else {
                    if (s->is_store) {
                        emit_a64_env_mem_scalar(b, 1, s->sz, 13, R_ENV, env.off);
                    } else {
                        unsigned dst = st->ra.reg_of[i] >= 0 ? (unsigned)st->ra.reg_of[i] : 9u;
                        emit_a64_env_mem_scalar(b, 0, s->sz, dst, R_ENV, env.off);
                        emit_store_val_st(st, dst, i);
                    }
                }
                a64_b_to(b, s->resume_pos);

                size_t slow = a64_pos(b);
                if (env.span > 1u) a64_patch_fixup(b, f_cross, slow);
                a64_patch_fixup(b, f_miss, slow);
                // Save guest env_start before BLR clobbers R_ENV (x17) so FOLLOWER stubs need not read op->a.
                a64_str_uimm(b, 3, R_ENV, R_FAST, (uint32_t)offsetof(IrJitFastCtx, env_guest_base));
            } else {
                uint32_t bytes = s->is_store_state ? s->state_bytes : (s->is_v128 ? 16u : (1u << s->sz));
                A64Fixup f_cross = {0};
                if (bytes > 1u) {
                    a64_ubfm(b, 0, 10, 9, 0, 11);
                    a64_cmp_imm(b, 0, 10, 4096u - bytes);
                    f_cross = a64_b_cond_placeholder(b, A64_HI);
                }
                a64_lsr_imm(b, 1, 10, 9, 12);
                a64_uxtb(b, 11, 10);
                a64_lsl_imm(b, 1, 11, 11, 5);
                a64_add_reg(b, 1, 11, R_FAST, 11);
                int32_t tlb_off = (int32_t)offsetof(IrJitFastCtx, tlb) + (s->is_store ? 16 : 0);
                a64_ldp(b, 12, 16, 11, tlb_off);
                a64_cmp_reg(b, 1, 12, 10);
                A64Fixup f_miss = a64_b_cond_placeholder(b, A64_NE);
                if (s->is_store_state) {
                    a64_add_reg(b, 1, 10, 16, 9);
                    emit_a64_store_state_body(b, 10, 0, s->state_off, s->state_bytes);
                } else if (s->is_v128) {
                    if (s->is_store) {
                        unsigned vb = emit_a64_get_v128(st, 0, op->b);
                        a64_str_q_reg(b, vb, 16, 9);
                    } else {
                        unsigned vd = emit_a64_dst_v128(st, 0, i);
                        a64_ldr_q_reg(b, vd, 16, 9);
                        emit_a64_put_v128(st, vd, i);
                    }
                } else {
                    if (s->is_store) {
                        a64_str_reg(b, s->sz, 13, 16, 9);
                    } else {
                        unsigned dst = st->ra.reg_of[i] >= 0 ? (unsigned)st->ra.reg_of[i] : 9u;
                        a64_ldr_reg(b, s->sz, dst, 16, 9);
                        emit_store_val_st(st, dst, i);
                    }
                }
                a64_b_to(b, s->resume_pos);

                size_t slow = a64_pos(b);
                if (bytes > 1u) a64_patch_fixup(b, f_cross, slow);
                a64_patch_fixup(b, f_miss, slow);
            }
        }

        // 2. C slow-path helper call: save caller-saved x14..x15 + live x0..x7 + live v16..v31 across BLR.
        if (s->is_store && s->is_v128 &&
            op->b < block->nops && st->ra.vreg_of[op->b] >= 0 && !st->ra.need_mem[op->b]) {
            emit_a64_raw_store_v128_q(b, (unsigned)st->ra.vreg_of[op->b], op->b);
        }
        uint16_t live_vmask = st->ra.vreg_live_mask[i];
        uint8_t live_xmask = st->ra.x07_live_mask[i];
        unsigned nvsave = 0, nxsave = 0;
        for (unsigned r = 0; r < A64_VEC_POOL_CAP; ++r) {
            if (live_vmask & (1u << r)) ++nvsave;
        }
        for (unsigned r = 0; r < 8u; ++r) {
            if (live_xmask & (1u << r)) ++nxsave;
        }
        uint32_t xsave_bytes = ((nxsave + 1u) & ~1u) * 8u;
        uint32_t frame_bytes = 16u + xsave_bytes + nvsave * 16u;
        a64_sub_imm(b, 1, A64_SP, A64_SP, frame_bytes, 0);
        a64_stp(b, 14, 15, A64_SP, 0);
        if (nxsave) {
            uint32_t off = 16u;
            for (unsigned r = 0; r < 8u; ++r) {
                if (live_xmask & (1u << r)) {
                    a64_str_uimm(b, 3, r, A64_SP, off);
                    off += 8u;
                }
            }
        }
        if (nvsave) {
            uint32_t off = 16u + xsave_bytes;
            for (unsigned r = 0; r < A64_VEC_POOL_CAP; ++r) {
                if (live_vmask & (1u << r)) {
                    a64_str_q_uimm(b, 16u + r, A64_SP, off);
                    off += 16u;
                }
            }
        }
        emit_pins_spill(st);
        uint32_t bytes = s->is_store_state ? s->state_bytes : (s->is_v128 ? 16u : (1u << s->sz));
        if (s->is_store_state) {
            a64_mov_reg(b, 1, 4, 9);
            a64_mov_imm32(b, 5, i);
        } else if (s->is_store && !s->is_v128) {
            a64_mov_imm32(b, 10, (i & 0xffffffu) | (bytes << 24));
            a64_str_uimm(b, 2, 10, R_FAST, (uint32_t)offsetof(IrJitFastCtx, cur_op_info));
            a64_mov_reg(b, 1, 4, 9);
            a64_mov_reg(b, 1, 5, 13);
        } else if (!s->is_store && !s->is_v128) {
            a64_mov_reg(b, 1, 4, 9);
            a64_mov_imm32(b, 5, (i & 0xffffffu) | (bytes << 24));
        } else {
            a64_mov_reg(b, 1, 4, 9);
            a64_mov_imm32(b, 5, i);
        }
        emit_a64_ptr(st, 0, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_A64);
        a64_mov_reg(b, 1, 1, R_STATE);
        a64_mov_reg(b, 1, 2, R_MEM);
        a64_mov_reg(b, 1, 3, R_FAST);
        uintptr_t fn_ptr = s->is_store_state
            ? (uintptr_t)&ir_a64_tlb_store_state_miss
            : (s->is_v128
                   ? (s->is_store ? (uintptr_t)&ir_a64_tlb_v128_store_miss : (uintptr_t)&ir_a64_tlb_v128_load_miss)
                   : (s->is_store ? (uintptr_t)&ir_a64_tlb_store_miss : (uintptr_t)&ir_a64_tlb_load_miss));
        emit_a64_ptr(st, 16, (uint64_t)fn_ptr, IR_JIT_RELOC_EXE_A64);
        a64_blr(b, 16);
        // Move return value out of x0 into scratch x9 BEFORE restoring live x0..x7!
        a64_mov_reg(b, 1, 9, 0);

        // Restore live v16..v31, live x0..x7, x14..x15, and SP BEFORE branching to epilogue_restore on fault!
        if (nvsave) {
            uint32_t off = 16u + xsave_bytes;
            for (unsigned r = 0; r < A64_VEC_POOL_CAP; ++r) {
                if (live_vmask & (1u << r)) {
                    a64_ldr_q_uimm(b, 16u + r, A64_SP, off);
                    off += 16u;
                }
            }
        }
        if (nxsave) {
            uint32_t off = 16u;
            for (unsigned r = 0; r < 8u; ++r) {
                if (live_xmask & (1u << r)) {
                    a64_ldr_uimm(b, 3, r, A64_SP, off);
                    off += 8u;
                }
            }
        }
        a64_ldp(b, 14, 15, A64_SP, 0);
        a64_add_imm(b, 1, A64_SP, A64_SP, frame_bytes, 0);

        if (!s->is_store && !s->is_v128) {
            a64_ldr_uimm(b, 0, 10, R_EXIT, (uint32_t)offsetof(IrExit, kind));
            A64Fixup f_flt = a64_cbnz_placeholder(b, 0, 10);
            a64_patch_fixup(b, f_flt, epilogue_restore);
        } else {
            A64Fixup f_flt = a64_cbnz_placeholder(b, 0, 9);
            a64_patch_fixup(b, f_flt, epilogue_restore);
        }
        emit_vpins_load(st);
        if (!s->is_store) {
            if (s->is_v128) {
                if (st->ra.vreg_of[i] >= 0) emit_a64_raw_load_v128_q(b, (unsigned)st->ra.vreg_of[i], i);
            } else {
                emit_store_val_st(st, 9, i);
            }
        }
        if (!s->is_aligned && env.role != IR_JIT_ENV_STANDALONE) a64_mov_imm64(b, R_ENV, 0);
        a64_b_to(b, s->resume_pos);
    }
}

static int ir_a64_emit_impl(const IrBlock *block, uint32_t *out, size_t cap_words, size_t *out_words,
                            int with_fast, int track_relocs, IrJitReloc *relocs, size_t max_relocs,
                            size_t *out_nrelocs) {
    if (!block || !out || !out_words) return -1;
    if (track_relocs && ((!relocs && max_relocs != 0) || !out_nrelocs)) return -1;

    EmitState st;
    memset(&st, 0, sizeof(st));
    st.block = block;
    st.with_fast = with_fast;
    st.track_relocs = track_relocs;
    st.relocs = relocs;
    st.max_relocs = max_relocs;
    if (with_fast && block->guest && block->guest->pinned_count > 0 && block->guest->pinned_count <= 4) {
        unsigned n = block->guest->pinned_count;
        int valid = 1;
        for (unsigned p = 0; p < n; ++p) {
            uint16_t off = block->guest->pinned_offsets[p];
            if ((off & 7u) != 0 || (off >> 3) > 0xfffu || off == block->guest->pc_offset) valid = 0;
        }
        if (valid) {
            unsigned base_reg = 29u - n;
            st.npinned = n;
            for (unsigned p = 0; p < n; ++p) {
                st.pin_off[p] = block->guest->pinned_offsets[p];
                st.pin_reg[p] = (uint8_t)(base_reg + p);
            }
        }
    }
    if (with_fast && block->guest && block->guest->vpinned_count > 0 && block->guest->vpinned_count <= 8) {
        unsigned nv = block->guest->vpinned_count;
        int valid = 1;
        uint64_t pc_off = block->guest->pc_offset;
        uint64_t scr_off = block->guest->scratch_offset;
        uint64_t scr_end = scr_off + block->guest->scratch_size;
        for (unsigned p = 0; p < nv; ++p) {
            uint64_t off = block->guest->vpinned_offsets[p];
            if ((off & 15u) != 0 || (off >> 4) > 0xfffu) valid = 0;
            if (off < pc_off + 8u && off + 16u > pc_off) valid = 0;
            if (block->guest->scratch_size > 0 && off < scr_end && off + 16u > scr_off) valid = 0;
            if (has_partial_pin_overlap(&st, off, 16u)) valid = 0;
            for (unsigned q = 0; q < p; ++q) {
                uint64_t prev = block->guest->vpinned_offsets[q];
                if (off < prev + 16u && off + 16u > prev) valid = 0;
            }
        }
        if (valid) {
            st.nvpinned = nv;
            for (unsigned p = 0; p < nv; ++p) {
                st.vpin_off[p] = block->guest->vpinned_offsets[p];
                st.vpin_reg[p] = (uint8_t)(8u + p);
            }
        }
    }
    const IrTerm *t = &block->term;
    int can_chain = with_fast && !t->no_chain;
    st.has_self_loop = can_chain &&
                       ((t->kind == IR_TERM_JUMP && t->pc == block->pc && t->hint != IR_HINT_CALL) ||
                        (t->kind == IR_TERM_BRANCH && (t->pc == block->pc || t->pc_false == block->pc)));

    IrJitMemEnv *env_buf = (IrJitMemEnv *)calloc(block->nops ? block->nops : 1u, sizeof(*env_buf));
    if (!env_buf) return -1;
    ir_jit_analyze_mem_envelopes(block, with_fast, a64_op_uses_val_helper, env_buf);
    if (a64_ra_init(&st.ra, block, with_fast, st.pin_off, st.npinned, st.vpin_off, st.nvpinned,
                    st.has_self_loop, env_buf) != 0) {
        free(env_buf);
        return -1;
    }
    st.env = env_buf;
    a64_buf_init(&st.buf, out, cap_words);
    A64Buf *b = &st.buf;

    // Outer prologue: save FP, LR, x19-x28, and AAPCS64 callee-saved d8-d15 (160 bytes, 16-byte aligned).
    a64_stp_pre(b, A64_FP, A64_LR, A64_SP, -160);
    a64_mov_sp(b, A64_FP, A64_SP);
    a64_stp(b, 19, 20, A64_SP, 16);
    a64_stp(b, 21, 22, A64_SP, 32);
    a64_stp(b, 23, 24, A64_SP, 48);
    a64_stp(b, 25, 26, A64_SP, 64);
    a64_stp(b, 27, 28, A64_SP, 80);
    a64_stp_d(b, 8, 9, A64_SP, 96);
    a64_stp_d(b, 10, 11, A64_SP, 112);
    a64_stp_d(b, 12, 13, A64_SP, 128);
    a64_stp_d(b, 14, 15, A64_SP, 144);

    a64_mov_reg(b, 1, R_STATE, 0);
    a64_mov_reg(b, 1, R_MEM, 1);
    a64_mov_reg(b, 1, R_EXIT, 2);
    a64_mov_reg(b, 1, R_VALS, 3);

    if (with_fast) {
        a64_mov_reg(b, 1, R_FAST, 4);
        emit_pins_load(&st);
        while (a64_pos(b) * 4u < IR_JIT_BODY_OFFSET) a64_emit(b, 0xd503201fu); // NOP
        if (a64_pos(b) * 4u != IR_JIT_BODY_OFFSET) {
            free(st.env);
            a64_ra_destroy(&st.ra);
            return -1;
        }
    } else {
        // Cache linear direct path: delta = mem->delta; limit = mem->paged ? 0 : mem->limit.
        a64_ldr_uimm(b, 3, R_DELTA, R_MEM, (uint32_t)offsetof(IrMemory, delta));
        a64_ldr_uimm(b, 3, R_LIMIT, R_MEM, (uint32_t)offsetof(IrMemory, limit));
        a64_ldr_uimm(b, 3, 9, R_MEM, (uint32_t)offsetof(IrMemory, paged));
        a64_cmp_imm(b, 1, 9, 0);
        a64_csel(b, 1, R_LIMIT, R_LIMIT, A64_ZR, A64_EQ);
    }

    // ---- Inner body entry (offset IR_JIT_BODY_OFFSET in with_fast mode) ----
    size_t loop_top = a64_pos(b);
    if (st.has_self_loop) {
        uint32_t self_idx = ir_jit_chain_index(block->pc);
        uint32_t self_off = (uint32_t)offsetof(IrJitFastCtx, chain) + self_idx * 16u;
        a64_ldr_uimm(b, 3, R_LOOP_B, R_FAST, (uint32_t)offsetof(IrJitFastCtx, budget));
        a64_mov_imm32(b, 11, self_off);
        a64_add_reg(b, 1, 11, R_FAST, 11);
        a64_ldr_uimm(b, 3, 12, 11, 0); // x12 = chain[self_idx].pc
        a64_mov_imm64(b, 13, block->pc);
        a64_cmp_reg(b, 1, 12, 13);
        a64_movn(b, 1, 10, 1, 0); // x10 = -2 (~1ULL)
        a64_csel(b, 1, R_LOOP_B, R_LOOP_B, 10, A64_EQ);
        loop_top = a64_pos(b);
    }

    for (uint32_t i = 0; i < block->nops; ++i) {
        const IrOp *op = &block->ops[i];
        if ((op->flags & IR_OP_COLD) || st.ra.dead[i]) continue;
        IrType ty = (IrType)op->ty;
        IrType sty = (IrType)op->sty;
        int is64 = (ty == IR_I64);

        switch (op->op) {
        case IR_NOP:
            break;

        case IR_CONST:
            if (st.ra.need_mem[i]) {
                a64_mov_imm64(b, 9, op->imm & ir_mask(ty));
                emit_raw_store_val(b, 9, i);
            }
            break;

        case IR_GET: {
            unsigned bytes = ir_type_bytes(ty);
            int pin = (ty != IR_V128) ? find_exact_pin(&st, op->imm, bytes) : -1;
            int vpin = find_exact_vpin(&st, op->imm);
            int vpin_hi = (ty == IR_I64 && op->imm >= 8u) ? find_exact_vpin(&st, op->imm - 8u) : -1;
            if (ty == IR_V128 && vpin >= 0) {
                emit_a64_put_v128(&st, st.vpin_reg[vpin], i);
            } else if ((ty == IR_I32 || ty == IR_I64) && vpin >= 0) {
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
                a64_fmov_to_gpr(b, is64, dst, st.vpin_reg[vpin]);
                emit_store_val(b, dst, i);
            } else if (vpin_hi >= 0) {
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
                a64_vumov_d1(b, dst, st.vpin_reg[vpin_hi]);
                emit_store_val(b, dst, i);
            } else if (pin >= 0) {
                unsigned pr = st.pin_reg[pin];
                unsigned lsb = (unsigned)(op->imm - st.pin_off[pin]) * 8u;
                unsigned width = bytes * 8u;
                if (lsb == 0 && width == 64u) {
                    emit_store_val(b, pr, i);
                } else {
                    unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
                    a64_ubfm(b, 1, dst, pr, lsb, lsb + width - 1u);
                    emit_store_val(b, dst, i);
                }
            } else {
                if (has_partial_pin_overlap(&st, op->imm, bytes)) emit_gpins_spill(&st);
                if (has_any_vpin_overlap(&st, op->imm, bytes)) emit_vpins_spill(&st);
                if (ty == IR_V128) {
                    unsigned vd = emit_a64_dst_v128(&st, 0, i);
                    emit_a64_state_load_q(b, vd, op->imm);
                    emit_a64_put_v128(&st, vd, i);
                } else {
                    unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
                    emit_state_load(b, ty, dst, op->imm);
                    emit_store_val(b, dst, i);
                }
            }
            break;
        }

        case IR_PUT: {
            unsigned bytes = ir_type_bytes(sty);
            int pin = (sty != IR_V128) ? find_exact_pin(&st, op->imm, bytes) : -1;
            int vpin = find_exact_vpin(&st, op->imm);
            int vpin_hi = (sty == IR_I64 && op->imm >= 8u) ? find_exact_vpin(&st, op->imm - 8u) : -1;
            if (sty == IR_V128 && vpin >= 0) {
                unsigned vp = st.vpin_reg[vpin];
                unsigned va = emit_a64_get_v128(&st, vp, op->a);
                if (va != vp) a64_vorr(b, vp, va, va);
            } else if ((sty == IR_I32 || sty == IR_I64) && vpin >= 0) {
                unsigned vp = st.vpin_reg[vpin];
                unsigned src = (op->a < block->nops && st.ra.reg_of[op->a] >= 0) ? (unsigned)st.ra.reg_of[op->a] : 9u;
                if (src == 9u) emit_load_val(b, 9, op->a);
                a64_fmov_to_fp(b, sty == IR_I64, 0, src);
                a64_vins_lane0(b, sty == IR_I64, vp, 0);
            } else if (vpin_hi >= 0) {
                unsigned src = (op->a < block->nops && st.ra.reg_of[op->a] >= 0) ? (unsigned)st.ra.reg_of[op->a] : 9u;
                if (src == 9u) emit_load_val(b, 9, op->a);
                a64_vins_d1_gpr(b, st.vpin_reg[vpin_hi], src);
            } else if (pin >= 0) {
                unsigned pr = st.pin_reg[pin];
                unsigned src = (op->a < block->nops && st.ra.reg_of[op->a] >= 0) ? (unsigned)st.ra.reg_of[op->a] : 9u;
                if (src == 9u) emit_load_val(b, 9, op->a);
                unsigned lsb = (unsigned)(op->imm - st.pin_off[pin]) * 8u;
                unsigned width = bytes * 8u;
                if (lsb == 0 && width == 64u) {
                    if (pr != src) a64_mov_reg(b, 1, pr, src);
                } else {
                    a64_bfi(b, 1, pr, src, lsb, width);
                }
            } else {
                int gov = has_partial_pin_overlap(&st, op->imm, bytes);
                int vov = has_any_vpin_overlap(&st, op->imm, bytes);
                if (gov) emit_gpins_spill(&st);
                if (vov) emit_vpins_spill(&st);
                if (sty == IR_V128) {
                    unsigned va = emit_a64_get_v128(&st, 0, op->a);
                    emit_a64_state_store_q(b, va, op->imm);
                } else {
                    unsigned src = (op->a < block->nops && st.ra.reg_of[op->a] >= 0) ? (unsigned)st.ra.reg_of[op->a] : 9u;
                    if (src == 9u) emit_load_val(b, 9, op->a);
                    emit_state_store(b, sty, src, op->imm);
                }
                if (gov) emit_gpins_load(&st);
                if (vov) emit_vpins_load(&st);
            }
            break;
        }

        case IR_ADD:
        case IR_SUB:
        case IR_MUL:
        case IR_AND:
        case IR_OR:
        case IR_XOR:
        case IR_ANDN:
            if (ty == IR_V128) {
                if (op->op == IR_AND || op->op == IR_OR || op->op == IR_XOR || op->op == IR_ANDN) {
                    unsigned va = emit_a64_get_v128(&st, 0, op->a);
                    unsigned vb = emit_a64_get_v128(&st, 1, op->b);
                    unsigned vd = emit_a64_dst_v128(&st, 0, i);
                    if (op->op == IR_AND) a64_vand(b, vd, va, vb);
                    else if (op->op == IR_OR) a64_vorr(b, vd, va, vb);
                    else if (op->op == IR_XOR) a64_veor(b, vd, va, vb);
                    else a64_vbic(b, vd, vb, va); // ~a & b == bic(b, a)
                    emit_a64_put_v128(&st, vd, i);
                } else {
                    emit_call_op_helper(&st, block, i, 0);
                }
                break;
            }
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            uint64_t imm = 0;
            int folded = 0;
            if (op->op == IR_ADD) {
                IrValue va = op->a, vb = op->b;
                if (!a64_const_val(block, vb, &imm) && a64_const_val(block, va, &imm)) {
                    IrValue tmp = va; va = vb; vb = tmp;
                }
                if (a64_const_val(block, vb, &imm)) {
                    uint64_t mimm = is64 ? imm : (imm & 0xffffffffULL);
                    uint64_t neg = is64 ? (0ULL - mimm) : ((0u - (uint32_t)mimm) & 0xffffffffULL);
                    if (mimm <= 0xfffu) {
                        unsigned ra = a64_src_gpr(&st, va, 9u);
                        a64_add_imm(b, is64, dst, ra, (uint32_t)mimm, 0);
                        folded = 1;
                    } else if ((mimm & 0xfffu) == 0 && (mimm >> 12) <= 0xfffu) {
                        unsigned ra = a64_src_gpr(&st, va, 9u);
                        a64_add_imm(b, is64, dst, ra, (uint32_t)(mimm >> 12), 1);
                        folded = 1;
                    } else if (neg <= 0xfffu) {
                        unsigned ra = a64_src_gpr(&st, va, 9u);
                        a64_sub_imm(b, is64, dst, ra, (uint32_t)neg, 0);
                        folded = 1;
                    } else if ((neg & 0xfffu) == 0 && (neg >> 12) <= 0xfffu) {
                        unsigned ra = a64_src_gpr(&st, va, 9u);
                        a64_sub_imm(b, is64, dst, ra, (uint32_t)(neg >> 12), 1);
                        folded = 1;
                    }
                }
            } else if (op->op == IR_SUB && a64_const_val(block, op->b, &imm)) {
                uint64_t mimm = is64 ? imm : (imm & 0xffffffffULL);
                uint64_t neg = is64 ? (0ULL - mimm) : ((0u - (uint32_t)mimm) & 0xffffffffULL);
                if (mimm <= 0xfffu) {
                    unsigned ra = a64_src_gpr(&st, op->a, 9u);
                    a64_sub_imm(b, is64, dst, ra, (uint32_t)mimm, 0);
                    folded = 1;
                } else if ((mimm & 0xfffu) == 0 && (mimm >> 12) <= 0xfffu) {
                    unsigned ra = a64_src_gpr(&st, op->a, 9u);
                    a64_sub_imm(b, is64, dst, ra, (uint32_t)(mimm >> 12), 1);
                    folded = 1;
                } else if (neg <= 0xfffu) {
                    unsigned ra = a64_src_gpr(&st, op->a, 9u);
                    a64_add_imm(b, is64, dst, ra, (uint32_t)neg, 0);
                    folded = 1;
                } else if ((neg & 0xfffu) == 0 && (neg >> 12) <= 0xfffu) {
                    unsigned ra = a64_src_gpr(&st, op->a, 9u);
                    a64_add_imm(b, is64, dst, ra, (uint32_t)(neg >> 12), 1);
                    folded = 1;
                }
            } else if (op->op == IR_AND) {
                IrValue va = op->a, vb = op->b;
                if (!a64_const_val(block, vb, &imm) && a64_const_val(block, va, &imm)) {
                    IrValue tmp = va; va = vb; vb = tmp;
                }
                if (a64_const_val(block, vb, &imm)) {
                    unsigned kw = a64_low_bitmask_width(is64 ? imm : (imm & 0xffffffffULL), is64);
                    if (kw > 0u) {
                        unsigned ra = a64_src_gpr(&st, va, 9u);
                        a64_ubfm(b, is64, dst, ra, 0, kw - 1u);
                        folded = 1;
                    }
                }
            }
            if (!folded) {
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                unsigned rb = a64_src_gpr(&st, op->b, 10u);
                switch (op->op) {
                case IR_ADD: a64_add_reg(b, is64, dst, ra, rb); break;
                case IR_SUB: a64_sub_reg(b, is64, dst, ra, rb); break;
                case IR_MUL: a64_mul(b, is64, dst, ra, rb); break;
                case IR_AND: a64_and_reg(b, is64, dst, ra, rb); break;
                case IR_OR: a64_orr_reg(b, is64, dst, ra, rb); break;
                case IR_XOR: a64_eor_reg(b, is64, dst, ra, rb); break;
                case IR_ANDN: a64_bic_reg(b, is64, dst, rb, ra); break; // ~a & b = bic(b, a)
                default: break;
                }
            }
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
            emit_store_val(b, dst, i);
            break;

        case IR_NOT: {
            if (ty == IR_V128) {
                unsigned va = emit_a64_get_v128(&st, 0, op->a);
                unsigned vd = emit_a64_dst_v128(&st, 0, i);
                a64_vnot(b, vd, va);
                emit_a64_put_v128(&st, vd, i);
                break;
            }
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            unsigned ra = a64_src_gpr(&st, op->a, 9u);
            a64_mvn_reg(b, is64, dst, ra);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_NEG: {
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            unsigned ra = a64_src_gpr(&st, op->a, 9u);
            a64_neg(b, is64, dst, ra);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_SHL:
        case IR_SHR:
        case IR_SAR:
        case IR_ROL:
        case IR_ROR:
            if (ty == IR_I32 || ty == IR_I64) {
                unsigned dst = a64_dst_gpr(&st, i, 9u);
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                uint64_t sh_imm = 0;
                if ((op->op == IR_SHL || op->op == IR_SHR || op->op == IR_SAR) &&
                    a64_const_val(block, op->b, &sh_imm)) {
                    unsigned sh = (unsigned)(sh_imm & (is64 ? 63u : 31u));
                    if (sh == 0u) {
                        if (dst != ra) a64_mov_reg(b, is64, dst, ra);
                    } else if (op->op == IR_SHL) {
                        a64_lsl_imm(b, is64, dst, ra, sh);
                    } else if (op->op == IR_SHR) {
                        a64_lsr_imm(b, is64, dst, ra, sh);
                    } else {
                        a64_asr_imm(b, is64, dst, ra, sh);
                    }
                } else {
                    unsigned rb = a64_src_gpr(&st, op->b, 10u);
                    switch (op->op) {
                    case IR_SHL: a64_lslv(b, is64, dst, ra, rb); break;
                    case IR_SHR: a64_lsrv(b, is64, dst, ra, rb); break;
                    case IR_SAR: a64_asrv(b, is64, dst, ra, rb); break;
                    case IR_ROR: a64_rorv(b, is64, dst, ra, rb); break;
                    case IR_ROL:
                        a64_neg(b, is64, 10, rb); // ror by (-n) mod width == rol by n
                        a64_rorv(b, is64, dst, ra, 10);
                        break;
                    default: break;
                    }
                }
                emit_store_val(b, dst, i);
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
                // Set bit `width` (8 or 16) so ctz(0) == width.
                a64_mov_imm32(b, 10, ty == IR_I8 ? (1u << 8) : (1u << 16));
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

        case IR_PARITY8:
            emit_load_val(b, 9, op->a);
            a64_lsr_imm(b, 0, 10, 9, 4);
            a64_eor_reg(b, 0, 9, 9, 10);
            a64_ubfm(b, 0, 9, 9, 0, 3); // (a ^ (a >> 4)) & 0xf
            a64_mov_imm32(b, 10, 0x9669u);
            a64_lsrv(b, 0, 9, 10, 9);
            a64_ubfm(b, 0, 9, 9, 0, 0);
            emit_store_val(b, 9, i);
            break;

        case IR_POPCNT:
            emit_load_val(b, 9, op->a);
            emit_mask_int(b, ty, 9);
            a64_fmov_to_fp(b, 1, 0, 9);
            a64_cnt_8b(b, 0, 0);
            a64_addv_8b(b, 0, 0);
            a64_fmov_to_gpr(b, 0, 9, 0);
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
                if (op->op == IR_EQ || op->op == IR_NE) {
                    unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
                    unsigned va = emit_a64_get_v128(&st, 0, op->a);
                    unsigned vb = emit_a64_get_v128(&st, 1, op->b);
                    a64_veor(b, 0, va, vb);
                    a64_fmov_to_gpr(b, 1, 9, 0);
                    a64_vumov_d1(b, 10, 0);
                    a64_orr_reg(b, 1, 9, 9, 10);
                    a64_cmp_imm(b, 1, 9, 0);
                    a64_cset(b, 0, dst, op->op == IR_EQ ? A64_EQ : A64_NE);
                    emit_store_val(b, dst, i);
                } else {
                    emit_call_op_helper(&st, block, i, 0);
                }
                break;
            }
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            A64Cond cond = A64_EQ;
            uint64_t imm = 0;
            if (op->op == IR_LTS || op->op == IR_LES) {
                if (sty == IR_I64) {
                    unsigned ra = a64_src_gpr(&st, op->a, 9u);
                    if (a64_const_val(block, op->b, &imm) && imm <= 0xfffu) {
                        a64_cmp_imm(b, 1, ra, (uint32_t)imm);
                    } else {
                        unsigned rb = a64_src_gpr(&st, op->b, 10u);
                        a64_cmp_reg(b, 1, ra, rb);
                    }
                } else {
                    emit_load_val(b, 9, op->a);
                    emit_load_val(b, 10, op->b);
                    emit_sext_for_cmp(b, sty, 9);
                    emit_sext_for_cmp(b, sty, 10);
                    a64_cmp_reg(b, 1, 9, 10);
                }
                cond = op->op == IR_LTS ? A64_LT : A64_LE;
            } else {
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                if (a64_const_val(block, op->b, &imm) && imm <= 0xfffu) {
                    a64_cmp_imm(b, 1, ra, (uint32_t)imm);
                } else {
                    unsigned rb = a64_src_gpr(&st, op->b, 10u);
                    a64_cmp_reg(b, 1, ra, rb);
                }
                if (op->op == IR_EQ) cond = A64_EQ;
                else if (op->op == IR_NE) cond = A64_NE;
                else if (op->op == IR_LTU) cond = A64_LO;
                else cond = A64_LS;
            }
            a64_cset(b, 0, dst, cond);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_ADDV:
        case IR_SUBV: { // the host's own V of CMN or CMP at the operands' width
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            unsigned ra = a64_src_gpr(&st, op->a, 9u);
            unsigned rb = a64_src_gpr(&st, op->b, 10u);
            if (op->op == IR_ADDV) a64_adds_reg(b, sty == IR_I64, A64_ZR, ra, rb);
            else a64_subs_reg(b, sty == IR_I64, A64_ZR, ra, rb);
            a64_cset(b, 0, dst, A64_VS);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_SELECT: {
            if (ty == IR_V128) {
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                unsigned vb = emit_a64_get_v128(&st, 0, op->b);
                unsigned vc = emit_a64_get_v128(&st, 1, op->c);
                a64_cmp_imm(b, 1, ra, 0);
                a64_csetm_ne(b, 9);
                a64_vdup_gpr(b, 3, 2, 9);
                a64_vbsl(b, 2, vb, vc);
                emit_a64_put_v128(&st, 2, i);
                break;
            }
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            unsigned ra = a64_src_gpr(&st, op->a, 9u);
            unsigned rb = a64_src_gpr(&st, op->b, 10u);
            unsigned rc = a64_src_gpr(&st, op->c, 11u);
            a64_cmp_imm(b, 1, ra, 0);
            a64_csel(b, 1, dst, rb, rc, A64_NE);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_ZEXT: {
            if (ty == IR_V128) {
                unsigned vd = emit_a64_dst_v128(&st, 0, i);
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                emit_mask_int_dst(b, sty, 9, ra);
                a64_fmov_to_fp(b, 1, vd, 9); // scalar FMOV Dd, Xn zeroes upper 64 bits [127:64]
                emit_a64_put_v128(&st, vd, i);
            } else {
                unsigned dst = a64_dst_gpr(&st, i, 9u);
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                emit_mask_int_dst(b, sty, dst, ra);
                emit_store_val(b, dst, i);
            }
            break;
        }

        case IR_SEXT: {
            unsigned dst = a64_dst_gpr(&st, i, 9u);
            unsigned ra = a64_src_gpr(&st, op->a, 9u);
            if (sty == IR_I8) a64_sxtb(b, 1, dst, ra);
            else if (sty == IR_I16) a64_sxth(b, 1, dst, ra);
            else if (sty == IR_I32) a64_sxtw(b, dst, ra);
            else if (dst != ra) a64_mov_reg(b, 1, dst, ra);
            emit_mask_int(b, ty, dst);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_TRUNC: {
            if (sty == IR_V128) {
                unsigned dst = a64_dst_gpr(&st, i, 9u);
                unsigned va = emit_a64_get_v128(&st, 0, op->a);
                a64_fmov_to_gpr(b, 1, dst, va);
                emit_mask_int(b, ty, dst);
                emit_store_val(b, dst, i);
            } else {
                unsigned dst = a64_dst_gpr(&st, i, 9u);
                unsigned ra = a64_src_gpr(&st, op->a, 9u);
                emit_mask_int_dst(b, ty, dst, ra);
                emit_store_val(b, dst, i);
            }
            break;
        }

        case IR_FADD:
        case IR_FSUB:
        case IR_FMUL:
        case IR_FDIV: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            a64_fmov_to_fp(b, is64, 0, 9);
            a64_fmov_to_fp(b, is64, 1, 10);
            if (op->op == IR_FADD) a64_fadd(b, is64, 0, 0, 1);
            else if (op->op == IR_FSUB) a64_fsub(b, is64, 0, 0, 1);
            else if (op->op == IR_FMUL) a64_fmul(b, is64, 0, 0, 1);
            else a64_fdiv(b, is64, 0, 0, 1);
            emit_a64_fp_nan_canon(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FSQRT: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            emit_load_val(b, 9, op->a);
            a64_fmov_to_fp(b, is64, 0, 9);
            a64_fsqrt(b, is64, 0, 0);
            emit_a64_fp_nan_canon(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FEQ:
        case IR_FLT:
        case IR_FLE: {
            int fp64 = (sty == IR_I64);
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            a64_fmov_to_fp(b, fp64, 0, 9);
            a64_fmov_to_fp(b, fp64, 1, 10);
            a64_fcmp(b, fp64, 0, 1);
            // ARMv8 FCMP NZCV: EQ -> Z==1 (A64_EQ), LT -> C==0 (A64_LO), LE -> C==0||Z==1 (A64_LS); all 0 on NaN.
            A64Cond fc = op->op == IR_FEQ ? A64_EQ : op->op == IR_FLT ? A64_LO : A64_LS;
            a64_cset(b, 0, dst, fc);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FTOSI: {
            int fp64 = (sty == IR_I64);
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            emit_load_val(b, 9, op->a);
            a64_fmov_to_fp(b, fp64, 0, 9);
            // ARMv8 FCVTZS natively maps NaN -> 0 and saturates overflows to INT_MIN/INT_MAX.
            a64_fcvtzs(b, is64, fp64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_SITOF: {
            int int64 = (sty == IR_I64);
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            emit_load_val(b, 9, op->a);
            if (sty == IR_I8) a64_sxtb(b, 0, 9, 9);
            else if (sty == IR_I16) a64_sxth(b, 0, 9, 9);
            a64_scvtf(b, int64, is64, 0, 9);
            a64_fmov_to_gpr(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FCVT: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            emit_load_val(b, 9, op->a);
            if (is64) { // f32 -> f64
                a64_fmov_to_fp(b, 0, 0, 9);
                a64_fcvt_s_to_d(b, 0, 0);
            } else { // f64 -> f32
                a64_fmov_to_fp(b, 1, 0, 9);
                a64_fcvt_d_to_s(b, 0, 0);
            }
            emit_a64_fp_nan_canon(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_VBSHL:
        case IR_VBSHR: {
            uint64_t n = op->imm;
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            if (n >= 16u) {
                a64_veor(b, vd, vd, vd);
                emit_a64_put_v128(&st, vd, i);
            } else if (n == 0u) {
                unsigned va = emit_a64_get_v128(&st, vd, op->a);
                emit_a64_put_v128(&st, va, i);
            } else {
                unsigned va = emit_a64_get_v128(&st, 0, op->a);
                a64_veor(b, 2, 2, 2);
                if (op->op == IR_VBSHL) a64_vext(b, vd, 2, va, (unsigned)(16u - n));
                else a64_vext(b, vd, va, 2, (unsigned)n);
                emit_a64_put_v128(&st, vd, i);
            }
            break;
        }

        case IR_VSPLAT: {
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            emit_load_val(b, 9, op->a);
            a64_vdup_gpr(b, op->aux & 3u, vd, 9);
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VSHUF32: {
            unsigned m = (unsigned)(op->imm & 0xffu);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            if (m == 0xe4u) {
                unsigned va = emit_a64_get_v128(&st, vd, op->a);
                emit_a64_put_v128(&st, va, i);
            } else if (m == 0x00u || m == 0x55u || m == 0xaau || m == 0xffu) {
                unsigned va = emit_a64_get_v128(&st, 0, op->a);
                a64_vdup_lane_s(b, vd, va, m & 3u);
                emit_a64_put_v128(&st, vd, i);
            } else {
                uint64_t ilo = 0, ihi = 0;
                for (unsigned k = 0; k < 2u; ++k) {
                    uint64_t b0 = 4u * ((m >> (2u * k)) & 3u);
                    uint64_t b1 = 4u * ((m >> (2u * k + 4u)) & 3u);
                    ilo |= ((b0 + 0u) | ((b0 + 1u) << 8) | ((b0 + 2u) << 16) | ((b0 + 3u) << 24)) << (32u * k);
                    ihi |= ((b1 + 0u) | ((b1 + 1u) << 8) | ((b1 + 2u) << 16) | ((b1 + 3u) << 24)) << (32u * k);
                }
                unsigned va = emit_a64_get_v128(&st, 0, op->a);
                a64_mov_imm64(b, 9, ilo);
                a64_mov_imm64(b, 10, ihi);
                a64_fmov_to_fp(b, 1, 2, 9);
                a64_vins_d1_gpr(b, 2, 10);
                a64_vtbl1(b, vd, va, 2);
                emit_a64_put_v128(&st, vd, i);
            }
            break;
        }

        case IR_VMOVMSK8: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            a64_fmov_to_gpr(b, 1, 9, va);
            a64_vumov_d1(b, 10, va);
            a64_mov_imm64(b, 11, UINT64_C(0x0101010101010101));
            a64_mov_imm64(b, 12, UINT64_C(0x0002040810204081));
            a64_lsr_imm(b, 1, 9, 9, 7);
            a64_and_reg(b, 1, 9, 9, 11);
            a64_mul(b, 1, 9, 9, 12);
            a64_ubfm(b, 1, 9, 9, 49, 56); // bits [56:49] -> [7:0]
            a64_lsr_imm(b, 1, 10, 10, 7);
            a64_and_reg(b, 1, 10, 10, 11);
            a64_mul(b, 1, 10, 10, 12);
            a64_ubfm(b, 1, 10, 10, 49, 56);
            a64_lsl_imm(b, 0, 10, 10, 8);
            a64_orr_reg(b, 0, dst, 9, 10);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_VSHLI:
        case IR_VSHRI:
        case IR_VSARI: {
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            emit_load_val(b, 10, op->b);
            a64_cmp_imm(b, 1, 10, 64);
            a64_mov_imm32(b, 11, 64);
            a64_csel(b, 1, 10, 10, 11, A64_LO);
            if (op->op != IR_VSHLI) a64_neg(b, 0, 10, 10);
            a64_vdup_16b(b, 1, 10);
            if (op->op == IR_VSARI) a64_vsshl(b, op->aux, vd, va, 1);
            else a64_vushl(b, op->aux, vd, va, 1);
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VSHLV:
        case IR_VSHRV:
        case IR_VSARV: {
            unsigned l = op->aux;
            if (l < 2u || l > 3u) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            unsigned sh = (l == 2u) ? 5u : 6u;
            a64_vshr_imm(b, 1, l, 2, vb, sh); // v2 = count >> (5 or 6)
            a64_vcmeq_zero(b, l, 2, 2);       // v2 = (count < bits) ? ~0 : 0
            if (op->op == IR_VSHLV) {
                a64_vushl(b, l, 3, va, vb);
                a64_vand(b, vd, 3, 2);
            } else if (op->op == IR_VSHRV) {
                a64_vneg(b, l, 3, vb);
                a64_vushl(b, l, 3, va, 3);
                a64_vand(b, vd, 3, 2);
            } else {
                a64_vneg(b, l, 3, vb);
                a64_vsshl(b, l, 3, va, 3);
                a64_vshr_imm(b, 0, l, 0, va, (l == 2u) ? 31u : 63u);
                a64_vbsl(b, 2, 3, 0);
                vd = 2u;
            }
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VPACKSS:
        case IR_VPACKUS: {
            if (op->aux < 1u || op->aux > 2u) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 2, i);
            if (op->op == IR_VPACKSS) {
                a64_vsqxtn(b, op->aux, 0, vd, va);
                a64_vsqxtn(b, op->aux, 1, vd, vb);
            } else {
                a64_vsqxtun(b, op->aux, 0, vd, va);
                a64_vsqxtun(b, op->aux, 1, vd, vb);
            }
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VPMADDWD: {
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            a64_vextmul(b, 1u, 2, va, vb);      // SMULL  v2.4s, va.4h, vb.4h
            a64_vextmul(b, 1u | 8u, 3, va, vb); // SMULL2 v3.4s, va.8h, vb.8h
            a64_vaddp(b, 2u, vd, 2, 3);         // ADDP   vd.4s, v2.4s, v3.4s
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VPSADBW: {
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            a64_vuabd_16b(b, vd, va, vb);
            a64_vuaddlp(b, 0u, vd, vd);
            a64_vuaddlp(b, 1u, vd, vd);
            a64_vuaddlp(b, 2u, vd, vd);
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VSWIZZLE: {
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            a64_vtbl1(b, vd, va, vb);
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VEXTMUL: {
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            a64_vextmul(b, op->aux, vd, va, vb);
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_VADD:
        case IR_VSUB:
        case IR_VCMPEQ:
        case IR_VCMPGT:
        case IR_VADDS:
        case IR_VSUBS:
        case IR_VADDUS:
        case IR_VSUBUS:
        case IR_VUNPCKL:
        case IR_VUNPCKH:
        case IR_VMUL:
        case IR_VMINU:
        case IR_VMAXU:
        case IR_VMINS:
        case IR_VMAXS: {
            if ((op->op == IR_VMUL || op->op == IR_VMINU || op->op == IR_VMAXU ||
                 op->op == IR_VMINS || op->op == IR_VMAXS) && op->aux > 2) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            unsigned va = emit_a64_get_v128(&st, 0, op->a);
            unsigned vb = emit_a64_get_v128(&st, 1, op->b);
            unsigned vd = emit_a64_dst_v128(&st, 0, i);
            if (op->op == IR_VADD) a64_vadd(b, op->aux, vd, va, vb);
            else if (op->op == IR_VSUB) a64_vsub(b, op->aux, vd, va, vb);
            else if (op->op == IR_VCMPEQ) a64_vcmeq(b, op->aux, vd, va, vb);
            else if (op->op == IR_VCMPGT) a64_vcmgt(b, op->aux, vd, va, vb);
            else if (op->op == IR_VADDS) a64_vsqadd(b, op->aux, vd, va, vb);
            else if (op->op == IR_VSUBS) a64_vsqsub(b, op->aux, vd, va, vb);
            else if (op->op == IR_VADDUS) a64_vuqadd(b, op->aux, vd, va, vb);
            else if (op->op == IR_VSUBUS) a64_vuqsub(b, op->aux, vd, va, vb);
            else if (op->op == IR_VUNPCKL) a64_vzip1(b, op->aux, vd, va, vb);
            else if (op->op == IR_VUNPCKH) a64_vzip2(b, op->aux, vd, va, vb);
            else if (op->op == IR_VMUL) a64_vmul(b, op->aux, vd, va, vb);
            else if (op->op == IR_VMINU) a64_vumin(b, op->aux, vd, va, vb);
            else if (op->op == IR_VMAXU) a64_vumax(b, op->aux, vd, va, vb);
            else if (op->op == IR_VMINS) a64_vsmin(b, op->aux, vd, va, vb);
            else a64_vsmax(b, op->aux, vd, va, vb);
            emit_a64_put_v128(&st, vd, i);
            break;
        }

        case IR_LOAD:
            if (!with_fast && (ty == IR_V128 || (op->aux & IR_MEM_ALIGNED))) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && ty == IR_V128 && (op->aux & IR_MEM_ALIGNED)) {
                emit_load_val(b, 9, op->a);
                a64_ubfm(b, 0, 10, 9, 0, 3);
                A64Fixup f_align = a64_cbnz_placeholder(b, 0, 10);
                a64_lsr_imm(b, 1, 10, 9, 12);
                a64_uxtb(b, 11, 10);
                a64_lsl_imm(b, 1, 11, 11, 5);
                a64_add_reg(b, 1, 11, R_FAST, 11);
                a64_ldp(b, 12, 16, 11, (int32_t)offsetof(IrJitFastCtx, tlb));
                a64_cmp_reg(b, 1, 12, 10);
                A64Fixup f_miss = a64_b_cond_placeholder(b, A64_NE);
                unsigned vd = emit_a64_dst_v128(&st, 0, i);
                a64_ldr_q_reg(b, vd, 16, 9);
                emit_a64_put_v128(&st, vd, i);
                push_mem_stub(&st, (A64MemStub){
                    .op_idx = i, .is_store = 0, .is_v128 = 1, .is_aligned = 1, .has_entry2 = 1,
                    .f_entry = f_align, .f_entry2 = f_miss, .resume_pos = a64_pos(b),
                });
            } else if (with_fast && (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && ty == IR_V128) {
                IrJitMemEnv env = st.env[i];
                int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                               : (int32_t)offsetof(IrJitFastCtx, rw_ext);
                A64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    f_entry = a64_cbz_placeholder(b, 1, R_ENV);
                    unsigned vd = emit_a64_dst_v128(&st, 0, i);
                    emit_a64_env_mem_q(b, 0, vd, R_ENV, env.off);
                    emit_a64_put_v128(&st, vd, i);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    emit_load_val(b, 9, op->a);
                    if (env.off) a64_sub_imm(b, 1, R_ENV, 9, env.off, 0);
                    else a64_mov_reg(b, 1, R_ENV, 9);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, R_ENV, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    a64_add_reg(b, 1, R_ENV, 16, R_ENV);
                    unsigned vd = emit_a64_dst_v128(&st, 0, i);
                    emit_a64_env_mem_q(b, 0, vd, R_ENV, env.off);
                    emit_a64_put_v128(&st, vd, i);
                } else {
                    emit_load_val(b, 9, op->a);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, 9, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    unsigned vd = emit_a64_dst_v128(&st, 0, i);
                    a64_ldr_q_reg(b, vd, 16, 9);
                    emit_a64_put_v128(&st, vd, i);
                }
                push_mem_stub(&st, (A64MemStub){
                    .op_idx = i, .is_store = 0, .is_v128 = 1, .env = env,
                    .f_entry = f_entry, .resume_pos = a64_pos(b),
                });
            } else if (with_fast) {
                unsigned sz = type_size_log2(ty);
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : 9u;
                IrJitMemEnv env = st.env[i];
                int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                               : (int32_t)offsetof(IrJitFastCtx, rw_ext);
                A64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    f_entry = a64_cbz_placeholder(b, 1, R_ENV);
                    emit_a64_env_mem_scalar(b, 0, sz, dst, R_ENV, env.off);
                    emit_store_val(b, dst, i);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    emit_load_val(b, 9, op->a);
                    if (env.off) a64_sub_imm(b, 1, R_ENV, 9, env.off, 0);
                    else a64_mov_reg(b, 1, R_ENV, 9);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, R_ENV, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    a64_add_reg(b, 1, R_ENV, 16, R_ENV);
                    emit_a64_env_mem_scalar(b, 0, sz, dst, R_ENV, env.off);
                    emit_store_val(b, dst, i);
                } else {
                    emit_load_val(b, 9, op->a);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, 9, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    a64_ldr_reg(b, sz, dst, 16, 9);
                    emit_store_val(b, dst, i);
                }
                push_mem_stub(&st, (A64MemStub){
                    .op_idx = i, .is_store = 0, .is_v128 = 0, .sz = (uint8_t)sz, .env = env,
                    .f_entry = f_entry, .resume_pos = a64_pos(b),
                });
            } else {
                unsigned sz = type_size_log2(ty);
                uint32_t bytes = 1u << sz;
                emit_load_val(b, 9, op->a); // addr
                a64_adds_imm(b, 1, 10, 9, bytes, 0);
                A64Fixup f_wrap = a64_b_cond_placeholder(b, A64_CS);
                a64_cmp_reg(b, 1, 10, R_LIMIT);
                A64Fixup f_oob = a64_b_cond_placeholder(b, A64_HI);
                a64_ldr_reg(b, sz, 9, R_DELTA, 9);
                emit_store_val(b, 9, i);
                A64Fixup f_done = a64_b_placeholder(b);
                size_t slow = a64_pos(b);
                a64_patch_fixup(b, f_wrap, slow);
                a64_patch_fixup(b, f_oob, slow);
                emit_call_op_helper(&st, block, i, 1);
                a64_patch_fixup(b, f_done, a64_pos(b));
            }
            break;

        case IR_STORE:
            if (!with_fast && (sty == IR_V128 || (op->aux & IR_MEM_ALIGNED))) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && sty == IR_V128 && (op->aux & IR_MEM_ALIGNED)) {
                emit_load_val(b, 9, op->a);
                a64_ubfm(b, 0, 10, 9, 0, 3);
                A64Fixup f_align = a64_cbnz_placeholder(b, 0, 10);
                a64_lsr_imm(b, 1, 10, 9, 12);
                a64_uxtb(b, 11, 10);
                a64_lsl_imm(b, 1, 11, 11, 5);
                a64_add_reg(b, 1, 11, R_FAST, 11);
                a64_ldp(b, 12, 16, 11, (int32_t)(offsetof(IrJitFastCtx, tlb) + 16u));
                a64_cmp_reg(b, 1, 12, 10);
                A64Fixup f_miss = a64_b_cond_placeholder(b, A64_NE);
                unsigned vb = emit_a64_get_v128(&st, 0, op->b);
                a64_str_q_reg(b, vb, 16, 9);
                push_mem_stub(&st, (A64MemStub){
                    .op_idx = i, .is_store = 1, .is_v128 = 1, .is_aligned = 1, .has_entry2 = 1,
                    .f_entry = f_align, .f_entry2 = f_miss, .resume_pos = a64_pos(b),
                });
            } else if (with_fast && (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && sty == IR_V128) {
                IrJitMemEnv env = st.env[i];
                int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                               : (int32_t)offsetof(IrJitFastCtx, rw_ext);
                A64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    f_entry = a64_cbz_placeholder(b, 1, R_ENV);
                    unsigned vb = emit_a64_get_v128(&st, 0, op->b);
                    emit_a64_env_mem_q(b, 1, vb, R_ENV, env.off);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    emit_load_val(b, 9, op->a);
                    if (env.off) a64_sub_imm(b, 1, R_ENV, 9, env.off, 0);
                    else a64_mov_reg(b, 1, R_ENV, 9);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, R_ENV, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    a64_add_reg(b, 1, R_ENV, 16, R_ENV);
                    unsigned vb = emit_a64_get_v128(&st, 0, op->b);
                    emit_a64_env_mem_q(b, 1, vb, R_ENV, env.off);
                } else {
                    emit_load_val(b, 9, op->a);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, 9, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    unsigned vb = emit_a64_get_v128(&st, 0, op->b);
                    a64_str_q_reg(b, vb, 16, 9);
                }
                push_mem_stub(&st, (A64MemStub){
                    .op_idx = i, .is_store = 1, .is_v128 = 1, .env = env,
                    .f_entry = f_entry, .resume_pos = a64_pos(b),
                });
            } else if (with_fast) {
                unsigned sz = type_size_log2(sty);
                IrJitMemEnv env = st.env[i];
                int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                               : (int32_t)offsetof(IrJitFastCtx, rw_ext);
                A64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    f_entry = a64_cbz_placeholder(b, 1, R_ENV);
                    emit_load_val(b, 13, op->b);
                    emit_a64_env_mem_scalar(b, 1, sz, 13, R_ENV, env.off);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    emit_load_val(b, 9, op->a);
                    emit_load_val(b, 13, op->b);
                    if (env.off) a64_sub_imm(b, 1, R_ENV, 9, env.off, 0);
                    else a64_mov_reg(b, 1, R_ENV, 9);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, R_ENV, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    a64_add_reg(b, 1, R_ENV, 16, R_ENV);
                    emit_a64_env_mem_scalar(b, 1, sz, 13, R_ENV, env.off);
                } else {
                    emit_load_val(b, 9, op->a);
                    emit_load_val(b, 13, op->b);
                    a64_ldp(b, 11, 12, R_FAST, ext_off);
                    a64_sub_reg(b, 1, 10, 9, 11);
                    a64_cmp_reg(b, 1, 10, 12);
                    f_entry = a64_b_cond_placeholder(b, A64_CS);
                    a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                    a64_str_reg(b, sz, 13, 16, 9);
                }
                push_mem_stub(&st, (A64MemStub){
                    .op_idx = i, .is_store = 1, .is_v128 = 0, .sz = (uint8_t)sz, .env = env,
                    .f_entry = f_entry, .resume_pos = a64_pos(b),
                });
            } else {
                unsigned sz = type_size_log2(sty);
                uint32_t bytes = 1u << sz;
                emit_load_val(b, 9, op->a);
                emit_load_val(b, 11, op->b);
                a64_adds_imm(b, 1, 10, 9, bytes, 0);
                A64Fixup f_wrap = a64_b_cond_placeholder(b, A64_CS);
                a64_cmp_reg(b, 1, 10, R_LIMIT);
                A64Fixup f_oob = a64_b_cond_placeholder(b, A64_HI);
                a64_str_reg(b, sz, 11, R_DELTA, 9);
                A64Fixup f_done = a64_b_placeholder(b);
                size_t slow = a64_pos(b);
                a64_patch_fixup(b, f_wrap, slow);
                a64_patch_fixup(b, f_oob, slow);
                emit_call_op_helper(&st, block, i, 1);
                a64_patch_fixup(b, f_done, a64_pos(b));
            }
            break;

        case IR_CALL: {
            if (emit_a64_try_simd_call(&st, block, i, op)) break;
            const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
            emit_load_val(b, 9, op->a);
            emit_load_val(b, 10, op->b);
            emit_load_val(b, 11, op->c);
            a64_stp_pre(b, 14, 15, A64_SP, -16);
            emit_pins_spill(&st);
            a64_mov_reg(b, 1, 0, R_STATE);
            a64_mov_reg(b, 1, 1, 9);
            a64_mov_reg(b, 1, 2, 10);
            a64_mov_reg(b, 1, 3, 11);
            emit_a64_ptr(&st, 16, (uint64_t)(uintptr_t)h->fn, IR_JIT_RELOC_EXE_A64);
            a64_blr(b, 16);
            emit_pins_load(&st);
            a64_ldp_post(b, 14, 15, A64_SP, 16);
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
            emit_load_val(b, 10, op->b);
            emit_load_val(b, 11, op->c);
            emit_load_val(b, 12, op->a);
            a64_stp_pre(b, 14, 15, A64_SP, -16);
            emit_pins_spill(&st);
            a64_mov_reg(b, 1, 0, R_STATE);
            a64_mov_reg(b, 1, 1, 10);
            a64_mov_reg(b, 1, 2, 11);
            a64_mov_reg(b, 1, 3, 12);
            emit_a64_ptr(&st, 16, (uint64_t)(uintptr_t)h->fn, IR_JIT_RELOC_EXE_A64);
            a64_blr(b, 16);
            emit_pins_load(&st);
            a64_ldp_post(b, 14, 15, A64_SP, 16);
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
                emit_a64_sync_loop_budget(&st);
                emit_a64_jump_or_chain(&st, block, with_fast, 1, op->imm, 9, IR_HINT_NONE, 0, op->insn);
                push_exit(&st, a64_b_placeholder(b));
            } else {
                emit_pins_spill(&st);
                emit_a64_ptr(&st, 0, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_A64);
                a64_mov_imm32(b, 1, i);
                a64_mov_reg(b, 1, 2, R_STATE);
                a64_mov_reg(b, 1, 3, R_EXIT);
                a64_mov_reg(b, 1, 4, R_VALS);
                emit_a64_ptr(&st, 16, (uint64_t)(uintptr_t)&ir_a64_helper_exit_trap, IR_JIT_RELOC_EXE_A64);
                a64_blr(b, 16);
                push_exit_no_spill(&st, a64_b_placeholder(b));
            }
            a64_patch_fixup(b, f_not_taken, a64_pos(b));
            break;
        }

        case IR_STORE_STATE: {
            if (!ir_jit_is_fast_store_state(op, with_fast)) {
                emit_call_op_helper(&st, block, i, 1);
                break;
            }
            uint32_t soff = ir_state_span_offset(op->imm);
            uint8_t sbytes = (uint8_t)ir_state_span_bytes(op->imm);
            if (has_partial_pin_overlap(&st, soff, sbytes)) emit_gpins_spill(&st);
            if (has_any_vpin_overlap(&st, soff, sbytes)) emit_vpins_spill(&st);
            IrJitMemEnv env = st.env[i];
            int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                           : (int32_t)offsetof(IrJitFastCtx, rw_ext);
            A64Fixup f_entry = {0};
            if (env.role == IR_JIT_ENV_FOLLOWER) {
                f_entry = a64_cbz_placeholder(b, 1, R_ENV);
                emit_a64_store_state_body(b, R_ENV, env.off, soff, sbytes);
            } else if (env.role == IR_JIT_ENV_LEADER) {
                emit_load_val(b, 9, op->a);
                if (env.off) a64_sub_imm(b, 1, R_ENV, 9, env.off, 0);
                else a64_mov_reg(b, 1, R_ENV, 9);
                a64_ldp(b, 11, 12, R_FAST, ext_off);
                a64_sub_reg(b, 1, 10, R_ENV, 11);
                a64_cmp_reg(b, 1, 10, 12);
                f_entry = a64_b_cond_placeholder(b, A64_CS);
                a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                a64_add_reg(b, 1, R_ENV, 16, R_ENV);
                emit_a64_store_state_body(b, R_ENV, env.off, soff, sbytes);
            } else {
                emit_load_val(b, 9, op->a);
                a64_ldp(b, 11, 12, R_FAST, ext_off);
                a64_sub_reg(b, 1, 10, 9, 11);
                a64_cmp_reg(b, 1, 10, 12);
                f_entry = a64_b_cond_placeholder(b, A64_CS);
                a64_ldr_uimm(b, 3, 16, R_FAST, (uint32_t)(ext_off + 16));
                a64_add_reg(b, 1, 10, 16, 9);
                emit_a64_store_state_body(b, 10, 0, soff, sbytes);
            }
            push_mem_stub(&st, (A64MemStub){
                .op_idx = i, .is_store = 1, .is_store_state = 1, .state_bytes = sbytes,
                .state_off = soff, .env = env, .f_entry = f_entry, .resume_pos = a64_pos(b),
            });
            break;
        }

        default: {
            int can_fault = ir_op_exits(op);
            emit_call_op_helper(&st, block, i, can_fault);
            break;
        }
        }
    }

    // Terminator (inlined for JUMP, BRANCH, JUMP_IND, SYSCALL; helper for cold TRAP).
    switch (t->kind) {
    case IR_TERM_JUMP:
        if (st.has_self_loop && t->pc == block->pc) {
            emit_a64_self_loop_latch(&st, block, loop_top, t->hint, t->insn);
        } else {
            emit_a64_sync_loop_budget(&st);
            emit_a64_jump_or_chain(&st, block, can_chain, 1, t->pc, 9, t->hint,
                                   t->hint == IR_HINT_CALL ? t->pc_false : 0, t->insn);
        }
        break;
    case IR_TERM_BRANCH: {
        unsigned cr = a64_src_gpr(&st, t->cond, 9u);
        A64Fixup f_false = a64_cbz_placeholder(b, 1, cr);
        if (st.has_self_loop && t->pc == block->pc) {
            emit_a64_self_loop_latch(&st, block, loop_top, IR_HINT_NONE, t->insn);
        } else {
            emit_a64_sync_loop_budget(&st);
            emit_a64_jump_or_chain(&st, block, can_chain, 1, t->pc, 9, IR_HINT_NONE, 0, t->insn);
        }
        push_exit(&st, a64_b_placeholder(b));
        a64_patch_fixup(b, f_false, a64_pos(b));
        if (st.has_self_loop && t->pc_false == block->pc) {
            emit_a64_self_loop_latch(&st, block, loop_top, IR_HINT_NONE, t->insn);
        } else {
            emit_a64_sync_loop_budget(&st);
            emit_a64_jump_or_chain(&st, block, can_chain, 1, t->pc_false, 9, IR_HINT_NONE, 0, t->insn);
        }
        break;
    }
    case IR_TERM_JUMP_IND:
        emit_load_val(b, 9, t->target);
        emit_a64_jump_or_chain(&st, block, can_chain, 0, 0, 9, t->hint,
                               t->hint == IR_HINT_CALL ? t->pc_false : 0, t->insn);
        break;
    case IR_TERM_SYSCALL:
        a64_mov_imm64(b, 9, t->pc);
        emit_state_store(b, IR_I64, 9, block->guest->pc_offset);
        a64_mov_imm32(b, 10, IR_EXIT_SYSCALL);
        a64_str_uimm(b, 3, 10, R_EXIT, 0);
        a64_mov_imm32(b, 10, t->insn);
        a64_str_uimm(b, 2, 10, R_EXIT, (uint32_t)offsetof(IrExit, insn));
        a64_str_uimm(b, 3, 9, R_EXIT, (uint32_t)offsetof(IrExit, pc));
        a64_str_uimm(b, 3, A64_ZR, R_EXIT, (uint32_t)offsetof(IrExit, info));
        break;
    case IR_TERM_TRAP:
    default:
        emit_pins_spill(&st);
        emit_a64_ptr(&st, 0, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_A64);
        a64_mov_reg(b, 1, 1, R_STATE);
        a64_mov_reg(b, 1, 2, R_EXIT);
        a64_mov_imm64(b, 3, 0);
        emit_a64_ptr(&st, 16, (uint64_t)(uintptr_t)&ir_a64_helper_term, IR_JIT_RELOC_EXE_A64);
        a64_blr(b, 16);
        push_exit_no_spill(&st, a64_b_placeholder(b));
        break;
    }

    // Epilogue: normal exits spill pinned guest GPRs + V128s back to state; fault/trap slow-path exits
    // already spilled before `ir_jit_recover_cold()` and jump directly to `epilogue_restore`.
    size_t epilogue_spill = a64_pos(b);
    for (size_t k = 0; k < st.exit_len; ++k) a64_patch_fixup(b, st.exits[k], epilogue_spill);
    emit_pins_spill(&st);

    size_t epilogue_restore = a64_pos(b);
    for (size_t k = 0; k < st.no_spill_len; ++k) a64_patch_fixup(b, st.no_spill_exits[k], epilogue_restore);
    emit_a64_sync_loop_budget(&st);

    a64_ldp_d(b, 14, 15, A64_SP, 144);
    a64_ldp_d(b, 12, 13, A64_SP, 128);
    a64_ldp_d(b, 10, 11, A64_SP, 112);
    a64_ldp_d(b, 8, 9, A64_SP, 96);
    a64_ldp(b, 27, 28, A64_SP, 80);
    a64_ldp(b, 25, 26, A64_SP, 64);
    a64_ldp(b, 23, 24, A64_SP, 48);
    a64_ldp(b, 21, 22, A64_SP, 32);
    a64_ldp(b, 19, 20, A64_SP, 16);
    a64_ldp_post(b, A64_FP, A64_LR, A64_SP, 160);
    a64_ret(b);

    // Out-of-line cold memory stubs (4 KiB TLB fallback + C miss helpers), keeping hot loops tight.
    emit_a64_mem_stubs(&st, block, epilogue_restore);

    free(st.exits);
    free(st.no_spill_exits);
    free(st.stubs);
    free(st.env);
    a64_ra_destroy(&st.ra);

    if (st.oom || !a64_ok(b)) return -1;
    *out_words = a64_pos(b);
    if (out_nrelocs) *out_nrelocs = st.nrelocs;
    return 0;
}

int ir_a64_emit(const IrBlock *block, uint32_t *out, size_t cap_words, size_t *out_words) {
    return ir_a64_emit_impl(block, out, cap_words, out_words, 0, 0, NULL, 0, NULL);
}

int ir_a64_emit_jit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes) {
    if (!out_bytes) return -1;
    size_t words = 0;
    if (ir_a64_emit_impl(block, (uint32_t *)(void *)out, cap_bytes / 4u, &words, 1, 0, NULL, 0, NULL) != 0)
        return -1;
    *out_bytes = words * 4u;
    return 0;
}

int ir_a64_emit_jit_reloc(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                          IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs) {
    if (!out_bytes) return -1;
    size_t words = 0;
    if (ir_a64_emit_impl(block, (uint32_t *)(void *)out, cap_bytes / 4u, &words,
                         1, 1, relocs, max_relocs, out_nrelocs) != 0)
        return -1;
    *out_bytes = words * 4u;
    return 0;
}

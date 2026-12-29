#include "emit_x86_64.h"

#include "arch/emit/x86_64_asm.h"
#include "arch/window.h"
#include "ir_jit_fast.h"
#include "ir_ops.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Fixed callee-saved register assignment (System V AMD64 ABI):
//   RBX : void *state
//   R12 : const IrMemory *mem
//   R13 : IrExit *exit
//   R14 : uint64_t *values (16 bytes per SSA value)
//   R15 : IrJitFastCtx *fast (in ir_x64_emit_jit mode), or uintptr_t delta (in 4-arg ir_x64_emit mode)
//   RBP : self-loop budget counter (when has_self_loop), SSA pool reg (otherwise in ir_x64_emit_jit), or limit (4-arg)
//   R8..R11, RSI, RDI : caller-saved linear-scan scalar SSA value register pool
//   XMM8..XMM15 : cross-block pinned guest vector slots (in ir_x64_emit_jit when vpinned_count > 0)
//   XMM4..XMM7 (or XMM4..XMM15 when no vpins) : caller-saved linear-scan IR_V128 SSA pool (XMM0..XMM3 scratch)
enum {
    RX_STATE = X64_RBX,
    RX_MEM = X64_R12,
    RX_EXIT = X64_R13,
    RX_VALS = X64_R14,
    RX_FAST = X64_R15,
    RX_DELTA = X64_R15,
    RX_LIMIT = X64_RBP,
    RX_LOOP_B = X64_RBP,
};

// ---- Runtime C helpers (identical semantics to emit_aarch64.c & ir_interp.c) ----------------

enum {
    X64_FEAT_INIT   = 1u << 0,
    X64_FEAT_PCLMUL = 1u << 1,
    X64_FEAT_SSSE3  = 1u << 2,
    X64_FEAT_SSE41  = 1u << 3,
    X64_FEAT_SSE42  = 1u << 4,
    X64_FEAT_AES    = 1u << 5,
    X64_FEAT_AVX2   = 1u << 6,
    X64_FEAT_SHA    = 1u << 7,
    X64_FEAT_FMA    = 1u << 8,
    X64_FEAT_F16C   = 1u << 9,
};

static uint32_t g_x64_host_feats;

static uint32_t x64_host_features(void) {
    uint32_t f = __atomic_load_n(&g_x64_host_feats, __ATOMIC_RELAXED);
    if (f & X64_FEAT_INIT) return f;
    f = X64_FEAT_INIT;
#if defined(__x86_64__)
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    uint32_t max_leaf = eax;
    if (max_leaf >= 1u) {
        eax = 1u;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
        if (ecx & (1u << 1))  f |= X64_FEAT_PCLMUL;
        if (ecx & (1u << 9))  f |= X64_FEAT_SSSE3;
        if (ecx & (1u << 19)) f |= X64_FEAT_SSE41;
        if (ecx & (1u << 20)) f |= X64_FEAT_SSE42;
        if (ecx & (1u << 25)) f |= X64_FEAT_AES;
        if (max_leaf >= 7u) { // SHA extensions: CPUID.(EAX=7,ECX=0):EBX bit 29, no OS state to check
            uint32_t a7 = 7u, b7 = 0, c7 = 0, d7 = 0;
            __asm__ volatile("cpuid" : "+a"(a7), "=b"(b7), "+c"(c7), "=d"(d7));
            if (b7 & (1u << 29)) f |= X64_FEAT_SHA;
        }
        if (max_leaf >= 7u && (ecx & (1u << 27)) && (ecx & (1u << 28))) {
            uint32_t xcr0_lo = 0, xcr0_hi = 0;
            __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0u));
            if ((xcr0_lo & 6u) == 6u) {
                if (ecx & (1u << 12)) f |= X64_FEAT_FMA;
                if (ecx & (1u << 29)) f |= X64_FEAT_F16C;
                eax = 7u;
                ecx = 0u;
                __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
                if (ebx & (1u << 5)) f |= X64_FEAT_AVX2;
            }
        }
    }
#endif
    __atomic_store_n(&g_x64_host_feats, f, __ATOMIC_RELAXED);
    return f;
}

static inline int x64_host_has_ssse3(void) {
    return (x64_host_features() & X64_FEAT_SSSE3) != 0;
}

static uint32_t g_x64_unaligned_atomic_lock;

static inline void x64_unaligned_atomic_lock(void) {
    uint32_t expected = 0;
    while (!__atomic_compare_exchange_n(&g_x64_unaligned_atomic_lock, &expected, 1u, 1,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        expected = 0;
    }
}

static inline void x64_unaligned_atomic_unlock(void) {
    __atomic_store_n(&g_x64_unaligned_atomic_lock, 0u, __ATOMIC_RELEASE);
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

static void IR_JIT_ABI ir_x64_helper_exit_trap(const IrBlock *b, uint32_t op_idx, void *state, IrExit *exit,
                                               uint64_t *values) {
    ir_jit_exit_trap(b, op_idx, state, exit, values);
}

// Whether the access of a TLB miss is a stack access, which only filling an extent asks: not
// worked out where no extent can be filled.
static inline int x64_miss_is_stack(const IrJitFastCtx *fast, const IrBlock *b, uint32_t op_idx, uint64_t addr) {
    return !ir_jit_no_extent(fast, addr) && ir_jit_op_is_stack(b, op_idx);
}

// What the host already found of the access, when its SIGBUS is what brought it here: IR_FAULT_BUS,
// else 0. The host's permissions are the guest's there (IrBlock.direct), and the kernel looks at
// them first.
static inline int x64_take_bus(IrJitFastCtx *fast) {
    if (__builtin_expect(!fast->host_bus, 1)) return 0;
    fast->host_bus = 0;
    return IR_FAULT_BUS;
}

// 6-argument C slow-path helpers for inline 4 KiB software TLB misses (fit completely in RDI..R9).
static uint64_t IR_JIT_ABI ir_x64_tlb_load_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                                IrJitFastCtx *fast, uint64_t addr, uint32_t op_and_size) {
    uint32_t op_idx = op_and_size & 0xffffffu;
    uint32_t size = op_and_size >> 24;
    int fault = x64_take_bus(fast);
    fast->exit->kind = 0;
    uint64_t val = 0;
    if (!fault) val = ir_jit_tlb_load_slow(mem, fast, addr, size, x64_miss_is_stack(fast, b, op_idx, addr), &fault);
    if (fault != 0) fill_fault(b, &b->ops[op_idx], state, fast->values, fault, addr, 0, fast->exit);
    return val;
}

static int IR_JIT_ABI ir_x64_tlb_store_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                            IrJitFastCtx *fast, uint64_t addr, uint64_t val) {
    uint32_t info = fast->cur_op_info;
    uint32_t op_idx = info & 0xffffffu;
    uint32_t size = info >> 24;
    int fault = x64_take_bus(fast);
    if (!fault) fault = ir_jit_tlb_store_slow(mem, fast, addr, val, size, x64_miss_is_stack(fast, b, op_idx, addr));
    if (fault != 0) {
        fill_fault(b, &b->ops[op_idx], state, fast->values, fault, addr, 1, fast->exit);
        return 1;
    }
    return 0;
}

static int IR_JIT_ABI ir_x64_tlb_v128_load_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                                IrJitFastCtx *fast, uint64_t addr, uint32_t op_idx) {
    const IrOp *op = &b->ops[op_idx];
    int fault = x64_take_bus(fast);
    IrV128 v = {0, 0};
    if (!fault) v = ir_jit_tlb_load_v128_slow(mem, fast, addr, op->aux, x64_miss_is_stack(fast, b, op_idx, addr), &fault);
    if (fault != 0) {
        fill_fault(b, op, state, fast->values, fault, addr, 0, fast->exit);
        return 1;
    }
    fast->values[2u * op_idx] = v.lo;
    fast->values[2u * op_idx + 1u] = v.hi;
    return 0;
}

static int IR_JIT_ABI ir_x64_tlb_v128_store_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                                 IrJitFastCtx *fast, uint64_t addr, uint32_t op_idx) {
    const IrOp *op = &b->ops[op_idx];
    IrV128 v = {fast->values[2u * op->b], fast->values[2u * op->b + 1u]};
    int fault = x64_take_bus(fast);
    if (!fault) fault = ir_jit_tlb_store_v128_slow(mem, fast, addr, v, op->aux, x64_miss_is_stack(fast, b, op_idx, addr));
    if (fault != 0) {
        fill_fault(b, op, state, fast->values, fault, addr, 1, fast->exit);
        return 1;
    }
    return 0;
}

static int IR_JIT_ABI ir_x64_tlb_store_state_miss(const IrBlock *b, void *state, const IrMemory *mem,
                                                  IrJitFastCtx *fast, uint64_t addr, uint32_t op_idx) {
    const IrOp *op = &b->ops[op_idx];
    uint32_t off = ir_state_span_offset(op->imm);
    uint32_t bytes = ir_state_span_bytes(op->imm);
    int fault = x64_take_bus(fast);
    if (!fault) fault = mem_write_slow(mem, fast, addr, (const unsigned char *)state + off, bytes);
    if (fault != 0) {
        fill_fault(b, op, state, fast->values, fault, addr, 1, fast->exit);
        return 1;
    }
    ir_jit_tlb_try_fill_extent(mem, fast, addr, x64_miss_is_stack(fast, b, op_idx, addr));
    return 0;
}

static void IR_JIT_ABI ir_x64_helper_term(const IrBlock *b, void *state, IrExit *exit, uint64_t aux_val) {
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

static int ir_x64_helper_op(const IrBlock *b, uint32_t op_idx, void *state, const IrMemory *mem, IrExit *exit,
                            uint64_t *values, IrJitFastCtx *fast) {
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
#if defined(__x86_64__)
                uint64_t old_lo = exp.lo, old_hi = exp.hi;
                __asm__ __volatile__("lock cmpxchg16b %0"
                                     : "+m"(*(volatile struct { uint64_t lo, hi; } *)direct),
                                       "+a"(old_lo), "+d"(old_hi)
                                     : "b"(rep.lo), "c"(rep.hi)
                                     : "cc", "memory");
                val_set_v128(values, op_idx, (IrV128){old_lo, old_hi});
                return 0;
#endif
            }
            unsigned char buf[16] = {0};
            x64_unaligned_atomic_lock();
            int f = mem_read_slow(mem, fast, a, buf, 16);
            if (f) {
                x64_unaligned_atomic_unlock();
                fill_fault(b, op, state, values, f, a, 0, exit);
                return 1;
            }
            IrV128 old = ir_v128_from(buf);
            if (old.lo == exp.lo && old.hi == exp.hi) {
                ir_v128_bytes(rep, buf);
                f = mem_write_slow(mem, fast, a, buf, 16);
            }
            x64_unaligned_atomic_unlock();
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
        x64_unaligned_atomic_lock();
        int f = mem_read_slow(mem, fast, a, buf, bytes);
        if (f) {
            x64_unaligned_atomic_unlock();
            fill_fault(b, op, state, values, f, a, 0, exit);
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
        f = mem_write_slow(mem, fast, a, buf, bytes);
        x64_unaligned_atomic_unlock();
        if (f) {
            fill_fault(b, op, state, values, f, a, 1, exit);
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
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VCMPGT:
    case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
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
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV:
        val_set_v128(values, op_idx,
                     ir_op_vshiftv((IrOpcode)op->op, 1u << op->aux, val_get_v128(values, op->a),
                                   val_get_v128(values, op->b)));
        return 0;
    case IR_VPACKSS: case IR_VPACKUS:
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

// ---- Linear-scan SSA Register Allocator & Emitter helpers -----------------------------------

enum {
    X64_CALLER_POOL_CAP = 6, // R8, R9, R10, R11, RSI, RDI (RAX, RCX, RDX stay scratch!)
    X64_CALLEE_POOL_CAP = 1, // RBP (in with_fast mode)
    X64_VEC_POOL_CAP = 12,   // XMM4..XMM15 (XMM0..XMM3 stay scratch!)
};

// What the selector does with a scalar value besides giving it a register (56-host-emit.md, "整数指令选择").
//
// The register invariant: an integer value of type i8, i16 or i32 sits in its 64-bit register (and
// in its values[] slot) zero-extended, as ir.h holds it. So ZEXT between integers makes no code:
// the result is its operand (an alias). The one exception is a TRUNC all of whose uses read only
// the low bits of its type (x64_use_bits): it too is an alias of its operand, whose high bits it
// then leaves in place; no use that needs them clear ever sees such a value.
enum {
    X64_DEFER_NONE = 0,
    // A comparison every use of which is a branch, an EXIT_IF or a scalar SELECT's condition: no
    // 0/1 is made; each use makes the flags again right before its Jcc or CMOVcc.
    X64_DEFER_CMP = 1,
    // An AND (X64_DEFER_TEST) or a SUB (X64_DEFER_SUB) of 32 or 64 bits every use of which is such a
    // comparison of it with zero that reads the result's Z or sign alone (x64_zero_cmp): a TEST or a
    // CMP of its operands where the first of them is used, whose flags the others take as they are.
    X64_DEFER_TEST = 2,
    X64_DEFER_SUB = 3,
};

// What the host's flags hold (X64EmitState.hf), while nothing that changes them was emitted since:
// those of `cmp a, b`, or of `add a, b`, at 32 or 64 bits; `res`, when there is one, is the value
// whose Z and sign they are (the difference, the sum, the value compared with zero).
enum { X64_HF_NONE = 0, X64_HF_CMP, X64_HF_ADD };
#define X64_HF_ZERO (UINT32_MAX - 1u) // an operand: the constant 0

enum { X64_RA_INLINE_OPS = 512u, X64_RA_PERSIST_BYTES = 18u * X64_RA_INLINE_OPS + 16u };

typedef struct {
    void *heap_slab;
    int8_t *reg_of;
    int8_t *vreg_of;
    uint8_t *need_mem;
    uint8_t *dead;
    uint8_t *defer;    // X64_DEFER_*
    uint8_t *want_flags; // an ADD or SUB whose own flags a comparison after it can take: no LEA
    uint8_t *gpr_live; // caller-saved pool registers (bit r: caller_regs[r]) whose value lives past the operation
    uint32_t *last_use;
    IrValue *alias;    // the value whose register (or slot, or constant) holds this one: itself but for aliases
    uint16_t *vreg_live_mask;
    uint8_t caller_busy[X64_CALLER_POOL_CAP];
    uint8_t callee_busy[X64_CALLEE_POOL_CAP];
    uint8_t vreg_busy[X64_VEC_POOL_CAP];
    uint8_t caller_regs[X64_CALLER_POOL_CAP];
    uint8_t callee_regs[X64_CALLEE_POOL_CAP];
    IrValue caller_val[X64_CALLER_POOL_CAP];
    IrValue callee_val[X64_CALLEE_POOL_CAP];
    unsigned ncaller;
    unsigned ncallee;
    unsigned vreg_cap;
    _Alignas(8) uint8_t inline_slab[X64_RA_PERSIST_BYTES];
} X64RegAlloc;

static int x64_op_uses_val_helper(const IrOp *op, int with_fast) {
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
    case IR_VADD: case IR_VSUB: case IR_VCMPEQ: case IR_VUNPCKL: case IR_VUNPCKH:
    case IR_VPMADDWD: case IR_VPSADBW:
    case IR_CALL: case IR_CALL_IF: case IR_EXIT_IF:
        return 0;
    case IR_ADD: case IR_SUB: case IR_MUL:
        return ty == IR_V128;
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI:
        return op->aux > 3;
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV:
        return op->aux < 2 || op->aux > 3;
    case IR_VPACKSS: case IR_VPACKUS:
        return op->aux < 1 || op->aux > 2;
    case IR_VCMPGT:
        if (op->aux == 3) return (x64_host_features() & X64_FEAT_SSE42) == 0;
        return op->aux > 3;
    case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
        return op->aux > 2;
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
        return op->aux > 1;
    case IR_VMUL:
        return op->aux != 1 && op->aux != 2;
    case IR_VEXTMUL:
        return (op->aux & 3u) > 1u && ((op->aux & 3u) != 2 || ((op->aux >> 2) & 1u) == 0);
    case IR_VSWIZZLE:
        return !x64_host_has_ssse3();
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

static int x64_op_is_fast_atomic(const IrOp *op, int with_fast, int direct) {
    if (!with_fast || !direct) return 0;
    if (op->op != IR_CMPXCHG && op->op != IR_ATOMIC_RMW) return 0;
    IrType ty = (IrType)op->ty;
    return ty == IR_I8 || ty == IR_I16 || ty == IR_I32 || ty == IR_I64;
}

// Whether the operation's guest access is the inline fast lane with an out-of-line stub
// (emit_x64_mem_stubs): the stub saves the caller-saved registers that live past it around its C
// call, so the access is not a call for the allocator.
static int x64_op_uses_mem_stub(const IrOp *op, int with_fast, int direct) {
    if (!with_fast) return 0;
    if (x64_op_is_fast_atomic(op, with_fast, direct)) return 1;
    if (op->op == IR_LOAD || op->op == IR_STORE) return !x64_op_uses_val_helper(op, with_fast);
    return op->op == IR_STORE_STATE && ir_jit_is_fast_store_state(op, with_fast);
}

static int x64_op_uses_val_helper_ex(const IrOp *op, int with_fast, int direct) {
    if (x64_op_is_fast_atomic(op, with_fast, direct)) return 0;
    return x64_op_uses_val_helper(op, with_fast);
}

static int x64_op_may_call_c(const IrOp *op, int with_fast, int direct) {
    if (op->flags & IR_OP_COLD) return 0;
    if (x64_op_uses_val_helper_ex(op, with_fast, direct)) return 1;
    if (x64_op_uses_mem_stub(op, with_fast, direct)) return 0;
    return op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE ||
           op->op == IR_CALL || op->op == IR_CALL_IF;
}

static int x64_op_may_clobber_vregs(const IrOp *op, int with_fast, int direct) {
    if (op->flags & IR_OP_COLD) return 0;
    if (x64_op_uses_val_helper_ex(op, with_fast, direct)) return 1;
    if (!with_fast && (op->op == IR_LOAD || op->op == IR_STORE)) return 1;
    return op->op == IR_CALL || op->op == IR_CALL_IF;
}

static int x64_is_int_cmp(const IrOp *op) {
    return (op->op == IR_EQ || op->op == IR_NE || op->op == IR_LTU || op->op == IR_LEU || op->op == IR_LTS ||
            op->op == IR_LES || op->op == IR_ADDV || op->op == IR_SUBV) && (IrType)op->sty != IR_V128;
}

// Whether the slot at `off` is one of the guest's flags that hold 0 or 1 (IrGuest.flags_bool): its
// low byte is then all a GET reads and a PUT writes.
static int x64_bool_slot(const IrBlock *block, uint64_t off) {
    const IrGuest *g = block->guest;
    return g && g->flags_bool && off >= g->flags_offset && off < (uint64_t)g->flags_offset + g->flags_size &&
           (off - g->flags_offset) % 4u == 0;
}

// Whether comparison `c` is of a value of 32 or 64 bits with the constant 0 and reads no more than
// the value's Z and sign (EQ, NE, v < 0, 0 <= v): the value, else IR_NONE.
static IrValue x64_zero_cmp(const IrBlock *block, const IrOp *c) {
    IrType sty = (IrType)c->sty;
    if ((sty != IR_I32 && sty != IR_I64) || c->a >= block->nops || c->b >= block->nops) return IR_NONE;
    const IrOp *x = &block->ops[c->a], *y = &block->ops[c->b];
    int x0 = ir_is_plain_const(x) && (x->imm & ir_mask(sty)) == 0, y0 = ir_is_plain_const(y) && (y->imm & ir_mask(sty)) == 0;
    if (y0 && !x0 && (c->op == IR_EQ || c->op == IR_NE || c->op == IR_LTS)) return c->a;
    if (x0 && !y0 && (c->op == IR_EQ || c->op == IR_NE || c->op == IR_LES)) return c->b;
    return IR_NONE;
}

// How many low bits of its operand k the code this file makes for hot operation `u` reads: 64 when
// it reads the whole register (or its values[] slot through a C helper). A value all of whose uses
// read no more than its type's bits need not have the bits above them clear.
static unsigned x64_use_bits(const IrOp *u, int k, int with_fast) {
    IrType ty = (IrType)u->ty, sty = (IrType)u->sty;
    if (x64_op_uses_val_helper(u, with_fast)) return 64;
    switch (u->op) {
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
    case IR_NOT: case IR_NEG:
        return ty == IR_V128 ? 64 : ir_bits(ty);
    case IR_SHL:
        return k == 1 ? 8 : ir_bits(ty);
    case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
        return k == 1 ? 8 : ty == IR_I32 ? 32 : 64;
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LEU:
        return sty == IR_I32 ? 32 : 64;
    case IR_LTS: case IR_LES:
        return sty == IR_V128 ? 64 : ir_bits(sty);
    case IR_ADDV: case IR_SUBV:
        return sty == IR_I32 ? 32 : 64;
    case IR_SELECT:
        if (ty == IR_V128) return 64;
        return (k == 0 || ty == IR_I32) ? 32 : 64;
    case IR_TRUNC:
        return (sty == IR_V128 || ty == IR_V128) ? 64 : ir_bits(ty);
    case IR_SEXT:
        return ir_bits(sty);
    case IR_PUT:
        return sty == IR_V128 ? 64 : ir_bits(sty);
    case IR_STORE:
        return (k == 1 && sty != IR_V128) ? ir_bits(sty) : 64;
    case IR_EXIT_IF:
        return 32;
    default:
        return 64;
    }
}

// Whether hot operation `u` takes a deferred comparison as its operand k (X64_DEFER_CMP): one that
// branches or moves on it, or a PUT of it to a flag's slot (a SETcc to the slot's byte).
static int x64_use_takes_flags(const IrBlock *block, const IrOp *u, int k) {
    if (k != 0) return 0;
    if (u->op == IR_PUT) return (IrType)u->sty == IR_I32 && x64_bool_slot(block, u->imm);
    return u->op == IR_EXIT_IF || (u->op == IR_SELECT && (IrType)u->ty != IR_V128);
}

enum { X64_VAL_WIDE = 1, X64_VAL_NO_FLAGS = 2 };

static void x64_ra_use(X64RegAlloc *ra, const IrBlock *block, IrValue v, uint32_t at) {
    if (v >= block->nops) return;
    IrValue r = ra->alias[v];
    if (ra->defer[r] != X64_DEFER_NONE) { // its operands are read where it is used
        x64_ra_use(ra, block, block->ops[r].a, at);
        x64_ra_use(ra, block, block->ops[r].b, at);
        return;
    }
    if (at > ra->last_use[r]) ra->last_use[r] = at;
}

// Fold `IR_ADD(base, const)` / `IR_SUB(base, const)` with small signed displacement into
// x86-64 `[base + disp32]` for Direct-MMU standalone loads/stores (`|disp| <= 4096` guarantees
// `base < 512 GiB` cannot wrap into host user space >= 0x7f...).
static int x64_direct_fold_addr(const IrBlock *block, uint32_t addr_v,
                                uint32_t *out_base, int32_t *out_disp) {
    if (addr_v >= block->nops) return 0;
    const IrOp *a = &block->ops[addr_v];
    if ((a->flags & IR_OP_COLD) || (a->op != IR_ADD && a->op != IR_SUB) || (IrType)a->ty != IR_I64 ||
        a->a >= addr_v || a->b >= addr_v)
        return 0;
    const IrOp *base = &block->ops[a->a];
    const IrOp *c = &block->ops[a->b];
    if ((base->flags & IR_OP_COLD) || c->op != IR_CONST) return 0;
    int64_t d = (int64_t)c->imm;
    if (a->op == IR_SUB) {
        if (d == INT64_MIN) return 0;
        d = -d;
    }
    if (d < -4096 || d > 4096) return 0;
    *out_base = a->a;
    *out_disp = (int32_t)d;
    return 1;
}

// A direct standalone load/store whose address `op->a` can be folded into `[base + disp]`.
static int x64_is_direct_standalone_mem(const IrBlock *block, const IrJitMemEnv *env, int with_fast, uint32_t i) {
    if (!with_fast || !block->direct || !env || env[i].role != IR_JIT_ENV_STANDALONE) return 0;
    const IrOp *op = &block->ops[i];
    if (op->flags & IR_OP_COLD) return 0;
    if ((op->op == IR_LOAD || op->op == IR_STORE) && !(op->aux & IR_MEM_ALIGNED)) return 1;
    if (op->op == IR_STORE_STATE && (op->imm == 16u || op->imm == 32u)) return 1;
    return 0;
}

static int x64_ra_init(X64RegAlloc *ra, const IrBlock *block, int with_fast, unsigned nvpinned,
                       unsigned npinned, const uint16_t *pin_off, const uint8_t *pin_reg,
                       int has_self_loop, const IrJitMemEnv *env) {
    memset(ra, 0, offsetof(X64RegAlloc, inline_slab));
    uint32_t n = block->nops;
    size_t alloc_n = n ? n : 1u;
    // Pack all 10 persistent RA arrays into a single contiguous slab (inline for <= 512 ops, 1 calloc otherwise).
    size_t off_alias = alloc_n * sizeof(uint32_t);
    size_t off_vmask = off_alias + alloc_n * sizeof(IrValue);
    size_t off_bytes = off_vmask + alloc_n * sizeof(uint16_t);
    size_t persist_sz = off_bytes + 7u * alloc_n;
    uint8_t *pslab = NULL;
    if (alloc_n <= X64_RA_INLINE_OPS && persist_sz <= sizeof(ra->inline_slab)) {
        pslab = ra->inline_slab;
        memset(pslab, 0, persist_sz);
    } else {
        pslab = (uint8_t *)calloc(1, persist_sz);
        if (!pslab) return -1;
        ra->heap_slab = pslab;
    }
    ra->last_use = (uint32_t *)pslab;
    ra->alias = (IrValue *)(pslab + off_alias);
    ra->vreg_live_mask = (uint16_t *)(pslab + off_vmask);
    ra->reg_of = (int8_t *)(pslab + off_bytes);
    ra->vreg_of = (int8_t *)(pslab + off_bytes + alloc_n);
    ra->need_mem = pslab + off_bytes + 2u * alloc_n;
    ra->dead = pslab + off_bytes + 3u * alloc_n;
    ra->defer = pslab + off_bytes + 4u * alloc_n;
    ra->want_flags = pslab + off_bytes + 5u * alloc_n;
    ra->gpr_live = pslab + off_bytes + 6u * alloc_n;

    // Pack all 5 temporary RA arrays into a single stack/heap slab.
    _Alignas(8) uint8_t tmp_inline[18u * X64_RA_INLINE_OPS + 32u];
    size_t pfx_n = alloc_n + 2u;
    size_t off_vpfx = pfx_n * sizeof(uint32_t);
    size_t off_nuses = off_vpfx + pfx_n * sizeof(uint32_t);
    size_t off_zuses = off_nuses + alloc_n * sizeof(uint32_t);
    size_t off_vflags = off_zuses + alloc_n * sizeof(uint32_t);
    size_t tmp_sz = off_vflags + alloc_n;
    uint8_t *tslab = NULL;
    void *tmp_heap = NULL;
    if (alloc_n <= X64_RA_INLINE_OPS && tmp_sz <= sizeof(tmp_inline)) {
        tslab = tmp_inline;
        memset(tslab, 0, tmp_sz);
    } else {
        tslab = (uint8_t *)calloc(1, tmp_sz);
        if (!tslab) {
            free(ra->heap_slab);
            memset(ra, 0, offsetof(X64RegAlloc, inline_slab));
            return -1;
        }
        tmp_heap = tslab;
    }
    uint32_t *call_pfx = (uint32_t *)tslab;
    uint32_t *vcall_pfx = (uint32_t *)(tslab + off_vpfx);
    uint32_t *nuses = (uint32_t *)(tslab + off_nuses); // uses, the cold ones too
    uint32_t *zuses = (uint32_t *)(tslab + off_zuses); // uses by a deferred x64_zero_cmp
    uint8_t *vflags = tslab + off_vflags;              // X64_VAL_*
    memset(ra->reg_of, -1, alloc_n);
    memset(ra->vreg_of, -1, alloc_n);
    for (uint32_t i = 0; i < n; ++i) ra->alias[i] = i;
    ir_jit_mark_dead_ops(block, env, ra->dead);

    ra->caller_regs[0] = X64_R8;
    ra->caller_regs[1] = X64_R9;
    ra->caller_regs[2] = X64_R10;
    ra->caller_regs[3] = X64_R11;
    ra->caller_regs[4] = X64_RSI;
    ra->caller_regs[5] = X64_RDI;
    ra->ncaller = 6;
    ra->vreg_cap = nvpinned ? 4u : X64_VEC_POOL_CAP;
    if (with_fast && !has_self_loop) {
        ra->callee_regs[0] = X64_RBP;
        ra->ncallee = 1;
    } else {
        ra->ncallee = 0;
    }
    for (unsigned r = 0; r < X64_CALLER_POOL_CAP; ++r) ra->caller_val[r] = IR_NONE;
    for (unsigned r = 0; r < X64_CALLEE_POOL_CAP; ++r) ra->callee_val[r] = IR_NONE;

    // 1. How each value is used: by something that reads more than its type's bits (X64_VAL_WIDE),
    //    by something that cannot take flags for it (X64_VAL_NO_FLAGS).
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        IrValue args[3] = {op->a, op->b, op->c};
        int cold = (op->flags & IR_OP_COLD) != 0;
        if (!cold && ra->dead[i]) continue;
        int skip_a = (!cold && env && env[i].role == IR_JIT_ENV_FOLLOWER &&
                      (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE));
        for (int k = 0; k < 3; ++k) {
            IrValue u = args[k];
            if (u >= n || (k == 0 && skip_a)) continue;
            ++nuses[u];
            if (cold) {
                vflags[u] |= X64_VAL_WIDE | X64_VAL_NO_FLAGS;
                continue;
            }
            if (x64_use_bits(op, k, with_fast) > ir_bits((IrType)block->ops[u].ty)) vflags[u] |= X64_VAL_WIDE;
            if (!x64_use_takes_flags(block, op, k)) vflags[u] |= X64_VAL_NO_FLAGS;
        }
    }
    if (block->term.kind == IR_TERM_BRANCH && block->term.cond < n) {
        ++nuses[block->term.cond];
        if (ir_bits((IrType)block->ops[block->term.cond].ty) < 32) vflags[block->term.cond] |= X64_VAL_WIDE;
    } else if (block->term.kind == IR_TERM_JUMP_IND && block->term.target < n) {
        ++nuses[block->term.target];
        vflags[block->term.target] |= X64_VAL_WIDE | X64_VAL_NO_FLAGS;
    }

    // 2. Aliases and deferred comparisons (an operation's operands come before it).
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
        if ((op->flags & IR_OP_COLD) || ra->dead[i] || op->a >= i) continue;
        if (op->op == IR_ZEXT && ty != IR_V128 && sty != IR_V128 && ty != IR_VOID) {
            ra->alias[i] = ra->alias[op->a];
        } else if (op->op == IR_TRUNC && ty != IR_V128 && sty != IR_V128 && ty != IR_VOID &&
                   !(vflags[i] & X64_VAL_WIDE) && !(block->ops[op->a].flags & IR_OP_COLD)) {
            ra->alias[i] = ra->alias[op->a];
        } else if (x64_is_int_cmp(op) && nuses[i] != 0 && !(vflags[i] & X64_VAL_NO_FLAGS)) {
            ra->defer[i] = X64_DEFER_CMP;
            IrValue z = x64_zero_cmp(block, op);
            if (z != IR_NONE) ++zuses[z];
        }
        if (x64_is_int_cmp(op) && (sty == IR_I32 || sty == IR_I64)) {
            // The flags of the ADD or SUB that made an operand serve: its Z and sign, an ADD's carry.
            IrValue z = x64_zero_cmp(block, op);
            if (z != IR_NONE) ra->want_flags[z] = 1;
            if (op->op == IR_LTU && block->ops[op->a].op == IR_ADD) ra->want_flags[op->a] = 1;
            if (op->op == IR_LEU && op->b < i && block->ops[op->b].op == IR_ADD) ra->want_flags[op->b] = 1;
        }
    }
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        IrType ty = (IrType)op->ty;
        if ((op->flags & IR_OP_COLD) || ra->dead[i] || ra->alias[i] != i || (ty != IR_I32 && ty != IR_I64)) continue;
        if (nuses[i] == 0 || nuses[i] != zuses[i]) continue;
        if (op->op == IR_AND) ra->defer[i] = X64_DEFER_TEST;
        else if (op->op == IR_SUB) ra->defer[i] = X64_DEFER_SUB;
    }
    // 2b. Direct-MMU addressing fusion: single-use `IR_ADD`/`IR_SUB(base, small_const)` feeding a
    //     standalone direct load/store is folded directly into x86-64 `[base + disp32]`.
    if (with_fast && block->direct && env) {
        for (uint32_t i = 0; i < n; ++i) {
            if (ra->dead[i] || !x64_is_direct_standalone_mem(block, env, with_fast, i)) continue;
            uint32_t addr_v = block->ops[i].a;
            uint32_t base_v = 0;
            int32_t disp = 0;
            if (addr_v < i && nuses[addr_v] == 1u && !ra->dead[addr_v] &&
                x64_direct_fold_addr(block, addr_v, &base_v, &disp)) {
                ra->dead[addr_v] = 1;
            }
        }
    }
    (void)zuses;
    (void)nuses;
    (void)vflags;

    // 3. Where each value is last read, and which values a C helper reads from values[].
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        IrValue args[3] = {op->a, op->b, op->c};
        if (op->flags & IR_OP_COLD) {
            for (int k = 0; k < 3; ++k) {
                IrValue u = args[k];
                if (u < n && !(block->ops[u].flags & IR_OP_COLD) && block->ops[u].op != IR_CONST) {
                    ra->need_mem[u] = 1;
                }
            }
            call_pfx[i + 1u] = call_pfx[i];
            vcall_pfx[i + 1u] = vcall_pfx[i];
            continue;
        }
        if (ra->dead[i]) {
            call_pfx[i + 1u] = call_pfx[i];
            vcall_pfx[i + 1u] = vcall_pfx[i];
            continue;
        }
        if (ra->alias[i] != i) {
            // Its operand is read here when the alias has a slot of its own to fill (need_mem).
            x64_ra_use(ra, block, op->a, i);
        } else if (ra->defer[i] == X64_DEFER_NONE) {
            int uses_h = x64_op_uses_val_helper_ex(op, with_fast, block->direct);
            int skip_a = (env && env[i].role == IR_JIT_ENV_FOLLOWER &&
                          (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE));
            if (!skip_a && x64_is_direct_standalone_mem(block, env, with_fast, i) &&
                op->a < n && ra->dead[op->a]) {
                uint32_t base_v = 0;
                int32_t disp = 0;
                if (x64_direct_fold_addr(block, op->a, &base_v, &disp)) args[0] = base_v;
            }
            for (int k = 0; k < 3; ++k) {
                if (k == 0 && skip_a) continue;
                IrValue u = args[k];
                if (u < n) {
                    x64_ra_use(ra, block, u, i);
                    if (uses_h) ra->need_mem[u] = 1;
                }
            }
        }
        call_pfx[i + 1u] = call_pfx[i] + (uint32_t)x64_op_may_call_c(op, with_fast, block->direct);
        vcall_pfx[i + 1u] = vcall_pfx[i] + (uint32_t)x64_op_may_clobber_vregs(op, with_fast, block->direct);
    }
    call_pfx[n + 1u] = call_pfx[n];
    vcall_pfx[n + 1u] = vcall_pfx[n];
    if (block->term.kind == IR_TERM_BRANCH) {
        x64_ra_use(ra, block, block->term.cond, n);
    } else if (block->term.kind == IR_TERM_JUMP_IND) {
        x64_ra_use(ra, block, block->term.target, n);
    }

    // 4. Registers, in order. A value whose last use is the operation gives its register up before
    //    the operation's result takes one, so a result can take its operand's (two-address code
    //    without a move); every case of the emitter reads its operands before it writes its result.
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &block->ops[i];
        if ((op->flags & IR_OP_COLD) || ra->dead[i]) continue;
        uint16_t vmask = 0;
        for (unsigned r = 0; r < ra->vreg_cap; ++r) {
            if (ra->vreg_busy[r]) vmask |= (uint16_t)(1u << r);
        }
        ra->vreg_live_mask[i] = vmask;

        int freed[3] = {-1, -1, -1};
        IrValue args[3] = {op->a, op->b, op->c};
        if (x64_is_direct_standalone_mem(block, env, with_fast, i) && op->a < n && ra->dead[op->a]) {
            uint32_t base_v = 0;
            int32_t disp = 0;
            if (x64_direct_fold_addr(block, op->a, &base_v, &disp)) args[0] = base_v;
        }
        for (unsigned r = 0; r < ra->ncaller; ++r) {
            IrValue v = ra->caller_val[r];
            if (!ra->caller_busy[r] || ra->last_use[v] > i) continue;
            ra->caller_busy[r] = 0;
            for (int k = 0; k < 3; ++k)
                if (args[k] < n && ra->alias[args[k]] == v) freed[k] = (int)ra->caller_regs[r];
        }
        for (unsigned r = 0; r < ra->ncallee; ++r) {
            IrValue v = ra->callee_val[r];
            if (!ra->callee_busy[r] || ra->last_use[v] > i) continue;
            ra->callee_busy[r] = 0;
            for (int k = 0; k < 3; ++k)
                if (args[k] < n && ra->alias[args[k]] == v) freed[k] = (int)ra->callee_regs[r];
        }
        uint8_t gmask = 0;
        for (unsigned r = 0; r < ra->ncaller; ++r) {
            if (ra->caller_busy[r]) gmask |= (uint8_t)(1u << r);
        }
        ra->gpr_live[i] = gmask;

        IrType ty = (IrType)op->ty;
        if (ty == IR_V128 && !x64_op_uses_val_helper_ex(op, with_fast, block->direct) && ra->last_use[i] > i) {
            uint32_t lu = ra->last_use[i];
            if (vcall_pfx[lu + 1u] == vcall_pfx[i + 1u]) {
                for (unsigned r = 0; r < ra->vreg_cap; ++r) {
                    if (!ra->vreg_busy[r]) {
                        ra->vreg_busy[r] = 1;
                        ra->vreg_of[i] = (int8_t)(4u + r);
                        break;
                    }
                }
            }
        } else if (ty != IR_VOID && ty != IR_V128 && op->op != IR_CONST && ra->alias[i] == i &&
                   ra->defer[i] == X64_DEFER_NONE &&
                   !x64_op_uses_val_helper_ex(op, with_fast, block->direct) && ra->last_use[i] > i) {
            uint32_t lu = ra->last_use[i];
            int no_calls = (call_pfx[lu + 1u] == call_pfx[i + 1u]);
            int picked = -1;
            // Zero-copy direct use of a cross-block pinned guest GPR (R12/R13) when unmodified
            // across [i+1, lu]. R12/R13 are outside the pool so no downstream op can overwrite them.
            if (op->op == IR_GET && ty == IR_I64 && npinned > 0) {
                for (unsigned p = 0; p < npinned; ++p) {
                    if (op->imm == pin_off[p]) {
                        int safe = 1;
                        uint32_t end = lu < n ? lu : (n - 1u);
                        for (uint32_t k = i + 1u; k <= end; ++k) {
                            const IrOp *ko = &block->ops[k];
                            if ((ko->flags & IR_OP_COLD) || ra->dead[k]) continue;
                            if (ko->op == IR_PUT) {
                                if (ko->imm < (uint64_t)pin_off[p] + 8u &&
                                    ko->imm + ir_type_bytes((IrType)ko->sty) > (uint64_t)pin_off[p]) {
                                    if (k < lu) {
                                        safe = 0;
                                        break;
                                    }
                                }
                            } else if (ko->op == IR_CALL || ko->op == IR_CALL_IF) {
                                safe = 0;
                                break;
                            }
                        }
                        if (safe) picked = (int)pin_reg[p];
                        break;
                    }
                }
            }
            if (picked < 0) {
                // The register of an operand that ends here first: the first operand's, then the others'
                // (SELECT: one of the two values').
                int order[3] = {0, 1, 2};
                if (op->op == IR_SELECT) {
                    order[0] = 1;
                    order[1] = 2;
                    order[2] = 0;
                }
                for (int q = 0; q < 3 && picked < 0; ++q) {
                    int want = freed[order[q]];
                    if (want < 0) continue;
                    for (unsigned r = 0; r < ra->ncaller; ++r) {
                        if (no_calls && !ra->caller_busy[r] && (int)ra->caller_regs[r] == want) {
                            ra->caller_busy[r] = 1;
                            ra->caller_val[r] = i;
                            picked = want;
                        }
                    }
                    for (unsigned r = 0; r < ra->ncallee; ++r) {
                        if (picked < 0 && !ra->callee_busy[r] && (int)ra->callee_regs[r] == want) {
                            ra->callee_busy[r] = 1;
                            ra->callee_val[r] = i;
                            picked = want;
                        }
                    }
                }
                if (picked < 0 && no_calls) {
                    for (unsigned r = 0; r < ra->ncaller; ++r) {
                        if (!ra->caller_busy[r]) {
                            ra->caller_busy[r] = 1;
                            ra->caller_val[r] = i;
                            picked = (int)ra->caller_regs[r];
                            break;
                        }
                    }
                }
                if (picked < 0) {
                    for (unsigned r = 0; r < ra->ncallee; ++r) {
                        if (!ra->callee_busy[r]) {
                            ra->callee_busy[r] = 1;
                            ra->callee_val[r] = i;
                            picked = (int)ra->callee_regs[r];
                            break;
                        }
                    }
                }
            }
            ra->reg_of[i] = (int8_t)picked;
        }
        int skip_a = (env && env[i].role == IR_JIT_ENV_FOLLOWER &&
                      (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE));
        for (int k = 0; k < 3; ++k) {
            if (k == 0 && skip_a) continue;
            IrValue u = args[k];
            if (u < i && ra->last_use[u] == i && ra->vreg_of[u] >= 4) {
                ra->vreg_busy[(unsigned)ra->vreg_of[u] - 4u] = 0;
            }
        }
    }

    free(tmp_heap);
    return 0;
}

static void x64_ra_destroy(X64RegAlloc *ra) {
    free(ra->heap_slab);
    ra->heap_slab = NULL;
}

typedef struct {
    uint32_t op_idx;
    uint8_t is_store;
    uint8_t is_v128;
    uint8_t is_store_state;
    uint8_t is_atomic;
    uint8_t state_bytes;
    uint8_t is_aligned;
    uint8_t sz;
    uint8_t has_entry2;
    uint32_t state_off;
    IrJitMemEnv env;
    X64Fixup f_entry;
    X64Fixup f_entry2;
    size_t resume_pos;
    // IrBlock.direct (emit_x64_direct_op): the accesses that a host fault takes to the stub without
    // a range check before them.
    uint8_t direct, nmarks;
    uint8_t direct_has_base, direct_skip_check;
    uint32_t direct_base; // base SSA value when direct_has_base is set
    int32_t direct_off;   // from the leader's address, or folded displacement from direct_base
    X64Fixup marks[2];
} X64MemStub;

typedef struct {
    X64Buf buf;
    X64Fixup *exits;
    size_t exit_len;
    size_t exit_cap;
    X64Fixup *no_spill_exits;
    size_t no_spill_len;
    size_t no_spill_cap;
    X64MemStub *stubs;
    size_t stub_len;
    size_t stub_cap;
    X64Fixup exits_inline[16];
    X64Fixup no_spill_inline[8];
    X64MemStub stubs_inline[16];
    int oom;
    const IrBlock *block;
    X64RegAlloc ra;
    IrJitMemEnv *env;
    uint16_t pin_off[2];
    uint8_t pin_reg[2];
    unsigned npinned;
    uint16_t vpin_off[8];
    uint8_t vpin_reg[8];
    unsigned nvpinned;
    int with_fast;
    int has_self_loop;
    int track_relocs;
    // The code runs the block wherever it is entered (IrBlock.relocatable, ir_block_movable): its
    // guest addresses are computed from the guest's PC at entry, not written in it as constants.
    int movable;
    struct {
        size_t pos;      // where the code was when they were last known to hold
        uint8_t kind, w; // X64_HF_*; 1: 64 bits
        IrValue a, b, res;
    } hf;
    // IrBlock.direct: the last envelope leader's offset in its envelope, and where the code ends that
    // leaves in RAX what the leader left at [RSP] (0: nowhere).
    int32_t direct_lead;
    size_t direct_rax;
    // SSA values already proven `< (1ULL << IR_DIRECT_BITS)` (or non-canonical TBI) in this block.
    uint32_t direct_checked[8];
    uint8_t direct_checked_n;
    IrJitReloc *relocs;
    size_t nrelocs;
    size_t max_relocs;
} X64EmitState;

// Puts the block's guest address `addr` (a target, a return address, an IR_CONST_PC constant) in
// `dst`: a constant, or in movable code the address the block was entered at plus addr's distance
// from its pc. The guest's PC holds that address until the block leaves (IrGuest.pc_offset), so in
// movable code this comes before an exit writes the PC.
static void emit_x64_guest_addr(X64EmitState *st, unsigned dst, uint64_t addr) {
    X64Buf *b = &st->buf;
    if (!st->movable) {
        x64_mov_ri64(b, dst, addr);
        return;
    }
    const int32_t pc_off = (int32_t)st->block->guest->pc_offset;
    int64_t d = (int64_t)(addr - st->block->pc);
    if (d < INT32_MIN || d > INT32_MAX) { // where the block goes on, never a constant (ir_block_movable)
        x64_mov_ri64(b, dst, (uint64_t)d);
        x64_alu_rm(b, 0x03u, 1, dst, RX_STATE, pc_off); // add dst, [pc]
        return;
    }
    x64_load_disp(b, 3, dst, RX_STATE, pc_off);
    if (d != 0) x64_lea(b, 1, dst, dst, (int32_t)d); // LEA: the flags stay (emit_load_val_ex)
}

// `dst` = the address of the chain entry of the guest address in `pc_reg` (ir_jit_chain_index),
// computed where the code runs.
static void emit_x64_chain_entry(X64Buf *b, unsigned dst, unsigned pc_reg) {
    x64_mov_rr(b, 1, dst, pc_reg);
    x64_shr_imm(b, 1, dst, IR_JIT_CHAIN_BITS);
    x64_xor_rr(b, 1, dst, pc_reg);
    x64_and_ri(b, 0, dst, (int32_t)(IR_JIT_CHAIN_SIZE - 1u));
    x64_shl_imm(b, 1, dst, 4);
    x64_add_rr(b, 1, dst, RX_FAST);
}

static void emit_x64_ptr(X64EmitState *e, unsigned dst, uint64_t val, uint32_t reloc_kind) {
    if (!e->track_relocs) {
        x64_mov_ri64(&e->buf, dst, val);
        return;
    }
    if (e->nrelocs >= e->max_relocs) {
        e->oom = 1;
        return;
    }
    x64_rex(&e->buf, 1, 0, 0, dst, 0);
    x64_u8(&e->buf, (uint8_t)(0xb8u | (dst & 7u)));
    uint32_t byte_off = (uint32_t)x64_pos(&e->buf);
    e->relocs[e->nrelocs++] = (IrJitReloc){.code_off = byte_off, .kind = reloc_kind};
    x64_u64(&e->buf, val);
}

static void push_exit(X64EmitState *e, X64Fixup fx) {
    if (e->oom) return;
    if (e->exit_len == e->exit_cap) {
        size_t nc = e->exit_cap ? e->exit_cap * 2 : 32;
        X64Fixup *p = e->exits == e->exits_inline ? (X64Fixup *)malloc(nc * sizeof(*p))
                                                  : (X64Fixup *)realloc(e->exits, nc * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        if (e->exits == e->exits_inline && e->exit_len) memcpy(p, e->exits_inline, e->exit_len * sizeof(*p));
        e->exits = p;
        e->exit_cap = nc;
    }
    e->exits[e->exit_len++] = fx;
}

static void push_exit_no_spill(X64EmitState *e, X64Fixup fx) {
    if (e->oom) return;
    if (e->no_spill_len == e->no_spill_cap) {
        size_t nc = e->no_spill_cap ? e->no_spill_cap * 2 : 16;
        X64Fixup *p = e->no_spill_exits == e->no_spill_inline
                          ? (X64Fixup *)malloc(nc * sizeof(*p))
                          : (X64Fixup *)realloc(e->no_spill_exits, nc * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        if (e->no_spill_exits == e->no_spill_inline && e->no_spill_len)
            memcpy(p, e->no_spill_inline, e->no_spill_len * sizeof(*p));
        e->no_spill_exits = p;
        e->no_spill_cap = nc;
    }
    e->no_spill_exits[e->no_spill_len++] = fx;
}

static void push_mem_stub(X64EmitState *e, X64MemStub stub) {
    if (e->oom) return;
    if (e->stub_len == e->stub_cap) {
        size_t nc = e->stub_cap ? e->stub_cap * 2 : 16;
        X64MemStub *p = e->stubs == e->stubs_inline ? (X64MemStub *)malloc(nc * sizeof(*p))
                                                    : (X64MemStub *)realloc(e->stubs, nc * sizeof(*p));
        if (!p) {
            e->oom = 1;
            return;
        }
        if (e->stubs == e->stubs_inline && e->stub_len) memcpy(p, e->stubs_inline, e->stub_len * sizeof(*p));
        e->stubs = p;
        e->stub_cap = nc;
    }
    e->stubs[e->stub_len++] = stub;
}

static void emit_x64_vpins_load(X64EmitState *e) {
    for (unsigned p = 0; p < e->npinned && p < 2u; ++p)
        x64_load_disp(&e->buf, 3, e->pin_reg[p], RX_STATE, (int32_t)e->pin_off[p]);
    for (unsigned p = 0; p < e->nvpinned && p < 8u; ++p)
        x64_movdqu_load_disp(&e->buf, e->vpin_reg[p], RX_STATE, (int32_t)e->vpin_off[p]);
}

static void emit_x64_vpins_spill(X64EmitState *e) {
    for (unsigned p = 0; p < e->npinned && p < 2u; ++p)
        x64_store_disp(&e->buf, 3, RX_STATE, (int32_t)e->pin_off[p], e->pin_reg[p]);
    for (unsigned p = 0; p < e->nvpinned && p < 8u; ++p)
        x64_movdqu_store_disp(&e->buf, RX_STATE, (int32_t)e->vpin_off[p], e->vpin_reg[p]);
}

// The pinned registers that hold some of the state's [off, off + bytes), and only those: to the
// state, and from it.
static void emit_x64_vpins_spill_span(X64EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->npinned && p < 2u; ++p)
        if (off < e->pin_off[p] + 8u && off + bytes > e->pin_off[p])
            x64_store_disp(&e->buf, 3, RX_STATE, (int32_t)e->pin_off[p], e->pin_reg[p]);
    for (unsigned p = 0; p < e->nvpinned && p < 8u; ++p)
        if (off < e->vpin_off[p] + 16u && off + bytes > e->vpin_off[p])
            x64_movdqu_store_disp(&e->buf, RX_STATE, (int32_t)e->vpin_off[p], e->vpin_reg[p]);
}

static void emit_x64_vpins_load_span(X64EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->npinned && p < 2u; ++p)
        if (off < e->pin_off[p] + 8u && off + bytes > e->pin_off[p])
            x64_load_disp(&e->buf, 3, e->pin_reg[p], RX_STATE, (int32_t)e->pin_off[p]);
    for (unsigned p = 0; p < e->nvpinned && p < 8u; ++p)
        if (off < e->vpin_off[p] + 16u && off + bytes > e->vpin_off[p])
            x64_movdqu_load_disp(&e->buf, e->vpin_reg[p], RX_STATE, (int32_t)e->vpin_off[p]);
}

static int find_exact_pin(const X64EmitState *e, uint64_t off) {
    for (unsigned p = 0; p < e->npinned && p < 2u; ++p) {
        if (off == e->pin_off[p]) return (int)p;
    }
    return -1;
}

static int find_exact_vpin(const X64EmitState *e, uint64_t off) {
    for (unsigned p = 0; p < e->nvpinned && p < 8u; ++p) {
        if (off == e->vpin_off[p]) return (int)p;
    }
    return -1;
}

static int has_any_vpin_overlap(const X64EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->npinned && p < 2u; ++p) {
        uint64_t base = e->pin_off[p];
        if (off < base + 8u && off + bytes > base) return 1;
    }
    for (unsigned p = 0; p < e->nvpinned && p < 8u; ++p) {
        uint64_t base = e->vpin_off[p];
        if (off < base + 16u && off + bytes > base) return 1;
    }
    return 0;
}

static void emit_load_mem(X64EmitState *e, unsigned dst) {
    if (e->npinned) x64_load_disp(&e->buf, 3, dst, RX_FAST, (int32_t)offsetof(IrJitFastCtx, mem));
    else x64_mov_rr(&e->buf, 1, dst, RX_MEM);
}

static void emit_load_exit(X64EmitState *e, unsigned dst) {
    if (e->npinned) x64_load_disp(&e->buf, 3, dst, RX_FAST, (int32_t)offsetof(IrJitFastCtx, exit));
    else x64_mov_rr(&e->buf, 1, dst, RX_EXIT);
}

static int has_partial_vpin_overlap(const X64EmitState *e, uint64_t off, unsigned bytes) {
    for (unsigned p = 0; p < e->nvpinned; ++p) {
        uint64_t base = e->vpin_off[p];
        if (off < base + 16u && off + bytes > base) {
            if (bytes == 16u && off == base) continue;
            return 1;
        }
    }
    return 0;
}

static void emit_raw_store_val(X64Buf *b, unsigned reg, IrValue v) {
    x64_store_disp(b, 3, RX_VALS, (int32_t)(v * 16u), reg);
}

// The value's bits into `reg`. With keep_flags no instruction of it changes the host's flags.
static void emit_load_val_ex(X64EmitState *st, unsigned reg, IrValue v, int keep_flags) {
    X64Buf *b = &st->buf;
    if (v == IR_NONE || v >= st->block->nops) {
        if (keep_flags) x64_mov_ri64_keep_flags(b, reg, 0);
        else x64_mov_ri32(b, reg, 0);
        return;
    }
    v = st->ra.alias[v];
    const IrOp *def = &st->block->ops[v];
    if (st->ra.defer[v] != X64_DEFER_NONE) { // no 0/1 was made of it: the block is not emitted
        st->oom = 1;
        return;
    }
    if (ir_is_const_pc(def)) {
        emit_x64_guest_addr(st, reg, def->imm);
        return;
    }
    if (def->op == IR_CONST) {
        if (keep_flags) x64_mov_ri64_keep_flags(b, reg, def->imm & ir_mask((IrType)def->ty));
        else x64_mov_ri64(b, reg, def->imm & ir_mask((IrType)def->ty));
        return;
    }
    if (st->ra.reg_of[v] >= 0) {
        unsigned hr = (unsigned)st->ra.reg_of[v];
        if (hr != reg) x64_mov_rr(b, 1, reg, hr);
        return;
    }
    x64_load_disp(b, 3, reg, RX_VALS, (int32_t)(v * 16u));
}

static void emit_load_val_st(X64EmitState *st, unsigned reg, IrValue v) {
    emit_load_val_ex(st, reg, v, 0);
}

static void emit_store_val_st(X64EmitState *st, unsigned reg, IrValue v) {
    X64Buf *b = &st->buf;
    int hr = st->ra.reg_of[v];
    if (hr >= 0) {
        if ((unsigned)hr != reg) x64_mov_rr(b, 1, (unsigned)hr, reg);
        if (st->ra.need_mem[v]) emit_raw_store_val(b, (unsigned)hr, v);
        return;
    }
    if (st->ra.last_use[v] > v || st->ra.need_mem[v]) {
        emit_raw_store_val(b, reg, v);
    }
}

static unsigned type_size_log2(IrType ty) {
    return ty == IR_I8 ? 0u : ty == IR_I16 ? 1u : ty == IR_I32 ? 2u : 3u;
}

static void emit_mask_int(X64Buf *b, IrType ty, unsigned reg) {
    if (ty == IR_I8) x64_movzx8(b, reg, reg);
    else if (ty == IR_I16) x64_movzx16(b, reg, reg);
    else if (ty == IR_I32) x64_mov_rr(b, 0, reg, reg);
}

// ---- Integer instruction selection (56-host-emit.md, "整数指令选择") ---------------------------
// Operations work on the registers their values have: a move only where the result's register is
// not an operand's, constants as immediates, LEA for sums. RAX, RCX and RDX are scratch.

// The register the value lives in, or -1 (a constant, or a value in its values[] slot).
static int x64_val_reg(const X64EmitState *st, IrValue v) {
    if (v >= st->block->nops) return -1;
    v = st->ra.alias[v];
    return st->block->ops[v].op == IR_CONST ? -1 : st->ra.reg_of[v];
}

// Whether the value is a constant an instruction of the width takes as its immediate: any constant
// for 32 bits (its low 32 bits), one that is its own sign extension from 32 bits for 64.
static int x64_val_imm(const X64EmitState *st, IrValue v, int is64, int32_t *imm) {
    if (v >= st->block->nops) return 0;
    const IrOp *def = &st->block->ops[st->ra.alias[v]];
    if (!ir_is_plain_const(def)) return 0;
    uint64_t c = def->imm & ir_mask((IrType)def->ty);
    if (is64 && (uint64_t)(int64_t)(int32_t)(uint32_t)c != c) return 0;
    *imm = (int32_t)(uint32_t)c;
    return 1;
}

// A register that holds the value: its own, or `scratch` after loading it there.
static unsigned x64_use(X64EmitState *st, IrValue v, unsigned scratch) {
    int r = x64_val_reg(st, v);
    if (r >= 0) return (unsigned)r;
    emit_load_val_st(st, scratch, v);
    return scratch;
}

// As x64_use, with no instruction that changes the host's flags (a zero is a MOV, not an XOR): for
// what x64_flags_kept is told keeps them.
static unsigned x64_use_keep_flags(X64EmitState *st, IrValue v, unsigned scratch) {
    int r = x64_val_reg(st, v);
    if (r >= 0) return (unsigned)r;
    emit_load_val_ex(st, scratch, v, 1);
    return scratch;
}

// The register the operation's result is made in: its own, or `scratch`.
static unsigned x64_def(const X64EmitState *st, uint32_t i, unsigned scratch) {
    return st->ra.reg_of[i] >= 0 ? (unsigned)st->ra.reg_of[i] : scratch;
}

// A PUT of an integer to part of a pinned vector register (AArch64's scalar results: the value to
// the low half, zero to the high one; AArch32's D registers, the halves of a Q): done on the
// register, where an instruction or two do it. Returns 0 when it is not one of these, and the
// caller stores to the state between a spill and a load of that register. No instruction of it
// changes the host's flags (IR_PUT says so to x64_flags_kept). *paired is the PUT of
// zero to the high half that the instruction made here has done as well, when there is one: the
// next operation that makes code (constants aside).
static int emit_x64_put_vpin_part(X64EmitState *st, uint32_t i, IrValue *paired) {
    X64Buf *b = &st->buf;
    const IrBlock *block = st->block;
    const IrOp *op = &block->ops[i];
    IrType sty = (IrType)op->sty;
    if (sty != IR_I64 && sty != IR_I32) return 0;
    for (unsigned p = 0; p < st->nvpinned; ++p) {
        uint64_t base = st->vpin_off[p];
        unsigned pin = st->vpin_reg[p];
        int32_t imm = 0;
        if (sty == IR_I64 && op->imm == base + 8u) {
            if (x64_val_imm(st, op->a, 1, &imm) && imm == 0) {
                x64_movq_rr(b, pin, pin);
            } else {
                x64_mov_to_xmm(b, 1, 0, x64_use_keep_flags(st, op->a, X64_RAX));
                x64_sse_pbin(b, 0x6cu, pin, 0); // punpcklqdq: the low half stays, the high one is xmm0's
            }
            return 1;
        }
        if (op->imm != base) continue;
        if (sty == IR_I32) {
            x64_mov_to_xmm(b, 0, 0, x64_use_keep_flags(st, op->a, X64_RAX));
            x64_movs_rr(b, 0, pin, 0);
            return 1;
        }
        uint32_t j = i + 1u;
        while (j < block->nops && ((block->ops[j].flags & IR_OP_COLD) || st->ra.dead[j] || block->ops[j].op == IR_CONST)) ++j;
        if (j < block->nops && block->ops[j].op == IR_PUT && (IrType)block->ops[j].sty == IR_I64 &&
            block->ops[j].imm == base + 8u && x64_val_imm(st, block->ops[j].a, 1, &imm) && imm == 0) {
            x64_mov_to_xmm(b, 1, pin, x64_use_keep_flags(st, op->a, X64_RAX)); // movq: the high half zeroed
            *paired = j;
        } else {
            x64_mov_to_xmm(b, 1, 0, x64_use_keep_flags(st, op->a, X64_RAX));
            x64_movs_rr(b, 1, pin, 0);
        }
        return 1;
    }
    return 0;
}

// An operand as the host's flags name it (X64EmitState.hf) for a comparison of type sty: the value
// whose register holds it, or X64_HF_ZERO for the constant 0.
static IrValue x64_hf_operand(const X64EmitState *st, IrValue v, IrType sty) {
    if (v >= st->block->nops) return IR_NONE;
    v = st->ra.alias[v];
    const IrOp *def = &st->block->ops[v];
    return ir_is_plain_const(def) && (def->imm & ir_mask(sty)) == 0 ? X64_HF_ZERO : v;
}

// The host's flags are now those of `kind` (X64_HF_*) of a and b (IR values, of type ty) with
// result `res` (or IR_NONE).
static void x64_flags_set(X64EmitState *st, unsigned kind, IrType ty, IrValue a, IrValue b, IrValue res) {
    st->hf.kind = (uint8_t)kind;
    st->hf.w = ty == IR_I64;
    st->hf.a = x64_hf_operand(st, a, ty);
    st->hf.b = x64_hf_operand(st, b, ty);
    st->hf.res = res != IR_NONE ? st->ra.alias[res] : (kind == X64_HF_CMP && st->hf.b == X64_HF_ZERO) ? st->hf.a : IR_NONE;
    st->hf.pos = x64_pos(&st->buf);
}

// Nothing emitted since `from` changed the host's flags: what they held there they hold here.
static void x64_flags_kept(X64EmitState *st, size_t from) {
    if (st->hf.kind != X64_HF_NONE && st->hf.pos == from) st->hf.pos = x64_pos(&st->buf);
}

static X64Cond x64_cond_exchanged(X64Cond cc) {
    switch (cc) {
    case X64_B: return X64_A;
    case X64_A: return X64_B;
    case X64_BE: return X64_AE;
    case X64_AE: return X64_BE;
    case X64_L: return X64_G;
    case X64_G: return X64_L;
    case X64_LE: return X64_GE;
    case X64_GE: return X64_LE;
    default: return cc;
    }
}

// Whether the host's flags as they are hold integer comparison `c` (EQ .. LES, ADDV, SUBV of 32 or
// 64 bits); *cc is then the condition under which it is 1.
static int x64_flags_hold(const X64EmitState *st, IrValue c, X64Cond *cc) {
    const IrOp *op = &st->block->ops[c];
    IrType sty = (IrType)op->sty;
    if (st->hf.kind == X64_HF_NONE || st->hf.pos != x64_pos(&st->buf)) return 0;
    if ((sty != IR_I32 && sty != IR_I64) || st->hf.w != (sty == IR_I64)) return 0;
    IrValue a = x64_hf_operand(st, op->a, sty), b = x64_hf_operand(st, op->b, sty);
    if (a == IR_NONE || b == IR_NONE) return 0;
    if (op->op == IR_ADDV || op->op == IR_SUBV) {
        if (op->op == IR_SUBV ? st->hf.kind != X64_HF_CMP || a != st->hf.a || b != st->hf.b
                              : st->hf.kind != X64_HF_ADD || !((a == st->hf.a && b == st->hf.b) || (a == st->hf.b && b == st->hf.a)))
            return 0;
        *cc = X64_O;
        return 1;
    }
    X64Cond base = op->op == IR_EQ ? X64_E : op->op == IR_NE ? X64_NE : op->op == IR_LTU ? X64_B :
                   op->op == IR_LEU ? X64_BE : op->op == IR_LTS ? X64_L : X64_LE;
    if (st->hf.kind == X64_HF_CMP && a == st->hf.a && b == st->hf.b) {
        *cc = base;
        return 1;
    }
    if (st->hf.kind == X64_HF_CMP && a == st->hf.b && b == st->hf.a) {
        *cc = x64_cond_exchanged(base);
        return 1;
    }
    // The Z and the sign of the result, whatever made it.
    if (st->hf.res != IR_NONE && b == X64_HF_ZERO && a == st->hf.res &&
        (op->op == IR_EQ || op->op == IR_NE || op->op == IR_LTS)) {
        *cc = op->op == IR_LTS ? X64_S : base;
        return 1;
    }
    if (st->hf.res != IR_NONE && a == X64_HF_ZERO && b == st->hf.res &&
        (op->op == IR_EQ || op->op == IR_NE || op->op == IR_LES)) {
        *cc = op->op == IR_LES ? X64_NS : base;
        return 1;
    }
    // The carry out of a sum: the sum is below either operand.
    if (st->hf.kind == X64_HF_ADD && st->hf.res != IR_NONE) {
        if (op->op == IR_LTU && a == st->hf.res && (b == st->hf.a || b == st->hf.b)) {
            *cc = X64_B;
            return 1;
        }
        if (op->op == IR_LEU && b == st->hf.res && (a == st->hf.a || a == st->hf.b)) {
            *cc = X64_AE;
            return 1;
        }
    }
    return 0;
}

static void x64_alu(X64Buf *b, IrOpcode op, int w, unsigned dst, unsigned src) {
    switch (op) {
    case IR_ADD: x64_add_rr(b, w, dst, src); break;
    case IR_SUB: x64_sub_rr(b, w, dst, src); break;
    case IR_MUL: x64_imul_rr(b, w, dst, src); break;
    case IR_AND: x64_and_rr(b, w, dst, src); break;
    case IR_OR:  x64_or_rr(b, w, dst, src); break;
    default:     x64_xor_rr(b, w, dst, src); break;
    }
}

// ADD, SUB, MUL, AND, OR, XOR of integers. A result of 8 or 16 bits is made in 32 and masked. The
// flags an ADD, a SUB or a logical instruction leaves are recorded (X64EmitState.hf) for the
// comparisons that follow; an ADD or SUB one of them can use (want_flags) is not made a LEA.
static void emit_x64_int_binop(X64EmitState *st, uint32_t i, const IrOp *op) {
    X64Buf *b = &st->buf;
    IrType ty = (IrType)op->ty;
    int w = ty == IR_I64;
    unsigned dst = x64_def(st, i, X64_RAX);
    IrValue va = op->a, vb = op->b;
    int32_t imm = 0;
    int lea_ok = !st->ra.want_flags[i];
    int flags = 1; // the last instruction was the operation itself, of va and vb in this order
    if (op->op != IR_SUB && !x64_val_imm(st, vb, w, &imm) && x64_val_imm(st, va, w, &imm)) {
        va = op->b; // commutative: the constant second
        vb = op->a;
    }
    if (x64_val_imm(st, vb, w, &imm)) {
        unsigned ra = x64_use(st, va, X64_RAX);
        switch (op->op) {
        case IR_ADD:
            if (dst != ra && lea_ok) {
                x64_lea(b, w, dst, ra, imm);
                flags = 0;
            } else {
                if (dst != ra) x64_mov_rr(b, w, dst, ra);
                x64_add_ri(b, w, dst, imm);
            }
            break;
        case IR_SUB:
            if (dst != ra && imm != INT32_MIN && lea_ok) {
                x64_lea(b, w, dst, ra, -imm);
                flags = 0;
            } else {
                if (dst != ra) x64_mov_rr(b, w, dst, ra);
                x64_sub_ri(b, w, dst, imm);
            }
            break;
        case IR_MUL:
            x64_imul_rri(b, w, dst, ra, imm);
            break;
        default:
            if (dst != ra) x64_mov_rr(b, w, dst, ra);
            if (op->op == IR_AND) x64_and_ri(b, w, dst, imm);
            else if (op->op == IR_OR) x64_or_ri(b, w, dst, imm);
            else x64_alu_ri(b, 6, w, dst, imm); // xor
            break;
        }
    } else {
        unsigned ra = x64_use(st, va, X64_RAX);
        unsigned rb = x64_use(st, vb, X64_RCX);
        if (dst == ra) {
            x64_alu(b, (IrOpcode)op->op, w, dst, rb);
        } else if (dst == rb) {
            if (op->op == IR_SUB) { // a - b = -b + a
                x64_neg_r(b, w, dst);
                x64_add_rr(b, w, dst, ra);
                flags = 0;
            } else {
                x64_alu(b, (IrOpcode)op->op, w, dst, ra);
            }
        } else if (op->op == IR_ADD && lea_ok) {
            x64_lea_sib(b, w, dst, ra, rb, 0);
            flags = 0;
        } else {
            x64_mov_rr(b, w, dst, ra);
            x64_alu(b, (IrOpcode)op->op, w, dst, rb);
        }
    }
    if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
    emit_store_val_st(st, dst, i); // moves: the flags stay
    if (flags && (ty == IR_I32 || ty == IR_I64)) {
        if (op->op == IR_SUB) x64_flags_set(st, X64_HF_CMP, ty, va, vb, i);
        else if (op->op == IR_ADD) x64_flags_set(st, X64_HF_ADD, ty, va, vb, i);
        else if (op->op != IR_MUL) x64_flags_set(st, X64_HF_CMP, ty, i, IR_NONE, i), st->hf.b = X64_HF_ZERO;
    }
}

// ANDN: ~a & b.
static void emit_x64_int_andn(X64EmitState *st, uint32_t i, const IrOp *op) {
    X64Buf *b = &st->buf;
    IrType ty = (IrType)op->ty;
    int w = ty == IR_I64;
    unsigned dst = x64_def(st, i, X64_RAX);
    int32_t imm = 0;
    if (x64_val_imm(st, op->b, w, &imm)) {
        unsigned ra = x64_use(st, op->a, X64_RAX);
        if (dst != ra) x64_mov_rr(b, w, dst, ra);
        x64_not_r(b, w, dst);
        x64_and_ri(b, w, dst, imm);
    } else if (x64_val_imm(st, op->a, w, &imm)) {
        unsigned rb = x64_use(st, op->b, X64_RCX);
        if (dst != rb) x64_mov_rr(b, w, dst, rb);
        x64_and_ri(b, w, dst, ~imm);
    } else {
        unsigned ra = x64_use(st, op->a, X64_RAX);
        unsigned rb = x64_use(st, op->b, X64_RCX);
        if (ra == rb) {
            x64_mov_ri32(b, dst, 0);
        } else if (dst == rb) {
            if (ra != X64_RAX) x64_mov_rr(b, w, X64_RAX, ra);
            x64_not_r(b, w, X64_RAX);
            x64_and_rr(b, w, dst, X64_RAX);
        } else {
            if (dst != ra) x64_mov_rr(b, w, dst, ra);
            x64_not_r(b, w, dst);
            x64_and_rr(b, w, dst, rb);
        }
    }
    if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
    emit_store_val_st(st, dst, i);
}

// NOT, NEG of an integer.
static void emit_x64_int_unop(X64EmitState *st, uint32_t i, const IrOp *op) {
    X64Buf *b = &st->buf;
    IrType ty = (IrType)op->ty;
    int w = ty == IR_I64;
    unsigned dst = x64_def(st, i, X64_RAX);
    unsigned ra = x64_use(st, op->a, X64_RAX);
    if (dst != ra) x64_mov_rr(b, w, dst, ra);
    if (op->op == IR_NOT) x64_not_r(b, w, dst);
    else x64_neg_r(b, w, dst);
    if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
    emit_store_val_st(st, dst, i);
}

// SHL, SHR, SAR, ROL, ROR of 32 or 64 bits: the count modulo the width, as the instructions take it.
static void emit_x64_int_shift(X64EmitState *st, uint32_t i, const IrOp *op) {
    X64Buf *b = &st->buf;
    int w = (IrType)op->ty == IR_I64;
    unsigned sub = op->op == IR_SHL ? 4u : op->op == IR_SHR ? 5u : op->op == IR_SAR ? 7u : op->op == IR_ROL ? 0u : 1u;
    unsigned dst = x64_def(st, i, X64_RAX);
    const IrOp *cnt = op->b < st->block->nops ? &st->block->ops[st->ra.alias[op->b]] : NULL;
    if (!cnt || ir_is_plain_const(cnt)) {
        uint8_t count = cnt ? (uint8_t)(cnt->imm & (w ? 63u : 31u)) : 0;
        unsigned ra = x64_use(st, op->a, X64_RAX);
        // A 32-bit move also where the registers are one: the operand may be a TRUNC's alias.
        if (dst != ra || (!w && count == 0)) x64_mov_rr(b, w, dst, ra);
        if (count != 0) x64_shift_imm(b, sub, w, dst, count);
    } else {
        emit_load_val_st(st, X64_RCX, op->b); // before the result's register, which may be the count's
        unsigned ra = x64_use(st, op->a, X64_RAX);
        if (dst != ra) x64_mov_rr(b, w, dst, ra);
        x64_shift_cl(b, sub, w, dst);
    }
    emit_store_val_st(st, dst, i);
}

// The flags of integer comparison `c` (EQ .. LES, ADDV, SUBV); returns the condition under which it
// is 1. The host's flags as they are serve when they hold it (x64_flags_hold); else they are made
// from its operands as they are now: every load of an operand comes before the instruction that
// sets the flags, and uses RAX and RCX only.
static X64Cond emit_x64_cmp_flags(X64EmitState *st, IrValue c) {
    X64Buf *b = &st->buf;
    const IrOp *op = &st->block->ops[c];
    IrType sty = (IrType)op->sty;
    int w = sty == IR_I64;
    int32_t imm = 0;
    X64Cond cc = op->op == IR_EQ ? X64_E : op->op == IR_NE ? X64_NE : op->op == IR_LTU ? X64_B :
                 op->op == IR_LEU ? X64_BE : op->op == IR_LTS ? X64_L : X64_LE;
    if (x64_flags_hold(st, c, &cc)) return cc;
    // A deferred AND or SUB compared with zero: the TEST or CMP of its operands, its Z and sign.
    IrValue z = x64_zero_cmp(st->block, op);
    if (z != IR_NONE && st->ra.defer[z] != X64_DEFER_NONE) {
        const IrOp *zop = &st->block->ops[z];
        if (st->ra.defer[z] == X64_DEFER_TEST) {
            if (x64_val_imm(st, zop->b, w, &imm)) {
                x64_test_ri(b, w, x64_use(st, zop->a, X64_RAX), imm);
            } else if (x64_val_imm(st, zop->a, w, &imm)) {
                x64_test_ri(b, w, x64_use(st, zop->b, X64_RAX), imm);
            } else {
                unsigned ra = x64_use(st, zop->a, X64_RAX);
                unsigned rb = x64_use(st, zop->b, X64_RCX);
                x64_test_rr(b, w, ra, rb);
            }
            x64_flags_set(st, X64_HF_CMP, sty, z, IR_NONE, z);
            st->hf.a = z, st->hf.b = X64_HF_ZERO;
        } else if (st->ra.defer[z] == X64_DEFER_SUB) {
            unsigned ra = x64_use(st, zop->a, X64_RAX);
            if (x64_val_imm(st, zop->b, w, &imm)) x64_cmp_ri(b, w, ra, imm);
            else x64_cmp_rr(b, w, ra, x64_use(st, zop->b, X64_RCX));
            x64_flags_set(st, X64_HF_CMP, sty, zop->a, zop->b, z);
        } else { // never: only an AND or a SUB is deferred so
            st->oom = 1;
            return cc;
        }
        if (!x64_flags_hold(st, c, &cc)) st->oom = 1; // never: x64_zero_cmp's shapes read Z and the sign
        return cc;
    }
    if (op->op == IR_ADDV) { // no instruction adds for the flags alone
        emit_load_val_st(st, X64_RAX, op->a);
        if (x64_val_imm(st, op->b, w, &imm)) x64_add_ri(b, w, X64_RAX, imm);
        else x64_add_rr(b, w, X64_RAX, x64_use(st, op->b, X64_RCX));
        x64_flags_set(st, X64_HF_ADD, sty, op->a, op->b, IR_NONE);
        return X64_O;
    }
    if (op->op == IR_SUBV) { // the overflow of a - b: the operands in this order
        unsigned ra = x64_use(st, op->a, X64_RAX);
        if (x64_val_imm(st, op->b, w, &imm)) x64_cmp_ri(b, w, ra, imm);
        else x64_cmp_rr(b, w, ra, x64_use(st, op->b, X64_RCX));
        x64_flags_set(st, X64_HF_CMP, sty, op->a, op->b, IR_NONE);
        return X64_O;
    }
    if ((sty == IR_I8 || sty == IR_I16) && (op->op == IR_LTS || op->op == IR_LES)) {
        emit_load_val_st(st, X64_RAX, op->a);
        if (sty == IR_I8) x64_movsx8(b, 0, X64_RAX, X64_RAX);
        else x64_movsx16(b, 0, X64_RAX, X64_RAX);
        if (x64_val_imm(st, op->b, 0, &imm)) {
            x64_cmp_ri(b, 0, X64_RAX, sty == IR_I8 ? (int32_t)(int8_t)imm : (int32_t)(int16_t)imm);
        } else {
            emit_load_val_st(st, X64_RCX, op->b);
            if (sty == IR_I8) x64_movsx8(b, 0, X64_RCX, X64_RCX);
            else x64_movsx16(b, 0, X64_RCX, X64_RCX);
            x64_cmp_rr(b, 0, X64_RAX, X64_RCX);
        }
        return cc;
    }
    int record = sty == IR_I32 || sty == IR_I64;
    if (x64_val_imm(st, op->b, w, &imm)) {
        unsigned ra = x64_use(st, op->a, X64_RAX);
        if (imm == 0) x64_test_rr(b, w, ra, ra); // the flags of cmp ra, 0
        else x64_cmp_ri(b, w, ra, imm);
        if (record) x64_flags_set(st, X64_HF_CMP, sty, op->a, op->b, IR_NONE);
    } else if (x64_val_imm(st, op->a, w, &imm)) {
        // imm OP b is b OP' imm with the operands exchanged.
        x64_cmp_ri(b, w, x64_use(st, op->b, X64_RCX), imm);
        cc = x64_cond_exchanged(cc);
        if (record) x64_flags_set(st, X64_HF_CMP, sty, op->b, op->a, IR_NONE);
    } else {
        unsigned ra = x64_use(st, op->a, X64_RAX);
        unsigned rb = x64_use(st, op->b, X64_RCX);
        x64_cmp_rr(b, w, ra, rb);
        if (record) x64_flags_set(st, X64_HF_CMP, sty, op->a, op->b, IR_NONE);
    }
    return cc;
}

// The flags of condition `v` (an i32, 0 or not) where a branch, an EXIT_IF or a SELECT tests it;
// returns the condition under which it is not 0. A deferred comparison's flags are made here.
static X64Cond emit_x64_cond_flags(X64EmitState *st, IrValue v) {
    if (v < st->block->nops && st->ra.defer[st->ra.alias[v]] == X64_DEFER_CMP)
        return emit_x64_cmp_flags(st, st->ra.alias[v]);
    // All of an i64's bits: a condition is whether the value is 0, whatever its type.
    unsigned r = x64_use(st, v, X64_RAX);
    x64_test_rr(&st->buf, ir_value_type(st->block, v) == IR_I64, r, r);
    return X64_NE;
}

// SELECT of integers: the flags first (its condition's registers may be the result's), then moves
// and a CMOVcc, which leave them alone. 32-bit forms for i8, i16 and i32: CMOVcc r32 clears the
// high half whether or not it moves.
static void emit_x64_int_select(X64EmitState *st, uint32_t i, const IrOp *op) {
    X64Buf *b = &st->buf;
    int w = (IrType)op->ty == IR_I64;
    X64Cond cc = emit_x64_cond_flags(st, op->a);
    size_t at = x64_pos(b);
    unsigned dst = x64_def(st, i, X64_RAX);
    int rb = x64_val_reg(st, op->b), rc = x64_val_reg(st, op->c);
    if (rb >= 0 && dst == (unsigned)rb) { // the result holds b: c where the condition fails
        unsigned src = X64_RCX;
        if (rc >= 0) src = (unsigned)rc;
        else emit_load_val_ex(st, X64_RCX, op->c, 1);
        x64_cmovcc(b, (X64Cond)((unsigned)cc ^ 1u), w, dst, src);
    } else {
        if (rc < 0) emit_load_val_ex(st, dst, op->c, 1);
        else if (dst != (unsigned)rc) x64_mov_rr(b, w, dst, (unsigned)rc);
        unsigned src = X64_RCX;
        if (rb >= 0) src = (unsigned)rb;
        else emit_load_val_ex(st, X64_RCX, op->b, 1);
        x64_cmovcc(b, cc, w, dst, src);
    }
    emit_store_val_st(st, dst, i);
    x64_flags_kept(st, at); // moves and a CMOVcc
}

#define emit_load_val(b_unused, reg, v)  emit_load_val_st(&st, (reg), (v))
#define emit_store_val(b_unused, reg, v) emit_store_val_st(&st, (reg), (v))

static unsigned emit_x64_get_v128(X64EmitState *st, unsigned scratch_xmm, IrValue v) {
    if (v < st->block->nops && st->ra.vreg_of[v] >= 0) return (unsigned)st->ra.vreg_of[v];
    x64_movdqu_load_disp(&st->buf, scratch_xmm, RX_VALS, (int32_t)(v * 16u));
    return scratch_xmm;
}

static void emit_x64_load_v128(X64EmitState *st, unsigned dst_xmm, IrValue v) {
    if (v < st->block->nops && st->ra.vreg_of[v] >= 0) {
        unsigned vr = (unsigned)st->ra.vreg_of[v];
        if (vr != dst_xmm) x64_movdqa_rr(&st->buf, dst_xmm, vr);
        return;
    }
    x64_movdqu_load_disp(&st->buf, dst_xmm, RX_VALS, (int32_t)(v * 16u));
}

static unsigned emit_x64_dst_v128(const X64EmitState *st, unsigned fallback_xmm, IrValue v) {
    return (v < st->block->nops && st->ra.vreg_of[v] >= 0) ? (unsigned)st->ra.vreg_of[v] : fallback_xmm;
}

static void emit_x64_store_v128(X64EmitState *st, IrValue v, unsigned src_xmm) {
    X64Buf *b = &st->buf;
    int vr = (v < st->block->nops) ? st->ra.vreg_of[v] : -1;
    if (vr >= 0) {
        if ((unsigned)vr != src_xmm) x64_movdqa_rr(b, (unsigned)vr, src_xmm);
        if (st->ra.need_mem[v]) x64_movdqu_store_disp(b, RX_VALS, (int32_t)(v * 16u), (unsigned)vr);
        return;
    }
    if (st->ra.last_use[v] > v || st->ra.need_mem[v]) {
        x64_movdqu_store_disp(b, RX_VALS, (int32_t)(v * 16u), src_xmm);
    }
}

static void emit_x64_simd_load_q(const X64EmitState *st, X64Buf *b, unsigned xmm, uint32_t off) {
    int vp = find_exact_vpin(st, off);
    if (vp >= 0) {
        unsigned pr = st->vpin_reg[vp];
        if (xmm != pr) x64_movdqa_rr(b, xmm, pr);
    } else {
        x64_movdqu_load_disp(b, xmm, RX_STATE, (int32_t)off);
    }
}

static void emit_x64_simd_store_q(const X64EmitState *st, X64Buf *b, uint32_t off, unsigned xmm) {
    int vp = find_exact_vpin(st, off);
    if (vp >= 0) {
        unsigned pr = st->vpin_reg[vp];
        if (pr != xmm) x64_movdqa_rr(b, pr, xmm);
    } else {
        x64_movdqu_store_disp(b, RX_STATE, (int32_t)off, xmm);
    }
}

// ---- Shifts SSE has no instruction for: bytes (VSHLI, VSHRI, VSARI aux 0), VSARI of quadwords ----
// The count (op->b, any i64) past the lane gives 0 (or the sign), as ir_ops.h says. Uses XMM0..XMM3,
// RAX, RCX (scratch for a vector operation: the pool starts at XMM4).
static void emit_x64_vshift_wide(X64EmitState *st, uint32_t i, const IrOp *op) {
    X64Buf *b = &st->buf;
    emit_load_val_st(st, X64_RAX, op->b);
    emit_x64_load_v128(st, 0, op->a);
    if (op->op == IR_VSARI) { // count clamped to the lane's width, which shifts in only the sign
        unsigned width = op->aux == 0 ? 8u : 64u;
        x64_cmp_ri(b, 1, X64_RAX, (int32_t)width);
        X64Fixup in = x64_jcc_placeholder(b, X64_BE);
        x64_mov_ri32(b, X64_RAX, width);
        x64_patch_fixup(b, in, x64_pos(b));
    }
    if (op->aux == 0 && op->op == IR_VSARI) {
        // Each byte doubled into a word (b << 8 | b), shifted arithmetically by count + 8 (16: all
        // sign), packed back: every word is in [-128, 127], so PACKSSWB keeps it.
        x64_add_ri(b, 1, X64_RAX, 8);
        x64_mov_to_xmm(b, 1, 1, X64_RAX);
        x64_movdqa_rr(b, 2, 0);
        x64_sse_pbin(b, 0x60u, 2, 2); // punpcklbw
        x64_sse_pbin(b, 0x68u, 0, 0); // punpckhbw
        x64_sse_pbin(b, 0xe1u, 2, 1); // psraw
        x64_sse_pbin(b, 0xe1u, 0, 1);
        x64_sse_pbin(b, 0x63u, 2, 0); // packsswb
        emit_x64_store_v128(st, i, 2);
        return;
    }
    x64_mov_to_xmm(b, 1, 1, X64_RAX);
    if (op->aux == 0) {
        // Words shifted, then each byte masked to what its own shift keeps: the low (left) or high
        // (right) byte of an all-ones word shifted the same way, copied to both bytes of the word.
        int left = op->op == IR_VSHLI;
        x64_sse_pbin(b, left ? 0xf1u : 0xd1u, 0, 1); // psllw / psrlw
        x64_sse_pbin(b, 0x74u, 2, 2);                // pcmpeqb: all ones
        x64_sse_pbin(b, left ? 0xf1u : 0xd1u, 2, 1);
        x64_mov_ri32(b, X64_RCX, 8);
        x64_mov_to_xmm(b, 1, 3, X64_RCX);
        if (left) x64_sse_pbin(b, 0xf1u, 2, 3);      // the low byte to the high one, then back
        x64_sse_pbin(b, 0xd1u, 2, 3);                // the mask's byte in the low byte of each word
        x64_movdqa_rr(b, 1, 2);
        x64_sse_pbin(b, 0xf1u, 1, 3);
        x64_sse_pbin(b, 0xebu, 2, 1);                // por: in both bytes
        x64_sse_pbin(b, 0xdbu, 0, 2);                // pand
        emit_x64_store_v128(st, i, 0);
        return;
    }
    // VSARI of quadwords: the logical shift ORed with the sign shifted left by 64 - count.
    x64_mov_ri32(b, X64_RCX, 64);
    x64_sub_rr(b, 1, X64_RCX, X64_RAX);
    x64_movdqa_rr(b, 2, 0);
    x64_pshift_imm(b, 0, 4, 2, 31);     // psrad 31: each dword's sign
    x64_pshufd(b, 2, 2, 0xf5u);         // the high dword's in the whole quadword
    x64_mov_to_xmm(b, 1, 3, X64_RCX);
    x64_sse_pbin(b, 0xf3u, 2, 3);       // psllq
    x64_sse_pbin(b, 0xd3u, 0, 1);       // psrlq
    x64_sse_pbin(b, 0xebu, 0, 2);       // por
    emit_x64_store_v128(st, i, 0);
}

// ---- Packed floating point of a guest SIMD helper (IrSimdCall) --------------------------------
// The same guard as emit_aarch64.c's and wasm.c's: the host's result, rounded to nearest, is the
// guest's and raises no flag the guest's sticky ones do not have already. The control words hold
// (nearest rounding, no flush, no trap; inexact already raised), each operand lane is a normal
// number or a zero (a divisor not a zero), and each result lane is a normal number above the least
// one or an exact zero (a sum, or a product with a zero factor, or a quotient of a zero). Else the
// helper runs. XMM0..XMM5 and RAX, RCX, RDX, R8 are free: nothing lives in them across a helper
// call (x64_op_may_clobber_vregs, the caller-saved pool).

enum { X64_LANE_ZERO = 1, X64_LANE_NORMAL = 2, X64_LANE_BIG = 4 };

static void x64_bcast(X64Buf *b, int pd, unsigned xmm, uint64_t bits) {
    x64_mov_ri64(b, X64_RCX, bits);
    x64_mov_to_xmm(b, 1, xmm, X64_RCX);
    x64_pshufd(b, xmm, xmm, pd ? 0x44u : 0x00u);
}

// out_gpr = the lanes of x (one bit each, MOVMSKPx) whose magnitude is a zero (ZERO), in
// [least normal, inf) (NORMAL) or in (least normal, inf) (BIG). Uses XMM3, XMM4, RCX, RDX, R8.
static void x64_lane_class(X64Buf *b, int pd, unsigned x, unsigned accept, unsigned out_gpr) {
    x64_movdqa_rr(b, 3, x);
    x64_pshift_imm(b, pd, 6, 3, 1);
    x64_pshift_imm(b, pd, 2, 3, 1); // xmm3 = |x| (sign shifted out)
    x64_mov_ri32(b, out_gpr, 0);
    if (accept & X64_LANE_ZERO) {
        x64_sse_pbin(b, 0xefu, 4, 4); // pxor xmm4, xmm4
        x64_cmpp(b, pd, 4, 3, 0);     // 0 == |x|
        x64_movmskp(b, pd, X64_RDX, 4);
        x64_or_rr(b, 0, out_gpr, X64_RDX);
    }
    if (accept & (X64_LANE_NORMAL | X64_LANE_BIG)) {
        x64_bcast(b, pd, 4, pd ? UINT64_C(0x0010000000000000) : UINT64_C(0x0080000000800000));
        x64_cmpp(b, pd, 4, 3, (accept & X64_LANE_NORMAL) ? 2 : 1); // least <= |x| (or <)
        x64_movmskp(b, pd, X64_RDX, 4);
        x64_bcast(b, pd, 4, pd ? UINT64_C(0x7ff0000000000000) : UINT64_C(0x7f8000007f800000));
        x64_cmpp(b, pd, 3, 4, 1); // |x| < inf (false for a NaN)
        x64_movmskp(b, pd, X64_R8, 3);
        x64_and_rr(b, 0, X64_RDX, X64_R8);
        x64_or_rr(b, 0, out_gpr, X64_RDX);
    }
}

static void x64_control_check(const X64EmitState *st, X64Buf *b, uint32_t off, uint32_t mask, uint32_t expected,
                              X64Fixup *slow, unsigned *nslow) {
    (void)st;
    x64_load_disp(b, 2, X64_RCX, RX_STATE, (int32_t)off);
    x64_and_ri(b, 0, X64_RCX, (int32_t)mask);
    x64_cmp_ri(b, 0, X64_RCX, (int32_t)expected);
    slow[(*nslow)++] = x64_jcc_placeholder(b, X64_NE);
}

// The lane of a 4-byte (or 8-byte, pd) element of xmm in every lane.
static void x64_broadcast_lane(X64Buf *b, int pd, unsigned xmm, unsigned lane) {
    x64_pshufd(b, xmm, xmm, pd ? (lane ? 0xeeu : 0x44u) : (uint8_t)(lane * 0x55u));
}

// out_gpr = the lanes of x (one bit each) that are not NaN, and of y when y is not x. Uses XMM3.
static void x64_lane_ordered(X64Buf *b, int pd, unsigned x, unsigned y, unsigned out_gpr) {
    x64_movdqa_rr(b, 3, x);
    x64_cmpp(b, pd, 3, y, 7); // ORD
    x64_movmskp(b, pd, out_gpr, 3);
}

// Calls the front end's helper `h` with its arguments where System V has them. It is plain C of the
// host's convention (ir.h, IrHelper), which on Windows takes them elsewhere, and wants 32 bytes of
// stack for them.
static void emit_call_helper(X64EmitState *e, const IrHelper *h) {
    X64Buf *b = &e->buf;
    emit_x64_ptr(e, X64_RAX, (uint64_t)(uintptr_t)h->fn, IR_JIT_RELOC_EXE_X64);
#if defined(_WIN32)
    x64_mov_rr(b, 1, X64_R9, X64_RCX);
    x64_mov_rr(b, 1, X64_R8, X64_RDX);
    x64_mov_rr(b, 1, X64_RDX, X64_RSI);
    x64_mov_rr(b, 1, X64_RCX, X64_RDI);
    x64_sub_ri(b, 1, X64_RSP, 32);
    x64_call_reg(b, X64_RAX);
    x64_add_ri(b, 1, X64_RSP, 32);
#else
    x64_call_reg(b, X64_RAX);
#endif
}

// The end of a guarded lowering: the call's value (0, what the helper returns for a word it executed)
// after the host's instructions, and at the `slow` jumps the helper call itself, as IR_CALL makes it.
static void emit_x64_simd_guarded_end(X64EmitState *st, const IrBlock *block, uint32_t op_idx, const IrOp *op,
                                      const X64Fixup *slow, unsigned nslow) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    X64Buf *b = &st->buf;
    IrType ty = (IrType)op->ty;
    if (ty != IR_VOID) x64_mov_ri32(b, X64_RAX, 0);
    X64Fixup done = x64_jmp_placeholder(b);

    size_t slow_pos = x64_pos(b);
    for (unsigned i = 0; i < nslow; ++i) x64_patch_fixup(b, slow[i], slow_pos);
    emit_x64_vpins_spill(st);
    x64_mov_ri64(b, X64_RSI, block->ops[op->a].imm);
    x64_mov_ri64(b, X64_RDX, block->ops[op->b].imm);
    x64_mov_ri64(b, X64_RCX, block->ops[op->c].imm);
    x64_mov_rr(b, 1, X64_RDI, RX_STATE);
    emit_call_helper(st, h);
    emit_x64_vpins_load(st);
    if (ty != IR_VOID) emit_mask_int(b, ty, X64_RAX);
    x64_patch_fixup(b, done, x64_pos(b));
    if (ty != IR_VOID) emit_store_val_st(st, X64_RAX, op_idx);
}

// ---- Scalar floating point of a guest helper (IrSimdCall with scalar and zero_rest) -----------
// AArch64's scalar forms (and AArch32's VFP, which runs as those words). The guard is the packed
// one's, decided on the result where that is enough: under the control words the front end names
// (nearest rounding, no flush, and FPSR.IXC already set for what may round, or else a result the
// host did not round: x64_exact_begin), a host result that is a normal number above the least one
// says that the guest's is the same and raises no new flag: an invalid operation or a NaN operand
// gives a NaN, a division by zero or an overflow an infinity, and an underflow (tininess is
// detected before rounding) a result no larger than the least normal number. A subnormal operand
// raises nothing in the guest when it is not flushed, and the host computes with it as IEEE 754
// says. A zero result is exact when it is a sum's, a square root's, a product's with a zero factor
// or a quotient's of a zero; any other (a product that underflowed, a fused sum that cancelled)
// goes to the helper, as every NaN, infinity and subnormal result does. XMM0..XMM4 and RAX, RCX,
// RDX only.

// xmm = the value rounded to an integral one (IR_ROUND_*); from xmm0, which is kept. Ties away from
// zero, which ROUNDSx has not: t = trunc(x), then t + trunc(2 (x - t)): x - t is exact and below 1 in
// magnitude, so its double is exact and truncates to +-1 from one half on. An infinity gives a NaN
// (inf - inf), which the callers send to the helper. Uses XMM3.
static void x64_round_scalar(X64Buf *b, int is64, unsigned xmm, unsigned mode) {
    // IR_ROUND_* is ROUNDSx's mode. Without its bit 3, MXCSR.PE is raised for a value that was not
    // integral (x64_exact_end reads it); the later steps of ties away are exact.
    static const uint8_t imm[4] = {0u, 1u, 2u, 3u}; // nearest even, down, up, toward zero
    x64_movdqa_rr(b, xmm, 0);
    if (mode != IR_ROUND_NEAREST_AWAY) {
        x64_rounds(b, is64, xmm, 0, imm[mode]);
        return;
    }
    x64_rounds(b, is64, xmm, 0, 3u);
    x64_movdqa_rr(b, 3, 0);
    x64_fsub(b, is64, 3, xmm);
    x64_fadd(b, is64, 3, 3);
    x64_rounds(b, is64, 3, 3, 11u);
    x64_fadd(b, is64, xmm, 3);
}

// Jumps (the fixup returned) when the binary64 (or binary32) in `gpr` is a normal number above the
// least one: its bits without the sign, doubled, lie in (2 * least normal, 2 * infinity). Uses RCX, RDX.
static X64Fixup x64_scalar_is_big(X64Buf *b, int is64, unsigned gpr) {
    x64_mov_rr(b, is64, X64_RCX, gpr);
    x64_shl_imm(b, is64, X64_RCX, 1);
    if (is64) {
        x64_mov_ri64(b, X64_RDX, UINT64_C(0x0020000000000002));
        x64_sub_rr(b, 1, X64_RCX, X64_RDX);
        x64_mov_ri64(b, X64_RDX, UINT64_C(0xffe0000000000000) - UINT64_C(0x0020000000000002));
        x64_cmp_rr(b, 1, X64_RCX, X64_RDX);
    } else {
        x64_sub_ri(b, 0, X64_RCX, 0x01000002);
        x64_cmp_ri(b, 0, X64_RCX, (int32_t)(0xff000000u - 0x01000002u));
    }
    return x64_jcc_placeholder(b, X64_B);
}

// ZF = the binary64 (binary32) in lane 0 of xmm, or in `gpr` when xmm is 16, is a zero. Uses RCX.
static void x64_scalar_test_zero(X64Buf *b, int is64, unsigned xmm, unsigned gpr) {
    if (xmm < 16u) x64_mov_from_xmm(b, is64, X64_RCX, xmm);
    else x64_mov_rr(b, is64, X64_RCX, gpr);
    x64_shl_imm(b, is64, X64_RCX, 1);
}

// xmm = the scalar in lane 0 of the vector slot at `off` (the other lanes are whatever a pinned
// register holds, or zero): a load of the element alone, which a store of the element forwards to.
static void emit_x64_scalar_load(const X64EmitState *st, X64Buf *b, int is64, unsigned xmm, uint32_t off) {
    int vp = find_exact_vpin(st, off);
    if (vp >= 0) x64_movdqa_rr(b, xmm, st->vpin_reg[vp]);
    else x64_movs_load_disp(b, is64, xmm, RX_STATE, (int32_t)off);
}

// A lowering whose result may be inexact, when the guest's sticky inexact flag (the second guard
// word) is not set yet and the front end allows it (exact_ok): MXCSR is loaded with its default
// (exceptions masked, to nearest, no flag: what this code runs under anyway) before the operation,
// and after it MXCSR.PE says whether the host rounded; if it did, the helper runs, and raises the
// guest's flag. With the flag set, neither touches MXCSR. Uses RCX and one pushed word.
static int x64_exact_word_holds(X64Buf *b, const IrSimdCall *sc, X64Fixup *holds) {
    if (!sc->mask2 || !sc->exact_ok) return 0;
    x64_load_disp(b, 2, X64_RCX, RX_STATE, (int32_t)sc->control2);
    x64_and_ri(b, 0, X64_RCX, (int32_t)sc->mask2);
    x64_cmp_ri(b, 0, X64_RCX, (int32_t)sc->expected2);
    *holds = x64_jcc_placeholder(b, X64_E);
    return 1;
}
static void x64_exact_begin(X64Buf *b, const IrSimdCall *sc) {
    X64Fixup holds;
    if (!x64_exact_word_holds(b, sc, &holds)) return;
    x64_mov_ri32(b, X64_RCX, 0x1f80u);
    x64_push(b, X64_RCX);
    x64_mxcsr_disp(b, 0, X64_RSP, 0);
    x64_pop(b, X64_RCX);
    x64_patch_fixup(b, holds, x64_pos(b));
}
static void x64_exact_end(X64Buf *b, const IrSimdCall *sc, X64Fixup *slow, unsigned *nslow) {
    X64Fixup holds;
    if (!x64_exact_word_holds(b, sc, &holds)) return;
    x64_push(b, X64_RCX);
    x64_mxcsr_disp(b, 1, X64_RSP, 0);
    x64_pop(b, X64_RCX);
    x64_and_ri(b, 0, X64_RCX, 0x20);
    slow[(*nslow)++] = x64_jcc_placeholder(b, X64_NE);
    x64_patch_fixup(b, holds, x64_pos(b));
}

static int emit_x64_simd_scalar(X64EmitState *st, const IrBlock *block, uint32_t op_idx, const IrOp *op,
                                const IrSimdCall *sc) {
    uint32_t feats = x64_host_features();
    int d = sc->lane64 != 0;
    int to_int = sc->op == IR_SIMD_TO_INT, from_int = sc->op == IR_SIMD_FROM_INT, fma = sc->op == IR_SIMD_FMA;
    int two = sc->op == IR_SIMD_ADD || sc->op == IR_SIMD_SUB || sc->op == IR_SIMD_MUL || sc->op == IR_SIMD_DIV ||
              sc->op == IR_SIMD_MIN || sc->op == IR_SIMD_MAX;
    switch (sc->op) {
    case IR_SIMD_ADD: case IR_SIMD_SUB: case IR_SIMD_MUL: case IR_SIMD_DIV: case IR_SIMD_SQRT: break;
    case IR_SIMD_FROM_INT: break; // signed/unsigned 32/64-bit integer or fixed-point
    case IR_SIMD_MIN: case IR_SIMD_MAX: if (!sc->signed_zero) return 0; break;
    case IR_SIMD_FMA: if (!(feats & X64_FEAT_FMA) || sc->fma_order != 2u || sc->fma_kind > 3u) return 0; break;
    case IR_SIMD_ROUND: if (!(feats & X64_FEAT_SSE41) || sc->round_mode > IR_ROUND_NEAREST_AWAY) return 0; break;
    case IR_SIMD_TO_INT:
        if (sc->round_mode > IR_ROUND_NEAREST_AWAY || (sc->round_mode != IR_ROUND_ZERO && !(feats & X64_FEAT_SSE41)))
            return 0;
        break;
    default: return 0;
    }
    if (sc->half || sc->src_lane || sc->rhs_zero || (sc->fbits && !from_int) || sc->fbits > 64u ||
        (sc->negate && sc->op != IR_SIMD_MUL) || (sc->int_unsigned && !to_int && !from_int))
        return 0;
    // The integer of a conversion is a general register's slot (possibly exact-pinned); every other operand a vector's.
    if ((to_int && find_exact_pin(st, sc->dst) < 0 && has_any_vpin_overlap(st, sc->dst, 8u)) ||
        (from_int && find_exact_pin(st, sc->src) < 0 && has_any_vpin_overlap(st, sc->src, 8u)) ||
        (!to_int && has_partial_vpin_overlap(st, sc->dst, 16u)) ||
        (!from_int && has_partial_vpin_overlap(st, sc->src, 16u)) ||
        ((two || fma) && has_partial_vpin_overlap(st, sc->lhs, 16u)) ||
        (fma && has_partial_vpin_overlap(st, sc->mask_reg, 16u)) ||
        (sc->mask && has_any_vpin_overlap(st, sc->control, 4u)) ||
        (sc->mask2 && has_any_vpin_overlap(st, sc->control2, 4u)))
        return 0;
    X64Buf *b = &st->buf;
    X64Fixup slow[9];
    unsigned nslow = 0;
    if (sc->mask) x64_control_check(st, b, sc->control, sc->mask, sc->expected, slow, &nslow);
    if (sc->mask2 && !sc->exact_ok) x64_control_check(st, b, sc->control2, sc->mask2, sc->expected2, slow, &nslow);
    x64_exact_begin(b, sc);

    if (to_int) {
        // CVTTSx2SI gives the "integer indefinite" (the sign bit alone) for a NaN and for what its
        // width does not hold. An unsigned result is converted as an int64: one that fits has no
        // high bits (32-bit) or no sign (64-bit); [2^63, 2^64) is left to the helper. What lies in
        // (-1, 0) after rounding to an integral value is a zero, here and in the guest.
        unsigned from = 0;
        emit_x64_scalar_load(st, b, d, 0, sc->src);
        if (sc->round_mode != IR_ROUND_ZERO) {
            x64_round_scalar(b, d, 2, sc->round_mode);
            from = 2;
        }
        int wide = sc->int64 || sc->int_unsigned;
        x64_cvttfp2si(b, wide, d, X64_RAX, from);
        if (!sc->int_unsigned) {
            if (wide) {
                x64_mov_ri64(b, X64_RCX, UINT64_C(0x8000000000000000));
                x64_cmp_rr(b, 1, X64_RAX, X64_RCX);
            } else {
                x64_cmp_ri(b, 0, X64_RAX, INT32_MIN);
            }
            slow[nslow++] = x64_jcc_placeholder(b, X64_E);
        } else if (sc->int64) {
            x64_test_rr(b, 1, X64_RAX, X64_RAX);
            slow[nslow++] = x64_jcc_placeholder(b, X64_S);
        } else {
            x64_mov_rr(b, 1, X64_RCX, X64_RAX);
            x64_shr_imm(b, 1, X64_RCX, 32);
            slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
        }
        x64_exact_end(b, sc, slow, &nslow);
        int dst_pin = find_exact_pin(st, sc->dst);
        if (dst_pin >= 0) x64_mov_rr(b, 1, st->pin_reg[dst_pin], X64_RAX);
        else x64_store_disp(b, 3, RX_STATE, (int32_t)sc->dst, X64_RAX);
        emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
        return 1;
    }

    if (from_int) {
        // Signed 32/64-bit, unsigned 32-bit (zero-extended to 64-bit), and unsigned 64-bit below
        // 2^63 convert directly via CVTSI2Sx. Optional fixed-point scaling by 2^-fbits (fbits <= 64)
        // is exact for all non-zero integers (well above the minimum normal).
        int src_pin = find_exact_pin(st, sc->src);
        if (src_pin >= 0) x64_mov_rr(b, sc->int64, X64_RAX, st->pin_reg[src_pin]);
        else x64_load_disp(b, sc->int64 ? 3 : 2, X64_RAX, RX_STATE, (int32_t)sc->src);
        if (sc->int64 && sc->int_unsigned) {
            x64_test_rr(b, 1, X64_RAX, X64_RAX);
            slow[nslow++] = x64_jcc_placeholder(b, X64_S);
        }
        x64_sse_pbin(b, 0xefu, 2, 2); // pxor: the other lanes are zero
        x64_cvtsi2fp(b, sc->int64 || sc->int_unsigned, d, 2, X64_RAX);
        if (sc->fbits) {
            if (d) {
                uint64_t scale = UINT64_C(0x3ff0000000000000) - ((uint64_t)sc->fbits << 52);
                x64_mov_ri64(b, X64_RCX, scale);
                x64_mov_to_xmm(b, 1, 3, X64_RCX);
            } else {
                uint32_t scale = 0x3f800000u - ((uint32_t)sc->fbits << 23);
                x64_mov_ri32(b, X64_RCX, scale);
                x64_mov_to_xmm(b, 0, 3, X64_RCX);
            }
            x64_fmul(b, d, 2, 3);
        }
    } else if (sc->op == IR_SIMD_ROUND) {
        // Raises nothing for a number (FRINTX's inexact is the front end's second guard word); the
        // zero it makes of a small number has the number's sign, also when ties go away from zero.
        emit_x64_scalar_load(st, b, d, 0, sc->src);
        x64_round_scalar(b, d, 2, sc->round_mode);
        x64_ucomi(b, d, 2, 2);
        slow[nslow++] = x64_jcc_placeholder(b, X64_P); // a NaN (or an infinity, ties away)
        if (sc->round_mode == IR_ROUND_NEAREST_AWAY) {
            x64_sse_pbin(b, 0x76u, 4, 4); // pcmpeqd: all ones
            x64_pshift_imm(b, d, 6, 4, d ? 63u : 31u);
            x64_sse_pbin(b, 0xdbu, 4, 0); // pand: x's sign
            x64_sse_pbin(b, 0xebu, 2, 4); // por
        }
    } else if (sc->op == IR_SIMD_MIN || sc->op == IR_SIMD_MAX) {
        // As the packed form: MAXSx(a, b) and MAXSx(b, a) differ only for two zeros (each gives its
        // second operand), so their AND is +0 unless both are -0 (MINSx: OR). NaNs go to the helper.
        emit_x64_scalar_load(st, b, d, 0, sc->lhs);
        emit_x64_scalar_load(st, b, d, 1, sc->src);
        x64_ucomi(b, d, 0, 1);
        slow[nslow++] = x64_jcc_placeholder(b, X64_P);
        x64_movdqa_rr(b, 2, 0);
        x64_movdqa_rr(b, 3, 1);
        x64_sse_bin(b, d, sc->op == IR_SIMD_MAX ? 0x5fu : 0x5du, 2, 1);
        x64_sse_bin(b, d, sc->op == IR_SIMD_MAX ? 0x5fu : 0x5du, 3, 0);
        x64_sse_pbin(b, sc->op == IR_SIMD_MAX ? 0xdbu : 0xebu, 2, 3);
    } else {
        // xmm2 = xmm0 op xmm1 (lhs and src), sqrt(xmm0) (src), or xmm0 * xmm1 + xmm2 (mask_reg, src
        // and the addend lhs), rounded once.
        emit_x64_scalar_load(st, b, d, 0, fma ? sc->mask_reg : sc->op == IR_SIMD_SQRT ? sc->src : sc->lhs);
        if (sc->op != IR_SIMD_SQRT) emit_x64_scalar_load(st, b, d, 1, sc->src);
        if (fma) emit_x64_scalar_load(st, b, d, 2, sc->lhs);
        else if (sc->op != IR_SIMD_SQRT) x64_movdqa_rr(b, 2, 0);
        switch (sc->op) {
        case IR_SIMD_ADD: x64_fadd(b, d, 2, 1); break;
        case IR_SIMD_SUB: x64_fsub(b, d, 2, 1); break;
        case IR_SIMD_MUL: x64_fmul(b, d, 2, 1); break;
        case IR_SIMD_DIV: x64_fdiv(b, d, 2, 1); break;
        case IR_SIMD_SQRT: x64_fsqrt(b, d, 2, 0); break;
        default: x64_vfma231s(b, d, sc->fma_kind, 2, 0, 1); break;
        }
        x64_mov_from_xmm(b, d, X64_RAX, 2);
        X64Fixup big = x64_scalar_is_big(b, d, X64_RAX);
        x64_scalar_test_zero(b, d, 16, X64_RAX);
        slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
        if (sc->op == IR_SIMD_MUL || sc->op == IR_SIMD_DIV || fma) { // an exact zero only of a zero operand
            x64_scalar_test_zero(b, d, 0, 0);
            if (sc->op == IR_SIMD_DIV) {
                slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
            } else {
                X64Fixup first = x64_jcc_placeholder(b, X64_E);
                x64_scalar_test_zero(b, d, 1, 0);
                slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
                x64_patch_fixup(b, first, x64_pos(b));
            }
        }
        x64_patch_fixup(b, big, x64_pos(b));
        x64_exact_end(b, sc, slow, &nslow);
        if (sc->negate) {
            x64_mov_ri64(b, X64_RCX, d ? UINT64_C(0x8000000000000000) : UINT64_C(0x80000000));
            x64_xor_rr(b, d, X64_RAX, X64_RCX);
        }
        x64_mov_to_xmm(b, d, 2, X64_RAX); // MOVD, MOVQ: the other lanes zero
        emit_x64_simd_store_q(st, b, sc->dst, 2);
        emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
        return 1;
    }
    x64_exact_end(b, sc, slow, &nslow);
    // Lane 0 of xmm2, the rest of the destination zero.
    if (from_int) {
        emit_x64_simd_store_q(st, b, sc->dst, 2);
    } else if (d) {
        x64_movq_rr(b, 2, 2);
        emit_x64_simd_store_q(st, b, sc->dst, 2);
    } else {
        x64_sse_pbin(b, 0xefu, 3, 3);
        x64_sse_bin(b, 0, 0x10u, 3, 2); // movss xmm3, xmm2: lane 0 alone
        emit_x64_simd_store_q(st, b, sc->dst, 3);
    }
    emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
    return 1;
}

static int emit_x64_simd_float(X64EmitState *st, const IrBlock *block, uint32_t op_idx, const IrOp *op,
                               const IrSimdCall *sc) {
    int pd = sc->lane64 != 0;
    int conv = sc->op == IR_SIMD_FROM_INT || sc->op == IR_SIMD_TO_INT;
    int product = sc->op == IR_SIMD_MUL || sc->op == IR_SIMD_FMA;
    if (sc->scalar) return sc->zero_rest ? emit_x64_simd_scalar(st, block, op_idx, op, sc) : 0; // x86's ADDSS: not yet
    if (sc->zero_rest || sc->negate) return 0;
    switch (sc->op) {
    case IR_SIMD_ADD: case IR_SIMD_SUB: case IR_SIMD_MUL: case IR_SIMD_DIV: case IR_SIMD_CMP: break;
    case IR_SIMD_MIN: case IR_SIMD_MAX: if (!sc->signed_zero) return 0; break; // x86's MINPS order: not yet
    case IR_SIMD_FMA:
        // VFMADD231 and the rest (host FMA); dst = mask_reg * src + dst is the only order taken.
        if (!(x64_host_features() & X64_FEAT_FMA) || sc->fma_order != 2u || sc->fma_kind > 3u) return 0;
        break;
    case IR_SIMD_FROM_INT: if (pd) return 0; break;
    case IR_SIMD_TO_INT: if (pd || !sc->truncate) return 0; break;
    case IR_SIMD_ROUND:
        if (!(x64_host_features() & X64_FEAT_SSE41) || sc->round_mode > IR_ROUND_NEAREST_AWAY) return 0;
        break;
    default: return 0;
    }
    if (sc->half && pd) return 0;
    if (sc->src_lane > (pd ? 2u : 4u) || sc->fbits > 32u || (sc->fbits && !conv) || (sc->int_unsigned && !conv))
        return 0;
    if (has_partial_vpin_overlap(st, sc->dst, 16u) || has_partial_vpin_overlap(st, sc->src, 16u) ||
        has_partial_vpin_overlap(st, sc->lhs, 16u) || has_any_vpin_overlap(st, sc->control, 4u) ||
        (sc->mask2 && has_any_vpin_overlap(st, sc->control2, 4u)) ||
        (sc->op == IR_SIMD_FMA && has_partial_vpin_overlap(st, sc->mask_reg, 16u)))
        return 0;
    X64Buf *b = &st->buf;
    X64Fixup slow[4];
    unsigned nslow = 0;
    unsigned lanes = pd ? 3u : sc->half ? 3u : 15u;

    // Comparisons of ordinary operands do not round and raise nothing: no control word for them.
    if (sc->op != IR_SIMD_CMP) {
        x64_control_check(st, b, sc->control, sc->mask, sc->expected, slow, &nslow);
        if (sc->mask2) x64_control_check(st, b, sc->control2, sc->mask2, sc->expected2, slow, &nslow);
    }
    if (conv) {
        // 2^-fbits (FROM_INT) or 2^fbits (TO_INT): scaling by it is exact for what the guard lets by.
        uint32_t scale = sc->op == IR_SIMD_FROM_INT ? 0x3f800000u - ((uint32_t)sc->fbits << 23)
                                                    : 0x3f800000u + ((uint32_t)sc->fbits << 23);
        emit_x64_simd_load_q(st, b, 1, sc->src);
        if (sc->op == IR_SIMD_FROM_INT) {
            x64_mov_ri32(b, X64_RAX, lanes); // every int32 converts; nearest rounding and IXC are checked
            if (sc->int_unsigned) {
                // (x >> 16) * 2^16 + (x & 0xffff): both terms exact, the sum the only rounding.
                x64_movdqa_rr(b, 3, 1);
                x64_pshift_imm(b, 0, 2, 3, 16);
                x64_cvtdq2ps(b, 3, 3);
                x64_bcast(b, 0, 4, UINT64_C(0x4780000047800000));
                x64_mulp(b, 0, 3, 4);
                x64_movdqa_rr(b, 2, 1);
                x64_pshift_imm(b, 0, 6, 2, 16);
                x64_pshift_imm(b, 0, 2, 2, 16);
                x64_cvtdq2ps(b, 2, 2);
                x64_addp(b, 0, 2, 3);
            } else {
                x64_cvtdq2ps(b, 2, 1);
            }
            if (sc->fbits) {
                x64_bcast(b, 0, 4, (uint64_t)scale * UINT64_C(0x100000001));
                x64_mulp(b, 0, 2, 4);
            }
        } else {
            // A normal number or a zero that truncates to an int32: |x| below 2^31, or for an
            // unsigned result x in (-1, 2^31) (CVTTPS2DQ makes 0 of what is in (-1, 0)).
            x64_lane_class(b, 0, 1, X64_LANE_ZERO | X64_LANE_NORMAL, X64_RAX);
            if (sc->fbits) {
                x64_bcast(b, 0, 4, (uint64_t)scale * UINT64_C(0x100000001));
                x64_mulp(b, 0, 1, 4);
            }
            x64_movdqa_rr(b, 3, 1);
            if (!sc->int_unsigned) {
                x64_pshift_imm(b, 0, 6, 3, 1);
                x64_pshift_imm(b, 0, 2, 3, 1);
            }
            x64_bcast(b, 0, 4, UINT64_C(0x4f0000004f000000));
            x64_cmpp(b, 0, 3, 4, 1); // |x| < 2^31 (x < 2^31)
            x64_movmskp(b, 0, X64_RDX, 3);
            x64_and_rr(b, 0, X64_RAX, X64_RDX);
            if (sc->int_unsigned) {
                x64_bcast(b, 0, 4, UINT64_C(0xbf800000bf800000));
                x64_cmpp(b, 0, 4, 1, 1); // -1 < x
                x64_movmskp(b, 0, X64_RDX, 4);
                x64_and_rr(b, 0, X64_RAX, X64_RDX);
            }
            x64_cvttps2dq(b, 2, 1);
        }
    } else if (sc->op == IR_SIMD_ROUND) {
        // Normal and zero lanes round without raising invalid/overflow/underflow (NaN/Inf/subnormal
        // go to the helper); bit 3 suppresses MXCSR.PE (FRINTX already guarded FPSR.IXC).
        static const uint8_t imm[4] = {0u, 1u, 2u, 3u};
        emit_x64_simd_load_q(st, b, 0, sc->src);
        x64_lane_class(b, pd, 0, X64_LANE_ZERO | X64_LANE_NORMAL, X64_RAX);
        if (sc->round_mode != IR_ROUND_NEAREST_AWAY) {
            x64_roundp(b, pd, 2, 0, (uint8_t)(imm[sc->round_mode] | 8u));
        } else {
            x64_roundp(b, pd, 2, 0, 3u | 8u);
            x64_movdqa_rr(b, 3, 0);
            x64_subp(b, pd, 3, 2);
            x64_addp(b, pd, 3, 3);
            x64_roundp(b, pd, 3, 3, 3u | 8u);
            x64_addp(b, pd, 2, 3);
            x64_sse_pbin(b, 0x76u, 4, 4); // pcmpeqd: all ones
            x64_pshift_imm(b, pd, 6, 4, pd ? 63u : 31u);
            x64_sse_pbin(b, 0xdbu, 4, 0); // pand: x's sign
            x64_sse_pbin(b, 0xebu, 2, 4); // por: preserve -0.0
        }
    } else if (sc->op == IR_SIMD_MIN || sc->op == IR_SIMD_MAX) {
        // Of numbers (NaNs go to the helper) MAXPS(a, b) and MAXPS(b, a) differ only for two zeros,
        // where each gives its second operand: their AND is +0 unless both are -0 (MINPS: OR).
        emit_x64_simd_load_q(st, b, 0, sc->lhs);
        emit_x64_simd_load_q(st, b, 1, sc->src);
        if (sc->src_lane) x64_broadcast_lane(b, pd, 1, sc->src_lane - 1u);
        x64_lane_ordered(b, pd, 0, 1, X64_RAX);
        x64_movdqa_rr(b, 2, 0);
        x64_movdqa_rr(b, 3, 1);
        if (sc->op == IR_SIMD_MAX) {
            x64_maxp(b, pd, 2, 1);
            x64_maxp(b, pd, 3, 0);
            x64_sse_pbin(b, 0xdbu, 2, 3); // pand
        } else {
            x64_minp(b, pd, 2, 1);
            x64_minp(b, pd, 3, 0);
            x64_sse_pbin(b, 0xebu, 2, 3); // por
        }
    } else {
        // FMA: xmm0 * xmm1 + xmm2 (the multiplicands mask_reg and src, the addend dst), else
        // xmm0 op xmm1 (lhs and src).
        int fma = sc->op == IR_SIMD_FMA;
        emit_x64_simd_load_q(st, b, 0, fma ? sc->mask_reg : sc->lhs);
        if (sc->rhs_zero) x64_sse_pbin(b, 0xefu, 1, 1);
        else emit_x64_simd_load_q(st, b, 1, sc->src);
        if (sc->src_lane) x64_broadcast_lane(b, pd, 1, sc->src_lane - 1u);
        x64_lane_class(b, pd, 0, X64_LANE_ZERO | X64_LANE_NORMAL, X64_RAX);
        x64_lane_class(b, pd, 1, sc->op == IR_SIMD_DIV ? X64_LANE_NORMAL : X64_LANE_ZERO | X64_LANE_NORMAL, X64_RSI);
        x64_and_rr(b, 0, X64_RAX, X64_RSI);
        if (fma) {
            emit_x64_simd_load_q(st, b, 2, sc->dst);
            x64_lane_class(b, pd, 2, X64_LANE_ZERO | X64_LANE_NORMAL, X64_RSI);
            x64_and_rr(b, 0, X64_RAX, X64_RSI);
        }
        // Zero operands, for the results that may be an exact zero: a product's factor (a fused
        // sum with one is the addend, exactly), a dividend.
        if (product || sc->op == IR_SIMD_DIV) {
            x64_lane_class(b, pd, 0, X64_LANE_ZERO, X64_RDI);
            if (product) {
                x64_lane_class(b, pd, 1, X64_LANE_ZERO, X64_RSI);
                x64_or_rr(b, 0, X64_RDI, X64_RSI);
            }
        }
        if (!fma) x64_movdqa_rr(b, 2, 0);
        switch (sc->op) {
        case IR_SIMD_ADD: x64_addp(b, pd, 2, 1); break;
        case IR_SIMD_SUB: x64_subp(b, pd, 2, 1); break;
        case IR_SIMD_MUL: x64_mulp(b, pd, 2, 1); break;
        case IR_SIMD_DIV: x64_divp(b, pd, 2, 1); break;
        case IR_SIMD_FMA: x64_vfma231p(b, pd, sc->fma_kind, 2, 0, 1); break;
        default: x64_cmpp(b, pd, 2, 1, (uint8_t)(sc->predicate & 7u)); break;
        }
        if (sc->op != IR_SIMD_CMP) {
            x64_lane_class(b, pd, 2, X64_LANE_BIG, X64_RSI);
            x64_lane_class(b, pd, 2, X64_LANE_ZERO, X64_R9);
            if (product || sc->op == IR_SIMD_DIV) x64_and_rr(b, 0, X64_R9, X64_RDI);
            x64_or_rr(b, 0, X64_RSI, X64_R9);
            x64_and_rr(b, 0, X64_RAX, X64_RSI);
        }
    }
    x64_and_ri(b, 0, X64_RAX, (int32_t)lanes);
    x64_cmp_ri(b, 0, X64_RAX, (int32_t)lanes);
    slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
    if (sc->half) x64_movq_rr(b, 2, 2);
    emit_x64_simd_store_q(st, b, sc->dst, 2);
    emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
    return 1;
}

// SHA-256 (IR_SIMD_SHA256, ir.h) with the SHA extensions; XMM0..XMM3 only. Arm keeps a state
// half as {a,b,c,d} and {e,f,g,h} (lane 0 = a) and does four rounds an instruction; SHA256RNDS2
// takes {f,e,b,a} ("ABEF", lane 0 = f) as its source, {h,g,d,c} as its destination, W+K of two
// rounds in XMM0's low lanes, and leaves the new ABEF in its destination; the old ABEF is then the
// new CDGH. So four rounds are two of them, with the halves exchanged and XMM0's high lanes moved
// down between, and one SHUFPS turns each layout into the other. The rounds are the same function
// (Ch, Maj, Sigma0, Sigma1 of FIPS 180-4), so the result is the helper's bit for bit. SHA256MSG1
// is SHA256SU0 as it is. SHA256MSG2 adds sigma1 of its source's high lanes (and of its own first
// results) to its destination, which SHA256SU1 holds as d + {n1,n2,n3,m0}: one PALIGNR and PADDD.
static void emit_x64_sha256(const X64EmitState *st, X64Buf *b, const IrSimdCall *sc) {
    switch (sc->sha_kind) {
    case IR_SHA256_HASH:
    case IR_SHA256_HASH2: {
        int h2 = sc->sha_kind == IR_SHA256_HASH2;
        emit_x64_simd_load_q(st, b, 1, h2 ? sc->lhs : sc->dst); // {a,b,c,d}
        emit_x64_simd_load_q(st, b, 2, h2 ? sc->dst : sc->lhs); // {e,f,g,h}
        emit_x64_simd_load_q(st, b, 0, sc->src);                // W+K
        x64_movdqa_rr(b, 3, 2);
        x64_shufps(b, 3, 1, 0x11u);     // XMM3 = {f,e,b,a}: ABEF
        x64_shufps(b, 2, 1, 0xbbu);     // XMM2 = {h,g,d,c}: CDGH
        x64_sha_0f38(b, 0xcbu, 2, 3);   // two rounds: XMM2 = ABEF, XMM3 = CDGH
        x64_pshufd(b, 0, 0, 0x0eu);     // W+K of rounds 3 and 4 into the low lanes
        x64_sha_0f38(b, 0xcbu, 3, 2);   // two rounds: XMM3 = ABEF, XMM2 = CDGH
        x64_shufps(b, 3, 2, h2 ? 0x11u : 0xbbu); // {e,f,g,h} or {a,b,c,d}
        emit_x64_simd_store_q(st, b, sc->dst, 3);
        return;
    }
    case IR_SHA256_SU0:
        emit_x64_simd_load_q(st, b, 0, sc->dst);
        emit_x64_simd_load_q(st, b, 1, sc->lhs);
        x64_sha_0f38(b, 0xccu, 0, 1);
        emit_x64_simd_store_q(st, b, sc->dst, 0);
        return;
    default: // IR_SHA256_SU1
        emit_x64_simd_load_q(st, b, 0, sc->dst);
        emit_x64_simd_load_q(st, b, 1, sc->lhs);
        emit_x64_simd_load_q(st, b, 2, sc->src);
        x64_movdqa_rr(b, 3, 2);
        x64_palignr(b, 3, 1, 4u);     // {n1,n2,n3,m0}
        x64_paddd(b, 3, 0);
        x64_sha_0f38(b, 0xcdu, 3, 2);
        emit_x64_simd_store_q(st, b, sc->dst, 3);
        return;
    }
}

static int emit_x64_try_simd_call(X64EmitState *st, const IrBlock *block, uint32_t op_idx, const IrOp *op) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    IrSimdCall sc;
    if (!block->guest || !block->guest->simd_call ||
        op->a >= block->nops || op->b >= block->nops || op->c >= block->nops ||
        block->ops[op->a].op != IR_CONST || block->ops[op->b].op != IR_CONST || block->ops[op->c].op != IR_CONST ||
        !block->guest->simd_call(h->id, block->ops[op->a].imm, block->ops[op->b].imm, block->ops[op->c].imm, &sc))
        return 0;
    if (has_partial_vpin_overlap(st, sc.dst, 16u) || has_partial_vpin_overlap(st, sc.src, 16u))
        return 0;

    uint32_t feats = x64_host_features();
    X64Buf *b = &st->buf;
    IrType ty = (IrType)op->ty;

    if (sc.op == IR_SIMD_CRC32) {
        if (!(feats & X64_FEAT_SSE42) || sc.blend_shift > 3u || has_any_vpin_overlap(st, sc.src, 16u)) return 0;
        x64_load_disp(b, 2, X64_RAX, RX_STATE, (int32_t)(sc.src + 8u));
        x64_load_disp(b, sc.blend_shift, X64_RCX, RX_STATE, (int32_t)sc.src);
        x64_crc32(b, sc.blend_shift, X64_RAX, X64_RCX);
        if (ty != IR_VOID) {
            emit_mask_int(b, ty, X64_RAX);
            emit_store_val_st(st, X64_RAX, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_AES) {
        if (!(feats & X64_FEAT_AES) || sc.aes_kind > 7u) return 0;
        static const uint8_t aes_ops[5] = {0xdcu, 0xddu, 0xdeu, 0xdfu, 0xdbu};
        if (sc.aes_kind == 4u) {
            emit_x64_simd_load_q(st, b, 1, sc.src);
            x64_sse_0f38(b, 0xdbu, 0, 1);
        } else if (sc.aes_kind == 5u || sc.aes_kind == 6u) { // ARM64 AESE / AESD
            emit_x64_simd_load_q(st, b, 0, sc.dst);
            emit_x64_simd_load_q(st, b, 1, sc.src);
            x64_sse_pbin(b, 0xefu, 0, 1); // pxor xmm0, xmm1
            x64_sse_pbin(b, 0xefu, 1, 1); // zero round key
            x64_sse_0f38(b, sc.aes_kind == 5u ? 0xddu : 0xdfu, 0, 1); // aesenclast / aesdeclast
        } else if (sc.aes_kind == 7u) { // ARM64 AESMC: AESENC(AESDECLAST(src, 0), 0) = MixColumns(src)
            emit_x64_simd_load_q(st, b, 0, sc.src);
            x64_sse_pbin(b, 0xefu, 1, 1);
            x64_sse_0f38(b, 0xdfu, 0, 1);
            x64_sse_0f38(b, 0xdcu, 0, 1);
        } else {
            emit_x64_simd_load_q(st, b, 0, sc.dst);
            emit_x64_simd_load_q(st, b, 1, sc.src);
            x64_sse_0f38(b, aes_ops[sc.aes_kind], 0, 1);
        }
        emit_x64_simd_store_q(st, b, sc.dst, 0);
        if (ty != IR_VOID) {
            x64_mov_ri32(b, X64_RAX, 0);
            emit_store_val_st(st, X64_RAX, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_FP16) {
        if (!(feats & X64_FEAT_F16C) || sc.sha_kind > IR_F16_SCALAR_CMP ||
            has_partial_vpin_overlap(st, sc.lhs, 16u) ||
            (sc.sha_kind == IR_F16_SCALAR_CMP && has_any_vpin_overlap(st, sc.dst, 16u)) ||
            (sc.mask && has_any_vpin_overlap(st, sc.control, 4u)) ||
            (sc.mask2 && has_any_vpin_overlap(st, sc.control2, 4u)))
            return 0;
        X64Fixup slow[4];
        unsigned nslow = 0;
        if (sc.mask) x64_control_check(st, b, sc.control, sc.mask, sc.expected, slow, &nslow);
        if (sc.mask2) x64_control_check(st, b, sc.control2, sc.mask2, sc.expected2, slow, &nslow);
        if (sc.sha_kind == IR_F16_SCALAR_CMP) {
            emit_x64_simd_load_q(st, b, 0, sc.lhs);
            x64_vcvtph2ps(b, 0, 0);
            if (sc.rhs_zero) {
                x64_sse_pbin(b, 0xefu, 1, 1);
            } else {
                emit_x64_simd_load_q(st, b, 1, sc.src);
                x64_vcvtph2ps(b, 1, 1);
            }
            x64_mov_ri32(b, X64_RAX, 0);
            x64_mov_ri32(b, X64_RCX, 0);
            x64_mov_ri32(b, X64_RDX, 0);
            x64_ucomi(b, 0, 0, 1);
            slow[nslow++] = x64_jcc_placeholder(b, X64_P); // NaN -> helper
            x64_setcc(b, X64_B, X64_RAX);  // N = lt
            x64_setcc(b, X64_E, X64_RCX);  // Z = eq
            x64_setcc(b, X64_AE, X64_RDX); // C = !lt
            x64_store_disp(b, 2, RX_STATE, (int32_t)sc.dst, X64_RAX);
            x64_store_disp(b, 2, RX_STATE, (int32_t)(sc.dst + 4u), X64_RCX);
            x64_store_disp(b, 2, RX_STATE, (int32_t)(sc.dst + 8u), X64_RDX);
            x64_mov_ri32(b, X64_RAX, 0);
            x64_store_disp(b, 2, RX_STATE, (int32_t)(sc.dst + 12u), X64_RAX);
            emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
            return 1;
        }
        if (sc.sha_kind == IR_F16_SCALAR_TO_F32 || sc.sha_kind == IR_F16_SCALAR_TO_F64) {
            emit_x64_simd_load_q(st, b, 0, sc.src);
            x64_vcvtph2ps(b, 2, 0);
            x64_ucomi(b, 0, 2, 2);
            slow[nslow++] = x64_jcc_placeholder(b, X64_P); // NaN -> helper
            if (sc.sha_kind == IR_F16_SCALAR_TO_F64) {
                x64_cvtss2sd(b, 2, 2);
                x64_movq_rr(b, 2, 2);
                emit_x64_simd_store_q(st, b, sc.dst, 2);
            } else {
                x64_sse_pbin(b, 0xefu, 3, 3);
                x64_sse_bin(b, 0, 0x10u, 3, 2); // movss xmm3, xmm2: lane 0 alone
                emit_x64_simd_store_q(st, b, sc.dst, 3);
            }
            emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
            return 1;
        }
        if (sc.sha_kind == IR_F16_VEC_TO_F32_LO || sc.sha_kind == IR_F16_VEC_TO_F32_HI) {
            emit_x64_simd_load_q(st, b, 0, sc.src);
            if (sc.sha_kind == IR_F16_VEC_TO_F32_HI) x64_psrldq(b, 0, 8u);
            x64_vcvtph2ps(b, 2, 0);
            x64_movdqa_rr(b, 3, 2);
            x64_cmpp(b, 0, 3, 2, 7u); // CMPORDPS: all 1s iff non-NaN
            x64_movmskp(b, 0, X64_RAX, 3);
            x64_cmp_ri(b, 0, X64_RAX, 15);
            slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
            emit_x64_simd_store_q(st, b, sc.dst, 2);
            emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
            return 1;
        }
        // IR_F16_VEC_FROM_F32_LO / HI (FCVTN / FCVTN2): allow +-0.0 or normal strictly in FP16 normal range
        // [2^-14, 65504.0), i.e. abs_bits == 0 or 0x38800000 <= abs_bits < 0x477fe000.
        emit_x64_simd_load_q(st, b, 0, sc.src);
        x64_movdqa_rr(b, 1, 0);
        x64_pshift_imm(b, 0, 6, 1, 1); // pslld 1
        x64_pshift_imm(b, 0, 2, 1, 1); // psrld 1 -> abs_bits (non-negative int32)
        x64_movdqa_rr(b, 3, 1);
        x64_sse_pbin(b, 0xefu, 4, 4); // zero
        x64_sse_pbin(b, 0x76u, 3, 4); // pcmpeqd: abs_bits == 0
        x64_movdqa_rr(b, 2, 1);
        x64_bcast(b, 0, 4, UINT64_C(0x387fffff387fffff));
        x64_sse_pbin(b, 0x66u, 2, 4); // pcmpgtd: abs_bits >= 0x38800000
        x64_bcast(b, 0, 4, UINT64_C(0x477fe000477fe000));
        x64_sse_pbin(b, 0x66u, 4, 1); // pcmpgtd: 0x477fe000 > abs_bits
        x64_sse_pbin(b, 0xdbu, 2, 4); // in_range
        x64_sse_pbin(b, 0xebu, 3, 2); // zero || in_range
        x64_movmskp(b, 0, X64_RAX, 3);
        x64_cmp_ri(b, 0, X64_RAX, 15);
        slow[nslow++] = x64_jcc_placeholder(b, X64_NE);
        x64_vcvtps2ph(b, 2, 0, 0u); // round to nearest even, high 64 bits zeroed
        if (sc.sha_kind == IR_F16_VEC_FROM_F32_HI) {
            emit_x64_simd_load_q(st, b, 3, sc.dst);
            x64_sse_pbin(b, 0x6cu, 3, 2); // punpcklqdq: keep low 64 of dst, place 4H in high 64
            emit_x64_simd_store_q(st, b, sc.dst, 3);
        } else {
            emit_x64_simd_store_q(st, b, sc.dst, 2);
        }
        emit_x64_simd_guarded_end(st, block, op_idx, op, slow, nslow);
        return 1;
    }

    if (sc.op == IR_SIMD_SHA256) {
        if (!(feats & X64_FEAT_SHA) || !(feats & X64_FEAT_SSSE3) || sc.sha_kind > IR_SHA256_SU1 ||
            has_partial_vpin_overlap(st, sc.lhs, 16u))
            return 0;
        emit_x64_sha256(st, b, &sc);
        if (ty != IR_VOID) {
            x64_mov_ri32(b, X64_RAX, 0);
            emit_store_val_st(st, X64_RAX, op_idx);
        }
        return 1;
    }

    if (sc.op == IR_SIMD_CLMUL) {
        if (!(feats & X64_FEAT_PCLMUL)) return 0;
        emit_x64_simd_load_q(st, b, 0, sc.dst);
        emit_x64_simd_load_q(st, b, 1, sc.src);
        x64_pclmulqdq(b, 0, 1, sc.clmul_imm);
        emit_x64_simd_store_q(st, b, sc.dst, 0);
        if (ty != IR_VOID) {
            x64_mov_ri32(b, X64_RAX, 0);
            emit_store_val_st(st, X64_RAX, op_idx);
        }
        return 1;
    }

    return emit_x64_simd_float(st, block, op_idx, op, &sc);
}

static int IR_JIT_ABI ir_x64_helper_op_nofast(const IrBlock *b, uint32_t op_idx, void *state, const IrMemory *mem,
                                              IrExit *exit, uint64_t *values) {
    return ir_x64_helper_op(b, op_idx, state, mem, exit, values, NULL);
}

static int IR_JIT_ABI ir_x64_helper_op_fast(const IrBlock *b, uint32_t op_idx, void *state, const IrMemory *mem,
                                            IrJitFastCtx *fast) {
    return ir_x64_helper_op(b, op_idx, state, mem, fast->exit, fast->values, fast);
}

static void emit_call_op_helper(X64EmitState *e, const IrBlock *block, uint32_t op_idx, int can_fault) {
    X64Buf *b = &e->buf;
    emit_x64_vpins_spill(e);
    emit_x64_ptr(e, X64_RDI, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_X64);
    x64_mov_ri32(b, X64_RSI, op_idx);
    x64_mov_rr(b, 1, X64_RDX, RX_STATE);
    emit_load_mem(e, X64_RCX);
    if (e->with_fast) {
        x64_mov_rr(b, 1, X64_R8, RX_FAST);
        emit_x64_ptr(e, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_op_fast, IR_JIT_RELOC_EXE_X64);
    } else {
        x64_mov_rr(b, 1, X64_R8, RX_EXIT);
        x64_mov_rr(b, 1, X64_R9, RX_VALS);
        emit_x64_ptr(e, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_op_nofast, IR_JIT_RELOC_EXE_X64);
    }
    x64_call_reg(b, X64_RAX);
    if (can_fault) {
        x64_test_rr(b, 0, X64_RAX, X64_RAX);
        push_exit_no_spill(e, x64_jcc_placeholder(b, X64_NE));
    }
    emit_x64_vpins_load(e);
}

// Leaves the block for the guest address `target_pc` (const_target) or the one in `target_reg`:
// writes the PC and, where the exit may chain (with_fast), goes on in the next block's code without
// returning, when the thread has a budget left and knows the block; else fills the IrExit and falls
// through to the caller's jump to the epilogue. Emitted code is never changed once made, so the
// next block is found through the thread's data (ir_jit_fast.h):
//   - a direct exit, through its link slot `link` (IR_JIT_LINK_*): compare the target, jump;
//   - a call first pushes the block at its return address, as its slot IR_JIT_LINK_OTHER has it,
//     on the return stack (an empty slot pushes an entry no return matches);
//   - a return, through the top of the return stack if that is where it goes, else the chain table;
//   - any other indirect jump, through its slot (the target it went to last), else the chain table.
// A direct exit whose slot holds another target, and an indirect one whose slot is empty, leave
// the slot's index in link_req and return: ir_jit_run fills it with the block it runs next.
// The budget is taken first (one subtraction in memory, undone when the exit then returns after
// all), so an exit without one touches nothing else: no slot, no stack (ir_jit_run pushes the return
// of a call that left so).
// A side exit (IR_EXIT_IF) runs with the block's values in their registers: only RAX, RCX and RDX
// are used unless the exit is the terminator's (a call or an indirect jump always is), which may
// use RSI as well.
static void emit_x64_jump_or_chain(X64EmitState *st, const IrBlock *block, int with_fast,
                                   int const_target, uint64_t target_pc, unsigned target_reg,
                                   uint8_t hint, uint64_t ret_pc, uint32_t insn, uint32_t link) {
    X64Buf *b = &st->buf;
    unsigned pc_reg = target_reg;
    if (const_target) {
        pc_reg = X64_RAX;
        emit_x64_guest_addr(st, pc_reg, target_pc);
    } else if (pc_reg != X64_RAX) {
        x64_mov_rr(b, 1, X64_RAX, pc_reg);
        pc_reg = X64_RAX;
    }
    x64_store_disp(b, 3, RX_STATE, (int32_t)block->guest->pc_offset, pc_reg);

    if (with_fast) {
        const int32_t budget_off = (int32_t)offsetof(IrJitFastCtx, budget);
        const int32_t top_off = (int32_t)offsetof(IrJitFastCtx, ras_top);
        const int32_t ras_off = (int32_t)offsetof(IrJitFastCtx, ras);
        const int32_t chain_off = (int32_t)offsetof(IrJitFastCtx, chain);
        const uint32_t at = ir_jit_link_at(block, link);
        const int32_t slot = (int32_t)(at * (uint32_t)sizeof(IrJitLink));
        X64Fixup f_ask = {0}, f_miss = {0};
        int ask = 0, miss = 0;

        x64_alu_mi8(b, 5, 1, RX_FAST, budget_off, 1); // budget -= 1; it was 0: carry
        X64Fixup f_no_budget = x64_jcc_placeholder(b, X64_B);

        if (hint == IR_HINT_CALL && ret_pc != 0) {
            // ras[++top] = {the return slot's key - 1 (the PC; of an empty slot ~0), its body}
            const int32_t ret_slot = (int32_t)(ir_jit_link_at(block, IR_JIT_LINK_OTHER) * (uint32_t)sizeof(IrJitLink));
            x64_load_disp(b, 3, X64_RDX, RX_FAST, (int32_t)offsetof(IrJitFastCtx, links));
            x64_load_disp(b, 2, X64_RSI, RX_FAST, top_off);
            x64_load_disp(b, 3, X64_RCX, X64_RDX, ret_slot);
            x64_add_ri(b, 0, X64_RSI, 1);
            x64_and_ri(b, 0, X64_RSI, IR_JIT_RAS_SIZE - 1);
            x64_sub_ri(b, 1, X64_RCX, 1);
            x64_store_disp(b, 2, RX_FAST, top_off, X64_RSI);
            x64_shl_imm(b, 1, X64_RSI, 4);
            x64_add_rr(b, 1, X64_RSI, RX_FAST);
            x64_store_disp(b, 3, X64_RSI, ras_off, X64_RCX);
            x64_load_disp(b, 3, X64_RCX, X64_RDX, ret_slot + 8);
            x64_store_disp(b, 3, X64_RSI, ras_off + 8, X64_RCX);
        }

        if (!const_target && hint == IR_HINT_RETURN) {
            // The return stack's top, when it is where this goes: popped, and its body entered. An
            // entry with a PC a return can have was pushed from a filled slot, so it has a body.
            x64_load_disp(b, 2, X64_RCX, RX_FAST, top_off);
            x64_mov_rr(b, 0, X64_RSI, X64_RCX);
            x64_shl_imm(b, 1, X64_RSI, 4);
            x64_add_rr(b, 1, X64_RSI, RX_FAST);
            x64_alu_rm(b, 0x3bu, 1, pc_reg, X64_RSI, ras_off);
            X64Fixup f_ras_miss = x64_jcc_placeholder(b, X64_NE);
            x64_sub_ri(b, 0, X64_RCX, 1);
            x64_and_ri(b, 0, X64_RCX, IR_JIT_RAS_SIZE - 1);
            x64_store_disp(b, 2, RX_FAST, top_off, X64_RCX);
            x64_jmp_mem(b, X64_RSI, ras_off + 8);
            x64_patch_fixup(b, f_ras_miss, x64_pos(b));
        } else {
            x64_load_disp(b, 3, X64_RDX, RX_FAST, (int32_t)offsetof(IrJitFastCtx, links));
            x64_lea(b, 1, X64_RCX, pc_reg, 1);
            x64_alu_rm(b, 0x3bu, 1, X64_RCX, X64_RDX, slot);
            X64Fixup f_other = x64_jcc_placeholder(b, X64_NE);
            x64_jmp_mem(b, X64_RDX, slot + 8);
            if (const_target) {
                f_ask = f_other;
                ask = 1;
            } else {
                // Another target than last time goes by the chain table; only an empty slot asks.
                x64_patch_fixup(b, f_other, x64_pos(b));
                x64_alu_mi8(b, 7, 1, X64_RDX, slot, 0);
                f_ask = x64_jcc_placeholder(b, X64_E);
                ask = 1;
            }
        }
        if (!const_target) {
            emit_x64_chain_entry(b, X64_RDX, pc_reg);
            x64_alu_rm(b, 0x3bu, 1, pc_reg, X64_RDX, chain_off);
            f_miss = x64_jcc_placeholder(b, X64_NE);
            miss = 1;
            x64_jmp_mem(b, X64_RDX, chain_off + 8);
        }
        if (ask) {
            x64_patch_fixup(b, f_ask, x64_pos(b));
            x64_mov_mi(b, 2, RX_FAST, (int32_t)offsetof(IrJitFastCtx, link_req), at + 1u);
        }
        // Not chained after all: the budget is as it was (without one it went from 0 to ~0).
        if (miss) x64_patch_fixup(b, f_miss, x64_pos(b));
        x64_patch_fixup(b, f_no_budget, x64_pos(b));
        x64_alu_mi8(b, 0, 1, RX_FAST, budget_off, 1);
    }

    unsigned ex = st->npinned ? X64_RDX : RX_EXIT;
    if (st->npinned) emit_load_exit(st, ex);
    uint64_t hdr = (uint64_t)IR_EXIT_JUMP | ((uint64_t)hint << 16);
    x64_mov_ri64(b, X64_RCX, hdr);
    x64_store_disp(b, 3, ex, 0, X64_RCX);
    x64_mov_ri32(b, X64_RCX, insn);
    x64_store_disp(b, 2, ex, (int32_t)offsetof(IrExit, insn), X64_RCX);
    x64_store_disp(b, 3, ex, (int32_t)offsetof(IrExit, pc), pc_reg);
    x64_mov_ri32(b, X64_RCX, 0);
    x64_store_disp(b, 3, ex, (int32_t)offsetof(IrExit, info), X64_RCX);
}

static void emit_x64_sync_loop_budget(X64EmitState *st) {
    if (!st->has_self_loop) return;
    X64Buf *b = &st->buf;
    x64_test_rr(b, 1, RX_LOOP_B, RX_LOOP_B);
    X64Fixup f_neg = x64_jcc_placeholder(b, X64_S);
    x64_store_disp(b, 3, RX_FAST, (int32_t)offsetof(IrJitFastCtx, budget), RX_LOOP_B);
    x64_mov_ri64(b, RX_LOOP_B, ~UINT64_C(1)); // RX_LOOP_B = -2
    x64_patch_fixup(b, f_neg, x64_pos(b));
}

static void emit_x64_self_loop_latch(X64EmitState *st, const IrBlock *block, size_t loop_top,
                                     uint8_t hint, uint32_t insn) {
    X64Buf *b = &st->buf;
    x64_sub_ri(b, 1, RX_LOOP_B, 1);
    x64_jcc_to(b, X64_GE, loop_top);

    x64_cmp_ri(b, 1, RX_LOOP_B, -1);
    X64Fixup f_skip_zero = x64_jcc_placeholder(b, X64_NE);
    x64_mov_ri32(b, X64_RCX, 0);
    x64_store_disp(b, 3, RX_FAST, (int32_t)offsetof(IrJitFastCtx, budget), X64_RCX);
    x64_patch_fixup(b, f_skip_zero, x64_pos(b));

    unsigned ex = st->npinned ? X64_RDX : RX_EXIT;
    if (st->npinned) emit_load_exit(st, ex);
    emit_x64_guest_addr(st, X64_RAX, block->pc);
    x64_store_disp(b, 3, RX_STATE, (int32_t)block->guest->pc_offset, X64_RAX);
    uint64_t hdr = (uint64_t)IR_EXIT_JUMP | ((uint64_t)hint << 16);
    x64_mov_ri64(b, X64_RCX, hdr);
    x64_store_disp(b, 3, ex, 0, X64_RCX);
    x64_mov_ri32(b, X64_RCX, insn);
    x64_store_disp(b, 2, ex, (int32_t)offsetof(IrExit, insn), X64_RCX);
    x64_store_disp(b, 3, ex, (int32_t)offsetof(IrExit, pc), X64_RAX);
    x64_mov_ri32(b, X64_RCX, 0);
    x64_store_disp(b, 3, ex, (int32_t)offsetof(IrExit, info), X64_RCX);
}

static void emit_x64_fp_nan_canon(X64Buf *b, int is64, unsigned dst_gpr, unsigned xmm) {
    x64_ucomi(b, is64, xmm, xmm); // PF=1 (X64_P) iff xmm is NaN
    x64_mov_from_xmm(b, is64, dst_gpr, xmm);
    if (is64) x64_mov_ri64(b, X64_RCX, IR_F64_NAN);
    else x64_mov_ri32(b, X64_RCX, (uint32_t)IR_F32_NAN);
    x64_cmovcc(b, X64_P, is64, dst_gpr, X64_RCX);
}

static void emit_x64_store_state_body(X64Buf *b, unsigned dst_base, int32_t env_off,
                                      uint32_t state_off, uint8_t state_bytes) {
    if (state_bytes == 16u) {
        // Two 8-byte copies through a register (RDX is scratch at every caller): the state's 16
        // bytes are as a rule two 8-byte values just stored (a pair of X or D registers), which one
        // 16-byte load could not take from the store buffer and would wait for. The host page was
        // found whole and writable before this runs, so neither half can fault.
        x64_load_disp(b, 3, X64_RDX, RX_STATE, (int32_t)state_off);
        x64_store_disp(b, 3, dst_base, env_off, X64_RDX);
        x64_load_disp(b, 3, X64_RDX, RX_STATE, (int32_t)(state_off + 8u));
        x64_store_disp(b, 3, dst_base, env_off + 8, X64_RDX);
        return;
    }
    x64_movdqu_load_disp(b, 0, RX_STATE, (int32_t)state_off);
    x64_movdqu_store_disp(b, dst_base, env_off, 0);
    if (state_bytes == 32u) {
        x64_movdqu_load_disp(b, 1, RX_STATE, (int32_t)(state_off + 16u));
        x64_movdqu_store_disp(b, dst_base, env_off + 16, 1);
    }
}

// The fast lane's probe for a scalar LOAD or STORE that leads its envelope or stands alone: RAX =
// the envelope's first guest address (the operation's address less env->off), RCX = the host delta
// of the extent it lies in; outside every extent the code goes to the operation's stub (the
// returned fixup), which wants that RAX. Uses RDX.
static X64Fixup emit_x64_ext_probe(X64EmitState *st, IrValue addr, const IrJitMemEnv *env) {
    X64Buf *b = &st->buf;
    int32_t ext_off = env->is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                    : (int32_t)offsetof(IrJitFastCtx, rw_ext);
    int32_t back = env->role == IR_JIT_ENV_LEADER ? (int32_t)env->off : 0;
    int ra = x64_val_reg(st, addr);
    if (ra >= 0 && back != 0) {
        x64_lea(b, 1, X64_RAX, (unsigned)ra, -back);
    } else {
        emit_load_val_st(st, X64_RAX, addr);
        if (back != 0) x64_sub_ri(b, 1, X64_RAX, back);
    }
    x64_mov_rr(b, 1, X64_RDX, X64_RAX);
    x64_alu_rm(b, 0x2bu, 1, X64_RDX, RX_FAST, ext_off);     // sub rdx, [ext.base]
    x64_alu_rm(b, 0x3bu, 1, X64_RDX, RX_FAST, ext_off + 8); // cmp rdx, [ext.limit256]
    X64Fixup f_entry = x64_jcc_placeholder(b, X64_AE);
    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
    return f_entry;
}

// ---- Accesses at the guest's own address (IrBlock.direct) --------------------------------------------
//
// The host's page tables check them: no TLB, no extent. A host fault takes the thread to the access's
// stub (ir_x64_direct_fault), where the state is what the C slow path wants, since nothing an access
// does before it faults is seen: a load has not written its register, and a store of 16 or 32 bytes
// that did its first part is done again whole. The fault handler finds the stub from the bytes before
// the instruction that faulted, which are one of
//     jnz STUB         the address's range check, whose target has the fault's entry 5 bytes before it
//     nop [rax + REL]  7 bytes, with the distance to the fault's entry as its displacement
// so nothing may come between them and the access.
//
// Below IR_DIRECT_BITS everything is the guest's; above is the worker. The leader of an envelope
// (IrJitMemEnv) checks its own address and leaves it at [RSP] as the guest made it, which is what a
// fault tells the guest; its followers reach less than IR_JIT_ENV_MAX_SPAN bytes to either side of
// it (from the first bytes of memory, to the last, which is never the program's). A leader whose
// address is out of the guest's memory leaves the block: no follower runs after it. Where the code
// of one ends, RAX holds the address without the top byte for a follower that comes at once.

// dst = the address in `src` without its top byte.
static void emit_x64_strip_tag(X64Buf *b, unsigned dst, unsigned src) {
    if (dst != src) x64_mov_rr(b, 1, dst, src);
    x64_shl_imm(b, 1, dst, 8);
    x64_shr_imm(b, 1, dst, 8);
}

static void emit_x64_direct_mark(X64EmitState *st, X64MemStub *s) {
    X64Buf *b = &st->buf;
    if (s->nmarks >= sizeof(s->marks) / sizeof(s->marks[0])) {
        b->error = 1;
        return;
    }
    x64_u8(b, 0x0fu);
    x64_u8(b, 0x1fu);
    x64_u8(b, 0x80u);
    s->marks[s->nmarks++] = (X64Fixup){x64_pos(b)};
    x64_u32(b, 0);
}

// The access of `s` at [base + off]. With `check`, base is RAX and is checked first. Uses RDX, and
// RCX when it is not the base.
static void emit_x64_direct_access(X64EmitState *st, X64MemStub *s, unsigned base, int32_t off, int check) {
    X64Buf *b = &st->buf;
    const IrOp *op = &st->block->ops[s->op_idx];
    const unsigned scratch = base == X64_RCX ? X64_RDX : X64_RCX;
    int32_t imm = 0;
    int is_imm = 0, value = -1;
    unsigned vb = 0;
    if (s->is_store_state && s->state_bytes == 16u) {
        x64_load_disp(b, 3, scratch, RX_STATE, (int32_t)s->state_off); // two halves: emit_x64_store_state_body
    } else if (s->is_store_state) {
        x64_movdqu_load_disp(b, 0, RX_STATE, (int32_t)s->state_off);
        x64_movdqu_load_disp(b, 1, RX_STATE, (int32_t)(s->state_off + 16u));
    } else if (s->is_store && s->is_v128) {
        vb = emit_x64_get_v128(st, 0, op->b);
    } else if (s->is_store) {
        is_imm = x64_val_imm(st, op->b, (IrType)op->sty == IR_I64, &imm);
        value = x64_val_reg(st, op->b);
        if (!is_imm && value < 0) {
            emit_load_val_st(st, scratch, op->b);
            value = (int)scratch;
        }
    }
    if (check) {
        x64_mov_rr(b, 1, X64_RDX, base);
        x64_shr_imm(b, 1, X64_RDX, IR_DIRECT_BITS);
        s->f_entry = x64_jcc_placeholder(b, X64_NE);
    } else {
        emit_x64_direct_mark(st, s);
    }
    if (s->is_store_state && s->state_bytes == 16u) {
        x64_store_disp(b, 3, base, off, scratch);
        x64_load_disp(b, 3, scratch, RX_STATE, (int32_t)(s->state_off + 8u));
        emit_x64_direct_mark(st, s);
        x64_store_disp(b, 3, base, off + 8, scratch);
    } else if (s->is_store_state) {
        x64_movdqu_store_disp(b, base, off, 0);
        emit_x64_direct_mark(st, s);
        x64_movdqu_store_disp(b, base, off + 16, 1);
    } else if (s->is_v128 && s->is_store) {
        x64_movdqu_store_disp(b, base, off, vb);
    } else if (s->is_v128) {
        unsigned vd = emit_x64_dst_v128(st, 0, s->op_idx);
        x64_movdqu_load_disp(b, vd, base, off);
        emit_x64_store_v128(st, s->op_idx, vd);
    } else if (s->is_store) {
        if (is_imm) x64_mov_mi(b, s->sz, base, off, (uint32_t)imm);
        else x64_store_disp(b, s->sz, base, off, (unsigned)value);
    } else {
        unsigned dst = st->ra.reg_of[s->op_idx] >= 0 ? (unsigned)st->ra.reg_of[s->op_idx] : X64_RAX;
        x64_load_disp(b, s->sz, dst, base, off);
        emit_store_val_st(st, dst, s->op_idx);
    }
}

static int x64_direct_is_checked(const X64EmitState *st, uint32_t v) {
    uint32_t canon = v < st->block->nops ? st->ra.alias[v] : v;
    for (uint8_t k = 0; k < st->direct_checked_n; ++k) {
        if (st->direct_checked[k] == canon) return 1;
    }
    return 0;
}

static void x64_direct_mark_checked(X64EmitState *st, uint32_t v) {
    uint32_t canon = v < st->block->nops ? st->ra.alias[v] : v;
    if (st->direct_checked_n < 8u && !x64_direct_is_checked(st, canon)) {
        st->direct_checked[st->direct_checked_n++] = canon;
    }
}

// Operation `s.op_idx`, a LOAD, STORE or STORE_STATE of the fast lane.
static void emit_x64_direct_op(X64EmitState *st, X64MemStub s) {
    X64Buf *b = &st->buf;
    const IrOp *op = &st->block->ops[s.op_idx];
    s.direct = 1;
    s.env = st->env[s.op_idx];
    if (s.env.role == IR_JIT_ENV_FOLLOWER) {
        s.direct_off = (int32_t)s.env.off - st->direct_lead;
        const unsigned base = st->direct_rax == x64_pos(b) ? X64_RAX : X64_RCX;
        if (base == X64_RCX) {
            x64_load_disp(b, 3, X64_RCX, X64_RSP, 0);
            emit_x64_strip_tag(b, X64_RCX, X64_RCX);
        }
        emit_x64_direct_access(st, &s, base, s.direct_off, 0);
        st->direct_rax = base == X64_RAX ? x64_pos(b) : 0;
    } else if (s.env.role == IR_JIT_ENV_LEADER) {
        emit_load_val_st(st, X64_RAX, op->a);
        st->direct_lead = (int32_t)s.env.off;
        x64_store_disp(b, 3, X64_RSP, 0, X64_RAX);
        emit_x64_direct_access(st, &s, X64_RAX, 0, 1);
        st->direct_rax = x64_pos(b);
    } else {
        uint32_t base_v = op->a;
        int32_t disp = 0;
        if (op->a < st->block->nops && st->ra.dead[op->a]) {
            uint32_t folded_base = 0;
            int32_t folded_disp = 0;
            if (x64_direct_fold_addr(st->block, op->a, &folded_base, &folded_disp)) {
                base_v = folded_base;
                disp = folded_disp;
            }
        }
        int breg = x64_val_reg(st, base_v);
        int skip_check = x64_direct_is_checked(st, base_v);
        unsigned base = X64_RAX;
        if (breg >= 0) {
            base = (unsigned)breg;
        } else {
            emit_load_val_st(st, X64_RAX, base_v);
        }
        // When base is already in RAX with disp==0 and range-checked here, reuse the compact default stub.
        s.direct_has_base = (uint8_t)(base != X64_RAX || disp != 0 || skip_check);
        s.direct_skip_check = (uint8_t)skip_check;
        s.direct_base = base_v;
        s.direct_off = disp;
        emit_x64_direct_access(st, &s, base, disp, !skip_check);
        if (!skip_check) x64_direct_mark_checked(st, base_v);
        st->direct_rax = 0;
    }
    // A load without a register of its own went through RAX.
    if (!s.is_store && !s.is_v128 && st->ra.reg_of[s.op_idx] < 0) st->direct_rax = 0;
    s.resume_pos = x64_pos(b);
    push_mem_stub(st, s);
}

// Faults of the accesses `s` has marked come here.
static void x64_direct_marks_here(X64Buf *b, const X64MemStub *s) {
    assert(s->nmarks <= sizeof(s->marks) / sizeof(s->marks[0])); // emit_x64_direct_mark
    for (unsigned k = 0; k < s->nmarks; ++k) x64_patch_fixup(b, s->marks[k], x64_pos(b));
}

// The stub of `s` up to its C call, which finds the guest's address in RAX.
static void emit_x64_direct_stub(X64EmitState *st, const X64MemStub *s) {
    X64Buf *b = &st->buf;
    X64MemStub again = *s; // the access without the top byte
    again.nmarks = 0;
    if (s->direct_has_base) {
        if (!s->direct_skip_check) {
            X64Fixup f_fault = x64_jmp_placeholder(b); // fast-path fault entry (5 bytes before f_entry)
            // Range-check miss: reconstruct guest address in RAX, strip TBI tag, retry once.
            x64_patch_fixup(b, s->f_entry, x64_pos(b));
            emit_load_val_st(st, X64_RAX, s->direct_base);
            if (s->direct_off) x64_add_ri(b, 1, X64_RAX, s->direct_off);
            emit_x64_strip_tag(b, X64_RCX, X64_RAX);
            x64_mov_rr(b, 1, X64_RDX, X64_RCX);
            x64_shr_imm(b, 1, X64_RDX, IR_DIRECT_BITS);
            X64Fixup f_out = x64_jcc_placeholder(b, X64_NE);
            emit_x64_direct_access(st, &again, X64_RCX, 0, 0);
            x64_jmp_to(b, s->resume_pos);
            // Fast-path fault: reconstruct guest address in RAX for the C slow path.
            x64_patch_fixup(b, f_fault, x64_pos(b));
            x64_direct_marks_here(b, s);
            emit_load_val_st(st, X64_RAX, s->direct_base);
            if (s->direct_off) x64_add_ri(b, 1, X64_RAX, s->direct_off);
            // Retry fault / out-of-range already has full guest address in RAX.
            x64_patch_fixup(b, f_out, x64_pos(b));
            x64_direct_marks_here(b, &again);
        } else {
            x64_direct_marks_here(b, s);
            emit_load_val_st(st, X64_RAX, s->direct_base);
            if (s->direct_off) x64_add_ri(b, 1, X64_RAX, s->direct_off);
        }
        return;
    }
    if (s->env.role != IR_JIT_ENV_FOLLOWER) {
        X64Fixup f_fault = x64_jmp_placeholder(b); // the fault's entry
        // The range check's: the address has a top byte, or is no address of the guest.
        x64_patch_fixup(b, s->f_entry, x64_pos(b));
        emit_x64_strip_tag(b, X64_RCX, X64_RAX);
        x64_mov_rr(b, 1, X64_RDX, X64_RCX);
        x64_shr_imm(b, 1, X64_RDX, IR_DIRECT_BITS);
        X64Fixup f_out = x64_jcc_placeholder(b, X64_NE);
        emit_x64_direct_access(st, &again, X64_RCX, 0, 0);
        if (s->env.role == IR_JIT_ENV_LEADER) x64_mov_rr(b, 1, X64_RAX, X64_RCX);
        x64_jmp_to(b, s->resume_pos);
        x64_patch_fixup(b, f_out, x64_pos(b));
        x64_patch_fixup(b, f_fault, x64_pos(b));
    }
    x64_direct_marks_here(b, s);
    x64_direct_marks_here(b, &again);
    if (s->env.role == IR_JIT_ENV_FOLLOWER) x64_load_disp(b, 3, X64_RAX, X64_RSP, 0);
    if (s->direct_off) x64_add_ri(b, 1, X64_RAX, s->direct_off);
}

uintptr_t ir_x64_direct_fault(uintptr_t pc, uintptr_t code, size_t bytes, uint64_t fast, int bus) {
    enum { MARK = 7, CHECK = 6, ENTRY = 5 };
    if (pc < code || pc - code < MARK || pc - code >= bytes) return 0;
    const uint8_t *at = (const uint8_t *)pc;
    int32_t rel;
    memcpy(&rel, at - 4, sizeof(rel));
    uintptr_t to = pc + (uintptr_t)(intptr_t)rel;
    if (at[-CHECK] == 0x0fu && at[-CHECK + 1] == 0x85u) to -= ENTRY;
    else if (at[-MARK] != 0x0fu || at[-MARK + 1] != 0x1fu || at[-MARK + 2] != 0x80u) return 0;
    if (to < code || to - code >= bytes) return 0;
    if (bus) ((IrJitFastCtx *)(uintptr_t)fast)->host_bus = 1;
    return to;
}

static void emit_x64_mem_stubs(X64EmitState *st, const IrBlock *block, size_t epilogue_restore) {
    X64Buf *b = &st->buf;
    for (size_t si = 0; si < st->stub_len; ++si) {
        const X64MemStub *s = &st->stubs[si];
        uint32_t i = s->op_idx;
        const IrOp *op = &block->ops[i];
        IrJitMemEnv env = s->env;

        if (s->is_atomic) {
            size_t stub_start = x64_pos(b);
            x64_patch_fixup(b, s->f_entry, stub_start);
            if (s->has_entry2) x64_patch_fixup(b, s->f_entry2, stub_start);
            x64_direct_marks_here(b, s);
        } else if (s->direct) {
            emit_x64_direct_stub(st, s);
        } else {
            size_t stub_start = x64_pos(b);
            x64_patch_fixup(b, s->f_entry, stub_start);
            if (s->has_entry2) x64_patch_fixup(b, s->f_entry2, stub_start);
        }

        // 1. Pre-C fallback: FOLLOWER reconstructs guest addr from LEADER's saved `env_guest_base + env.off`;
        //    LEADER / STANDALONE try inline 4 KiB TLB.
        if (!s->is_aligned && !s->direct) {
            if (env.role == IR_JIT_ENV_FOLLOWER) {
                x64_load_disp(b, 3, X64_RAX, RX_FAST, (int32_t)offsetof(IrJitFastCtx, env_guest_base));
                if (env.off) x64_add_ri(b, 1, X64_RAX, (int32_t)env.off);
            } else if (env.role == IR_JIT_ENV_LEADER) {
                X64Fixup f_cross = {0};
                if (env.span > 1u) {
                    x64_mov_rr(b, 0, X64_RCX, X64_RAX);
                    x64_and_ri(b, 0, X64_RCX, 0xfff);
                    x64_cmp_ri(b, 0, X64_RCX, 4096 - (int32_t)env.span);
                    f_cross = x64_jcc_placeholder(b, X64_A);
                }
                int32_t tlb_off = (int32_t)offsetof(IrJitFastCtx, tlb) + ((s->is_store || env.env_write) ? 16 : 0);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_shr_imm(b, 1, X64_RCX, 12);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RDX, X64_RDX, tlb_off);
                x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                X64Fixup f_miss = x64_jcc_placeholder(b, X64_NE);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RCX, X64_RDX, tlb_off + 8);
                x64_add_rr(b, 1, X64_RCX, X64_RAX);
                x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
                if (s->is_store_state) {
                    emit_x64_store_state_body(b, X64_RCX, (int32_t)env.off, s->state_off, s->state_bytes);
                } else if (s->is_v128) {
                    if (s->is_store) {
                        unsigned vb = emit_x64_get_v128(st, 0, op->b);
                        x64_movdqu_store_disp(b, X64_RCX, (int32_t)env.off, vb);
                    } else {
                        unsigned vd = emit_x64_dst_v128(st, 0, i);
                        x64_movdqu_load_disp(b, vd, X64_RCX, (int32_t)env.off);
                        emit_x64_store_v128(st, i, vd);
                    }
                } else {
                    if (s->is_store) {
                        emit_load_val_st(st, X64_RDX, op->b);
                        x64_store_disp(b, s->sz, X64_RCX, (int32_t)env.off, X64_RDX);
                    } else {
                        unsigned dst = st->ra.reg_of[i] >= 0 ? (unsigned)st->ra.reg_of[i] : X64_RAX;
                        x64_load_disp(b, s->sz, dst, X64_RCX, (int32_t)env.off);
                        emit_store_val_st(st, dst, i);
                    }
                }
                x64_jmp_to(b, s->resume_pos);

                size_t slow = x64_pos(b);
                if (env.span > 1u) x64_patch_fixup(b, f_cross, slow);
                x64_patch_fixup(b, f_miss, slow);
                x64_store_disp(b, 3, RX_FAST, (int32_t)offsetof(IrJitFastCtx, env_guest_base), X64_RAX);
                if (env.off) x64_add_ri(b, 1, X64_RAX, (int32_t)env.off);
            } else {
                int32_t bytes = s->is_store_state ? (int32_t)s->state_bytes : (s->is_v128 ? 16 : (int32_t)(1u << s->sz));
                X64Fixup f_cross = {0};
                if (bytes > 1) {
                    x64_mov_rr(b, 0, X64_RCX, X64_RAX);
                    x64_and_ri(b, 0, X64_RCX, 0xfff);
                    x64_cmp_ri(b, 0, X64_RCX, 4096 - bytes);
                    f_cross = x64_jcc_placeholder(b, X64_A);
                }
                int32_t tlb_off = (int32_t)offsetof(IrJitFastCtx, tlb) + (s->is_store ? 16 : 0);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_shr_imm(b, 1, X64_RCX, 12);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RDX, X64_RDX, tlb_off);
                x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                X64Fixup f_miss = x64_jcc_placeholder(b, X64_NE);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RCX, X64_RDX, tlb_off + 8);
                if (s->is_store_state) {
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    emit_x64_store_state_body(b, X64_RCX, 0, s->state_off, s->state_bytes);
                } else if (s->is_v128) {
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    if (s->is_store) {
                        unsigned vb = emit_x64_get_v128(st, 0, op->b);
                        x64_movdqu_store_disp(b, X64_RCX, 0, vb);
                    } else {
                        unsigned vd = emit_x64_dst_v128(st, 0, i);
                        x64_movdqu_load_disp(b, vd, X64_RCX, 0);
                        emit_x64_store_v128(st, i, vd);
                    }
                } else {
                    if (s->is_store) {
                        emit_load_val_st(st, X64_RDX, op->b);
                        x64_store_sib(b, s->sz, X64_RCX, X64_RAX, X64_RDX);
                    } else {
                        unsigned dst = st->ra.reg_of[i] >= 0 ? (unsigned)st->ra.reg_of[i] : X64_RAX;
                        x64_load_sib(b, s->sz, dst, X64_RCX, X64_RAX);
                        emit_store_val_st(st, dst, i);
                    }
                }
                x64_jmp_to(b, s->resume_pos);

                size_t slow = x64_pos(b);
                if (bytes > 1) x64_patch_fixup(b, f_cross, slow);
                x64_patch_fixup(b, f_miss, slow);
            }
        }

        // 2. C slow-path helper call: clear R_ENV at [RSP + 0] BEFORE shifting RSP to save live XMMs!
        if (s->is_atomic) {
            if (op->a != IR_NONE) { emit_load_val_st(st, X64_RAX, op->a); emit_raw_store_val(b, X64_RAX, op->a); }
            if (op->b != IR_NONE) { emit_load_val_st(st, X64_RAX, op->b); emit_raw_store_val(b, X64_RAX, op->b); }
            if (op->c != IR_NONE) { emit_load_val_st(st, X64_RAX, op->c); emit_raw_store_val(b, X64_RAX, op->c); }
        } else if (s->is_store && !s->is_v128 && !s->is_store_state) {
            emit_load_val_st(st, X64_RDX, op->b); // read val BEFORE clobbering R8/R9/RDI/RSI!
        }
        if (!s->is_aligned && !s->direct && env.role != IR_JIT_ENV_STANDALONE) {
            x64_mov_ri32(b, X64_RCX, 0);
            x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
        }
        if (s->is_store && s->is_v128 &&
            op->b < block->nops && st->ra.vreg_of[op->b] >= 0 && !st->ra.need_mem[op->b]) {
            x64_movdqu_store_disp(b, RX_VALS, (int32_t)(op->b * 16u), (unsigned)st->ra.vreg_of[op->b]);
        }
        uint16_t live_vmask = st->ra.vreg_live_mask[i];
        unsigned nvsave = 0;
        for (unsigned r = 0; r < st->ra.vreg_cap; ++r) {
            if (live_vmask & (1u << r)) ++nvsave;
        }
        // The caller-saved pool registers whose values live past the access are kept across the C
        // call here, so the allocator need not count the access as a call (x64_op_uses_mem_stub).
        // What a fault needs is not in them: cold recovery reads values[] (need_mem).
        uint8_t live_gmask = st->ra.gpr_live[i];
        unsigned ngsave = 0;
        for (unsigned r = 0; r < st->ra.ncaller; ++r) {
            if (live_gmask & (1u << r)) ++ngsave;
        }
        int32_t save_bytes = (int32_t)(nvsave * 16u + ((ngsave * 8u + 15u) & ~15u)); // RSP stays 16-aligned
        if (save_bytes) {
            x64_sub_ri(b, 1, X64_RSP, save_bytes);
            int32_t off = 0;
            for (unsigned r = 0; r < st->ra.vreg_cap; ++r) {
                if (live_vmask & (1u << r)) {
                    x64_movdqu_store_disp(b, X64_RSP, off, 4u + r);
                    off += 16;
                }
            }
            for (unsigned r = 0; r < st->ra.ncaller; ++r) {
                if (live_gmask & (1u << r)) {
                    x64_store_disp(b, 3, X64_RSP, off, st->ra.caller_regs[r]);
                    off += 8;
                }
            }
        }
        emit_x64_vpins_spill(st);
        if (s->is_atomic) {
            emit_x64_ptr(st, X64_RDI, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_X64);
            x64_mov_ri32(b, X64_RSI, i);
            x64_mov_rr(b, 1, X64_RDX, RX_STATE);
            emit_load_mem(st, X64_RCX);
            x64_mov_rr(b, 1, X64_R8, RX_FAST);
            emit_x64_ptr(st, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_op_fast, IR_JIT_RELOC_EXE_X64);
            x64_call_reg(b, X64_RAX);
        } else {
            uint32_t bytes = s->is_store_state ? s->state_bytes : (s->is_v128 ? 16u : (1u << s->sz));
            if (s->is_store_state) {
                x64_mov_rr(b, 1, X64_R8, X64_RAX);
                x64_mov_ri32(b, X64_R9, i);
            } else if (s->is_store && !s->is_v128) {
                x64_mov_ri32(b, X64_RCX, (i & 0xffffffu) | (bytes << 24));
                x64_store_disp(b, 2, RX_FAST, (int32_t)offsetof(IrJitFastCtx, cur_op_info), X64_RCX);
                x64_mov_rr(b, 1, X64_R8, X64_RAX);
                x64_mov_rr(b, 1, X64_R9, X64_RDX);
            } else if (!s->is_store && !s->is_v128) {
                x64_mov_rr(b, 1, X64_R8, X64_RAX);
                x64_mov_ri32(b, X64_R9, (i & 0xffffffu) | (bytes << 24));
            } else {
                x64_mov_rr(b, 1, X64_R8, X64_RAX);
                x64_mov_ri32(b, X64_R9, i);
            }
            emit_x64_ptr(st, X64_RDI, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_X64);
            x64_mov_rr(b, 1, X64_RSI, RX_STATE);
            emit_load_mem(st, X64_RDX);
            x64_mov_rr(b, 1, X64_RCX, RX_FAST);
            uintptr_t fn_ptr = s->is_store_state
                ? (uintptr_t)&ir_x64_tlb_store_state_miss
                : (s->is_v128
                       ? (s->is_store ? (uintptr_t)&ir_x64_tlb_v128_store_miss : (uintptr_t)&ir_x64_tlb_v128_load_miss)
                       : (s->is_store ? (uintptr_t)&ir_x64_tlb_store_miss : (uintptr_t)&ir_x64_tlb_load_miss));
            emit_x64_ptr(st, X64_RAX, (uint64_t)fn_ptr, IR_JIT_RELOC_EXE_X64);
            x64_call_reg(b, X64_RAX);
        }

        // Restore live XMMs and RSP BEFORE testing fault & branching to epilogue_restore!
        if (save_bytes) {
            int32_t off = 0;
            for (unsigned r = 0; r < st->ra.vreg_cap; ++r) {
                if (live_vmask & (1u << r)) {
                    x64_movdqu_load_disp(b, 4u + r, X64_RSP, off);
                    off += 16;
                }
            }
            for (unsigned r = 0; r < st->ra.ncaller; ++r) {
                if (live_gmask & (1u << r)) {
                    x64_load_disp(b, 3, st->ra.caller_regs[r], X64_RSP, off);
                    off += 8;
                }
            }
            x64_add_ri(b, 1, X64_RSP, save_bytes);
        }
        if (!s->is_store && !s->is_v128 && !s->is_atomic) {
            if (st->npinned) {
                emit_load_exit(st, X64_RCX);
                x64_load_disp(b, 0, X64_RCX, X64_RCX, (int32_t)offsetof(IrExit, kind));
            } else {
                x64_load_disp(b, 0, X64_RCX, RX_EXIT, (int32_t)offsetof(IrExit, kind));
            }
            x64_test_rr(b, 0, X64_RCX, X64_RCX);
            X64Fixup f_flt = x64_jcc_placeholder(b, X64_NE);
            x64_patch_fixup(b, f_flt, epilogue_restore);
        } else {
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
            X64Fixup f_flt = x64_jcc_placeholder(b, X64_NE);
            x64_patch_fixup(b, f_flt, epilogue_restore);
        }
        emit_x64_vpins_load(st);
        if (s->is_atomic) {
            x64_load_disp(b, 3, X64_RAX, RX_VALS, (int32_t)(i * 16u));
        } else if (!s->is_store) {
            if (s->is_v128) {
                if (st->ra.vreg_of[i] >= 0) {
                    x64_movdqu_load_disp(b, (unsigned)st->ra.vreg_of[i], RX_VALS, (int32_t)(i * 16u));
                }
            } else {
                emit_store_val_st(st, X64_RAX, i);
            }
        }
        if (s->direct && env.role != IR_JIT_ENV_STANDALONE) {
            x64_load_disp(b, 3, X64_RAX, X64_RSP, 0);
            emit_x64_strip_tag(b, X64_RAX, X64_RAX);
        }
        x64_jmp_to(b, s->resume_pos);
    }
}

static int ir_x64_emit_impl(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                            int with_fast, int track_relocs, IrJitReloc *relocs, size_t max_relocs,
                            size_t *out_nrelocs) {
    if (!block || !out || !out_bytes) return -1;
    if (track_relocs && ((!relocs && max_relocs != 0) || !out_nrelocs)) return -1;

    X64EmitState st;
    memset(&st, 0, sizeof(st));
    st.block = block;
    // Code made to be kept (with relocations) is made movable when the block allows: one copy then
    // serves every process that maps the block's file, wherever it maps it.
    st.movable = track_relocs && with_fast && ir_block_movable(block);
    st.with_fast = with_fast;
    st.track_relocs = track_relocs;
    st.relocs = relocs;
    st.max_relocs = max_relocs;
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
    if (with_fast && block->guest && block->guest->pinned_count > 0) {
        unsigned np = block->guest->pinned_count > 2u ? 2u : block->guest->pinned_count;
        int valid = 1;
        uint64_t pc_off = block->guest->pc_offset;
        uint64_t scr_off = block->guest->scratch_offset;
        uint64_t scr_end = scr_off + block->guest->scratch_size;
        for (unsigned p = 0; p < np; ++p) {
            uint64_t off = block->guest->pinned_offsets[p];
            if ((off & 7u) != 0) valid = 0;
            if (off < pc_off + 8u && off + 8u > pc_off) valid = 0;
            if (block->guest->scratch_size > 0 && off < scr_end && off + 8u > scr_off) valid = 0;
            for (unsigned q = 0; q < p; ++q) {
                uint64_t prev = block->guest->pinned_offsets[q];
                if (off < prev + 8u && off + 8u > prev) valid = 0;
            }
            for (unsigned q = 0; q < st.nvpinned; ++q) {
                uint64_t voff = st.vpin_off[q];
                if (off < voff + 16u && off + 8u > voff) valid = 0;
            }
        }
        if (valid) {
            st.npinned = np;
            static const uint8_t k_pin_regs[2] = {X64_R12, X64_R13};
            for (unsigned p = 0; p < np; ++p) {
                st.pin_off[p] = block->guest->pinned_offsets[p];
                st.pin_reg[p] = k_pin_regs[p];
            }
        }
    }
    const IrTerm *t = &block->term;
    int can_chain = with_fast && !t->no_chain;
    st.has_self_loop = can_chain &&
                       ((t->kind == IR_TERM_JUMP && t->pc == block->pc && t->hint != IR_HINT_CALL) ||
                        (t->kind == IR_TERM_BRANCH && (t->pc == block->pc || t->pc_false == block->pc)));
    st.exits = st.exits_inline;
    st.exit_cap = sizeof(st.exits_inline) / sizeof(st.exits_inline[0]);
    st.no_spill_exits = st.no_spill_inline;
    st.no_spill_cap = sizeof(st.no_spill_inline) / sizeof(st.no_spill_inline[0]);
    st.stubs = st.stubs_inline;
    st.stub_cap = sizeof(st.stubs_inline) / sizeof(st.stubs_inline[0]);
    IrJitMemEnv env_inline[X64_RA_INLINE_OPS];
    size_t env_n = block->nops ? block->nops : 1u;
    IrJitMemEnv *env_buf = env_n <= X64_RA_INLINE_OPS ? (memset(env_inline, 0, env_n * sizeof(*env_buf)), env_inline)
                                                      : (IrJitMemEnv *)calloc(env_n, sizeof(*env_buf));
    if (!env_buf) return -1;
    ir_jit_analyze_mem_envelopes(block, with_fast, x64_op_uses_val_helper, env_buf);
    if (x64_ra_init(&st.ra, block, with_fast, st.nvpinned, st.npinned, st.pin_off, st.pin_reg,
                    st.has_self_loop, env_buf) != 0) {
        if (env_buf != env_inline) free(env_buf);
        return -1;
    }
    st.env = env_buf;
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
    x64_mov_rr(b, 1, RX_VALS, X64_RCX);

    if (with_fast) {
        x64_mov_rr(b, 1, RX_FAST, X64_R8);
        if (st.npinned) {
            x64_store_disp(b, 3, RX_FAST, (int32_t)offsetof(IrJitFastCtx, mem), X64_RSI);
            x64_store_disp(b, 3, RX_FAST, (int32_t)offsetof(IrJitFastCtx, exit), X64_RDX);
        } else {
            x64_mov_rr(b, 1, RX_MEM, X64_RSI);
            x64_mov_rr(b, 1, RX_EXIT, X64_RDX);
        }
        emit_x64_vpins_load(&st);
        while (x64_pos(b) < IR_JIT_BODY_OFFSET) x64_u8(b, 0x90u); // NOP
        if (x64_pos(b) != IR_JIT_BODY_OFFSET) {
            free(st.env);
            x64_ra_destroy(&st.ra);
            return -1;
        }
    } else {
        x64_mov_rr(b, 1, RX_MEM, X64_RSI);
        x64_mov_rr(b, 1, RX_EXIT, X64_RDX);
        // Cache linear direct path: delta = mem->delta; limit = mem->paged ? 0 : mem->limit.
        x64_load_disp(b, 3, RX_DELTA, RX_MEM, (int32_t)offsetof(IrMemory, delta));
        x64_load_disp(b, 3, RX_LIMIT, RX_MEM, (int32_t)offsetof(IrMemory, limit));
        x64_load_disp(b, 3, X64_RAX, RX_MEM, (int32_t)offsetof(IrMemory, paged));
        x64_mov_ri32(b, X64_RCX, 0);
        x64_test_rr(b, 1, X64_RAX, X64_RAX);
        x64_cmovcc(b, X64_NE, 1, RX_LIMIT, X64_RCX);
    }

    // ---- Inner body entry (offset IR_JIT_BODY_OFFSET in with_fast mode) ----
    size_t loop_top = x64_pos(b);
    if (st.has_self_loop && st.movable) {
        x64_load_disp(b, 3, X64_RCX, RX_STATE, (int32_t)block->guest->pc_offset);
        emit_x64_chain_entry(b, X64_RDX, X64_RCX);
        x64_load_disp(b, 3, RX_LOOP_B, RX_FAST, (int32_t)offsetof(IrJitFastCtx, budget));
        x64_load_disp(b, 3, X64_RDX, X64_RDX, (int32_t)offsetof(IrJitFastCtx, chain));
        x64_mov_ri64(b, X64_RAX, ~UINT64_C(1)); // RAX = -2 (placed before cmp_rr!)
        x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
        x64_cmovcc(b, X64_NE, 1, RX_LOOP_B, X64_RAX);
        loop_top = x64_pos(b);
    } else if (st.has_self_loop) {
        uint32_t self_idx = ir_jit_chain_index(block->pc);
        int32_t self_off = (int32_t)offsetof(IrJitFastCtx, chain) + (int32_t)(self_idx * 16u);
        x64_load_disp(b, 3, RX_LOOP_B, RX_FAST, (int32_t)offsetof(IrJitFastCtx, budget));
        x64_load_disp(b, 3, X64_RDX, RX_FAST, self_off);
        x64_mov_ri64(b, X64_RAX, ~UINT64_C(1)); // RAX = -2 (placed before cmp_rr!)
        x64_mov_ri64(b, X64_RCX, block->pc);
        x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
        x64_cmovcc(b, X64_NE, 1, RX_LOOP_B, X64_RAX);
        loop_top = x64_pos(b);
    }

    uint32_t side_link = IR_JIT_LINK_SIDE; // the next side exit's link slot
    IrValue paired_put = IR_NONE; // a PUT the one before it has done (emit_x64_put_vpin_part)
    for (uint32_t i = 0; i < block->nops; ++i) {
        const IrOp *op = &block->ops[i];
        if ((op->flags & IR_OP_COLD) || st.ra.dead[i] || i == paired_put) continue;
        IrType ty = (IrType)op->ty;
        IrType sty = (IrType)op->sty;
        int is64 = (ty == IR_I64);
        if (st.ra.defer[i] != X64_DEFER_NONE) continue; // made where it is used (emit_x64_cmp_flags)
        size_t op_pos = x64_pos(b);
        if (st.ra.alias[i] != i) { // its operand's register is its own; a slot only for a C helper
            if (st.ra.need_mem[i]) emit_raw_store_val(b, x64_use(&st, op->a, X64_RAX), i);
            continue;
        }

        switch (op->op) {
        case IR_NOP:
            break;

        case IR_CONST:
            if (st.ra.need_mem[i] && ir_is_const_pc(op)) {
                emit_x64_guest_addr(&st, X64_RAX, op->imm);
                emit_raw_store_val(b, X64_RAX, i);
            } else if (st.ra.need_mem[i]) {
                x64_mov_ri64(b, X64_RAX, op->imm & ir_mask(ty));
                emit_raw_store_val(b, X64_RAX, i);
            }
            break;

        case IR_GET: {
            int gpin = find_exact_pin(&st, op->imm);
            int vpin = find_exact_vpin(&st, op->imm);
            if (gpin >= 0 && (ty == IR_I64 || ty == IR_I32)) {
                if (ty == IR_I64 && st.ra.reg_of[i] == (int8_t)st.pin_reg[gpin]) {
                    if (st.ra.need_mem[i]) emit_raw_store_val(b, st.pin_reg[gpin], i);
                } else {
                    unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
                    x64_mov_rr(b, ty == IR_I64, dst, st.pin_reg[gpin]);
                    emit_store_val(b, dst, i);
                }
            } else if (ty == IR_I32 && x64_bool_slot(block, op->imm)) { // 0 or 1: its low byte
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
                x64_load_disp(b, 0, dst, RX_STATE, (int32_t)op->imm);
                emit_store_val(b, dst, i);
            } else if (ty == IR_V128 && vpin >= 0) {
                emit_x64_store_v128(&st, i, st.vpin_reg[vpin]);
            } else if ((ty == IR_I32 || ty == IR_I64) && vpin >= 0) {
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
                x64_mov_from_xmm(b, is64, dst, st.vpin_reg[vpin]);
                emit_store_val(b, dst, i);
            } else {
                emit_x64_vpins_spill_span(&st, op->imm, ir_type_bytes(ty));
                if (ty == IR_V128) {
                    unsigned vd = emit_x64_dst_v128(&st, 0, i);
                    x64_movdqu_load_disp(b, vd, RX_STATE, (int32_t)op->imm);
                    emit_x64_store_v128(&st, i, vd);
                } else {
                    unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
                    x64_load_disp(b, type_size_log2(ty), dst, RX_STATE, (int32_t)op->imm);
                    emit_store_val(b, dst, i);
                }
            }
            x64_flags_kept(&st, op_pos); // loads and moves
            break;
        }

        case IR_PUT: {
            int gpin = find_exact_pin(&st, op->imm);
            int vpin = find_exact_vpin(&st, op->imm);
            if (gpin >= 0 && sty == IR_I64) {
                emit_load_val_ex(&st, st.pin_reg[gpin], op->a, 1);
                x64_flags_kept(&st, op_pos);
                break;
            }
            if (sty == IR_I32 && x64_bool_slot(block, op->imm)) {
                // A flag's slot holds 0 or 1 in its low byte, the bytes above stay 0: a comparison
                // goes there as the host's condition, anything else by its low byte.
                int32_t imm = 0;
                if (op->a < block->nops && st.ra.defer[st.ra.alias[op->a]] == X64_DEFER_CMP) {
                    X64Cond cc = emit_x64_cmp_flags(&st, st.ra.alias[op->a]);
                    size_t at = x64_pos(b);
                    x64_setcc_disp(b, cc, RX_STATE, (int32_t)op->imm);
                    x64_flags_kept(&st, at);
                    break;
                }
                if (x64_val_imm(&st, op->a, 0, &imm)) x64_mov_mi(b, 0, RX_STATE, (int32_t)op->imm, (uint32_t)imm);
                else x64_store_disp(b, 0, RX_STATE, (int32_t)op->imm, x64_use_keep_flags(&st, op->a, X64_RAX));
                x64_flags_kept(&st, op_pos);
                break;
            }
            if (sty == IR_V128 && vpin >= 0) {
                emit_x64_load_v128(&st, st.vpin_reg[vpin], op->a);
            } else if (emit_x64_put_vpin_part(&st, i, &paired_put)) {
                // done on the pinned register
            } else {
                emit_x64_vpins_spill_span(&st, op->imm, ir_type_bytes(sty));
                if (sty == IR_V128) {
                    unsigned va = emit_x64_get_v128(&st, 0, op->a);
                    x64_movdqu_store_disp(b, RX_STATE, (int32_t)op->imm, va);
                } else {
                    int32_t imm = 0;
                    if (x64_val_imm(&st, op->a, sty == IR_I64, &imm)) {
                        x64_mov_mi(b, type_size_log2(sty), RX_STATE, (int32_t)op->imm, (uint32_t)imm);
                    } else {
                        x64_store_disp(b, type_size_log2(sty), RX_STATE, (int32_t)op->imm,
                                       x64_use_keep_flags(&st, op->a, X64_RAX));
                    }
                }
                emit_x64_vpins_load_span(&st, op->imm, ir_type_bytes(sty));
            }
            x64_flags_kept(&st, op_pos); // moves and stores: the operand by x64_use_keep_flags
            break;
        }

        case IR_ADD: case IR_SUB: case IR_MUL:
        case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
            if (ty == IR_V128) {
                if (op->op == IR_AND || op->op == IR_OR || op->op == IR_XOR || op->op == IR_ANDN) {
                    emit_x64_load_v128(&st, 0, op->a);
                    unsigned vb = emit_x64_get_v128(&st, 1, op->b);
                    // pand=0xdb, por=0xeb, pxor=0xef, pandn=0xdf (~xmm0 & vb)
                    uint8_t sse_op = op->op == IR_AND ? 0xdbu : op->op == IR_OR ? 0xebu : op->op == IR_XOR ? 0xefu : 0xdfu;
                    x64_sse_pbin(b, sse_op, 0, vb);
                    emit_x64_store_v128(&st, i, 0);
                } else {
                    emit_call_op_helper(&st, block, i, 0);
                }
                break;
            }
            if (op->op == IR_ANDN) emit_x64_int_andn(&st, i, op);
            else emit_x64_int_binop(&st, i, op);
            break;

        case IR_NOT:
            if (ty == IR_V128) {
                emit_x64_load_v128(&st, 0, op->a);
                x64_sse_pbin(b, 0x76u, 1, 1); // pcmpeqd xmm1, xmm1 -> all 1s
                x64_sse_pbin(b, 0xefu, 0, 1); // pxor xmm0, xmm1
                emit_x64_store_v128(&st, i, 0);
                break;
            }
            emit_x64_int_unop(&st, i, op);
            break;

        case IR_NEG:
            emit_x64_int_unop(&st, i, op);
            break;

        case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR:
            if (ty == IR_I32 || ty == IR_I64) {
                emit_x64_int_shift(&st, i, op);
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
                    // i8/i16 rotate using ONLY RAX, RCX, RDX (preserves caller-saved SSA pool R8..R11!).
                    emit_mask_int(b, ty, X64_RAX);
                    x64_mov_rr(b, 0, X64_RDX, X64_RAX);
                    x64_shl_imm(b, 0, X64_RDX, (uint8_t)bits);
                    x64_or_rr(b, 0, X64_RAX, X64_RDX);
                    if (op->op == IR_ROR) {
                        x64_shr_cl(b, 0, X64_RAX);
                    } else {
                        x64_shl_cl(b, 0, X64_RAX);
                        x64_shr_imm(b, 0, X64_RAX, (uint8_t)bits);
                    }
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

        case IR_CLZ: {
            emit_load_val(b, X64_RAX, op->a);
            emit_mask_int(b, ty, X64_RAX);
            x64_bsr(b, is64, X64_RCX, X64_RAX);
            X64Fixup f_zero = x64_jcc_placeholder(b, X64_E);
            x64_mov_ri32(b, X64_RDX, ir_bits(ty) - 1u);
            x64_sub_rr(b, 0, X64_RDX, X64_RCX);
            X64Fixup f_done = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_zero, x64_pos(b));
            x64_mov_ri32(b, X64_RDX, ir_bits(ty));
            x64_patch_fixup(b, f_done, x64_pos(b));
            emit_store_val(b, X64_RDX, i);
            break;
        }

        case IR_CTZ: {
            emit_load_val(b, X64_RAX, op->a);
            emit_mask_int(b, ty, X64_RAX);
            x64_mov_ri32(b, X64_RDX, ir_bits(ty));
            x64_bsf(b, is64, X64_RCX, X64_RAX);
            x64_cmovcc(b, X64_E, is64, X64_RCX, X64_RDX);
            emit_store_val(b, X64_RCX, i);
            break;
        }

        case IR_PARITY8:
            emit_load_val(b, X64_RAX, op->a);
            x64_mov_rr(b, 0, X64_RCX, X64_RAX);
            x64_shr_imm(b, 0, X64_RCX, 4);
            x64_xor_rr(b, 0, X64_RCX, X64_RAX);
            x64_and_ri(b, 0, X64_RCX, 0xf);
            x64_mov_ri32(b, X64_RAX, 0x9669u);
            x64_shr_cl(b, 0, X64_RAX);
            x64_and_ri(b, 0, X64_RAX, 1);
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_POPCNT:
            emit_load_val(b, X64_RAX, op->a);
            emit_mask_int(b, ty, X64_RAX);
            x64_mov_rr(b, 1, X64_RCX, X64_RAX);
            x64_shr_imm(b, 1, X64_RCX, 1);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0x5555555555555555));
            x64_and_rr(b, 1, X64_RCX, X64_RDX);
            x64_sub_rr(b, 1, X64_RAX, X64_RCX);
            x64_mov_rr(b, 1, X64_RCX, X64_RAX);
            x64_shr_imm(b, 1, X64_RCX, 2);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0x3333333333333333));
            x64_and_rr(b, 1, X64_RAX, X64_RDX);
            x64_and_rr(b, 1, X64_RCX, X64_RDX);
            x64_add_rr(b, 1, X64_RAX, X64_RCX);
            x64_mov_rr(b, 1, X64_RCX, X64_RAX);
            x64_shr_imm(b, 1, X64_RCX, 4);
            x64_add_rr(b, 1, X64_RAX, X64_RCX);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0x0f0f0f0f0f0f0f0f));
            x64_and_rr(b, 1, X64_RAX, X64_RDX);
            x64_mov_ri64(b, X64_RDX, UINT64_C(0x0101010101010101));
            x64_imul_rr(b, 1, X64_RAX, X64_RDX);
            x64_shr_imm(b, 1, X64_RAX, 56);
            emit_store_val(b, X64_RAX, i);
            break;

        case IR_UDIV:
        case IR_UREM: {
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            emit_mask_int(b, ty, X64_RAX);
            emit_mask_int(b, ty, X64_RCX);
            x64_mov_ri32(b, X64_RDX, 0);
            x64_test_rr(b, is64, X64_RCX, X64_RCX);
            X64Fixup f_zero = x64_jcc_placeholder(b, X64_E);
            x64_div_r(b, is64, X64_RCX);
            X64Fixup f_done = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_zero, x64_pos(b));
            x64_mov_ri32(b, X64_RAX, 0);
            x64_patch_fixup(b, f_done, x64_pos(b));
            emit_store_val(b, op->op == IR_UDIV ? X64_RAX : X64_RDX, i);
            break;
        }

        case IR_SDIV:
        case IR_SREM: {
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            if (ty == IR_I8) {
                x64_movsx8(b, 0, X64_RAX, X64_RAX);
                x64_movsx8(b, 0, X64_RCX, X64_RCX);
            } else if (ty == IR_I16) {
                x64_movsx16(b, 0, X64_RAX, X64_RAX);
                x64_movsx16(b, 0, X64_RCX, X64_RCX);
            }
            x64_test_rr(b, is64, X64_RCX, X64_RCX);
            X64Fixup f_zero = x64_jcc_placeholder(b, X64_E);
            x64_cmp_ri(b, is64, X64_RCX, -1);
            X64Fixup f_neg1 = x64_jcc_placeholder(b, X64_E);
            if (is64) x64_cqo(b);
            else x64_cdq(b);
            x64_idiv_r(b, is64, X64_RCX);
            if (op->op == IR_SREM) x64_mov_rr(b, is64, X64_RAX, X64_RDX);
            X64Fixup f_done1 = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_neg1, x64_pos(b));
            if (op->op == IR_SDIV) x64_neg_r(b, is64, X64_RAX);
            else x64_mov_ri32(b, X64_RAX, 0);
            X64Fixup f_done2 = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_zero, x64_pos(b));
            x64_mov_ri32(b, X64_RAX, 0);
            size_t end_pos = x64_pos(b);
            x64_patch_fixup(b, f_done1, end_pos);
            x64_patch_fixup(b, f_done2, end_pos);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;
        }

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

        case IR_EQ: case IR_NE: case IR_LTU: case IR_LEU: case IR_LTS: case IR_LES:
        case IR_ADDV: case IR_SUBV: {
            if (sty == IR_V128) {
                if (op->op == IR_EQ || op->op == IR_NE) {
                    emit_x64_load_v128(&st, 0, op->a);
                    unsigned vb = emit_x64_get_v128(&st, 1, op->b);
                    x64_sse_pbin(b, 0x74u, 0, vb); // pcmpeqb xmm0, vb
                    x64_pmovmskb(b, X64_RAX, 0);
                    x64_cmp_ri(b, 0, X64_RAX, 0xffff);
                    x64_setcc(b, op->op == IR_EQ ? X64_E : X64_NE, X64_RAX);
                    x64_movzx8(b, X64_RAX, X64_RAX);
                    emit_store_val(b, X64_RAX, i);
                } else {
                    emit_call_op_helper(&st, block, i, 0);
                }
                break;
            }
            X64Cond cc = emit_x64_cmp_flags(&st, i);
            size_t at = x64_pos(b);
            unsigned dst = x64_def(&st, i, X64_RAX);
            x64_setcc(b, cc, dst);
            x64_movzx8(b, dst, dst);
            emit_store_val(b, dst, i);
            x64_flags_kept(&st, at);
            break;
        }

        case IR_SELECT:
            if (ty == IR_V128) {
                emit_load_val(b, X64_RAX, op->a);
                emit_x64_load_v128(&st, 0, op->c);
                x64_test_rr(b, 1, X64_RAX, X64_RAX);
                X64Fixup f_sel_false = x64_jcc_placeholder(b, X64_E);
                emit_x64_load_v128(&st, 0, op->b);
                x64_patch_fixup(b, f_sel_false, x64_pos(b));
                emit_x64_store_v128(&st, i, 0);
                break;
            }
            emit_x64_int_select(&st, i, op);
            break;

        case IR_ZEXT:
            if (ty == IR_V128) {
                unsigned vd = emit_x64_dst_v128(&st, 0, i);
                emit_load_val(b, X64_RAX, op->a);
                emit_mask_int(b, sty, X64_RAX);
                x64_mov_to_xmm(b, 1, vd, X64_RAX); // movq xmm, rax zeroes [127:64]
                emit_x64_store_v128(&st, i, vd);
            } else { // an integer ZEXT is an alias (x64_ra_init): only a malformed one comes here
                emit_load_val(b, X64_RAX, op->a);
                emit_mask_int(b, sty, X64_RAX);
                emit_store_val(b, X64_RAX, i);
            }
            break;

        case IR_SEXT: {
            // The sign from the operand's low bits, into the result's width (a 32-bit result's
            // high half is cleared by the 32-bit form), an i16's masked after.
            unsigned dst = x64_def(&st, i, X64_RAX);
            unsigned ra = x64_use(&st, op->a, X64_RAX);
            if (sty == IR_I8) x64_movsx8(b, is64, dst, ra);
            else if (sty == IR_I16) x64_movsx16(b, is64, dst, ra);
            else if (sty == IR_I32 && is64) x64_movsxd(b, dst, ra);
            else if (dst != ra || sty == IR_I32) x64_mov_rr(b, sty == IR_I64, dst, ra);
            if (ty == IR_I8 || ty == IR_I16) emit_mask_int(b, ty, dst);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_TRUNC:
            if (sty == IR_V128) {
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
                unsigned va = emit_x64_get_v128(&st, 0, op->a);
                x64_mov_from_xmm(b, 1, dst, va);
                emit_mask_int(b, ty, dst);
                emit_store_val(b, dst, i);
            } else {
                unsigned dst = x64_def(&st, i, X64_RAX);
                unsigned ra = x64_use(&st, op->a, X64_RAX);
                if (ty == IR_I8) x64_movzx8(b, dst, ra);
                else if (ty == IR_I16) x64_movzx16(b, dst, ra);
                else if (ty == IR_I32) x64_mov_rr(b, 0, dst, ra);
                else if (dst != ra) x64_mov_rr(b, 1, dst, ra);
                emit_store_val(b, dst, i);
            }
            break;

        case IR_FADD:
        case IR_FSUB:
        case IR_FMUL:
        case IR_FDIV: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            x64_mov_to_xmm(b, is64, 0, X64_RAX);
            x64_mov_to_xmm(b, is64, 1, X64_RCX);
            if (op->op == IR_FADD) x64_fadd(b, is64, 0, 1);
            else if (op->op == IR_FSUB) x64_fsub(b, is64, 0, 1);
            else if (op->op == IR_FMUL) x64_fmul(b, is64, 0, 1);
            else x64_fdiv(b, is64, 0, 1);
            emit_x64_fp_nan_canon(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FSQRT: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
            emit_load_val(b, X64_RAX, op->a);
            x64_mov_to_xmm(b, is64, 0, X64_RAX);
            x64_fsqrt(b, is64, 0, 0);
            emit_x64_fp_nan_canon(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FEQ:
        case IR_FLT:
        case IR_FLE: {
            int fp64 = (sty == IR_I64);
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RCX, op->b);
            x64_mov_to_xmm(b, fp64, 0, X64_RAX);
            x64_mov_to_xmm(b, fp64, 1, X64_RCX);
            if (op->op == IR_FEQ) {
                x64_ucomi(b, fp64, 0, 1);
                x64_setcc(b, X64_E, X64_RAX);
                x64_setcc(b, X64_NP, X64_RCX);
                x64_and_rr(b, 0, X64_RAX, X64_RCX);
            } else {
                // Reverse ucomi(b, a): a < b <=> b > a (X64_A), a <= b <=> b >= a (X64_AE); both 0 on NaN!
                x64_ucomi(b, fp64, 1, 0);
                x64_setcc(b, op->op == IR_FLT ? X64_A : X64_AE, X64_RAX);
            }
            x64_movzx8(b, X64_RAX, X64_RAX);
            emit_store_val(b, X64_RAX, i);
            break;
        }

        case IR_FTOSI: {
            int fp64 = (sty == IR_I64);
            emit_load_val(b, X64_RAX, op->a);
            x64_mov_to_xmm(b, fp64, 0, X64_RAX);
            x64_cvttfp2si(b, is64, fp64, X64_RCX, 0);
            if (is64) x64_mov_ri64(b, X64_RDX, UINT64_C(0x8000000000000000));
            else x64_mov_ri32(b, X64_RDX, 0x80000000u);
            x64_cmp_rr(b, is64, X64_RCX, X64_RDX);
            X64Fixup f_ok = x64_jcc_placeholder(b, X64_NE);
            x64_ucomi(b, fp64, 0, 0);
            X64Fixup f_nan = x64_jcc_placeholder(b, X64_P);
            x64_test_rr(b, fp64, X64_RAX, X64_RAX);
            X64Fixup f_neg = x64_jcc_placeholder(b, X64_S);
            x64_sub_ri(b, is64, X64_RCX, 1); // positive overflow -> INT_MAX
            X64Fixup f_done1 = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_nan, x64_pos(b));
            x64_mov_ri32(b, X64_RCX, 0);
            size_t end_pos = x64_pos(b);
            x64_patch_fixup(b, f_ok, end_pos);
            x64_patch_fixup(b, f_neg, end_pos);
            x64_patch_fixup(b, f_done1, end_pos);
            emit_store_val(b, X64_RCX, i);
            break;
        }

        case IR_SITOF: {
            int int64 = (sty == IR_I64);
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
            emit_load_val(b, X64_RAX, op->a);
            if (sty == IR_I8) x64_movsx8(b, 0, X64_RAX, X64_RAX);
            else if (sty == IR_I16) x64_movsx16(b, 0, X64_RAX, X64_RAX);
            x64_cvtsi2fp(b, int64, is64, 0, X64_RAX);
            x64_mov_from_xmm(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_FCVT: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
            emit_load_val(b, X64_RAX, op->a);
            if (is64) { // f32 -> f64
                x64_mov_to_xmm(b, 0, 0, X64_RAX);
                x64_cvtss2sd(b, 0, 0);
            } else { // f64 -> f32
                x64_mov_to_xmm(b, 1, 0, X64_RAX);
                x64_cvtsd2ss(b, 0, 0);
            }
            emit_x64_fp_nan_canon(b, is64, dst, 0);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_VBSHL:
        case IR_VBSHR: {
            uint64_t n = op->imm;
            unsigned vd = emit_x64_dst_v128(&st, 0, i);
            if (n >= 16u) {
                x64_sse_pbin(b, 0xefu, vd, vd); // pxor vd, vd
                emit_x64_store_v128(&st, i, vd);
            } else if (n == 0u) {
                unsigned va = emit_x64_get_v128(&st, vd, op->a);
                emit_x64_store_v128(&st, i, va);
            } else {
                emit_x64_load_v128(&st, vd, op->a);
                if (op->op == IR_VBSHL) x64_pslldq(b, vd, (uint8_t)n);
                else x64_psrldq(b, vd, (uint8_t)n);
                emit_x64_store_v128(&st, i, vd);
            }
            break;
        }

        case IR_VSPLAT: {
            unsigned vd = emit_x64_dst_v128(&st, 0, i);
            emit_load_val(b, X64_RAX, op->a);
            unsigned llog2 = op->aux & 3u;
            if (llog2 == 2) {
                x64_mov_to_xmm(b, 0, vd, X64_RAX);
                x64_pshufd(b, vd, vd, 0x00u);
            } else {
                if (llog2 == 0) {
                    x64_movzx8(b, X64_RAX, X64_RAX);
                    x64_mov_ri64(b, X64_RCX, UINT64_C(0x0101010101010101));
                    x64_imul_rr(b, 1, X64_RAX, X64_RCX);
                } else if (llog2 == 1) {
                    x64_movzx16(b, X64_RAX, X64_RAX);
                    x64_mov_ri64(b, X64_RCX, UINT64_C(0x0001000100010001));
                    x64_imul_rr(b, 1, X64_RAX, X64_RCX);
                }
                x64_mov_to_xmm(b, 1, vd, X64_RAX);
                x64_pshufd(b, vd, vd, 0x44u);
            }
            emit_x64_store_v128(&st, i, vd);
            break;
        }

        case IR_VSHUF32: {
            unsigned va = emit_x64_get_v128(&st, 0, op->a);
            unsigned vd = emit_x64_dst_v128(&st, 0, i);
            x64_pshufd(b, vd, va, (uint8_t)(op->imm & 0xffu));
            emit_x64_store_v128(&st, i, vd);
            break;
        }

        case IR_VMOVMSK8: {
            unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
            unsigned va = emit_x64_get_v128(&st, 0, op->a);
            x64_pmovmskb(b, dst, va);
            emit_store_val(b, dst, i);
            break;
        }

        case IR_VSHLI:
        case IR_VSHRI:
        case IR_VSARI: {
            if (op->aux > 3) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            if (op->aux == 0 || (op->op == IR_VSARI && op->aux == 3)) {
                emit_x64_vshift_wide(&st, i, op);
                break;
            }
            emit_load_val(b, X64_RAX, op->b);
            emit_x64_load_v128(&st, 0, op->a);
            x64_mov_to_xmm(b, 1, 1, X64_RAX);
            if (op->op == IR_VSHLI) x64_sse_pbin(b, (uint8_t)(0xf0u + op->aux), 0, 1);      // psllw/d/q: f1/f2/f3
            else if (op->op == IR_VSHRI) x64_sse_pbin(b, (uint8_t)(0xd0u + op->aux), 0, 1); // psrlw/d/q: d1/d2/d3
            else x64_sse_pbin(b, (uint8_t)(0xe0u + op->aux), 0, 1);                         // psraw/d:   e1/e2
            emit_x64_store_v128(&st, i, 0);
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
            if ((x64_host_features() & X64_FEAT_AVX2) && !(op->op == IR_VSARV && l == 3u)) {
                unsigned va = emit_x64_get_v128(&st, 0, op->a);
                unsigned vb = emit_x64_get_v128(&st, 1, op->b);
                unsigned vd = emit_x64_dst_v128(&st, 0, i);
                uint8_t vop = op->op == IR_VSHLV ? 0x47u : op->op == IR_VSHRV ? 0x45u : 0x46u;
                x64_vex128_0f38(b, l == 3u, vop, vd, va, vb);
                emit_x64_store_v128(&st, i, vd);
                break;
            }
            emit_x64_load_v128(&st, 0, op->a);
            emit_x64_load_v128(&st, 1, op->b);
            int s64 = (l == 3u);
            unsigned lanes = s64 ? 2u : 4u;
            int32_t bits = s64 ? 64 : 32;
            for (unsigned k = 0; k < lanes; ++k) {
                x64_mov_from_xmm(b, s64, X64_RAX, 0);
                x64_mov_from_xmm(b, s64, X64_RCX, 1);
                if (op->op == IR_VSARV) {
                    x64_mov_ri32(b, X64_RDX, (uint32_t)(bits - 1));
                    x64_cmp_ri(b, s64, X64_RCX, bits - 1);
                    x64_cmovcc(b, X64_A, s64, X64_RCX, X64_RDX);
                    x64_sar_cl(b, s64, X64_RAX);
                } else {
                    x64_mov_rr(b, s64, X64_RDX, X64_RCX);
                    if (op->op == IR_VSHLV) x64_shl_cl(b, s64, X64_RAX);
                    else x64_shr_cl(b, s64, X64_RAX);
                    x64_mov_ri32(b, X64_RCX, 0);
                    x64_cmp_ri(b, s64, X64_RDX, bits);
                    x64_cmovcc(b, X64_AE, s64, X64_RAX, X64_RCX);
                }
                x64_mov_to_xmm(b, s64, 3, X64_RAX);
                if (k == 0) {
                    x64_movdqa_rr(b, 2, 3);
                } else if (s64) {
                    x64_sse_pbin(b, 0x6cu, 2, 3); // punpcklqdq xmm2, xmm3
                } else {
                    x64_pslldq(b, 3, (uint8_t)(4u * k));
                    x64_sse_pbin(b, 0xebu, 2, 3); // por xmm2, xmm3
                }
                if (k + 1u < lanes) {
                    x64_psrldq(b, 0, s64 ? 8u : 4u);
                    x64_psrldq(b, 1, s64 ? 8u : 4u);
                }
            }
            emit_x64_store_v128(&st, i, 2);
            break;
        }

        case IR_VPACKSS:
        case IR_VPACKUS: {
            if (op->aux < 1u || op->aux > 2u) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_x64_load_v128(&st, 0, op->a);
            unsigned vb = emit_x64_get_v128(&st, 1, op->b);
            if (op->op == IR_VPACKSS) {
                x64_sse_pbin(b, op->aux == 1u ? 0x63u : 0x6bu, 0, vb); // packsswb / packssdw
            } else if (op->aux == 1u) {
                x64_sse_pbin(b, 0x67u, 0, vb); // packuswb
            } else if (x64_host_features() & X64_FEAT_SSE41) {
                x64_sse_0f38(b, 0x2bu, 0, vb); // packusdw
            } else {
                if (vb != 1u) x64_movdqa_rr(b, 1, vb);
                x64_sse_pbin(b, 0xefu, 2, 2);
                x64_sse_pbin(b, 0x66u, 2, 0); // pcmpgtd: ~0 where a < 0
                x64_sse_pbin(b, 0xdfu, 2, 0); // pandn: max(a, 0) in xmm2
                x64_sse_pbin(b, 0xefu, 3, 3);
                x64_sse_pbin(b, 0x66u, 3, 1);
                x64_sse_pbin(b, 0xdfu, 3, 1); // max(b, 0) in xmm3
                x64_mov_ri64(b, X64_RAX, UINT64_C(0x0000800000008000));
                x64_mov_to_xmm(b, 1, 0, X64_RAX);
                x64_pshufd(b, 0, 0, 0x44u);
                x64_sse_pbin(b, 0xfau, 2, 0); // psubd 32768
                x64_sse_pbin(b, 0xfau, 3, 0); // psubd 32768
                x64_sse_pbin(b, 0x6bu, 2, 3); // packssdw
                x64_mov_ri64(b, X64_RAX, UINT64_C(0x8000800080008000));
                x64_mov_to_xmm(b, 1, 0, X64_RAX);
                x64_pshufd(b, 0, 0, 0x44u);
                x64_sse_pbin(b, 0xefu, 0, 2); // pxor 0x8000
            }
            emit_x64_store_v128(&st, i, 0);
            break;
        }

        case IR_VPMADDWD:
        case IR_VPSADBW: {
            emit_x64_load_v128(&st, 0, op->a);
            unsigned vb = emit_x64_get_v128(&st, 1, op->b);
            x64_sse_pbin(b, op->op == IR_VPMADDWD ? 0xf5u : 0xf6u, 0, vb);
            emit_x64_store_v128(&st, i, 0);
            break;
        }

        case IR_VSWIZZLE:
            if (!x64_host_has_ssse3()) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_x64_load_v128(&st, 0, op->a);
            emit_x64_load_v128(&st, 1, op->b);
            x64_mov_ri64(b, X64_RAX, UINT64_C(0x7070707070707070));
            x64_mov_to_xmm(b, 1, 2, X64_RAX);
            x64_pshufd(b, 2, 2, 0x44u);
            x64_sse_pbin(b, 0xdcu, 1, 2); // paddusb: sets bit 7 iff index >= 16, keeping low 4 bits for 0..15
            x64_pshufb(b, 0, 1);
            emit_x64_store_v128(&st, i, 0);
            break;

        case IR_VEXTMUL: {
            unsigned sl = op->aux & 3u;
            unsigned is_u = (op->aux >> 2) & 1u;
            unsigned is_hi = (op->aux >> 3) & 1u;
            if (sl != 0u && sl != 1u && !(sl == 2u && is_u)) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_x64_load_v128(&st, 0, op->a);
            emit_x64_load_v128(&st, 1, op->b);
            if (sl == 0u) { // each half's bytes widened (zero or sign) to words, then PMULLW
                for (unsigned k = 0; k < 2u; ++k) {
                    x64_sse_pbin(b, 0xefu, 2, 2); // pxor xmm2, xmm2
                    if (!is_u) x64_sse_pbin(b, 0x64u, 2, k); // pcmpgtb: 0 > x
                    x64_sse_pbin(b, is_hi ? 0x68u : 0x60u, k, 2); // punpckhbw / punpcklbw
                }
                x64_sse_pbin(b, 0xd5u, 0, 1); // pmullw
            } else if (sl == 1u) {
                if (is_hi) {
                    x64_pshufd(b, 0, 0, 0xeeu);
                    x64_pshufd(b, 1, 1, 0xeeu);
                }
                x64_movdqa_rr(b, 2, 0);
                x64_sse_pbin(b, 0xd5u, 0, 1);                  // pmullw
                x64_sse_pbin(b, is_u ? 0xe4u : 0xe5u, 2, 1);   // pmulhuw / pmulhw
                x64_sse_pbin(b, 0x61u, 0, 2);                  // punpcklwd
            } else {
                uint8_t sh = is_hi ? 0xfau : 0x50u;
                x64_pshufd(b, 0, 0, sh);
                x64_pshufd(b, 1, 1, sh);
                x64_sse_pbin(b, 0xf4u, 0, 1);                  // pmuludq
            }
            emit_x64_store_v128(&st, i, 0);
            break;
        }

        case IR_VADD:
        case IR_VSUB:
        case IR_VUNPCKL:
        case IR_VUNPCKH:
        case IR_VCMPEQ:
        case IR_VCMPGT:
        case IR_VADDS:
        case IR_VSUBS:
        case IR_VADDUS:
        case IR_VSUBUS:
        case IR_VMUL:
        case IR_VMINU:
        case IR_VMAXU:
        case IR_VMINS:
        case IR_VMAXS: {
            unsigned l = op->aux & 3u;
            uint32_t feats = x64_host_features();
            if ((op->op == IR_VCMPGT && l == 3 && !(feats & X64_FEAT_SSE42)) ||
                ((op->op == IR_VADDS || op->op == IR_VSUBS || op->op == IR_VADDUS || op->op == IR_VSUBUS) && l > 1) ||
                (op->op == IR_VMUL && l != 1 && l != 2) ||
                ((op->op == IR_VMINU || op->op == IR_VMAXU || op->op == IR_VMINS || op->op == IR_VMAXS) && l > 2)) {
                emit_call_op_helper(&st, block, i, 0);
                break;
            }
            emit_x64_load_v128(&st, 0, op->a);
            unsigned vb = emit_x64_get_v128(&st, 1, op->b);
            if (op->op == IR_VCMPGT && l == 3) {
                x64_sse_0f38(b, 0x37u, 0, vb); // pcmpgtq
            } else if (op->op == IR_VMUL && l == 2 && (feats & X64_FEAT_SSE41)) {
                x64_sse_0f38(b, 0x40u, 0, vb); // pmulld
            } else if ((op->op == IR_VMINS || op->op == IR_VMAXS) && l != 1 && (feats & X64_FEAT_SSE41)) {
                uint8_t s4 = op->op == IR_VMINS ? (l == 0 ? 0x38u : 0x39u) : (l == 0 ? 0x3cu : 0x3du);
                x64_sse_0f38(b, s4, 0, vb);
            } else if ((op->op == IR_VMINU || op->op == IR_VMAXU) && l != 0 && (feats & X64_FEAT_SSE41)) {
                uint8_t s4 = op->op == IR_VMINU ? (l == 1 ? 0x3au : 0x3bu) : (l == 1 ? 0x3eu : 0x3fu);
                x64_sse_0f38(b, s4, 0, vb);
            } else if (op->op == IR_VCMPEQ && l == 3) {
                x64_sse_pbin(b, 0x76u, 0, vb); // pcmpeqd
                x64_pshufd(b, 1, 0, 0xb1u);
                x64_sse_pbin(b, 0xdbu, 0, 1);  // pand
            } else if (op->op == IR_VMUL && l == 2) {
                if (vb != 1u) x64_movdqa_rr(b, 1, vb);
                x64_pshufd(b, 2, 0, 0xf5u);
                x64_pshufd(b, 3, 1, 0xf5u);
                x64_sse_pbin(b, 0xf4u, 0, 1); // pmuludq even lanes
                x64_sse_pbin(b, 0xf4u, 2, 3); // pmuludq odd lanes
                x64_pshufd(b, 0, 0, 0x08u);
                x64_pshufd(b, 2, 2, 0x08u);
                x64_sse_pbin(b, 0x62u, 0, 2); // punpckldq
            } else if ((op->op == IR_VMINS || op->op == IR_VMAXS) && l != 1) {
                if (vb != 1u) x64_movdqa_rr(b, 1, vb);
                x64_movdqa_rr(b, 2, 0);
                x64_sse_pbin(b, l == 0 ? 0x64u : 0x66u, 2, 1); // pcmpgtb / pcmpgtd: mask = (a >_s b)
                if (op->op == IR_VMAXS) {
                    x64_sse_pbin(b, 0xdbu, 0, 2);
                    x64_sse_pbin(b, 0xdfu, 2, 1);
                    x64_sse_pbin(b, 0xebu, 0, 2);
                } else {
                    x64_sse_pbin(b, 0xdbu, 1, 2);
                    x64_sse_pbin(b, 0xdfu, 2, 0);
                    x64_movdqa_rr(b, 0, 1);
                    x64_sse_pbin(b, 0xebu, 0, 2);
                }
            } else if ((op->op == IR_VMINU || op->op == IR_VMAXU) && l != 0) {
                if (vb != 1u) x64_movdqa_rr(b, 1, vb);
                uint64_t sb = l == 1 ? UINT64_C(0x8000800080008000) : UINT64_C(0x8000000080000000);
                x64_mov_ri64(b, X64_RAX, sb);
                x64_mov_to_xmm(b, 1, 3, X64_RAX);
                x64_pshufd(b, 3, 3, 0x44u);
                x64_sse_pbin(b, 0xefu, 0, 3);
                x64_sse_pbin(b, 0xefu, 1, 3);
                if (l == 1) {
                    x64_sse_pbin(b, op->op == IR_VMINU ? 0xeau : 0xeeu, 0, 1); // pminsw / pmaxsw
                } else {
                    x64_movdqa_rr(b, 2, 0);
                    x64_sse_pbin(b, 0x66u, 2, 1); // pcmpgtd
                    if (op->op == IR_VMAXU) {
                        x64_sse_pbin(b, 0xdbu, 0, 2);
                        x64_sse_pbin(b, 0xdfu, 2, 1);
                        x64_sse_pbin(b, 0xebu, 0, 2);
                    } else {
                        x64_sse_pbin(b, 0xdbu, 1, 2);
                        x64_sse_pbin(b, 0xdfu, 2, 0);
                        x64_movdqa_rr(b, 0, 1);
                        x64_sse_pbin(b, 0xebu, 0, 2);
                    }
                }
                x64_sse_pbin(b, 0xefu, 0, 3);
            } else {
                static const uint8_t add_ops[4] = {0xfcu, 0xfdu, 0xfeu, 0xd4u};
                static const uint8_t sub_ops[4] = {0xf8u, 0xf9u, 0xfau, 0xfbu};
                static const uint8_t unl_ops[4] = {0x60u, 0x61u, 0x62u, 0x6cu};
                static const uint8_t unh_ops[4] = {0x68u, 0x69u, 0x6au, 0x6du};
                static const uint8_t eq_ops[4]  = {0x74u, 0x75u, 0x76u, 0x76u};
                static const uint8_t gt_ops[4]  = {0x64u, 0x65u, 0x66u, 0x66u};
                uint8_t sop = 0;
                if (op->op == IR_VADD) sop = add_ops[l];
                else if (op->op == IR_VSUB) sop = sub_ops[l];
                else if (op->op == IR_VUNPCKL) sop = unl_ops[l];
                else if (op->op == IR_VUNPCKH) sop = unh_ops[l];
                else if (op->op == IR_VCMPEQ) sop = eq_ops[l];
                else if (op->op == IR_VCMPGT) sop = gt_ops[l];
                else if (op->op == IR_VADDS) sop = (uint8_t)(0xecu + l);
                else if (op->op == IR_VSUBS) sop = (uint8_t)(0xe8u + l);
                else if (op->op == IR_VADDUS) sop = (uint8_t)(0xdcu + l);
                else if (op->op == IR_VSUBUS) sop = (uint8_t)(0xd8u + l);
                else if (op->op == IR_VMUL) sop = 0xd5u; // pmullw
                else if (op->op == IR_VMINU) sop = 0xdau; // pminub
                else if (op->op == IR_VMAXU) sop = 0xdeu; // pmaxub
                else if (op->op == IR_VMINS) sop = 0xeau; // pminsw
                else sop = 0xeeu; // pmaxsw
                x64_sse_pbin(b, sop, 0, vb);
            }
            emit_x64_store_v128(&st, i, 0);
            break;
        }

        case IR_LOAD:
            if (with_fast && block->direct && !(op->aux & IR_MEM_ALIGNED)) {
                emit_x64_direct_op(&st, (X64MemStub){.op_idx = i, .is_v128 = ty == IR_V128,
                                                     .sz = ty == IR_V128 ? 0 : (uint8_t)type_size_log2(ty)});
            } else if (!with_fast && (ty == IR_V128 || (op->aux & IR_MEM_ALIGNED))) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && ty == IR_V128 && (op->aux & IR_MEM_ALIGNED)) {
                emit_load_val(b, X64_RAX, op->a);
                x64_mov_rr(b, 0, X64_RCX, X64_RAX);
                x64_and_ri(b, 0, X64_RCX, 15);
                X64Fixup f_align = x64_jcc_placeholder(b, X64_NE);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_shr_imm(b, 1, X64_RCX, 12);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RDX, X64_RDX, (int32_t)offsetof(IrJitFastCtx, tlb));
                x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                X64Fixup f_miss = x64_jcc_placeholder(b, X64_NE);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RCX, X64_RDX, (int32_t)offsetof(IrJitFastCtx, tlb) + 8);
                x64_add_rr(b, 1, X64_RCX, X64_RAX);
                unsigned vd = emit_x64_dst_v128(&st, 0, i);
                x64_movdqu_load_disp(b, vd, X64_RCX, 0);
                emit_x64_store_v128(&st, i, vd);
                push_mem_stub(&st, (X64MemStub){
                    .op_idx = i, .is_store = 0, .is_v128 = 1, .is_aligned = 1, .has_entry2 = 1,
                    .f_entry = f_align, .f_entry2 = f_miss, .resume_pos = x64_pos(b),
                });
            } else if (with_fast && (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && ty == IR_V128) {
                IrJitMemEnv env = st.env[i];
                int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                               : (int32_t)offsetof(IrJitFastCtx, rw_ext);
                X64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    x64_load_disp(b, 3, X64_RCX, X64_RSP, 0);
                    x64_test_rr(b, 1, X64_RCX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_E);
                    unsigned vd = emit_x64_dst_v128(&st, 0, i);
                    x64_movdqu_load_disp(b, vd, X64_RCX, (int32_t)env.off);
                    emit_x64_store_v128(&st, i, vd);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    emit_load_val(b, X64_RAX, op->a);
                    if (env.off) x64_sub_ri(b, 1, X64_RAX, (int32_t)env.off);
                    x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off);
                    x64_sub_rr(b, 1, X64_RDX, X64_RCX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 8);
                    x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_AE);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
                    unsigned vd = emit_x64_dst_v128(&st, 0, i);
                    x64_movdqu_load_disp(b, vd, X64_RCX, (int32_t)env.off);
                    emit_x64_store_v128(&st, i, vd);
                } else {
                    emit_load_val(b, X64_RAX, op->a);
                    x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off);
                    x64_sub_rr(b, 1, X64_RDX, X64_RCX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 8);
                    x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_AE);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    unsigned vd = emit_x64_dst_v128(&st, 0, i);
                    x64_movdqu_load_disp(b, vd, X64_RCX, 0);
                    emit_x64_store_v128(&st, i, vd);
                }
                push_mem_stub(&st, (X64MemStub){
                    .op_idx = i, .is_store = 0, .is_v128 = 1, .env = env,
                    .f_entry = f_entry, .resume_pos = x64_pos(b),
                });
            } else if (with_fast) {
                unsigned sz = type_size_log2(ty);
                unsigned dst = st.ra.reg_of[i] >= 0 ? (unsigned)st.ra.reg_of[i] : X64_RAX;
                IrJitMemEnv env = st.env[i];
                X64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    x64_load_disp(b, 3, X64_RCX, X64_RSP, 0);
                    x64_test_rr(b, 1, X64_RCX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_E);
                    x64_load_disp(b, sz, dst, X64_RCX, (int32_t)env.off);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    f_entry = emit_x64_ext_probe(&st, op->a, &env);
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
                    x64_load_disp(b, sz, dst, X64_RCX, (int32_t)env.off);
                } else {
                    f_entry = emit_x64_ext_probe(&st, op->a, &env);
                    x64_load_sib(b, sz, dst, X64_RCX, X64_RAX);
                }
                emit_store_val(b, dst, i);
                push_mem_stub(&st, (X64MemStub){
                    .op_idx = i, .is_store = 0, .is_v128 = 0, .sz = (uint8_t)sz, .env = env,
                    .f_entry = f_entry, .resume_pos = x64_pos(b),
                });
            } else {
                unsigned sz = type_size_log2(ty);
                int32_t bytes = (int32_t)(1u << sz);
                emit_load_val(b, X64_RAX, op->a);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_ri(b, 1, X64_RCX, bytes);
                X64Fixup f_wrap = x64_jcc_placeholder(b, X64_B);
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
            if (with_fast && block->direct && !(op->aux & IR_MEM_ALIGNED)) {
                emit_x64_direct_op(&st, (X64MemStub){.op_idx = i, .is_store = 1, .is_v128 = sty == IR_V128,
                                                     .sz = sty == IR_V128 ? 0 : (uint8_t)type_size_log2(sty)});
            } else if (!with_fast && (sty == IR_V128 || (op->aux & IR_MEM_ALIGNED))) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && sty == IR_V128 && (op->aux & IR_MEM_ALIGNED)) {
                emit_load_val(b, X64_RAX, op->a);
                x64_mov_rr(b, 0, X64_RCX, X64_RAX);
                x64_and_ri(b, 0, X64_RCX, 15);
                X64Fixup f_align = x64_jcc_placeholder(b, X64_NE);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_shr_imm(b, 1, X64_RCX, 12);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RDX, X64_RDX, (int32_t)offsetof(IrJitFastCtx, tlb) + 16);
                x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                X64Fixup f_miss = x64_jcc_placeholder(b, X64_NE);
                x64_movzx8(b, X64_RDX, X64_RCX);
                x64_shl_imm(b, 1, X64_RDX, 5);
                x64_add_rr(b, 1, X64_RDX, RX_FAST);
                x64_load_disp(b, 3, X64_RCX, X64_RDX, (int32_t)offsetof(IrJitFastCtx, tlb) + 24);
                x64_add_rr(b, 1, X64_RCX, X64_RAX);
                unsigned vb = emit_x64_get_v128(&st, 0, op->b);
                x64_movdqu_store_disp(b, X64_RCX, 0, vb);
                push_mem_stub(&st, (X64MemStub){
                    .op_idx = i, .is_store = 1, .is_v128 = 1, .is_aligned = 1, .has_entry2 = 1,
                    .f_entry = f_align, .f_entry2 = f_miss, .resume_pos = x64_pos(b),
                });
            } else if (with_fast && (op->aux & IR_MEM_ALIGNED)) {
                emit_call_op_helper(&st, block, i, 1);
            } else if (with_fast && sty == IR_V128) {
                IrJitMemEnv env = st.env[i];
                int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                               : (int32_t)offsetof(IrJitFastCtx, rw_ext);
                X64Fixup f_entry = {0};
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    x64_load_disp(b, 3, X64_RCX, X64_RSP, 0);
                    x64_test_rr(b, 1, X64_RCX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_E);
                    unsigned vb = emit_x64_get_v128(&st, 0, op->b);
                    x64_movdqu_store_disp(b, X64_RCX, (int32_t)env.off, vb);
                } else if (env.role == IR_JIT_ENV_LEADER) {
                    emit_load_val(b, X64_RAX, op->a);
                    if (env.off) x64_sub_ri(b, 1, X64_RAX, (int32_t)env.off);
                    x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off);
                    x64_sub_rr(b, 1, X64_RDX, X64_RCX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 8);
                    x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_AE);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
                    unsigned vb = emit_x64_get_v128(&st, 0, op->b);
                    x64_movdqu_store_disp(b, X64_RCX, (int32_t)env.off, vb);
                } else {
                    emit_load_val(b, X64_RAX, op->a);
                    x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off);
                    x64_sub_rr(b, 1, X64_RDX, X64_RCX);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 8);
                    x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_AE);
                    x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
                    x64_add_rr(b, 1, X64_RCX, X64_RAX);
                    unsigned vb = emit_x64_get_v128(&st, 0, op->b);
                    x64_movdqu_store_disp(b, X64_RCX, 0, vb);
                }
                push_mem_stub(&st, (X64MemStub){
                    .op_idx = i, .is_store = 1, .is_v128 = 1, .env = env,
                    .f_entry = f_entry, .resume_pos = x64_pos(b),
                });
            } else if (with_fast) {
                unsigned sz = type_size_log2(sty);
                IrJitMemEnv env = st.env[i];
                X64Fixup f_entry = {0};
                // The value from its register, or as an immediate; from RDX when it has neither
                // (loaded after the probe, which uses RDX).
                int32_t imm = 0;
                int is_imm = x64_val_imm(&st, op->b, sty == IR_I64, &imm);
                int rv = x64_val_reg(&st, op->b);
                if (env.role == IR_JIT_ENV_FOLLOWER) {
                    x64_load_disp(b, 3, X64_RCX, X64_RSP, 0);
                    x64_test_rr(b, 1, X64_RCX, X64_RCX);
                    f_entry = x64_jcc_placeholder(b, X64_E);
                } else {
                    f_entry = emit_x64_ext_probe(&st, op->a, &env);
                    if (env.role == IR_JIT_ENV_LEADER) {
                        x64_add_rr(b, 1, X64_RCX, X64_RAX);
                        x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
                    }
                }
                if (!is_imm && rv < 0) {
                    emit_load_val(b, X64_RDX, op->b);
                    rv = X64_RDX;
                }
                if (env.role == IR_JIT_ENV_STANDALONE) {
                    if (is_imm) x64_mov_mi_sib(b, sz, X64_RCX, X64_RAX, (uint32_t)imm);
                    else x64_store_sib(b, sz, X64_RCX, X64_RAX, (unsigned)rv);
                } else {
                    if (is_imm) x64_mov_mi(b, sz, X64_RCX, (int32_t)env.off, (uint32_t)imm);
                    else x64_store_disp(b, sz, X64_RCX, (int32_t)env.off, (unsigned)rv);
                }
                push_mem_stub(&st, (X64MemStub){
                    .op_idx = i, .is_store = 1, .is_v128 = 0, .sz = (uint8_t)sz, .env = env,
                    .f_entry = f_entry, .resume_pos = x64_pos(b),
                });
            } else {
                unsigned sz = type_size_log2(sty);
                int32_t bytes = (int32_t)(1u << sz);
                emit_load_val(b, X64_RAX, op->a);
                emit_load_val(b, X64_RDX, op->b);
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
            if (emit_x64_try_simd_call(&st, block, i, op)) break;
            const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
            // Read operands into RAX, RDX, RCX FIRST before overwriting RDI/RSI!
            emit_load_val(b, X64_RAX, op->a);
            emit_load_val(b, X64_RDX, op->b);
            emit_load_val(b, X64_RCX, op->c);
            emit_x64_vpins_spill(&st);
            x64_mov_rr(b, 1, X64_RSI, X64_RAX);
            x64_mov_rr(b, 1, X64_RDI, RX_STATE);
            emit_call_helper(&st, h);
            emit_x64_vpins_load(&st);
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
            emit_load_val(b, X64_RAX, op->b);
            emit_load_val(b, X64_RDX, op->c);
            emit_load_val(b, X64_RCX, op->a);
            emit_x64_vpins_spill(&st);
            x64_mov_rr(b, 1, X64_RSI, X64_RAX);
            x64_mov_rr(b, 1, X64_RDI, RX_STATE);
            emit_call_helper(&st, h);
            emit_x64_vpins_load(&st);
            if (ty != IR_VOID) emit_mask_int(b, ty, X64_RAX);
            X64Fixup f_done = x64_jmp_placeholder(b);
            x64_patch_fixup(b, f_skip, x64_pos(b));
            if (ty != IR_VOID) x64_mov_ri32(b, X64_RAX, 0);
            x64_patch_fixup(b, f_done, x64_pos(b));
            if (ty != IR_VOID) emit_store_val(b, X64_RAX, i);
            break;
        }

        case IR_EXIT_IF: {
            X64Cond cc = emit_x64_cond_flags(&st, op->a);
            X64Fixup f_skip = x64_jcc_placeholder(b, (X64Cond)((unsigned)cc ^ 1u));
            if (op->aux == IR_TRAP_NONE) {
                emit_x64_sync_loop_budget(&st);
                emit_x64_jump_or_chain(&st, block, with_fast, 1, op->imm, X64_RAX, IR_HINT_NONE, 0, op->insn,
                                       side_link++);
                push_exit(&st, x64_jmp_placeholder(b));
            } else {
                emit_x64_vpins_spill(&st);
                emit_x64_ptr(&st, X64_RDI, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_X64);
                x64_mov_ri32(b, X64_RSI, i);
                x64_mov_rr(b, 1, X64_RDX, RX_STATE);
                emit_load_exit(&st, X64_RCX);
                x64_mov_rr(b, 1, X64_R8, RX_VALS);
                emit_x64_ptr(&st, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_exit_trap, IR_JIT_RELOC_EXE_X64);
                x64_call_reg(b, X64_RAX);
                push_exit_no_spill(&st, x64_jmp_placeholder(b));
            }
            x64_patch_fixup(b, f_skip, x64_pos(b));
            break;
        }

        case IR_STORE_STATE: {
            if (!ir_jit_is_fast_store_state(op, with_fast)) {
                emit_call_op_helper(&st, block, i, 1);
                break;
            }
            uint32_t soff = ir_state_span_offset(op->imm);
            uint8_t sbytes = (uint8_t)ir_state_span_bytes(op->imm);
            if (has_any_vpin_overlap(&st, soff, sbytes)) emit_x64_vpins_spill(&st);
            if (block->direct) {
                emit_x64_direct_op(&st, (X64MemStub){.op_idx = i, .is_store = 1, .is_store_state = 1,
                                                     .state_bytes = sbytes, .state_off = soff});
                break;
            }
            IrJitMemEnv env = st.env[i];
            int32_t ext_off = env.is_stack ? (int32_t)offsetof(IrJitFastCtx, stk_ext)
                                           : (int32_t)offsetof(IrJitFastCtx, rw_ext);
            X64Fixup f_entry = {0};
            if (env.role == IR_JIT_ENV_FOLLOWER) {
                x64_load_disp(b, 3, X64_RCX, X64_RSP, 0);
                x64_test_rr(b, 1, X64_RCX, X64_RCX);
                f_entry = x64_jcc_placeholder(b, X64_E);
                emit_x64_store_state_body(b, X64_RCX, (int32_t)env.off, soff, sbytes);
            } else if (env.role == IR_JIT_ENV_LEADER) {
                emit_load_val(b, X64_RAX, op->a);
                if (env.off) x64_sub_ri(b, 1, X64_RAX, (int32_t)env.off);
                x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off);
                x64_sub_rr(b, 1, X64_RDX, X64_RCX);
                x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 8);
                x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                f_entry = x64_jcc_placeholder(b, X64_AE);
                x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
                x64_add_rr(b, 1, X64_RCX, X64_RAX);
                x64_store_disp(b, 3, X64_RSP, 0, X64_RCX);
                emit_x64_store_state_body(b, X64_RCX, (int32_t)env.off, soff, sbytes);
            } else {
                emit_load_val(b, X64_RAX, op->a);
                x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off);
                x64_sub_rr(b, 1, X64_RDX, X64_RCX);
                x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 8);
                x64_cmp_rr(b, 1, X64_RDX, X64_RCX);
                f_entry = x64_jcc_placeholder(b, X64_AE);
                x64_load_disp(b, 3, X64_RCX, RX_FAST, ext_off + 16);
                x64_add_rr(b, 1, X64_RCX, X64_RAX);
                emit_x64_store_state_body(b, X64_RCX, 0, soff, sbytes);
            }
            push_mem_stub(&st, (X64MemStub){
                .op_idx = i, .is_store = 1, .is_store_state = 1, .state_bytes = sbytes,
                .state_off = soff, .env = env, .f_entry = f_entry, .resume_pos = x64_pos(b),
            });
            break;
        }

        case IR_CMPXCHG:
        case IR_ATOMIC_RMW: {
            if (!x64_op_is_fast_atomic(op, with_fast, block->direct)) {
                emit_call_op_helper(&st, block, i, 1);
                break;
            }
            unsigned sz = type_size_log2(ty);
            unsigned bytes = 1u << sz;
            X64MemStub s = {0};
            s.op_idx = i;
            s.is_atomic = 1;
            s.direct = 1;
            s.sz = (uint8_t)sz;
            s.env.role = IR_JIT_ENV_STANDALONE;
            emit_load_val(b, X64_RCX, op->a);
            x64_mov_rr(b, 1, X64_RDX, X64_RCX);
            x64_shr_imm(b, 1, X64_RDX, IR_DIRECT_BITS);
            s.f_entry = x64_jcc_placeholder(b, X64_NE);
            if ((op->aux & IR_MEM_ALIGNED) && bytes > 1u) {
                x64_test_ri(b, 0, X64_RCX, (int32_t)(bytes - 1u));
                s.f_entry2 = x64_jcc_placeholder(b, X64_NE);
                s.has_entry2 = 1;
            }
            if (op->op == IR_CMPXCHG) {
                emit_load_val(b, X64_RAX, op->b);
                emit_load_val(b, X64_RDX, op->c);
                emit_x64_direct_mark(&st, &s);
                x64_lock_cmpxchg_disp(b, sz, X64_RCX, 0, X64_RDX);
            } else if ((IrRmw)op->imm == IR_RMW_ADD) {
                emit_load_val(b, X64_RAX, op->b);
                emit_x64_direct_mark(&st, &s);
                x64_lock_xadd_disp(b, sz, X64_RCX, 0, X64_RAX);
            } else if ((IrRmw)op->imm == IR_RMW_XCHG) {
                emit_load_val(b, X64_RAX, op->b);
                emit_x64_direct_mark(&st, &s);
                x64_xchg_disp(b, sz, X64_RCX, 0, X64_RAX);
            } else {
                // IR_RMW_AND / IR_RMW_OR / IR_RMW_XOR via inline LOCK CMPXCHG loop.
                IrRmw rmw = (IrRmw)op->imm;
                int32_t imm = 0;
                int is_imm = x64_val_imm(&st, op->b, is64, &imm);
                int rb = is_imm ? -1 : x64_val_reg(&st, op->b);
                uint32_t bv = op->b < block->nops ? st.ra.alias[op->b] : op->b;
                if (!is_imm && rb < 0 && bv < block->nops && block->ops[bv].op == IR_CONST) {
                    emit_load_val(b, X64_RDX, bv);
                    emit_raw_store_val(b, X64_RDX, bv);
                }
                emit_x64_direct_mark(&st, &s);
                x64_load_disp(b, sz, X64_RAX, X64_RCX, 0);
                size_t retry = x64_pos(b);
                x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                if (is_imm) {
                    if (rmw == IR_RMW_AND) x64_and_ri(b, is64, X64_RDX, imm);
                    else if (rmw == IR_RMW_OR) x64_or_ri(b, is64, X64_RDX, imm);
                    else x64_alu_ri(b, 6, is64, X64_RDX, imm); // XOR
                } else if (rb >= 0) {
                    if (rmw == IR_RMW_AND) x64_and_rr(b, is64, X64_RDX, (unsigned)rb);
                    else if (rmw == IR_RMW_OR) x64_or_rr(b, is64, X64_RDX, (unsigned)rb);
                    else x64_xor_rr(b, is64, X64_RDX, (unsigned)rb);
                } else {
                    uint8_t opc = rmw == IR_RMW_AND ? 0x23u : (rmw == IR_RMW_OR ? 0x0bu : 0x33u);
                    x64_alu_rm(b, opc, is64, X64_RDX, RX_VALS, (int32_t)(bv * 16u));
                }
                emit_x64_direct_mark(&st, &s);
                x64_lock_cmpxchg_disp(b, sz, X64_RCX, 0, X64_RDX);
                x64_jcc_to(b, X64_NE, retry);
            }
            emit_mask_int(b, ty, X64_RAX);
            s.resume_pos = x64_pos(b);
            push_mem_stub(&st, s);
            emit_store_val(b, X64_RAX, i);
            break;
        }

        default:
            emit_call_op_helper(&st, block, i, ir_op_exits(op));
            break;
        }
    }

    // Terminator (inlined for JUMP, BRANCH, JUMP_IND, SYSCALL; helper for cold TRAP).
    switch (t->kind) {
    case IR_TERM_JUMP:
        if (st.has_self_loop && t->pc == block->pc) {
            emit_x64_self_loop_latch(&st, block, loop_top, t->hint, t->insn);
        } else {
            emit_x64_sync_loop_budget(&st);
            emit_x64_jump_or_chain(&st, block, can_chain, 1, t->pc, X64_RAX, t->hint,
                                   t->hint == IR_HINT_CALL ? t->pc_false : 0, t->insn, IR_JIT_LINK_TAKEN);
        }
        break;
    case IR_TERM_BRANCH: {
        X64Cond cc = emit_x64_cond_flags(&st, t->cond);
        X64Fixup f_false = x64_jcc_placeholder(b, (X64Cond)((unsigned)cc ^ 1u));
        if (st.has_self_loop && t->pc == block->pc) {
            emit_x64_self_loop_latch(&st, block, loop_top, IR_HINT_NONE, t->insn);
        } else {
            emit_x64_sync_loop_budget(&st);
            emit_x64_jump_or_chain(&st, block, can_chain, 1, t->pc, X64_RAX, IR_HINT_NONE, 0, t->insn,
                                   IR_JIT_LINK_TAKEN);
        }
        push_exit(&st, x64_jmp_placeholder(b));
        x64_patch_fixup(b, f_false, x64_pos(b));
        if (st.has_self_loop && t->pc_false == block->pc) {
            emit_x64_self_loop_latch(&st, block, loop_top, IR_HINT_NONE, t->insn);
        } else {
            emit_x64_sync_loop_budget(&st);
            emit_x64_jump_or_chain(&st, block, can_chain, 1, t->pc_false, X64_RAX, IR_HINT_NONE, 0, t->insn,
                                   IR_JIT_LINK_OTHER);
        }
        break;
    }
    case IR_TERM_JUMP_IND:
        emit_load_val(b, X64_RAX, t->target);
        emit_x64_jump_or_chain(&st, block, can_chain, 0, 0, X64_RAX, t->hint,
                               t->hint == IR_HINT_CALL ? t->pc_false : 0, t->insn, IR_JIT_LINK_TAKEN);
        break;
    case IR_TERM_SYSCALL: {
        unsigned ex = st.npinned ? X64_RDX : RX_EXIT;
        if (st.npinned) emit_load_exit(&st, ex);
        emit_x64_guest_addr(&st, X64_RAX, t->pc);
        x64_store_disp(b, 3, RX_STATE, (int32_t)block->guest->pc_offset, X64_RAX);
        x64_mov_ri32(b, X64_RCX, IR_EXIT_SYSCALL);
        x64_store_disp(b, 3, ex, 0, X64_RCX);
        x64_mov_ri32(b, X64_RCX, t->insn);
        x64_store_disp(b, 2, ex, (int32_t)offsetof(IrExit, insn), X64_RCX);
        x64_store_disp(b, 3, ex, (int32_t)offsetof(IrExit, pc), X64_RAX);
        x64_mov_ri32(b, X64_RCX, 0);
        x64_store_disp(b, 3, ex, (int32_t)offsetof(IrExit, info), X64_RCX);
        break;
    }
    case IR_TERM_TRAP:
    default:
        emit_x64_vpins_spill(&st);
        emit_x64_ptr(&st, X64_RDI, (uint64_t)(uintptr_t)block, IR_JIT_RELOC_META_X64);
        x64_mov_rr(b, 1, X64_RSI, RX_STATE);
        emit_load_exit(&st, X64_RDX);
        x64_mov_ri32(b, X64_RCX, 0);
        emit_x64_ptr(&st, X64_RAX, (uint64_t)(uintptr_t)&ir_x64_helper_term, IR_JIT_RELOC_EXE_X64);
        x64_call_reg(b, X64_RAX);
        push_exit_no_spill(&st, x64_jmp_placeholder(b));
        break;
    }

    // Epilogue: normal exits spill pinned V128s back to state; fault/trap slow-path exits already spilled.
    size_t epilogue_spill = x64_pos(b);
    for (size_t k = 0; k < st.exit_len; ++k) x64_patch_fixup(b, st.exits[k], epilogue_spill);
    emit_x64_vpins_spill(&st);

    size_t epilogue_restore = x64_pos(b);
    for (size_t k = 0; k < st.no_spill_len; ++k) x64_patch_fixup(b, st.no_spill_exits[k], epilogue_restore);
    emit_x64_sync_loop_budget(&st);

    x64_add_ri(b, 1, X64_RSP, 8);
    x64_pop(b, X64_R15);
    x64_pop(b, X64_R14);
    x64_pop(b, X64_R13);
    x64_pop(b, X64_R12);
    x64_pop(b, X64_RBX);
    x64_pop(b, X64_RBP);
    x64_ret(b);

    // Out-of-line cold memory stubs (4 KiB TLB fallback + C miss helpers), keeping hot loops tight.
    emit_x64_mem_stubs(&st, block, epilogue_restore);

    if (st.exits != st.exits_inline) free(st.exits);
    if (st.no_spill_exits != st.no_spill_inline) free(st.no_spill_exits);
    if (st.stubs != st.stubs_inline) free(st.stubs);
    if (st.env != env_inline) free(st.env);
    x64_ra_destroy(&st.ra);

    if (st.oom || !x64_ok(b)) return -1;
    *out_bytes = x64_pos(b);
    if (out_nrelocs) *out_nrelocs = st.nrelocs;
    return 0;
}

int ir_x64_emit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes) {
    return ir_x64_emit_impl(block, out, cap_bytes, out_bytes, 0, 0, NULL, 0, NULL);
}

int ir_x64_emit_jit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes) {
    return ir_x64_emit_impl(block, out, cap_bytes, out_bytes, 1, 0, NULL, 0, NULL);
}

int ir_x64_emit_jit_reloc(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                          IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs) {
    return ir_x64_emit_impl(block, out, cap_bytes, out_bytes, 1, 1, relocs, max_relocs, out_nrelocs);
}

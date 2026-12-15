#ifndef ELF_RUNTIME_ARCH_IR_IR_JIT_FAST_H
#define ELF_RUNTIME_ARCH_IR_IR_JIT_FAST_H

// Shared runtime context for VMIA's cross-arch native IR JIT fast paths:
//   1. 256-entry 4 KiB page inline software TLB (CoW-safe & map_gen-guarded)
//   2. 1024-entry RX-only direct block-chaining jump table (skips outer prologue/epilogue)
//   3. Bounded multi-block execution budget (1 for single-step lockstep, N for ir_jit_run)
//
// Both emit_aarch64.c and emit_x86_64.c pad their outer 5-argument JIT prologue to
// IR_JIT_BODY_OFFSET (128 bytes), so every compiled block's inner chaining entry is at
// `(uintptr_t)fn + IR_JIT_BODY_OFFSET` with zero extra metadata or XOM code reads.

#include "arch/window.h"
#include "ir.h"
#include "ir_interp.h"
#include "ir_ops.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    IR_JIT_BODY_OFFSET = 128,
    IR_JIT_TLB_BITS = 8,
    IR_JIT_TLB_SIZE = 1u << IR_JIT_TLB_BITS,       // 256 entries
    IR_JIT_CHAIN_BITS = 10,
    IR_JIT_CHAIN_SIZE = 1u << IR_JIT_CHAIN_BITS,   // 1024 entries
    IR_JIT_RAS_BITS = 4,
    IR_JIT_RAS_SIZE = 1u << IR_JIT_RAS_BITS,       // 16 entries
};

typedef struct IrJitTlbEntry {
    uint64_t rtag;     // guest_addr >> 12 (~0ULL = empty)
    uintptr_t rdelta;  // host_page_base - (uintptr_t)guest_page_base
    uint64_t wtag;     // guest_addr >> 12 (~0ULL = empty)
    uintptr_t wdelta;  // host_page_base - (uintptr_t)guest_page_base
} IrJitTlbEntry;

_Static_assert(sizeof(IrJitTlbEntry) == 32, "IrJitTlbEntry must be 32 bytes (index << 5)");

typedef struct IrJitChainEntry {
    uint64_t pc;       // guest PC (~0ULL = empty)
    uintptr_t body;    // (uintptr_t)fn + IR_JIT_BODY_OFFSET
} IrJitChainEntry;

_Static_assert(sizeof(IrJitChainEntry) == 16, "IrJitChainEntry must be 16 bytes (index << 4)");

typedef struct IrJitRasEntry {
    uint64_t pc;       // predicted return guest PC (~0ULL = empty)
    uintptr_t body;    // (uintptr_t)fn + IR_JIT_BODY_OFFSET (0 when not yet chained)
} IrJitRasEntry;

_Static_assert(sizeof(IrJitRasEntry) == 16, "IrJitRasEntry must be 16 bytes (index << 4)");

// Relocation records for host pointers embedded inside emitted native machine code, enabling
// ASLR-safe persistence and restoration of `IrJitShare` code caches across OS processes.
typedef enum {
    IR_JIT_RELOC_META_A64 = 1, // 4-word AArch64 MOVZ+3xMOVK at `code_off` pointing into `meta_buf`
    IR_JIT_RELOC_EXE_A64 = 2,  // 4-word AArch64 MOVZ+3xMOVK at `code_off` pointing into worker executable
    IR_JIT_RELOC_META_X64 = 3, // 8-byte x86-64 imm64 at `code_off` pointing into `meta_buf`
    IR_JIT_RELOC_EXE_X64 = 4,  // 8-byte x86-64 imm64 at `code_off` pointing into worker executable
} IrJitRelocKind;

typedef struct IrJitReloc {
    uint32_t code_off; // byte offset from the start of the block's emitted machine code
    uint32_t kind;     // IrJitRelocKind
} IrJitReloc;

_Static_assert(sizeof(IrJitReloc) == 8, "IrJitReloc must be 8 bytes");

// Callback supplied by GuestMemory-backed runners (cross_aarch64_elf / cross_x86_64_elf):
// resolves a 4 KiB-aligned guest `page_addr` to a contiguous host pointer if all 4096 bytes
// have READ (and WRITE + exclusive ownership if `write != 0`), else NULL.
// Sets `*cow_split = 1` whenever making the page writable may have relocated CoW sibling pages.
typedef void *(*IrJitPageHostFn)(void *ctx, uint64_t page_addr, int write, int *cow_split);

typedef struct IrJitFastCtx {
    uint64_t budget;                     // +0 : remaining chained block transitions allowed
    void *page_ctx;                      // +8 : opaque argument to page_host
    IrJitPageHostFn page_host;           // +16: optional 4 KiB page resolver
    IrExit *exit;                        // +24: current IrExit pointer for 6-arg C slow-path helpers
    uint64_t *values;                    // +32: current SSA scratch array for cold-fault recovery & V128
    uint32_t cur_op_info;                // +40: (op_idx & 0xffffff) | (size_bytes << 24) for slow path
    uint32_t ras_top;                    // +44: circular 16-entry Return Address Stack top index
    IrJitTlbEntry tlb[IR_JIT_TLB_SIZE];  // +48
    IrJitChainEntry chain[IR_JIT_CHAIN_SIZE];
    IrJitRasEntry ras[IR_JIT_RAS_SIZE];
} IrJitFastCtx;

static inline uint32_t ir_jit_chain_index(uint64_t pc) {
    return (uint32_t)((pc ^ (pc >> 10)) & (IR_JIT_CHAIN_SIZE - 1u));
}

static inline void ir_jit_tlb_flush(IrJitFastCtx *fast) {
    memset(fast->tlb, 0xff, sizeof(fast->tlb));
}

static inline void ir_jit_chain_flush(IrJitFastCtx *fast) {
    for (uint32_t i = 0; i < IR_JIT_CHAIN_SIZE; ++i) {
        fast->chain[i].pc = ~UINT64_C(0);
        fast->chain[i].body = 0;
    }
    fast->ras_top = 0;
    for (uint32_t i = 0; i < IR_JIT_RAS_SIZE; ++i) {
        fast->ras[i].pc = ~UINT64_C(0);
        fast->ras[i].body = 0;
    }
}

// Resolves a contiguous host pointer for [addr, addr + size) across paged, linear, and
// GuestMemory/subpage (fast->page_host) backends, keeping fast->tlb coherent on CoW splits.
static inline void *ir_jit_direct_ptr(const IrMemory *m, IrJitFastCtx *fast,
                                      uint64_t addr, size_t size, int write) {
    if (m->paged) {
        if (write && fast) ir_jit_tlb_flush(fast);
        unsigned need = write ? (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE) : GUEST_WINDOW_PAGE_READ;
        return (void *)guest_window_paged_access(m->paged, addr, (unsigned)size, need);
    }
    if (m->limit && size <= m->limit && addr <= m->limit - size) {
        return (void *)(m->delta + (uintptr_t)addr);
    }
    if (fast && size <= 4096u && ((addr & 0xfffu) <= 4096u - size)) {
        uint64_t tag = addr >> 12;
        IrJitTlbEntry *e = &fast->tlb[tag & (IR_JIT_TLB_SIZE - 1u)];
        if (write) {
            if (e->wtag == tag) return (void *)(e->wdelta + (uintptr_t)addr);
        } else {
            if (e->rtag == tag) return (void *)(e->rdelta + (uintptr_t)addr);
            if (e->wtag == tag) return (void *)(e->wdelta + (uintptr_t)addr);
        }
        if (fast->page_host) {
            uint64_t page_addr = addr & ~UINT64_C(0xfff);
            int cow_split = 0;
            void *hpage = fast->page_host(fast->page_ctx, page_addr, write, &cow_split);
            if (write && cow_split) ir_jit_tlb_flush(fast);
            if (hpage) {
                uintptr_t delta = (uintptr_t)hpage - (uintptr_t)page_addr;
                e->rtag = tag;
                e->rdelta = delta;
                if (write) {
                    e->wtag = tag;
                    e->wdelta = delta;
                }
                return (uint8_t *)hpage + (addr & 0xfffu);
            }
        }
    }
    return NULL;
}

// Slow-path scalar load (1/2/4/8 bytes) with automatic 4 KiB TLB fill.
static inline uint64_t ir_jit_tlb_load_slow(const IrMemory *m, IrJitFastCtx *fast,
                                            uint64_t addr, uint32_t size, int *out_fault) {
    *out_fault = 0;
    if (fast && ((addr & 0xfffu) <= 4096u - size)) {
        uint64_t page_addr = addr & ~UINT64_C(0xfff);
        void *hpage = NULL;
        if (m->paged) {
            hpage = (void *)guest_window_paged_access(m->paged, page_addr, 4096u, GUEST_WINDOW_PAGE_READ);
        } else if (m->limit && page_addr <= m->limit && 4096u <= m->limit - page_addr) {
            hpage = (void *)(m->delta + (uintptr_t)page_addr);
        } else if (fast->page_host) {
            int dummy = 0;
            hpage = fast->page_host(fast->page_ctx, page_addr, 0, &dummy);
        }
        if (hpage) {
            uint64_t tag = addr >> 12;
            uintptr_t delta = (uintptr_t)hpage - (uintptr_t)page_addr;
            IrJitTlbEntry *e = &fast->tlb[tag & (IR_JIT_TLB_SIZE - 1u)];
            e->rtag = tag;
            e->rdelta = delta;
            uint64_t val = 0;
            memcpy(&val, (const uint8_t *)hpage + (addr & 0xfffu), size);
            return val;
        }
    }

    uint64_t val = 0;
    if (m->paged) {
        void *p = (void *)guest_window_paged_access(m->paged, addr, size, GUEST_WINDOW_PAGE_READ);
        if (p) {
            memcpy(&val, p, size);
            return val;
        }
    } else if (m->limit && size <= m->limit && addr <= m->limit - size) {
        memcpy(&val, (const void *)(m->delta + (uintptr_t)addr), size);
        return val;
    }
    int fault = m->read(m->ctx, addr, &val, size);
    if (fault != 0) {
        *out_fault = fault;
        return 0;
    }
    return val;
}

// Slow-path scalar store (1/2/4/8 bytes) with CoW-safe 4 KiB TLB invalidation & fill.
static inline int ir_jit_tlb_store_slow(const IrMemory *m, IrJitFastCtx *fast,
                                        uint64_t addr, uint64_t val, uint32_t size) {
    if (fast && ((addr & 0xfffu) <= 4096u - size)) {
        uint64_t page_addr = addr & ~UINT64_C(0xfff);
        void *hpage = NULL;
        if (m->paged) {
            // guest_window_paged_access with WRITE may split a CoW chunk -> flush stale entries first.
            ir_jit_tlb_flush(fast);
            hpage = (void *)guest_window_paged_access(m->paged, page_addr, 4096u,
                                                      GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
        } else if (m->limit && page_addr <= m->limit && 4096u <= m->limit - page_addr) {
            hpage = (void *)(m->delta + (uintptr_t)page_addr);
        } else if (fast->page_host) {
            int cow_split = 0;
            hpage = fast->page_host(fast->page_ctx, page_addr, 1, &cow_split);
            if (cow_split) ir_jit_tlb_flush(fast);
        }
        if (hpage) {
            uint64_t tag = addr >> 12;
            uintptr_t delta = (uintptr_t)hpage - (uintptr_t)page_addr;
            IrJitTlbEntry *e = &fast->tlb[tag & (IR_JIT_TLB_SIZE - 1u)];
            e->rtag = tag;
            e->rdelta = delta;
            e->wtag = tag;
            e->wdelta = delta;
            memcpy((uint8_t *)hpage + (addr & 0xfffu), &val, size);
            return 0;
        }
    }

    if (m->paged) {
        if (fast) ir_jit_tlb_flush(fast);
        void *p = (void *)guest_window_paged_access(m->paged, addr, size,
                                                    GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
        if (p) {
            memcpy(p, &val, size);
            return 0;
        }
    } else if (m->limit && size <= m->limit && addr <= m->limit - size) {
        memcpy((void *)(m->delta + (uintptr_t)addr), &val, size);
        return 0;
    }
    if (fast) ir_jit_tlb_flush(fast);
    return m->write(m->ctx, addr, &val, size);
}

// Slow-path 128-bit load with automatic 4 KiB TLB fill.
static inline IrV128 ir_jit_tlb_load_v128_slow(const IrMemory *m, IrJitFastCtx *fast,
                                               uint64_t addr, unsigned aux, int *out_fault) {
    *out_fault = 0;
    if ((aux & IR_MEM_ALIGNED) && (addr & 15u) != 0) {
        *out_fault = IR_FAULT_GENERAL;
        return (IrV128){0, 0};
    }
    unsigned char buf[16] = {0};
    if (fast && ((addr & 0xfffu) <= 4096u - 16u)) {
        uint64_t page_addr = addr & ~UINT64_C(0xfff);
        void *hpage = NULL;
        if (m->paged) {
            hpage = (void *)guest_window_paged_access(m->paged, page_addr, 4096u, GUEST_WINDOW_PAGE_READ);
        } else if (m->limit && page_addr <= m->limit && 4096u <= m->limit - page_addr) {
            hpage = (void *)(m->delta + (uintptr_t)page_addr);
        } else if (fast->page_host) {
            int dummy = 0;
            hpage = fast->page_host(fast->page_ctx, page_addr, 0, &dummy);
        }
        if (hpage) {
            uint64_t tag = addr >> 12;
            uintptr_t delta = (uintptr_t)hpage - (uintptr_t)page_addr;
            IrJitTlbEntry *e = &fast->tlb[tag & (IR_JIT_TLB_SIZE - 1u)];
            e->rtag = tag;
            e->rdelta = delta;
            memcpy(buf, (const uint8_t *)hpage + (addr & 0xfffu), 16u);
            return ir_v128_from(buf);
        }
    }
    if (m->paged) {
        void *p = (void *)guest_window_paged_access(m->paged, addr, 16u, GUEST_WINDOW_PAGE_READ);
        if (p) {
            memcpy(buf, p, 16u);
            return ir_v128_from(buf);
        }
    } else if (m->limit && 16u <= m->limit && addr <= m->limit - 16u) {
        memcpy(buf, (const void *)(m->delta + (uintptr_t)addr), 16u);
        return ir_v128_from(buf);
    }
    int fault = m->read(m->ctx, addr, buf, 16u);
    if (fault != 0) {
        *out_fault = fault;
        return (IrV128){0, 0};
    }
    return ir_v128_from(buf);
}

// Slow-path 128-bit store with CoW-safe 4 KiB TLB invalidation & fill.
static inline int ir_jit_tlb_store_v128_slow(const IrMemory *m, IrJitFastCtx *fast,
                                             uint64_t addr, IrV128 val, unsigned aux) {
    if ((aux & IR_MEM_ALIGNED) && (addr & 15u) != 0) return IR_FAULT_GENERAL;
    unsigned char buf[16];
    ir_v128_bytes(val, buf);
    if (fast && ((addr & 0xfffu) <= 4096u - 16u)) {
        uint64_t page_addr = addr & ~UINT64_C(0xfff);
        void *hpage = NULL;
        if (m->paged) {
            ir_jit_tlb_flush(fast);
            hpage = (void *)guest_window_paged_access(m->paged, page_addr, 4096u,
                                                      GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
        } else if (m->limit && page_addr <= m->limit && 4096u <= m->limit - page_addr) {
            hpage = (void *)(m->delta + (uintptr_t)page_addr);
        } else if (fast->page_host) {
            int cow_split = 0;
            hpage = fast->page_host(fast->page_ctx, page_addr, 1, &cow_split);
            if (cow_split) ir_jit_tlb_flush(fast);
        }
        if (hpage) {
            uint64_t tag = addr >> 12;
            uintptr_t delta = (uintptr_t)hpage - (uintptr_t)page_addr;
            IrJitTlbEntry *e = &fast->tlb[tag & (IR_JIT_TLB_SIZE - 1u)];
            e->rtag = tag;
            e->rdelta = delta;
            e->wtag = tag;
            e->wdelta = delta;
            memcpy((uint8_t *)hpage + (addr & 0xfffu), buf, 16u);
            return 0;
        }
    }
    if (m->paged) {
        if (fast) ir_jit_tlb_flush(fast);
        void *p = (void *)guest_window_paged_access(m->paged, addr, 16u,
                                                    GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
        if (p) {
            memcpy(p, buf, 16u);
            return 0;
        }
    } else if (m->limit && 16u <= m->limit && addr <= m->limit - 16u) {
        memcpy((void *)(m->delta + (uintptr_t)addr), buf, 16u);
        return 0;
    }
    if (fast) ir_jit_tlb_flush(fast);
    return m->write(m->ctx, addr, buf, 16u);
}

// ---- Information-theoretic IR_OP_COLD cold-fault / trap state recovery ----------------------
//
// Operations marked `IR_OP_COLD` by `ir_optimize()` carry zero observable information on any
// normal fallthrough or `IR_EXIT_IF(IR_TRAP_NONE)` side exit; they are skipped completely on the
// hot native code path and reconstructed here ONLY when the block exits early at `at` via a memory
// fault or trap (matching `ir_interp.c:recover()` bit-for-bit).

static inline IrV128 ir_jit_cold_read_val(const IrBlock *b, const uint64_t *values, IrValue v) {
    if (v >= b->nops) return (IrV128){0, 0};
    const IrOp *def = &b->ops[v];
    if (def->op == IR_CONST) return (IrV128){def->imm & ir_mask((IrType)def->ty), 0};
    if (!values) return (IrV128){0, 0};
    if ((IrType)def->ty == IR_V128) return (IrV128){values[2u * v], values[2u * v + 1u]};
    return (IrV128){values[2u * v] & ir_mask((IrType)def->ty), 0};
}

static inline IrV128 ir_jit_eval_pure(const IrOp *op, IrV128 va, IrV128 vb, IrV128 vc) {
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    uint64_t a = va.lo, bb = vb.lo, c = vc.lo, r = 0;
    switch ((IrOpcode)op->op) {
    case IR_CONST: r = op->imm; break;
    case IR_ADD: r = ir_op_add(ty, a, bb); break;
    case IR_SUB: r = ir_op_sub(ty, a, bb); break;
    case IR_MUL: r = ir_op_mul(ty, a, bb); break;
    case IR_AND: if (ty == IR_V128) return ir_op_v128_bitwise(IR_AND, va, vb); r = a & bb; break;
    case IR_OR:  if (ty == IR_V128) return ir_op_v128_bitwise(IR_OR, va, vb);  r = a | bb; break;
    case IR_XOR: if (ty == IR_V128) return ir_op_v128_bitwise(IR_XOR, va, vb); r = a ^ bb; break;
    case IR_ANDN:if (ty == IR_V128) return ir_op_v128_bitwise(IR_ANDN, va, vb); r = ~a & bb; break;
    case IR_NOT: if (ty == IR_V128) return ir_op_v128_bitwise(IR_NOT, va, vb); r = ~a; break;
    case IR_SHL: r = ir_op_shl(ty, a, bb); break;
    case IR_SHR: r = ir_op_shr(ty, a, bb); break;
    case IR_SAR: r = ir_op_sar(ty, a, bb); break;
    case IR_ROL: r = ir_op_rol(ty, a, bb); break;
    case IR_ROR: r = ir_op_ror(ty, a, bb); break;
    case IR_NEG: r = ir_op_neg(ty, a); break;
    case IR_CLZ: r = ir_op_clz(ty, a); break;
    case IR_CTZ: r = ir_op_ctz(ty, a); break;
    case IR_POPCNT: r = ir_op_popcnt(ty, a); break;
    case IR_BSWAP: r = ir_op_bswap(ty, a); break;
    case IR_PARITY8: r = ir_op_parity8(a); break;
    case IR_UMULH: r = ir_op_umulh(a, bb); break;
    case IR_SMULH: r = ir_op_smulh(a, bb); break;
    case IR_UDIV: r = ir_op_udiv(ty, a, bb); break;
    case IR_UREM: r = ir_op_urem(ty, a, bb); break;
    case IR_SDIV: r = ir_op_sdiv(ty, a, bb); break;
    case IR_SREM: r = ir_op_srem(ty, a, bb); break;
    case IR_UDIV2: r = ir_op_udiv2(a, bb, c); break;
    case IR_UREM2: r = ir_op_urem2(a, bb, c); break;
    case IR_SDIV2: r = ir_op_sdiv2(a, bb, c); break;
    case IR_SREM2: r = ir_op_srem2(a, bb, c); break;
    case IR_UDIV2_FAULTS: r = ir_op_udiv2_faults(a, bb, c); break;
    case IR_SDIV2_FAULTS: r = ir_op_sdiv2_faults(a, bb, c); break;
    case IR_EQ:  r = sty == IR_V128 ? (va.lo == vb.lo && va.hi == vb.hi) : ir_op_eq(sty, a, bb); break;
    case IR_NE:  r = sty == IR_V128 ? (va.lo != vb.lo || va.hi != vb.hi) : ir_op_ne(sty, a, bb); break;
    case IR_LTU: r = ir_op_ltu(sty, a, bb); break;
    case IR_LEU: r = ir_op_leu(sty, a, bb); break;
    case IR_LTS: r = ir_op_lts(sty, a, bb); break;
    case IR_LES: r = ir_op_les(sty, a, bb); break;
    case IR_SELECT: return a ? vb : vc;
    case IR_ZEXT: return (IrV128){ir_op_zext(sty, a), 0};
    case IR_SEXT: r = ir_op_sext(sty, ty, a); break;
    case IR_TRUNC: r = ir_op_trunc(ty, a); break;
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VCMPGT:
    case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
        return ir_op_vlanes((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VEXTMUL: return ir_op_vextmul(op->aux, va, vb);
    case IR_VSPLAT: return ir_op_vsplat(1u << op->aux, a);
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI: return ir_op_vshift((IrOpcode)op->op, 1u << op->aux, va, bb);
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV: return ir_op_vshiftv((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VPACKSS: case IR_VPACKUS: return ir_op_vpack((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VPMADDWD: return ir_op_vpmaddwd(va, vb);
    case IR_VPSADBW: return ir_op_vpsadbw(va, vb);
    case IR_VBSHL: case IR_VBSHR: return ir_op_vbshift((IrOpcode)op->op, va, op->imm);
    case IR_VSHUF32: return ir_op_vshuf32(va, op->imm);
    case IR_VUNPCKL: case IR_VUNPCKH: return ir_op_vunpack((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VSWIZZLE: return ir_op_vswizzle(va, vb);
    case IR_VMOVMSK8: r = ir_op_vmovmsk8(va); break;
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: r = ir_op_farith((IrOpcode)op->op, ty, a, bb); break;
    case IR_FSQRT: r = ir_op_fsqrt(ty, a); break;
    case IR_FEQ: case IR_FLT: case IR_FLE: r = ir_op_fcmp((IrOpcode)op->op, sty, a, bb); break;
    case IR_FTOSI: r = ir_op_ftosi(ty, sty, a); break;
    case IR_SITOF: r = ir_op_sitof(ty, sty, a); break;
    case IR_FCVT: r = ir_op_fcvt(ty, a); break;
    default: break;
    }
    return (IrV128){r & ir_mask(ty == IR_VOID ? IR_I64 : ty), 0};
}

static inline void ir_jit_recover_cold(const IrBlock *b, uint64_t *values, void *state, uint32_t at) {
    if (!b || !values || !state) return;
    unsigned char *st = (unsigned char *)state;
    for (uint32_t i = 0; i < at && i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (!(op->flags & IR_OP_COLD)) continue;
        if (op->op == IR_PUT) {
            if (ir_op_cold_put_applies(b, i, at)) {
                IrV128 x = ir_jit_cold_read_val(b, values, op->a);
                if ((IrType)op->sty == IR_V128) ir_v128_bytes(x, st + op->imm);
                else ir_store_le(st + op->imm, x.lo, ir_type_bytes((IrType)op->sty));
            }
        } else {
            IrV128 va = ir_jit_cold_read_val(b, values, op->a);
            IrV128 vb = ir_jit_cold_read_val(b, values, op->b);
            IrV128 vc = ir_jit_cold_read_val(b, values, op->c);
            IrV128 res = ir_jit_eval_pure(op, va, vb, vc);
            values[2u * i] = res.lo;
            values[2u * i + 1u] = res.hi;
        }
    }
}

#endif

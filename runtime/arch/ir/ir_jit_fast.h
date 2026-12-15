#ifndef ELF_RUNTIME_ARCH_IR_IR_JIT_FAST_H
#define ELF_RUNTIME_ARCH_IR_IR_JIT_FAST_H

// Shared runtime context for VMIA's cross-arch native IR JIT fast paths:
//   1. 256-entry 4 KiB page inline software TLB (CoW-safe & map_gen-guarded)
//   2. 1024-entry RX-only direct block-chaining jump table (skips outer prologue/epilogue)
//   3. Bounded multi-block execution budget (1 for single-step lockstep, N for ir_jit_run)
//
// Both emit_aarch64.c and emit_x86_64.c pad their outer 5-argument JIT prologue to
// IR_JIT_BODY_OFFSET (64 bytes), so every compiled block's inner chaining entry is at
// `(uintptr_t)fn + IR_JIT_BODY_OFFSET` with zero extra metadata or XOM code reads.

#include "arch/window.h"
#include "ir_interp.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    IR_JIT_BODY_OFFSET = 64,
    IR_JIT_TLB_BITS = 8,
    IR_JIT_TLB_SIZE = 1u << IR_JIT_TLB_BITS,       // 256 entries
    IR_JIT_CHAIN_BITS = 10,
    IR_JIT_CHAIN_SIZE = 1u << IR_JIT_CHAIN_BITS,   // 1024 entries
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
    uint32_t cur_op_info;                // +32: (op_idx & 0xffffff) | (size_bytes << 24) for slow path
    uint32_t pad_;                       // +36
    IrJitTlbEntry tlb[IR_JIT_TLB_SIZE];  // +40
    IrJitChainEntry chain[IR_JIT_CHAIN_SIZE];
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

#endif

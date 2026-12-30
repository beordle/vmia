#ifndef ELF_RUNTIME_ARCH_IR_IR_JIT_FAST_H
#define ELF_RUNTIME_ARCH_IR_IR_JIT_FAST_H

// Shared runtime context for VMIA's cross-arch native IR JIT fast paths:
//   1. 256-entry 4 KiB page inline software TLB (CoW-safe & map_gen-guarded)
//   2. 1024-entry RX-only direct block-chaining jump table (skips outer prologue/epilogue)
//   3. Bounded multi-block execution budget (1 for single-step lockstep, N for ir_jit_run)
//   4. Per-exit link slots (IrJitLink): where a block's exit last went, found by an index that is
//      the exit's own rather than by hashing the target at run time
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
    IR_JIT_ENV_MAX_SPAN = 256,
    IR_JIT_TLB_BITS = 8,
    IR_JIT_TLB_SIZE = 1u << IR_JIT_TLB_BITS,       // 256 entries
    IR_JIT_CHAIN_BITS = 14,
    IR_JIT_CHAIN_SIZE = 1u << IR_JIT_CHAIN_BITS,   // 16384 entries
    IR_JIT_RAS_BITS = 5,
    IR_JIT_RAS_SIZE = 1u << IR_JIT_RAS_BITS,       // 32 entries
    IR_JIT_LINK_BITS = 16,
    IR_JIT_LINK_SIZE = 1u << IR_JIT_LINK_BITS,     // 65536 slots, of which a page costs memory once used
    IR_JIT_LINK_NOTES = 1u << 17,                  // links made before all are dropped at once
};

// Contiguous non-CoW RW superpage extent fast lane (`stk_ext` for stack, `rw_ext` for heap/data):
// `(uint64_t)(addr - base) < limit256` guarantees `[addr, addr + 256)` is 100% readable & writable
// in one contiguous host span `[base + delta, end + delta)` (even across 4 KiB page boundaries).
typedef struct IrJitExtent {
    uint64_t base;      // +0 : guest start VA (~0ULL when empty)
    uint64_t limit256;  // +8 : span >= 256 ? (span - 256) : 0 (0 disables fast lane unconditionally)
    uintptr_t delta;    // +16: host_base - (uintptr_t)guest_base
    uint64_t end;       // +24: guest end VA (base + span)
} IrJitExtent;

_Static_assert(sizeof(IrJitExtent) == 32, "IrJitExtent must be 32 bytes");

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

// A link slot: where one exit of a block last went. Emitted code never changes after it is made
// (it is shared between processes and kept on disk, ir_jit_share.h), so a block is linked to the
// next through data of the thread running it: the exit compares the address it is going to with the
// slot's and jumps through the slot. The slot is found by the exit, not by the target: its index is
// a constant in the code (ir_jit_link_at), the same for every thread and process that runs the
// code. Whoever has a block made gives it a run of slots of its own (IrBlock.link_base); a run that
// passes the table's end starts again at its beginning, and two exits that so share a slot only
// take turns in it, since the target is compared. ir_jit.c fills a slot when an exit reported that
// it missed (IrJitFastCtx.link_req) and empties it whenever the chain table loses the same block
// (ir_jit_chain_flush, ir_jit_links_drop).
typedef struct IrJitLink {
    uint64_t key;      // the target's guest PC + 1; 0 = empty, so memory never written holds none
    uintptr_t body;    // (uintptr_t)fn + IR_JIT_BODY_OFFSET of the target's code
} IrJitLink;

_Static_assert(sizeof(IrJitLink) == 16, "IrJitLink must be 16 bytes (index << 4)");

// One link made (IrJitFastCtx.link_notes): the slot it filled, and the next note of a link to the
// same block (index + 1, 0 ends the list), so that a block's links are found when it goes.
typedef struct IrJitLinkNote {
    uint32_t at;
    uint32_t next;
} IrJitLinkNote;

// A block's slots, from IrBlock.link_base on.
enum {
    IR_JIT_LINK_TAKEN = 0, // the terminator: a direct jump or call, a branch taken, an indirect jump's last target
    IR_JIT_LINK_OTHER = 1, // the terminator: a branch not taken; the block at a call's return address
    IR_JIT_LINK_SIDE = 2,  // then one for each exit before the block's end (IR_EXIT_IF without a trap), in order
};

static inline uint32_t ir_jit_link_at(const IrBlock *b, uint32_t which) {
    return (b->link_base + which) & (IR_JIT_LINK_SIZE - 1u);
}

// How many slots the block's code uses.
static inline uint32_t ir_jit_block_links(const IrBlock *b) {
    uint32_t n = IR_JIT_LINK_SIDE;
    for (uint32_t i = 0; i < b->nops; ++i) {
        if (b->ops[i].op == IR_EXIT_IF && b->ops[i].aux == IR_TRAP_NONE) ++n;
    }
    return n;
}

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

// The calling convention of emitted code and of the C functions it calls: the host's own, but on
// x86-64 System V's everywhere (emit_x86_64.c), which is not Windows'.
#if defined(_WIN32) && defined(__x86_64__)
#define IR_JIT_ABI __attribute__((sysv_abi))
#else
#define IR_JIT_ABI
#endif

// Callback supplied by GuestMemory-backed runners (cross_elf / cross_x86_64_elf):
// resolves a 4 KiB-aligned guest `page_addr` to a contiguous host pointer if all 4096 bytes
// have READ (and WRITE + exclusive ownership if `write != 0`), else NULL.
// Sets `*cow_split = 1` whenever making the page writable may have relocated CoW sibling pages.
typedef void *(*IrJitPageHostFn)(void *ctx, uint64_t page_addr, int write, int *cow_split);
// The extent that holds `addr`: 1 with `*out` filled, else 0. With 0 it may leave in `*out` the
// range [base, end) around `addr` in which it would answer 0 for every address until the memory's
// layout changes there (limit256 0; end 0 when it does not say).
typedef int (*IrJitExtentFn)(void *ctx, uint64_t addr, IrJitExtent *out, int *is_stack);

typedef struct IrJitFastCtx {
    uint64_t budget;                     // +0  : remaining chained block transitions allowed
    void *page_ctx;                      // +8  : opaque argument to page_host / extent_host
    IrJitPageHostFn page_host;           // +16 : optional 4 KiB page resolver
    IrJitExtentFn extent_host;           // +24 : optional contiguous RW superpage extent resolver
    IrExit *exit;                        // +32 : current IrExit pointer for 6-arg C slow-path helpers
    uint64_t *values;                    // +40 : current SSA scratch array for cold-fault recovery & V128
    uint32_t cur_op_info;                // +48 : (op_idx & 0xffffff) | (size_bytes << 24) for slow path
    uint32_t ras_top;                    // +52 : circular 32-entry Return Address Stack top index
    uint64_t env_guest_base;             // +56 : saved guest env_start when LEADER falls back to C slow path
    IrJitExtent stk_ext;                 // +64 : contiguous RW thread stack superpage fast lane
    IrJitExtent rw_ext;                  // +96 : contiguous RW primary heap/array superpage fast lane
    IrJitTlbEntry tlb[IR_JIT_TLB_SIZE];  // +128: 256-entry 4 KiB page software TLB (<= 504 for A64 LDP!)
    IrJitChainEntry chain[IR_JIT_CHAIN_SIZE];
    IrJitRasEntry ras[IR_JIT_RAS_SIZE];
    // Link slots (IrJitLink), IR_JIT_LINK_SIZE of them, zeroed; NULL where there are none, and then
    // no code that uses them may run with a budget (an exit looks at its slot only once it has
    // taken one from the budget). The owner of the context allocates them (ir_jit_links_alloc).
    IrJitLink *links;
    // What an exit that found its slot empty or holding another target left for whoever runs the
    // next block: the slot's index + 1. Zeroed before a block is entered from outside.
    uint32_t link_req;
    uint32_t link_notes_len;
    IrJitLinkNote *link_notes; // IR_JIT_LINK_NOTES of them: every link made since the last flush
    uint64_t link_epoch;       // counts the flushes: a list of notes kept from before one is void
    // Guest memory [no_ext_lo, no_ext_hi) in which extent_host last found no extent, as it said
    // itself (IrJitExtentFn): it is not asked again for an address there. Kept only where every
    // change of the memory's layout is told (no_ext_keep: ir_jit_attach_space), and forgotten with
    // the TLB.
    uint64_t no_ext_lo, no_ext_hi;
    int no_ext_keep;
    // The bits of a guest address that the guest's loads and stores ignore (ir_jit_set_data_tags),
    // as bits of a TLB tag: a page may have an entry for each value of them.
    uint64_t data_tags;
    // Set by the host's SIGBUS handler for the access whose slow path runs next (IrBlock.direct):
    // the page is the guest's, what is behind it is gone (IR_FAULT_BUS). That slow path clears it.
    uint32_t host_bus;
    const IrMemory *mem;                 // current IrMemory pointer when x86-64 pins GPRs in R12/R13
} IrJitFastCtx;

static inline uint32_t ir_jit_chain_index(uint64_t pc) {
    return (uint32_t)((pc ^ (pc >> IR_JIT_CHAIN_BITS)) & (IR_JIT_CHAIN_SIZE - 1u));
}

static inline void ir_jit_tlb_flush(IrJitFastCtx *fast) {
    fast->stk_ext = (IrJitExtent){.base = ~UINT64_C(0), .limit256 = 0, .delta = 0, .end = 0};
    fast->rw_ext = (IrJitExtent){.base = ~UINT64_C(0), .limit256 = 0, .delta = 0, .end = 0};
    fast->no_ext_lo = fast->no_ext_hi = 0;
    memset(fast->tlb, 0xff, sizeof(fast->tlb));
}

// Whether extent_host is known to have no extent for `addr` (IrJitFastCtx.no_ext_lo).
static inline int ir_jit_no_extent(const IrJitFastCtx *fast, uint64_t addr) {
    return addr - fast->no_ext_lo < fast->no_ext_hi - fast->no_ext_lo;
}

// Drops what the TLB and the extents hold of guest memory in [lo, hi).
static inline void ir_jit_tlb_forget(IrJitFastCtx *fast, uint64_t lo, uint64_t hi) {
    if (hi <= lo) return;
    if (fast->no_ext_lo < hi && lo < fast->no_ext_hi) fast->no_ext_lo = fast->no_ext_hi = 0;
    IrJitExtent *ext[2] = {&fast->stk_ext, &fast->rw_ext};
    for (unsigned i = 0; i < 2u; ++i) {
        if (ext[i]->limit256 != 0 && ext[i]->base < hi && lo < ext[i]->end)
            *ext[i] = (IrJitExtent){.base = ~UINT64_C(0), .limit256 = 0, .delta = 0, .end = 0};
    }
    uint64_t first = lo >> 12, last = (hi - 1u) >> 12, keep = ~fast->data_tags;
    if (last - first < IR_JIT_TLB_SIZE) {
        for (uint64_t tag = first; tag <= last; ++tag) {
            IrJitTlbEntry *e = &fast->tlb[tag & (IR_JIT_TLB_SIZE - 1u)];
            if ((e->rtag & keep) == tag) e->rtag = ~UINT64_C(0);
            if ((e->wtag & keep) == tag) e->wtag = ~UINT64_C(0);
        }
        return;
    }
    for (unsigned i = 0; i < IR_JIT_TLB_SIZE; ++i) {
        IrJitTlbEntry *e = &fast->tlb[i];
        if ((e->rtag & keep) >= first && (e->rtag & keep) <= last) e->rtag = ~UINT64_C(0);
        if ((e->wtag & keep) >= first && (e->wtag & keep) <= last) e->wtag = ~UINT64_C(0);
    }
}

static inline void ir_jit_tlb_try_fill_extent(const IrMemory *m, IrJitFastCtx *fast,
                                              uint64_t addr, int want_stack) {
    if (!fast || m->paged) return;
    if (m->limit >= 4096u && addr < m->limit) {
        IrJitExtent ext = {
            .base = 0,
            .limit256 = m->limit - IR_JIT_ENV_MAX_SPAN,
            .delta = m->delta,
            .end = m->limit,
        };
        fast->stk_ext = ext;
        fast->rw_ext = ext;
        return;
    }
    if (fast->extent_host && !ir_jit_no_extent(fast, addr)) {
        IrJitExtent ext = {0};
        int is_stk = 0;
        if (!fast->extent_host(fast->page_ctx, addr, &ext, &is_stk)) {
            if (fast->no_ext_keep && ext.base <= addr && addr < ext.end) {
                fast->no_ext_lo = ext.base;
                fast->no_ext_hi = ext.end;
            }
        } else if (ext.end > ext.base && (ext.end - ext.base) >= 4096u &&
                   ext.limit256 == (ext.end - ext.base) - IR_JIT_ENV_MAX_SPAN) {
            if (want_stack) {
                fast->stk_ext = ext;
            } else if (is_stk) {
                if (fast->stk_ext.limit256 == 0) fast->stk_ext = ext;
                if (fast->rw_ext.limit256 == 0) fast->rw_ext = ext;
            } else {
                fast->rw_ext = ext;
            }
        }
    }
}

// ---- Intra-block Base+Displacement TLB Envelope CSE & Stack Fast-Lane Analysis --------------

typedef enum {
    IR_JIT_ENV_STANDALONE = 0,
    IR_JIT_ENV_LEADER = 1,
    IR_JIT_ENV_FOLLOWER = 2,
} IrJitMemEnvRole;

typedef struct IrJitMemEnv {
    uint8_t role;       // IrJitMemEnvRole
    uint8_t is_stack;   // 1 -> route superpage probe to `stk_ext`, 0 -> `rw_ext`
    uint8_t env_write;  // LEADER: 1 if any op in the envelope is an IR_STORE (requires wtag on 4K TLB)
    uint16_t span;      // LEADER: total byte span [env_start, env_start + span), 1..IR_JIT_ENV_MAX_SPAN
    uint16_t off;       // byte offset within envelope: addr_k == env_start + off (mod 2^64), 0..255
} IrJitMemEnv;

static inline int ir_jit_is_fast_store_state(const IrOp *op, int with_fast) {
    if (!with_fast || op->op != IR_STORE_STATE || op->b != IR_NONE) return 0;
    uint32_t off = ir_state_span_offset(op->imm);
    uint32_t bytes = ir_state_span_bytes(op->imm);
    return (bytes == 16u || bytes == 32u) && (off & 15u) == 0 && (off + bytes) <= 0xfff0u;
}

typedef struct IrJitAddrKey {
    IrValue a; // primary non-const term
    IrValue b; // optional second additive term (IR_NONE if single term)
} IrJitAddrKey;

static inline void ir_jit_peel_const_add(const IrBlock *b, IrValue *cur_io, uint64_t *acc_io) {
    IrValue cur = *cur_io;
    uint64_t acc = *acc_io;
    for (unsigned hop = 0; hop < 16u && cur < b->nops; ++hop) {
        const IrOp *op = &b->ops[cur];
        if ((IrType)op->ty != IR_I64) break;
        if (op->op == IR_ADD) {
            if (op->b < b->nops && ir_is_plain_const(&b->ops[op->b])) {
                acc += b->ops[op->b].imm;
                cur = op->a;
                continue;
            }
            if (op->a < b->nops && ir_is_plain_const(&b->ops[op->a])) {
                acc += b->ops[op->a].imm;
                cur = op->b;
                continue;
            }
        } else if (op->op == IR_SUB) {
            if (op->b < b->nops && ir_is_plain_const(&b->ops[op->b])) {
                acc -= b->ops[op->b].imm;
                cur = op->a;
                continue;
            }
        }
        break;
    }
    *cur_io = cur;
    *acc_io = acc;
}

static inline void ir_jit_decompose_addr_key(const IrBlock *b, IrValue addr_val,
                                             IrJitAddrKey *out_key, int64_t *out_disp) {
    IrValue cur = addr_val;
    uint64_t acc = 0;
    ir_jit_peel_const_add(b, &cur, &acc);
    IrJitAddrKey key = {cur, IR_NONE};
    // Also normalize x86 SIB trees of the form `(base + disp) + index` into `{base, index} + disp`.
    if (cur < b->nops && b->ops[cur].op == IR_ADD && (IrType)b->ops[cur].ty == IR_I64) {
        IrValue ta = b->ops[cur].a;
        IrValue tb = b->ops[cur].b;
        ir_jit_peel_const_add(b, &ta, &acc);
        ir_jit_peel_const_add(b, &tb, &acc);
        key.a = ta;
        key.b = tb;
    }
    int64_t disp = (int64_t)acc;
    if (disp < -(1 << 20) || disp > (1 << 20)) {
        out_key->a = addr_val;
        out_key->b = IR_NONE;
        *out_disp = 0;
        return;
    }
    *out_key = key;
    *out_disp = disp;
}

static inline void ir_jit_decompose_addr(const IrBlock *b, IrValue addr_val,
                                         IrValue *out_root, int64_t *out_disp) {
    IrJitAddrKey key;
    ir_jit_decompose_addr_key(b, addr_val, &key, out_disp);
    *out_root = key.b == IR_NONE ? key.a : addr_val;
}

static inline int ir_jit_root_is_stack(const IrBlock *b, const IrOp *op, IrValue root_base) {
    if (op->aux & IR_MEM_STACK) return 1;
    if (b->guest && b->guest->stack_offset_count > 0 && root_base < b->nops) {
        const IrOp *rop = &b->ops[root_base];
        if (rop->op == IR_GET) {
            for (unsigned k = 0; k < b->guest->stack_offset_count && k < 2u; ++k) {
                if (rop->imm == b->guest->stack_offsets[k]) return 1;
            }
        }
    }
    return 0;
}

static inline int ir_jit_op_is_stack(const IrBlock *b, uint32_t op_idx) {
    if (!b || op_idx >= b->nops) return 0;
    const IrOp *op = &b->ops[op_idx];
    IrValue root = op->a;
    int64_t disp = 0;
    ir_jit_decompose_addr(b, op->a, &root, &disp);
    return ir_jit_root_is_stack(b, op, root);
}

static inline void ir_jit_commit_env_group(IrJitMemEnv *env, const uint32_t *members,
                                           const int64_t *disps, unsigned count,
                                           int64_t min_d, int64_t max_end,
                                           uint8_t is_stack, uint8_t env_write) {
    if (count < 2u) return;
    uint16_t span = (uint16_t)(max_end - min_d);
    uint32_t leader = members[0];
    env[leader].role = IR_JIT_ENV_LEADER;
    env[leader].is_stack = is_stack;
    env[leader].env_write = env_write;
    env[leader].span = span;
    env[leader].off = (uint16_t)(disps[0] - min_d);
    for (unsigned k = 1u; k < count; ++k) {
        uint32_t idx = members[k];
        env[idx].role = IR_JIT_ENV_FOLLOWER;
        env[idx].is_stack = is_stack;
        env[idx].env_write = env_write;
        env[idx].span = span;
        env[idx].off = (uint16_t)(disps[k] - min_d);
    }
}

static inline int ir_jit_same_shift_or_val(const IrBlock *b, IrValue v1, IrValue v2) {
    if (v1 == v2) return 1;
    if (v1 >= b->nops || v2 >= b->nops) return 0;
    const IrOp *o1 = &b->ops[v1], *o2 = &b->ops[v2];
    if (o1->op == IR_CONST && o2->op == IR_CONST && o1->ty == o2->ty && o1->imm == o2->imm && o1->aux == o2->aux) return 1;
    if (o1->op == IR_SHL && o2->op == IR_SHL && o1->ty == o2->ty && (IrType)o1->ty == IR_I64 &&
        o1->a == o2->a && o1->b < b->nops && o2->b < b->nops &&
        ir_is_plain_const(&b->ops[o1->b]) && ir_is_plain_const(&b->ops[o2->b]) &&
        b->ops[o1->b].imm == b->ops[o2->b].imm) {
        return 1;
    }
    return 0;
}

static inline int ir_jit_same_root(const IrBlock *b, IrValue r1, IrValue r2) {
    if (r1 == r2) return 1;
    if (r1 >= b->nops || r2 >= b->nops) return 0;
    const IrOp *o1 = &b->ops[r1], *o2 = &b->ops[r2];
    if (o1->op != o2->op || o1->ty != o2->ty || (IrType)o1->ty != IR_I64) return 0;
    if (o1->op == IR_ADD) {
        return (ir_jit_same_shift_or_val(b, o1->a, o2->a) && ir_jit_same_shift_or_val(b, o1->b, o2->b)) ||
               (ir_jit_same_shift_or_val(b, o1->a, o2->b) && ir_jit_same_shift_or_val(b, o1->b, o2->a));
    }
    if (o1->op == IR_SUB) {
        return ir_jit_same_shift_or_val(b, o1->a, o2->a) && ir_jit_same_shift_or_val(b, o1->b, o2->b);
    }
    return 0;
}

static inline int ir_jit_same_addr_key(const IrBlock *b, IrJitAddrKey k1, IrJitAddrKey k2) {
    if (k1.b == IR_NONE && k2.b == IR_NONE) return ir_jit_same_root(b, k1.a, k2.a);
    if (k1.b != IR_NONE && k2.b != IR_NONE) {
        return (ir_jit_same_shift_or_val(b, k1.a, k2.a) && ir_jit_same_shift_or_val(b, k1.b, k2.b)) ||
               (ir_jit_same_shift_or_val(b, k1.a, k2.b) && ir_jit_same_shift_or_val(b, k1.b, k2.a));
    }
    return 0;
}

static inline void ir_jit_analyze_mem_envelopes(const IrBlock *b, int with_fast,
                                                int (*uses_val_helper)(const IrOp *op, int with_fast),
                                                IrJitMemEnv *env) {
    if (!b || !env || b->nops == 0) return;
    memset(env, 0, (size_t)b->nops * sizeof(*env));
    if (!with_fast) return;

    enum { MAX_GROUP_MEMBERS = 64 };
    uint32_t members[MAX_GROUP_MEMBERS];
    int64_t disps[MAX_GROUP_MEMBERS];
    unsigned count = 0;
    IrJitAddrKey cur_key = {IR_NONE, IR_NONE};
    int64_t min_d = 0, max_end = 0;
    uint8_t grp_stack = 0, grp_write = 0;

    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (op->flags & IR_OP_COLD) continue;

        int is_fast_ss = ir_jit_is_fast_store_state(op, with_fast);
        if (((op->op == IR_LOAD || op->op == IR_STORE) && !(op->aux & IR_MEM_ALIGNED)) || is_fast_ss) {
            int is_store = (op->op == IR_STORE || is_fast_ss);
            int64_t bytes = is_fast_ss
                                ? (int64_t)ir_state_span_bytes(op->imm)
                                : (int64_t)ir_type_bytes(op->op == IR_STORE ? (IrType)op->sty : (IrType)op->ty);
            IrJitAddrKey key = {op->a, IR_NONE};
            int64_t disp = 0;
            ir_jit_decompose_addr_key(b, op->a, &key, &disp);
            uint8_t is_stk = (uint8_t)(ir_jit_root_is_stack(b, op, key.a) ||
                                       (key.b != IR_NONE && ir_jit_root_is_stack(b, op, key.b)));
            env[i].is_stack = is_stk;

            if (count > 0 && ir_jit_same_addr_key(b, key, cur_key) && count < MAX_GROUP_MEMBERS) {
                int64_t nmin = disp < min_d ? disp : min_d;
                int64_t nmax = (disp + bytes) > max_end ? (disp + bytes) : max_end;
                if (nmax - nmin <= IR_JIT_ENV_MAX_SPAN) {
                    members[count] = i;
                    disps[count] = disp;
                    ++count;
                    min_d = nmin;
                    max_end = nmax;
                    if (is_stk) grp_stack = 1;
                    if (is_store) grp_write = 1;
                    continue;
                }
            }

            ir_jit_commit_env_group(env, members, disps, count, min_d, max_end, grp_stack, grp_write);
            cur_key = key;
            members[0] = i;
            disps[0] = disp;
            count = 1u;
            min_d = disp;
            max_end = disp + bytes;
            grp_stack = is_stk;
            grp_write = (uint8_t)is_store;
            continue;
        }

        // Break any active envelope on ops that may invoke a C helper, touch memory outside the
        // envelope, or side-exit the block before subsequent followers run.
        if (op->op == IR_LOAD || op->op == IR_STORE ||
            op->op == IR_CALL || op->op == IR_CALL_IF || op->op == IR_EXIT_IF ||
            (uses_val_helper && uses_val_helper(op, with_fast))) {
            ir_jit_commit_env_group(env, members, disps, count, min_d, max_end, grp_stack, grp_write);
            count = 0;
            cur_key = (IrJitAddrKey){IR_NONE, IR_NONE};
        }
    }
    ir_jit_commit_env_group(env, members, disps, count, min_d, max_end, grp_stack, grp_write);
}

static inline int ir_jit_op_has_side_effect(const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_PUT:
    case IR_LOAD:
    case IR_STORE:
    case IR_LOAD_STATE:
    case IR_STORE_STATE:
    case IR_ATOMIC_RMW:
    case IR_CMPXCHG:
    case IR_CALL:
    case IR_CALL_IF:
    case IR_EXIT_IF:
        return 1;
    default:
        return 0;
    }
}

// Marks pure hot ops whose only consumers were FOLLOWER address operands (`op->a`), which are
// reconstructed from `fast->env_guest_base + env.off` inside out-of-line cold stubs instead of
// being computed on the hot path.
static inline void ir_jit_mark_dead_ops(const IrBlock *block, const IrJitMemEnv *env, uint8_t *dead) {
    if (!block || !dead || block->nops == 0) return;
    uint32_t n = block->nops;
    memset(dead, 1, n);
    if (block->term.kind == IR_TERM_BRANCH && block->term.cond < n) {
        dead[block->term.cond] = 0;
    } else if (block->term.kind == IR_TERM_JUMP_IND && block->term.target < n) {
        dead[block->term.target] = 0;
    }
    for (uint32_t idx = n; idx > 0; --idx) {
        uint32_t i = idx - 1u;
        const IrOp *op = &block->ops[i];
        if (op->flags & IR_OP_COLD) {
            IrValue args[3] = {op->a, op->b, op->c};
            for (int k = 0; k < 3; ++k) {
                IrValue u = args[k];
                if (u < i && !(block->ops[u].flags & IR_OP_COLD)) dead[u] = 0;
            }
            continue;
        }
        if (ir_jit_op_has_side_effect(op)) dead[i] = 0;
        if (dead[i]) continue;
        int skip_a = (env && env[i].role == IR_JIT_ENV_FOLLOWER &&
                      (op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_STORE_STATE));
        if (!skip_a && op->a < i) dead[op->a] = 0;
        if (op->b < i) dead[op->b] = 0;
        if (op->c < i) dead[op->c] = 0;
    }
}

// Empties every link slot: those the notes name, which are all that were filled.
static inline void ir_jit_links_flush(IrJitFastCtx *fast) {
    if (fast->links && fast->link_notes) {
        for (uint32_t i = 0; i < fast->link_notes_len; ++i) {
            fast->links[fast->link_notes[i].at] = (IrJitLink){0, 0};
        }
    }
    fast->link_notes_len = 0;
    fast->link_req = 0;
    fast->link_epoch++;
}

// Forgets every block the thread could reach without asking: the chain table, the return stack and
// the link slots. Whatever makes a translation stale for the thread calls this (ir_jit.c).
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
    ir_jit_links_flush(fast);
}

// Fills slot `at` with the block at `pc` whose code's body is `body`, and notes it at the head of
// the list `*head` (the target's: index + 1 of its newest note). Returns 0 when there is no room
// to note it: the caller flushes and may link again.
static inline int ir_jit_link_set(IrJitFastCtx *fast, uint32_t at, uint64_t pc, uintptr_t body, uint32_t *head) {
    if (!fast->links || !fast->link_notes || at >= IR_JIT_LINK_SIZE) return 1;
    if (fast->link_notes_len >= IR_JIT_LINK_NOTES) return 0;
    fast->link_notes[fast->link_notes_len] = (IrJitLinkNote){.at = at, .next = *head};
    *head = ++fast->link_notes_len;
    fast->links[at] = (IrJitLink){.key = pc + 1u, .body = body};
    return 1;
}

// Empties the slots of the list `head` that still lead to the block at `pc`.
static inline void ir_jit_links_drop(IrJitFastCtx *fast, uint32_t head, uint64_t pc) {
    if (!fast->links || !fast->link_notes) return;
    for (uint32_t n = head; n && n <= fast->link_notes_len; n = fast->link_notes[n - 1u].next) {
        IrJitLink *l = &fast->links[fast->link_notes[n - 1u].at];
        if (l->key == pc + 1u) *l = (IrJitLink){0, 0};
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

// Slow-path scalar load (1/2/4/8 bytes) with automatic 4 KiB TLB & superpage extent fill.
static inline uint64_t ir_jit_tlb_load_slow(const IrMemory *m, IrJitFastCtx *fast,
                                            uint64_t addr, uint32_t size, int want_stack,
                                            int *out_fault) {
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
            ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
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
        ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
        memcpy(&val, (const void *)(m->delta + (uintptr_t)addr), size);
        return val;
    }
    int fault = m->read(m->ctx, addr, &val, size);
    if (fault != 0) {
        *out_fault = fault;
        return 0;
    }
    ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
    return val;
}

// Slow-path scalar store (1/2/4/8 bytes) with CoW-safe 4 KiB TLB invalidation & superpage fill.
static inline int ir_jit_tlb_store_slow(const IrMemory *m, IrJitFastCtx *fast,
                                        uint64_t addr, uint64_t val, uint32_t size,
                                        int want_stack) {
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
            ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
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
        ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
        memcpy((void *)(m->delta + (uintptr_t)addr), &val, size);
        return 0;
    }
    if (fast) ir_jit_tlb_flush(fast);
    int werr = m->write(m->ctx, addr, &val, size);
    if (werr == 0) ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
    return werr;
}

// Slow-path 128-bit load with automatic 4 KiB TLB & superpage extent fill.
static inline IrV128 ir_jit_tlb_load_v128_slow(const IrMemory *m, IrJitFastCtx *fast,
                                               uint64_t addr, unsigned aux, int want_stack,
                                               int *out_fault) {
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
            ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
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
        ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
        memcpy(buf, (const void *)(m->delta + (uintptr_t)addr), 16u);
        return ir_v128_from(buf);
    }
    int fault = m->read(m->ctx, addr, buf, 16u);
    if (fault != 0) {
        *out_fault = fault;
        return (IrV128){0, 0};
    }
    ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
    return ir_v128_from(buf);
}

// Slow-path 128-bit store with CoW-safe 4 KiB TLB invalidation & superpage extent fill.
static inline int ir_jit_tlb_store_v128_slow(const IrMemory *m, IrJitFastCtx *fast,
                                             uint64_t addr, IrV128 val, unsigned aux,
                                             int want_stack) {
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
            ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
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
        ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
        memcpy((void *)(m->delta + (uintptr_t)addr), buf, 16u);
        return 0;
    }
    if (fast) ir_jit_tlb_flush(fast);
    int werr = m->write(m->ctx, addr, buf, 16u);
    if (werr == 0) ir_jit_tlb_try_fill_extent(m, fast, addr, want_stack);
    return werr;
}

// ---- Information-theoretic IR_OP_COLD cold-fault / trap state recovery ----------------------
//
// Operations marked `IR_OP_COLD` by `ir_optimize()` carry zero observable information on any
// normal fallthrough or `IR_EXIT_IF(IR_TRAP_NONE)` side exit; they are skipped completely on the
// hot native code path and reconstructed here ONLY when the block exits early at `at` via a memory
// fault or trap (matching `ir_interp.c:recover()` bit-for-bit).

// How far from its pc a block is running: what its IR_CONST_PC constants add. Read from the guest's
// PC, which holds the address the block was entered at until the block leaves (IrGuest.pc_offset),
// so only before an exit writes it; 0 for a block that is not relocatable (it runs only at its pc).
static inline uint64_t ir_jit_block_bias(const IrBlock *b, const void *state) {
    if (!b->relocatable || !state) return 0;
    uint64_t pc;
    memcpy(&pc, (const unsigned char *)state + b->guest->pc_offset, sizeof pc);
    return pc - b->pc;
}

static inline IrV128 ir_jit_cold_read_val(const IrBlock *b, const uint64_t *values, IrValue v, uint64_t bias) {
    if (v >= b->nops) return (IrV128){0, 0};
    const IrOp *def = &b->ops[v];
    if (def->op == IR_CONST) {
        uint64_t imm = ir_is_const_pc(def) ? def->imm + bias : def->imm;
        return (IrV128){imm & ir_mask((IrType)def->ty), 0};
    }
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
    case IR_ADDV: r = ir_op_addv(sty, a, bb); break;
    case IR_SUBV: r = ir_op_subv(sty, a, bb); break;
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
    uint64_t bias = ir_jit_block_bias(b, state);
    for (uint32_t i = 0; i < at && i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (!(op->flags & IR_OP_COLD)) continue;
        if (op->op == IR_PUT) {
            if (ir_op_cold_put_applies(b, i, at)) {
                IrV128 x = ir_jit_cold_read_val(b, values, op->a, bias);
                if ((IrType)op->sty == IR_V128) ir_v128_bytes(x, st + op->imm);
                else ir_store_le(st + op->imm, x.lo, ir_type_bytes((IrType)op->sty));
            }
        } else {
            IrV128 va = ir_jit_cold_read_val(b, values, op->a, bias);
            IrV128 vb = ir_jit_cold_read_val(b, values, op->b, bias);
            IrV128 vc = ir_jit_cold_read_val(b, values, op->c, bias);
            IrV128 res = ir_jit_eval_pure(op, va, vb, vc);
            if (ir_is_const_pc(op)) res.lo += bias;
            values[2u * i] = res.lo;
            values[2u * i + 1u] = res.hi;
        }
    }
}


// ---- Leaving a block from its slow paths: what every host's emitter calls ---------------------
// Each is called before the block's code writes the guest's PC (ir_jit_block_bias), and writes it.

static inline void ir_jit_set_state_pc(const IrBlock *b, void *state, uint64_t pc) {
    memcpy((unsigned char *)state + b->guest->pc_offset, &pc, sizeof(pc));
}

// A memory fault of operation `op` at `addr`.
static inline void ir_jit_exit_fault(const IrBlock *b, const IrOp *op, void *state, uint64_t *values, int fault,
                                     uint64_t addr, int write, IrExit *exit) {
    uint32_t op_idx = (uint32_t)(op - b->ops);
    uint64_t pc = b->insn_pc[op->insn] + ir_jit_block_bias(b, state);
    memset(exit, 0, sizeof(*exit));
    exit->kind = IR_EXIT_FAULT;
    exit->fault = (uint8_t)fault;
    exit->write = write || (op->aux & IR_MEM_UPDATE);
    exit->stack = (uint8_t)((op->aux & IR_MEM_STACK) != 0);
    exit->insn = op->insn;
    exit->pc = pc;
    exit->info = addr;
    ir_jit_recover_cold(b, values, state, op_idx);
    ir_jit_set_state_pc(b, state, pc);
}

// The trap of EXIT_IF operation `op_idx`.
static inline void ir_jit_exit_trap(const IrBlock *b, uint32_t op_idx, void *state, IrExit *exit, uint64_t *values) {
    const IrOp *op = &b->ops[op_idx];
    uint64_t pc = b->insn_pc[op->insn] + ir_jit_block_bias(b, state);
    memset(exit, 0, sizeof(*exit));
    exit->kind = IR_EXIT_TRAP;
    exit->trap = op->aux;
    exit->insn = op->insn;
    exit->pc = pc;
    exit->info = op->imm;
    ir_jit_recover_cold(b, values, state, op_idx);
    ir_jit_set_state_pc(b, state, pc);
}

// The block's terminator; `aux_val` is a branch's condition or an indirect jump's target.
static inline void ir_jit_exit_term(const IrBlock *b, void *state, IrExit *exit, uint64_t aux_val) {
    const IrTerm *t = &b->term;
    uint64_t bias = ir_jit_block_bias(b, state);
    memset(exit, 0, sizeof(*exit));
    exit->insn = t->insn;
    switch (t->kind) {
    case IR_TERM_JUMP:
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = t->pc + bias;
        break;
    case IR_TERM_BRANCH:
        exit->kind = IR_EXIT_JUMP;
        exit->pc = (aux_val ? t->pc : t->pc_false) + bias;
        break;
    case IR_TERM_JUMP_IND:
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = aux_val;
        break;
    case IR_TERM_SYSCALL:
        exit->kind = IR_EXIT_SYSCALL;
        exit->pc = t->pc + bias;
        break;
    case IR_TERM_TRAP:
    default:
        exit->kind = IR_EXIT_TRAP;
        exit->trap = t->trap;
        exit->pc = t->pc + bias;
        exit->info = t->info;
        break;
    }
    ir_jit_set_state_pc(b, state, exit->pc);
}

#endif

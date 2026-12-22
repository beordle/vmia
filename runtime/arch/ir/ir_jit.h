#ifndef ELF_RUNTIME_ARCH_IR_IR_JIT_H
#define ELF_RUNTIME_ARCH_IR_IR_JIT_H

// Cross-architecture native IR JIT cache and execution loop (refactor/56-host-emit.md, Path B1).
//
// Sits between any IR front end (arch/aarch64/lift.c, arch/x86_64/lift.c) via IrCacheHost and
// any native host IR emitter (arch/ir/emit_x86_64.c, arch/ir/emit_aarch64.c) via IrJitEmitFn.
// Blocks that the native emitter cannot lower yet fall back transparently to ir_interp_exec(),
// guaranteeing 100% architectural coverage from day one while hot blocks execute at native speed.
//
// Knows no guest architecture and no host OS: executable memory management (W^X / icache flush)
// is supplied by the caller through IrJitExecOps.

#include "ir.h"
#include "ir_cache.h"
#include "ir_interp.h"
#include "ir_jit_fast.h"
#include "ir_jit_share.h"

#include <stddef.h>
#include <stdint.h>

// Unified entry signature shared by both IrA64Fn (emit_aarch64.h) and IrX64Fn (emit_x86_64.h).
// 4-argument emitters simply ignore the 5th register argument `fast`.
typedef void (*IrJitBlockFn)(void *state, const IrMemory *mem, IrExit *exit, uint64_t *values, IrJitFastCtx *fast);

// Unified emitter callback: compiles `block` into `out[0..cap_bytes)` and writes emitted byte
// count to `*out_bytes`. Returns 0 on success, -1 on unsupported op / overflow / error.
typedef int (*IrJitEmitFn)(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);

typedef struct IrJitExecOps {
    void *ctx;
    // Called before emitting machine code into [ptr, ptr+len). Optional (e.g. macOS MAP_JIT W^X).
    void (*begin_write)(void *ptr, size_t len, void *ctx);
    // Called after emitting `used` bytes into `ptr` (e.g. icache invalidation / W^X re-protect).
    void (*end_write)(void *ptr, size_t used, void *ctx);
} IrJitExecOps;

// How a block left for the next one (IrJitStats.exits).
// Slots of one set of the block cache: a block is in one of the IR_JIT_WAYS slots its address
// selects, and takes the least recently looked up of them when it is in none.
enum { IR_JIT_WAYS = 4 };

typedef enum {
    IR_JIT_EXIT_SELF = 0,     // to its own start (a loop of one block)
    IR_JIT_EXIT_JUMP,         // a direct jump, the block's last instruction
    IR_JIT_EXIT_COND,         // either way of a conditional branch, or an exit before the block's end
    IR_JIT_EXIT_CALL,         // a direct call
    IR_JIT_EXIT_CALL_IND,     // an indirect call
    IR_JIT_EXIT_RETURN,       // a return
    IR_JIT_EXIT_IND,          // any other indirect jump
    IR_JIT_EXIT_OTHER,        // a system call, trap or fault
    IR_JIT_EXIT_KINDS,
} IrJitExitKind;

typedef struct IrJitStats {
    uint64_t jit_compiled;      // blocks successfully compiled to native machine code
    uint64_t jit_executed;      // native JIT block executions
    uint64_t interp_fallbacks;  // blocks that fell back to ir_interp_prepare()
    uint64_t interp_executed;   // interpreter fallback block executions
    uint64_t arena_flushes;     // executable arena resets when full
    uint64_t smc_invalidations; // cached blocks re-lifted due to modified guest bytes
    uint64_t shared_hits;       // blocks adopted from IrJitShare without lifting/emitting
    uint64_t shared_compiled;   // blocks newly compiled and published into IrJitShare
    uint64_t chain_flushes;     // times the chain table, return stack and link slots were all emptied
    uint64_t links_made;        // link slots filled
    // How blocks left, counted only while ir_jit_count_exits is on (IrJitExitKind); of each kind,
    // how many found the next block neither in the chain table nor (a return) on top of the return
    // stack; and the returns that the return stack's top answered.
    uint64_t exits[IR_JIT_EXIT_KINDS];
    uint64_t exit_misses[IR_JIT_EXIT_KINDS];
    uint64_t exit_ras_hits;
} IrJitStats;

typedef struct IrJitSlot IrJitSlot;

typedef struct IrJit {
    IrJitEmitFn emit;
    IrJitExecOps exec_ops;
    uint8_t *code_buf;
    size_t code_cap;
    size_t code_used;

    IrJitSlot *slots;
    uint32_t slot_mask; // sets minus 1: IR_JIT_WAYS slots each, the least recently looked up one replaced
    uint32_t use_clock; // counts lookups (IrJitSlot.used)
    uint32_t slot_count;

    uint64_t *values;
    uint32_t values_cap; // in uint64_t elements (2 per IR op)

    IrInterp interp;
    IrJitStats stats;

    IrJitFastCtx fast;
    uint64_t fast_gen;
    uint64_t fast_sync; // IrCacheHost.code_sync's count the chains were made under
    uint64_t fast_owner;
    const void *fast_mem_ctx;
    int fast_enabled;
    // The link slots given to this JIT's own blocks (IrBlock.link_base); the pool gives its own.
    uint32_t link_next;
    // Whether the emitter's code links blocks through slots: learnt from the first exit that asks
    // for one (IrJitFastCtx.link_req). An emitter that does not never asks.
    int link_exits;
    // Counting how blocks leave (ir_jit_count_exits): every block then returns to ir_jit_run.
    int count_exits;
    uint32_t count_ras_top;
    uint64_t count_ras[IR_JIT_RAS_SIZE];

    IrJitShare *share;
    IrJitShareStage share_stage; // where this JIT's blocks are made before they are published
    IrJitShareKeyFn share_key_fn;
    void *share_key_ctx;
} IrJit;

// Gives a context its link slots (IrJitFastCtx.links), empty, and takes them back. ir_jit_init and
// ir_jit_destroy do it for an IrJit's own context; whoever runs a block's code with a context of
// its own and a budget does it for that one. 0, or -1 without memory.
int ir_jit_links_alloc(IrJitFastCtx *fast);
void ir_jit_links_free(IrJitFastCtx *fast);

// Initializes a cross-arch IR JIT instance over a caller-owned executable buffer `code_buf`
// of `code_cap` bytes, with `1 << slot_bits` cache slots (bits clamped to [4, 16]; 0 => 10).
// Returns 0 on success, -1 on invalid arguments or OOM.
int ir_jit_init(IrJit *jit, IrJitEmitFn emit, uint8_t *code_buf, size_t code_cap,
                const IrJitExecOps *exec_ops, unsigned slot_bits);

// Enables the 5-argument fast path (`ir_a64_emit_jit` / `ir_x64_emit_jit`):
// inline 256-entry 4 KiB page TLB + 1024-entry RX-only direct block chaining.
// `page_host` may be NULL when `IrMemory` already uses `paged` or `limit > 0`.
void ir_jit_enable_fast(IrJit *jit, void *page_ctx, IrJitPageHostFn page_host);

// Attaches an optional contiguous non-CoW RW superpage extent resolver (`stk_ext` + `rw_ext`).
void ir_jit_set_extent_host(IrJit *jit, IrJitExtentFn extent_host);

// Attaches an optional cross-thread / cross-process shared native code cache for
// read-only file-backed guest mappings (main ELF, ld.so, and .so shared libraries).
void ir_jit_attach_share(IrJit *jit, IrJitShare *share, IrJitShareKeyFn key_fn, void *key_ctx);

// Counts how blocks leave in IrJitStats.exits, for measuring: while on, no block chains to the next
// (each returns to ir_jit_run, which counts it and says what the chain table would have answered).
void ir_jit_count_exits(IrJit *jit, int on);

void ir_jit_destroy(IrJit *jit);

// Invalidates all cached blocks and resets the executable arena to empty.
void ir_jit_flush(IrJit *jit);

// Executes a single basic block starting at the guest PC stored at
// `*(uint64_t *)((uint8_t *)state + host->guest->pc_offset)`.
// Returns 0 on normal block exit (`*exit` populated), or -1 on fatal host/OOM error.
int ir_jit_step(IrJit *jit, const IrCacheHost *host, void *state, const IrMemory *mem, IrExit *exit);

// Tight hot execution loop: runs up to `max_blocks` blocks while `exit->kind == IR_EXIT_JUMP`.
// Writes the number of blocks executed into `*blocks_ran` (if non-NULL).
// Returns 0 on exit (IR_EXIT_SYSCALL / TRAP / FAULT / JUMP when budget reached), or -1 on error.
int ir_jit_run(IrJit *jit, const IrCacheHost *host, void *state, const IrMemory *mem,
               uint64_t max_blocks, uint64_t *blocks_ran, IrExit *exit);

#endif

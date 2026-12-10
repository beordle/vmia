#ifndef ELF_RUNTIME_WORKER_WASM_AOT_RT_H
#define ELF_RUNTIME_WORKER_WASM_AOT_RT_H

// Shared WebAssembly AOT runtime engine for all guest architectures (x86-64, AArch64, ...):
//   - Direct-mapped jump cache (WasmAotJumps) with zero-overhead inline lookup
//   - IrWasmContext preparation + Contiguous RW Arena direct-map scanning
//   - Unified vmia_aot_access handler (lazy paging, COW split, 4 KiB page TLB, 64 MiB high bands)
//   - Online dynamic Wasm JIT (BFS hot-block discovery, ir_optimize_module, Super-Module merging)
//
// All hot-path helpers are static inline; architecture-specific callbacks (WasmAotLiftOps) are
// invoked only on the cold compilation path.

#include "../arch/ir/ir.h"
#include "../arch/ir/wasm.h"
#include "../host/wasm/memory.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __wasm__
#define WASM_AOT_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
WASM_AOT_IMPORT("aot_call") uint32_t wasm_aot_call(uint32_t function, IrWasmContext *context, int32_t fuel);
WASM_AOT_IMPORT("aot_jit") uint32_t wasm_aot_jit_import(const unsigned char *bytes, uint32_t length, uint32_t functions);
#else
static inline uint32_t wasm_aot_call(uint32_t function, IrWasmContext *context, int32_t fuel) {
    (void)function;
    (void)context;
    (void)fuel;
    return 0;
}
static inline uint32_t wasm_aot_jit_import(const unsigned char *bytes, uint32_t length, uint32_t functions) {
    (void)bytes;
    (void)length;
    (void)functions;
    return 0;
}
#endif

enum {
    WASM_AOT_JUMP_INIT = 32768,
    WASM_AOT_HITS_SLOTS = 8192,
    WASM_AOT_JIT_THRESHOLD = 16,
    WASM_AOT_BFS_MAX = 512,
    WASM_AOT_SUPER_TRIGGER = 4,
    WASM_AOT_CROSS_TRIGGER = 64,
    WASM_AOT_SLICE_BLOCKS = 65536,
};

typedef struct WasmAotJumps {
    IrWasmJump *entries;
    uint32_t mask;
    uint32_t count;
    uint32_t alloc_gen;
} WasmAotJumps;

typedef struct WasmAotHitTable {
    uint64_t pc[WASM_AOT_HITS_SLOTS];
    uint32_t cnt[WASM_AOT_HITS_SLOTS];
} WasmAotHitTable;

typedef struct WasmAotLiveState {
    uint32_t modules;
    uint32_t super_mods;
    uint32_t cross_exits;
    uint64_t compiled_blocks;
} WasmAotLiveState;

typedef struct WasmAotLiftOps {
    const IrGuest *guest;
    int (*lift)(void *ctx, IrBlock *b, uint64_t pc);
    int (*writable)(void *ctx, uint64_t pc, size_t len);
    uint32_t align_mask; // 3 for AArch64, 0 for x86-64
} WasmAotLiftOps;

static inline uint32_t wasm_aot_jumps_lookup(const WasmAotJumps *j, uint64_t pc) {
    if (!j->entries) return 0;
    uint32_t s = ir_wasm_jump_slot(pc, j->mask);
    return j->entries[s].pc == pc ? j->entries[s].function : 0;
}

static inline uint32_t wasm_aot_hit_bump(WasmAotHitTable *ht, uint64_t serial, uint64_t pc, uint32_t shift) {
    uint64_t key = pc ^ (serial << 48);
    uint32_t s = (uint32_t)((pc >> shift) ^ (pc >> (shift + 12u)) ^ serial) & (WASM_AOT_HITS_SLOTS - 1u);
    if (ht->pc[s] != key) {
        ht->pc[s] = key;
        ht->cnt[s] = 1;
        return 1;
    }
    return ++ht->cnt[s];
}

void wasm_aot_jumps_clear(WasmAotJumps *j);
void wasm_aot_jumps_destroy(WasmAotJumps *j);
void wasm_aot_jumps_put(WasmAotJumps *j, uint64_t pc, uint32_t fn);

// Populates IrWasmContext fields and scans contiguous RW chunks (flat table + 64 MiB high bands)
// for zero-TLB Arena direct-mapping.
void wasm_aot_ctx_prepare(IrWasmContext *ctx, void *guest_state, const GuestWindow *window,
                          const IrWasmJump *jumps, uint32_t jump_mask, uint64_t gen, uint64_t serial);

// Shared slow-path access handler for vmia_aot_access: optional lazy snapshot paging, COW split,
// 4 KiB direct-mapped page TLB caching, and 64 MiB high-address band caching.
uint32_t wasm_aot_access_common(IrWasmContext *wasm, WasmSpace *space, _Atomic uint64_t *generation,
                                uint64_t address, uint32_t size);

// Discovers up to WASM_AOT_BFS_MAX reachable read-only blocks from `seed_pc`, runs per-block and
// inter-block optimization (ir_optimize_module), compiles to Wasm, and registers in `jumps`.
void wasm_aot_live_compile_hot(WasmAotJumps *jumps, WasmAotLiveState *st, void *ctx, const WasmAotLiftOps *ops,
                               uint64_t seed_pc, uint64_t *total_modules, uint64_t *total_compiled);

// Consolidates all hot blocks in `jumps` into one single Super-Module for zero cross-module exits.
void wasm_aot_live_consolidate(WasmAotJumps *jumps, WasmAotLiveState *st, void *ctx, const WasmAotLiftOps *ops,
                               uint64_t *total_modules);

#endif

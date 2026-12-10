// Shared WebAssembly AOT runtime engine (wasm_aot_rt.h).

#include "wasm_aot_rt.h"

#include "../core/snapshot/lazy.h"

#include <stdlib.h>
#include <string.h>

void wasm_aot_jumps_clear(WasmAotJumps *j) {
    if (!j->entries) return;
    for (uint32_t i = 0; i <= j->mask; ++i) {
        j->entries[i].pc = ir_wasm_jump_empty(i);
        j->entries[i].function = 0;
        j->entries[i].reserved = 0;
    }
    j->count = 0;
    ++j->alloc_gen;
}

void wasm_aot_jumps_destroy(WasmAotJumps *j) {
    free(j->entries);
    j->entries = NULL;
    j->mask = 0;
    j->count = 0;
    ++j->alloc_gen;
}

static int jumps_ensure(WasmAotJumps *j) {
    if (j->entries) return 0;
    j->entries = calloc(WASM_AOT_JUMP_INIT, sizeof(*j->entries));
    if (!j->entries) return -1;
    j->mask = WASM_AOT_JUMP_INIT - 1u;
    wasm_aot_jumps_clear(j);
    return 0;
}

static void jumps_grow(WasmAotJumps *j) {
    uint32_t old_cap = j->mask + 1u;
    uint32_t new_cap = old_cap * 2u;
    IrWasmJump *nj = calloc(new_cap, sizeof(*nj));
    if (!nj) return;
    uint32_t new_mask = new_cap - 1u;
    for (uint32_t i = 0; i < new_cap; ++i) nj[i].pc = ir_wasm_jump_empty(i);
    for (uint32_t i = 0; i < old_cap; ++i) {
        if (!j->entries[i].function) continue;
        uint32_t s = ir_wasm_jump_slot(j->entries[i].pc, new_mask);
        nj[s] = j->entries[i];
    }
    free(j->entries);
    j->entries = nj;
    j->mask = new_mask;
    ++j->alloc_gen;
}

void wasm_aot_jumps_put(WasmAotJumps *j, uint64_t pc, uint32_t fn) {
    if (jumps_ensure(j) < 0) return;
    if (j->count * 2u >= j->mask) jumps_grow(j);
    uint32_t s = ir_wasm_jump_slot(pc, j->mask);
    if (!j->entries[s].function) ++j->count;
    j->entries[s].pc = pc;
    j->entries[s].function = fn;
}

static void scan_arena_run(const uintptr_t *load, const uintptr_t *store, size_t nchunks, uint64_t base_va,
                           uint32_t *best_chunks, uint64_t *best_va, uint32_t *best_host) {
    if (!load || !store) return;
    size_t c = 0;
    while (c < nchunks) {
        uintptr_t h0 = store[c];
        if (!h0 || load[c] != h0) {
            ++c;
            continue;
        }
        size_t len = 1;
        while (c + len < nchunks) {
            uintptr_t expect = h0 + (len << IR_WASM_CHUNK_SHIFT);
            if (store[c + len] != expect || load[c + len] != expect) break;
            ++len;
        }
        if (len > *best_chunks) {
            *best_chunks = (uint32_t)len;
            *best_va = base_va + ((uint64_t)c << IR_WASM_CHUNK_SHIFT);
            *best_host = (uint32_t)h0;
        }
        c += len;
    }
}

void wasm_aot_ctx_prepare(IrWasmContext *ctx, void *guest_state, const GuestWindow *window,
                          const IrWasmJump *jumps, uint32_t jump_mask, uint64_t gen, uint64_t serial) {
    memset(ctx, 0, sizeof *ctx);
    ctx->state = (uint32_t)(uintptr_t)guest_state;
    ctx->load = (uint32_t)(uintptr_t)window->load;
    ctx->store = (uint32_t)(uintptr_t)window->store;
    ctx->window = (uint32_t)(uintptr_t)window;
    ctx->jumps = (uint32_t)(uintptr_t)jumps;
    ctx->jump_mask = jump_mask;
    uint32_t pgen = (uint32_t)((gen + 1u) ^ (serial << 16));
    ctx->page_gen = pgen ? pgen : 1u;

    uint32_t best_chunks = 0, best_host = 0;
    uint64_t best_va = 0;
    if (window->store && window->load) {
        size_t total_chunks = (size_t)(window->size >> window->shift);
        size_t nchunks = total_chunks < 65536 ? total_chunks : 65536;
        scan_arena_run(window->load, window->store, nchunks, 0, &best_chunks, &best_va, &best_host);
    }
    if (best_chunks > 0) {
        ctx->arena_va = best_va;
        ctx->arena_limit = (best_chunks << IR_WASM_CHUNK_SHIFT) - 16u;
        ctx->arena_delta = best_host - (uint32_t)best_va;
    }
}

static void cache_band(IrWasmContext *wasm, const WasmSpace *space, uint64_t address) {
    uint64_t base = 0;
    const uintptr_t *load = NULL, *store = NULL;
    if (!wasm_space_find_high_band(space, address, &base, &load, &store)) return;
    unsigned slot = (unsigned)((base >> IR_WASM_BAND_SHIFT) & 7);
    wasm->bands[slot].base = base;
    wasm->bands[slot].load = (uint32_t)(uintptr_t)load;
    wasm->bands[slot].store = (uint32_t)(uintptr_t)store;
}

uint32_t wasm_aot_access_common(IrWasmContext *wasm, WasmSpace *space, _Atomic uint64_t *generation,
                                uint64_t address, uint32_t size) {
    size_t bytes = size & ~(uint32_t)IR_WASM_ACCESS_STORE;
    if (space && snapshot_lazy_active(space->memory.lazy)) {
        if (guest_memory_ready(&space->memory, address, bytes) < 0) return 0;
    }
    uint32_t host = ir_wasm_access(wasm, address, size);
    if (!host && (size & IR_WASM_ACCESS_STORE) && space) {
        if (guest_memory_prefix(&space->memory, (GuestAddress){address}, bytes, GUEST_READ | GUEST_WRITE) == bytes) {
            if (generation) atomic_fetch_add_explicit(generation, 1, memory_order_release);
            host = ir_wasm_access(wasm, address, size);
        }
    }
    if (host && (address & 0xfffu) <= 4096u - bytes) {
        IrWasmTlb *tlb = &wasm->tlb[ir_wasm_tlb_slot(address)];
        uint64_t page = (address & ~UINT64_C(0xfff)) | 1u;
        uint32_t base = host - (uint32_t)(address & 0xffffu);
        if (tlb->page != page) {
            tlb->page = page;
            tlb->read = 0;
            tlb->write = 0;
        }
        if (size & IR_WASM_ACCESS_STORE) {
            tlb->write = base;
            tlb->read = base;
        } else {
            tlb->read = base;
            if (!tlb->write && ir_wasm_access(wasm, address, (uint32_t)(bytes | IR_WASM_ACCESS_STORE)) == host)
                tlb->write = base;
        }
    }
    if (host && space && address >= WASM_SPACE_BYTES)
        cache_band(wasm, space, address);
    return host;
}

void wasm_aot_live_consolidate(WasmAotJumps *jumps, WasmAotLiveState *st, void *ctx, const WasmAotLiftOps *ops,
                               uint64_t *total_modules) {
    if (!jumps->entries || jumps->count < 2) return;
    size_t cap = jumps->count < IR_WASM_MODULE_BLOCKS ? jumps->count : IR_WASM_MODULE_BLOCKS;
    IrBlock *blocks = calloc(cap, sizeof(*blocks));
    const IrBlock **ptrs = calloc(cap, sizeof(*ptrs));
    if (!blocks || !ptrs) {
        free(blocks);
        free(ptrs);
        return;
    }
    size_t nblocks = 0;
    for (uint32_t i = 0; i <= jumps->mask && nblocks < cap; ++i) {
        if (!jumps->entries[i].function) continue;
        uint64_t pc = jumps->entries[i].pc;
        if (ops->writable(ctx, pc, 4)) continue;
        IrBlock *b = &blocks[nblocks];
        ir_block_init(b, ops->guest);
        char why_chk[128];
        if (ops->lift(ctx, b, pc) < 0 || ir_check(b, why_chk, sizeof why_chk) != 0) {
            ir_block_destroy(b);
            continue;
        }
        int ro = 1;
        for (uint32_t r = 0; r < b->nranges; ++r) {
            if (ops->writable(ctx, b->ranges[r].pc, b->ranges[r].len)) {
                ro = 0;
                break;
            }
        }
        if (!ro) {
            ir_block_destroy(b);
            continue;
        }
        ir_optimize(b);
        ptrs[nblocks++] = b;
    }
    if (nblocks >= 2) {
        ir_optimize_module(blocks, nblocks);
        unsigned char *wasm_bytes = NULL;
        size_t wasm_size = 0;
        const char *why = NULL;
        if (ir_wasm_module(ptrs, nblocks, &wasm_bytes, &wasm_size, &why) == 0 && wasm_bytes && wasm_size > 0) {
            uint32_t base = wasm_aot_jit_import(wasm_bytes, (uint32_t)wasm_size, (uint32_t)nblocks);
            free(wasm_bytes);
            if (base != 0) {
                for (size_t i = 0; i < nblocks; ++i) wasm_aot_jumps_put(jumps, blocks[i].pc, base + (uint32_t)i);
                if (total_modules) ++(*total_modules);
                st->super_mods = st->modules;
                st->cross_exits = 0;
            }
        } else {
            free(wasm_bytes);
        }
    }
    for (size_t i = 0; i < nblocks; ++i) ir_block_destroy(&blocks[i]);
    free(ptrs);
    free(blocks);
}

void wasm_aot_live_compile_hot(WasmAotJumps *jumps, WasmAotLiveState *st, void *ctx, const WasmAotLiftOps *ops,
                               uint64_t seed_pc, uint64_t *total_modules, uint64_t *total_compiled) {
    if ((seed_pc & ops->align_mask) != 0 || ops->writable(ctx, seed_pc, 4)) return;
    uint64_t queue[WASM_AOT_BFS_MAX];
    IrBlock *blocks = calloc(WASM_AOT_BFS_MAX, sizeof(*blocks));
    const IrBlock *ptrs[WASM_AOT_BFS_MAX];
    if (!blocks) return;
    size_t qhead = 0, qtail = 0, nblocks = 0;
    queue[qtail++] = seed_pc;

    while (qhead < qtail && nblocks < WASM_AOT_BFS_MAX) {
        uint64_t pc = queue[qhead++];
        if ((pc & ops->align_mask) != 0) continue;
        if (wasm_aot_jumps_lookup(jumps, pc) != 0) continue;
        if (ops->writable(ctx, pc, 4)) continue;
        int dup = 0;
        for (size_t i = 0; i < nblocks; ++i)
            if (blocks[i].pc == pc) {
                dup = 1;
                break;
            }
        if (dup) continue;

        IrBlock *b = &blocks[nblocks];
        ir_block_init(b, ops->guest);
        if (ops->lift(ctx, b, pc) < 0) {
            ir_block_destroy(b);
            continue;
        }
        int ro = 1;
        for (uint32_t r = 0; r < b->nranges; ++r) {
            if (ops->writable(ctx, b->ranges[r].pc, b->ranges[r].len)) {
                ro = 0;
                break;
            }
        }
        char why_chk[128];
        if (!ro || ir_check(b, why_chk, sizeof why_chk) != 0) {
            ir_block_destroy(b);
            continue;
        }
        ir_optimize(b);
        ptrs[nblocks++] = b;

        for (uint32_t oi = 0; oi < b->nops && qtail < WASM_AOT_BFS_MAX; ++oi) {
            if (b->ops[oi].op == IR_EXIT_IF && b->ops[oi].flags == IR_TRAP_NONE) {
                uint64_t tgt = b->ops[oi].imm;
                if (tgt && tgt - seed_pc + (2u << 20) < (4u << 20)) queue[qtail++] = tgt;
            }
        }
        if (b->term.kind == IR_TERM_JUMP && b->term.pc && qtail < WASM_AOT_BFS_MAX) {
            if (b->term.pc - seed_pc + (2u << 20) < (4u << 20)) queue[qtail++] = b->term.pc;
        } else if (b->term.kind == IR_TERM_BRANCH) {
            if (b->term.pc && qtail < WASM_AOT_BFS_MAX && b->term.pc - seed_pc + (2u << 20) < (4u << 20))
                queue[qtail++] = b->term.pc;
            if (b->term.pc_false && qtail < WASM_AOT_BFS_MAX && b->term.pc_false - seed_pc + (2u << 20) < (4u << 20))
                queue[qtail++] = b->term.pc_false;
        }
    }

    if (nblocks > 0) {
        ir_optimize_module(blocks, nblocks);
        unsigned char *wasm_bytes = NULL;
        size_t wasm_size = 0;
        const char *why = NULL;
        if (ir_wasm_module(ptrs, nblocks, &wasm_bytes, &wasm_size, &why) == 0 && wasm_bytes && wasm_size > 0) {
            uint32_t base = wasm_aot_jit_import(wasm_bytes, (uint32_t)wasm_size, (uint32_t)nblocks);
            free(wasm_bytes);
            if (base != 0) {
                for (size_t i = 0; i < nblocks; ++i) wasm_aot_jumps_put(jumps, blocks[i].pc, base + (uint32_t)i);
                ++st->modules;
                st->compiled_blocks += nblocks;
                if (total_modules) ++(*total_modules);
                if (total_compiled) *total_compiled += nblocks;
                if (st->modules - st->super_mods >= WASM_AOT_SUPER_TRIGGER &&
                    jumps->count <= IR_WASM_MODULE_BLOCKS) {
                    wasm_aot_live_consolidate(jumps, st, ctx, ops, total_modules);
                }
            }
        } else {
            free(wasm_bytes);
        }
    }

    for (size_t i = 0; i < nblocks; ++i) ir_block_destroy(&blocks[i]);
    free(blocks);
}

#include "ir_jit.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    IR_JIT_SLOT_EMPTY = 0,
    IR_JIT_SLOT_COMPILED = 1,
    IR_JIT_SLOT_INTERP = 2,
    IR_JIT_MIN_EMIT_ROOM = 4096,
};

struct IrJitSlot {
    uint64_t pc;
    uint64_t gen;
    uint64_t sync; // IrCacheHost.code_sync's count when its code was last read or compared
    uint64_t owner;
    uint8_t valid;
    uint8_t writable;
    uint8_t lru;
    IrBlock block;
    IrInterpCode interp;
    IrJitBlockFn fn;
    size_t code_bytes;
    uint8_t *orig_code;
    size_t orig_len;
    const IrJitSharedEntry *shared;
};

static inline uint32_t pc_bucket(uint64_t pc, uint32_t set_mask) {
    uint64_t h = pc ^ (pc >> 12) ^ (pc >> 2);
    h *= UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)((h >> 32) & set_mask) << 1;
}

static void slot_unlink_chain(IrJit *jit, const IrJitSlot *s) {
    if (!jit || s->valid != IR_JIT_SLOT_COMPILED) return;
    uint32_t cidx = ir_jit_chain_index(s->pc);
    if (jit->fast.chain[cidx].pc == s->pc) {
        jit->fast.chain[cidx].pc = ~UINT64_C(0);
        jit->fast.chain[cidx].body = 0;
    }
    for (uint32_t k = 0; k < IR_JIT_RAS_SIZE; ++k) {
        if (jit->fast.ras[k].pc == s->pc) {
            jit->fast.ras[k].pc = ~UINT64_C(0);
            jit->fast.ras[k].body = 0;
        }
    }
}

static void slot_clear_code(IrJit *jit, IrJitSlot *s) {
    slot_unlink_chain(jit, s);
    s->valid = IR_JIT_SLOT_EMPTY;
    s->fn = NULL;
    s->code_bytes = 0;
    s->writable = 0;
    s->gen = 0;
    s->owner = 0;
    free(s->orig_code);
    s->orig_code = NULL;
    s->orig_len = 0;
    s->shared = NULL;
}

static void slot_destroy(IrJit *jit, IrJitSlot *s) {
    slot_clear_code(jit, s);
    ir_interp_code_destroy(&s->interp);
    ir_block_destroy(&s->block);
}

int ir_jit_init(IrJit *jit, IrJitEmitFn emit, uint8_t *code_buf, size_t code_cap,
                const IrJitExecOps *exec_ops, unsigned slot_bits) {
    if (!jit) return -1;
    memset(jit, 0, sizeof(*jit));
    if (!emit || !code_buf || ((uintptr_t)code_buf & 15u) != 0 || code_cap < IR_JIT_MIN_EMIT_ROOM) return -1;

    if (slot_bits == 0) slot_bits = 10;
    if (slot_bits < 4) slot_bits = 4;
    if (slot_bits > 16) slot_bits = 16;

    uint32_t count = 1u << slot_bits;
    IrJitSlot *slots = (IrJitSlot *)calloc(count, sizeof(*slots));
    if (!slots) return -1;

    jit->emit = emit;
    if (exec_ops) jit->exec_ops = *exec_ops;
    jit->code_buf = code_buf;
    jit->code_cap = code_cap;
    jit->code_used = 0;
    jit->slots = slots;
    jit->slot_count = count;
    jit->slot_mask = (count >> 1) - 1u; // number of 2-way sets minus 1
    ir_interp_init(&jit->interp);
    ir_jit_tlb_flush(&jit->fast);
    ir_jit_chain_flush(&jit->fast);
    return 0;
}

void ir_jit_enable_fast(IrJit *jit, void *page_ctx, IrJitPageHostFn page_host) {
    if (!jit) return;
    jit->fast.page_ctx = page_ctx;
    jit->fast.page_host = page_host;
    jit->fast_enabled = 1;
    ir_jit_tlb_flush(&jit->fast);
    ir_jit_chain_flush(&jit->fast);
}

void ir_jit_set_extent_host(IrJit *jit, IrJitExtentFn extent_host) {
    if (!jit) return;
    jit->fast.extent_host = extent_host;
    ir_jit_tlb_flush(&jit->fast);
}

void ir_jit_attach_share(IrJit *jit, IrJitShare *share, IrJitShareKeyFn key_fn, void *key_ctx) {
    if (!jit) return;
    jit->share = share;
    jit->share_key_fn = key_fn;
    jit->share_key_ctx = key_ctx;
}

void ir_jit_destroy(IrJit *jit) {
    if (!jit) return;
    if (jit->slots) {
        for (uint32_t i = 0; i < jit->slot_count; ++i) slot_destroy(jit, &jit->slots[i]);
        free(jit->slots);
    }
    free(jit->values);
    ir_jit_share_stage_destroy(&jit->share_stage);
    ir_interp_destroy(&jit->interp);
    memset(jit, 0, sizeof(*jit));
}

void ir_jit_flush(IrJit *jit) {
    if (!jit || !jit->slots) return;
    for (uint32_t i = 0; i < jit->slot_count; ++i) {
        slot_clear_code(jit, &jit->slots[i]);
    }
    jit->code_used = 0;
    ir_interp_invalidate(&jit->interp);
    ir_jit_tlb_flush(&jit->fast);
    ir_jit_chain_flush(&jit->fast);
}

static int ensure_values(IrJit *jit, uint32_t nops) {
    uint64_t need64 = (uint64_t)(nops ? nops : 1u) * 2u;
    if (need64 > UINT32_MAX) return -1;
    uint32_t need = (uint32_t)need64;
    if (need <= jit->values_cap) return 0;
    uint32_t nc = jit->values_cap ? jit->values_cap : 256u;
    while (nc < need) {
        if (nc > UINT32_MAX / 2u) {
            nc = need;
            break;
        }
        nc *= 2u;
    }
    uint64_t *p = (uint64_t *)realloc(jit->values, (size_t)nc * sizeof(uint64_t));
    if (!p) return -1;
    jit->values = p;
    jit->values_cap = nc;
    return 0;
}

static int snapshot_guest_code(const IrCacheHost *host, IrJitSlot *s) {
    if (s->block.nranges > IR_BLOCK_RANGES) return -1;
    size_t total = 0;
    for (uint32_t i = 0; i < s->block.nranges; ++i) {
        if (s->block.ranges[i].len > SIZE_MAX - total) return -1;
        total += s->block.ranges[i].len;
    }
    free(s->orig_code);
    s->orig_code = NULL;
    s->orig_len = 0;
    s->writable = 1;
    if (total == 0) return 0;
    uint8_t *copy = (uint8_t *)malloc(total);
    if (!copy) return -1;
    size_t at = 0;
    int wr = 0;
    for (uint32_t i = 0; i < s->block.nranges; ++i) {
        uint64_t rpc = s->block.ranges[i].pc;
        size_t rlen = s->block.ranges[i].len;
        if (host->read_code(host->ctx, rpc, copy + at, rlen) != rlen) {
            // Match ir_cache_block: a block whose bytes cannot be read (e.g. an x86-64
            // IR_TRAP_FETCH on an unmapped/NX page with range len 1, or a concurrent munmap)
            // runs once with orig_len == 0 and is never cached or chained.
            free(copy);
            return 0;
        }
        if (host->writable && host->writable(host->ctx, rpc, rlen)) wr = 1;
        at += rlen;
    }
    s->orig_code = copy;
    s->orig_len = total;
    s->writable = (uint8_t)wr;
    return 0;
}

// IrCacheHost.code_sync's count, where the guest names the code it changed; 0 where it does not
// (code that can be written is compared before every run).
static uint64_t code_sync_now(const IrCacheHost *host) {
    if (!host->code_sync || !host->guest->code_sync_offset) return 0;
    return atomic_load_explicit(&host->code_sync->count, memory_order_acquire) + 1;
}

static int slot_code_matches(const IrCacheHost *host, IrJitSlot *s) {
    const IrBlock *blk = s->shared ? &s->shared->block : &s->block;
    const uint8_t *orig_code = s->shared ? s->shared->orig_code : s->orig_code;
    size_t orig_len = s->shared ? s->shared->orig_len : s->orig_len;
    // A shared block may have been made where its file is mapped at another address (ir_jit_share.h).
    uint64_t bias = s->pc - blk->pc;
    // Never treat a 0-byte (unmapped fetch-fault) block or foreign guest layout as a cache hit.
    if (blk->guest != host->guest || orig_len == 0 || blk->nranges == 0 ||
        blk->nranges > IR_BLOCK_RANGES) {
        return 0;
    }
    uint64_t cur_gen = host->generation ? atomic_load_explicit(host->generation, memory_order_acquire) : 0;
    if (host->generation && !s->writable && s->owner == host->owner && s->gen == cur_gen) {
        return 1;
    }
    // Code that can be written, of a guest that names what it changed: compared again only once
    // something it overlaps was named (IrCodeSync).
    uint64_t now = code_sync_now(host);
    if (host->generation && s->writable && now && s->owner == host->owner && s->gen == cur_gen) {
        if (s->sync == now) return 1;
        uint64_t lo = UINT64_MAX, hi = 0;
        for (uint32_t i = 0; i < blk->nranges; ++i) {
            uint64_t rpc = blk->ranges[i].pc + bias;
            if (rpc < lo) lo = rpc;
            if (rpc + blk->ranges[i].len > hi) hi = rpc + blk->ranges[i].len;
        }
        if (ir_code_sync_untouched(host->code_sync, s->sync - 1, now - 1, lo, hi)) {
            s->sync = now;
            return 1;
        }
    }
    size_t at = 0;
    uint8_t stack_buf[256];
    for (uint32_t i = 0; i < blk->nranges; ++i) {
        uint64_t rpc = blk->ranges[i].pc + bias;
        size_t rlen = blk->ranges[i].len;
        if (at + rlen > orig_len) return 0;
        if (host->same_code) {
            if (!host->same_code(host->ctx, rpc, orig_code + at, rlen)) return 0;
        } else {
            size_t off = 0;
            while (off < rlen) {
                size_t chunk = rlen - off;
                if (chunk > sizeof(stack_buf)) chunk = sizeof(stack_buf);
                if (host->read_code(host->ctx, rpc + off, stack_buf, chunk) != chunk) return 0;
                if (memcmp(stack_buf, orig_code + at + off, chunk) != 0) return 0;
                off += chunk;
            }
        }
        at += rlen;
    }
    if (host->generation) {
        int wr = 0;
        if (host->writable) {
            for (uint32_t i = 0; i < blk->nranges; ++i) {
                if (host->writable(host->ctx, blk->ranges[i].pc + bias, blk->ranges[i].len)) {
                    wr = 1;
                    break;
                }
            }
        }
        if (s->shared && wr) return 0;
        s->writable = (uint8_t)wr;
        s->gen = cur_gen;
        s->sync = now;
        s->owner = host->owner;
    }
    return 1;
}

static int adopt_shared_slot(IrJit *jit, const IrCacheHost *host, IrJitSlot *s,
                             uint64_t pc, uint64_t start_gen, const IrJitSharedEntry *e) {
    if (ensure_values(jit, e->block.nops) != 0) return -1;
    slot_clear_code(jit, s);
#if defined(__aarch64__)
    __asm__ volatile("isb" ::: "memory");
#endif
    s->pc = pc;
    s->gen = start_gen;
    s->owner = host->owner;
    s->writable = 0;
    s->shared = e;
    s->fn = (IrJitBlockFn)e->fn;
    s->code_bytes = e->code_bytes;
    s->valid = IR_JIT_SLOT_COMPILED;
    return 0;
}

static int compile_slot(IrJit *jit, const IrCacheHost *host, IrJitSlot *s, uint64_t pc) {
    // Sample mapping generation BEFORE lifting so any concurrent mmap/munmap invalidates this slot.
    uint64_t start_gen = host->generation ? atomic_load_explicit(host->generation, memory_order_acquire) : 0;
    s->sync = code_sync_now(host);

    IrJitShareKey key0;
    int have_key0 = 0;
    if (jit->share && jit->share_key_fn && jit->share_key_fn(jit->share_key_ctx, pc, 0, &key0)) {
        have_key0 = 1;
        // Code that runs wherever the file is mapped is found by the file and offset alone; code
        // that cannot move (a block the front end did not make relocatable, or that holds an
        // address too far from its pc) by its pc as well. Either serves the processes that map the
        // file alike, as every process forked from one does.
        const IrJitSharedEntry *hit = NULL;
        if (jit->share->movable) {
            IrJitShareKey anywhere = key0;
            anywhere.pc = 0;
            hit = ir_jit_share_lookup(jit->share, host, &anywhere, pc);
        }
        if (!hit) hit = ir_jit_share_lookup(jit->share, host, &key0, pc);
        if (hit && adopt_shared_slot(jit, host, s, pc, start_gen, hit) == 0) {
            jit->stats.shared_hits++;
            return 0;
        }
    }

    if (!s->block.guest) {
        ir_block_init(&s->block, host->guest);
    } else {
        s->block.guest = host->guest;
    }
    slot_unlink_chain(jit, s);
    s->shared = NULL;
    ir_block_reset(&s->block, pc);
    if (host->lift(host->ctx, &s->block, pc) != 0 || s->block.oom) {
        slot_clear_code(jit, s);
        return -1;
    }
    if (snapshot_guest_code(host, s) != 0) {
        slot_clear_code(jit, s);
        return -1;
    }
    if (ensure_values(jit, s->block.nops) != 0) {
        slot_clear_code(jit, s);
        return -1;
    }

    if (have_key0 && !s->writable && s->orig_len > 0) {
        if (jit->share->movable && ir_block_movable(&s->block)) key0.pc = 0;
        const IrJitSharedEntry *pub = ir_jit_share_publish(
            jit->share, &jit->share_stage, host, jit->share_key_fn, jit->share_key_ctx,
            &key0, &s->block, s->orig_code, s->orig_len);
        if (pub && adopt_shared_slot(jit, host, s, pc, start_gen, pub) == 0) {
            jit->stats.jit_compiled++;
            jit->stats.shared_compiled++;
            return 0;
        }
    }

    s->pc = pc;
    s->gen = start_gen;
    s->owner = host->owner;

    // Try native JIT compilation (with 1 automatic arena flush if the buffer is nearly full).
    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t aligned = (jit->code_used + 15u) & ~(size_t)15u;
        size_t rem = (aligned < jit->code_cap) ? (jit->code_cap - aligned) : 0;
        if (rem < IR_JIT_MIN_EMIT_ROOM) {
            if (attempt == 0 && jit->code_used > 0) {
                // Flush only private compiled JIT pointers (preserve shared entries & s).
                for (uint32_t i = 0; i < jit->slot_count; ++i) {
                    if (&jit->slots[i] != s && jit->slots[i].valid == IR_JIT_SLOT_COMPILED &&
                        !jit->slots[i].shared) {
                        slot_clear_code(jit, &jit->slots[i]);
                    }
                }
                ir_jit_chain_flush(&jit->fast);
                jit->code_used = 0;
                jit->stats.arena_flushes++;
                continue;
            }
            break;
        }
        uint8_t *dst = jit->code_buf + aligned;
        size_t emitted = 0;
        if (jit->exec_ops.begin_write) jit->exec_ops.begin_write(dst, rem, jit->exec_ops.ctx);
        int erc = jit->emit(&s->block, dst, rem, &emitted);
        if (jit->exec_ops.end_write) {
            jit->exec_ops.end_write(dst, erc == 0 ? emitted : 0, jit->exec_ops.ctx);
        }
        if (erc == 0 && emitted > 0 && emitted <= rem) {
            jit->code_used = aligned + emitted;
            s->fn = (IrJitBlockFn)(uintptr_t)dst;
            s->code_bytes = emitted;
            s->valid = IR_JIT_SLOT_COMPILED;
            jit->stats.jit_compiled++;
            return 0;
        }
        // If we had a small remaining tail and failed, flush once and retry with full arena.
        if (attempt == 0 && jit->code_used > 0 && rem < jit->code_cap / 2u) {
            for (uint32_t i = 0; i < jit->slot_count; ++i) {
                if (&jit->slots[i] != s && jit->slots[i].valid == IR_JIT_SLOT_COMPILED &&
                    !jit->slots[i].shared) {
                    slot_clear_code(jit, &jit->slots[i]);
                }
            }
            ir_jit_chain_flush(&jit->fast);
            jit->code_used = 0;
            jit->stats.arena_flushes++;
            continue;
        }
        break;
    }

    // Transparent fallback to ir_interp_exec() for any block the native emitter cannot lower yet.
    if (ir_interp_prepare(&s->interp, &s->block) != 0) {
        slot_clear_code(jit, s);
        return -1;
    }
    s->fn = NULL;
    s->code_bytes = 0;
    s->valid = IR_JIT_SLOT_INTERP;
    jit->stats.interp_fallbacks++;
    return 0;
}

static IrJitSlot *lookup_or_compile(IrJit *jit, const IrCacheHost *host, uint64_t pc) {
    uint32_t idx = pc_bucket(pc, jit->slot_mask);
    IrJitSlot *s0 = &jit->slots[idx];
    IrJitSlot *s1 = &jit->slots[idx + 1];

    if (s0->valid != IR_JIT_SLOT_EMPTY && s0->pc == pc) {
        if (slot_code_matches(host, s0)) {
            s0->lru = 1;
            s1->lru = 0;
            return s0;
        }
        jit->stats.smc_invalidations++;
        if (compile_slot(jit, host, s0, pc) != 0) return NULL;
        s0->lru = 1;
        s1->lru = 0;
        return s0;
    }
    if (s1->valid != IR_JIT_SLOT_EMPTY && s1->pc == pc) {
        if (slot_code_matches(host, s1)) {
            s1->lru = 1;
            s0->lru = 0;
            return s1;
        }
        jit->stats.smc_invalidations++;
        if (compile_slot(jit, host, s1, pc) != 0) return NULL;
        s1->lru = 1;
        s0->lru = 0;
        return s1;
    }

    IrJitSlot *victim = (s0->valid == IR_JIT_SLOT_EMPTY)   ? s0
                        : (s1->valid == IR_JIT_SLOT_EMPTY) ? s1
                        : (s0->lru == 0)                   ? s0
                                                           : s1;
    if (compile_slot(jit, host, victim, pc) != 0) return NULL;
    victim->lru = 1;
    (victim == s0 ? s1 : s0)->lru = 0;
    return victim;
}

static void sync_fast_ctx(IrJit *jit, const IrCacheHost *host, const IrMemory *mem) {
    if (!jit->fast_enabled) return;
    uint64_t cur_gen = host->generation ? atomic_load_explicit(host->generation, memory_order_acquire) : 0;
    if (!host->generation || cur_gen != jit->fast_gen || host->owner != jit->fast_owner ||
        mem->ctx != jit->fast_mem_ctx) {
        ir_jit_tlb_flush(&jit->fast);
        ir_jit_chain_flush(&jit->fast);
        jit->fast_gen = cur_gen;
        jit->fast_owner = host->owner;
        jit->fast_mem_ctx = mem->ctx;
    }
    if (host->code_sync && host->guest->code_sync_offset) {
        uint64_t now = atomic_load_explicit(&host->code_sync->count, memory_order_acquire);
        if (now != jit->fast_sync) {
            ir_jit_chain_flush(&jit->fast);
            jit->fast_sync = now;
        }
    }
}

// The code the guest named since it was last taken (IrGuest.code_sync_offset): told to the address
// space (IrCodeSync). When the address space was told of any since this thread's chains were made,
// they go: they may lead to code of memory that can be written, which is chained only while nothing
// was named (maybe_publish_chain).
static void take_code_sync(IrJit *jit, const IrCacheHost *host, void *state) {
    uint32_t at = host->guest->code_sync_offset;
    if (!at) return;
    uint64_t named[2];
    memcpy(named, (uint8_t *)state + at, sizeof named);
    if (named[1]) {
        if (host->code_sync) ir_code_sync_note(host->code_sync, ~named[0], named[1]);
        memset((uint8_t *)state + at, 0, sizeof named);
    }
    if (!host->code_sync) return;
    uint64_t now = atomic_load_explicit(&host->code_sync->count, memory_order_acquire);
    if (now != jit->fast_sync) {
        ir_jit_chain_flush(&jit->fast);
        jit->fast_sync = now;
    }
}

static void maybe_publish_chain(IrJit *jit, const IrCacheHost *host, const IrJitSlot *s) {
    size_t orig_len = s->shared ? s->shared->orig_len : s->orig_len;
    if (jit->fast_enabled && host->generation != NULL && s->valid == IR_JIT_SLOT_COMPILED &&
        (!s->writable || code_sync_now(host)) && orig_len > 0 && s->code_bytes > IR_JIT_BODY_OFFSET) {
        uint32_t cidx = ir_jit_chain_index(s->pc);
        jit->fast.chain[cidx].pc = s->pc;
        jit->fast.chain[cidx].body = (uintptr_t)s->fn + IR_JIT_BODY_OFFSET;
    }
}

int ir_jit_step(IrJit *jit, const IrCacheHost *host, void *state, const IrMemory *mem, IrExit *exit) {
    if (!jit || !jit->slots || !jit->emit || !host || !host->guest || !host->lift || !host->read_code || !state ||
        !mem || !exit) {
        return -1;
    }

    sync_fast_ctx(jit, host, mem);

    uint64_t pc = 0;
    memcpy(&pc, (const uint8_t *)state + host->guest->pc_offset, sizeof(pc));

    IrJitSlot *s = lookup_or_compile(jit, host, pc);
    if (!s) return -1;

    if (s->valid == IR_JIT_SLOT_COMPILED) {
        uint32_t nops = s->shared ? s->shared->block.nops : s->block.nops;
        if (ensure_values(jit, nops) != 0) return -1;
        exit->kind = 0;
        jit->fast.budget = 0;
        jit->fast.exit = exit;
        jit->fast.values = jit->values;
        s->fn(state, mem, exit, jit->values, &jit->fast);
        jit->stats.jit_executed++;
        take_code_sync(jit, host, state);
        return 0;
    }
    if (s->valid == IR_JIT_SLOT_INTERP) {
        if (ir_interp_exec(&jit->interp, &s->interp, state, mem, exit) != 0) return -1;
        jit->stats.interp_executed++;
        take_code_sync(jit, host, state);
        return 0;
    }
    return -1;
}

int ir_jit_run(IrJit *jit, const IrCacheHost *host, void *state, const IrMemory *mem,
               uint64_t max_blocks, uint64_t *blocks_ran, IrExit *exit) {
    if (!jit || !jit->slots || !jit->emit || !host || !host->guest || !host->lift || !host->read_code ||
        !state || !mem || !exit) return -1;

    sync_fast_ctx(jit, host, mem);

    uint64_t ran = 0;
    memset(exit, 0, sizeof(*exit));
    const size_t pc_off = host->guest->pc_offset;

    while (max_blocks == 0 || ran < max_blocks) {
        uint64_t pc = 0;
        memcpy(&pc, (const uint8_t *)state + pc_off, sizeof(pc));

        IrJitSlot *s = lookup_or_compile(jit, host, pc);
        if (!s) {
            if (blocks_ran) *blocks_ran = ran;
            return -1;
        }

        if (s->valid == IR_JIT_SLOT_COMPILED) {
            maybe_publish_chain(jit, host, s);
            uint64_t allow = 0;
            if (jit->fast_enabled && host->generation != NULL) {
                allow = (max_blocks == 0) ? 4095u : (max_blocks - ran - 1u);
                if (allow > 4095u) allow = 4095u;
            }
            exit->kind = 0;
            jit->fast.budget = allow;
            jit->fast.exit = exit;
            jit->fast.values = jit->values;
            s->fn(state, mem, exit, jit->values, &jit->fast);
            uint64_t executed = 1u + (allow - jit->fast.budget);
            jit->stats.jit_executed += executed;
            ran += executed;
        } else if (s->valid == IR_JIT_SLOT_INTERP) {
            if (ir_interp_exec(&jit->interp, &s->interp, state, mem, exit) != 0) {
                if (blocks_ran) *blocks_ran = ran;
                return -1;
            }
            jit->stats.interp_executed++;
            ran++;
        } else {
            if (blocks_ran) *blocks_ran = ran;
            return -1;
        }

        take_code_sync(jit, host, state);
        if (exit->kind != IR_EXIT_JUMP) break;
    }
    if (blocks_ran) *blocks_ran = ran;
    return 0;
}

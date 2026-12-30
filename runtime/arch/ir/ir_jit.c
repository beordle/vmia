#include "ir_jit.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    IR_JIT_SLOT_EMPTY = 0,
    IR_JIT_SLOT_COMPILED = 1,
    IR_JIT_SLOT_INTERP = 2,
    IR_JIT_MIN_EMIT_ROOM = 4096,
    // Where this JIT's own blocks' link slots start: the pool's start at 0, and the two meet only
    // once either has given out half the table.
    IR_JIT_LINK_OWN_BASE = IR_JIT_LINK_SIZE / 2,
};

// A block of the thread's own, which the pool does not hold (code that can be written, or that the
// pool had no room for): its operations, the guest code it was lifted from, and what the
// interpreter runs when the emitter could not lower it. A slot gets one the first time it holds
// such a block and keeps its memory for the next.
typedef struct IrJitOwn {
    IrBlock block;
    IrInterpCode interp;
    uint8_t *orig_code;
    size_t orig_len;
    struct IrJitSlot *slot; // whose it is, for good
    struct IrJitOwn *next;  // IrJit.owns: every one the JIT has
} IrJitOwn;

// Small, so that a set of slots is a few cache lines and a slot of a thread that only runs the
// pool's blocks holds nothing else (most threads of a large program).
struct IrJitSlot {
    uint64_t pc;
    uint64_t gen;
    uint64_t sync; // IrCacheHost.code_sync's count when its code was last read or compared
    uint64_t owner;
    IrJitBlockFn fn;
    const IrJitSharedEntry *shared; // the pool's block, or NULL: then `own` holds it
    IrJitOwn *own;
    uint32_t code_bytes;
    uint32_t used; // IrJit.use_clock when the slot was last looked up: the least of a set is taken
    // The links made to this block: its newest note (index + 1), of the flushes' count link_epoch
    // (IrJitFastCtx.link_notes; void once another flush was counted).
    uint32_t link_head;
    uint8_t valid;
    uint8_t writable;
    uint64_t link_epoch;
};

static inline const IrBlock *slot_block(const IrJitSlot *s) {
    return s->shared ? &s->shared->block : &s->own->block;
}

static inline size_t slot_orig_len(const IrJitSlot *s) {
    return s->shared ? s->shared->orig_len : s->own ? s->own->orig_len : 0;
}

static inline uint32_t pc_bucket(uint64_t pc, uint32_t set_mask) {
    uint64_t h = pc ^ (pc >> 12) ^ (pc >> 2);
    h *= UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)((h >> 32) & set_mask) * IR_JIT_WAYS;
}

static void slot_unlink_chain(IrJit *jit, IrJitSlot *s) {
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
    if (s->link_epoch == jit->fast.link_epoch) ir_jit_links_drop(&jit->fast, s->link_head, s->pc);
    s->link_head = 0;
}

static inline void slot_set_valid(IrJit *jit, IrJitSlot *s, uint8_t valid) {
    s->valid = valid;
    if (jit) jit->slot_keys[s - jit->slots] = valid == IR_JIT_SLOT_EMPTY ? 0 : s->pc + 1u;
}

static void slot_clear_code(IrJit *jit, IrJitSlot *s) {
    slot_unlink_chain(jit, s);
    slot_set_valid(jit, s, IR_JIT_SLOT_EMPTY);
    s->fn = NULL;
    s->code_bytes = 0;
    s->writable = 0;
    s->gen = 0;
    s->owner = 0;
    if (s->own) {
        free(s->own->orig_code);
        s->own->orig_code = NULL;
        s->own->orig_len = 0;
    }
    s->shared = NULL;
}

int ir_jit_links_alloc(IrJitFastCtx *fast) {
    // Zeroed, and large: a page of the table costs memory once a link is made in it.
    IrJitLink *links = (IrJitLink *)calloc(IR_JIT_LINK_SIZE, sizeof(*links));
    IrJitLinkNote *notes = (IrJitLinkNote *)malloc(IR_JIT_LINK_NOTES * sizeof(*notes));
    if (!links || !notes) {
        free(links);
        free(notes);
        return -1;
    }
    fast->links = links;
    fast->link_notes = notes;
    fast->link_notes_len = 0;
    return 0;
}

void ir_jit_links_free(IrJitFastCtx *fast) {
    free(fast->links);
    free(fast->link_notes);
    fast->links = NULL;
    fast->link_notes = NULL;
    fast->link_notes_len = 0;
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
    uint64_t *keys = (uint64_t *)calloc(count, sizeof(*keys));
    IrCodeCopy *copy = (IrCodeCopy *)malloc(sizeof(*copy));
    if (!slots || !keys || !copy || ir_jit_links_alloc(&jit->fast) != 0) {
        free(copy);
        free(slots);
        free(keys);
        return -1;
    }

    jit->emit = emit;
    if (exec_ops) jit->exec_ops = *exec_ops;
    jit->code_buf = code_buf;
    jit->code_cap = code_cap;
    jit->code_used = 0;
    jit->slots = slots;
    jit->slot_keys = keys;
    jit->code_copy = copy;
    jit->slot_count = count;
    jit->slot_mask = count / IR_JIT_WAYS - 1u; // number of sets minus 1
    jit->link_next = IR_JIT_LINK_OWN_BASE;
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

void ir_jit_set_data_tags(IrJit *jit, uint64_t tags) {
    if (!jit) return;
    jit->fast.data_tags = tags >> 12;
    ir_jit_tlb_flush(&jit->fast);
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

void ir_jit_attach_space(IrJit *jit, IrJitSpace *space) {
    if (!jit) return;
    jit->space = space;
    jit->fast_memory = space ? atomic_load_explicit(&space->memory.count, memory_order_acquire) : 0;
    jit->fast.no_ext_keep = space != NULL;
    ir_jit_tlb_flush(&jit->fast);
}

void ir_jit_count_exits(IrJit *jit, int on) {
    if (jit) jit->count_exits = on != 0;
}

// Counts how the block of `s`, entered at `pc`, left (IrJitStats.exits), before the next is looked up.
static void count_exit(IrJit *jit, const IrJitSlot *s, uint64_t pc, const void *state, const IrExit *exit) {
    IrJitStats *st = &jit->stats;
    if (exit->kind != IR_EXIT_JUMP) {
        st->exits[IR_JIT_EXIT_OTHER]++;
        return;
    }
    const IrBlock *blk = slot_block(s);
    const IrTerm *t = &blk->term;
    uint64_t next = 0;
    memcpy(&next, (const uint8_t *)state + blk->guest->pc_offset, sizeof(next));
    int at_end = exit->insn == t->insn;
    IrJitExitKind kind;
    if (next == pc && (t->kind == IR_TERM_BRANCH || (t->kind == IR_TERM_JUMP && t->hint != IR_HINT_CALL))) {
        kind = IR_JIT_EXIT_SELF;
    } else if (t->kind == IR_TERM_BRANCH || !at_end) {
        kind = IR_JIT_EXIT_COND;
    } else if (t->kind == IR_TERM_JUMP) {
        kind = t->hint == IR_HINT_CALL ? IR_JIT_EXIT_CALL : IR_JIT_EXIT_JUMP;
    } else if (t->kind == IR_TERM_JUMP_IND) {
        kind = t->hint == IR_HINT_CALL ? IR_JIT_EXIT_CALL_IND
               : t->hint == IR_HINT_RETURN ? IR_JIT_EXIT_RETURN : IR_JIT_EXIT_IND;
    } else {
        kind = IR_JIT_EXIT_OTHER;
    }
    st->exits[kind]++;
    if (kind == IR_JIT_EXIT_SELF || kind == IR_JIT_EXIT_OTHER) return;
    if (kind == IR_JIT_EXIT_CALL || kind == IR_JIT_EXIT_CALL_IND) {
        jit->count_ras_top = (jit->count_ras_top + 1u) & (IR_JIT_RAS_SIZE - 1u);
        jit->count_ras[jit->count_ras_top] = t->pc_false + (blk->relocatable ? pc - blk->pc : 0);
    }
    if (kind == IR_JIT_EXIT_RETURN) {
        if (jit->count_ras[jit->count_ras_top] == next) {
            jit->count_ras_top = (jit->count_ras_top - 1u) & (IR_JIT_RAS_SIZE - 1u);
            st->exit_ras_hits++;
            return;
        }
    }
    if (jit->fast.chain[ir_jit_chain_index(next)].pc != next) st->exit_misses[kind]++;
}

void ir_jit_destroy(IrJit *jit) {
    if (!jit) return;
    if (jit->slots) {
        // The slots that hold a block of their own are the only ones with anything to free: the
        // others are not looked at (most were never touched).
        for (IrJitOwn *own = jit->owns, *next; own; own = next) {
            next = own->next;
            ir_interp_code_destroy(&own->interp);
            ir_block_destroy(&own->block);
            free(own->orig_code);
            free(own);
        }
        free(jit->slots);
        free(jit->slot_keys);
    }
    if (jit->lift.guest) ir_block_destroy(&jit->lift);
    free(jit->lift_code);
    free(jit->code_copy);
    free(jit->values);
    ir_jit_links_free(&jit->fast);
    ir_jit_share_stage_destroy(&jit->share_stage);
    ir_interp_destroy(&jit->interp);
    memset(jit, 0, sizeof(*jit));
}

void ir_jit_flush(IrJit *jit) {
    if (!jit || !jit->slots) return;
    for (uint32_t i = 0; i < jit->slot_count; ++i) {
        // A slot never used is left alone: its memory was never touched, and there are many.
        if (jit->slot_keys[i] == 0) continue;
        slot_clear_code(jit, &jit->slots[i]);
    }
    jit->code_used = 0;
    jit->link_next = IR_JIT_LINK_OWN_BASE;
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

// Puts the guest code the block in jit->lift was lifted from into jit->lift_code: its length in
// *len (0 when some of it cannot be read: such a block runs once and is never kept or chained, as
// ir_cache_block's, e.g. an x86-64 IR_TRAP_FETCH on an unmapped page or a concurrent munmap), and in
// *writable whether a store can change it without the generation moving. -1 without memory.
static int snapshot_guest_code(IrJit *jit, const IrCacheHost *host, size_t *len, int *writable) {
    const IrBlock *blk = &jit->lift;
    *len = 0;
    *writable = 1;
    if (blk->nranges > IR_BLOCK_RANGES) return -1;
    size_t total = 0;
    for (uint32_t i = 0; i < blk->nranges; ++i) {
        if (blk->ranges[i].len > SIZE_MAX - total) return -1;
        total += blk->ranges[i].len;
    }
    if (total == 0) return 0;
    if (total > jit->lift_code_cap) {
        uint8_t *grown = (uint8_t *)realloc(jit->lift_code, total);
        if (!grown) return -1;
        jit->lift_code = grown;
        jit->lift_code_cap = total;
    }
    size_t at = 0;
    int wr = 0;
    for (uint32_t i = 0; i < blk->nranges; ++i) {
        uint64_t rpc = blk->ranges[i].pc;
        size_t rlen = blk->ranges[i].len;
        if (ir_code_fetch(jit->code_copy, rpc, jit->lift_code + at, rlen) != rlen) return 0;
        if (host->writable && host->writable(host->ctx, rpc, rlen)) wr = 1;
        at += rlen;
    }
    *len = total;
    *writable = wr;
    return 0;
}

// IrCacheHost.code_sync's count, where the guest names the code it changed; 0 where it does not
// (code that can be written is compared before every run).
static uint64_t code_sync_now(const IrCacheHost *host) {
    if (!host->code_sync || !host->guest->code_sync_offset) return 0;
    return atomic_load_explicit(&host->code_sync->count, memory_order_acquire) + 1;
}

static int slot_code_matches(IrJit *jit, const IrCacheHost *host, IrJitSlot *s) {
    const IrBlock *blk = slot_block(s);
    const uint8_t *orig_code = s->shared ? s->shared->orig_code : s->own->orig_code;
    size_t orig_len = slot_orig_len(s);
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
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint32_t i = 0; i < blk->nranges; ++i) {
        uint64_t rpc = blk->ranges[i].pc + bias;
        if (rpc < lo) lo = rpc;
        if (rpc + blk->ranges[i].len > hi) hi = rpc + blk->ranges[i].len;
    }
    // The generation moved, but the address space says where (IrJitSpace.code): a block none of
    // the changes since it was last checked touches is the code it was, and whether a store can
    // reach it is what it was, without reading either again.
    if (jit->space && host->generation && s->owner == host->owner && s->gen != cur_gen &&
        ir_code_sync_untouched(&jit->space->code, s->gen, cur_gen, lo, hi)) {
        s->gen = cur_gen;
        if (!s->writable) return 1;
    }
    // Code that can be written, of a guest that names what it changed: compared again only once
    // something it overlaps was named (IrCodeSync).
    uint64_t now = code_sync_now(host);
    if (host->generation && s->writable && now && s->owner == host->owner && s->gen == cur_gen) {
        if (s->sync == now) return 1;
        if (ir_code_sync_untouched(host->code_sync, s->sync - 1, now - 1, lo, hi)) {
            s->sync = now;
            return 1;
        }
    }
    jit->stats.revalidations++;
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
    slot_set_valid(jit, s, IR_JIT_SLOT_COMPILED);
    return 0;
}

// ---- What the threads of an address space found (IrJitSpace.found) ------------------------------
// A word: the entry's offset in the pool's records, in units of 16 bytes (28 bits: the records
// start 16-aligned below 4 GiB), and in the low 36 bits how many 4 KiB pages past the address it
// was made for it runs (signed). One word says it all, so two threads that write a set at once
// leave either's block, never a mix.

enum { IR_JIT_FOUND_BIAS_BITS = 36 };

static inline uint32_t found_index(const IrJitSpace *sp, uint64_t pc) {
    uint64_t h = (pc ^ (pc >> 15)) * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(h >> 32) & sp->found_mask & ~1u;
}

static const IrJitSharedEntry *found_entry(const IrJitShare *share, uint64_t word, uint64_t *bias) {
    uint64_t off = (word >> IR_JIT_FOUND_BIAS_BITS) << 4;
    if (off == 0 || off > share->meta_cap || sizeof(IrJitSharedEntry) > share->meta_cap - off) return NULL;
    int64_t pages = (int64_t)(word << (64 - IR_JIT_FOUND_BIAS_BITS)) >> (64 - IR_JIT_FOUND_BIAS_BITS);
    *bias = (uint64_t)pages << 12;
    return (const IrJitSharedEntry *)(const void *)(share->meta_buf + off);
}

// Each found block is two words: where it is (found_entry) and IrJitSpace.code's count when it was
// last known to be the code at its address. Threads write them with no lock between them, which is
// sound because every writer holds the address space against changes: while one is between
// checking a block and writing it, the count does not move, so whatever pair of words a reader sees
// names a block that was the code at that count.
static const IrJitSharedEntry *space_find(IrJitSpace *sp, const IrJitShare *share, const IrGuest *guest,
                                          uint64_t pc) {
    if (!sp->found) return NULL;
    uint32_t at = found_index(sp, pc);
    uint64_t now = atomic_load_explicit(&sp->code.count, memory_order_acquire);
    for (unsigned w = 0; w < 2u; ++w) {
        _Atomic uint64_t *pair = &sp->found[2u * (at + w)];
        uint64_t word = atomic_load_explicit(&pair[0], memory_order_acquire);
        uint64_t bias = 0;
        const IrJitSharedEntry *e = word ? found_entry(share, word, &bias) : NULL;
        if (!e || e->block.pc + bias != pc || e->block.guest != guest || e->block.nranges == 0 ||
            e->block.nranges > IR_BLOCK_RANGES)
            continue;
        uint64_t since = atomic_load_explicit(&pair[1], memory_order_acquire);
        if (since != now) {
            // Still the code there if none of the changes since touches it; the next thread need
            // not look as far back.
            uint64_t lo = UINT64_MAX, hi = 0;
            for (uint32_t i = 0; i < e->block.nranges; ++i) {
                uint64_t rpc = e->block.ranges[i].pc + bias;
                if (rpc < lo) lo = rpc;
                if (rpc + e->block.ranges[i].len > hi) hi = rpc + e->block.ranges[i].len;
            }
            if (!ir_code_sync_untouched(&sp->code, since, now, lo, hi)) return NULL;
            atomic_store_explicit(&pair[1], now, memory_order_release);
        }
        return e;
    }
    return NULL;
}

static void space_found(IrJitSpace *sp, const IrJitShare *share, uint64_t pc, const IrJitSharedEntry *e) {
    if (!sp->found) return;
    uint64_t off = (uint64_t)((const uint8_t *)e - share->meta_buf);
    uint64_t bias = pc - e->block.pc;
    int64_t pages = (int64_t)bias >> 12;
    int64_t most = (INT64_C(1) << (IR_JIT_FOUND_BIAS_BITS - 1)) - 1;
    if ((off & 15u) || (off >> 4) >> (64 - IR_JIT_FOUND_BIAS_BITS) || (bias & 0xfffu) || pages > most ||
        pages < -most - 1 || (bias && !e->block.relocatable))
        return;
    uint64_t word = ((off >> 4) << IR_JIT_FOUND_BIAS_BITS) |
                    ((uint64_t)pages & ((UINT64_C(1) << IR_JIT_FOUND_BIAS_BITS) - 1u));
    uint32_t at = found_index(sp, pc);
    // An empty way, else the one the address's next bit names: what was there is found again.
    unsigned way = (unsigned)(pc >> 2) & 1u;
    for (unsigned w = 0; w < 2u; ++w) {
        if (atomic_load_explicit(&sp->found[2u * (at + w)], memory_order_relaxed) == 0) {
            way = w;
            break;
        }
    }
    _Atomic uint64_t *pair = &sp->found[2u * (at + way)];
    atomic_store_explicit(&pair[1], atomic_load_explicit(&sp->code.count, memory_order_acquire), memory_order_release);
    atomic_store_explicit(&pair[0], word, memory_order_release);
}

int ir_jit_space_init(IrJitSpace *space, unsigned bits) {
    if (!space) return -1;
    memset(space, 0, sizeof(*space));
    if (bits == 0) return 0;
    if (bits < 4) bits = 4;
    if (bits > 24) bits = 24;
    space->found = (_Atomic uint64_t *)calloc((size_t)2 << bits, sizeof(*space->found));
    if (!space->found) return -1;
    space->found_mask = (UINT32_C(1) << bits) - 1u;
    return 0;
}

void ir_jit_space_destroy(IrJitSpace *space) {
    if (!space) return;
    free(space->found);
    space->found = NULL;
    space->found_mask = 0;
}

void ir_jit_space_code_changed(IrJitSpace *space, uint64_t lo, uint64_t hi) {
    if (space && hi > lo) ir_code_sync_note(&space->code, lo, hi);
}

void ir_jit_space_memory_changed(IrJitSpace *space, uint64_t lo, uint64_t hi) {
    if (space && hi > lo) ir_code_sync_note(&space->memory, lo, hi);
}

void ir_jit_space_reset(IrJitSpace *space) {
    if (!space) return;
    // Every block kept or found before this is touched by it.
    ir_code_sync_note(&space->code, 0, UINT64_MAX);
    ir_code_sync_note(&space->memory, 0, UINT64_MAX);
}

// The thread's own blocks' code goes when the arena is full: every slot but `keep` that holds one.
static void drop_own_code(IrJit *jit, const IrJitSlot *keep) {
    for (IrJitOwn *own = jit->owns; own; own = own->next) {
        IrJitSlot *s = own->slot;
        if (s != keep && s->valid == IR_JIT_SLOT_COMPILED && !s->shared) slot_clear_code(jit, s);
    }
    ir_jit_chain_flush(&jit->fast);
    jit->code_used = 0;
    jit->link_next = IR_JIT_LINK_OWN_BASE;
    jit->stats.arena_flushes++;
}

static int compile_slot(IrJit *jit, const IrCacheHost *host, IrJitSlot *s, uint64_t pc) {
    // Sample mapping generation BEFORE lifting so any concurrent mmap/munmap invalidates this slot.
    uint64_t start_gen = host->generation ? atomic_load_explicit(host->generation, memory_order_acquire) : 0;
    s->sync = code_sync_now(host);

    // What a thread of this address space already found to be the code here: no kernel event has
    // touched it since (ir_jit_space_code_changed), so it still is.
    if (jit->space && jit->share) {
        const IrJitSharedEntry *found = space_find(jit->space, jit->share, host->guest, pc);
        if (found && adopt_shared_slot(jit, host, s, pc, start_gen, found) == 0) {
            jit->stats.space_hits++;
            return 0;
        }
    }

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
            if (jit->space) space_found(jit->space, jit->share, pc, hit);
            return 0;
        }
    }

    slot_clear_code(jit, s);
    if (!jit->lift.guest) {
        ir_block_init(&jit->lift, host->guest);
    } else {
        jit->lift.guest = host->guest;
    }
    ir_block_reset(&jit->lift, pc);
    ir_code_copy_start(jit->code_copy, host->ctx, host->read_code, host->writable);
    if (host->lift(jit->code_copy, &jit->lift, pc) != 0 || jit->lift.oom) return -1;
    size_t orig_len = 0;
    int writable = 1;
    if (snapshot_guest_code(jit, host, &orig_len, &writable) != 0) return -1;
    if (ensure_values(jit, jit->lift.nops) != 0) return -1;

    if (have_key0 && !writable && orig_len > 0) {
        if (jit->share->movable && ir_block_movable(&jit->lift)) key0.pc = 0;
        jit->lift.link_base = ir_jit_share_take_links(jit->share, ir_jit_block_links(&jit->lift));
        const IrJitSharedEntry *pub = ir_jit_share_publish(
            jit->share, &jit->share_stage, host, jit->share_key_fn, jit->share_key_ctx,
            &key0, &jit->lift, jit->lift_code, orig_len);
        if (pub && adopt_shared_slot(jit, host, s, pc, start_gen, pub) == 0) {
            jit->stats.jit_compiled++;
            jit->stats.shared_compiled++;
            if (jit->space) space_found(jit->space, jit->share, pc, pub);
            return 0;
        }
    }

    // The thread's own block: the slot takes what was lifted, and gives the memory of the block it
    // held before to the next lift.
    if (!s->own) {
        s->own = (IrJitOwn *)calloc(1, sizeof(*s->own));
        if (!s->own) return -1;
        ir_block_init(&s->own->block, host->guest);
        s->own->slot = s;
        s->own->next = jit->owns;
        jit->owns = s->own;
    }
    IrJitOwn *own = s->own;
    IrBlock swap = own->block;
    own->block = jit->lift;
    jit->lift = swap;
    if (orig_len) {
        own->orig_code = (uint8_t *)malloc(orig_len);
        if (!own->orig_code) return -1;
        memcpy(own->orig_code, jit->lift_code, orig_len);
        own->orig_len = orig_len;
    }
    s->pc = pc;
    s->gen = start_gen;
    s->owner = host->owner;
    s->writable = (uint8_t)writable;
    s->shared = NULL;
    jit->stats.unshared++;

    // Try native JIT compilation (with 1 automatic arena flush if the buffer is nearly full).
    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t aligned = (jit->code_used + 15u) & ~(size_t)15u;
        size_t rem = (aligned < jit->code_cap) ? (jit->code_cap - aligned) : 0;
        if (rem < IR_JIT_MIN_EMIT_ROOM) {
            if (attempt == 0 && jit->code_used > 0) {
                drop_own_code(jit, s);
                continue;
            }
            break;
        }
        uint8_t *dst = jit->code_buf + aligned;
        size_t emitted = 0;
        own->block.link_base = jit->link_next;
        if (jit->exec_ops.begin_write) jit->exec_ops.begin_write(dst, rem, jit->exec_ops.ctx);
        int erc = jit->emit(&own->block, dst, rem, &emitted);
        if (jit->exec_ops.end_write) {
            jit->exec_ops.end_write(dst, erc == 0 ? emitted : 0, jit->exec_ops.ctx);
        }
        if (erc == 0 && emitted > 0 && emitted <= rem && emitted <= UINT32_MAX) {
            jit->code_used = aligned + emitted;
            jit->link_next += ir_jit_block_links(&own->block);
            s->fn = (IrJitBlockFn)(uintptr_t)dst;
            s->code_bytes = (uint32_t)emitted;
            slot_set_valid(jit, s, IR_JIT_SLOT_COMPILED);
            jit->stats.jit_compiled++;
            return 0;
        }
        // If we had a small remaining tail and failed, flush once and retry with full arena.
        if (attempt == 0 && jit->code_used > 0 && rem < jit->code_cap / 2u) {
            drop_own_code(jit, s);
            continue;
        }
        break;
    }

    // Transparent fallback to ir_interp_exec() for any block the native emitter cannot lower yet.
    if (ir_interp_prepare(&own->interp, &own->block) != 0) {
        slot_clear_code(jit, s);
        return -1;
    }
    s->fn = NULL;
    s->code_bytes = 0;
    slot_set_valid(jit, s, IR_JIT_SLOT_INTERP);
    jit->stats.interp_fallbacks++;
    return 0;
}

static IrJitSlot *lookup_or_compile(IrJit *jit, const IrCacheHost *host, uint64_t pc) {
    uint32_t first = pc_bucket(pc, jit->slot_mask);
    IrJitSlot *set = &jit->slots[first];
    const uint64_t *keys = &jit->slot_keys[first];
    jit->stats.lookups++;
    for (unsigned w = 0; w < IR_JIT_WAYS; ++w) {
        if (keys[w] != pc + 1u) continue;
        IrJitSlot *s = &set[w];
        if (!slot_code_matches(jit, host, s)) {
            jit->stats.smc_invalidations++;
            if (compile_slot(jit, host, s, pc) != 0) {
                slot_clear_code(jit, s);
                return NULL;
            }
        }
        s->used = ++jit->use_clock;
        return s;
    }
    IrJitSlot *victim = NULL;
    for (unsigned w = 0; w < IR_JIT_WAYS; ++w) {
        IrJitSlot *s = &set[w];
        // What the block takes when no slot of the set has it: an empty one, else the one looked
        // up longest ago (never the one looked up last, which callers may still hold).
        if (!victim || (victim->valid != IR_JIT_SLOT_EMPTY &&
                        (s->valid == IR_JIT_SLOT_EMPTY || s->used < victim->used))) {
            victim = s;
        }
    }
    if (victim->valid != IR_JIT_SLOT_EMPTY) jit->stats.evictions++;
    if (compile_slot(jit, host, victim, pc) != 0) {
        slot_clear_code(jit, victim);
        return NULL;
    }
    victim->used = ++jit->use_clock;
    return victim;
}

static void sync_fast_ctx(IrJit *jit, const IrCacheHost *host, const IrMemory *mem) {
    if (!jit->fast_enabled) return;
    uint64_t cur_gen = host->generation ? atomic_load_explicit(host->generation, memory_order_acquire) : 0;
    if (!host->generation || cur_gen != jit->fast_gen || host->owner != jit->fast_owner ||
        mem->ctx != jit->fast_mem_ctx) {
        ir_jit_tlb_flush(&jit->fast);
        ir_jit_chain_flush(&jit->fast);
        jit->stats.chain_flushes++;
        jit->fast_gen = cur_gen;
        jit->fast_owner = host->owner;
        jit->fast_mem_ctx = mem->ctx;
    }
    // What the address space's kernel unmapped or took an access from since this thread last ran:
    // the TLB and the extents forget those ranges and nothing else.
    if (jit->space) {
        uint64_t now = atomic_load_explicit(&jit->space->memory.count, memory_order_acquire);
        if (now != jit->fast_memory) {
            int whole = now - jit->fast_memory > IR_CODE_SYNC_LOG;
            for (uint64_t n = jit->fast_memory + 1u; !whole && n <= now && n > jit->fast_memory; ++n) {
                uint64_t lo, hi;
                if (ir_code_sync_range(&jit->space->memory, n, &lo, &hi)) ir_jit_tlb_forget(&jit->fast, lo, hi);
                else whole = 1;
            }
            if (whole) ir_jit_tlb_flush(&jit->fast);
            jit->fast_memory = now;
        }
    }
    if (host->code_sync && host->guest->code_sync_offset) {
        uint64_t now = atomic_load_explicit(&host->code_sync->count, memory_order_acquire);
        if (now != jit->fast_sync) {
            ir_jit_chain_flush(&jit->fast);
            jit->stats.chain_flushes++;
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
        jit->stats.chain_flushes++;
        jit->fast_sync = now;
    }
}

// Whether the thread may enter the block of `s` without asking: from the chain table, the return
// stack or a link slot. Code of memory that can be written only while the guest names what it
// changes (take_code_sync flushes them all then).
static int slot_chainable(const IrJit *jit, const IrCacheHost *host, const IrJitSlot *s) {
    size_t orig_len = slot_orig_len(s);
    return jit->fast_enabled && host->generation != NULL && s->valid == IR_JIT_SLOT_COMPILED &&
           (!s->writable || code_sync_now(host)) && orig_len > 0 && s->code_bytes > IR_JIT_BODY_OFFSET;
}

static void maybe_publish_chain(IrJit *jit, const IrCacheHost *host, const IrJitSlot *s) {
    if (slot_chainable(jit, host, s)) {
        uint32_t cidx = ir_jit_chain_index(s->pc);
        jit->fast.chain[cidx].pc = s->pc;
        jit->fast.chain[cidx].body = (uintptr_t)s->fn + IR_JIT_BODY_OFFSET;
    }
}

// Fills link slot `at` with the block of `s` (slot_chainable), noting it with the block's links.
static void link_to_slot(IrJit *jit, uint32_t at, IrJitSlot *s) {
    IrJitFastCtx *fast = &jit->fast;
    uintptr_t body = (uintptr_t)s->fn + IR_JIT_BODY_OFFSET;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (s->link_epoch != fast->link_epoch) {
            s->link_head = 0;
            s->link_epoch = fast->link_epoch;
        }
        if (ir_jit_link_set(fast, at, s->pc, body, &s->link_head)) {
            jit->stats.links_made++;
            return;
        }
        ir_jit_links_flush(fast); // no room to note it: every link goes, and is made again as it is missed
    }
}

// The return address of the call that ends the block of `s`, and its link slot (IR_JIT_LINK_OTHER):
// 0 when the block does not end in a call that may chain.
static int call_return(const IrJitSlot *s, uint64_t *ret_pc, uint32_t *at) {
    const IrBlock *blk = slot_block(s);
    const IrTerm *t = &blk->term;
    if (t->hint != IR_HINT_CALL || t->no_chain || (t->kind != IR_TERM_JUMP && t->kind != IR_TERM_JUMP_IND)) return 0;
    *ret_pc = t->pc_false + (s->pc - blk->pc);
    *at = ir_jit_link_at(blk, IR_JIT_LINK_OTHER);
    return 1;
}

// The block of `s` ends in a call: sees that the slot of the block at the return address is filled,
// which the call's code pushes on the return stack each time it runs, making that block now if it
// was not made yet. Done as the call's block is entered from ir_jit_run, which every block is
// before anything links to it, and again after whatever emptied the slots.
static void link_call_return(IrJit *jit, const IrCacheHost *host, const IrJitSlot *s) {
    uint64_t ret_pc;
    uint32_t at;
    if (!call_return(s, &ret_pc, &at) || jit->fast.links[at].key == ret_pc + 1u) return;
    // `s` is not used past this: making a block may take any slot but the one used last.
    IrJitSlot *rs = lookup_or_compile(jit, host, ret_pc);
    if (rs && slot_chainable(jit, host, rs)) link_to_slot(jit, at, rs);
}

// The call that ends the block of `s` left without a budget, so its code pushed nothing: pushes
// what it would have.
static void push_call_return(IrJit *jit, const IrJitSlot *s) {
    IrJitFastCtx *fast = &jit->fast;
    uint64_t ret_pc;
    uint32_t at;
    if (!call_return(s, &ret_pc, &at) || fast->links[at].key != ret_pc + 1u) return;
    fast->ras_top = (fast->ras_top + 1u) & (IR_JIT_RAS_SIZE - 1u);
    fast->ras[fast->ras_top] = (IrJitRasEntry){.pc = ret_pc, .body = fast->links[at].body};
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
        if (ensure_values(jit, slot_block(s)->nops) != 0) return -1;
        exit->kind = 0;
        jit->fast.budget = 0;
        jit->fast.link_req = 0;
        jit->fast.exit = exit;
        jit->fast.values = jit->values;
        s->fn(state, mem, exit, jit->values, &jit->fast);
        jit->stats.jit_executed++;
        take_code_sync(jit, host, state);
        return 0;
    }
    if (s->valid == IR_JIT_SLOT_INTERP) {
        if (ir_interp_exec(&jit->interp, &s->own->interp, state, mem, exit) != 0) return -1;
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
    uint32_t link_req = 0; // the slot the block before asked to have filled with this one (index + 1)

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
            if (jit->link_exits && slot_chainable(jit, host, s)) {
                if (link_req) link_to_slot(jit, link_req - 1u, s);
                link_call_return(jit, host, s);
                if (s->valid != IR_JIT_SLOT_COMPILED || s->pc != pc) continue; // its slot was taken: asked for again
            }
            link_req = 0;
            uint64_t allow = 0;
            if (jit->fast_enabled && host->generation != NULL && !jit->count_exits) {
                allow = (max_blocks == 0) ? 4095u : (max_blocks - ran - 1u);
                if (allow > 4095u) allow = 4095u;
            }
            exit->kind = 0;
            jit->fast.budget = allow;
            jit->fast.link_req = 0;
            jit->fast.exit = exit;
            jit->fast.values = jit->values;
            s->fn(state, mem, exit, jit->values, &jit->fast);
            uint64_t executed = 1u + (allow - jit->fast.budget);
            jit->stats.jit_executed += executed;
            ran += executed;
            if (jit->count_exits) count_exit(jit, s, pc, state, exit);
            // What the last block to run asked for, if its code links through slots at all (the
            // host's emitter decides): only then is anything done for them.
            if (exit->kind == IR_EXIT_JUMP) link_req = jit->fast.link_req;
            if (link_req) jit->link_exits = 1;
            if (jit->link_exits && allow == 0 && exit->kind == IR_EXIT_JUMP && exit->hint == IR_HINT_CALL &&
                jit->fast_enabled && host->generation != NULL && !jit->count_exits) {
                push_call_return(jit, s);
            }
        } else if (s->valid == IR_JIT_SLOT_INTERP) {
            if (ir_interp_exec(&jit->interp, &s->own->interp, state, mem, exit) != 0) {
                if (blocks_ran) *blocks_ran = ran;
                return -1;
            }
            jit->stats.interp_executed++;
            ran++;
            link_req = 0;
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

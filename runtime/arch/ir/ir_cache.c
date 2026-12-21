// The interpreter's blocks, kept by guest address (ir_cache.h).

#include "ir_cache.h"

#include <stdlib.h>
#include <string.h>

// A block and what it was made from: allocated when its entry first holds one, and reused for the
// blocks that take the entry's place after it.
typedef struct IrCacheBlock {
    unsigned char *code; // the bytes of each run of block.ranges, one after the other
    uint32_t code_size;
    uint32_t epoch;      // the generation it was made or last used in (IrCache.epoch)
    size_t bytes;        // what it holds, as IrCache.bytes counts it
    IrBlock block;
    IrInterpCode prepared;
} IrCacheBlock;

// An entry is small, so that a table of many costs little where few are used (a process of the
// WebAssembly worker that runs for a moment has one): what a lookup reads, and the block.
struct IrCacheEntry {
    uint64_t pc;         // the block's, when kept
    uint64_t owner;      // who checked it last (IrCacheHost.owner): `generation` and `writable` are its
    uint64_t generation; // the host's, before its code was read last
    IrCacheBlock *held;  // NULL until the entry first holds a block
    uint8_t kept;        // the entry holds the block at pc
    uint8_t writable;    // a store can change its code (IrCacheHost.writable)
    uint8_t recent;      // of the two entries of its set, the one used last
};

int ir_cache_init(IrCache *cache, unsigned bits, size_t budget) {
    memset(cache, 0, sizeof *cache);
    if (bits < 1) bits = 1; // one set of two
    cache->entries = calloc((size_t)1 << bits, sizeof *cache->entries);
    if (!cache->entries) return -1;
    cache->bits = bits;
    cache->budget = budget;
    return 0;
}

static size_t *generation_bytes(IrCache *cache, uint32_t epoch) { return &cache->epoch_bytes[epoch % IR_CACHE_EPOCHS]; }

// The blocks made or last used before generation `before` go, and their entries are as
// ir_cache_init left them.
static void drop_blocks(IrCache *cache, uint32_t before) {
    int dropped = 0;
    for (size_t i = 0; i < (size_t)1 << cache->bits; ++i) {
        IrCacheBlock *held = cache->entries[i].held;
        if (!held || (int32_t)(held->epoch - before) >= 0) continue;
        cache->bytes -= held->bytes;
        *generation_bytes(cache, held->epoch) -= held->bytes;
        ir_interp_code_destroy(&held->prepared);
        ir_block_destroy(&held->block);
        free(held->code);
        free(held);
        memset(&cache->entries[i], 0, sizeof cache->entries[i]);
        dropped = 1;
    }
    if (dropped) ++cache->aged;
}

void ir_cache_destroy(IrCache *cache) {
    if (cache->entries) drop_blocks(cache, cache->epoch + 1);
    free(cache->entries);
    memset(cache, 0, sizeof *cache);
}

// The block's share of IrCache.bytes, as it is now, in the current generation.
static void count(IrCache *cache, IrCacheBlock *h) {
    cache->bytes -= h->bytes;
    *generation_bytes(cache, h->epoch) -= h->bytes;
    h->epoch = cache->epoch;
    h->bytes = sizeof *h + h->code_size + ir_block_bytes(&h->block) + ir_interp_code_bytes(&h->prepared);
    cache->bytes += h->bytes;
    *generation_bytes(cache, h->epoch) += h->bytes;
}

void ir_cache_links(IrInterp *in, const IrCache *cache, uint64_t owner, uint64_t generation, uint64_t mode) {
    IrInterpLinkKey *key = &in->link_key;
    if (key->cache == cache && key->aged == cache->aged && key->owner == owner && key->generation == generation &&
        key->mode == mode)
        return;
    ir_interp_links_clear(in);
    *key = (IrInterpLinkKey){cache, cache->aged, owner, generation, mode};
}

// Before a lift, under a budget (ir_cache.h): a new generation begins when the current one holds
// its share, which costs nothing; past the budget the oldest generations go, one scan of the
// entries each, until the blocks are within it. A generation that would come round again in
// epoch_bytes goes with them, however small.
static void age(IrCache *cache) {
    if (!cache->budget) return;
    if (*generation_bytes(cache, cache->epoch) > cache->budget / IR_CACHE_SHARES) {
        ++cache->epoch;
        if (*generation_bytes(cache, cache->epoch)) drop_blocks(cache, cache->epoch - (IR_CACHE_EPOCHS - 1));
    }
    for (uint32_t old = cache->epoch - (IR_CACHE_EPOCHS - 1); cache->bytes > cache->budget && old != cache->epoch; ++old) {
        if (!*generation_bytes(cache, old)) continue;
        drop_blocks(cache, old + 1);
        ++cache->aged;
    }
}

static int same_code(const IrCacheHost *host, uint64_t pc, const unsigned char *code, size_t len) {
    if (host->same_code) return host->same_code(host->ctx, pc, code, len);
    unsigned char now[512];
    while (len) {
        size_t n = len < sizeof now ? len : sizeof now;
        if (host->read_code(host->ctx, pc, now, n) != n || memcmp(now, code, n)) return 0;
        pc += n, code += n, len -= n;
    }
    return 1;
}

static uint64_t generation(const IrCacheHost *host) {
    return host->generation ? atomic_load_explicit(host->generation, memory_order_acquire) : 0;
}

static int writable(const IrCacheHost *host, const IrBlock *b) {
    if (!host->generation || !host->writable) return 1;
    for (uint32_t r = 0; r < b->nranges; ++r)
        if (b->ranges[r].len && host->writable(host->ctx, b->ranges[r].pc, b->ranges[r].len)) return 1;
    return 0;
}

// Whether the entry's block was made from the code at its addresses as the asker has it now.
static int still_valid(const IrCacheHost *host, IrCacheEntry *e) {
    uint64_t now = generation(host);
    if (e->owner == host->owner && now == e->generation && !e->writable) return 1; // nothing changed it
    const IrBlock *b = &e->held->block;
    const unsigned char *code = e->held->code;
    for (uint32_t r = 0; r < b->nranges; ++r) {
        uint32_t len = b->ranges[r].len;
        if (!same_code(host, b->ranges[r].pc, code, len)) return 0;
        code += len;
    }
    if (now != e->generation || e->owner != host->owner)
        e->writable = (uint8_t)writable(host, b), e->generation = now, e->owner = host->owner;
    return 1;
}

static void use(IrCacheEntry *set, const IrCacheEntry *e) {
    set[0].recent = e == &set[0];
    set[1].recent = e == &set[1];
}

static IrCacheEntry *cache_set(const IrCache *cache, uint64_t pc) {
    size_t index = (size_t)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - cache->bits)) & ~(size_t)1;
    return &cache->entries[index];
}

const IrBlock *ir_cache_readonly(const IrCache *cache, const IrCacheHost *host, uint64_t pc) {
    if (!cache->entries || !host->generation) return NULL;
    const IrCacheEntry *set = cache_set(cache, pc);
    for (unsigned way = 0; way < 2; ++way) {
        const IrCacheEntry *e = &set[way];
        if (e->kept && e->pc == pc && !e->writable && e->owner == host->owner &&
            e->generation == generation(host) && e->held->block.guest == host->guest)
            return &e->held->block;
    }
    return NULL;
}

const IrInterpCode *ir_cache_block(IrCache *cache, const IrCacheHost *host, uint64_t pc) {
    // Two ways a set: two hot blocks whose addresses hash alike (it happens, in a loop of a few
    // hundred blocks among thousands) do not take turns being lifted.
    IrCacheEntry *set = cache_set(cache, pc), *e = NULL;
    for (int way = 0; way < 2 && !e; ++way) {
        if (!set[way].kept || set[way].pc != pc) continue;
        e = &set[way];
        if (still_valid(host, e)) {
            if (!e->recent) use(set, e);
            if (e->held->epoch != cache->epoch) count(cache, e->held); // used: it stays as a new one
            return &e->held->prepared;
        }
        ++cache->changed;
    }
    age(cache);
    if (e && !e->held) e = NULL; // it went with its generation
    if (!e) e = !set[0].kept ? &set[0] : !set[1].kept ? &set[1] : set[0].recent ? &set[1] : &set[0];
    use(set, e);
    ++cache->lifts;
    e->kept = 0;
    if (!e->held) {
        IrCacheBlock *held = calloc(1, sizeof *held);
        if (!held) return NULL;
        ir_block_init(&held->block, host->guest);
        e->held = held;
    }
    IrCacheBlock *h = e->held;
    e->generation = generation(host); // before the code is read
    e->owner = host->owner;
    IrBlock *b = &h->block;
    int failed = host->lift(host->ctx, b, pc) || ir_interp_prepare(&h->prepared, b);
    // Made in place of what the entry held, maybe for another asker whose code at `pc` differs, or
    // in memory a freed block held: a stamp no block of this cache had, so that no link made to one
    // before is followed into this one (IrInterpLink).
    h->prepared.stamp = cache->lifts;
    count(cache, h);
    if (failed) return NULL;
    uint32_t total = 0;
    for (uint32_t r = 0; r < b->nranges; ++r) total += b->ranges[r].len;
    if (total > h->code_size) {
        unsigned char *code = realloc(h->code, total);
        if (!code) return NULL;
        h->code = code, h->code_size = total;
        count(cache, h);
    }
    // A block that ends in a fetch trap runs once and is not kept: the memory after the bytes it
    // covers may become executable while they stay the same (an mprotect of the next page), and
    // the instruction is then whole.
    if (b->term.kind == IR_TERM_TRAP && b->term.trap == IR_TRAP_FETCH) return &h->prepared;
    // The bytes as the block was made from them: one whose bytes cannot be read again runs once
    // and is not kept.
    unsigned char *code = h->code;
    for (uint32_t r = 0; r < b->nranges; ++r) {
        uint32_t len = b->ranges[r].len;
        if (host->read_code(host->ctx, b->ranges[r].pc, code, len) != len) return &h->prepared;
        code += len;
    }
    e->writable = (uint8_t)writable(host, b);
    e->pc = pc;
    e->kept = 1;
    // Kept, it holds what it fills: lifting grew it by doubling, and a cache of thousands of blocks
    // would keep twice what they need (the WebAssembly worker's memory never shrinks).
    ir_block_fit(b);
    ir_interp_code_fit(&h->prepared);
    count(cache, h);
    return &h->prepared;
}

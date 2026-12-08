// The interpreter's blocks, kept by guest address (ir_cache.h).

#include "ir_cache.h"

#include <stdlib.h>
#include <string.h>

// A block and what it was made from: allocated when its entry first holds one, and reused for the
// blocks that take the entry's place after it.
typedef struct IrCacheBlock {
    unsigned char *code; // the bytes of each run of block.ranges, one after the other
    uint32_t code_size;
    IrBlock block;
    IrInterpCode prepared;
} IrCacheBlock;

// An entry is small, so that a table of many costs little where few are used (a process of the
// WebAssembly worker that runs for a moment has one): what a lookup reads, and the block.
struct IrCacheEntry {
    uint64_t pc;         // the block's, when kept
    uint64_t generation; // the host's, before its code was read last
    IrCacheBlock *held;  // NULL until the entry first holds a block
    uint8_t kept;        // the entry holds the block at pc
    uint8_t writable;    // a store can change its code (IrCacheHost.writable)
    uint8_t recent;      // of the two entries of its set, the one used last
};

int ir_cache_init(IrCache *cache, unsigned bits) {
    memset(cache, 0, sizeof *cache);
    if (bits < 1) bits = 1; // one set of two
    cache->entries = calloc((size_t)1 << bits, sizeof *cache->entries);
    if (!cache->entries) return -1;
    cache->bits = bits;
    return 0;
}

void ir_cache_destroy(IrCache *cache) {
    if (cache->entries) {
        for (size_t i = 0; i < (size_t)1 << cache->bits; ++i) {
            IrCacheBlock *held = cache->entries[i].held;
            if (!held) continue;
            ir_interp_code_destroy(&held->prepared);
            ir_block_destroy(&held->block);
            free(held->code);
            free(held);
        }
    }
    free(cache->entries);
    memset(cache, 0, sizeof *cache);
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

// Whether the entry's block was made from the code at its addresses as it is now.
static int still_valid(const IrCacheHost *host, IrCacheEntry *e) {
    uint64_t now = generation(host);
    if (now == e->generation && !e->writable) return 1; // nothing can have changed it
    const IrBlock *b = &e->held->block;
    const unsigned char *code = e->held->code;
    for (uint32_t r = 0; r < b->nranges; ++r) {
        uint32_t len = b->ranges[r].len;
        if (!same_code(host, b->ranges[r].pc, code, len)) return 0;
        code += len;
    }
    if (now != e->generation) e->writable = (uint8_t)writable(host, b), e->generation = now;
    return 1;
}

static void use(IrCacheEntry *set, const IrCacheEntry *e) {
    set[0].recent = e == &set[0];
    set[1].recent = e == &set[1];
}

const IrInterpCode *ir_cache_block(IrCache *cache, const IrCacheHost *host, uint64_t pc) {
    // Two ways a set: two hot blocks whose addresses hash alike (it happens, in a loop of a few
    // hundred blocks among thousands) do not take turns being lifted.
    size_t index = (size_t)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - cache->bits)) & ~(size_t)1;
    IrCacheEntry *set = &cache->entries[index], *e = NULL;
    for (int way = 0; way < 2 && !e; ++way) {
        if (!set[way].kept || set[way].pc != pc) continue;
        e = &set[way];
        if (still_valid(host, e)) {
            if (!e->recent) use(set, e);
            return &e->held->prepared;
        }
        ++cache->changed;
    }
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
    IrBlock *b = &h->block;
    if (host->lift(host->ctx, b, pc) || ir_interp_prepare(&h->prepared, b)) return NULL;
    uint32_t total = 0;
    for (uint32_t r = 0; r < b->nranges; ++r) total += b->ranges[r].len;
    if (total > h->code_size) {
        unsigned char *code = realloc(h->code, total);
        if (!code) return NULL;
        h->code = code, h->code_size = total;
    }
    // The bytes as the block was made from them: a block that ends in a fetch trap covers fewer
    // than it read, and is compared over what it covers; one whose bytes cannot be read again
    // runs once and is not kept.
    unsigned char *code = h->code;
    for (uint32_t r = 0; r < b->nranges; ++r) {
        uint32_t len = b->ranges[r].len;
        if (host->read_code(host->ctx, b->ranges[r].pc, code, len) != len) return &h->prepared;
        code += len;
    }
    e->writable = (uint8_t)writable(host, b);
    e->pc = pc;
    e->kept = 1;
    return &h->prepared;
}

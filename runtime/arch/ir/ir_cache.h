#ifndef ELF_RUNTIME_ARCH_IR_IR_CACHE_H
#define ELF_RUNTIME_ARCH_IR_IR_CACHE_H

// The interpreter's blocks, kept by guest address (refactor/37-ir.md, section 7): what the engines
// that interpret (host/linux/interp_x86_64.c, worker/wasm_x86_64.c) run. A block is kept with
// the guest bytes it was made from (each run of IrBlock.ranges) and runs again only while they
// are the same, so code that is written, unmapped or mapped again is lifted anew without being
// watched. Comparing them is skipped while the mappings have not changed (the host's generation)
// for a block that no store of the guest can reach (IrCacheHost.writable). It knows no guest
// architecture and no host: the engine lifts and reads code (IrCacheHost).

#include "ir.h"
#include "ir_interp.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// What a guest whose code is not coherent with its stores (IrGuest.code_sync_offset) said it
// changed, for every thread of one address space: how many times, and the last IR_CODE_SYNC_LOG
// ranges. Code of memory that can be written is compared with what was translated only once a range
// it overlaps was named since it was last compared (or the log no longer holds the ones since): the
// architecture lets the old instructions run until then. Zeroed to start.
enum { IR_CODE_SYNC_LOG = 32 };
typedef struct IrCodeSync {
    _Atomic uint64_t count;
    struct {
        _Atomic uint64_t seq; // the count that named it, or 0 while it is being written
        _Atomic uint64_t lo, hi;
    } log[IR_CODE_SYNC_LOG];
} IrCodeSync;

// Counts [lo, hi) as named.
static inline void ir_code_sync_note(IrCodeSync *sync, uint64_t lo, uint64_t hi) {
    uint64_t n = atomic_fetch_add_explicit(&sync->count, 1, memory_order_acq_rel) + 1;
    __typeof__(sync->log[0]) *e = &sync->log[n % IR_CODE_SYNC_LOG];
    atomic_store_explicit(&e->seq, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&e->lo, lo, memory_order_relaxed);
    atomic_store_explicit(&e->hi, hi, memory_order_relaxed);
    atomic_store_explicit(&e->seq, n, memory_order_release);
}

// 1 when none of the ranges named after count `since`, up to `now`, overlaps [lo, hi), as far as
// the log can tell; 0 when one does or it cannot.
static inline int ir_code_sync_untouched(const IrCodeSync *sync, uint64_t since, uint64_t now, uint64_t lo,
                                         uint64_t hi) {
    if (now - since > IR_CODE_SYNC_LOG) return 0;
    for (uint64_t n = since + 1; n <= now && n > since; ++n) {
        const __typeof__(sync->log[0]) *e = &sync->log[n % IR_CODE_SYNC_LOG];
        if (atomic_load_explicit(&e->seq, memory_order_acquire) != n) return 0;
        uint64_t elo = atomic_load_explicit(&e->lo, memory_order_relaxed);
        uint64_t ehi = atomic_load_explicit(&e->hi, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&e->seq, memory_order_relaxed) != n) return 0;
        if (elo < hi && lo < ehi) return 0;
    }
    return 1;
}

// The range that count `n` named, if the log still holds it whole: 1, else 0.
static inline int ir_code_sync_range(const IrCodeSync *sync, uint64_t n, uint64_t *lo, uint64_t *hi) {
    const __typeof__(sync->log[0]) *e = &sync->log[n % IR_CODE_SYNC_LOG];
    if (atomic_load_explicit(&e->seq, memory_order_acquire) != n) return 0;
    *lo = atomic_load_explicit(&e->lo, memory_order_relaxed);
    *hi = atomic_load_explicit(&e->hi, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&e->seq, memory_order_relaxed) == n;
}

typedef struct IrCacheHost {
    void *ctx;
    const IrGuest *guest;
    // Up to `max` bytes of executable guest memory at `pc` into `out`: how many there were.
    size_t (*read_code)(void *ctx, uint64_t pc, unsigned char *out, size_t max);
    // Whether the `len` bytes of executable guest memory at `pc` are `code`; NULL: read_code's.
    int (*same_code)(void *ctx, uint64_t pc, const unsigned char *code, size_t len);
    // Lifts the block at `pc` into `b` (reset first): 0, or -1 without memory.
    int (*lift)(void *ctx, IrBlock *b, uint64_t pc);
    // Counts the changes of the guest's mappings: a different value whenever what is mapped, or
    // with what permissions, may have changed since (an munmap, mmap, mprotect, mremap, a write
    // of a debugger). NULL: the code is compared every time.
    const _Atomic uint64_t *generation;
    // Whether a store can change any of the `len` bytes at `pc` without changing the generation:
    // the guest's own (a writable mapping) or through another view of it (a shared mapping).
    int (*writable)(void *ctx, uint64_t pc, size_t len);
    // Who asks, where several share the cache (the processes of one WebAssembly module): the
    // generation and writable are the asker's own, so a block another one checked last is
    // compared with the asker's code once before its generation counts. Never the same number for
    // two askers, as long as the cache lives (not an address, which a later one may have).
    uint64_t owner;
    // Where the guest names the code it changed (IrGuest.code_sync_offset), what its address space
    // was told; NULL: code that can be written is compared before every run.
    IrCodeSync *code_sync;
} IrCacheHost;

typedef struct IrCacheEntry IrCacheEntry;

enum {
    IR_CACHE_SHARES = 4, // a generation ends when it holds this part of the budget (ir_cache_init)
    IR_CACHE_EPOCHS = 8, // the most generations whose blocks are kept
};

typedef struct IrCache {
    IrCacheEntry *entries;
    uint32_t bits;  // 2^bits entries, in sets of two by a hash of the address
    size_t budget;  // about the most bytes its blocks hold (0: no limit)
    size_t bytes;   // what its blocks hold now: the blocks, their code and every array of theirs
    uint32_t epoch; // the current generation
    size_t epoch_bytes[IR_CACHE_EPOCHS]; // what the blocks of each generation hold, by epoch % EPOCHS
    uint64_t lifts, changed; // blocks lifted, and of them where a kept block's code had changed
    uint64_t aged;           // generations that went, the oldest each time
} IrCache;

// A cache of 2^bits entries whose blocks hold about `budget` bytes at most (0: as many as the
// entries take). A block is some kilobytes (its operations, their prepared form), so the entries
// alone would let a process of large programs keep tens of megabytes, which a host whose memory
// never shrinks (WebAssembly) keeps for good. Under a budget the blocks are counted in
// generations, as a translator's sectors (Valgrind's): a block belongs to the one it was lifted or
// last used in, a new one begins when the current one holds a quarter of the budget, and past the
// budget the oldest go. What keeps running is used in each generation, so it stays; what ran a
// while ago goes, and is lifted again if it runs again. A process whose running code needs more
// than the budget lifts it again and again: the budget is the host's to size. 0, or -1 without
// memory.
int ir_cache_init(IrCache *cache, unsigned bits, size_t budget);
void ir_cache_destroy(IrCache *cache);

// The block at `pc`, prepared for ir_interp_exec: the kept one when its code is unchanged, else
// one lifted now. NULL without memory. It stays valid until the next call, whoever makes it.
const IrInterpCode *ir_cache_block(IrCache *cache, const IrCacheHost *host, uint64_t pc);

// Before a thread follows its links (ir_interp_exec_chain) or makes one (ir_interp_link) to a block
// `cache` gave `owner` (IrCacheHost.owner) at `generation` of its mappings, with `mode` anything
// else of the engine's that changes what a block runs as: the links stay only if they were made
// under all of that, `cache` the same and none of its blocks let go of since (IrCache.aged);
// else they go (ir_interp_links_clear). A link leads into memory of the cache it was made with:
// a thread that moves to another cache (a worker's own, in vmia-mt.wasm) or whose cache let blocks
// go never follows one into memory that may have been freed. Every engine that links blocks of a
// cache keys them here, with the cache it took the block from (refactor/37-ir.md, section 7).
void ir_cache_links(IrInterp *in, const IrCache *cache, uint64_t owner, uint64_t generation, uint64_t mode);

// Borrow already checked read-only IR without lifting, evicting or revalidating
// code. The caller must finish reading before the next cache mutation.
const IrBlock *ir_cache_readonly(const IrCache *cache, const IrCacheHost *host, uint64_t pc);

#endif

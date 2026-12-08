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
} IrCacheHost;

typedef struct IrCacheEntry IrCacheEntry;

typedef struct IrCache {
    IrCacheEntry *entries;
    uint32_t bits; // 2^bits entries, in sets of two by a hash of the address
    uint64_t lifts, changed; // blocks lifted, and of them where a kept block's code had changed
} IrCache;

// 0, or -1 without memory.
int ir_cache_init(IrCache *cache, unsigned bits);
void ir_cache_destroy(IrCache *cache);

// The block at `pc`, prepared for ir_interp_exec: the kept one when its code is unchanged, else
// one lifted now. NULL without memory. It stays valid until the next call.
const IrInterpCode *ir_cache_block(IrCache *cache, const IrCacheHost *host, uint64_t pc);

#endif

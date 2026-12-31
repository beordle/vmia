#ifndef ELF_RUNTIME_HOST_WASM_MEMORY_H
#define ELF_RUNTIME_HOST_WASM_MEMORY_H

// Guest memory in a WebAssembly linear memory (refactor/34-wasm.md, section 4):
// built on the shared no-MMU paged address space (host/nommu/paged_space.h),
// supplying a 64 KiB linear-memory chunk pool and table recycler.

#include "host/nommu/paged_space.h"

enum {
    WASM_SPACE_LOW = 0x10000, // the usual vm.mmap_min_addr: chunk 0 is never mapped
    WASM_CHUNK_SHIFT = 16,    // a chunk is a WebAssembly page (refactor/34-wasm.md, section 4.4)
    WASM_CHUNK_BYTES = 1 << WASM_CHUNK_SHIFT,
};
#define WASM_SPACE_BYTES (UINT64_C(1) << 32) // the guest's low 32-bit address window

typedef NommuCodeWatch WasmCodeWatch;
typedef NommuSpace WasmSpace;

// Fresh zeroed pages from WebAssembly linear memory; never returned to the host. First those that the
// embedder made the memory with beyond the module's own, then memory.grow: WebKit writes zeroes over
// what a shared memory grows by, so that all of it takes room at once, and leaves alone what a memory
// is made with. Tables that are mostly never used are only free there.
void *wasm_memory_fresh(size_t bytes);

typedef struct WasmMemoryStats {
    uint64_t total_chunks;   // total 64 KiB chunks carved from linear memory
    uint64_t live_chunks;    // currently held by at least one guest window
    uint64_t free_chunks;    // recycled and available in the chunk free stack
    uint64_t dedup_hits;     // cumulative 64 KiB chunks deduplicated via dedup_ro
    uint64_t dedup_indexed;  // live 64 KiB RO chunks currently indexed in ro_table
    uint64_t table_bytes;    // cumulative bytes carved for GuestPaged tables
    uint64_t untaken_bytes;  // what the memory was made with and wasm_memory_fresh has not given out
} WasmMemoryStats;

void wasm_memory_stats(WasmMemoryStats *out);

// Monotonic counter bumped whenever RO chunk deduplication replaces a live chunk, so MT workers
// refresh their per-thread MRU TLB caches on the next slice.
uint64_t wasm_memory_dedup_gen(void);

// Number of dedup-replaced chunks currently awaiting a safe point in quarantine.
size_t wasm_memory_quarantine_count(void);

// Moves quarantined dedup-replaced chunks into the free chunk pool once no worker thread is inside
// guest code (safe point where mt_active_helpers == 0 on Worker 0).
void wasm_memory_drain_quarantine(void);

int wasm_space_init(WasmSpace *space, size_t page_size);
// How often memory of `space` has moved without a change of its mappings: a chunk made its own
// (GuestPaged.moves), or two of the same bytes made one. A thread that keeps host addresses of the
// space keeps this with them, and drops them when it is another: it only goes up.
static inline uint64_t wasm_space_moves(const WasmSpace *space) {
    return atomic_load_explicit(&space->paged.moves, memory_order_acquire) + wasm_memory_dedup_gen();
}
static inline void wasm_space_enable_64bit(WasmSpace *space) { nommu_space_enable_64bit(space); }
static inline void wasm_space_reset(WasmSpace *space) { nommu_space_reset(space); }
static inline void wasm_space_destroy(WasmSpace *space) { nommu_space_destroy(space); }
static inline MmSpace wasm_space_view(WasmSpace *space) { return nommu_space_view(space); }
static inline int64_t wasm_space_map_stack(WasmSpace *space, uint64_t size) { return nommu_space_map_stack(space, size); }
static inline int64_t wasm_space_reserve(WasmSpace *space, uint64_t size) { return nommu_space_reserve(space, size); }
static inline int wasm_space_find_high_band(const WasmSpace *space, uint64_t guest, uint64_t *base,
                                            const uintptr_t **load, const uintptr_t **store) {
    return nommu_space_find_high_band(space, guest, base, load, store);
}
static inline int wasm_space_high_band_at(const WasmSpace *space, size_t index, uint64_t *base,
                                          const uintptr_t **load, const uintptr_t **store) {
    return nommu_space_high_band_at(space, index, base, load, store);
}

#endif

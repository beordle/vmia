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

// Fresh zeroed pages from WebAssembly linear memory (memory.grow); never returned to the host.
void *wasm_memory_fresh(size_t bytes);

// Goes up whenever a window's read-only chunk is replaced by an equal one, so that threads drop the
// host addresses they kept.
uint64_t wasm_memory_dedup_gen(void);

// Makes the replaced chunks free that no slice reads any more (host/wasm/slices.h). On the first
// worker, between its slices.
void wasm_memory_take_back(void);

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

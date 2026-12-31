#include "host/nommu/linear_memory.h"

enum { WASM_PAGE_BYTES = 65536 };

static _Atomic uint32_t linear_pages;

void *wasm_linear_grow(size_t bytes) {
    size_t pages = bytes / WASM_PAGE_BYTES + (bytes % WASM_PAGE_BYTES != 0);
    size_t old = __builtin_wasm_memory_grow(0, pages);
    if (old == (size_t)-1) return NULL;
    uint32_t now = (uint32_t)(old + pages), seen = atomic_load_explicit(&linear_pages, memory_order_relaxed);
    while (seen < now && !atomic_compare_exchange_weak_explicit(&linear_pages, &seen, now, memory_order_release,
                                                                memory_order_relaxed)) {}
    return (void *)(old * WASM_PAGE_BYTES);
}

const _Atomic uint32_t *wasm_linear_pages(void) { return &linear_pages; }

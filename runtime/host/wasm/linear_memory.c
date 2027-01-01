#include "host/wasm/linear_memory.h"
#include "core/host_sync.h"

enum { WASM_PAGE_BYTES = 65536 };

extern unsigned char __heap_end; // the linker's: the end of the memory the module asks for itself
static size_t made_with;         // the pages beyond that end that the memory was made with
static _Atomic size_t made_used; // of those, how many are given out
_Atomic uint32_t host_wasm_pages; // (host_sync_host.h: whoever takes a lock looks at it)

static size_t own_pages(void) { return ((uintptr_t)&__heap_end + WASM_PAGE_BYTES - 1) / WASM_PAGE_BYTES; }

// Before every other constructor, and before the C library's allocator can grow the memory.
__attribute__((constructor(1))) static void see_what_memory_was_made_with(void) {
    made_with = __builtin_wasm_memory_size(0) - own_pages();
}

void *wasm_linear_fresh(size_t bytes) {
    size_t pages = bytes / WASM_PAGE_BYTES + (bytes % WASM_PAGE_BYTES != 0);
    size_t used = atomic_load_explicit(&made_used, memory_order_relaxed);
    while (pages <= made_with - used)
        if (atomic_compare_exchange_weak_explicit(&made_used, &used, used + pages, memory_order_relaxed,
                                                  memory_order_relaxed))
            return (void *)((own_pages() + used) * WASM_PAGE_BYTES);
    size_t old = __builtin_wasm_memory_grow(0, pages);
    if (old == (size_t)-1) return NULL;
    uint32_t now = (uint32_t)(old + pages), seen = atomic_load_explicit(&host_wasm_pages, memory_order_relaxed);
    while (seen < now && !atomic_compare_exchange_weak_explicit(&host_wasm_pages, &seen, now, memory_order_release,
                                                                memory_order_relaxed)) {}
    return (void *)(old * WASM_PAGE_BYTES);
}

uint64_t wasm_linear_untaken(void) {
    return (uint64_t)(made_with - atomic_load_explicit(&made_used, memory_order_relaxed)) * WASM_PAGE_BYTES;
}

const _Atomic uint32_t *wasm_linear_pages(void) { return &host_wasm_pages; }

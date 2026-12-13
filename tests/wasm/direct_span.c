// A helper may skip the full mapping walk only for a single contiguous,
// already resident span with every requested permission.
#include "worker/wasm_fast_path.h"
#include <assert.h>

static uintptr_t apart(const GuestWindow *window, uint64_t page) {
    (void)window;
    assert(page == 1);
    return 0x30000;
}

int main(void) {
    enum { read = GUEST_WINDOW_PAGE_READ, rw = read | GUEST_WINDOW_PAGE_WRITE };
    uint8_t pages[32] = {0};
    uintptr_t slots[] = {0x10000, 0x50000};
    GuestWindow w = {.size = 131072, .shift = 16, .slot = slots, .pages = pages, .apart = apart};
    GuestMemory mm = {.window = &w};

    pages[0] = pages[1] = GUEST_WINDOW_PAGE_MAPPED | rw;
    assert(wasm_direct_span(&mm, 4095, 4096, rw) == 0x10fff);
    assert(!wasm_direct_span(&mm, 0, 0, read));
    assert(!wasm_direct_span(&mm, 0, 4097, read));
    assert(!wasm_direct_span(&mm, UINT64_MAX, 1, read));
    pages[1] &= ~GUEST_WINDOW_PAGE_WRITE;
    assert(wasm_direct_span(&mm, 4095, 2, read) == 0x10fff);
    assert(!wasm_direct_span(&mm, 4095, 2, rw));
    pages[1] = pages[0] | GUEST_WINDOW_PAGE_COPY;
    assert(!wasm_direct_span(&mm, 4095, 2, rw));
    assert(wasm_direct_span(&mm, 4095, 2, read) == 0x10fff);
    pages[1] = pages[0] | GUEST_WINDOW_PAGE_LAZY;
    assert(!wasm_direct_span(&mm, 4095, 2, read));
    pages[1] = pages[0] | GUEST_WINDOW_PAGE_APART;
    assert(!wasm_direct_span(&mm, 4095, 2, read));
    assert(wasm_direct_span(&mm, 4099, 2, rw) == 0x30003);
    pages[15] = pages[16] = pages[0];
    assert(!wasm_direct_span(&mm, 65535, 2, rw));
    assert(wasm_direct_span(&mm, 65536, 1, rw) == 0x50000);
    return 0;
}

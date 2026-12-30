// The WebAssembly workers' native memset and memcpy (worker/wasm_fast_path.c) take a range for what
// the memory map says it is, also when the map is a tree (core/mm/gap_tree.h), whose flat array of
// regions is not kept.
#include "worker/wasm_fast_path.c" // NOLINT(bugprone-suspicious-include): its static functions are tested

#include "core/mm/gap_tree.h"

#undef NDEBUG
#include <assert.h>

int main(void) {
    static unsigned char memory[3 * 4096];
    const uint64_t at = (uint64_t)(uintptr_t)memory;
    // [0] can be read, [1] and [2] written too; the array left from before says the opposite.
    MmGapNode high = {.region = {.start = {at + 4096}, .size = 2 * 4096, .permissions = GUEST_READ | GUEST_WRITE}, .count = 1};
    MmGapNode low = {.region = {.start = {at}, .size = 4096, .permissions = GUEST_READ}, .right = &high, .next = &high, .count = 2};
    GuestRegion stale[] = {{.start = {at}, .size = 4096, .permissions = GUEST_READ | GUEST_WRITE},
                           {.start = {at + 4096}, .size = 2 * 4096, .permissions = GUEST_READ}};
    GuestMemory mm = {.region_root = &low, .region_count = 2, .regions = stale, .regions_indexed = 1};
    uint64_t result;
    memset(memory, 1, sizeof memory);
    assert(wasm_native_intrinsic_eval(&mm, IR_NATIVE_MEMSET, at + 4096, 7, 5000, 4, NULL, &result) && result == at + 4096);
    assert(memory[4095] == 1 && memory[4096] == 7 && memory[4096 + 4999] == 7 && memory[4096 + 5000] == 1);
    assert(!wasm_native_intrinsic_eval(&mm, IR_NATIVE_MEMSET, at, 7, 16, 4, NULL, &result) && memory[0] == 1);
    assert(wasm_native_intrinsic_eval(&mm, IR_NATIVE_MEMCPY, at + 4096, at, 4096, 4, NULL, &result) && memory[4096] == 1);
    assert(!wasm_native_intrinsic_eval(&mm, IR_NATIVE_MEMCPY, at, at + 4096, 16, 4, NULL, &result));
    return 0;
}

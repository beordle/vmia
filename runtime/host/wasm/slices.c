// The slices of the instance's workers, and what waits for their end (host/wasm/slices.h).

#include "host/wasm/slices.h"

static _Atomic uint32_t slice[MAX_WASM_WORKERS]; // odd while the worker runs a slice
static _Atomic uint32_t loose_calls;             // that run now

void wasm_slice_begin(uint32_t worker) {
    atomic_fetch_add_explicit(&slice[worker % MAX_WASM_WORKERS], 1, memory_order_seq_cst);
    // Before the slice reads any generation: `begin` below sees that it runs, or it sees the change.
    atomic_thread_fence(memory_order_seq_cst);
}

void wasm_slice_end(uint32_t worker) {
    atomic_fetch_add_explicit(&slice[worker % MAX_WASM_WORKERS], 1, memory_order_seq_cst);
}

void wasm_loose_call_begin(void) {
    atomic_fetch_add_explicit(&loose_calls, 1, memory_order_seq_cst);
    atomic_thread_fence(memory_order_seq_cst);
}

void wasm_loose_call_end(void) { atomic_fetch_sub_explicit(&loose_calls, 1, memory_order_seq_cst); }

// `leaving` waits for what runs now.
static void begin(WasmGrace *grace) {
    atomic_thread_fence(memory_order_seq_cst);
    for (int w = 0; w < MAX_WASM_WORKERS; ++w)
        grace->since[w] = atomic_load_explicit(&slice[w], memory_order_seq_cst);
    grace->loose_since = grace->loose && atomic_load_explicit(&loose_calls, memory_order_seq_cst);
}

static int over(WasmGrace *grace) {
    for (int w = 0; w < MAX_WASM_WORKERS; ++w)
        if ((grace->since[w] & 1u) && atomic_load_explicit(&slice[w], memory_order_seq_cst) == grace->since[w])
            return 0;
    if (grace->loose_since && atomic_load_explicit(&loose_calls, memory_order_seq_cst)) return 0;
    grace->loose_since = 0; // there was a moment without any: those of then are over
    return 1;
}

uintptr_t wasm_grace_put(WasmGrace *grace, uintptr_t thing) {
    if (grace->leaving) {
        uintptr_t after = grace->next;
        grace->next = thing;
        return after;
    }
    grace->leaving = thing;
    atomic_store_explicit(&grace->waits, 1, memory_order_relaxed);
    begin(grace);
    return 0;
}

uintptr_t wasm_grace_take(WasmGrace *grace) {
    if (!grace->leaving || !over(grace)) return 0;
    uintptr_t taken = grace->leaving;
    grace->leaving = grace->next;
    grace->next = 0;
    if (grace->leaving) begin(grace);
    else atomic_store_explicit(&grace->waits, 0, memory_order_relaxed);
    return taken;
}

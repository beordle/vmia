#ifndef ELF_RUNTIME_HOST_WASM_SLICES_H
#define ELF_RUNTIME_HOST_WASM_SLICES_H

// What goes when the slices that run now are over (refactor/34-wasm.md, section 4.0.2).
//
// Code of a slice (a thread's turn on one of vmia-mt.wasm's workers) may still use what another worker
// has just replaced: the function slots of a retired image, a jump table, a chunk of guest memory
// exchanged for an equal one. A slice that begins after the replacement does not: it compares a
// generation before it uses what it kept. So what was replaced is let go of once every worker that was
// in a slice then has left that slice. Who replaces changes the generation first and puts the thing
// here after.
//
// In vmia.wasm there is one worker: what it puts in outside a slice may go at once.

#include <stdatomic.h>
#include <stdint.h>

enum { MAX_WASM_WORKERS = 16 }; // the most workers of an instance: Web Workers or Node's worker_threads

// Worker `worker` begins a slice, and it is over.
void wasm_slice_begin(uint32_t worker);
void wasm_slice_end(uint32_t worker);

// The same of a kernel call by a thread that is no worker's: a native wasm guest's own
// (refactor/54-native-wasm-guest.md). They have no numbers: it is only known whether there is one.
void wasm_loose_call_begin(void);
void wasm_loose_call_end(void);

// Things that wait, in two lists: `leaving` goes once the slices that ran when it was begun are over,
// `next`, what came meanwhile, a round after it. The owner's lock guards both, and the owner keeps the
// links: a thing is a nonzero word of the owner's (a pointer, a chunk's number).
typedef struct {
    uintptr_t leaving, next;           // each list's first, 0: empty
    uint32_t since[MAX_WASM_WORKERS];  // the workers' slices when `leaving` was begun
    int loose;                         // set by the owner: a loose call may use such things too
    int loose_since;                   // one ran when `leaving` was begun, and none was seen to be over
    _Atomic int waits;                 // `leaving` is not empty
} WasmGrace;

// Puts `thing` in. What the owner is to link after it: the list's first before, or 0.
uintptr_t wasm_grace_put(WasmGrace *grace, uintptr_t thing);
// A list whose things may go now, which is the caller's from now on; 0 when there is none. Until it
// is 0: the next list may go at once too. Only on the first worker: what that worker does between two
// slices (the display, a snapshot, what the embedder calls) is no slice, and nothing is let go of
// beside it.
uintptr_t wasm_grace_take(WasmGrace *grace);
// Whether anything waits, without the owner's lock.
static inline int wasm_grace_waits(const WasmGrace *grace) {
    return atomic_load_explicit(&grace->waits, memory_order_relaxed);
}

#endif

#ifndef ELF_RUNTIME_HOST_NOMMU_LINEAR_MEMORY_H
#define ELF_RUNTIME_HOST_NOMMU_LINEAR_MEMORY_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// The module's own linear memory, which only grows. Everything of ours that grows it does so here.

// `bytes` of fresh zeroed memory, rounded up to WebAssembly pages, or NULL.
void *wasm_linear_grow(size_t bytes);

// How many pages it has had at least, whichever thread made them: raised before the memory is used.
// JavaScript on another thread cannot tell from its view, which may still be the shorter one
// (embed/js/shared_memory.mjs), and asking the engine interrupts every thread.
const _Atomic uint32_t *wasm_linear_pages(void);

#endif

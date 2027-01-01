#ifndef ELF_RUNTIME_HOST_WASM_LINEAR_MEMORY_H
#define ELF_RUNTIME_HOST_WASM_LINEAR_MEMORY_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// The module's own linear memory, which only grows. Everything of ours that takes pages of it does so here.

// `bytes` of zeroed memory that nothing has touched, rounded up to WebAssembly pages, or NULL; it is
// never returned to the host. First what the embedder made the memory with beyond the module's own,
// then memory.grow: WebKit writes zeroes over what a shared memory grows by, so that all of it takes
// room at once, and leaves alone what a memory is made with. Tables that are mostly never used are
// only free there.
void *wasm_linear_fresh(size_t bytes);

// How much the memory was made with that wasm_linear_fresh has not given out.
uint64_t wasm_linear_untaken(void);

// How many pages it has grown to at least, whichever thread grew it, 0 before: raised before the
// memory is used. JavaScript on another thread cannot tell from its view, which may still be the
// shorter one (embed/js/shared_memory.mjs), and asking the engine interrupts every thread.
const _Atomic uint32_t *wasm_linear_pages(void);

#endif

#ifndef ELF_RUNTIME_HOST_WASM_SWAP_H
#define ELF_RUNTIME_HOST_WASM_SWAP_H

#include "core/host_swap.h"

// The embedder's swap (embed/js/swap.mjs), or NULL when it gave none.
const HostSwap *wasm_swap_host(void);

#endif

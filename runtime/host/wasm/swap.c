// The areas of /dev/vmia-swap (core/host_swap.h), kept by the embedder (embed/js/swap.mjs).
#include "host/wasm/swap.h"

#include <stdint.h>

#define WASM_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))

// Each returns what the HostSwap operation does. 0 from swap_available: there is none.
WASM_IMPORT("swap_available") int32_t vmia_swap_available(void);
WASM_IMPORT("swap_open") int64_t vmia_swap_open(void);
WASM_IMPORT("swap_write") int32_t vmia_swap_write(int64_t area, const void *data, uint32_t size, int64_t offset);
WASM_IMPORT("swap_read") int32_t vmia_swap_read(int64_t area, void *data, uint32_t size, int64_t offset);
WASM_IMPORT("swap_discard") int32_t vmia_swap_discard(int64_t area, int64_t offset, int64_t size);
WASM_IMPORT("swap_close") void vmia_swap_close(int64_t area);

static int64_t swap_open(void *ctx) {
    (void)ctx;
    return vmia_swap_open();
}

static int64_t swap_write(void *ctx, int64_t area, const void *data, size_t size, int64_t offset) {
    (void)ctx;
    return vmia_swap_write(area, data, (uint32_t)size, offset);
}

static int64_t swap_read(void *ctx, int64_t area, void *data, size_t size, int64_t offset) {
    (void)ctx;
    return vmia_swap_read(area, data, (uint32_t)size, offset);
}

static int64_t swap_discard(void *ctx, int64_t area, int64_t offset, int64_t size) {
    (void)ctx;
    return vmia_swap_discard(area, offset, size);
}

static void swap_close(void *ctx, int64_t area) {
    (void)ctx;
    vmia_swap_close(area);
}

const HostSwap *wasm_swap_host(void) {
    static const HostSwap host = {
        .open = swap_open, .write = swap_write, .read = swap_read, .discard = swap_discard, .close = swap_close,
    };
    return vmia_swap_available() ? &host : NULL;
}

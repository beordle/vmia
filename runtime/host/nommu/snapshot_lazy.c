#include "host/nommu/snapshot_lazy.h"

#include "core/linux_errno.h"

#include <stdio.h>
#include <string.h>

static int wasm_import_read(void *context, uint64_t offset, size_t length, void *out) {
    const WasmSnapshotImportSource *src = context;
    if (!src || !src->read_range || offset > src->size || length > src->size - offset)
        return -LINUX_EINVAL;
    return src->read_range(src->ctx, offset, length, out);
}

void wasm_snapshot_source_import_init(SnapshotSource *source, WasmSnapshotImportSource *backing,
                                      uint64_t size,
                                      int (*read_range)(void *ctx, uint64_t offset, size_t length, void *out),
                                      void *ctx) {
    backing->read_range = read_range;
    backing->ctx = ctx;
    backing->size = size;
    source->size = size;
    source->read = wasm_import_read;
    source->context = backing;
}

static int wasm_lazy_arm(void *ctx, uint64_t start, size_t length, int shared) {
    (void)ctx;
    (void)start;
    (void)length;
    (void)shared;
    return 0; // Wasm linear memory has no hardware PROT_NONE; IrMemory intercepts while active.
}

static int wasm_lazy_fill(void *ctx, uint64_t start, size_t length, const void *data,
                          unsigned perms, int shared) {
    (void)perms;
    (void)shared;
    WasmSnapshotLazyHost *host = ctx;
    if (!host || !host->memory) return -LINUX_EINVAL;
    if (guest_memory_own(host->memory, start, length) < 0) return -LINUX_ENOMEM;
    for (size_t done = 0; done < length;) {
        size_t piece = guest_memory_piece(host->memory, start + done, length - done);
        if (!piece) return -LINUX_EFAULT;
        memcpy(guest_memory_data(host->memory, start + done), (const unsigned char *)data + done, piece);
        done += piece;
    }
    return 0;
}

static void wasm_lazy_fatal(void *ctx, uint64_t address, const char *reason) {
    (void)address;
    WasmSnapshotLazyHost *host = ctx;
    host->last_fatal = 1;
    snprintf(host->fatal_message, sizeof(host->fatal_message), "%s", reason ? reason : "lazy restore failed");
    fprintf(stderr, "vmia: %s\n", host->fatal_message);
}

void wasm_snapshot_lazy_host_init(WasmSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops) {
    memset(host, 0, sizeof(*host));
    host->memory = memory;
    memset(ops, 0, sizeof(*ops));
    ops->arm = wasm_lazy_arm;
    ops->fill = wasm_lazy_fill;
    ops->fatal = wasm_lazy_fatal;
}

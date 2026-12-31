#include "host/nommu/snapshot_lazy.h"

#include "core/linux_errno.h"
#include "core/mm/guest_paged.h"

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
    (void)shared;
    WasmSnapshotLazyHost *host = ctx;
    if (host && host->memory && host->memory->paged)
        guest_paged_set_lazy(host->memory->paged, start, length, 1);
    return 0;
}

static void wasm_lazy_unarm(void *ctx, uint64_t start, size_t length, unsigned perms, int shared) {
    (void)perms;
    (void)shared;
    WasmSnapshotLazyHost *host = ctx;
    if (host && host->memory && host->memory->paged)
        guest_paged_set_lazy(host->memory->paged, start, length, 0);
}

static int wasm_lazy_loaded(void *ctx, uint64_t start, size_t length) {
    const WasmSnapshotLazyHost *host = ctx;
    return host->memory && host->memory->paged && guest_paged_loaded(host->memory->paged, start, length);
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
        void *dst = guest_memory_data(host->memory, start + done);
        memcpy(dst, (const unsigned char *)data + done, piece);
        // Mark filled pages dirty in each 64 KiB chunk so COW copy_chunk preserves read-only
        // pages on fork (guest_memory_piece may merge adjacent contiguous chunks).
        if (host->memory->paged && host->memory->paged->host && host->memory->paged->host->dirty) {
            size_t chunk_bytes = (size_t)1u << host->memory->paged->view.shift;
            uintptr_t base = (uintptr_t)dst;
            for (size_t off = 0; off < piece;) {
                uintptr_t at = base + off;
                size_t step = chunk_bytes - (size_t)(at & (chunk_bytes - 1));
                if (step > piece - off) step = piece - off;
                host->memory->paged->host->dirty(host->memory->paged->host->context, at, step);
                off += step;
            }
        }
        done += piece;
    }
    if (host->memory->paged)
        guest_paged_set_lazy(host->memory->paged, start, length, 0);
    return 0;
}

static void wasm_lazy_fatal(void *ctx, uint64_t address, const char *reason) {
    (void)address;
    WasmSnapshotLazyHost *host = ctx;
    host->last_fatal = 1;
    snprintf(host->fatal_message, sizeof(host->fatal_message), "%s", reason ? reason : "lazy restore failed");
    fprintf(stderr, "vmia: %s\n", host->fatal_message);
}

static void wasm_lazy_lock(void *ctx) { kernel_mutex_lock(&((WasmSnapshotLazyHost *)ctx)->lock); }
static void wasm_lazy_unlock(void *ctx) { kernel_mutex_unlock(&((WasmSnapshotLazyHost *)ctx)->lock); }

static void wasm_lazy_wait(void *ctx) {
    WasmSnapshotLazyHost *host = ctx;
    (void)kernel_cond_wait(&host->filled, &host->lock);
}

static void wasm_lazy_wake(void *ctx) { kernel_cond_broadcast(&((WasmSnapshotLazyHost *)ctx)->filled); }

void wasm_snapshot_lazy_host_init(WasmSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops) {
    memset(host, 0, sizeof(*host));
    host->memory = memory;
    kernel_mutex_init(&host->lock);
    kernel_cond_init(&host->filled);
    memset(ops, 0, sizeof(*ops));
    ops->lock = wasm_lazy_lock;
    ops->unlock = wasm_lazy_unlock;
    ops->wait = wasm_lazy_wait;
    ops->wake = wasm_lazy_wake;
    ops->arm = wasm_lazy_arm;
    ops->fill = wasm_lazy_fill;
    ops->unarm = wasm_lazy_unarm;
    ops->loaded = wasm_lazy_loaded;
    ops->fatal = wasm_lazy_fatal;
    ops->lazy_images = 1; // each process has marks of its own, and a page's goes once its bytes are there
}

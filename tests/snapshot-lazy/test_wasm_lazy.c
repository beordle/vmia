// Real wasm32-wasi test module verifying core/snapshot/lazy.c + host/wasm/snapshot_lazy.c
// against live HTTP/1.1 Range + If-Match ETag responses from tests/snapshot-lazy/mini_cos.py.

#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/lazy.h"
#include "host/nommu/snapshot_lazy.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((import_module("vmia_test"), import_name("range_read")))
extern int32_t js_range_read(uint64_t offset, uint32_t length, uint32_t dst_ptr);

__attribute__((import_module("vmia_test"), import_name("inject_503")))
extern int32_t js_inject_503(uint32_t count);

__attribute__((import_module("vmia_test"), import_name("overwrite_remote")))
extern int32_t js_overwrite_remote(void);

static int bridge_range_read(void *ctx, uint64_t offset, size_t length, void *out) {
    (void)ctx;
    return (int)js_range_read(offset, (uint32_t)length, (uint32_t)(uintptr_t)out);
}

static void fill_expected(unsigned char *buf, size_t size) {
    for (size_t i = 0; i < size; ++i) buf[i] = (unsigned char)((i * 131u + 17u) & 0xFFu);
}

#define MUST(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "test_wasm_lazy:%d: FAILED: %s\n", __LINE__, #cond); \
        return 1; \
    } \
} while (0)

__attribute__((export_name("run_wasm_lazy_test")))
int32_t run_wasm_lazy_test(uint32_t total_size, uint32_t chunk_size) {
    size_t total = (size_t)total_size;
    size_t chunk = (size_t)chunk_size;
    MUST(total >= 8 * chunk && total % chunk == 0);

    unsigned char *expected = malloc(total);
    unsigned char *guest_ram = calloc(1, total);
    MUST(expected && guest_ram);
    fill_expected(expected, total);

    // Align guest_base on a 4096-byte boundary inside guest_ram (use total + 4096).
    free(guest_ram);
    unsigned char *raw = calloc(1, total + 4096u);
    MUST(raw != NULL);
    uintptr_t aligned = ((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u;
    unsigned char *ram = (unsigned char *)aligned;

    GuestMemory mem;
    memset(&mem, 0, sizeof(mem));
    mem.page_size = 4096u;
    MUST(mm_record_map(&mem, (uint64_t)aligned, total, GUEST_READ | GUEST_WRITE) == 0);

    WasmSnapshotImportSource isrc;
    SnapshotSource src;
    wasm_snapshot_source_import_init(&src, &isrc, total, bridge_range_read, NULL);

    WasmSnapshotLazyHost whost;
    SnapshotLazyOps ops;
    wasm_snapshot_lazy_host_init(&whost, &mem, &ops);

    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &whost, chunk);
    mem.lazy = &lazy;

    MUST(snapshot_lazy_add(&lazy, (uint64_t)aligned, total, 0, total,
                           SNAPSHOT_LAZY_CODEC_RAW, 0, NULL) == 0);
    MUST(snapshot_lazy_arm_all(&lazy) == 0);

    // 1. Zero payload bytes fetched before any access.
    MUST(lazy.stats.source_bytes == 0);

    // 2. Demand faults on chunk 5 and chunk 1 -> only those 2 chunks fetched over HTTP 206.
    MUST(snapshot_lazy_fault(&lazy, (uint64_t)aligned + 5 * chunk + 1234) == 1);
    MUST(snapshot_lazy_fault(&lazy, (uint64_t)aligned + 1 * chunk + 77) == 1);
    MUST(lazy.stats.fault_fills == 2);
    MUST(lazy.stats.source_bytes == (uint64_t)(2 * chunk));
    MUST(memcmp(ram + 5 * chunk, expected + 5 * chunk, chunk) == 0);
    MUST(memcmp(ram + 1 * chunk, expected + 1 * chunk, chunk) == 0);
    MUST(ram[0] == 0);

    // 3. Inject 2 transient 503 responses on Mini COS -> SnapshotLazy retries and succeeds.
    MUST(js_inject_503(2) == 0);
    MUST(snapshot_lazy_fault(&lazy, (uint64_t)aligned + 7 * chunk + 999) == 1);
    MUST(lazy.stats.retries == 2);
    MUST(lazy.stats.fault_fills == 3);
    MUST(lazy.stats.source_bytes == (uint64_t)(3 * chunk));
    MUST(memcmp(ram + 7 * chunk, expected + 7 * chunk, chunk) == 0);

    // 4. guest_memory_ready on chunk 3 + drain remaining -> full 1 MiB bit-exact.
    MUST(guest_memory_ready(&mem, (uint64_t)aligned + 3 * chunk, chunk) == 0);
    MUST(memcmp(ram + 3 * chunk, expected + 3 * chunk, chunk) == 0);
    MUST(snapshot_lazy_drain(&lazy) == 0);
    MUST(snapshot_lazy_active(&lazy) == 0);
    MUST(memcmp(ram, expected, total) == 0);

    // 5. Overwrite remote object (rotates ETag) -> next Range read gets 412 -> -LINUX_ESTALE.
    MUST(js_overwrite_remote() == 0);
    unsigned char tmp[16];
    MUST(src.read(src.context, 0, sizeof(tmp), tmp) == -LINUX_ESTALE);

    snapshot_lazy_destroy(&lazy);
    guest_regions_dispose(&mem);
    free(raw);
    free(expected);
    return 0;
}

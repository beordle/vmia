#include "engine/wasm_jit/snapshot.h"

#include <stdlib.h>
#include <string.h>

static const uint8_t k_magic[8] = {'V', 'M', 'I', 'A', 'W', 'A', 'S', 'M'};

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

int wasm_jit_snapshot_is_magic(const uint8_t *bytes, size_t len) {
    return bytes && len >= sizeof(k_magic) && memcmp(bytes, k_magic, sizeof(k_magic)) == 0;
}

static int page_is_nonzero(const uint8_t *page) {
    for (size_t i = 0; i < VMIAWASM_PAGE_BYTES; ++i) {
        if (page[i] != 0) return 1;
    }
    return 0;
}

int wasm_jit_snapshot_encode(const uint8_t *raw_wasm, size_t raw_wasm_len, const uint8_t *mem, size_t mem_bytes,
                             uint32_t async_base, uint8_t **out_bytes, size_t *out_len) {
    if (!out_bytes || !out_len || !raw_wasm || raw_wasm_len == 0) return -1;
    if (raw_wasm_len > UINT32_MAX || mem_bytes > (size_t)16384u * VMIAWASM_PAGE_BYTES) return -1;
    if ((mem_bytes % VMIAWASM_PAGE_BYTES) != 0) return -1;
    if (mem_bytes > 0 && !mem) return -1;

    uint32_t num_pages = (uint32_t)(mem_bytes / VMIAWASM_PAGE_BYTES);
    uint32_t nz_count = 0;
    for (uint32_t i = 0; i < num_pages; ++i) {
        if (page_is_nonzero(mem + (size_t)i * VMIAWASM_PAGE_BYTES)) ++nz_count;
    }

    size_t page_entry_size = 4u + VMIAWASM_PAGE_BYTES;
    if (nz_count > (SIZE_MAX - VMIAWASM_HEADER_BYTES - raw_wasm_len) / page_entry_size) return -1;
    size_t total = VMIAWASM_HEADER_BYTES + raw_wasm_len + (size_t)nz_count * page_entry_size;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;

    memcpy(buf, k_magic, sizeof(k_magic));
    wr_u32_le(buf + 8, VMIAWASM_SNAPSHOT_VERSION);
    wr_u32_le(buf + 12, async_base);
    wr_u32_le(buf + 16, (uint32_t)mem_bytes);
    wr_u32_le(buf + 20, (uint32_t)raw_wasm_len);
    wr_u32_le(buf + 24, nz_count);

    size_t at = VMIAWASM_HEADER_BYTES;
    memcpy(buf + at, raw_wasm, raw_wasm_len);
    at += raw_wasm_len;

    for (uint32_t i = 0; i < num_pages; ++i) {
        const uint8_t *pg = mem + (size_t)i * VMIAWASM_PAGE_BYTES;
        if (!page_is_nonzero(pg)) continue;
        wr_u32_le(buf + at, i);
        at += 4;
        memcpy(buf + at, pg, VMIAWASM_PAGE_BYTES);
        at += VMIAWASM_PAGE_BYTES;
    }

    *out_bytes = buf;
    *out_len = total;
    return 0;
}

int wasm_jit_snapshot_decode(const uint8_t *bytes, size_t len, WasmJitSnapshot *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!bytes || len < VMIAWASM_HEADER_BYTES) return -1;
    if (!wasm_jit_snapshot_is_magic(bytes, len)) return -1;

    uint32_t version = rd_u32_le(bytes + 8);
    uint32_t async_base = rd_u32_le(bytes + 12);
    uint32_t mem_bytes = rd_u32_le(bytes + 16);
    uint32_t raw_len = rd_u32_le(bytes + 20);
    uint32_t page_count = rd_u32_le(bytes + 24);

    if (version != VMIAWASM_SNAPSHOT_VERSION) return -1;
    if ((mem_bytes % VMIAWASM_PAGE_BYTES) != 0) return -1;
    uint32_t max_pages = mem_bytes / VMIAWASM_PAGE_BYTES;
    if (max_pages > 16384u) return -1; // 1 GiB cap
    if (raw_len == 0 || page_count > max_pages) return -1;

    size_t page_entry_size = 4u + VMIAWASM_PAGE_BYTES;
    if (raw_len > len - VMIAWASM_HEADER_BYTES) return -1;
    size_t rem = len - VMIAWASM_HEADER_BYTES - raw_len;
    if ((size_t)page_count > rem / page_entry_size) return -1;
    if ((size_t)page_count * page_entry_size != rem) return -1;

    uint8_t *copy = (uint8_t *)malloc(len);
    if (!copy) return -1;
    memcpy(copy, bytes, len);

    WasmJitSnapshotPage *pages = NULL;
    if (page_count > 0) {
        pages = (WasmJitSnapshotPage *)calloc(page_count, sizeof(*pages));
        if (!pages) {
            free(copy);
            return -1;
        }
    }

    size_t at = VMIAWASM_HEADER_BYTES + raw_len;
    for (uint32_t i = 0; i < page_count; ++i) {
        uint32_t idx = rd_u32_le(copy + at);
        at += 4;
        if (idx >= max_pages) {
            free(pages);
            free(copy);
            return -1;
        }
        pages[i].page_idx = idx;
        pages[i].data = copy + at;
        at += VMIAWASM_PAGE_BYTES;
    }

    out->backing = copy;
    out->backing_len = len;
    out->version = version;
    out->async_base = async_base;
    out->mem_bytes = mem_bytes;
    out->raw_wasm = copy + VMIAWASM_HEADER_BYTES;
    out->raw_wasm_len = raw_len;
    out->pages = pages;
    out->page_count = page_count;
    return 0;
}

void wasm_jit_snapshot_destroy(WasmJitSnapshot *snap) {
    if (!snap) return;
    free(snap->pages);
    free(snap->backing);
    memset(snap, 0, sizeof(*snap));
}

int wasm_jit_snapshot_apply_mem(const WasmJitSnapshot *snap, WasmJitInstance *inst) {
    if (!snap || !inst) return -1;
    if (snap->mem_bytes == 0) return 0;
    if (inst->mem_size < snap->mem_bytes) {
        uint32_t cur_pages = (uint32_t)(inst->mem_size / VMIAWASM_PAGE_BYTES);
        uint32_t need_pages = snap->mem_bytes / VMIAWASM_PAGE_BYTES;
        if (wasm_jit_memory_grow(inst, need_pages - cur_pages) == UINT32_MAX) return -1;
    }
    memset(inst->mem, 0, (size_t)inst->mem_size);
    for (uint32_t i = 0; i < snap->page_count; ++i) {
        size_t off = (size_t)snap->pages[i].page_idx * VMIAWASM_PAGE_BYTES;
        if (off + VMIAWASM_PAGE_BYTES > inst->mem_size) return -1;
        memcpy(inst->mem + off, snap->pages[i].data, VMIAWASM_PAGE_BYTES);
    }
    return 0;
}

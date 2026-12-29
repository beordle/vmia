// Shared translations kept for later instances (engine/shadow/share_cache.h).

#include "share_cache.h"

#include <stdlib.h>
#include <string.h>

// The code of bank `i` that a file holds, when the bank handed out `handed` bytes (its header's
// included).
static uint64_t bank_code_bytes(uint32_t handed) {
    return handed > SHADOW_SHARED_HEADER_BYTES ? handed - SHADOW_SHARED_HEADER_BYTES : 0;
}

static unsigned char *bank_code(const ShadowCacheBanks *banks, size_t i) {
    return banks->code + i * SHADOW_SHARED_BANK_BYTES + SHADOW_SHARED_HEADER_BYTES;
}

// The cells banks hand out from their end hold an empty block header's address in the template, as
// the engine fills them (x86_64.c, share_reserve_locked): a process finds them so wherever a block's
// code leads it.
static void fill_cells(const ShadowCacheBanks *banks, const ShadowShareArea *area) {
    for (size_t i = 0; banks->cells && i < banks->count; ++i) {
        uint64_t cells = area->banks[i].cells;
        uintptr_t bank = banks->base + i * SHADOW_SHARED_BANK_BYTES;
        const uintptr_t empty = bank + banks->empty_cell;
        unsigned char *template = banks->cells + (bank + SHADOW_SHARED_BANK_BYTES - cells - banks->base);
        for (uint64_t at = 0; at < cells; at += sizeof(empty)) memcpy(template + at, &empty, sizeof(empty));
    }
}

enum { SHADOW_CACHE_PAGE = 4096 };

static uint64_t page_up(uint64_t n) {
    return (n + SHADOW_CACHE_PAGE - 1u) & ~(uint64_t)(SHADOW_CACHE_PAGE - 1u);
}

static int skip_pad(ShadowCacheRead read, void *context, uint64_t pad) {
    unsigned char sink[256];
    while (pad) {
        size_t chunk = pad < sizeof(sink) ? (size_t)pad : sizeof(sink);
        if (read(context, sink, chunk)) return -1;
        pad -= chunk;
    }
    return 0;
}

static int write_pad(ShadowCacheWrite write, void *context, uint64_t pad) {
    static const unsigned char zeros[256];
    while (pad) {
        size_t chunk = pad < sizeof(zeros) ? (size_t)pad : sizeof(zeros);
        if (write(context, zeros, chunk)) return -1;
        pad -= chunk;
    }
    return 0;
}

long shadow_cache_load(const ShadowCacheBanks *banks, ShadowCacheRead read, void *context, uint64_t file_size) {
    ShadowCacheHeader header;
    if (file_size < sizeof(header) || read(context, &header, sizeof(header))) return -1;
    uint64_t expected_base = banks->position_independent ? 0 : (uint64_t)banks->base;
    if (header.magic != SHADOW_CACHE_MAGIC || header.format != SHADOW_CACHE_FORMAT || header.bank_count != banks->count ||
        header.base != expected_base || memcmp(header.build, banks->build, sizeof(header.build)) ||
        header.area_bytes != sizeof(ShadowShareArea) || header.entry_bytes != sizeof(ShadowShareEntry) ||
        header.region_bytes != sizeof(ShadowShareRegionKey) || header.total_bytes != file_size ||
        header.bank_count > SHADOW_SHARED_MAX_BANKS)
        return -1;
    uint64_t index_end = sizeof(header) + header.index_bytes;
    uint64_t total = page_up(index_end);
    for (uint32_t i = 0; i < header.bank_count; ++i) {
        if (header.code_bytes[i] > banks->layout.code_end - SHADOW_SHARED_HEADER_BYTES) return -1;
        total += page_up(header.code_bytes[i]);
    }
    if (total != file_size || header.index_bytes > sizeof(ShadowShareArea)) return -1;
    unsigned char *index = malloc(header.index_bytes ? header.index_bytes : 1);
    if (!index) return -1;
    ShadowShareArea *area = banks->area;
    long entries = -1;
    if (!read(context, index, header.index_bytes) &&
        !skip_pad(read, context, page_up(index_end) - index_end) &&
        !shadow_share_import(area, index, header.index_bytes, header.bank_count, &banks->layout)) {
        entries = area->entry_count;
        uint64_t offset = page_up(index_end);
        // What each bank handed out is what the file holds of it.
        for (uint32_t i = 0; i < header.bank_count && entries >= 0; ++i) {
            uint64_t len = header.code_bytes[i];
            if (bank_code_bytes(area->banks[i].code) != len) {
                entries = -1;
                break;
            }
            size_t mapped = (size_t)(len & ~(uint64_t)(SHADOW_CACHE_PAGE - 1u));
            int did_map = 0;
            if (mapped > 0 && banks->map_bank) {
                int mr = banks->map_bank(context, i, offset, mapped);
                if (mr < 0) {
                    entries = -1;
                    break;
                }
                did_map = (mr == 0);
            }
            size_t rem = did_map ? (size_t)(len - mapped) : (size_t)len;
            unsigned char *dst = bank_code(banks, i) + (did_map ? mapped : 0);
            if ((rem && read(context, dst, rem)) || skip_pad(read, context, page_up(len) - len))
                entries = -1;
            offset += page_up(len);
        }
    }
    free(index);
    if (entries < 0) {
        memset(area, 0, sizeof(*area));
        return -1;
    }
    area->loaded_entries = (uint32_t)entries;
    area->adopted_loaded = 0;
    fill_cells(banks, area);
    return entries;
}

ShadowCacheSaved shadow_cache_save(const ShadowCacheBanks *banks, long loaded, uint64_t limit, ShadowCacheWrite write,
                             void *context) {
    ShadowShareArea *area = banks->area;
    ShadowCacheSaved result = SHADOW_CACHE_UNCHANGED;
    unsigned char *index = NULL;
    banks->lock();
    if (area->format != SHADOW_SHARE_FORMAT || area->base != banks->base || area->bank_count != banks->count ||
        (long)area->entry_count < loaded + SHADOW_CACHE_GROWTH + loaded / 16)
        goto done;
    ShadowCacheHeader header = {.magic = SHADOW_CACHE_MAGIC, .format = SHADOW_CACHE_FORMAT, .bank_count = area->bank_count,
                             .base = banks->position_independent ? 0 : (uint64_t)banks->base, .area_bytes = sizeof(ShadowShareArea),
                             .entry_bytes = sizeof(ShadowShareEntry), .region_bytes = sizeof(ShadowShareRegionKey)};
    memcpy(header.build, banks->build, sizeof(header.build));
    uint64_t code = 0, padded_code = 0;
    for (uint32_t i = 0; i < area->bank_count; ++i) {
        uint64_t cb = bank_code_bytes(area->banks[i].code);
        header.code_bytes[i] = cb;
        code += cb;
        padded_code += page_up(cb);
    }
    // Explicit byte budget (limit) is always enforced.
    if (code > limit) {
        result = SHADOW_CACHE_TOO_LARGE;
        goto done;
    }
    // Bank-capacity watermark (refactor/30-persistent-translations.md section 4.5):
    // - On a warm run whose loaded translations saw low reuse (e.g. ASLR changing library load
    //   addresses), enforce the strict capacity/2 cap and drop the stale file so it cannot crowd
    //   out fresh translations in later runs.
    // - On a cold run or a high-hit deterministic run (e.g. fixed-address dyld_shared_cache),
    //   allow up to 3/4 of bank capacity; if a high-hit session grows beyond that watermark,
    //   keep the existing warm cache file intact (SHADOW_CACHE_UNCHANGED) instead of deleting it.
    uint64_t capacity = (uint64_t)area->bank_count * bank_code_bytes(banks->layout.code_end);
    uint32_t adopted = __atomic_load_n(&area->adopted_loaded, __ATOMIC_RELAXED);
    int high_hit = loaded > 0 && adopted >= (uint32_t)(loaded / 16) + 1u;
    uint64_t watermark = (loaded == 0 || high_hit) ? (capacity * 3) / 4 : capacity / 2;
    if (code > watermark) {
        result = high_hit ? SHADOW_CACHE_UNCHANGED : SHADOW_CACHE_TOO_LARGE;
        goto done;
    }
    header.index_bytes = shadow_share_export(area, NULL, 0);
    uint64_t index_end = sizeof(header) + header.index_bytes;
    header.total_bytes = page_up(index_end) + padded_code;
    result = SHADOW_CACHE_FAILED;
    if (!(index = malloc(header.index_bytes)) || shadow_share_export(area, index, header.index_bytes) != header.index_bytes ||
        write(context, &header, sizeof(header)) || write(context, index, header.index_bytes) ||
        write_pad(write, context, page_up(index_end) - index_end))
        goto done;
    for (uint32_t i = 0; i < area->bank_count; ++i) {
        uint64_t cb = header.code_bytes[i];
        if ((cb && write(context, bank_code(banks, i), (size_t)cb)) || write_pad(write, context, page_up(cb) - cb))
            goto done;
    }
    result = SHADOW_CACHE_SAVED;
done:
    banks->unlock();
    free(index);
    return result;
}

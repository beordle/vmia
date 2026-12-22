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
    uint64_t total = sizeof(header) + header.index_bytes;
    for (uint32_t i = 0; i < header.bank_count; ++i) {
        if (header.code_bytes[i] > banks->layout.code_end - SHADOW_SHARED_HEADER_BYTES) return -1;
        total += header.code_bytes[i];
    }
    if (total != file_size || header.index_bytes > sizeof(ShadowShareArea)) return -1;
    unsigned char *index = malloc(header.index_bytes ? header.index_bytes : 1);
    if (!index) return -1;
    ShadowShareArea *area = banks->area;
    long entries = -1;
    if (!read(context, index, header.index_bytes) &&
        !shadow_share_import(area, index, header.index_bytes, header.bank_count, &banks->layout)) {
        entries = area->entry_count;
        // What each bank handed out is what the file holds of it.
        for (uint32_t i = 0; i < header.bank_count && entries >= 0; ++i)
            if (bank_code_bytes(area->banks[i].code) != header.code_bytes[i] ||
                read(context, bank_code(banks, i), header.code_bytes[i]))
                entries = -1;
    }
    free(index);
    if (entries < 0) {
        memset(area, 0, sizeof(*area));
        return -1;
    }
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
    uint64_t code = 0;
    for (uint32_t i = 0; i < area->bank_count; ++i) code += header.code_bytes[i] = bank_code_bytes(area->banks[i].code);
    // A file the next instance loads takes that much of its banks before it runs: more than half of
    // them would leave it less room for what it translates anew than the file takes (code of a region
    // at other addresses next time, refactor/30-persistent-translations.md section 4.5), and a full
    // area sends every process back to translating for itself.
    uint64_t capacity = (uint64_t)area->bank_count * bank_code_bytes(banks->layout.code_end);
    if (code > limit || code > capacity / 2) {
        result = SHADOW_CACHE_TOO_LARGE;
        goto done;
    }
    header.index_bytes = shadow_share_export(area, NULL, 0);
    header.total_bytes = sizeof(header) + header.index_bytes + code;
    result = SHADOW_CACHE_FAILED;
    if (!(index = malloc(header.index_bytes)) || shadow_share_export(area, index, header.index_bytes) != header.index_bytes ||
        write(context, &header, sizeof(header)) || write(context, index, header.index_bytes))
        goto done;
    for (uint32_t i = 0; i < area->bank_count; ++i)
        if (write(context, bank_code(banks, i), header.code_bytes[i])) goto done;
    result = SHADOW_CACHE_SAVED;
done:
    banks->unlock();
    free(index);
    return result;
}

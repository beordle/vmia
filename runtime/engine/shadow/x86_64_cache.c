// Shared translations kept for later instances (engine/shadow/x86_64_cache.h).

#include "x86_64_cache.h"
#include "x86_64_internal.h"
#include "x86_64_share.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t magic;
    uint32_t format, bank_count;
    uint64_t base;
    uint64_t build[4];
    // The sizes of what X86ShareArea, X86ShareEntry and X86ShareRegionKey are in the build that wrote it:
    // a build's identity changes with them anyway, this only makes a mistake there loud.
    uint32_t area_bytes, entry_bytes, region_bytes, reserved;
    uint64_t index_bytes;
    uint64_t code_bytes[X86_SHARED_MAX_BANKS]; // each bank's, from its header's end
    uint64_t total_bytes;
} X86CacheHeader;

// The code of bank `i` that a file holds, when the bank handed out `handed` bytes (its header's
// included).
static uint64_t bank_code_bytes(uint32_t handed) {
    return handed > X86_SHARED_HEADER_BYTES ? handed - X86_SHARED_HEADER_BYTES : 0;
}

static unsigned char *bank_code(const X86CacheBanks *banks, size_t i) {
    return banks->code + i * X86_SHARED_BANK_BYTES + X86_SHARED_HEADER_BYTES;
}

// The cells banks hand out from their end hold an empty block header's address in the template, as
// share_reserve_locked fills them: a process finds them so wherever a block's code leads it.
static void fill_cells(const X86CacheBanks *banks, const X86ShareArea *area) {
    for (size_t i = 0; i < banks->count; ++i) {
        uint64_t cells = area->banks[i].cells;
        uintptr_t bank = banks->base + i * X86_SHARED_BANK_BYTES;
        const uintptr_t empty = bank + X86_BANK_EMPTY_HEADER;
        unsigned char *template = banks->cells + (bank + X86_SHARED_BANK_BYTES - cells - banks->base);
        for (uint64_t at = 0; at < cells; at += sizeof(empty)) memcpy(template + at, &empty, sizeof(empty));
    }
}

long x86_cache_load(const X86CacheBanks *banks, X86CacheRead read, void *context, uint64_t file_size) {
    _Static_assert((size_t)X86_BANK_BYTES == (size_t)X86_SHARED_BANK_BYTES, "a shared bank is a bank");
    X86CacheHeader header;
    if (file_size < sizeof(header) || read(context, &header, sizeof(header))) return -1;
    if (header.magic != X86_CACHE_MAGIC || header.format != X86_CACHE_FORMAT || header.bank_count != banks->count ||
        header.base != banks->base || memcmp(header.build, banks->build, sizeof(header.build)) ||
        header.area_bytes != sizeof(X86ShareArea) || header.entry_bytes != sizeof(X86ShareEntry) ||
        header.region_bytes != sizeof(X86ShareRegionKey) || header.total_bytes != file_size ||
        header.bank_count > X86_SHARED_MAX_BANKS)
        return -1;
    uint64_t total = sizeof(header) + header.index_bytes;
    for (uint32_t i = 0; i < header.bank_count; ++i) {
        if (header.code_bytes[i] > X86_SHARED_CODE_END - X86_SHARED_HEADER_BYTES) return -1;
        total += header.code_bytes[i];
    }
    if (total != file_size || header.index_bytes > sizeof(X86ShareArea)) return -1;
    unsigned char *index = malloc(header.index_bytes ? header.index_bytes : 1);
    if (!index) return -1;
    X86ShareArea *area = banks->area;
    long entries = -1;
    if (!read(context, index, header.index_bytes) && !x86_share_import(area, index, header.index_bytes, header.bank_count)) {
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

X86CacheSaved x86_cache_save(const X86CacheBanks *banks, long loaded, uint64_t limit, X86CacheWrite write,
                             void *context) {
    X86ShareArea *area = banks->area;
    X86CacheSaved result = X86_CACHE_UNCHANGED;
    unsigned char *index = NULL;
    banks->lock();
    if (area->format != X86_SHARE_FORMAT || area->base != banks->base || area->bank_count != banks->count ||
        area->full || (long)area->entry_count < loaded + X86_CACHE_GROWTH + loaded / 16)
        goto done;
    X86CacheHeader header = {.magic = X86_CACHE_MAGIC, .format = X86_CACHE_FORMAT, .bank_count = area->bank_count,
                             .base = banks->base, .area_bytes = sizeof(X86ShareArea),
                             .entry_bytes = sizeof(X86ShareEntry), .region_bytes = sizeof(X86ShareRegionKey)};
    memcpy(header.build, banks->build, sizeof(header.build));
    uint64_t code = 0;
    for (uint32_t i = 0; i < area->bank_count; ++i) code += header.code_bytes[i] = bank_code_bytes(area->banks[i].code);
    if (code > limit) {
        result = X86_CACHE_TOO_LARGE;
        goto done;
    }
    header.index_bytes = x86_share_export(area, NULL, 0);
    header.total_bytes = sizeof(header) + header.index_bytes + code;
    result = X86_CACHE_FAILED;
    if (!(index = malloc(header.index_bytes)) || x86_share_export(area, index, header.index_bytes) != header.index_bytes ||
        write(context, &header, sizeof(header)) || write(context, index, header.index_bytes))
        goto done;
    for (uint32_t i = 0; i < area->bank_count; ++i)
        if (write(context, bank_code(banks, i), header.code_bytes[i])) goto done;
    result = X86_CACHE_SAVED;
done:
    banks->unlock();
    free(index);
    return result;
}

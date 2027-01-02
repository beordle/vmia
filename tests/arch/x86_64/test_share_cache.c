// The instance's index of shared translations kept for later instances
// (runtime/engine/shadow/share_cache.h, share.h: shadow_share_export and shadow_share_import), as the
// x86-64 engine lays its shared banks out:
// what a file holds comes back as it was, the regions that are the instance's own stay behind, and a
// file of another build, other banks or cut short is not taken.

#include "check.h"

#include "engine/shadow/share_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BANKS = 1 };
static const uintptr_t BASE = UINT64_C(0x500000000000);
// The x86-64 engine's layout of a shared bank (engine/shadow/x86_64.h): its cells, the last 8 MiB,
// after a gap of 128 KiB; the empty block header the template's cells hold the address of.
enum { CELL_BYTES = 8 << 20, CODE_END = SHADOW_SHARED_BANK_BYTES - CELL_BYTES - (128 << 10), EMPTY_HEADER = 0x78 };

typedef struct {
    unsigned char *bytes;
    size_t size, at, cap;
} Buffer;

static int buffer_write(void *context, const void *from, size_t size) {
    Buffer *b = context;
    if (b->size + size > b->cap) {
        size_t cap = (b->size + size) * 2;
        unsigned char *bytes = realloc(b->bytes, cap);
        if (!bytes) return -1;
        b->bytes = bytes;
        b->cap = cap;
    }
    memcpy(b->bytes + b->size, from, size);
    b->size += size;
    return 0;
}

static int buffer_read(void *context, void *to, size_t size) {
    Buffer *b = context;
    if (b->at + size > b->size) return -1;
    memcpy(to, b->bytes + b->at, size);
    b->at += size;
    return 0;
}

static void no_lock(void) {}

static ShadowCacheBanks make_banks(void) {
    return (ShadowCacheBanks){
        .base = BASE, .count = BANKS, .layout = {.code_end = CODE_END, .cell_bytes = CELL_BYTES},
        .empty_cell = EMPTY_HEADER,
        .code = calloc(BANKS, SHADOW_SHARED_BANK_BYTES), .cells = calloc(BANKS, SHADOW_SHARED_BANK_BYTES),
        .area = calloc(1, sizeof(ShadowShareArea)), .lock = no_lock, .unlock = no_lock, .build = {1, 2, 3, 4},
    };
}

static void free_banks(ShadowCacheBanks *banks) {
    free(banks->code);
    free(banks->cells);
    free(banks->area);
}

static long load_file(ShadowCacheBanks *banks, Buffer *file) {
    file->at = 0;
    return shadow_cache_load(banks, buffer_read, file, file->size);
}

int main(void) {
    ShadowCacheBanks old = make_banks();
    ShadowShareArea *area = old.area;
    CHECK_EQ(shadow_share_attach(area, BASE, BANKS, 77), 0);
    ShadowShareFingerprint print = {.format = SHADOW_SHARE_FORMAT, .translator_id = SHADOW_SHARE_X86_64, .version = 1};
    uint32_t fingerprint = shadow_share_fingerprint(area, &print);
    CHECK_EQ(fingerprint, 1);
    // A host file's region, which later instances may take, and an image of a tmpfs file, which they
    // may not.
    ShadowShareRegionKey kept = {.kind = SHADOW_SHARE_FILE, .flags = SHADOW_SHARE_PERSISTENT, .identity = {8, 9, 4096, 1, 2, 3, 4},
                              .origin = 0x7f0000000000, .start = 0x7f0000001000, .end = 0x7f0000003000};
    ShadowShareRegionKey own = {.kind = SHADOW_SHARE_IMAGE, .identity = {5, 6}, .origin = 0x400000, .start = 0x401000,
                             .end = 0x402000};
    uint32_t kept_region = shadow_share_add_region(area, &own) ? shadow_share_add_region(area, &kept) : 0;
    CHECK_EQ(kept_region, 2);
    uint32_t code_at = SHADOW_SHARED_HEADER_BYTES;
    const uint64_t rips[3] = {0x7f0000001000, 0x7f0000001010, 0x7f0000002ff0};
    for (unsigned i = 0; i < 3; ++i) {
        ShadowShareEntry entry = {.region = kept_region, .fingerprint = fingerprint, .code = code_at + 100 * i,
                               .code_bytes = 100, .guest_bytes = 16};
        CHECK(shadow_share_publish(area, rips[i], &entry) != NULL);
        memset(old.code + entry.code, 0xa0 + (int)i, 100);
    }
    ShadowShareEntry other = {.region = 1, .fingerprint = fingerprint, .code = code_at + 300, .code_bytes = 50,
                           .guest_bytes = 8};
    CHECK(shadow_share_publish(area, 0x401000, &other) != NULL);
    area->banks[0].code = code_at + 4096;
    area->banks[0].cells = 4096;

    Buffer file = {0};
    // Four entries: too few to be worth a file (SHADOW_CACHE_GROWTH).
    CHECK(!shadow_cache_outgrown(&old, 0, 0));
    for (unsigned i = 0; i < SHADOW_CACHE_GROWTH; ++i) {
        ShadowShareEntry entry = {.region = kept_region, .fingerprint = fingerprint, .code = code_at + 400 + 40 * i,
                               .code_bytes = 40, .guest_bytes = 16};
        CHECK(shadow_share_publish(area, 0x7f0000001100 + 16 * i, &entry) != NULL);
    }
    // Not grown enough beyond what a file held.
    CHECK(shadow_cache_outgrown(&old, 0, 0));
    CHECK(!shadow_cache_outgrown(&old, 5, 0));
    // Or changed enough of what the file held: a megabyte, and a thirty-second of all the code.
    CHECK(!shadow_cache_outgrown(&old, 5, SHADOW_CACHE_CHANGED - 1));
    CHECK(shadow_cache_outgrown(&old, 5, SHADOW_CACHE_CHANGED));
    area->banks[0].code = CODE_END;
    CHECK(!shadow_cache_outgrown(&old, 5, SHADOW_CACHE_CHANGED));
    CHECK(shadow_cache_outgrown(&old, 5, 2 * SHADOW_CACHE_CHANGED));
    area->banks[0].code = code_at + 4096;
    // Banks of others are nobody's to keep.
    ShadowCacheBanks elsewhere = old;
    elsewhere.base += SHADOW_SHARED_BANK_BYTES;
    CHECK(!shadow_cache_outgrown(&elsewhere, 0, UINT64_MAX));
    CHECK_EQ(shadow_cache_save(&elsewhere, UINT64_MAX, buffer_write, &file), SHADOW_CACHE_FAILED);
    CHECK_EQ(file.size, 0);
    CHECK_EQ(shadow_cache_save(&old, 4095, buffer_write, &file), SHADOW_CACHE_TOO_LARGE);
    // More than half of what the banks could hold: the next instance would start with them that full.
    ShadowCacheBanks cramped = old;
    cramped.layout.code_end = SHADOW_SHARED_HEADER_BYTES + 4096;
    CHECK_EQ(shadow_cache_save(&cramped, UINT64_MAX, buffer_write, &file), SHADOW_CACHE_TOO_LARGE);
    CHECK_EQ(shadow_cache_save(&old, UINT64_MAX, buffer_write, &file), SHADOW_CACHE_SAVED);

    // Back in a new instance's banks: the host file's blocks, their code where it was, and what each
    // bank handed out; not the image's.
    ShadowCacheBanks fresh = make_banks();
    CHECK_EQ(load_file(&fresh, &file), 3 + SHADOW_CACHE_GROWTH);
    ShadowShareArea *again = fresh.area;
    CHECK_EQ(again->region_count, 1);
    uint32_t region = shadow_share_find_region(again, &kept);
    CHECK_EQ(region, 1);
    CHECK_EQ(shadow_share_find_region(again, &own), 0);
    for (unsigned i = 0; i < 3; ++i) {
        const ShadowShareEntry *entry = shadow_share_find(again, region, rips[i], fingerprint, NULL);
        CHECK(entry != NULL);
        if (!entry) continue;
        CHECK_EQ(entry->code, code_at + 100 * i);
        CHECK_EQ(shadow_share_rip(again, entry), rips[i]);
        CHECK(shadow_share_entry_at(again, entry->code + 50, 4096) == entry);
        CHECK_EQ(fresh.code[entry->code + 99], 0xa0 + i);
    }
    CHECK_EQ(again->banks[0].code, code_at + 4096);
    CHECK_EQ(again->banks[0].cells, 4096);
    CHECK_EQ(again->format, 0); // the instance's first process attaches as before
    CHECK_EQ(shadow_share_attach(again, BASE, BANKS, 99), 0);
    uint64_t cell;
    memcpy(&cell, fresh.cells + SHADOW_SHARED_BANK_BYTES - 8, 8);
    CHECK_EQ(cell, BASE + EMPTY_HEADER);
    memcpy(&cell, fresh.cells + SHADOW_SHARED_BANK_BYTES - 4096 - 8, 8);
    CHECK_EQ(cell, 0);

    // Not taken, and the area left empty: another build, other banks, a file cut short.
    ShadowCacheBanks other_build = make_banks();
    other_build.build[3] = 5;
    CHECK_EQ(load_file(&other_build, &file), -1);
    CHECK_EQ(((ShadowShareArea *)other_build.area)->entry_count, 0);
    ShadowCacheBanks moved = make_banks();
    moved.base += SHADOW_SHARED_BANK_BYTES;
    CHECK_EQ(load_file(&moved, &file), -1);
    ShadowCacheBanks cut = make_banks();
    --file.size;
    CHECK_EQ(load_file(&cut, &file), -1);
    ++file.size;
    // A file whose index says more code than it holds.
    ShadowCacheBanks lying = make_banks();
    ShadowCacheHeader header;
    memcpy(&header, file.bytes, sizeof(header));
    ShadowShareCounts counts;
    memcpy(&counts, file.bytes + sizeof(header), sizeof(counts));
    counts.banks[0].code += 4096;
    memcpy(file.bytes + sizeof(header), &counts, sizeof(counts));
    CHECK_EQ(load_file(&lying, &file), -1);
    CHECK_EQ(((ShadowShareArea *)lying.area)->region_count, 0);

    // Hit-rate-aware bank watermark:
    // - Low-hit warm cache (ASLR): code > capacity/2 is dropped (SHADOW_CACHE_TOO_LARGE).
    // - High-hit warm cache: code <= 3/4 capacity saves; code > 3/4 capacity preserves the
    //   existing warm cache (SHADOW_CACHE_UNCHANGED) instead of deleting it.
    ShadowCacheBanks warm = old;
    ShadowShareArea *warm_area = warm.area;
    warm.layout.code_end = SHADOW_SHARED_HEADER_BYTES + 6144; // capacity=6144, half=3072, 3/4=4608, code=4096
    warm_area->loaded_entries = 1;
    warm_area->adopted_loaded = 0; // low-hit (ASLR)
    Buffer warm_out = {0};
    CHECK_EQ(shadow_cache_save(&warm, 1, UINT64_MAX, buffer_write, &warm_out), SHADOW_CACHE_TOO_LARGE);
    warm_area->adopted_loaded = 1; // high-hit (>= loaded/16 + 1)
    CHECK_EQ(shadow_cache_save(&warm, 1, UINT64_MAX, buffer_write, &warm_out), SHADOW_CACHE_SAVED);
    warm.layout.code_end = SHADOW_SHARED_HEADER_BYTES + 5000; // 3/4=3750 < code=4096: keep existing warm cache
    CHECK_EQ(shadow_cache_save(&warm, 1, UINT64_MAX, buffer_write, &warm_out), SHADOW_CACHE_UNCHANGED);
    free(warm_out.bytes);

    free_banks(&old);
    free_banks(&fresh);
    free_banks(&other_build);
    free_banks(&moved);
    free_banks(&cut);
    free_banks(&lying);
    free(file.bytes);
    return check_result();
}

// The instance's index of shared translations kept for later instances
// (runtime/engine/shadow/x86_64_cache.h, x86_64_share.h: x86_share_export and x86_share_import):
// what a file holds comes back as it was, the regions that are the instance's own stay behind, and a
// file of another build, other banks or cut short is not taken.

#include "check.h"

#include "engine/shadow/x86_64_cache.c"
#include "engine/shadow/x86_64_share.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BANKS = 1 };
static const uintptr_t BASE = UINT64_C(0x500000000000);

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

static X86CacheBanks make_banks(void) {
    return (X86CacheBanks){
        .base = BASE, .count = BANKS,
        .code = calloc(BANKS, X86_SHARED_BANK_BYTES), .cells = calloc(BANKS, X86_SHARED_BANK_BYTES),
        .area = calloc(1, sizeof(X86ShareArea)), .lock = no_lock, .unlock = no_lock, .build = {1, 2, 3, 4},
    };
}

static void free_banks(X86CacheBanks *banks) {
    free(banks->code);
    free(banks->cells);
    free(banks->area);
}

static long load_file(X86CacheBanks *banks, Buffer *file) {
    file->at = 0;
    return x86_cache_load(banks, buffer_read, file, file->size);
}

int main(void) {
    X86CacheBanks old = make_banks();
    X86ShareArea *area = old.area;
    CHECK_EQ(x86_share_attach(area, BASE, BANKS, 77), 0);
    X86ShareFingerprint print = {.format = X86_SHARE_FORMAT, .immutable = 1};
    uint32_t fingerprint = x86_share_fingerprint(area, &print);
    CHECK_EQ(fingerprint, 1);
    // A host file's region, which later instances may take, and an image of a tmpfs file, which they
    // may not.
    X86ShareRegionKey kept = {.kind = X86_SHARE_FILE, .flags = X86_SHARE_PERSISTENT, .identity = {8, 9, 4096, 1, 2, 3, 4},
                              .origin = 0x7f0000000000, .start = 0x7f0000001000, .end = 0x7f0000003000};
    X86ShareRegionKey own = {.kind = X86_SHARE_IMAGE, .identity = {5, 6}, .origin = 0x400000, .start = 0x401000,
                             .end = 0x402000};
    uint32_t kept_region = x86_share_add_region(area, &own) ? x86_share_add_region(area, &kept) : 0;
    CHECK_EQ(kept_region, 2);
    uint32_t code_at = X86_SHARED_HEADER_BYTES;
    const uint64_t rips[3] = {0x7f0000001000, 0x7f0000001010, 0x7f0000002ff0};
    for (unsigned i = 0; i < 3; ++i) {
        X86ShareEntry entry = {.region = kept_region, .fingerprint = fingerprint, .code = code_at + 100 * i,
                               .code_bytes = 100, .guest_bytes = 16};
        CHECK(x86_share_publish(area, rips[i], &entry) != NULL);
        memset(old.code + entry.code, 0xa0 + (int)i, 100);
    }
    X86ShareEntry other = {.region = 1, .fingerprint = fingerprint, .code = code_at + 300, .code_bytes = 50,
                           .guest_bytes = 8};
    CHECK(x86_share_publish(area, 0x401000, &other) != NULL);
    area->banks[0].code = code_at + 4096;
    area->banks[0].cells = 4096;

    Buffer file = {0};
    // Four entries: too few to be worth a file (X86_CACHE_GROWTH).
    CHECK_EQ(x86_cache_save(&old, 0, UINT64_MAX, buffer_write, &file), X86_CACHE_UNCHANGED);
    CHECK_EQ(file.size, 0);
    for (unsigned i = 0; i < X86_CACHE_GROWTH; ++i) {
        X86ShareEntry entry = {.region = kept_region, .fingerprint = fingerprint, .code = code_at + 400 + 40 * i,
                               .code_bytes = 40, .guest_bytes = 16};
        CHECK(x86_share_publish(area, 0x7f0000001100 + 16 * i, &entry) != NULL);
    }
    // Not grown enough beyond what a file held.
    CHECK_EQ(x86_cache_save(&old, 5, UINT64_MAX, buffer_write, &file), X86_CACHE_UNCHANGED);
    CHECK_EQ(x86_cache_save(&old, 0, 4095, buffer_write, &file), X86_CACHE_TOO_LARGE);
    CHECK_EQ(x86_cache_save(&old, 0, UINT64_MAX, buffer_write, &file), X86_CACHE_SAVED);

    // Back in a new instance's banks: the host file's blocks, their code where it was, and what each
    // bank handed out; not the image's.
    X86CacheBanks fresh = make_banks();
    CHECK_EQ(load_file(&fresh, &file), 3 + X86_CACHE_GROWTH);
    X86ShareArea *again = fresh.area;
    CHECK_EQ(again->region_count, 1);
    uint32_t region = x86_share_find_region(again, &kept);
    CHECK_EQ(region, 1);
    CHECK_EQ(x86_share_find_region(again, &own), 0);
    for (unsigned i = 0; i < 3; ++i) {
        const X86ShareEntry *entry = x86_share_find(again, region, rips[i], fingerprint, NULL);
        CHECK(entry != NULL);
        if (!entry) continue;
        CHECK_EQ(entry->code, code_at + 100 * i);
        CHECK_EQ(x86_share_rip(again, entry), rips[i]);
        CHECK(x86_share_entry_at(again, entry->code + 50) == entry);
        CHECK_EQ(fresh.code[entry->code + 99], 0xa0 + i);
    }
    CHECK_EQ(again->banks[0].code, code_at + 4096);
    CHECK_EQ(again->banks[0].cells, 4096);
    CHECK_EQ(again->format, 0); // the instance's first process attaches as before
    CHECK_EQ(x86_share_attach(again, BASE, BANKS, 99), 0);
    uint64_t cell;
    memcpy(&cell, fresh.cells + X86_SHARED_BANK_BYTES - 8, 8);
    CHECK_EQ(cell, BASE + X86_BANK_EMPTY_HEADER);
    memcpy(&cell, fresh.cells + X86_SHARED_BANK_BYTES - 4096 - 8, 8);
    CHECK_EQ(cell, 0);

    // Not taken, and the area left empty: another build, other banks, a file cut short.
    X86CacheBanks other_build = make_banks();
    other_build.build[3] = 5;
    CHECK_EQ(load_file(&other_build, &file), -1);
    CHECK_EQ(((X86ShareArea *)other_build.area)->entry_count, 0);
    X86CacheBanks moved = make_banks();
    moved.base += X86_SHARED_BANK_BYTES;
    CHECK_EQ(load_file(&moved, &file), -1);
    X86CacheBanks cut = make_banks();
    --file.size;
    CHECK_EQ(load_file(&cut, &file), -1);
    ++file.size;
    // A file whose index says more code than it holds.
    X86CacheBanks lying = make_banks();
    X86CacheHeader header;
    memcpy(&header, file.bytes, sizeof(header));
    X86ShareCounts counts;
    memcpy(&counts, file.bytes + sizeof(header), sizeof(counts));
    counts.banks[0].code += 4096;
    memcpy(file.bytes + sizeof(header), &counts, sizeof(counts));
    CHECK_EQ(load_file(&lying, &file), -1);
    CHECK_EQ(((X86ShareArea *)lying.area)->region_count, 0);

    free_banks(&old);
    free_banks(&fresh);
    free_banks(&other_build);
    free_banks(&moved);
    free_banks(&cut);
    free_banks(&lying);
    free(file.bytes);
    return check_result();
}

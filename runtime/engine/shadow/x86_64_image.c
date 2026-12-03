// Ahead-of-time translation of a guest image for the x86-64 shadow engine (x86_64.h,
// x86_shadow_translate_image): the engine's AOT mode.
//
// Translation walks the image from its entry points: each block's direct branch targets and the
// return address of each call are blocks too, as long as they are in the image. Code reached only
// through pointers the walk cannot see is translated when the guest first jumps there, like any
// other code; nothing runs untranslated. Afterwards every direct branch between the image's blocks
// is linked, so it runs without going back to the engine except for indirect branches, branches
// out of the image, system calls and traps.
//
// Each image gets a code bank of its own, saved through the host's cache under a key that covers
// everything the translation depends on: the translator and format versions, the instruction
// policy (with the instruction set the guest is held to: a baseline's translations differ from
// the host's), the entry points, and the address, permissions and contents of the image's read-only
// executable regions. The code depends only on those and on its bank's address (trampolines are
// reached through the bank's stubs), so a later run that gets the same bank address uses it as it
// is. Branches out of the image go through the engine and are linked at run time, never saved.
// When no block reaches guest memory relative to its own address (X86TranslateResult), which is
// so whenever the bank is too far from the image for that, the code depends on the bank's address
// only through the bank itself: the entry is relocatable, and any bank address does.
//
// An entry is its header, its block and link records, and then its code from the bank's start, at
// an offset that is a multiple of X86_CODE_COMMIT_STEP and up to the end of the entry: a host that
// can (ContentCache.map) maps the code instead of copying it, so that processes running the same
// image share the pages nothing writes. Each process writes its own bank header (the stubs reach
// its own engine), so the first page is always its own; links made at run time copy the pages
// they patch.

#include "x86_64_internal.h"
#include "../../core/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE_FORMAT = 3 };

static const char image_magic[8] = {'E', 'L', 'F', 'R', 'X', '8', '6', 'I'};

typedef struct {
    char magic[8];
    uint32_t format;
    uint32_t translator;
    unsigned char key[SHA256_DIGEST_BYTES];
    uint64_t bank_address;
    uint64_t relocatable; // whether the code is valid in a bank at any address
    uint64_t code_offset; // where the code starts in the entry
    uint64_t code_bytes;  // the start of the bank, its stubs included
    uint64_t cell_bytes; // indirect branch cells at the bank's end, which start empty
    uint64_t block_count;
    uint64_t patch_count;
    unsigned char payload_digest[SHA256_DIGEST_BYTES]; // of everything after the header
} ImageHeader;

typedef struct {
    uint64_t guest_rip;
    uint64_t code_offset; // of the block's header
    uint32_t guest_bytes;
    uint32_t code_bytes;
} ImageBlock;

typedef struct {
    uint64_t site_offset;
    uint64_t target_rip;
    uint32_t target_bytes;
    int32_t orig_rel32;
} ImagePatch;

// Read-only executable guest memory in the image: its code, which no write can change unnoticed.
static int is_image_code(const GuestCodeImage *image, uint64_t guest_rip) {
    size_t avail;
    unsigned permissions;
    return guest_rip >= image->start && guest_rip < image->end &&
           x86_shadow_exec_region(guest_rip, &avail, &permissions) && !(permissions & GUEST_WRITE);
}

static void hash_u64(Sha256 *hash, uint64_t value) { sha256_update(hash, &value, sizeof(value)); }

static void image_key(const GuestCodeImage *image, unsigned char key[SHA256_DIGEST_BYTES]) {
    const X86ShadowHost *host = x86_shadow_host();
    Sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, image_magic, sizeof(image_magic));
    hash_u64(&hash, IMAGE_FORMAT);
    hash_u64(&hash, X86_TRANSLATOR_VERSION);
    sha256_update(&hash, host->policy.actions, sizeof(host->policy.actions));
    hash_u64(&hash, host->policy.cpuid_count);
    for (size_t i = 0; i < host->policy.cpuid_count; ++i) {
        const X86CpuidOverride *o = &host->policy.cpuid[i];
        hash_u64(&hash, o->leaf);
        hash_u64(&hash, o->subleaf);
        hash_u64(&hash, o->reg);
        hash_u64(&hash, o->clear);
        hash_u64(&hash, o->set);
    }
    const X86IsaPolicy *isa = &host->policy.isa;
    hash_u64(&hash, isa->enforced);
    for (size_t i = 0; i < GUEST_CPU_WORDS; ++i) {
        hash_u64(&hash, isa->native[i]);
        hash_u64(&hash, isa->emulated[i]);
    }
    hash_u64(&hash, image->start);
    hash_u64(&hash, image->end);
    hash_u64(&hash, image->entry_count);
    for (size_t i = 0; i < image->entry_count; ++i) hash_u64(&hash, image->entries[i]);
    const GuestMemory *memory = host->memory;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t start = r.start.value > image->start ? r.start.value : image->start;
        uint64_t end = r.start.value + r.size < image->end ? r.start.value + r.size : image->end;
        if (start >= end || !(r.permissions & GUEST_EXEC) || (r.permissions & GUEST_WRITE)) continue;
        hash_u64(&hash, start);
        hash_u64(&hash, end);
        hash_u64(&hash, r.permissions);
        sha256_update(&hash, (const void *)(uintptr_t)start, (size_t)(end - start));
    }
    sha256_final(&hash, key);
}

// A growable list of guest addresses.
typedef struct {
    uint64_t *items;
    size_t count, capacity;
} AddressList;

static int list_push(AddressList *list, uint64_t value) {
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 256;
        uint64_t *items = realloc(list->items, capacity * sizeof(*items));
        if (!items) return -1;
        list->items = items;
        list->capacity = capacity;
    }
    list->items[list->count++] = value;
    return 0;
}

static int in_bank(uintptr_t address, const unsigned char *bank, size_t used) {
    return address >= (uintptr_t)bank && address - (uintptr_t)bank < used;
}

// Translates every block of the image reachable from its entries into the bank, then links the
// direct branches between them.
static size_t translate_reachable(const GuestCodeImage *image, size_t bank_index) {
    AddressList work = {0}, sites = {0}, targets = {0};
    size_t translated = 0;
    for (size_t i = 0; i < image->entry_count; ++i)
        if (is_image_code(image, image->entries[i])) list_push(&work, image->entries[i]);
    while (work.count) {
        uint64_t rip = work.items[--work.count];
        if (x86_shadow_find_block(rip)) continue;
        X86TranslateResult info;
        X86Block *block = x86_shadow_translate_in(bank_index, rip, &info);
        if (!block) continue; // left to run time, which reports it if the guest ever gets there
        ++translated;
        for (size_t i = 0; i < info.exit_count; ++i) {
            const X86BlockExit *exit = &info.exits[i];
            if (!is_image_code(image, exit->target_rip)) continue;
            list_push(&work, exit->target_rip);
            if (exit->patchable && !list_push(&sites, block->shadow_pc + exit->patch_offset))
                list_push(&targets, exit->target_rip);
        }
        if (info.return_rip && is_image_code(image, info.return_rip)) list_push(&work, info.return_rip);
    }
    // A target in another bank was translated before the image; a link to it would not be valid in
    // another process.
    X86BankUse use;
    x86_shadow_bank(bank_index, &use);
    for (size_t i = 0; i < sites.count && i < targets.count; ++i) {
        const X86Block *target = x86_shadow_find_block(targets.items[i]);
        if (target && in_bank(target->shadow_pc, use.base, X86_BANK_BYTES))
            x86_shadow_link((uintptr_t)sites.items[i], target);
    }
    free(work.items);
    free(sites.items);
    free(targets.items);
    return translated;
}

// Where the code starts in an entry with these records.
static uint64_t code_offset(uint64_t block_count, uint64_t patch_count) {
    uint64_t records = sizeof(ImageHeader) + block_count * sizeof(ImageBlock) + patch_count * sizeof(ImagePatch);
    return (records + X86_CODE_COMMIT_STEP - 1) / X86_CODE_COMMIT_STEP * X86_CODE_COMMIT_STEP;
}

// The image's bank: its code, and the blocks and links in it.
static void *serialize(const unsigned char key[SHA256_DIGEST_BYTES], size_t bank_index, size_t *size_out) {
    X86BankUse use;
    if (x86_shadow_bank(bank_index, &use)) return NULL;
    unsigned char *bank = use.base;
    size_t used = use.code_bytes;
    uint64_t block_count = 0, patch_count = 0;
    for (const X86Block *b = x86_shadow_blocks(); b; b = b->next_all) {
        if (!in_bank(b->shadow_pc, bank, used)) continue;
        if (!b->immutable || b->guest_bytes > UINT32_MAX || b->code_bytes > UINT32_MAX) return NULL;
        ++block_count;
    }
    for (const X86DirectPatch *p = x86_shadow_patches(); p; p = p->next) patch_count += in_bank(p->patch_site, bank, used);
    uint64_t offset = code_offset(block_count, patch_count);
    size_t size = (size_t)offset + used;
    unsigned char *data = calloc(1, size);
    if (!data) return NULL;
    ImageHeader header = {
        .format = IMAGE_FORMAT,
        .translator = X86_TRANSLATOR_VERSION,
        .bank_address = (uintptr_t)bank,
        .relocatable = !use.guest_relative,
        .code_offset = offset,
        .code_bytes = used,
        .cell_bytes = use.cell_bytes,
        .block_count = block_count,
        .patch_count = patch_count,
    };
    memcpy(header.magic, image_magic, sizeof(image_magic));
    memcpy(header.key, key, SHA256_DIGEST_BYTES);
    memcpy(data + offset, bank, used);
    unsigned char *cursor = data + sizeof(header);
    for (const X86Block *b = x86_shadow_blocks(); b; b = b->next_all) {
        if (!in_bank(b->shadow_pc, bank, used)) continue;
        ImageBlock record = {.guest_rip = b->guest_rip,
                             .code_offset = b->shadow_pc - X86_BLOCK_HEADER_BYTES - (uintptr_t)bank,
                             .guest_bytes = (uint32_t)b->guest_bytes, .code_bytes = (uint32_t)b->code_bytes};
        memcpy(cursor, &record, sizeof(record));
        cursor += sizeof(record);
    }
    for (const X86DirectPatch *p = x86_shadow_patches(); p; p = p->next) {
        if (!in_bank(p->patch_site, bank, used)) continue;
        ImagePatch record = {.site_offset = p->patch_site - (uintptr_t)bank, .target_rip = p->target_rip,
                             .target_bytes = (uint32_t)p->target_bytes, .orig_rel32 = p->orig_rel32};
        memcpy(cursor, &record, sizeof(record));
        cursor += sizeof(record);
    }
    sha256(data + sizeof(header), size - sizeof(header), header.payload_digest);
    memcpy(data, &header, sizeof(header));
    *size_out = size;
    return data;
}

// Checks a cached image completely before any of it is used. Returns 0 with its header.
static int validate(const GuestCodeImage *image, const unsigned char *data, size_t size,
                                   const unsigned char key[SHA256_DIGEST_BYTES], ImageHeader *out) {
    ImageHeader header;
    if (size < sizeof(header)) return -1;
    memcpy(&header, data, sizeof(header));
    if (memcmp(header.magic, image_magic, sizeof(image_magic)) || header.format != IMAGE_FORMAT ||
        header.translator != X86_TRANSLATOR_VERSION || memcmp(header.key, key, SHA256_DIGEST_BYTES))
        return -1;
    if (header.code_bytes < X86_BANK_HEADER_BYTES || header.code_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP ||
        header.cell_bytes % 8 || header.cell_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP - header.code_bytes ||
        header.block_count > X86_BANK_BYTES || header.patch_count > X86_BANK_BYTES ||
        header.code_offset != code_offset(header.block_count, header.patch_count) ||
        size != header.code_offset + header.code_bytes)
        return -1;
    unsigned char digest[SHA256_DIGEST_BYTES];
    sha256(data + sizeof(header), size - sizeof(header), digest);
    if (memcmp(digest, header.payload_digest, sizeof(digest))) return -1;
    const unsigned char *blocks = data + sizeof(header);
    for (uint64_t i = 0; i < header.block_count; ++i) {
        ImageBlock b;
        memcpy(&b, blocks + i * sizeof(b), sizeof(b));
        if (b.code_offset < X86_BANK_HEADER_BYTES || b.code_offset > header.code_bytes ||
            b.code_bytes > header.code_bytes - b.code_offset || b.code_bytes <= X86_BLOCK_HEADER_BYTES ||
            !b.guest_bytes || !is_image_code(image, b.guest_rip))
            return -1;
    }
    const unsigned char *patches = blocks + header.block_count * sizeof(ImageBlock);
    for (uint64_t i = 0; i < header.patch_count; ++i) {
        ImagePatch p;
        memcpy(&p, patches + i * sizeof(p), sizeof(p));
        if (p.site_offset < X86_BANK_HEADER_BYTES || p.site_offset > header.code_bytes - 5) return -1;
    }
    *out = header;
    return 0;
}

// Installs a cached image: its bank at the address it was translated for (any address when the
// entry is relocatable), its blocks and links. Returns 0 without changing anything the engine
// uses when the entry does not fit; after that, only running out of memory stops it, which ends
// the process.
static size_t install(const GuestCodeImage *image, const unsigned char *data, size_t size, void *handle,
                      const unsigned char key[SHA256_DIGEST_BYTES]) {
    ImageHeader checked;
    if (validate(image, data, size, key, &checked)) return 0;
    const ImageHeader *header = &checked;
    const X86ShadowHost *host = x86_shadow_host();
    unsigned char *bank = host->allocate_code((uintptr_t)header->bank_address, X86_BANK_BYTES);
    if (!bank && header->relocatable) bank = host->allocate_code(0, X86_BANK_BYTES);
    if (!bank) return 0;
    // Mapped before the bank is adopted, which then writes the bank's header over the entry's.
    int mapped = host->cache->map != NULL;
    if (mapped && host->cache->map(handle, header->code_offset, bank, (size_t)header->code_bytes)) return 0;
    X86BankUse use = {bank, (size_t)header->code_bytes, (size_t)header->cell_bytes, image->start,
                      !header->relocatable};
    if (x86_shadow_adopt_bank(&use) < 0) return 0; // the bank stays unused
    if (mapped)
        x86_shadow_stats_mut()->image_bytes_mapped += header->code_bytes;
    else // the bank's header is this process's own (x86_shadow_adopt_bank wrote it); the blocks follow
        memcpy(bank + X86_BANK_HEADER_BYTES, data + header->code_offset + X86_BANK_HEADER_BYTES,
               (size_t)header->code_bytes - X86_BANK_HEADER_BYTES);
    const unsigned char *blocks = data + sizeof(*header);
    for (uint64_t i = 0; i < header->block_count; ++i) {
        ImageBlock b;
        memcpy(&b, blocks + i * sizeof(b), sizeof(b));
        uintptr_t entry = (uintptr_t)bank + b.code_offset + X86_BLOCK_HEADER_BYTES;
        if (!x86_shadow_add_block(b.guest_rip, b.guest_bytes, entry, b.code_bytes))
            host->fault(b.guest_rip, X86_SHADOW_FAULT_INTERNAL);
    }
    const unsigned char *patches = blocks + header->block_count * sizeof(ImageBlock);
    for (uint64_t i = 0; i < header->patch_count; ++i) {
        ImagePatch p;
        memcpy(&p, patches + i * sizeof(p), sizeof(p));
        if (x86_shadow_add_patch((uintptr_t)bank + p.site_offset, p.orig_rel32, p.target_rip, p.target_bytes))
            host->fault(p.target_rip, X86_SHADOW_FAULT_INTERNAL);
    }
    return (size_t)header->block_count;
}

// The image's translation: from the host's cache when it holds it, else, when `translate`, made
// now and stored there.
static size_t image_translation(const GuestCodeImage *image, int translate) {
    const X86ShadowHost *host = x86_shadow_host();
    if (host->mode != X86_SHADOW_AHEAD_OF_TIME) return 0;
    const ContentCache *cache = host->cache;
    X86ShadowStats *stats = x86_shadow_stats_mut();
    unsigned char key[SHA256_DIGEST_BYTES];
    x86_shadow_lock();
    if (cache) image_key(image, key);

    size_t blocks = 0;
    const void *cached = NULL;
    size_t cached_size = 0;
    void *handle = NULL;
    if (cache && !cache->load(X86_SHADOW_CACHE_KIND, key, &cached, &cached_size, &handle)) {
        blocks = install(image, cached, cached_size, handle, key);
        cache->release(handle);
        if (blocks) ++stats->image_cache_hits;
    }
    int loaded = blocks != 0;
    long bank_index = loaded || !translate ? -1 : x86_shadow_open_bank(image->start);
    if (bank_index >= 0) {
        blocks = translate_reachable(image, (size_t)bank_index);
        size_t size = 0;
        void *data = cache ? serialize(key, (size_t)bank_index, &size) : NULL;
        if (data) {
            cache->store(X86_SHADOW_CACHE_KIND, key, data, size);
            ++stats->image_cache_stores;
            free(data);
        }
    }
    stats->image_blocks += blocks;
    x86_shadow_unlock();
    if (host->trace)
        fprintf(stderr, "elfrun-x86-shadow: image %#llx-%#llx: %zu blocks %s\n", (unsigned long long)image->start,
                (unsigned long long)image->end, blocks,
                loaded ? "loaded from the cache" : translate ? "translated ahead of time" : "left to run time");
    return blocks;
}

size_t x86_shadow_translate_image(const GuestCodeImage *image) { return image_translation(image, 1); }

size_t x86_shadow_load_image(const GuestCodeImage *image) { return image_translation(image, 0); }

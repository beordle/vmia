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
// The work happens apart from the engine: on a copy of the image's read-only executable memory,
// taken under the engine's lock, into a bank of its own that the engine does not know yet. Only
// installing the result takes the lock again, briefly: the engine adopts the bank
// (x86_shadow_adopt_bank) and takes the image's block and link records as they are
// (x86_shadow_add_image), provided the image's code is still what was copied. So a large library
// holds no lock that another thread, or the kernel on its behalf, waits for while it is
// translated or loaded; the thread that mapped it waits, as it would on its first jump there.
//
// Each image's bank is saved through the host's cache under a key that covers everything the
// translation depends on: the translator and format versions, the instruction policy (with the
// instruction set the guest is held to: a baseline's translations differ from the host's), the
// entry points, and the address, permissions and contents of the image's read-only executable
// regions. The code depends only on those and on its bank's address (trampolines are reached
// through the bank's stubs), so a later run that gets the same bank address uses it as it is. A
// bank holds no link out of its image: branches out of it go through the engine and are linked at
// run time, never saved. When no block reaches guest memory relative to its own address
// (X86TranslateResult), which is so whenever the bank is too far from the image for that, the
// code depends on the bank's address only through the bank itself: the entry is relocatable, and
// any bank address does. The key holds the image's guest address, which translated code holds
// too: the guest's layout (core/mm.h) puts the same libraries at the same addresses in the same
// program on every run, and a library at another address is another entry.
//
// An entry is its header, its block records (by guest RIP) and link records, and then its code
// from the bank's start, at an offset that is a multiple of X86_CODE_COMMIT_STEP and up to the end
// of the entry. A host that can (ContentCache.map) maps the code instead of copying it, so that
// processes running the same image share the pages nothing writes, and only the pages the guest
// runs are ever read; the engine keeps using the records where the host's view of the entry has
// them. A load checks the header and the records completely (their digest, their order, and that
// every block is in the image's code) but not the code: an entry is only ever written whole, by
// this engine, into the user's own cache, under a new name that replaces the old one
// (host/posix/content_cache.h), and hashing all of a large library's code on every start would
// cost more than the entry saves. Each process writes its own bank header (the stubs reach its own
// engine), so the first page is always its own; links made at run time copy the pages they patch.

#include "x86_64_internal.h"
#include "../../core/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE_FORMAT = 4 };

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
    unsigned char records_digest[SHA256_DIGEST_BYTES]; // of the block and link records
} ImageHeader;

// The records follow the header, aligned as the engine reads them in place.
_Static_assert(sizeof(ImageHeader) % 8 == 0 && sizeof(X86ImageBlock) % 8 == 0, "image records");

// ---- The image's code, copied --------------------------------------------------------------------

// A read-only executable region of guest memory in the image, and where its bytes are in the copy.
typedef struct {
    uint64_t start, end;
    unsigned permissions;
    size_t offset;
} CodeRange;

typedef struct {
    CodeRange *ranges;
    size_t count;
    unsigned char *bytes;
} CodeCopy;

static void free_copy(CodeCopy *copy) {
    free(copy->ranges);
    free(copy->bytes);
}

static int is_code(const GuestRegion *region) {
    return (region->permissions & GUEST_EXEC) && !(region->permissions & GUEST_WRITE);
}

// Copies the image's read-only executable memory: its code, which no write can change unnoticed.
// Returns 0, or -1 when there is none or no memory for it.
static int copy_code(const GuestCodeImage *image, CodeCopy *copy) {
    *copy = (CodeCopy){0};
    x86_shadow_lock();
    const GuestMemory *memory = x86_shadow_host()->memory;
    for (size_t pass = 0; pass < 2; ++pass) { // sizes, then copies
        size_t count = 0, offset = 0;
        for (size_t i = 0; i < memory->region_count; ++i) {
            const GuestRegion *r = &memory->regions[i];
            uint64_t start = r->start.value > image->start ? r->start.value : image->start;
            uint64_t end = r->start.value + r->size < image->end ? r->start.value + r->size : image->end;
            if (start >= end || !is_code(r)) continue;
            if (pass) {
                copy->ranges[count] = (CodeRange){start, end, r->permissions, offset};
                memcpy(copy->bytes + offset, (const void *)(uintptr_t)start, (size_t)(end - start));
            }
            ++count;
            offset += (size_t)(end - start);
        }
        if (!pass) {
            copy->count = count;
            copy->ranges = count ? malloc(count * sizeof(*copy->ranges)) : NULL;
            copy->bytes = offset ? malloc(offset) : NULL;
            if (!copy->ranges || !copy->bytes) break;
        }
    }
    x86_shadow_unlock();
    if (!copy->ranges || !copy->bytes) {
        free_copy(copy);
        return -1;
    }
    return 0;
}

static const CodeRange *code_at(const CodeCopy *copy, uint64_t guest_rip) {
    for (size_t i = 0; i < copy->count; ++i)
        if (guest_rip >= copy->ranges[i].start && guest_rip < copy->ranges[i].end) return &copy->ranges[i];
    return NULL;
}

// Whether guest memory still holds the copy, with the same permissions. Needs the lock.
static int copy_current(const CodeCopy *copy) {
    const GuestMemory *memory = x86_shadow_host()->memory;
    for (size_t i = 0; i < copy->count; ++i) {
        const CodeRange *range = &copy->ranges[i];
        int found = 0;
        for (size_t r = 0; r < memory->region_count && !found; ++r) {
            const GuestRegion *region = &memory->regions[r];
            found = range->start >= region->start.value && range->end <= region->start.value + region->size &&
                    region->permissions == range->permissions;
        }
        if (!found || memcmp((const void *)(uintptr_t)range->start, copy->bytes + range->offset,
                             (size_t)(range->end - range->start)))
            return 0;
    }
    return 1;
}

static void hash_u64(Sha256 *hash, uint64_t value) { sha256_update(hash, &value, sizeof(value)); }

static void image_key(const GuestCodeImage *image, const CodeCopy *copy, unsigned char key[SHA256_DIGEST_BYTES]) {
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
    guest_isa_policy_hash(&host->policy.isa, &hash);
    hash_u64(&hash, image->start);
    hash_u64(&hash, image->end);
    hash_u64(&hash, image->entry_count);
    for (size_t i = 0; i < image->entry_count; ++i) hash_u64(&hash, image->entries[i]);
    for (size_t i = 0; i < copy->count; ++i) {
        const CodeRange *range = &copy->ranges[i];
        hash_u64(&hash, range->start);
        hash_u64(&hash, range->end);
        hash_u64(&hash, range->permissions);
        sha256_update(&hash, copy->bytes + range->offset, (size_t)(range->end - range->start));
    }
    sha256_final(&hash, key);
}

// ---- Translating the image into a bank of its own ---------------------------------------------------

// Makes room for one more item in a growable array; 0, or -1 without memory.
static int grow(void **items, size_t *capacity, size_t count, size_t size) {
    if (count < *capacity) return 0;
    size_t larger = *capacity ? *capacity * 2 : 256;
    void *grown = realloc(*items, larger * size);
    if (!grown) return -1;
    *items = grown;
    *capacity = larger;
    return 0;
}

// The blocks built so far by guest RIP: an open-addressing table of indices into Build.blocks
// plus one (0: free).
typedef struct {
    uint32_t *slots;
    size_t mask;
} BlockIndex;

typedef struct {
    const CodeCopy *copy;
    unsigned char *bank;
    size_t code_bytes, cell_bytes, committed_low, committed_high;
    int guest_relative;
    X86ImageBlock *blocks;
    size_t block_count, block_capacity;
    X86ImagePatch *patches;
    size_t patch_count, patch_capacity;
    BlockIndex index;
} Build;

static size_t slot_of(const BlockIndex *index, uint64_t guest_rip) {
    return (size_t)((guest_rip * UINT64_C(0x9e3779b97f4a7c15)) >> 40) & index->mask;
}

static const X86ImageBlock *built_block(const Build *build, uint64_t guest_rip) {
    if (!build->index.slots) return NULL;
    for (size_t at = slot_of(&build->index, guest_rip);; at = (at + 1) & build->index.mask) {
        uint32_t slot = build->index.slots[at];
        if (!slot) return NULL;
        if (build->blocks[slot - 1].guest_rip == guest_rip) return &build->blocks[slot - 1];
    }
}

// Records a block just built; 0, or -1 without memory.
static int add_built(Build *build, const X86ImageBlock *block) {
    BlockIndex *index = &build->index;
    if (2 * (build->block_count + 1) > index->mask + 1) { // keep the table at most half full
        size_t capacity = index->slots ? 2 * (index->mask + 1) : 4096;
        uint32_t *slots = calloc(capacity, sizeof(*slots));
        if (!slots) return -1;
        free(index->slots);
        *index = (BlockIndex){slots, capacity - 1};
        for (size_t i = 0; i < build->block_count; ++i) {
            size_t at = slot_of(index, build->blocks[i].guest_rip);
            while (slots[at]) at = (at + 1) & index->mask;
            slots[at] = (uint32_t)(i + 1);
        }
    }
    if (build->block_count >= UINT32_MAX - 1 ||
        grow((void **)&build->blocks, &build->block_capacity, build->block_count, sizeof(*build->blocks)))
        return -1;
    build->blocks[build->block_count++] = *block;
    size_t at = slot_of(index, block->guest_rip);
    while (index->slots[at]) at = (at + 1) & index->mask;
    index->slots[at] = (uint32_t)build->block_count;
    return 0;
}

// A growable list of guest addresses.
typedef struct {
    uint64_t *items;
    size_t count, capacity;
} AddressList;

static int list_push(AddressList *list, uint64_t value) {
    if (grow((void **)&list->items, &list->capacity, list->count, sizeof(*list->items))) return -1;
    list->items[list->count++] = value;
    return 0;
}

// Translates the block at guest_rip, in the copy, at the end of the bank's code. NULL when the
// bank has no room or the translator cannot.
static const X86ImageBlock *build_block(Build *build, uint64_t guest_rip, X86TranslateResult *res) {
    const CodeRange *range = code_at(build->copy, guest_rip);
    if (!range || !x86_shadow_fits(build->code_bytes, build->cell_bytes, X86_MAX_BLOCK_BYTES, 8 * X86_MAX_BLOCK_CELLS))
        return NULL;
    uint64_t left = range->end - guest_rip;
    size_t avail = left > 1024 ? 1024 : (size_t)left; // as for blocks translated at run time
    unsigned char *dst = build->bank + build->code_bytes;
    X86TranslateRequest req =
        x86_shadow_request(build->bank, build->cell_bytes, (uintptr_t)dst, guest_rip,
                           build->copy->bytes + range->offset + (guest_rip - range->start), avail, 1);
    *res = (X86TranslateResult){0};
    if (x86_64_translate_block(&req, res)) return NULL;
    size_t code_bytes = (res->code_bytes + 15u) & ~(size_t)15u, cell_bytes = 8 * res->cell_count;
    X86ImageBlock block = {.guest_rip = guest_rip, .code_offset = build->code_bytes,
                           .guest_bytes = (uint32_t)res->guest_bytes, .code_bytes = (uint32_t)res->code_bytes};
    if (x86_shadow_commit(build->bank, &build->committed_low, &build->committed_high, build->code_bytes + code_bytes,
                          build->cell_bytes + cell_bytes) ||
        add_built(build, &block)) {
        free(res->code);
        return NULL;
    }
    x86_shadow_empty_cells(build->bank, X86_BANK_BYTES - build->cell_bytes - cell_bytes,
                           X86_BANK_BYTES - build->cell_bytes);
    build->cell_bytes += cell_bytes;
    memcpy(dst, res->code, res->code_bytes);
    free(res->code);
    res->code = NULL;
    build->code_bytes += code_bytes;
    build->guest_relative |= res->guest_relative;
    return &build->blocks[build->block_count - 1];
}

// Links the `jmp rel32` at site_offset in the bank to the block built for target_rip, if any.
static void link_built(Build *build, uint64_t site_offset, uint64_t target_rip) {
    const X86ImageBlock *target = built_block(build, target_rip);
    if (!target) return;
    unsigned char *site = build->bank + site_offset;
    int32_t orig_rel, rel;
    if (!x86_shadow_rel32(site, (uintptr_t)site, (uintptr_t)build->bank + target->code_offset + X86_BLOCK_HEADER_BYTES,
                          &orig_rel, &rel) ||
        grow((void **)&build->patches, &build->patch_capacity, build->patch_count, sizeof(*build->patches)))
        return;
    build->patches[build->patch_count++] = (X86ImagePatch){.site_offset = site_offset, .target_rip = target_rip,
                                                           .target_bytes = target->guest_bytes, .orig_rel32 = orig_rel};
    memcpy(site + 1, &rel, 4);
}

static int by_guest_rip(const void *a, const void *b) {
    uint64_t x = ((const X86ImageBlock *)a)->guest_rip, y = ((const X86ImageBlock *)b)->guest_rip;
    return x < y ? -1 : x > y;
}

// Translates every block of the image reachable from its entries into a new bank near it, then
// links the direct branches between them. Returns 0 with at least one block, ordered by guest RIP,
// or -1.
static int build_image(const GuestCodeImage *image, const CodeCopy *copy, Build *build) {
    const X86ShadowHost *host = x86_shadow_host();
    *build = (Build){.copy = copy, .code_bytes = X86_BANK_HEADER_BYTES};
    build->bank = x86_shadow_allocate_bank((uintptr_t)image->start);
    if (!build->bank) return -1;
    if (!host->commit_code) build->committed_low = X86_BANK_BYTES; // committed from the start
    AddressList work = {0}, sites = {0}, targets = {0};
    for (size_t i = 0; i < image->entry_count; ++i)
        if (code_at(copy, image->entries[i])) list_push(&work, image->entries[i]);
    while (work.count) {
        uint64_t rip = work.items[--work.count];
        if (built_block(build, rip)) continue;
        X86TranslateResult info;
        const X86ImageBlock *block = build_block(build, rip, &info);
        if (!block) continue; // left to run time, which reports it if the guest ever gets there
        uint64_t entry_offset = block->code_offset + X86_BLOCK_HEADER_BYTES;
        for (size_t i = 0; i < info.exit_count; ++i) {
            const X86BlockExit *exit = &info.exits[i];
            if (!code_at(copy, exit->target_rip)) continue;
            list_push(&work, exit->target_rip);
            if (exit->patchable && !list_push(&sites, entry_offset + exit->patch_offset))
                list_push(&targets, exit->target_rip);
        }
        if (info.return_rip && code_at(copy, info.return_rip)) list_push(&work, info.return_rip);
    }
    for (size_t i = 0; i < sites.count && i < targets.count; ++i) link_built(build, sites.items[i], targets.items[i]);
    free(work.items);
    free(sites.items);
    free(targets.items);
    if (build->block_count) qsort(build->blocks, build->block_count, sizeof(*build->blocks), by_guest_rip);
    return build->block_count ? 0 : -1;
}

static void free_build(Build *build) {
    free(build->blocks);
    free(build->patches);
    free(build->index.slots);
}

// Where the code starts in an entry with these records.
static uint64_t code_offset(uint64_t block_count, uint64_t patch_count) {
    uint64_t records = sizeof(ImageHeader) + block_count * sizeof(X86ImageBlock) + patch_count * sizeof(X86ImagePatch);
    return (records + X86_CODE_COMMIT_STEP - 1) / X86_CODE_COMMIT_STEP * X86_CODE_COMMIT_STEP;
}

// The built bank as a cache entry: its code, and the blocks and links in it.
static unsigned char *serialize(const unsigned char key[SHA256_DIGEST_BYTES], const Build *build, size_t *size_out) {
    uint64_t offset = code_offset(build->block_count, build->patch_count);
    size_t size = (size_t)offset + build->code_bytes;
    unsigned char *data = calloc(1, size);
    if (!data) return NULL;
    ImageHeader header = {
        .format = IMAGE_FORMAT,
        .translator = X86_TRANSLATOR_VERSION,
        .bank_address = (uintptr_t)build->bank,
        .relocatable = !build->guest_relative,
        .code_offset = offset,
        .code_bytes = build->code_bytes,
        .cell_bytes = build->cell_bytes,
        .block_count = build->block_count,
        .patch_count = build->patch_count,
    };
    memcpy(header.magic, image_magic, sizeof(image_magic));
    memcpy(header.key, key, SHA256_DIGEST_BYTES);
    unsigned char *cursor = data + sizeof(header);
    memcpy(cursor, build->blocks, build->block_count * sizeof(X86ImageBlock));
    cursor += build->block_count * sizeof(X86ImageBlock);
    memcpy(cursor, build->patches, build->patch_count * sizeof(X86ImagePatch));
    memcpy(data + offset, build->bank, build->code_bytes);
    sha256(data + sizeof(header), (size_t)offset - sizeof(header), header.records_digest);
    memcpy(data, &header, sizeof(header));
    *size_out = size;
    return data;
}

// ---- Loading an entry from the cache ---------------------------------------------------------------

// Checks a cached entry's header and records completely before any of it is used. Returns 0 with
// its header.
static int validate(const CodeCopy *copy, const unsigned char *data, size_t size,
                    const unsigned char key[SHA256_DIGEST_BYTES], ImageHeader *out) {
    ImageHeader header;
    if (size < sizeof(header)) return -1;
    memcpy(&header, data, sizeof(header));
    if (memcmp(header.magic, image_magic, sizeof(image_magic)) || header.format != IMAGE_FORMAT ||
        header.translator != X86_TRANSLATOR_VERSION || memcmp(header.key, key, SHA256_DIGEST_BYTES))
        return -1;
    if (header.code_bytes < X86_BANK_HEADER_BYTES || header.code_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP ||
        header.cell_bytes % 8 || header.cell_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP - header.code_bytes ||
        !header.block_count || header.block_count > X86_BANK_BYTES || header.patch_count > X86_BANK_BYTES ||
        header.code_offset != code_offset(header.block_count, header.patch_count) ||
        size != header.code_offset + header.code_bytes)
        return -1;
    unsigned char digest[SHA256_DIGEST_BYTES];
    sha256(data + sizeof(header), (size_t)header.code_offset - sizeof(header), digest);
    if (memcmp(digest, header.records_digest, sizeof(digest))) return -1;
    const X86ImageBlock *blocks = (const X86ImageBlock *)(data + sizeof(header));
    for (uint64_t i = 0; i < header.block_count; ++i) {
        const X86ImageBlock *b = &blocks[i];
        if (b->code_offset < X86_BANK_HEADER_BYTES || b->code_offset > header.code_bytes ||
            b->code_bytes > header.code_bytes - b->code_offset || b->code_bytes <= X86_BLOCK_HEADER_BYTES ||
            !b->guest_bytes || !code_at(copy, b->guest_rip) || (i && b->guest_rip <= blocks[i - 1].guest_rip))
            return -1;
    }
    const X86ImagePatch *patches = (const X86ImagePatch *)(blocks + header.block_count);
    for (uint64_t i = 0; i < header.patch_count; ++i)
        if (patches[i].site_offset < X86_BANK_HEADER_BYTES || patches[i].site_offset > header.code_bytes - 5)
            return -1;
    *out = header;
    return 0;
}

// Puts a cached entry's code in a bank at the address it was translated for (any address when the
// entry is relocatable). Returns the bank, or NULL.
static unsigned char *place_entry(const ImageHeader *header, const unsigned char *data, void *handle) {
    const X86ShadowHost *host = x86_shadow_host();
    unsigned char *bank = host->allocate_code((uintptr_t)header->bank_address, X86_BANK_BYTES);
    if (!bank && header->relocatable) bank = host->allocate_code(0, X86_BANK_BYTES);
    if (!bank) return NULL;
    if (host->cache->map)
        return host->cache->map(handle, header->code_offset, bank, (size_t)header->code_bytes) ? NULL : bank;
    // The bank's header is this process's own (x86_shadow_adopt_bank writes it); the blocks follow.
    size_t low = host->commit_code ? 0 : X86_BANK_BYTES, high = 0;
    if (x86_shadow_commit(bank, &low, &high, (size_t)header->code_bytes, 0)) return NULL;
    memcpy(bank + X86_BANK_HEADER_BYTES, data + header->code_offset + X86_BANK_HEADER_BYTES,
           (size_t)header->code_bytes - X86_BANK_HEADER_BYTES);
    return bank;
}

// ---- Installing an image ---------------------------------------------------------------------------

// The records of a built image, which the engine owns once it has the image.
typedef struct {
    X86ImageBlock *blocks;
    X86ImagePatch *patches;
} BuiltRecords;

static void release_built(void *owner) {
    BuiltRecords *records = owner;
    free(records->blocks);
    free(records->patches);
    free(records);
}

static void release_cached(void *owner) { x86_shadow_host()->cache->release(owner); }

// Makes `bank`, which holds the image's code, one of the engine's, with `records` (the image's block
// records, then its link records, as an entry has them), when guest memory still holds the copy
// the image was made from. Returns 1 with the engine owning `owner` (`release` frees it), or 0
// without changing anything the engine uses.
static int install(const GuestCodeImage *image, const CodeCopy *copy, const ImageHeader *header,
                   const unsigned char *records, unsigned char *bank, void (*release)(void *), void *owner) {
    const X86ImageBlock *blocks = (const X86ImageBlock *)records;
    X86Image installed = {
        .start = image->start, .end = image->end, .bank = bank,
        .blocks = blocks, .block_count = (size_t)header->block_count,
        .patches = (const X86ImagePatch *)(blocks + header->block_count), .patch_count = (size_t)header->patch_count,
        .release = release, .owner = owner,
    };
    X86BankUse use = {bank, (size_t)header->code_bytes, (size_t)header->cell_bytes, image->start,
                      !header->relocatable};
    x86_shadow_lock();
    // The bank is adopted last: nothing undoes that.
    int done = x86_shadow_bank_count() < X86_MAX_BANKS - X86_RUNTIME_BANKS && copy_current(copy) &&
               !x86_shadow_add_image(&installed);
    if (done && x86_shadow_adopt_bank(&use) < 0) // cannot fail with a bank to spare: the process cannot go on
        x86_shadow_host()->fault(image->start, X86_SHADOW_FAULT_INTERNAL);
    x86_shadow_unlock();
    return done;
}

// The image's translation: from the host's cache when it holds it, else, when `translate`, made
// now and stored there.
static size_t image_translation(const GuestCodeImage *image, int translate) {
    const X86ShadowHost *host = x86_shadow_host();
    const ContentCache *cache = host->cache;
    // Images are not worth the last banks, which code translated at run time needs.
    CodeCopy copy;
    if (host->mode != X86_SHADOW_AHEAD_OF_TIME || x86_shadow_bank_count() >= X86_MAX_BANKS - X86_RUNTIME_BANKS ||
        copy_code(image, &copy))
        return 0;
    unsigned char key[SHA256_DIGEST_BYTES] = {0};
    if (cache) image_key(image, &copy, key);

    ImageHeader header = {0};
    unsigned char *bank = NULL;
    void *handle = NULL;
    const void *cached;
    size_t size = 0;
    int installed = 0, loaded = 0, translated = 0;
    if (cache && !cache->load(X86_SHADOW_CACHE_KIND, key, &cached, &size, &handle)) {
        loaded = !validate(&copy, cached, size, key, &header) && (bank = place_entry(&header, cached, handle));
        installed = loaded && install(image, &copy, &header, (const unsigned char *)cached + sizeof(header), bank,
                                      release_cached, handle);
        if (!installed) cache->release(handle);
    }
    Build build = {0};
    if (!loaded && translate && !build_image(image, &copy, &build)) {
        translated = 1;
        unsigned char *entry = cache ? serialize(key, &build, &size) : NULL;
        if (entry) {
            cache->store(X86_SHADOW_CACHE_KIND, key, entry, size);
            free(entry);
            x86_shadow_lock_engine();
            ++x86_shadow_stats_mut()->image_cache_stores;
            x86_shadow_unlock_engine();
        }
        header = (ImageHeader){.code_bytes = build.code_bytes, .cell_bytes = build.cell_bytes,
                               .block_count = build.block_count, .patch_count = build.patch_count,
                               .relocatable = !build.guest_relative};
        // The engine takes the records as an entry has them: the links right after the blocks.
        BuiltRecords *records = malloc(sizeof(*records));
        X86ImageBlock *both = records ? realloc(build.blocks, build.block_count * sizeof(X86ImageBlock) +
                                                                  build.patch_count * sizeof(X86ImagePatch))
                                      : NULL;
        if (both) {
            build.blocks = NULL; // the records' now
            memcpy(both + build.block_count, build.patches, build.patch_count * sizeof(X86ImagePatch));
            *records = (BuiltRecords){both, NULL};
            installed = install(image, &copy, &header, (const unsigned char *)both, build.bank, release_built, records);
            if (!installed) release_built(records);
        } else {
            free(records);
        }
    }
    free_build(&build);
    free_copy(&copy);
    if (installed) {
        x86_shadow_lock_engine();
        X86ShadowStats *stats = x86_shadow_stats_mut();
        ++stats->images;
        stats->image_blocks += header.block_count;
        stats->image_cache_hits += loaded;
        if (loaded && cache->map) stats->image_bytes_mapped += header.code_bytes;
        x86_shadow_unlock_engine();
    }
    size_t blocks = installed ? (size_t)header.block_count : 0;
    if (host->trace)
        fprintf(stderr, "elfrun-x86-shadow: image %#llx-%#llx: %zu blocks %s\n", (unsigned long long)image->start,
                (unsigned long long)image->end, blocks,
                installed ? (loaded ? "loaded from the cache" : "translated ahead of time")
                          : (loaded || translated ? "not installed" : "left to run time"));
    return blocks;
}

size_t x86_shadow_translate_image(const GuestCodeImage *image) { return image_translation(image, 1); }

size_t x86_shadow_load_image(const GuestCodeImage *image) { return image_translation(image, 0); }

// ---- Images the guest maps -------------------------------------------------------------------------

typedef struct MappedImage {
    struct MappedImage *next;
    GuestCodeImage image;
    uint64_t entries[];
} MappedImage;

// Noted by x86_shadow_image_mapped, oldest first; under the engine's lock.
static struct {
    MappedImage *first, **last;
} mapped;

void x86_shadow_image_mapped(const GuestCodeImage *image) {
    MappedImage *note = malloc(sizeof(*note) + image->entry_count * sizeof(note->entries[0]));
    if (!note) return; // translated at run time instead
    memcpy(note->entries, image->entries, image->entry_count * sizeof(note->entries[0]));
    note->next = NULL;
    note->image = (GuestCodeImage){image->start, image->end, note->entries, image->entry_count};
    x86_shadow_lock_engine();
    if (!mapped.first) mapped.last = &mapped.first;
    // x86_shadow_translate_mapped looks at mapped.first without the lock.
    __atomic_store_n(mapped.last, note, __ATOMIC_RELEASE);
    mapped.last = &note->next;
    x86_shadow_unlock_engine();
}

void x86_shadow_translate_mapped(void) {
    while (__atomic_load_n(&mapped.first, __ATOMIC_ACQUIRE)) {
        x86_shadow_lock_engine();
        MappedImage *note = mapped.first;
        if (note) __atomic_store_n(&mapped.first, note->next, __ATOMIC_RELAXED);
        x86_shadow_unlock_engine();
        if (!note) return; // another thread took it
        x86_shadow_translate_image(&note->image);
        free(note);
    }
}

void x86_shadow_forget_mapped_locked(void) {
    while (mapped.first) {
        MappedImage *note = mapped.first;
        __atomic_store_n(&mapped.first, note->next, __ATOMIC_RELAXED);
        free(note);
    }
}

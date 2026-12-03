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
// translated or loaded.
//
// Cold and warm. An image the cache holds is loaded and installed before the guest goes on, which
// costs little however large it is (below). One the cache does not hold is translated on the
// engine's own host thread (X86ShadowHost.start_thread), one image after another, while the guest
// goes on and the engine translates the blocks it reaches as the shadow engine does; the image is
// installed as soon as it is done, under the lock and only if guest memory still holds what was
// copied, and stored in the cache. Blocks translated at run time meanwhile stay in use, the image's
// serve the rest. When the process ends first (x86_shadow_finish_images), the images left are
// finished in a copy of the process that outlives it (X86ShadowHost.run_apart), so the next run
// finds them; a host that cannot make one waits for them. So a short program costs about what it
// costs the shadow engine the first time, and the next run loads everything. In
// X86_SHADOW_AHEAD_OF_TIME_WAIT (aot-wait), or without a thread or a cache, the guest waits for each
// image's translation before it goes on, as it first did.
//
// Each image's bank is saved through the host's cache under a key that covers everything the
// translation depends on: the translator and format versions and the translator's build identity
// (X86_TRANSLATOR_BUILD), the instruction policy (with the instruction set the guest is held to:
// a baseline's translations differ from the host's), the entry points, and the size, permissions and contents of the image's read-only executable
// regions, all relative to the image's start: not where the image is. The translation is position
// independent (X86TranslateRequest.relocations): calls push their return address from a literal,
// and each place in the code that holds a guest address, an address in the bank or the distance
// between the two is listed in the entry (X86Relocation). The records name guest code by its
// offset in the image. So one entry serves the image at any address: the same library in another
// program, at another address after the guest's layout changed, or in a Windows worker's layout.
// An entry loaded where it was made (the same program again) is used as it is; at another address
// its bank goes where it keeps the distance to the image that it had, and only the listed places
// change, so RIP-relative operands keep their disp32 (an entry made with its bank out of their
// reach rewrites every one through a register, and goes anywhere). Branches out of the bank go
// through the engine and are linked at run time, never saved; links between its blocks and to its
// stubs are relative to the bank, which moves as a whole.
//
// An entry is its header, its block records (by guest offset), link records and relocations, and
// then its code from the bank's start, at an offset that is a multiple of X86_CODE_COMMIT_STEP and
// up to the end of the entry. A host that can (ContentCache.map) maps the code instead of copying
// it, so that processes running the same image share the pages nothing writes, and only the pages
// the guest runs are ever read; the engine keeps using the records where the host's view of the
// entry has them. A load checks the header and the records completely (their digest, their order,
// and that every block and relocation is in the image's code and the bank's) but not the code: an
// entry is only ever written whole, by this engine, into the user's own cache, under a new name
// that replaces the old one (host/posix/content_cache.h), and hashing all of a large library's code
// on every start would cost more than the entry saves. Each process writes its own bank header
// (the stubs reach its own engine), so the first page is always its own; links made at run time
// and relocations copy the pages they patch.

#include "x86_64_internal.h"
#include "../../core/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE_FORMAT = 5 };

// The translator's build identity: a hash of the engine's and the translator's sources, which the
// build defines from runtime/sources.txt ("identity" in [shadow-x86_64], tools/sources.sh). An
// entry another build wrote is a miss even when nobody bumped X86_TRANSLATOR_VERSION or
// IMAGE_FORMAT for a change to the code it emits or to the bank's layout.
#ifndef X86_TRANSLATOR_BUILD
#error "X86_TRANSLATOR_BUILD is defined by the build (runtime_cflags in tools/sources.sh)"
#endif

static const char image_magic[8] = {'E', 'L', 'F', 'R', 'X', '8', '6', 'I'};

typedef struct {
    char magic[8];
    uint32_t format;
    uint32_t translator;
    uint64_t translator_build; // X86_TRANSLATOR_BUILD
    unsigned char key[SHA256_DIGEST_BYTES];
    // Where the image and the bank were when the code was translated: the relocations' base.
    uint64_t guest_start;
    uint64_t bank_address;
    uint64_t far_rip_relative; // X86TranslateRequest.far_rip_relative
    uint64_t code_offset; // where the code starts in the entry
    uint64_t code_bytes;  // the start of the bank, its stubs included
    uint64_t cell_bytes; // indirect branch cells at the bank's end, which start empty
    uint64_t block_count;
    uint64_t patch_count;
    uint64_t relocation_count;
    unsigned char records_digest[SHA256_DIGEST_BYTES]; // of the block and link records and relocations
} ImageHeader;

// The records follow the header, aligned as the engine reads them in place: blocks, links, then
// relocations, each a uint32_t: its offset in the bank times 4, plus its X86RelocationKind.
_Static_assert(sizeof(ImageHeader) % 8 == 0 && sizeof(X86ImageBlock) % 8 == 0 && sizeof(X86ImagePatch) % 8 == 0,
               "image records");
_Static_assert(X86_BANK_BYTES <= (1u << 30) && X86_RELOCATION_KINDS <= 4, "relocation records");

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

// The image's key: what its translation depends on, with every guest address taken from the
// image's start, so that the image has the same key wherever it is.
static void image_key(const GuestCodeImage *image, const CodeCopy *copy, unsigned char key[SHA256_DIGEST_BYTES]) {
    const X86ShadowHost *host = x86_shadow_host();
    Sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, image_magic, sizeof(image_magic));
    hash_u64(&hash, IMAGE_FORMAT);
    hash_u64(&hash, X86_TRANSLATOR_VERSION);
    hash_u64(&hash, X86_TRANSLATOR_BUILD);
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
    hash_u64(&hash, image->end - image->start);
    hash_u64(&hash, image->entry_count);
    for (size_t i = 0; i < image->entry_count; ++i) hash_u64(&hash, image->entries[i] - image->start);
    for (size_t i = 0; i < copy->count; ++i) {
        const CodeRange *range = &copy->ranges[i];
        hash_u64(&hash, range->start - image->start);
        hash_u64(&hash, range->end - image->start);
        hash_u64(&hash, range->permissions);
        sha256_update(&hash, copy->bytes + range->offset, (size_t)(range->end - range->start));
    }
    sha256_final(&hash, key);
}

// Gives back a bank the engine has not adopted.
static void release_bank(unsigned char *bank) {
    const X86ShadowHost *host = x86_shadow_host();
    if (bank && host->release_code) host->release_code(bank, X86_BANK_BYTES);
}

// ---- Translating the image into a bank of its own ---------------------------------------------------

// Makes room for `more` items in a growable array; 0, or -1 without memory.
static int grow(void **items, size_t *capacity, size_t count, size_t more, size_t size) {
    if (count + more <= *capacity) return 0;
    size_t larger = *capacity ? *capacity : 256;
    while (larger < count + more) larger *= 2;
    void *grown = realloc(*items, larger * size);
    if (!grown) return -1;
    *items = grown;
    *capacity = larger;
    return 0;
}

// The blocks built so far by guest offset: an open-addressing table of indices into Build.blocks
// plus one (0: free).
typedef struct {
    uint32_t *slots;
    size_t mask;
} BlockIndex;

typedef struct {
    const CodeCopy *copy;
    uint64_t start; // the image's
    unsigned char *bank;
    int far_rip_relative;
    size_t code_bytes, cell_bytes, committed_low, committed_high;
    X86ImageBlock *blocks;
    size_t block_count, block_capacity;
    X86ImagePatch *patches;
    size_t patch_count, patch_capacity;
    uint32_t *relocations;
    size_t relocation_count, relocation_capacity;
    BlockIndex index;
} Build;

static size_t slot_of(const BlockIndex *index, uint64_t guest_offset) {
    return (size_t)((guest_offset * UINT64_C(0x9e3779b97f4a7c15)) >> 40) & index->mask;
}

static const X86ImageBlock *built_block(const Build *build, uint64_t guest_rip) {
    if (!build->index.slots) return NULL;
    uint64_t offset = guest_rip - build->start;
    for (size_t at = slot_of(&build->index, offset);; at = (at + 1) & build->index.mask) {
        uint32_t slot = build->index.slots[at];
        if (!slot) return NULL;
        if (build->blocks[slot - 1].guest_offset == offset) return &build->blocks[slot - 1];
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
            size_t at = slot_of(index, build->blocks[i].guest_offset);
            while (slots[at]) at = (at + 1) & index->mask;
            slots[at] = (uint32_t)(i + 1);
        }
    }
    if (build->block_count >= UINT32_MAX - 1 ||
        grow((void **)&build->blocks, &build->block_capacity, build->block_count, 1, sizeof(*build->blocks)))
        return -1;
    build->blocks[build->block_count++] = *block;
    size_t at = slot_of(index, block->guest_offset);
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
    if (grow((void **)&list->items, &list->capacity, list->count, 1, sizeof(*list->items))) return -1;
    list->items[list->count++] = value;
    return 0;
}

// Translates the block at guest_rip, in the copy, at the end of the bank's code, position
// independent. NULL when the bank has no room or the translator cannot.
static const X86ImageBlock *build_block(Build *build, uint64_t guest_rip, X86TranslateResult *res) {
    const CodeRange *range = code_at(build->copy, guest_rip);
    if (!range || !x86_shadow_fits(build->code_bytes, build->cell_bytes, X86_MAX_BLOCK_BYTES, 8 * X86_MAX_BLOCK_CELLS))
        return NULL;
    uint64_t left = range->end - guest_rip;
    size_t avail = left > 1024 ? 1024 : (size_t)left; // as for blocks translated at run time
    unsigned char *dst = build->bank + build->code_bytes;
    X86Relocation relocations[X86_MAX_BLOCK_RELOCATIONS];
    X86TranslateRequest req =
        x86_shadow_request(build->bank, build->cell_bytes, (uintptr_t)dst, guest_rip,
                           build->copy->bytes + range->offset + (guest_rip - range->start), avail, 1);
    req.relocations = relocations;
    req.far_rip_relative = build->far_rip_relative;
    *res = (X86TranslateResult){0};
    if (x86_64_translate_block(&req, res)) return NULL;
    size_t code_bytes = (res->code_bytes + 15u) & ~(size_t)15u, cell_bytes = 8 * res->cell_count;
    X86ImageBlock block = {.guest_offset = guest_rip - build->start, .code_offset = build->code_bytes,
                           .guest_bytes = (uint32_t)res->guest_bytes, .code_bytes = (uint32_t)res->code_bytes};
    if (x86_shadow_commit(build->bank, &build->committed_low, &build->committed_high, build->code_bytes + code_bytes,
                          build->cell_bytes + cell_bytes) ||
        grow((void **)&build->relocations, &build->relocation_capacity, build->relocation_count,
             res->relocation_count, sizeof(*build->relocations)) ||
        add_built(build, &block)) {
        free(res->code);
        return NULL;
    }
    for (size_t i = 0; i < res->relocation_count; ++i)
        build->relocations[build->relocation_count++] =
            (uint32_t)((build->code_bytes + relocations[i].offset) << 2 | relocations[i].kind);
    x86_shadow_empty_cells(build->bank, X86_BANK_BYTES - build->cell_bytes - cell_bytes,
                           X86_BANK_BYTES - build->cell_bytes);
    build->cell_bytes += cell_bytes;
    memcpy(x86_shadow_writable(dst, res->code_bytes), res->code, res->code_bytes);
    free(res->code);
    res->code = NULL;
    build->code_bytes += code_bytes;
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
        grow((void **)&build->patches, &build->patch_capacity, build->patch_count, 1, sizeof(*build->patches)))
        return;
    build->patches[build->patch_count++] = (X86ImagePatch){.site_offset = site_offset,
                                                           .target_offset = target_rip - build->start,
                                                           .target_bytes = target->guest_bytes, .orig_rel32 = orig_rel};
    memcpy(x86_shadow_writable(site + 1, 4), &rel, 4);
}

static int by_guest_offset(const void *a, const void *b) {
    uint64_t x = ((const X86ImageBlock *)a)->guest_offset, y = ((const X86ImageBlock *)b)->guest_offset;
    return x < y ? -1 : x > y;
}

static void free_build(Build *build) {
    free(build->blocks);
    free(build->patches);
    free(build->relocations);
    free(build->index.slots);
    *build = (Build){0};
}

// Translates every block of the image reachable from its entries into a new bank near it, then
// links the direct branches between them. Returns 0 with at least one block, ordered by guest
// offset, or -1 with nothing to free.
static int build_image(const GuestCodeImage *image, const CodeCopy *copy, Build *build) {
    *build = (Build){.copy = copy, .start = image->start, .code_bytes = X86_BANK_HEADER_BYTES};
    build->bank = x86_shadow_allocate_bank((uintptr_t)image->start);
    if (!build->bank) return -1;
    // RIP-relative operands keep a disp32 when the bank is near the image (it usually is), and are
    // all rewritten when it is not.
    uint64_t distance = (uintptr_t)build->bank > image->start ? (uintptr_t)build->bank - image->start
                                                               : image->start - (uintptr_t)build->bank;
    build->far_rip_relative = distance > (UINT64_C(1) << 30);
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
    if (!build->block_count) {
        release_bank(build->bank);
        free_build(build);
        return -1;
    }
    qsort(build->blocks, build->block_count, sizeof(*build->blocks), by_guest_offset);
    return 0;
}

// Where the code starts in an entry with these records.
static uint64_t code_offset(uint64_t block_count, uint64_t patch_count, uint64_t relocation_count) {
    uint64_t records = sizeof(ImageHeader) + block_count * sizeof(X86ImageBlock) +
                       patch_count * sizeof(X86ImagePatch) + relocation_count * sizeof(uint32_t);
    return (records + X86_CODE_COMMIT_STEP - 1) / X86_CODE_COMMIT_STEP * X86_CODE_COMMIT_STEP;
}

// The built bank as a cache entry: its code, and the blocks, links and relocations in it.
static unsigned char *serialize(const unsigned char key[SHA256_DIGEST_BYTES], const Build *build, size_t *size_out) {
    uint64_t offset = code_offset(build->block_count, build->patch_count, build->relocation_count);
    size_t size = (size_t)offset + build->code_bytes;
    unsigned char *data = calloc(1, size);
    if (!data) return NULL;
    ImageHeader header = {
        .format = IMAGE_FORMAT,
        .translator = X86_TRANSLATOR_VERSION,
        .translator_build = X86_TRANSLATOR_BUILD,
        .guest_start = build->start,
        .bank_address = (uintptr_t)build->bank,
        .far_rip_relative = (uint64_t)build->far_rip_relative,
        .code_offset = offset,
        .code_bytes = build->code_bytes,
        .cell_bytes = build->cell_bytes,
        .block_count = build->block_count,
        .patch_count = build->patch_count,
        .relocation_count = build->relocation_count,
    };
    memcpy(header.magic, image_magic, sizeof(image_magic));
    memcpy(header.key, key, SHA256_DIGEST_BYTES);
    unsigned char *cursor = data + sizeof(header);
    memcpy(cursor, build->blocks, build->block_count * sizeof(X86ImageBlock));
    cursor += build->block_count * sizeof(X86ImageBlock);
    memcpy(cursor, build->patches, build->patch_count * sizeof(X86ImagePatch));
    cursor += build->patch_count * sizeof(X86ImagePatch);
    memcpy(cursor, build->relocations, build->relocation_count * sizeof(uint32_t));
    memcpy(data + offset, build->bank, build->code_bytes);
    sha256(data + sizeof(header), (size_t)offset - sizeof(header), header.records_digest);
    memcpy(data, &header, sizeof(header));
    *size_out = size;
    return data;
}

// ---- Loading an entry from the cache ---------------------------------------------------------------

// The bytes a relocation of each kind changes.
static size_t relocation_bytes(unsigned kind) { return kind == X86_RELOCATION_GUEST_DISP32 ? 4 : 8; }

// Checks a cached entry's header and records completely before any of it is used. Returns 0 with
// its header.
static int validate(const GuestCodeImage *image, const CodeCopy *copy, const unsigned char *data, size_t size,
                    const unsigned char key[SHA256_DIGEST_BYTES], ImageHeader *out) {
    ImageHeader header;
    if (size < sizeof(header)) return -1;
    memcpy(&header, data, sizeof(header));
    if (memcmp(header.magic, image_magic, sizeof(image_magic)) || header.format != IMAGE_FORMAT ||
        header.translator != X86_TRANSLATOR_VERSION || header.translator_build != X86_TRANSLATOR_BUILD ||
        memcmp(header.key, key, SHA256_DIGEST_BYTES))
        return -1;
    if (header.code_bytes < X86_BANK_HEADER_BYTES || header.code_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP ||
        header.cell_bytes % 8 || header.cell_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP - header.code_bytes ||
        !header.block_count || header.block_count > X86_BANK_BYTES || header.patch_count > X86_BANK_BYTES ||
        header.relocation_count > X86_BANK_BYTES || header.far_rip_relative > 1 ||
        header.code_offset != code_offset(header.block_count, header.patch_count, header.relocation_count) ||
        size != header.code_offset + header.code_bytes)
        return -1;
    unsigned char digest[SHA256_DIGEST_BYTES];
    sha256(data + sizeof(header), (size_t)header.code_offset - sizeof(header), digest);
    if (memcmp(digest, header.records_digest, sizeof(digest))) return -1;
    const X86ImageBlock *blocks = (const X86ImageBlock *)(data + sizeof(header));
    uint64_t image_bytes = image->end - image->start;
    for (uint64_t i = 0; i < header.block_count; ++i) {
        const X86ImageBlock *b = &blocks[i];
        if (b->code_offset < X86_BANK_HEADER_BYTES || b->code_offset > header.code_bytes ||
            b->code_bytes > header.code_bytes - b->code_offset || b->code_bytes <= X86_BLOCK_HEADER_BYTES ||
            !b->guest_bytes || b->guest_offset >= image_bytes || !code_at(copy, image->start + b->guest_offset) ||
            (i && b->guest_offset <= blocks[i - 1].guest_offset))
            return -1;
    }
    const X86ImagePatch *patches = (const X86ImagePatch *)(blocks + header.block_count);
    for (uint64_t i = 0; i < header.patch_count; ++i)
        if (patches[i].site_offset < X86_BANK_HEADER_BYTES || patches[i].site_offset > header.code_bytes - 5)
            return -1;
    const uint32_t *relocations = (const uint32_t *)(patches + header.patch_count);
    for (uint64_t i = 0; i < header.relocation_count; ++i) {
        uint32_t at = relocations[i] >> 2, kind = relocations[i] & 3;
        if (kind >= X86_RELOCATION_KINDS || at < X86_BANK_HEADER_BYTES ||
            at > header.code_bytes - relocation_bytes(kind))
            return -1;
    }
    *out = header;
    return 0;
}

static void add_u64(unsigned char *at, uint64_t delta) {
    uint64_t value;
    memcpy(&value, at, sizeof(value));
    value += delta;
    memcpy(at, &value, sizeof(value));
}

// Fixes up the code in `bank`, made for the image at header->guest_start and the bank at
// header->bank_address, for the image at guest_start: each block's header and each relocation.
// Returns 0, or -1 when a RIP-relative operand cannot reach its guest address from here.
static int relocate(unsigned char *bank, const ImageHeader *header, const X86ImageBlock *blocks,
                    const uint32_t *relocations, uint64_t guest_start) {
    uint64_t guest_delta = guest_start - header->guest_start, bank_delta = (uintptr_t)bank - header->bank_address;
    if (!guest_delta && !bank_delta) return 0;
    // Every block's header changes, so every page of the code does: all of it through the writable
    // view (a cache entry's pages become this process's own).
    unsigned char *code = bank;
    bank = x86_shadow_writable(code, (size_t)header->code_bytes);
    for (uint64_t i = 0; i < header->relocation_count; ++i) {
        unsigned char *at = bank + (relocations[i] >> 2);
        switch (relocations[i] & 3) {
        case X86_RELOCATION_GUEST64: add_u64(at, guest_delta); break;
        case X86_RELOCATION_BANK64: add_u64(at, bank_delta); break;
        default: { // X86_RELOCATION_GUEST_DISP32
            int32_t disp;
            memcpy(&disp, at, sizeof(disp));
            int64_t moved = (int64_t)disp + (int64_t)(guest_delta - bank_delta);
            if (moved < INT32_MIN || moved > INT32_MAX) return -1;
            disp = (int32_t)moved;
            memcpy(at, &disp, sizeof(disp));
        }
        }
    }
    for (uint64_t i = 0; i < header->block_count; ++i) {
        add_u64(bank + blocks[i].code_offset, 0 - guest_delta); // x86_table_key
        add_u64(bank + blocks[i].code_offset + 8, bank_delta);  // the entry's address
    }
    return 0;
}

// Puts a cached entry's code in a bank for the image, and fixes it up when the image or the bank is
// elsewhere than when it was made. The bank goes where it keeps its distance to the image, else
// near it (any address for an entry with every RIP-relative operand rewritten). Returns the bank,
// or NULL.
static unsigned char *place_entry(const GuestCodeImage *image, const ImageHeader *header, const unsigned char *data,
                                  void *handle) {
    const X86ShadowHost *host = x86_shadow_host();
    // The same bound as x86_shadow_allocate_bank's: a host can place a bank above the user address
    // space when asked to (wine maps a section view there on a host with 5-level paging), where it
    // cannot be committed.
    uint64_t hint = header->bank_address + (image->start - header->guest_start);
    unsigned char *bank = hint < UINT64_C(0x00007fff00000000) ? host->allocate_code((uintptr_t)hint, X86_BANK_BYTES)
                                                               : NULL;
    if (!bank) bank = x86_shadow_allocate_bank((uintptr_t)image->start);
    if (!bank) return NULL;
    int placed;
    if (host->cache->map) {
        placed = !host->cache->map(handle, header->code_offset, bank, (size_t)header->code_bytes);
    } else {
        // The bank's header is this process's own (x86_shadow_adopt_bank writes it); the blocks follow.
        size_t low = 0, high = 0, size = (size_t)header->code_bytes - X86_BANK_HEADER_BYTES;
        placed = !x86_shadow_commit(bank, &low, &high, (size_t)header->code_bytes, 0);
        if (placed)
            memcpy(x86_shadow_writable(bank + X86_BANK_HEADER_BYTES, size),
                   data + header->code_offset + X86_BANK_HEADER_BYTES, size);
    }
    const X86ImageBlock *blocks = (const X86ImageBlock *)(data + sizeof(*header));
    const uint32_t *relocations = (const uint32_t *)((const X86ImagePatch *)(blocks + header->block_count) +
                                                     header->patch_count);
    if (!placed || relocate(bank, header, blocks, relocations, image->start)) {
        release_bank(bank);
        return NULL;
    }
    return bank;
}

// ---- Installing an image ---------------------------------------------------------------------------

// The records of a built image, which the engine owns once it has the image.
typedef struct {
    X86ImageBlock *blocks;
} BuiltRecords;

static void release_built(void *owner) {
    BuiltRecords *records = owner;
    free(records->blocks);
    free(records);
}

static void release_cached(void *owner) { x86_shadow_host()->cache->release(owner); }

// Makes `bank`, which holds the image's code, one of the engine's, with `records` (the image's block
// records, then its link records, as an entry has them), when guest memory still holds the copy
// the image was made from. Returns 1 with the engine owning `owner` (`release` frees it), or 0
// without changing anything the engine uses: the bank is still the caller's.
static int install(const GuestCodeImage *image, const CodeCopy *copy, const ImageHeader *header,
                   const unsigned char *records, unsigned char *bank, void (*release)(void *), void *owner) {
    const X86ImageBlock *blocks = (const X86ImageBlock *)records;
    X86Image installed = {
        .start = image->start, .end = image->end, .bank = bank,
        .blocks = blocks, .block_count = (size_t)header->block_count,
        .patches = (const X86ImagePatch *)(blocks + header->block_count), .patch_count = (size_t)header->patch_count,
        .far_rip_relative = (int)header->far_rip_relative,
        .release = release, .owner = owner,
    };
    X86BankUse use = {bank, (size_t)header->code_bytes, (size_t)header->cell_bytes, image->start, 0};
    x86_shadow_lock();
    // The bank is adopted last: nothing undoes that.
    int done = x86_shadow_bank_count() < X86_MAX_BANKS - X86_RUNTIME_BANKS && copy_current(copy) &&
               !x86_shadow_add_image(&installed);
    if (done && x86_shadow_adopt_bank(&use) < 0) // cannot fail with a bank to spare: the process cannot go on
        x86_shadow_host()->fault(image->start, X86_SHADOW_FAULT_INTERNAL);
    x86_shadow_unlock();
    return done;
}

static void trace_image(const GuestCodeImage *image, size_t blocks, const char *state) {
    if (x86_shadow_host()->trace)
        fprintf(stderr, "elfrun-x86-shadow: image %#llx-%#llx: %zu blocks %s\n", (unsigned long long)image->start,
                (unsigned long long)image->end, blocks, state);
}

static void count_installed(const ImageHeader *header, int loaded, int relocated, int background) {
    x86_shadow_lock_engine();
    X86ShadowStats *stats = x86_shadow_stats_mut();
    ++stats->images;
    stats->image_blocks += header->block_count;
    stats->image_cache_hits += loaded;
    stats->image_relocations += relocated;
    stats->image_background += background;
    if (loaded && x86_shadow_host()->cache->map) stats->image_bytes_mapped += header->code_bytes;
    x86_shadow_unlock_engine();
}

// Installs the image's entry from the host's cache. Returns its blocks when it is installed; 0, a
// miss, with nothing to undo.
static size_t load_entry(const GuestCodeImage *image, const CodeCopy *copy, const unsigned char key[SHA256_DIGEST_BYTES]) {
    const ContentCache *cache = x86_shadow_host()->cache;
    const void *cached;
    size_t size = 0;
    void *handle = NULL;
    if (!cache || cache->load(X86_SHADOW_CACHE_KIND, key, &cached, &size, &handle)) return 0;
    ImageHeader header;
    unsigned char *bank = NULL;
    int installed = !validate(image, copy, cached, size, key, &header) &&
                    (bank = place_entry(image, &header, cached, handle)) &&
                    install(image, copy, &header, (const unsigned char *)cached + sizeof(header), bank, release_cached,
                            handle);
    if (!installed) {
        release_bank(bank);
        cache->release(handle);
        if (bank) trace_image(image, (size_t)header.block_count, "not installed");
        return 0;
    }
    count_installed(&header, 1, image->start != header.guest_start, 0);
    trace_image(image, (size_t)header.block_count, "loaded from the cache");
    return (size_t)header.block_count;
}

// Whether the host's cache has the entry.
static int cached(const unsigned char key[SHA256_DIGEST_BYTES]) {
    const ContentCache *cache = x86_shadow_host()->cache;
    const void *data;
    size_t size;
    void *handle;
    if (!cache || cache->load(X86_SHADOW_CACHE_KIND, key, &data, &size, &handle)) return 0;
    cache->release(handle);
    return 1;
}

// Translates the image now, stores it in the host's cache, and installs it unless `install_it` is
// 0. `state` names how, for the trace. Returns the blocks installed.
static size_t translate_entry(const GuestCodeImage *image, const CodeCopy *copy,
                              const unsigned char key[SHA256_DIGEST_BYTES], int install_it, int background) {
    const ContentCache *cache = x86_shadow_host()->cache;
    Build build;
    if (build_image(image, copy, &build)) {
        trace_image(image, 0, "left to run time");
        return 0;
    }
    // The entry is made before the engine has the bank, which links it at run time.
    size_t size = 0;
    unsigned char *entry = cache ? serialize(key, &build, &size) : NULL;
    ImageHeader header = {.code_bytes = build.code_bytes, .cell_bytes = build.cell_bytes,
                          .block_count = build.block_count, .patch_count = build.patch_count,
                          .guest_start = build.start, .bank_address = (uintptr_t)build.bank,
                          .far_rip_relative = (uint64_t)build.far_rip_relative};
    int installed = 0;
    if (install_it) {
        // The engine takes the records as an entry has them: the links right after the blocks.
        BuiltRecords *records = malloc(sizeof(*records));
        X86ImageBlock *both = records ? realloc(build.blocks, build.block_count * sizeof(X86ImageBlock) +
                                                                  build.patch_count * sizeof(X86ImagePatch))
                                      : NULL;
        if (both) {
            build.blocks = NULL; // the records' now
            memcpy(both + build.block_count, build.patches, build.patch_count * sizeof(X86ImagePatch));
            records->blocks = both;
            installed = install(image, copy, &header, (const unsigned char *)both, build.bank, release_built, records);
            if (!installed) release_built(records);
        } else {
            free(records);
        }
    }
    if (!installed) release_bank(build.bank);
    if (entry) {
        cache->store(X86_SHADOW_CACHE_KIND, key, entry, size);
        free(entry);
        x86_shadow_lock_engine();
        ++x86_shadow_stats_mut()->image_cache_stores;
        x86_shadow_unlock_engine();
    }
    free_build(&build);
    if (installed) count_installed(&header, 0, 0, background);
    if (install_it)
        trace_image(image, (size_t)header.block_count,
                    !installed ? "not installed" : background ? "translated in the background" : "translated ahead of time");
    return installed ? (size_t)header.block_count : 0;
}

// ---- Translating on the engine's thread ------------------------------------------------------------

// An image to translate apart from the guest, with the copy and key its translation was looked up
// with.
typedef struct Job {
    struct Job *next;
    GuestCodeImage image;
    CodeCopy copy;
    unsigned char key[SHA256_DIGEST_BYTES];
    uint64_t entries[];
} Job;

// Under the engine's lock.
static struct {
    Job *first, **last; // waiting, oldest first
    Job *current;       // being translated
    int running;        // a thread works through the jobs: the engine's, or one finishing them
    // x86_shadow_finish_images is making a copy of the process (run_apart), which keeps the jobs;
    // in that copy, `finishing`: what it translates is not installed.
    int apart, finishing;
} jobs;

static void free_job(Job *job) {
    free_copy(&job->copy);
    free(job);
}

// Works through the jobs until there are none; then the thread is done.
static void run_jobs(void) {
    for (;;) {
        x86_shadow_lock_engine();
        Job *job = jobs.first;
        if (job) {
            jobs.first = job->next;
            if (!jobs.first) jobs.last = &jobs.first;
        } else {
            jobs.running = 0;
            x86_shadow_wake_locked();
        }
        jobs.current = job;
        int install_it = !jobs.finishing;
        x86_shadow_unlock_engine();
        if (!job) return;
        // Another process, or this one before the copy, may have stored it meanwhile.
        if (install_it ? !load_entry(&job->image, &job->copy, job->key) : !cached(job->key))
            translate_entry(&job->image, &job->copy, job->key, install_it, 1);
        x86_shadow_lock_engine();
        jobs.current = NULL;
        x86_shadow_unlock_engine();
        free_job(job);
    }
}

static void engine_thread(void *argument) {
    (void)argument;
    run_jobs();
}

// Hands the image, with its copy, to the engine's thread, starting it when it is not at work.
// Returns 0 with the copy the job's, or -1 when the image is to be translated now.
static int queue_job(const GuestCodeImage *image, CodeCopy *copy, const unsigned char key[SHA256_DIGEST_BYTES]) {
    const X86ShadowHost *host = x86_shadow_host();
    Job *job = malloc(sizeof(*job) + image->entry_count * sizeof(job->entries[0]));
    if (!job) return -1;
    memcpy(job->entries, image->entries, image->entry_count * sizeof(job->entries[0]));
    job->next = NULL;
    job->image = (GuestCodeImage){image->start, image->end, job->entries, image->entry_count};
    job->copy = *copy;
    memcpy(job->key, key, SHA256_DIGEST_BYTES);
    x86_shadow_lock_engine();
    if (!jobs.first) jobs.last = &jobs.first;
    *jobs.last = job;
    jobs.last = &job->next;
    int start = !jobs.running;
    jobs.running = 1;
    x86_shadow_unlock_engine();
    *copy = (CodeCopy){0};
    if (host->trace)
        fprintf(stderr, "elfrun-x86-shadow: image %#llx-%#llx: translating in the background\n",
                (unsigned long long)image->start, (unsigned long long)image->end);
    // Without a thread, this one does the work now.
    if (start && host->start_thread(engine_thread, NULL)) run_jobs();
    return 0;
}

// In the copy of the process that finishes the jobs (run_apart): the one the engine's thread was
// at, which the copy does not have, starts again, and none is installed.
static void finish_apart(void *argument) {
    (void)argument;
    x86_shadow_lock_engine();
    if (jobs.current) {
        jobs.current->next = jobs.first;
        if (!jobs.first) jobs.last = &jobs.current->next;
        jobs.first = jobs.current;
        jobs.current = NULL;
    }
    jobs.running = 1;
    jobs.finishing = 1;
    x86_shadow_unlock_engine();
    run_jobs();
}

void x86_shadow_finish_images(void) {
    const X86ShadowHost *host = x86_shadow_host();
    x86_shadow_lock_engine();
    int pending = jobs.running;
    jobs.apart = pending && host->run_apart;
    x86_shadow_unlock_engine();
    if (!pending) return;
    int handed = host->run_apart && !host->run_apart(finish_apart, NULL);
    x86_shadow_lock_engine();
    jobs.apart = 0;
    while (!handed && jobs.running) x86_shadow_wait_locked();
    x86_shadow_unlock_engine();
}

void x86_shadow_fork_child(void) {
    // The engine's thread is the parent's: its jobs stay there, but in a copy made to finish them.
    if (!jobs.apart) {
        while (jobs.first) {
            Job *job = jobs.first;
            jobs.first = job->next;
            free_job(job);
        }
        if (jobs.current) free_job(jobs.current);
        jobs.current = NULL;
        jobs.running = 0;
    }
    x86_shadow_unlock();
}

// ---- Images ------------------------------------------------------------------------------------------

// The images the engine was handed (x86_shadow_each_image), under its lock, newest first; one per
// address range.
typedef struct KnownImage {
    struct KnownImage *next;
    GuestCodeImage image;
    uint64_t entries[];
} KnownImage;

static KnownImage *known;

static void note_image(const GuestCodeImage *image) {
    KnownImage *note = malloc(sizeof(*note) + image->entry_count * sizeof(note->entries[0]));
    if (!note) return;
    memcpy(note->entries, image->entries, image->entry_count * sizeof(note->entries[0]));
    note->image = (GuestCodeImage){image->start, image->end, note->entries, image->entry_count};
    x86_shadow_lock_engine();
    for (KnownImage **at = &known; *at; at = &(*at)->next) {
        if ((*at)->image.start == image->start && (*at)->image.end == image->end) {
            KnownImage *old = *at;
            *at = old->next;
            free(old);
            break;
        }
    }
    note->next = known;
    known = note;
    x86_shadow_unlock_engine();
}

void x86_shadow_each_image(void (*each)(const GuestCodeImage *image, void *context), void *context) {
    x86_shadow_lock_engine();
    for (const KnownImage *note = known; note; note = note->next) each(&note->image, context);
    x86_shadow_unlock_engine();
}

void x86_shadow_forget_images_locked(void) {
    while (known) {
        KnownImage *note = known;
        known = note->next;
        free(note);
    }
}

// The image's translation: from the host's cache when it holds it, else, when `translate`, made
// on the engine's thread (installed when done) or now, and stored there. Returns the blocks
// installed now.
static size_t image_translation(const GuestCodeImage *image, int translate) {
    const X86ShadowHost *host = x86_shadow_host();
    if (host->mode == X86_SHADOW_ON_DEMAND) return 0;
    note_image(image);
    // Images are not worth the last banks, which code translated at run time needs.
    CodeCopy copy;
    if (x86_shadow_bank_count() >= X86_MAX_BANKS - X86_RUNTIME_BANKS || copy_code(image, &copy)) return 0;
    unsigned char key[SHA256_DIGEST_BYTES] = {0};
    if (host->cache) image_key(image, &copy, key);
    size_t blocks = load_entry(image, &copy, key);
    int background = host->mode == X86_SHADOW_AHEAD_OF_TIME && host->start_thread && host->cache;
    if (blocks) {
        // installed
    } else if (!translate) {
        trace_image(image, 0, "left to run time");
    } else if (!background || queue_job(image, &copy, key)) {
        blocks = translate_entry(image, &copy, key, 1, 0);
    }
    free_copy(&copy);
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

// The AArch64 engine's units in a bank, its fingerprint, and images of its translations made ahead
// of time (aarch64_aot.h).

#include "aarch64_aot.h"
#include "arch/aarch64/insn_isa.h"
#include "core/util/sha256.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { AARCH64_SHARE_VERSION = 1, AARCH64_SHARE_CHUNKED_TBI_VERSION = 3 }; // ShadowShareFingerprint.version

// ---- A unit in a bank ---------------------------------------------------------------------------

static size_t unit_layout(const AArch64TranslateResult *res, size_t *padded_out, uint32_t *kind_out,
                          const void **map_out, size_t *offset_bytes_out, size_t *stub_bytes_out) {
    size_t code_bytes = res->code_bytes, padded = (code_bytes + 15u) & ~(size_t)15u;
    uint32_t kind = res->offsets.compact   ? AARCH64_UNIT_COMPACT
                    : res->offsets.words16 ? AARCH64_UNIT_WORDS16
                                           : AARCH64_UNIT_WORDS32;
    const void *map = res->offsets.compact   ? (const void *)res->offsets.compact
                      : res->offsets.words16 ? (const void *)res->offsets.words16
                                             : (const void *)res->offsets.words32;
    size_t offset_bytes = aarch64_unit_offset_bytes(kind), stub_bytes = res->stub_pc_count * sizeof(AArch64LowStubPC);
    *padded_out = padded;
    *kind_out = kind;
    *map_out = map;
    *offset_bytes_out = offset_bytes;
    *stub_bytes_out = stub_bytes;
    return (padded + sizeof(AArch64UnitMeta) + offset_bytes + stub_bytes + 15u) & ~(size_t)15u;
}

static void unit_fill(unsigned char *bytes, size_t size, const AArch64TranslateResult *res,
                      const unsigned char digest[32], size_t padded, uint32_t kind, const void *map,
                      size_t offset_bytes, size_t stub_bytes) {
    size_t code_bytes = res->code_bytes;
    AArch64UnitMeta meta = {.total_bytes = (uint32_t)size, .main_code_bytes = (uint32_t)res->main_code_bytes,
                            .stub_pc_count = (uint32_t)res->stub_pc_count, .offsets = kind};
    memcpy(meta.digest, digest, sizeof(meta.digest));
    memcpy(bytes, res->code, code_bytes);
    if (padded > code_bytes) memset(bytes + code_bytes, 0, padded - code_bytes);
    memcpy(bytes + padded, &meta, sizeof(meta));
    memcpy(bytes + padded + sizeof(meta), map, offset_bytes);
    size_t end = padded + sizeof(meta) + offset_bytes;
    if (stub_bytes) {
        memcpy(bytes + end, res->stub_pcs, stub_bytes);
        end += stub_bytes;
    }
    if (size > end) memset(bytes + end, 0, size - end);
}

size_t aarch64_unit_bytes_into(const AArch64TranslateResult *res, const unsigned char digest[32],
                               unsigned char *buf, size_t cap) {
    size_t padded, offset_bytes, stub_bytes;
    uint32_t kind;
    const void *map;
    size_t size = unit_layout(res, &padded, &kind, &map, &offset_bytes, &stub_bytes);
    if (size > cap) return 0;
    unit_fill(buf, size, res, digest, padded, kind, map, offset_bytes, stub_bytes);
    return size;
}

unsigned char *aarch64_unit_bytes(const AArch64TranslateResult *res, const unsigned char digest[32], size_t *total) {
    size_t padded, offset_bytes, stub_bytes;
    uint32_t kind;
    const void *map;
    size_t size = unit_layout(res, &padded, &kind, &map, &offset_bytes, &stub_bytes);
    unsigned char *bytes = malloc(size);
    if (!bytes) return NULL;
    unit_fill(bytes, size, res, digest, padded, kind, map, offset_bytes, stub_bytes);
    *total = size;
    return bytes;
}

// ---- What the code depends on -------------------------------------------------------------------

// The engine's own part of the fingerprint (share.h, ShadowShareFingerprint.engine).
typedef struct {
    uint8_t counting, has_cpu;
    uint8_t darwin_syscalls, redirect_low_window, fixed_window_bits, fixed_window_tail_bits;
    GuestCpuModel cpu; // what MRS of the ID registers reads (AArch64TranslateRequest.cpu)
} AArch64ShareEngine;
_Static_assert(sizeof(AArch64ShareEngine) <= SHADOW_SHARE_ENGINE_BYTES, "the engine's part of a fingerprint");

void aarch64_share_fingerprint(const AArch64AotTarget *target, int ahead_of_time, ShadowShareFingerprint *out) {
    AArch64ShareEngine own;
    memset(out, 0, sizeof(*out));
    memset(&own, 0, sizeof(own));
    out->format = SHADOW_SHARE_FORMAT;
    out->translator_id = SHADOW_SHARE_AARCH64;
    // The top-byte mask changes only the chunks whose old index included tag bits.
    out->version = target->window == AARCH64_WINDOW_CHUNKED && target->window_shift > AARCH64_TBI_ADDRESS_BITS - 32 ?
                   AARCH64_SHARE_CHUNKED_TBI_VERSION : AARCH64_SHARE_VERSION;
    out->window = (uint8_t)target->window;
    // Only a chunked window's code depends on the size of its chunks.
    out->window_shift = target->window == AARCH64_WINDOW_CHUNKED ? (uint8_t)target->window_shift : 0;
    out->position_independent = 1; // the only code shared (aarch64.c, share_target_locked)
    out->ahead_of_time = ahead_of_time ? 1 : 0;
    if (target->isa) memcpy(&out->isa, target->isa, sizeof(out->isa));
    own.counting = AARCH64_SHADOW_COUNTERS;
    own.darwin_syscalls = target->darwin_syscalls ? 1 : 0;
    own.redirect_low_window = target->redirect_low_window ? 1 : 0;
    own.fixed_window_bits = target->fixed_window_bits;
    own.fixed_window_tail_bits = target->fixed_window_tail_bits;
    if (target->cpu) {
        own.has_cpu = 1;
        memcpy(&own.cpu, target->cpu, sizeof(own.cpu));
    }
    memcpy(out->engine, &own, sizeof(own));
}

// The units the translator's digest is of: one of instructions of every kind the translator rewrites
// (memory, branches in and out, calls, returns, system calls and registers, exclusives, LSE, MRS,
// virtual registers, SIMD loads, literal loads, ADR and ADRP), one of words at random.
static const uint32_t probe_words[] = {
    0xa9bf7bfdu, 0x91000400u, 0xf9400441u, 0xf9000be3u, 0x54ffffc1u, 0xb4000040u, 0x94000100u, 0x17fffe00u,
    0xd63f0120u, 0xd61f0020u, 0xd65f03c0u, 0xd4000001u, 0xc85f7c20u, 0xc8027c20u, 0xf8200041u, 0xc8a07c41u,
    0xd5380000u, 0x10000089u, 0xb0000009u, 0x58000080u, 0x3dc00020u, 0xd50b7520u, 0xd503201fu, 0xd51bd040u,
    0xd53bd040u, 0x91000652u, 0xaa1c03e0u, 0xa8c17bfdu, 0x38616841u, 0x78216841u, 0x9b027c20u, 0x1e602820u,
};

static void hash_translation(Sha256 *hash, const AArch64TranslateRequest *req) {
    AArch64TranslateResult res;
    memset(&res, 0, sizeof(res));
    int made = aarch64_translate_page(req, &res);
    sha256_update(hash, &made, sizeof(made));
    if (made) return;
    sha256_update(hash, res.code, res.code_bytes);
    uint64_t sizes[3] = {res.code_bytes, res.main_code_bytes, res.exit_count};
    sha256_update(hash, sizes, sizeof(sizes));
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) {
        uint32_t offset = aarch64_offset_bytes(&res.offsets, w);
        sha256_update(hash, &offset, sizeof(offset));
    }
    if (res.stub_pc_count) sha256_update(hash, res.stub_pcs, res.stub_pc_count * sizeof(*res.stub_pcs));
    for (size_t i = 0; i < res.exit_count; ++i) {
        uint64_t exit[2] = {res.exits[i].branch_offset, res.exits[i].target_pc};
        sha256_update(hash, exit, sizeof(exit));
    }
    free(res.code);
    aarch64_offset_map_free(res.offsets);
    free(res.stub_pcs);
    free(res.exits);
}

static unsigned char translator_digest[32];
static atomic_int translator_known;

void aarch64_aot_translator(unsigned char digest[32]) {
    if (atomic_load_explicit(&translator_known, memory_order_acquire) == 2) {
        memcpy(digest, translator_digest, 32);
        return;
    }
    // Two threads that come here at once make the same digest.
    uint32_t source[2][FN_CODE_WORDS];
    uint32_t seed = 0x2545f491u;
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) {
        source[0][w] = probe_words[w % (sizeof(probe_words) / sizeof(probe_words[0]))];
        seed = seed * 1664525u + 1013904223u;
        source[1][w] = seed;
    }
    static const struct {
        int window;
        unsigned shift;
    } windows[] = {{AARCH64_WINDOW_NONE, 0}, {AARCH64_WINDOW_LINEAR, 0}, {AARCH64_WINDOW_LINEAR_4G, 0},
                   {AARCH64_WINDOW_CHUNKED, 16}};
    Sha256 hash;
    sha256_init(&hash);
    for (size_t w = 0; w < sizeof(windows) / sizeof(windows[0]); ++w)
        for (size_t u = 0; u < 2; ++u) {
            AArch64TranslateRequest req = {
                .source = source[u], .guest_page = UINT64_C(0x400000) + u * FN_CODE_SIZE,
                .bank_base = (uintptr_t)UINT64_C(0x100000000),
                .shadow_base = (uintptr_t)UINT64_C(0x100000000) + SHADOW_SHARED_HEADER_BYTES,
                .immutable = 1, .ahead_of_time = 1, .window = windows[w].window, .window_shift = windows[w].shift,
            };
            hash_translation(&hash, &req);
        }
    sha256_final(&hash, digest);
    // Kept by the first thread to finish (1 while it writes it, 2 once it is there).
    int none = 0;
    if (atomic_compare_exchange_strong_explicit(&translator_known, &none, 1, memory_order_acq_rel,
                                                memory_order_relaxed)) {
        memcpy(translator_digest, digest, 32);
        atomic_store_explicit(&translator_known, 2, memory_order_release);
    }
}

int aarch64_aot_accepts(const ShadowAotImage *image) {
    unsigned char digest[32];
    aarch64_aot_translator(digest);
    return image->header && image->header->translator_id == SHADOW_SHARE_AARCH64 &&
           !memcmp(image->header->translator, digest, sizeof(digest));
}

// ---- The build ----------------------------------------------------------------------------------

// Where the image is translated for: any address does (its code is the same at any), its bank's
// header at it.
#define BUILD_BANK ((uintptr_t)UINT64_C(0x100000000))

typedef struct {
    size_t region;   // in the regions given
    uint64_t offset; // from the region's start
} Wanted;

typedef struct {
    size_t region;
    uint64_t unit;  // guest address
    size_t code;    // from the bank's start
    AArch64OffsetMap offsets;
    AArch64DirectExit *exits;
    size_t exit_count;
} Built;

static int wanted_order(const void *a, const void *b) {
    const Wanted *x = a, *y = b;
    if (x->region != y->region) return x->region < y->region ? -1 : 1;
    return x->offset < y->offset ? -1 : x->offset > y->offset;
}

static int same_key(const ShadowShareRegionKey *a, const ShadowShareRegionKey *b) {
    return a->kind == b->kind && !memcmp(a->identity, b->identity, sizeof(a->identity)) && a->origin == b->origin &&
           a->start == b->start && a->end == b->end;
}

// The unit built at `unit` of region `region`, NULL when none was.
static const Built *built_at(const Built *built, size_t count, size_t region, uint64_t unit) {
    size_t low = 0, high = count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const Built *b = &built[middle];
        if (b->region < region || (b->region == region && b->unit < unit)) low = middle + 1;
        else high = middle;
    }
    return low < count && built[low].region == region && built[low].unit == unit ? &built[low] : NULL;
}

int aarch64_aot_build(const AArch64AotTarget *target, const AotRegion *regions, size_t region_count,
                      const ShadowAotProfileUnit *units, size_t unit_count, unsigned char **image, size_t *size,
                      AotStats *stats, const char **why) {
    *image = NULL;
    *size = 0;
    memset(stats, 0, sizeof(*stats));
    *why = "out of memory";
    Wanted *wanted = malloc((unit_count ? unit_count : 1) * sizeof(*wanted));
    Built *built = malloc((unit_count ? unit_count : 1) * sizeof(*built));
    uint32_t *source = malloc(FN_CODE_SIZE);
    if (!wanted || !built || !source) {
        free(wanted);
        free(built);
        free(source);
        return -1;
    }
    // The profile's units, of the regions given, once each, in the image's order.
    size_t count = 0;
    for (size_t i = 0; i < unit_count; ++i) {
        size_t r = 0;
        while (r < region_count && !same_key(&regions[r].key, &units[i].key)) ++r;
        uint64_t length = units[i].key.end - units[i].key.start;
        if (r == region_count || (units[i].key.start + units[i].offset) % FN_CODE_SIZE ||
            units[i].offset > length || length - units[i].offset < FN_CODE_SIZE) {
            ++stats->missing;
            continue;
        }
        wanted[count++] = (Wanted){.region = r, .offset = units[i].offset};
    }
    qsort(wanted, count, sizeof(*wanted), wanted_order);
    size_t distinct = 0;
    for (size_t i = 0; i < count; ++i)
        if (!distinct || wanted_order(&wanted[distinct - 1], &wanted[i])) wanted[distinct++] = wanted[i];
    stats->units = distinct;

    unsigned char translator[32];
    aarch64_aot_translator(translator);
    ShadowAotWriter writer;
    shadow_aot_writer_init(&writer, SHADOW_SHARE_AARCH64, translator);
    ShadowShareFingerprint fingerprint;
    aarch64_share_fingerprint(target, 1, &fingerprint);
    uint32_t fingerprint_number = shadow_aot_writer_fingerprint(&writer, &fingerprint);
    size_t built_count = 0;
    int failed = 0;
    for (size_t i = 0; i < distinct && !failed; ++i) {
        const AotRegion *region = &regions[wanted[i].region];
        uint64_t unit = region->key.start + wanted[i].offset;
        memcpy(source, region->bytes + wanted[i].offset, FN_CODE_SIZE);
        unsigned char digest[32];
        sha256(source, FN_CODE_SIZE, digest);
        size_t at = shadow_aot_writer_next(&writer);
        AArch64TranslateRequest req = {
            .source = source, .guest_page = unit, .bank_base = BUILD_BANK, .shadow_base = BUILD_BANK + at,
            .immutable = 1, .ahead_of_time = 1, .cpu = target->cpu, .isa = target->isa,
            .window = target->window, .window_shift = target->window_shift,
        };
        AArch64TranslateResult res;
        memset(&res, 0, sizeof(res));
        if (aarch64_translate_page(&req, &res)) {
            ++stats->refused;
            continue;
        }
        size_t total = 0;
        unsigned char *bytes = res.code_bytes <= UINT16_MAX ? aarch64_unit_bytes(&res, digest, &total) : NULL;
        uint32_t region_number = bytes ? shadow_aot_writer_region(&writer, &region->key) : 0;
        if (!bytes || !region_number ||
            shadow_aot_writer_add(&writer, fingerprint_number, region_number, unit, FN_CODE_SIZE,
                                  (uint32_t)res.code_bytes, bytes, total)) {
            if (res.code_bytes > UINT16_MAX) ++stats->refused;
            else failed = 1;
            free(bytes);
            free(res.code);
            aarch64_offset_map_free(res.offsets);
            free(res.stub_pcs);
            free(res.exits);
            continue;
        }
        free(bytes);
        free(res.code);
        free(res.stub_pcs);
        built[built_count++] = (Built){.region = wanted[i].region, .unit = unit, .code = at, .offsets = res.offsets,
                                       .exits = res.exits, .exit_count = res.exit_count};
        stats->exits += res.exit_count;
    }

    // Each direct branch out of a unit to a unit of the same region in the image goes there: linked
    // in the image's bytes, before anything runs them.
    for (size_t i = 0; i < built_count && !failed; ++i)
        for (size_t e = 0; e < built[i].exit_count; ++e) {
            const AArch64DirectExit *exit = &built[i].exits[e];
            const ShadowShareRegionKey *key = &regions[built[i].region].key;
            if (exit->target_pc < key->start || exit->target_pc >= key->end || (exit->target_pc & 3)) continue;
            const Built *to = built_at(built, built_count, built[i].region,
                                       exit->target_pc & ~(uint64_t)(FN_CODE_SIZE - 1));
            if (!to) continue;
            size_t target = to->code + aarch64_offset_bytes(&to->offsets, (size_t)((exit->target_pc - to->unit) / 4));
            size_t branch_at = built[i].code + exit->branch_offset;
            unsigned char *word = shadow_aot_writer_at(&writer, branch_at);
            uint32_t branch;
            if (!word) continue;
            memcpy(&branch, word, sizeof(branch));
            if (aarch64_link_direct_exit(&branch, BUILD_BANK + branch_at, BUILD_BANK + target)) continue;
            memcpy(word, &branch, sizeof(branch));
            ++stats->linked;
        }
    for (size_t i = 0; i < built_count; ++i) {
        aarch64_offset_map_free(built[i].offsets);
        free(built[i].exits);
    }
    stats->translated = built_count;
    stats->code_bytes = shadow_aot_writer_next(&writer) - SHADOW_SHARED_HEADER_BYTES;
    int made = !failed && !shadow_aot_writer_finish(&writer, image, size);
    shadow_aot_writer_destroy(&writer);
    free(wanted);
    free(built);
    free(source);
    if (!made) {
        *why = failed ? "the image is full (more than 64 MiB of code), or out of memory" : "out of memory";
        return -1;
    }
    *why = NULL;
    return 0;
}

// ---- The build tool's translator ------------------------------------------------------------------

static int build_for_tool(const AotOptions *options, const AotRegion *regions, size_t region_count,
                          const ShadowAotProfileUnit *units, size_t unit_count, AotOutput *out, AotStats *stats,
                          const char **why) {
    AArch64AotTarget target = {.window = AARCH64_WINDOW_LINEAR_4G};
    memset(out, 0, sizeof(*out));
    const char *mode = options->window;
    if (!mode || !strcmp(mode, "linear4g")) target.window = AARCH64_WINDOW_LINEAR_4G;
    else if (!strcmp(mode, "none")) target.window = AARCH64_WINDOW_NONE;
    else if (!strcmp(mode, "linear")) target.window = AARCH64_WINDOW_LINEAR;
    else if (!strncmp(mode, "chunked:", 8)) {
        char *end;
        unsigned long shift = strtoul(mode + 8, &end, 10);
        if (*end || shift < 12 || shift > 32) {
            *why = "--window chunked:SHIFT takes a SHIFT from 12 to 32";
            return AOT_BAD_OPTION;
        }
        target.window = AARCH64_WINDOW_CHUNKED;
        target.window_shift = (unsigned)shift;
    } else {
        *why = "--window is none, linear, linear4g or chunked:SHIFT";
        return AOT_BAD_OPTION;
    }
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    if (options->cpu) {
        int baseline = guest_cpu_baseline_parse(aarch64_isa_translator.machine, options->cpu);
        // A device with the whole baseline (none emulated): the policy the engine has there.
        const char *wrong = baseline < 0 ? "not a baseline"
                                         : guest_cpu_model_init(&cpu, aarch64_isa_translator.machine,
                                                                (GuestCpuBaseline)baseline, NULL, NULL);
        if (wrong || baseline == GUEST_CPU_HOST) {
            *why = wrong ? "--cpu: not an AArch64 baseline" : "--cpu: not a named baseline";
            return AOT_BAD_OPTION;
        }
        guest_isa_policy_init(&isa, &cpu, NULL, &aarch64_isa_translator);
        target.cpu = &cpu;
        target.isa = &isa;
    }
    return aarch64_aot_build(&target, regions, region_count, units, unit_count, &out->image, &out->image_size, stats,
                             why)
               ? AOT_FAILED
               : AOT_BUILT;
}

const AotTranslator aarch64_shadow_aot = {
    .name = "aarch64-shadow", .id = SHADOW_SHARE_AARCH64, .build = build_for_tool,
};

// Images of AArch64 translations made ahead of time (runtime/engine/shadow/share_aot.h,
// aarch64_aot.h; refactor/32-no-jit.md, M5), as the build tool makes them and an engine opens them,
// without running their code (engine_aot.c runs it), so this runs on any host:
//
// - the build of a profile's units of a region: each unit is found by its key (region, offset,
//   fingerprint made ahead of time), its code by a host pc in it, and its direct branches to the
//   other units of the region are linked within the image; its code and what follows it are what
//   the engine keeps of a unit (AArch64UnitMeta);
// - the key: a file with other bytes (another digest), the same file mapped elsewhere, and the
//   fingerprint of code not made ahead of time, of another window or of another CPU baseline find
//   nothing; units of no region given are left out;
// - the image is the same bytes whatever builds it twice (its code names no host address), and
//   goes only with the translator that made it (aarch64_aot_accepts);
// - images that are not (truncated, another format, an entry out of its code) are refused;
// - profiles: written, read back, joined.

#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/shadow_abi.h"
#include "arch/aarch64/shadow_emit.h"
#include "core/util/sha256.h"
#include "engine/shadow/aarch64_aot.h"
#include "engine/shadow/share_aot.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// shadow_entry.S is aarch64 assembly, not built here. Only aarch64_build_bank_header refers to it,
// which no test calls.
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_learn_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

enum {
    UNITS = 12, // of the file; the mapping is of its last 8
    FILE_BYTES = UNITS * FN_CODE_SIZE - 100, // the region's last bytes are past the file's end
    NOP = 0xd503201fu,
    RET = 0xd65f03c0u,
};
static const uint64_t START = UINT64_C(0x400000), OFFSET = 0x1000;
static unsigned char file[UNITS * FN_CODE_SIZE];

// A B or BL at `word` of unit `unit` to word `to_word` of unit `to_unit`.
static void branch(int link, size_t unit, size_t word, size_t to_unit, size_t to_word) {
    int64_t delta = ((int64_t)to_unit * FN_CODE_WORDS + (int64_t)to_word - ((int64_t)unit * FN_CODE_WORDS + (int64_t)word));
    uint32_t insn = (link ? 0x94000000u : 0x14000000u) | ((uint32_t)delta & 0x03ffffffu);
    memcpy(file + (unit * FN_CODE_WORDS + word) * 4, &insn, 4);
}

static ShadowShareRegionKey region_of(const unsigned char *bytes, size_t size, uint64_t start) {
    ShadowContentIdentity content = {.size = size};
    sha256(bytes, size, content.sha256);
    // The file's code from OFFSET, mapped at `start`.
    return shadow_share_content_key(&content, start, UNITS * FN_CODE_SIZE - OFFSET, OFFSET);
}

static int build(const AArch64AotTarget *target, const AArch64AotRegion *regions, size_t count,
                 const ShadowAotProfileUnit *units, size_t unit_count, unsigned char **image, size_t *size,
                 AArch64AotStats *stats) {
    const char *why;
    int made = aarch64_aot_build(target, regions, count, units, unit_count, image, size, stats, &why);
    if (made) fprintf(stderr, "build: %s\n", why);
    return made;
}

int main(void) {
    for (size_t w = 0; w < sizeof(file) / 4; ++w) memcpy(file + 4 * w, &(uint32_t){NOP}, 4);
    // Units 1 to 6 of the mapping (the file's from OFFSET): 1 calls 2 and 5, 2 goes to 3, 3 to 6
    // (which the profile leaves out), 4 back to 1; each ends in RET.
    size_t first = OFFSET / FN_CODE_SIZE;
    branch(1, first + 1, 3, first + 2, 0);
    branch(1, first + 1, 7, first + 5, 9);
    branch(0, first + 2, 5, first + 3, 1);
    branch(0, first + 3, 2, first + 6, 0);
    branch(0, first + 4, 0, first + 1, 0);
    for (size_t u = first + 1; u < UNITS; ++u) memcpy(file + (u * FN_CODE_WORDS + 100) * 4, &(uint32_t){RET}, 4);

    ShadowShareRegionKey key = region_of(file, FILE_BYTES, START);
    AArch64AotRegion region = {.key = key, .bytes = file + OFFSET};
    // The profile: units 0 to 5 of the region, unit 2 twice.
    ShadowAotProfileUnit units[7];
    for (size_t u = 0; u < 6; ++u) units[u] = (ShadowAotProfileUnit){.key = key, .offset = u * FN_CODE_SIZE};
    units[6] = units[2];
    AArch64AotTarget target = {.window = AARCH64_WINDOW_LINEAR_4G};

    unsigned char *image, *again;
    size_t size, again_size;
    AArch64AotStats stats;
    CHECK_EQ(build(&target, &region, 1, units, 7, &image, &size, &stats), 0);
    CHECK_EQ(stats.units, 6);
    CHECK_EQ(stats.translated, 6);
    CHECK_EQ(stats.missing, 0);
    CHECK(stats.linked >= 4);           // 1 to 2, 1 to 5, 2 to 3, 4 to 1 (and the units' falls into the next)
    CHECK(stats.exits > stats.linked);  // 3 to 6 stays a lookup
    CHECK_EQ(size % SHADOW_AOT_ALIGN, 0);
    printf("image: %zu bytes, %zu units, %zu of %zu exits linked, %zu bytes of code\n", size, stats.translated,
           stats.linked, stats.exits, stats.code_bytes);

    // Twice, the same bytes.
    CHECK_EQ(build(&target, &region, 1, units, 7, &again, &again_size, &stats), 0);
    CHECK(again_size == size && !memcmp(again, image, size));
    free(again);

    ShadowAotImage opened;
    const char *why = NULL;
    CHECK_EQ(shadow_aot_open(&opened, image, size, &why), 0);
    CHECK(aarch64_aot_accepts(&opened));
    CHECK_EQ(opened.header->entry_count, 6);
    ShadowShareFingerprint ahead, jit;
    aarch64_share_fingerprint(&target, 1, &ahead);
    aarch64_share_fingerprint(&target, 0, &jit);
    uint32_t f = shadow_aot_fingerprint(&opened, &ahead);
    uint32_t r = shadow_aot_region(&opened, &key);
    CHECK_EQ(f, 1);
    CHECK_EQ(r, 1);
    CHECK_EQ(shadow_aot_fingerprint(&opened, &jit), 0);
    for (size_t u = 0; u < 6; ++u) {
        uint64_t rip = START + u * FN_CODE_SIZE;
        const ShadowShareEntry *entry = shadow_aot_find(&opened, r, rip, f);
        CHECK(entry != NULL);
        if (!entry) continue;
        CHECK_EQ(shadow_aot_rip(&opened, entry), rip);
        CHECK_EQ(entry->guest_bytes, FN_CODE_SIZE);
        CHECK(shadow_aot_entry_at(&opened, entry->code) == entry);
        CHECK(shadow_aot_entry_at(&opened, entry->code + entry->code_bytes - 4) == entry);
        // What the engine keeps of the unit follows its code: the digest of its guest bytes.
        const unsigned char *code = opened.code + (entry->code - SHADOW_SHARED_HEADER_BYTES);
        const AArch64UnitMeta *meta = aarch64_unit_meta((uintptr_t)code, entry->code_bytes);
        unsigned char digest[32];
        sha256(file + OFFSET + u * FN_CODE_SIZE, FN_CODE_SIZE, digest);
        CHECK(!memcmp(meta->digest, digest, 32));
        CHECK(meta->main_code_bytes <= entry->code_bytes);
        // Unit 1's BL to unit 2 goes to unit 2's first word's translation, in the image.
        if (u == 1) {
            const ShadowShareEntry *to = shadow_aot_find(&opened, r, START + 2 * FN_CODE_SIZE, f);
            int found = 0;
            for (uint32_t at = 0; at + 4 <= entry->code_bytes; at += 4) {
                uint32_t insn;
                memcpy(&insn, code + at, 4);
                if ((insn & 0xfc000000u) != 0x14000000u) continue;
                int64_t delta = (int64_t)(insn & 0x03ffffffu);
                if (delta & (1 << 25)) delta -= INT64_C(1) << 26;
                found |= (int64_t)entry->code + at + delta * 4 == (int64_t)to->code;
            }
            CHECK(found);
        }
    }
    CHECK(shadow_aot_find(&opened, r, START + 6 * FN_CODE_SIZE, f) == NULL); // not in the profile
    CHECK(shadow_aot_find(&opened, r, START + 2 * FN_CODE_SIZE, 2) == NULL);
    CHECK(shadow_aot_entry_at(&opened, SHADOW_SHARED_HEADER_BYTES - 4) == NULL);

    // The key: other bytes, the same bytes elsewhere.
    unsigned char changed[sizeof(file)];
    memcpy(changed, file, sizeof(file));
    changed[OFFSET + 3 * FN_CODE_SIZE + 8] ^= 1;
    ShadowShareRegionKey other = region_of(changed, FILE_BYTES, START);
    CHECK_EQ(shadow_aot_region(&opened, &other), 0);
    ShadowShareRegionKey moved = region_of(file, FILE_BYTES, START + 0x100000);
    CHECK_EQ(shadow_aot_region(&opened, &moved), 0);
    // Other windows and baselines.
    AArch64AotTarget linear = {.window = AARCH64_WINDOW_LINEAR};
    aarch64_share_fingerprint(&linear, 1, &ahead);
    CHECK_EQ(shadow_aot_fingerprint(&opened, &ahead), 0);
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    CHECK(!guest_cpu_model_init(&cpu, aarch64_isa_translator.machine,
                                (GuestCpuBaseline)guest_cpu_baseline_parse(aarch64_isa_translator.machine, "armv8"),
                                NULL, NULL));
    guest_isa_policy_init(&isa, &cpu, NULL, &aarch64_isa_translator);
    AArch64AotTarget held = {.window = AARCH64_WINDOW_LINEAR_4G, .cpu = &cpu, .isa = &isa};
    aarch64_share_fingerprint(&held, 1, &ahead);
    CHECK_EQ(shadow_aot_fingerprint(&opened, &ahead), 0);

    // A profile of a changed file builds nothing of it.
    AArch64AotRegion changed_region = {.key = other, .bytes = changed + OFFSET};
    CHECK_EQ(build(&target, &changed_region, 1, units, 7, &again, &again_size, &stats), 0);
    CHECK_EQ(stats.translated, 0);
    CHECK_EQ(stats.missing, 7);
    free(again);

    // Another translator's image.
    ShadowAotHeader *header = (ShadowAotHeader *)image;
    header->translator[0] ^= 1;
    CHECK(!aarch64_aot_accepts(&opened));
    header->translator[0] ^= 1;
    // Not images.
    CHECK_EQ(shadow_aot_open(&opened, image, size - 1, &why), -1);
    header->format = 99;
    CHECK_EQ(shadow_aot_open(&opened, image, size, &why), -1);
    header->format = SHADOW_AOT_FORMAT;
    ShadowShareEntry *entries = (ShadowShareEntry *)(image + sizeof(ShadowAotHeader) +
                                                     header->fingerprint_count * sizeof(ShadowShareFingerprint) +
                                                     header->region_count * sizeof(ShadowShareRegionKey));
    entries[1].code = entries[0].code; // overlaps the one before
    CHECK_EQ(shadow_aot_open(&opened, image, size, &why), -1);
    CHECK(why != NULL);
    free(image);

    // Profiles: written, read back, joined.
    char text[4096];
    size_t length = shadow_aot_profile_format(units, 7, text, sizeof(text));
    CHECK(length < sizeof(text));
    ShadowAotProfileUnit *parsed;
    size_t count, line;
    CHECK_EQ(shadow_aot_profile_parse(text, length, &parsed, &count, &line), 0);
    CHECK_EQ(count, 7);
    for (size_t i = 0; i < count && i < 7; ++i) {
        CHECK(!memcmp(&parsed[i].key, &units[i].key, sizeof(key)));
        CHECK_EQ(parsed[i].offset, units[i].offset);
    }
    free(parsed);
    char joined[8192];
    memcpy(joined, text, length);
    memcpy(joined + length, text, length);
    CHECK_EQ(shadow_aot_profile_parse(joined, 2 * length, &parsed, &count, &line), 0);
    CHECK_EQ(count, 14);
    free(parsed);
    CHECK_EQ(shadow_aot_profile_parse("unit 0\n", 7, &parsed, &count, &line), -1);
    CHECK_EQ(line, 1);
    printf("profile:\n%.*s", (int)(length > 300 ? 300 : length), text);
    return check_result();
}

// What the aarch64 translator (runtime/arch/aarch64/shadow_emit.c) emits, as one digest per kind of
// request, against the digests it emitted when they were last meant to change: as
// tests/arch/x86_64/test_digest.c, which says why. A change of the emitter that adds a mode of
// translation, chosen as a page is translated (AArch64TranslateRequest.ahead_of_time, ...), keeps
// the digests of the pages without it.
//
// The guest code is words of a seeded generator, the same every run: half of them any word, the
// other half common instructions (loads and stores of every addressing form, pairs, exclusives
// and atomics, branches of every kind, system calls, system registers) with random fields. Only
// the emitted code is inspected, so this runs on any host. DIGEST_PRINT=1 prints the digests.

#include "arch/aarch64/shadow_emit.h"
#include "arch/aarch64/insn_isa.h"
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

enum { PAGES = 15000 };

static uint64_t rng;
static uint64_t next_random(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

static uint64_t fnv(uint64_t hash, const void *bytes, size_t size) {
    const unsigned char *p = bytes;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ p[i]) * 0x100000001b3u;
    return hash;
}

static uint64_t fnv_u64(uint64_t hash, uint64_t value) { return fnv(hash, &value, sizeof(value)); }

// An instruction and the bits of it that are left random.
static const struct {
    uint32_t insn, random;
} templates[] = {
    {0xf9400000u, 0x003fffffu}, // ldr x, [x, #imm]
    {0xf9000000u, 0x003fffffu}, // str x, [x, #imm]
    {0xb8400400u, 0x001ff3ffu}, // ldr w, [x], #imm (post-index)
    {0xf8400c00u, 0x001ff3ffu}, // ldr x, [x, #imm]! (pre-index)
    {0xf8606800u, 0x001f03ffu}, // ldr x, [x, x]
    {0x38606800u, 0x001fe3ffu}, // ldrb w, [x, x, extend]
    {0xa9400000u, 0x003fffffu}, // ldp x, x, [x, #imm]
    {0xa9000000u, 0x003fffffu}, // stp x, x, [x, #imm]
    {0xad400000u, 0x003fffffu}, // ldp q, q, [x, #imm]
    {0x3dc00000u, 0x003fffffu}, // ldr q, [x, #imm]
    {0x58000000u, 0x00ffffffu}, // ldr x, literal
    {0xc85f7c00u, 0x000003ffu}, // ldxr x, [x]
    {0xc8007c00u, 0x001f03ffu}, // stxr w, x, [x]
    {0xc8a07c00u, 0x001f03ffu}, // cas x, x, [x]
    {0xf8200000u, 0x001f03ffu}, // ldadd x, x, [x]
    {0x14000000u, 0x03ffffffu}, // b
    {0x94000000u, 0x03ffffffu}, // bl
    {0xd61f0000u, 0x000003e0u}, // br
    {0xd63f0000u, 0x000003e0u}, // blr
    {0xd65f03c0u, 0x00000000u}, // ret
    {0xb4000000u, 0x00ffffffu}, // cbz x
    {0x36000000u, 0x00ffffffu}, // tbz
    {0x54000000u, 0x00ffffefu}, // b.cond
    {0x10000000u, 0x60ffffffu}, // adr
    {0x90000000u, 0x60ffffffu}, // adrp
    {0xd4000001u, 0x001fffe0u}, // svc
    {0xd53b4200u, 0x0000001fu}, // mrs x, nzcv
    {0xd53bd040u, 0x0000001fu}, // mrs x, tpidr_el0
    {0xd50b7520u, 0x0000001fu}, // ic ivau
    {0x91000000u, 0x003fffffu}, // add x, x, #imm
    {0xd2800000u, 0x007fffffu}, // movz x
};

static uint32_t next_word(void) {
    uint64_t r = next_random();
    if (r & 1) return (uint32_t)(r >> 32);
    size_t t = (size_t)((r >> 1) % (sizeof(templates) / sizeof(templates[0])));
    return templates[t].insn | ((uint32_t)(r >> 32) & templates[t].random);
}

typedef struct {
    const char *name;
    int immutable, redirect_low_window, ahead_of_time, lse;
    uint64_t expected;
    int window; // AArch64TranslateRequest.window
} Kind;

static Kind kinds[] = {
    {"immutable", 1, 0, 0, 0, 0x55281e6af365377du, AARCH64_WINDOW_NONE},
    {"mutable", 0, 0, 0, 0, 0x9efccb30b73ece28u, AARCH64_WINDOW_NONE},
    {"low-window", 1, 1, 0, 0, 0xa62c1958f41adc9au, AARCH64_WINDOW_NONE},
    {"emulated-lse", 1, 0, 0, 1, 0x5f6e4df4009a3092u, AARCH64_WINDOW_NONE},
    {"ahead-of-time", 1, 0, 1, 0, 0x87039e6204254cb3u, AARCH64_WINDOW_NONE},
    {"window", 1, 0, 0, 0, 0xab75496df86fe2e0u, AARCH64_WINDOW_LINEAR},
    {"window-4g", 0, 0, 0, 1, 0xdf896c1d312471a0u, AARCH64_WINDOW_LINEAR_4G},
    {"window-chunked", 1, 0, 0, 1, 0x59a187cf0298d5fau, AARCH64_WINDOW_CHUNKED},
};

static uint32_t source[FN_CODE_WORDS];

int main(void) {
    GuestIsaPolicy without_lse = {.enforced = 1};
    memcpy(without_lse.emulated, aarch64_isa_translator.emulated, sizeof(without_lse.emulated));
    int print = getenv("DIGEST_PRINT") != NULL;
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        const Kind *kind = &kinds[k];
        uint64_t digest = 0xcbf29ce484222325u, translated = 0;
        rng = 0x2545f4914f6cdd1du;
        for (size_t page = 0; page < PAGES; ++page) {
            for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = next_word();
            AArch64TranslateRequest request = {
                .source = source,
                .guest_page = UINT64_C(0x400000) + page * FN_CODE_SIZE,
                .bank_base = (uintptr_t)UINT64_C(0x100000000),
                .shadow_base = (uintptr_t)UINT64_C(0x100010000),
                .fixed_bias = kind->redirect_low_window ? (uintptr_t)UINT64_C(0x7f0000000000) : 0,
                .redirect_low_window = kind->redirect_low_window,
                .immutable = kind->immutable,
                .isa = kind->lse ? &without_lse : NULL,
                .ahead_of_time = kind->ahead_of_time,
                .window = kind->window,
                .window_shift = 24,
            };
            AArch64TranslateResult result;
            memset(&result, 0, sizeof(result));
            int error = aarch64_translate_page(&request, &result);
            digest = fnv_u64(digest, (uint64_t)error);
            if (error) continue;
            ++translated;
            digest = fnv(digest, result.code, result.code_bytes);
            digest = fnv_u64(digest, result.main_code_bytes);
            for (size_t w = 0; w < FN_CODE_WORDS; ++w) digest = fnv_u64(digest, aarch64_offset_bytes(&result.offsets, w));
            digest = fnv(digest, result.stub_pcs, result.stub_pc_count * sizeof(*result.stub_pcs));
            free(result.code);
            aarch64_offset_map_free(result.offsets);
            free(result.stub_pcs);
            free(result.exits);
        }
        if (print || digest != kind->expected)
            printf("    {\"%s\", ..., 0x%016llxu}, // %llu pages translated\n", kind->name,
                   (unsigned long long)digest, (unsigned long long)translated);
        if (!print && digest != kind->expected) {
            fprintf(stderr, "%s: the emitted code changed (expected 0x%016llx)\n", kind->name,
                    (unsigned long long)kind->expected);
            ++check_failures;
        }
    }
    return check_result();
}

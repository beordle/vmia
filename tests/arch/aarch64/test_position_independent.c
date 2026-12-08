// The code the aarch64 translator (runtime/arch/aarch64/shadow_emit.c) makes of a unit names no host
// address of its own: translated at the same offset of two banks far apart, it is the same, word for
// word, with the same offsets and stubs. That is what lets the engine run one translation in every
// view of the instance's shared banks (runtime/engine/shadow/aarch64.c, "Shared translations";
// refactor/27-shared-translations.md, section 15): its branches to the bank's header and within the
// unit are relative, and the addresses it names are the guest's, which every window of the same kind
// holds alike (in a guest window), or the host's own (without a window and without a low window).
// The same units translated with a low window (redirect_low_window, fixed_bias) differ, as they name
// the host's address of the window: the engine does not share those. Random units, every window mode,
// with and without ahead_of_time. Only the emitted code is inspected, so this runs on any host.

#include "arch/aarch64/shadow_emit.h"
#include "arch/aarch64/shadow_abi.h"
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

enum { UNITS = 3000 };

// Two banks 512 MiB apart (as views of the banks are placed), and one about 127 TiB away.
static const uintptr_t BANKS[3] = {(uintptr_t)UINT64_C(0x7f0000000000), (uintptr_t)UINT64_C(0x7f0020000000),
                                   (uintptr_t)UINT64_C(0x5300000000)};
static uint32_t source[FN_CODE_WORDS];

static uint64_t seed = 0x9e3779b97f4a7c15u;
static uint32_t next_random(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)(seed >> 16);
}

// A word of a unit: half random, half drawn from the kinds that name addresses (branches, literal
// loads, ADR and ADRP, calls through registers, system calls), so that every unit has many.
static uint32_t random_word(void) {
    uint32_t r = next_random(), low = next_random();
    switch (r % 12) {
    case 0: return 0x14000000u | (low & 0x03ffffffu);            // B
    case 1: return 0x94000000u | (low & 0x03ffffffu);            // BL
    case 2: return 0x54000000u | (low & 0x00ffffefu);            // B.cond
    case 3: return 0x58000000u | (low & 0x00ffffffu);            // LDR literal
    case 4: return 0x10000000u | (low & 0x60ffffffu);            // ADR
    case 5: return 0x90000000u | (low & 0x60ffffffu);            // ADRP
    case 6: return 0xd63f0000u | (low & 0x1fu) << 5;             // BLR
    case 7: return 0xd61f0000u | (low & 0x1fu) << 5;             // BR
    case 8: return 0xd65f03c0u;                                  // RET
    case 9: return 0xb4000000u | (low & 0x80ffffffu);            // CBZ
    case 10: return 0xd4000001u;                                 // SVC #0
    default: return low;
    }
}

typedef struct {
    const char *name;
    int window;
    unsigned shift;
    int ahead_of_time;
} Mode;

static const Mode modes[] = {
    {"no window", AARCH64_WINDOW_NONE, 0, 0},
    {"no window, ahead of time", AARCH64_WINDOW_NONE, 0, 1},
    {"linear", AARCH64_WINDOW_LINEAR, 0, 0},
    {"linear 4 GiB", AARCH64_WINDOW_LINEAR_4G, 0, 0},
    {"chunked 16 MiB", AARCH64_WINDOW_CHUNKED, 24, 0},
    {"chunked 4 KiB", AARCH64_WINDOW_CHUNKED, 12, 0},
    {"linear, ahead of time", AARCH64_WINDOW_LINEAR, 0, 1},
};

static int translate(const Mode *mode, uintptr_t bank, uintptr_t offset, uint64_t guest_page, uintptr_t fixed_bias,
                     AArch64TranslateResult *out) {
    AArch64TranslateRequest request = {
        .source = source, .guest_page = guest_page, .bank_base = bank, .shadow_base = bank + offset,
        .fixed_bias = fixed_bias, .redirect_low_window = fixed_bias != 0, .immutable = 1,
        .ahead_of_time = mode->ahead_of_time, .window = mode->window, .window_shift = mode->shift,
    };
    memset(out, 0, sizeof(*out));
    return aarch64_translate_page(&request, out);
}

static void release(AArch64TranslateResult *result) {
    free(result->code);
    aarch64_offset_map_free(result->offsets);
    free(result->stub_pcs);
    free(result->exits);
}

static int same_offsets(const AArch64OffsetMap *a, const AArch64OffsetMap *b) {
    if (!a->compact != !b->compact || !a->words16 != !b->words16 || !a->words32 != !b->words32) return 0;
    for (size_t w = 0; w < FN_CODE_WORDS; ++w)
        if (aarch64_offset_bytes(a, w) != aarch64_offset_bytes(b, w)) return 0;
    return 1;
}

static int same(const AArch64TranslateResult *a, const AArch64TranslateResult *b) {
    if (a->code_bytes != b->code_bytes || a->main_code_bytes != b->main_code_bytes ||
        a->stub_pc_count != b->stub_pc_count || a->exit_count != b->exit_count)
        return 0;
    if (memcmp(a->code, b->code, a->code_bytes) || !same_offsets(&a->offsets, &b->offsets)) return 0;
    if (a->stub_pc_count && memcmp(a->stub_pcs, b->stub_pcs, a->stub_pc_count * sizeof(*a->stub_pcs))) return 0;
    for (size_t i = 0; i < a->exit_count; ++i)
        if (a->exits[i].branch_offset != b->exits[i].branch_offset || a->exits[i].target_pc != b->exits[i].target_pc)
            return 0;
    return 1;
}

int main(void) {
    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); ++m) {
        unsigned compared = 0, differing = 0;
        for (unsigned unit = 0; unit < UNITS; ++unit) {
            for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = random_word();
            // A unit somewhere in the low 4 GiB or above it, at some 16-byte offset of its bank.
            uint64_t guest_page = (((uint64_t)next_random() << 12) & UINT64_C(0x3fffffffc00)) | UINT64_C(0x400000);
            uintptr_t offset = (uintptr_t)(64 << 10) + ((uintptr_t)next_random() % (48 << 20) & ~(uintptr_t)15);
            AArch64TranslateResult results[3];
            int made[3];
            for (int b = 0; b < 3; ++b) made[b] = translate(&modes[m], BANKS[b], offset, guest_page, 0, &results[b]);
            for (int b = 1; b < 3; ++b) {
                CHECK_EQ(made[b], made[0]);
                if (made[b] || made[0]) continue;
                ++compared;
                if (!same(&results[0], &results[b])) ++differing;
            }
            for (int b = 0; b < 3; ++b)
                if (!made[b]) release(&results[b]);
        }
        printf("%s: %u pairs of units compared, %u differ\n", modes[m].name, compared, differing);
        CHECK(compared > UNITS);
        CHECK_EQ(differing, 0);
    }

    // The control: with a low window (what fixed programs have without a guest window), the code
    // names the window's host address, and two of them differ.
    unsigned differing = 0, compared = 0;
    for (unsigned unit = 0; unit < 200; ++unit) {
        for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = random_word();
        AArch64TranslateResult a, b;
        int made_a = translate(&modes[0], BANKS[0], 1 << 16, UINT64_C(0x400000), UINT64_C(0x200000000), &a);
        int made_b = translate(&modes[0], BANKS[0], 1 << 16, UINT64_C(0x400000), UINT64_C(0x300000000), &b);
        if (!made_a && !made_b) {
            ++compared;
            differing += !same(&a, &b);
        }
        if (!made_a) release(&a);
        if (!made_b) release(&b);
    }
    printf("low window at two host addresses: %u of %u units differ\n", differing, compared);
    CHECK(differing > compared / 2);
    return check_result();
}

// A page the aarch64 translator (runtime/arch/aarch64/shadow_emit.c) translates ahead of time
// (AArch64TranslateRequest.ahead_of_time): nothing writes its code once it is placed, so no branch
// in it goes to where the engine links a branch (FN_BANK_DIRECT) or learns an inline target site
// (FN_BANK_LEARN); its direct branches out are reported instead, for whoever lays the translations
// out to link (aarch64_link_direct_exit). The same page translated without it has both. Only the
// emitted code is inspected, so this runs on any host.

#include "arch/aarch64/shadow_emit.h"
#include "arch/aarch64/shadow_abi.h"
#include "check.h"

#include <stdint.h>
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
    NOP = 0xd503201fu,
    BR_X1 = 0xd61f0020u,
    BLR_X2 = 0xd63f0040u,
    B_OUT = 0x14000000u | 0x800u,              // b +0x2000: past the page
    BL_OUT = 0x94000000u | (0x3ffffffu & -0x400u), // bl -0x1000: before it
};

static const uint64_t GUEST_PAGE = UINT64_C(0x400000);
static const uintptr_t BANK = (uintptr_t)UINT64_C(0x100000000);
static const uintptr_t SHADOW = (uintptr_t)UINT64_C(0x100010000);
static uint32_t source[FN_CODE_WORDS];

// Where the B or BL at code word `i` goes, or 0 when the word is neither.
static uintptr_t b_target(const uint32_t *code, size_t i) {
    if ((code[i] & 0x7c000000u) != 0x14000000u) return 0;
    int64_t imm = (int64_t)(code[i] & 0x03ffffffu);
    if (imm & (1 << 25)) imm -= INT64_C(1) << 26;
    return SHADOW + 4 * i + (uintptr_t)(imm * 4);
}

static size_t branches_to(const AArch64TranslateResult *result, size_t bank_offset) {
    const uint32_t *code = (const uint32_t *)result->code;
    size_t n = 0;
    for (size_t i = 0; i < result->code_bytes / 4; ++i) n += b_target(code, i) == BANK + bank_offset;
    return n;
}

static void translate(int ahead_of_time, AArch64TranslateResult *result) {
    AArch64TranslateRequest request = {
        .source = source, .guest_page = GUEST_PAGE, .bank_base = BANK, .shadow_base = SHADOW,
        .immutable = 1, .ahead_of_time = ahead_of_time,
    };
    memset(result, 0, sizeof *result);
    CHECK_EQ(aarch64_translate_page(&request, result), 0);
}

static void release(AArch64TranslateResult *result) {
    free(result->code);
    aarch64_offset_map_free(result->offsets);
    free(result->stub_pcs);
    free(result->exits);
}

static void test_page(void) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = NOP;
    source[0] = B_OUT;
    source[8] = BL_OUT;
    source[16] = BR_X1;
    source[24] = BLR_X2;

    // Translated as the engine translates it: it links branches out and learns sites.
    AArch64TranslateResult normal;
    translate(0, &normal);
    CHECK(branches_to(&normal, FN_BANK_DIRECT) > 0);
    CHECK(branches_to(&normal, FN_BANK_LEARN) > 0);
    CHECK(normal.exits == NULL);
    CHECK_EQ(normal.exit_count, 0);
    release(&normal);

    AArch64TranslateResult aot;
    translate(1, &aot);
    CHECK_EQ(branches_to(&aot, FN_BANK_DIRECT), 0);
    CHECK_EQ(branches_to(&aot, FN_BANK_LEARN), 0);
    CHECK(aot.exits != NULL);
    const uint32_t *code = (const uint32_t *)aot.code;
    int saw_b = 0, saw_bl = 0;
    for (size_t i = 0; i < aot.exit_count; ++i) {
        AArch64DirectExit exit = aot.exits[i];
        saw_b |= exit.target_pc == GUEST_PAGE + 0x2000;
        saw_bl |= exit.target_pc == GUEST_PAGE + 8 * 4 - 0x1000;
        // Its B (in the page's code, or in a stub of its own: a BL's) goes to its stub, after the
        // page's code, which looks the target up.
        CHECK(exit.branch_offset % 4 == 0 && exit.branch_offset < aot.code_bytes);
        uintptr_t stub = b_target(code, exit.branch_offset / 4);
        CHECK(stub >= SHADOW + aot.main_code_bytes && stub < SHADOW + aot.code_bytes);
        int looked_up = 0;
        for (size_t w = (stub - SHADOW) / 4; w < aot.code_bytes / 4 && w < (stub - SHADOW) / 4 + 6; ++w)
            looked_up |= b_target(code, w) == BANK + FN_BANK_INDIRECT;
        CHECK(looked_up);

        // Linked where the translation of its target lies.
        uint32_t branch = code[exit.branch_offset / 4];
        uintptr_t at = SHADOW + exit.branch_offset, target = SHADOW + 0x40000;
        CHECK_EQ(aarch64_link_direct_exit(&branch, at, target), 0);
        uint32_t linked[1] = {branch};
        CHECK_EQ(b_target(linked, 0) + exit.branch_offset, target);
        branch = code[exit.branch_offset / 4];
        CHECK_EQ(aarch64_link_direct_exit(&branch, at, at + (UINT64_C(1) << 27)), -1);
        CHECK_EQ(branch, code[exit.branch_offset / 4]);
        CHECK_EQ(aarch64_link_direct_exit(&branch, at, at - (UINT64_C(1) << 27)), 0);
    }
    CHECK(saw_b);
    CHECK(saw_bl);
    release(&aot);
}

int main(void) {
    test_page();
    return check_result();
}

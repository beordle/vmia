// What the aarch64 translator (runtime/arch/aarch64/shadow_emit.c) keeps about each translated
// guest page: the offset map from guest words to shadow code, which aarch64_shadow_guest_pc
// inverts, and how a later translation recognises the same page contents
// (aarch64_page_same_source). Only the emitted metadata is checked, so this runs on any host.

#include "arch/aarch64/shadow_emit.h"
#include "arch/aarch64/insn_isa.h"
#include "check.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { NOP = 0xd503201fu, ADD_X0_X0_1 = 0x91000400u, B_FORWARD_2 = 0x14000002u };

// shadow_entry.S is aarch64 assembly, not built here. Only aarch64_build_bank_header refers to it,
// which no test calls.
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

static uint32_t source[FN_CODE_WORDS];

// Every guest word maps to the shadow code that starts with it, and back.
static void test_offset_map(void) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = w % 3 == 0 ? ADD_X0_X0_1 : w % 3 == 1 ? NOP : B_FORWARD_2;
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .immutable = 1,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    CHECK(result.offsets.compact != NULL);
    CHECK(result.offsets.words16 == NULL);
    CHECK(result.offsets.words32 == NULL);
    CHECK_EQ(aarch64_offset_bytes(&result.offsets, 0), 0);
    CHECK(result.main_code_bytes <= result.code_bytes);
    AArch64ShadowPage page = {
        .guest_page = request.guest_page,
        .shadow_base = request.shadow_base,
        .offsets = result.offsets,
        .main_code_bytes = result.main_code_bytes,
        .stub_pcs = result.stub_pcs,
        .stub_pc_count = result.stub_pc_count,
    };
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) {
        uint32_t offset = aarch64_offset_bytes(&result.offsets, w);
        CHECK(offset % 4 == 0);
        CHECK(offset < result.main_code_bytes);
        if (w) CHECK(offset > aarch64_offset_bytes(&result.offsets, w - 1));
        CHECK_EQ(aarch64_shadow_guest_pc(&page, request.shadow_base + offset),
                 request.guest_page + 4 * w);
    }
    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);
}

// Heavily expanded instructions can exceed the compact table's per-group range.
static void test_expanded_word_offsets(void) {
    const uint32_t casp = 0x083c7f5au; // casp w28, w29, w26, w27, [x26]
    GuestIsaPolicy policy = {.enforced = 1};
    memcpy(policy.emulated, aarch64_isa_translator.emulated, sizeof(policy.emulated));
    for (size_t word = 0; word < FN_CODE_WORDS; ++word)
        source[word] = word < FN_CODE_WORDS * 3 / 4 ? casp : NOP;
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .redirect_low_window = 1,
        .immutable = 1,
        .isa = &policy,
    };
    AArch64TranslateResult result;
    int status = aarch64_translate_page(&request, &result);
    CHECK_EQ(status, 0);
    if (status) return;
    CHECK(result.offsets.compact == NULL);
    CHECK(result.offsets.words16 != NULL);
    CHECK(result.offsets.words32 == NULL);

    size_t word = FN_CODE_WORDS - 1;
    uint32_t offset = aarch64_offset_bytes(&result.offsets, word);
    CHECK(offset > FN_CODE_SIZE);
    AArch64ShadowPage page = {
        .guest_page = request.guest_page,
        .shadow_base = request.shadow_base,
        .offsets = result.offsets,
        .main_code_bytes = result.main_code_bytes,
    };
    uint64_t guest_pc = 0;
    CHECK(aarch64_shadow_guest_pc_exact(&page, page.shadow_base + offset, &guest_pc));
    CHECK_EQ(guest_pc, page.guest_page + word * 4);
    CHECK(!aarch64_shadow_guest_pc_exact(&page, page.shadow_base + offset + 1, &guest_pc));
    CHECK_EQ(aarch64_shadow_guest_pc(&page, page.shadow_base + offset + 1), guest_pc);

    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);
}

// Calls, returns and indirect branches (shadow_emit.c, "Indirect branches, calls and returns"):
// each is one word in line, a host BL for a guest BL or BLR (so that the host's return address is
// the next guest instruction's translation) and a B for the others, to a stub of its own after the
// page's code; a call's stub first pushes on the return stack and sets x30 to the guest's return
// address, a RET's first tries the return stack (but a RET through a virtual register), a RET's
// lookup ends in a host RET and the others' in a BR. The stubs map back to their guest instruction.
static void test_call_sites(void) {
    enum { BL_FORWARD_8 = 0x94000008u, BLR_X5 = 0xd63f00a0u, BR_X5 = 0xd61f00a0u, RET = 0xd65f03c0u,
           RET_X26 = 0xd65f0340u, BR_X26 = 0xd61f0340u };
    static const uint32_t sites[] = {BL_FORWARD_8, BLR_X5, BR_X5, RET, RET_X26};
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = w < 5 ? sites[w] : NOP;
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .immutable = 1,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    AArch64ShadowPage page = {
        .guest_page = request.guest_page,
        .shadow_base = request.shadow_base,
        .main_code_bytes = result.main_code_bytes,
        .stub_pcs = result.stub_pcs,
        .stub_pc_count = result.stub_pc_count,
    };
    aarch64_page_take_offsets(&page, result.offsets, 1);
    CHECK_EQ(page.lookup_gen, 1);
    CHECK(page.offsets.compact == &page.compact);
    size_t words = result.code_bytes / 4;
    for (size_t w = 0; w < 5; ++w) {
        size_t at = aarch64_offset_bytes(&page.offsets, w) / 4;
        CHECK_EQ(aarch64_offset_bytes(&page.offsets, w + 1) / 4, at + 1);
        uint32_t hot = result.code[at];
        int call = w < 2;
        CHECK_EQ(hot & 0xfc000000u, call ? 0x94000000u : 0x14000000u);
        size_t stub = at + (hot & 0x03ffffffu);
        CHECK(stub * 4 >= result.main_code_bytes && stub < words);
        if (stub >= words) continue;
        uint32_t ldr_top = 0xf9400000u | (FN_RET_TOP / 8) << 10 | 28u << 5 | 26u; // ldr x26, [x28, #TOP]
        if (call) CHECK_EQ(result.code[stub + 6] & 0xffe0001fu, 0xd280001eu); // movz x30, ...
        if (w != 2 && w != 4) CHECK_EQ(result.code[stub], ldr_top);
        if (w == 4) CHECK_EQ(result.code[stub], 0xf9400000u | (FN_VIRT_X26 / 8) << 10 | 28u << 5 | 26u);
        uint64_t pc;
        CHECK(!aarch64_shadow_guest_pc_exact(&page, request.shadow_base + stub * 4, &pc));
        CHECK_EQ(aarch64_shadow_guest_pc(&page, request.shadow_base + stub * 4 + 4), request.guest_page + 4 * w);
        if (w == 0) continue; // the BL's stub branches straight to its target
        size_t end = stub;
        if (w == 3) { // past the return stack's own RET
            while (end < words && result.code[end] != RET_X26) ++end;
            ++end;
        }
        while (end < words && result.code[end] != BR_X26 && result.code[end] != RET_X26) ++end;
        CHECK(end < words);
        if (end < words) CHECK_EQ(result.code[end], w >= 3 ? RET_X26 : BR_X26);
    }
    free(result.code);
    aarch64_page_free_offsets(&page);
    free(result.stub_pcs);
}

// The ways out to the engine (a system call, a trap) are a B in line to a stub of their own, which
// reaches the bank header with a B: a translation whose header is out of B's ±128 MiB fails.
static void test_cold_exits(void) {
    enum { SVC_0 = 0xd4000001u, BRK_0 = 0xd4200000u };
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = w == 0 ? SVC_0 : w == 1 ? BRK_0 : NOP;
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .immutable = 1,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    AArch64OffsetMap offsets = result.offsets;
    for (size_t w = 0; w < 2; ++w) {
        size_t at = aarch64_offset_bytes(&offsets, w) / 4;
        CHECK_EQ(aarch64_offset_bytes(&offsets, w + 1) / 4, at + 1);
        CHECK_EQ(result.code[at] & 0xfc000000u, 0x14000000u);
        size_t stub = at + (result.code[at] & 0x03ffffffu);
        CHECK(stub * 4 >= result.main_code_bytes && stub * 4 < result.code_bytes);
    }
    free(result.code);
    aarch64_offset_map_free(offsets);
    free(result.stub_pcs);

    request.shadow_base = request.bank_base + (UINT64_C(1) << 27) - 64; // the stubs end up out of reach
    CHECK_EQ(aarch64_translate_page(&request, &result), -1);
    request.shadow_base = request.bank_base + (UINT64_C(1) << 27) - FN_MAX_TRANSLATION_WORDS * 4;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);
}

// A page the guest can write is compared word for word with its copy; an immutable one only by
// digest, without a copy.
static void test_same_source(void) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = NOP;
    unsigned char digest[32], other[32];
    memset(digest, 0x5a, sizeof(digest));
    memcpy(other, digest, sizeof(other));
    other[31] ^= 1;

    AArch64ShadowPage immutable = {.immutable = 1};
    memcpy(immutable.digest, digest, sizeof(digest));
    CHECK(aarch64_page_same_source(&immutable, source, 1, digest));
    CHECK(!aarch64_page_same_source(&immutable, source, 1, other));
    CHECK(!aarch64_page_same_source(&immutable, source, 0, digest));

    uint32_t *snapshot = malloc(FN_CODE_SIZE);
    CHECK(snapshot != NULL);
    if (!snapshot) return;
    memcpy(snapshot, source, FN_CODE_SIZE);
    AArch64ShadowPage writable = {.snapshot = snapshot};
    CHECK(aarch64_page_same_source(&writable, source, 0, other));
    CHECK(!aarch64_page_same_source(&writable, source, 1, digest));
    source[FN_CODE_WORDS - 1] = ADD_X0_X0_1;
    CHECK(!aarch64_page_same_source(&writable, source, 0, other));
    free(snapshot);
}

int main(void) {
    test_offset_map();
    test_expanded_word_offsets();
    test_call_sites();
    test_cold_exits();
    test_same_source();
    return check_result();
}

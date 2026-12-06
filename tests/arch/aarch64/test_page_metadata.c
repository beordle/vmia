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
void aarch64_shadow_learn_trampoline(void) { abort(); }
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

static void store_word(uint32_t *word, uint32_t value) { *word = value; }

static AArch64TranslateResult translate(uint32_t first, uint32_t second, int immutable) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = w == 0 ? first : w == 1 ? second : NOP;
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .immutable = immutable,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    return result;
}

static void release(AArch64TranslateResult *result) {
    free(result->code);
    aarch64_offset_map_free(result->offsets);
    free(result->stub_pcs);
}

// The stub of guest word `w`, which branches to it in line.
static uint32_t *stub_of(const AArch64TranslateResult *result, size_t w) {
    size_t at = aarch64_offset_bytes(&result->offsets, w) / 4;
    return result->code + at + (result->code[at] & 0x03ffffffu);
}

// Inline target sites (shadow_emit.c, "Inline target sites"): a BR or BLR through one of the
// guest's own registers in an immutable page compares with its first target, which the engine
// learns once (where it can link to it), then counts the others until it skips the compare: the
// site's entry is a NOP then. Not in a page the guest can write, nor through a virtual register.
static void test_inline_sites(void) {
    enum { BLR_X5 = 0xd63f00a0u, BR_X17 = 0xd61f0220u, BR_X26 = 0xd61f0340u, MOV_X26_X17 = 0xaa1103fau };
    AArch64TranslateResult result = translate(BLR_X5, BR_X17, 1);
    AArch64InlineSite blr, br;
    CHECK(aarch64_inline_site((uintptr_t)(stub_of(&result, 0) + 9), &blr)); // after the push
    uint32_t *entry = stub_of(&result, 1);
    CHECK(aarch64_inline_site((uintptr_t)entry, &br));
    CHECK_EQ(entry[1], MOV_X26_X17); // the lookup, right after the entry
    CHECK_EQ(((uintptr_t)br.first - (uintptr_t)result.code) % 8, 0);
    CHECK_EQ(br.first[0], 0xffffffffu);
    CHECK_EQ(br.first[1], 0xffffffffu);
    CHECK_EQ(*br.misses, 0);
    CHECK_EQ(*br.link, aarch64_encode_b(1)); // to its hit stub
    CHECK(br.first > br.link && (uint32_t *)result.code + result.code_bytes / 4 > br.misses);

    uint64_t first = UINT64_C(0x412340), other = UINT64_C(0x500000);
    CHECK_EQ(aarch64_inline_site_learn(&br, first, 1, store_word), AARCH64_SITE_LEARNED);
    CHECK_EQ((uint64_t)br.first[1] << 32 | br.first[0], first);
    CHECK_EQ(aarch64_inline_site_learn(&br, first, 1, store_word), AARCH64_SITE_KEPT);
    for (int miss = 1; miss < SHADOW_INLINE_MISSES; ++miss) {
        CHECK_EQ(aarch64_inline_site_learn(&br, other + 4 * (uint64_t)miss, 1, store_word), AARCH64_SITE_MISSED);
        CHECK_EQ(*br.misses, (uint32_t)miss);
    }
    CHECK_EQ(aarch64_inline_site_learn(&br, other, 1, store_word), AARCH64_SITE_SKIPPED);
    CHECK_EQ(*entry, NOP);
    CHECK(!aarch64_inline_site((uintptr_t)entry, &br));
    // A first target the engine cannot link to: skipped at once.
    CHECK_EQ(aarch64_inline_site_learn(&blr, first, 0, store_word), AARCH64_SITE_SKIPPED);
    release(&result);

    result = translate(BR_X17, BR_X26, 0);
    CHECK_EQ(stub_of(&result, 0)[0], MOV_X26_X17);
    release(&result);
    result = translate(BR_X26, NOP, 1);
    CHECK(!aarch64_inline_site((uintptr_t)stub_of(&result, 0), &br));
    release(&result);
}

// TBZ and TBNZ to their own page are themselves, and a NOP; out of it, the inverted test over a B
// to a stub.
static void test_test_branches(void) {
    enum { TBZ_X0_3_8 = 0x36180100u, TBNZ_X1_63_MINUS_4 = 0xb7f80000u | (0x3ffcu << 5) | 1u };
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = NOP;
    source[2] = TBZ_X0_3_8;          // to word 10
    source[20] = TBNZ_X1_63_MINUS_4; // to word 16
    source[30] = 0x36180000u | (uint32_t)(0x3fffu & (uint32_t)-100) << 5; // tbz x0, #3, out of the page
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .immutable = 1,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    static const struct { size_t from, to; uint32_t insn; } in_page[] = {{2, 10, TBZ_X0_3_8}, {20, 16, TBNZ_X1_63_MINUS_4}};
    for (size_t i = 0; i < 2; ++i) {
        size_t at = aarch64_offset_bytes(&result.offsets, in_page[i].from) / 4;
        size_t to = aarch64_offset_bytes(&result.offsets, in_page[i].to) / 4;
        CHECK_EQ(aarch64_offset_bytes(&result.offsets, in_page[i].from + 1) / 4, at + 2);
        CHECK_EQ(result.code[at], (in_page[i].insn & 0xfff8001fu) | ((uint32_t)(to - at) & 0x3fffu) << 5);
        CHECK_EQ(result.code[at + 1], NOP);
    }
    size_t at = aarch64_offset_bytes(&result.offsets, 30) / 4;
    CHECK_EQ(result.code[at], 0x37180040u); // tbnz x0, #3, over the B
    CHECK_EQ(result.code[at + 1] & 0xfc000000u, 0x14000000u);
    CHECK((at + 1 + (result.code[at + 1] & 0x03ffffffu)) * 4 >= result.main_code_bytes);
    release(&result);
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

// Every vector INS lane selector must remain a vector operand, even when
// the same bits would select a GPR copy under the other encoding of bit 29.
static void test_vector_lane_encoding(void) {
    static const unsigned vector_pairs[][2] = {{26, 3}, {1, 26}};
    for (unsigned size = 0; size < 4; ++size) {
        unsigned lanes = 16u >> size;
        unsigned count = lanes * lanes;
        for (unsigned pair = 0; pair < sizeof(vector_pairs) / sizeof(vector_pairs[0]); ++pair) {
            for (unsigned word = 0; word < FN_CODE_WORDS; ++word) source[word] = NOP;
            for (unsigned word = 0; word < count; ++word) {
                unsigned destination_lane = word / lanes;
                unsigned source_lane = word % lanes;
                unsigned imm5 = (2u * destination_lane + 1u) << size;
                unsigned imm4 = source_lane << size;
                source[word] = 0x6e000400u | imm5 << 16 | imm4 << 11 |
                               vector_pairs[pair][1] << 5 | vector_pairs[pair][0];
            }

            AArch64TranslateRequest request = {
                .source = source,
                .guest_page = UINT64_C(0x400000),
                .bank_base = (uintptr_t)UINT64_C(0x100000000),
                .shadow_base = (uintptr_t)UINT64_C(0x100010000),
                .immutable = 1,
            };
            AArch64TranslateResult result;
            int status = aarch64_translate_page(&request, &result);
            CHECK_EQ(status, 0);
            if (status) return;
            const uint32_t *code = result.code;
            for (unsigned word = 0; word < count; ++word) {
                uint32_t offset = aarch64_offset_bytes(&result.offsets, word);
                CHECK_EQ(offset, word * 4);
                CHECK_EQ(code[offset / 4], source[word]);
            }
            free(result.code);
            aarch64_offset_map_free(result.offsets);
            free(result.stub_pcs);
        }
    }
}

int main(void) {
    test_offset_map();
    test_expanded_word_offsets();
    test_call_sites();
    test_cold_exits();
    test_inline_sites();
    test_test_branches();
    test_same_source();
    test_vector_lane_encoding();
    return check_result();
}

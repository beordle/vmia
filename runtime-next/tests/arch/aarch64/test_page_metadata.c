// What the aarch64 translator (runtime/arch/aarch64/shadow_emit.c) keeps about each translated
// guest page: the offset map from guest words to shadow code, which aarch64_shadow_guest_pc
// inverts, and how a later translation recognises the same page contents
// (aarch64_page_same_source). Only the emitted metadata is checked, so this runs on any host.

#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { NOP = 0xd503201fu, ADD_X0_X0_1 = 0x91000400u, B_FORWARD_2 = 0x14000002u };

// shadow_entry.S is aarch64 assembly, not built here. Only aarch64_build_bank_header refers to it,
// which no test calls.
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

static uint32_t source[FN_PAGE_WORDS];

// Every guest word maps to the shadow code that starts with it, and back.
static void test_offset_map(void) {
    for (size_t w = 0; w < FN_PAGE_WORDS; ++w) source[w] = w % 3 == 0 ? ADD_X0_X0_1 : w % 3 == 1 ? NOP : B_FORWARD_2;
    AArch64TranslateRequest request = {
        .source = source,
        .guest_page = UINT64_C(0x400000),
        .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000),
        .immutable = 1,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    CHECK_EQ(result.offset_map[0], 0);
    CHECK(result.main_code_bytes <= result.code_bytes);
    AArch64ShadowPage page = {
        .guest_page = request.guest_page,
        .shadow_base = request.shadow_base,
        .offset_map = result.offset_map,
        .main_code_bytes = result.main_code_bytes,
        .stub_pcs = result.stub_pcs,
        .stub_pc_count = result.stub_pc_count,
    };
    for (size_t w = 0; w < FN_PAGE_WORDS; ++w) {
        CHECK(result.offset_map[w] % 4 == 0);
        CHECK(result.offset_map[w] < result.main_code_bytes);
        if (w) CHECK(result.offset_map[w] > result.offset_map[w - 1]);
        CHECK_EQ(aarch64_shadow_guest_pc(&page, request.shadow_base + result.offset_map[w]),
                 request.guest_page + 4 * w);
    }
    free(result.code);
    free(result.offset_map);
    free(result.stub_pcs);
}

// A page the guest can write is compared word for word with its copy; an immutable one only by
// digest, without a copy.
static void test_same_source(void) {
    for (size_t w = 0; w < FN_PAGE_WORDS; ++w) source[w] = NOP;
    unsigned char digest[32], other[32];
    memset(digest, 0x5a, sizeof(digest));
    memcpy(other, digest, sizeof(other));
    other[31] ^= 1;

    AArch64ShadowPage immutable = {.immutable = 1};
    memcpy(immutable.digest, digest, sizeof(digest));
    CHECK(aarch64_page_same_source(&immutable, source, 1, digest));
    CHECK(!aarch64_page_same_source(&immutable, source, 1, other));
    CHECK(!aarch64_page_same_source(&immutable, source, 0, digest));

    uint32_t *snapshot = malloc(FN_PAGE_SIZE);
    CHECK(snapshot != NULL);
    if (!snapshot) return;
    memcpy(snapshot, source, FN_PAGE_SIZE);
    AArch64ShadowPage writable = {.snapshot = snapshot};
    CHECK(aarch64_page_same_source(&writable, source, 0, other));
    CHECK(!aarch64_page_same_source(&writable, source, 1, digest));
    source[FN_PAGE_WORDS - 1] = ADD_X0_X0_1;
    CHECK(!aarch64_page_same_source(&writable, source, 0, other));
    free(snapshot);
}

int main(void) {
    test_offset_map();
    test_same_source();
    return check_result();
}

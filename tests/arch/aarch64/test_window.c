// What the aarch64 translator's window mode (runtime/arch/aarch64/shadow_emit.c, "Guest windows")
// emits for one guest instruction of each kind: the words of its translation, in line. Only the
// emitted code is inspected, so this runs on any host; guest_window.c runs it against the code
// emitted without the mode, on an aarch64 CPU.

#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// shadow_entry.S is aarch64 assembly, not built here (test_digest.c).
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_learn_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

enum { NOP = 0xd503201fu, MAX_WORDS = 8, TRAP = 0 }; // a chunked window's chunks: 2^24 bytes

typedef struct {
    const char *text;
    int window;
    uint32_t insn;
    uint32_t words[MAX_WORDS]; // what it translates to, up to a 0; TRAP alone: a branch to its trap stub
} Case;

static const Case cases[] = {
    // Accesses of one register, through the register offset form.
    {"ldr x0, [x1]", AARCH64_WINDOW_LINEAR, 0xf9400020u, {0xf8616b60u}},
    {"ldr x0, [x1] (4G)", AARCH64_WINDOW_LINEAR_4G, 0xf9400020u, {0xf8614b60u}},
    {"ldr x0, [x1, #8]", AARCH64_WINDOW_LINEAR, 0xf9400420u, {0x9100203au, 0xf87a6b60u}},
    {"ldr x0, [x1, #8] (4G)", AARCH64_WINDOW_LINEAR_4G, 0xf9400420u, {0x9100203au, 0xf87a4b60u}},
    {"ldr q3, [x2, #0xfff0]", AARCH64_WINDOW_LINEAR, 0x3dfffc43u, {0x91403c5au, 0x913fc35au, 0x3cfa6b63u}},
    {"ldur x0, [x2, #-8]", AARCH64_WINDOW_LINEAR, 0xf85f8040u, {0xd100205au, 0xf87a6b60u}},
    {"ldr x0, [x2, w3, sxtw #3]", AARCH64_WINDOW_LINEAR, 0xf863d840u, {0x8b23cc5au, 0xf87a6b60u}},
    {"ldr x0, [x2, #-8]!", AARCH64_WINDOW_LINEAR, 0xf85f8c40u, {0xd100205au, 0xf87a6b60u, 0xaa1a03e2u}},
    {"ldr x0, [x2], #-8", AARCH64_WINDOW_LINEAR, 0xf85f8440u, {0xf8626b60u, 0xd1002042u}},
    {"strb w1, [x2], #1 (4G)", AARCH64_WINDOW_LINEAR_4G, 0x38001441u, {0x38224b61u, 0x91000442u}},
    // A virtual base register: in a temporary, kept meanwhile in FN_SCRATCH0.
    {"ldr x0, [x26]", AARCH64_WINDOW_LINEAR, 0xf9400340u, {0xf9001789u, 0xf9400789u, 0xf8696b60u, 0xf9401789u}},
    // The rest, through x26.
    {"ldp x2, x3, [x0]", AARCH64_WINDOW_LINEAR, 0xa9400c02u, {0x8b00037au, 0xa9400f42u}},
    {"ldp x2, x3, [x0, #16] (4G)", AARCH64_WINDOW_LINEAR_4G, 0xa9410c02u, {0x9100401au, 0x8b3a437au, 0xa9400f42u}},
    {"stp x3, x2, [x1, #16]!", AARCH64_WINDOW_LINEAR, 0xa9810823u, {0x8b01037au, 0xa9010b43u, 0x91004021u}},
    {"stp x3, x2, [x1], #16", AARCH64_WINDOW_LINEAR, 0xa8810823u, {0x8b01037au, 0xa9000b43u, 0x91004021u}},
    {"ldxr x0, [x2]", AARCH64_WINDOW_LINEAR, 0xc85f7c40u, {0x8b02037au, 0xc85f7f40u}},
    {"stxr w1, x0, [x2] (4G)", AARCH64_WINDOW_LINEAR_4G, 0xc8017c40u, {0x8b22437au, 0xc8017f40u}},
    {"ld1 {v0.16b, v1.16b}, [x2], #32", AARCH64_WINDOW_LINEAR, 0x4cdfa040u, {0x8b02037au, 0x4c40a340u, 0x91008042u}},
    {"ld1 {v2.s}[1], [x4], x3", AARCH64_WINDOW_LINEAR, 0x0dc39082u, {0x8b04037au, 0x0d409342u, 0x8b030084u}},
    {"stlurb w14, [x0, #-139]", AARCH64_WINDOW_LINEAR, 0x1917500eu, {0x8b00037au, 0x1917534eu}},
    {"stlurb w14, [x0, #-139] (4G)", AARCH64_WINDOW_LINEAR_4G, 0x1917500eu,
     {0xd1022c1au, 0x8b3a437au, 0x1900034eu}},
    {"dc zva, x2",AARCH64_WINDOW_LINEAR, 0xd50b7422u, {0xaa0203fau, 0x8b1a037au, 0xd50b743au}},
    // SP: the host's for accesses and its own arithmetic, the guest's as a value.
    {"ldr x0, [sp, #8]", AARCH64_WINDOW_LINEAR, 0xf94007e0u, {0xf94007e0u}},
    {"stp x29, x30, [sp, #-16]!", AARCH64_WINDOW_LINEAR, 0xa9bf7bfdu, {0xa9bf7bfdu}},
    {"sub sp, sp, #64", AARCH64_WINDOW_LINEAR, 0xd10103ffu, {0xd10103ffu}},
    {"sub sp, sp, x1", AARCH64_WINDOW_LINEAR, 0xcb2163ffu, {0xcb2163ffu}},
    {"add w0, wsp, #4", AARCH64_WINDOW_LINEAR, 0x110013e0u, {0x110013e0u}},
    {"mov x29, sp", AARCH64_WINDOW_LINEAR, 0x910003fdu, {0x910003fdu, 0xcb1b03bdu}},
    {"mov x29, sp (4G)", AARCH64_WINDOW_LINEAR_4G, 0x910003fdu, {0x910003fdu, 0xcb1b03bdu}},
    {"mov sp, x5", AARCH64_WINDOW_LINEAR, 0x910000bfu, {0x910000bau, 0x8b3b635fu}},
    {"and sp, x2, #~15", AARCH64_WINDOW_LINEAR, 0x927cec5fu, {0x927cec5au, 0x8b3b635fu}},
    {"cmp sp, x5", AARCH64_WINDOW_LINEAR, 0xeb2563ffu, {0x910003fau, 0xcb1b035au, 0xeb25635fu}},
    {"add wsp, w0, #4", AARCH64_WINDOW_LINEAR, 0x1100101fu, {TRAP}},
    // Memory tags and SVE.
    {"stgp x0, x1, [x2]", AARCH64_WINDOW_LINEAR, 0x69000440u, {TRAP}},
    {"ld1d {z0.d}, p0/z, [x0]", AARCH64_WINDOW_LINEAR, 0xa5e0a000u, {TRAP}},
    // A chunked window (chunks of 2^24 bytes): the delta of the address's chunk from the table at x27.
    {"ldr x0, [x1] (chunked)", AARCH64_WINDOW_CHUNKED, 0xf9400020u, {0xd358dc3au, 0xf87a7b7au, 0xf87a6820u}},
    {"ldr x0, [x1, #8] (chunked)", AARCH64_WINDOW_CHUNKED, 0xf9400420u,
     {0x9100203au, 0xd358df5au, 0xf87a7b7au, 0x8b01035au, 0xf9400740u}},
    {"ldr x0, [x2, #-8]! (chunked)", AARCH64_WINDOW_CHUNKED, 0xf85f8c40u,
     {0xd100205au, 0xd358df5au, 0xf87a7b7au, 0x8b02035au, 0xf85f8340u, 0xd1002042u}},
    {"ldr x0, [x2, w3, sxtw #3] (chunked)", AARCH64_WINDOW_CHUNKED, 0xf863d840u,
     {0x8b23cc5au, 0xd358df5au, 0xf87a7b7au, 0x8b02035au, 0xf863db40u}},
    {"ldp x2, x3, [x0, #16] (chunked)", AARCH64_WINDOW_CHUNKED, 0xa9410c02u,
     {0x9100401au, 0xd358df5au, 0xf87a7b7au, 0x8b00035au, 0xa9410f42u}},
    {"mov x29, sp (chunked)", AARCH64_WINDOW_CHUNKED, 0x910003fdu,
     {0x910003fau, 0xd358ff5au, 0xb269a35au, 0xf87a7b7au, 0x8b3a63fau, 0x9100035du}},
    {"mov sp, x5 (chunked)", AARCH64_WINDOW_CHUNKED, 0x910000bfu,
     {0xf9002389u, 0x910000a9u, 0xd358dd3au, 0xf87a7b7au, 0x8b3a613fu, 0xf9402389u}},
    {"ldr x0, [sp, #8] (chunked)", AARCH64_WINDOW_CHUNKED, 0xf94007e0u, {0xf94007e0u}},
    // What has no memory operand goes as it is.
    {"add x0, x1, #8", AARCH64_WINDOW_LINEAR, 0x91002020u, {0x91002020u}},
    {"adr x0, .", AARCH64_WINDOW_LINEAR, 0x10000000u, {0}}, // (a MOV of the pc: not checked)
};

static uint32_t source[FN_CODE_WORDS];

static int translate(int window, int redirect, AArch64TranslateResult *result) {
    AArch64TranslateRequest request = {
        .source = source, .guest_page = UINT64_C(0x400000), .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000), .immutable = 1, .window = window, .window_shift = 24,
        .redirect_low_window = redirect, .fixed_bias = redirect ? (uintptr_t)UINT64_C(0x7f0000000000) : 0,
    };
    memset(result, 0, sizeof(*result));
    return aarch64_translate_page(&request, result);
}

static void result_free(AArch64TranslateResult *result) {
    free(result->code);
    aarch64_offset_map_free(result->offsets);
    free(result->stub_pcs);
    free(result->exits);
}

static void check_case(const Case *c) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = NOP;
    source[0] = c->insn;
    AArch64TranslateResult result;
    if (translate(c->window, 0, &result)) {
        fprintf(stderr, "%s: no translation\n", c->text);
        ++check_failures;
        return;
    }
    size_t start = aarch64_offset_bytes(&result.offsets, 0) / 4, end = aarch64_offset_bytes(&result.offsets, 1) / 4;
    size_t expected = 0;
    while (expected < MAX_WORDS && c->words[expected]) ++expected;
    int ok;
    if (!c->words[0] && c->insn == 0x10000000u) {
        ok = 1;
    } else if (!expected) { // a trap: one B to its stub, out of line
        ok = end - start == 1 && (result.code[start] & 0xfc000000u) == 0x14000000u;
    } else {
        ok = end - start == expected && !memcmp(&result.code[start], c->words, expected * 4);
    }
    if (!ok) {
        fprintf(stderr, "%s:", c->text);
        for (size_t w = start; w < end; ++w) fprintf(stderr, " %08x", result.code[w]);
        fprintf(stderr, "\n");
        ++check_failures;
    }
    result_free(&result);
}

int main(void) {
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) check_case(&cases[i]);
    // A window does not go with the redirection of low addresses, nor does a mode that is none.
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = NOP;
    AArch64TranslateResult result;
    CHECK_EQ(translate(AARCH64_WINDOW_LINEAR, 1, &result), -1);
    CHECK_EQ(translate(4, 0, &result), -1);
    CHECK_EQ(translate(AARCH64_WINDOW_LINEAR_4G, 0, &result), 0);
    result_free(&result);
    return check_result();
}

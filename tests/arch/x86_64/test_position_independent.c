// Position-independent translation (X86TranslateRequest.position_independent), which code in the
// instance's shared banks gets in a guest window, so that it runs in every view of the banks
// (engine/shadow/x86_64.h, X86SharedBanks.view; refactor/22-single-process.md, section 15.8): a block
// translated for its bank at one address and for the same bank at another, every address of the
// request moved by the same distance (the bank's whole frame: its stubs, table slot and cells), is
// the same code, byte for byte, but for the entry address in its header. Without it, guest windows'
// code names host addresses (an inline target site's jumps, the system call stub, LEA of a guest
// RIP-relative address), which this checks the test would see.
//
// The guest code is the seeded bytes test_digest.c translates: every kind of instruction, prefix and
// memory operand, ending blocks with every kind of branch, system calls and traps.

#include "arch/x86_64/shadow_emit.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BLOCKS = 40000, SOURCE_BYTES = 1 << 20 };

static uint64_t rng = 0x9e3779b97f4a7c15u;
static uint64_t next_random(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

static unsigned char source[SOURCE_BYTES];

// The request for the block at `at` of the source, in a bank at `bank`.
static X86TranslateRequest request(const X86TranslateRequest *kind, size_t at, uintptr_t bank) {
    X86TranslateRequest req = *kind;
    req.bytes = source + at;
    req.max_bytes = 4096;
    req.guest_rip = UINT64_C(0x400000) + at;
    req.shadow_base = bank + 0x100000;
    req.indirect_tramp = bank + 0x10;
    req.direct_tramp = bank + 0x20;
    req.syscall_tramp = bank + 0x30;
    req.trap_tramp = bank + 0x40;
    req.learn_tramp = bank + 0x50;
    req.exit_tramp = bank + 0x70;
    req.trap_exit_tramp = bank + 0x80;
    req.table_slot = bank + 0x60;
    req.shared_cells_slot = bank + 0x68;
    req.cell_top = bank + 0x4000000;
    return req;
}

// How many of the blocks differ beyond their headers' entry addresses between a bank at `first` and
// one at `second`, translated as `kind`; *translated counts the blocks.
static size_t differing(const X86TranslateRequest *kind, uintptr_t first, uintptr_t second, size_t *translated) {
    size_t differ = 0;
    *translated = 0;
    rng = 0x2545f4914f6cdd1du;
    for (size_t block = 0; block < BLOCKS; ++block) {
        size_t at = (size_t)(next_random() % (SOURCE_BYTES - 4096));
        X86TranslateRequest a = request(kind, at, first), b = request(kind, at, second);
        X86TranslateResult ra, rb;
        memset(&ra, 0, sizeof(ra));
        memset(&rb, 0, sizeof(rb));
        int ea = x86_64_translate_block(&a, &ra), eb = x86_64_translate_block(&b, &rb);
        CHECK(ea == eb);
        if (ea || eb) {
            if (!ea) free(ra.code);
            if (!eb) free(rb.code);
            continue;
        }
        ++*translated;
        uint64_t entry_a, entry_b;
        memcpy(&entry_a, ra.code + 8, 8);
        memcpy(&entry_b, rb.code + 8, 8);
        CHECK(entry_a == a.shadow_base + 16 && entry_b == b.shadow_base + 16);
        int same = ra.code_bytes == rb.code_bytes && ra.guest_bytes == rb.guest_bytes && ra.exit_count == rb.exit_count &&
                   ra.cell_count == rb.cell_count && !memcmp(ra.code, rb.code, 8) &&
                   !memcmp(ra.code + 16, rb.code + 16, ra.code_bytes - 16);
        for (size_t e = 0; same && e < ra.exit_count; ++e)
            same = ra.exits[e].patch_offset == rb.exits[e].patch_offset && ra.exits[e].target_rip == rb.exits[e].target_rip;
        differ += !same;
        free(ra.code);
        free(rb.code);
    }
    return differ;
}

int main(void) {
    for (size_t i = 0; i < SOURCE_BYTES; i += 8) {
        uint64_t word = next_random();
        memcpy(source + i, &word, 8);
    }
    // The instance's banks, and a view of them half a gigabyte (one set of banks) on, as the Linux
    // host places them (host/linux/shadow_x86_64.c, shared_view_make); and one far beyond reach of a
    // disp32, where a host address that stays in the code would differ in its far form too.
    const uintptr_t base = (uintptr_t)UINT64_C(0x500000000000), near = base + (UINT64_C(8) << 26),
                    far = (uintptr_t)UINT64_C(0x7f2000000000);
    static const struct {
        const char *name;
        X86TranslateRequest kind;
    } kinds[] = {
        {"linear", {.immutable = 1, .window = X86_WINDOW_LINEAR}},
        {"chunked", {.immutable = 1, .window = X86_WINDOW_CHUNKED, .window_shift = 24}},
        {"chunked-21", {.immutable = 1, .window = X86_WINDOW_CHUNKED, .window_shift = 21}},
        {"linear-polling", {.immutable = 1, .window = X86_WINDOW_LINEAR, .poll_safe_points = 1}},
        // Translated ahead of time (refactor/27-shared-translations.md, section 13): nothing writes the
        // code once placed, and it runs at any address with the bank's frame around it.
        {"chunked-ahead-of-time", {.immutable = 1, .ahead_of_time = 1, .window = X86_WINDOW_CHUNKED, .window_shift = 24}},
    };
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        X86TranslateRequest kind = kinds[k].kind;
        size_t translated, with_near, with_far, without;
        kind.position_independent = 1;
        with_near = differing(&kind, base, near, &translated);
        with_far = differing(&kind, base, far, &translated);
        kind.position_independent = 0;
        without = differing(&kind, base, near, &translated);
        printf("%s: %zu blocks; differing with position independence %zu, %zu (far); without %zu\n", kinds[k].name,
               translated, with_near, with_far, without);
        CHECK(translated > BLOCKS / 2);
        CHECK(with_near == 0);
        CHECK(with_far == 0);
        CHECK(without > 0); // the test sees what position independence changes
    }
    return check_result();
}

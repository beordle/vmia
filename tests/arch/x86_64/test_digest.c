// What the x86-64 translator (runtime/arch/x86_64/shadow_emit.c) emits, as one digest per kind of
// request, against the digests it emitted when they were last meant to change. A change of the
// emitter that changes no code it was not meant to change keeps them all: a new mode of
// translation, chosen as a block is translated (X86TranslateRequest.ahead_of_time, ...), leaves
// the code of every block without it as it was, byte for byte, which this shows.
//
// The guest code is bytes of a seeded generator, the same every run: x86's opcode map is dense,
// so they decode as every kind of instruction, prefix and memory operand, and end blocks with
// direct and indirect branches, system calls and traps. Each block is translated at the same
// addresses under each request below, with the lookup table's hash set as each host may have it
// (x86_table_hash), so the digests are the host's to none.
//
// When a change of the emitter is meant to change what it emits, the test says what it emits now:
// those digests go into `expected` in the same commit, which says why. DIGEST_PRINT=1 prints them
// without failing.

#include "arch/x86_64/shadow_emit.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BLOCKS = 200000, SOURCE_BYTES = 1 << 20 };

static uint64_t rng = 0x9e3779b97f4a7c15u;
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

typedef struct {
    const char *name;
    X86TranslateRequest request; // the fields that choose how it translates
    X86TableHash table_hash;
    uint64_t expected;
} Kind;

// Exits are a call to a stub of the bank and their data (shadow_emit.c, emit_handover_stub): the
// digests of every kind but ahead-of-time are those the translator without guest windows and without
// ahead-of-time translation emits for the same requests.
static Kind kinds[] = {
    {"immutable", {.immutable = 1}, X86_TABLE_HASH_SWAP, 0xf73ee783cef867b9u},
    {"immutable-crc32c", {.immutable = 1}, X86_TABLE_HASH_CRC32C, 0x4045330fff835e45u},
    {"mutable", {.immutable = 0}, X86_TABLE_HASH_SWAP, 0x9350c1aa7701616bu},
    {"windows", {.immutable = 1, .frames_on_stack = 1, .poll_safe_points = 1, .divert = 1}, X86_TABLE_HASH_SWAP,
     0x6ff3375b974e3dc0u},
    {"checked", {.immutable = 0, .check_source = 1}, X86_TABLE_HASH_SWAP, 0x4035ed19ae785b4bu},
    {"ahead-of-time", {.immutable = 1, .ahead_of_time = 1}, X86_TABLE_HASH_SWAP, 0x7e9395eadf993a0eu},
    // The guest window's variants (arch/x86_64/window.h): Linux's GS base, and Windows' TEB slot and
    // reserved r15.
    {"window-gs", {.immutable = 1, .window = X86_WINDOW_LINEAR, .position_independent = 1}, X86_TABLE_HASH_SWAP,
     0x1584333e0df7c164u},
    {"window-slot",
     {.immutable = 1, .frames_on_stack = 1, .poll_safe_points = 1, .divert = 1, .window = X86_WINDOW_SLOT,
      .position_independent = 1, .window_slot = 0x1488},
     X86_TABLE_HASH_SWAP, 0xfa94a797fabdc8aeu},
    {"window-reg",
     {.immutable = 1, .frames_on_stack = 1, .poll_safe_points = 1, .divert = 1, .window = X86_WINDOW_REG,
      .position_independent = 1, .window_slot = 0x1488},
     X86_TABLE_HASH_SWAP, 0xdbc1f7ba1b036673u},
};

static unsigned char source[SOURCE_BYTES];

int main(void) {
    for (size_t i = 0; i < SOURCE_BYTES; i += 8) {
        uint64_t word = next_random();
        memcpy(source + i, &word, 8);
    }
    const uintptr_t base = (uintptr_t)UINT64_C(0x7f0000000000);
    int print = getenv("DIGEST_PRINT") != NULL;
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        Kind *kind = &kinds[k];
        x86_table_hash = kind->table_hash;
        uint64_t digest = 0xcbf29ce484222325u, translated = 0;
        rng = 0x2545f4914f6cdd1du;
        for (size_t block = 0; block < BLOCKS; ++block) {
            size_t at = (size_t)(next_random() % (SOURCE_BYTES - 4096));
            X86TranslateRequest req = kind->request;
            req.bytes = source + at;
            req.max_bytes = 4096;
            req.guest_rip = UINT64_C(0x400000) + at;
            req.shadow_base = base + 0x100000;
            req.indirect_tramp = base + 0x10;
            req.direct_tramp = base + 0x20;
            req.syscall_tramp = base + 0x30;
            req.trap_tramp = base + 0x40;
            req.learn_tramp = base + 0x50;
            req.exit_tramp = base + 0x70;
            req.trap_exit_tramp = base + 0x80;
            req.table_slot = base + 0x60;
            req.shared_cells_slot = base + 0x68;
            req.cell_top = base + 0x4000000;
            X86TranslateResult out;
            memset(&out, 0, sizeof(out));
            int error = x86_64_translate_block(&req, &out);
            digest = fnv_u64(digest, (uint64_t)error);
            if (error) continue;
            ++translated;
            digest = fnv(digest, out.code, out.code_bytes);
            digest = fnv_u64(digest, out.guest_bytes);
            digest = fnv_u64(digest, out.exit_count);
            for (size_t e = 0; e < out.exit_count; ++e) {
                digest = fnv_u64(digest, out.exits[e].target_rip);
                digest = fnv_u64(digest, out.exits[e].patch_offset);
                digest = fnv_u64(digest, (uint64_t)out.exits[e].patchable);
            }
            digest = fnv_u64(digest, out.return_rip);
            digest = fnv_u64(digest, out.cell_count);
            free(out.code);
        }
        if (print || digest != kind->expected)
            printf("    {\"%s\", ..., 0x%016llxu}, // %llu blocks translated\n", kind->name,
                   (unsigned long long)digest, (unsigned long long)translated);
        if (!print && digest != kind->expected) {
            fprintf(stderr, "%s: the emitted code changed (expected 0x%016llx)\n", kind->name,
                    (unsigned long long)kind->expected);
            ++check_failures;
        }
    }
    return check_result();
}

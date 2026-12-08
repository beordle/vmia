// A block the x86-64 translator (runtime/arch/x86_64/shadow_emit.c) translates ahead of time
// (X86TranslateRequest.ahead_of_time): nothing writes its code once it is placed, so it has no
// inline target site (whose learn stub goes to learn_tramp) and no exit stub that asks the engine
// to link the exit (a call to exit_tramp); its exits are still reported, for whoever lays the
// translations out to link. The same block translated without it has both. Only the emitted code
// is inspected.

#include "block_harness.h"

// Where the code would jump for each trampoline: distinct, so a jump to one tells which.
enum { DIRECT = 0x8000, LEARN = 0x8100, INDIRECT = 0x8200, EXIT = 0x8300, TRAP_EXIT = 0x8400 };

// Whether the block's code holds a `jmp rel32` to `code + to`.
static int jumps_to(const X86TranslateResult *result, size_t to) {
    for (size_t i = 0; i + 5 <= result->code_bytes; ++i) {
        if (result->code[i] != 0xe9) continue;
        int32_t rel;
        memcpy(&rel, result->code + i + 1, 4);
        if ((int64_t)i + 5 + rel == (int64_t)to) return 1;
    }
    return 0;
}

// Whether the block's code holds a `call rel32` to `code + to` (an exit's stub, shadow_emit.c,
// emit_handover_stub).
static int calls_to(const X86TranslateResult *result, size_t to) {
    for (size_t i = 0; i + 5 <= result->code_bytes; ++i) {
        if (result->code[i] != 0xe8) continue;
        int32_t rel;
        memcpy(&rel, result->code + i + 1, 4);
        if ((int64_t)i + 5 + rel == (int64_t)to) return 1;
    }
    return 0;
}

static void translate_block(const unsigned char *insns, size_t len, int ahead_of_time, X86TranslateResult *result) {
    X86TranslateRequest req = {
        .bytes = insns,
        .max_bytes = len,
        .guest_rip = GUEST_RIP,
        .shadow_base = (uintptr_t)code,
        .indirect_tramp = (uintptr_t)code + INDIRECT,
        .direct_tramp = (uintptr_t)code + DIRECT,
        .syscall_tramp = (uintptr_t)code + INDIRECT,
        .trap_tramp = (uintptr_t)code + INDIRECT,
        .learn_tramp = (uintptr_t)code + LEARN,
        .exit_tramp = (uintptr_t)code + EXIT,
        .trap_exit_tramp = (uintptr_t)code + TRAP_EXIT,
        .table_slot = (uintptr_t)code + CODE_BYTES - 8,
        .shared_cells_slot = (uintptr_t)code + CODE_BYTES - 8,
        .cell_top = (uintptr_t)code + CODE_BYTES - 8,
        .immutable = 1,
        .ahead_of_time = ahead_of_time,
    };
    memset(result, 0, sizeof *result);
    CHECK_EQ(x86_64_translate_block(&req, result), 0);
    CHECK_EQ(result->guest_bytes, len);
}

// A block ending in a conditional branch: two direct exits.
static void check_direct_exits(void) {
    static const unsigned char jne[] = {0x75, 0x10};
    X86TranslateResult normal, aot;
    translate_block(jne, sizeof jne, 0, &normal);
    translate_block(jne, sizeof jne, 1, &aot);
    CHECK(calls_to(&normal, EXIT));
    CHECK(!calls_to(&aot, EXIT));
    CHECK(jumps_to(&aot, INDIRECT));
    CHECK_EQ(aot.exit_count, normal.exit_count);
    CHECK_EQ(aot.exit_count, 2);
    for (size_t i = 0; i < aot.exit_count; ++i) {
        CHECK_EQ(aot.exits[i].target_rip, normal.exits[i].target_rip);
        // Its rel32 goes to its stub, in the block, until it is linked.
        CHECK(aot.exits[i].patchable);
        size_t at = X86_BLOCK_HEADER_BYTES + aot.exits[i].patch_offset;
        CHECK(at % 4 == 0);
        int32_t rel;
        memcpy(&rel, aot.code + at, 4);
        CHECK(rel > 0 && at + 4 + (size_t)rel < aot.code_bytes);
    }
    free(normal.code);
    free(aot.code);
}

// A block ending in an indirect branch: an inline target site, unless ahead of time.
static void check_site(const unsigned char *insn, size_t len) {
    X86TranslateResult normal, aot;
    translate_block(insn, len, 0, &normal);
    translate_block(insn, len, 1, &aot);
    CHECK(normal.inline_learn_offset != 0);
    CHECK(jumps_to(&normal, LEARN));
    CHECK_EQ(aot.inline_learn_offset, 0);
    CHECK_EQ(aot.inline_link_offset, 0);
    CHECK(!jumps_to(&aot, LEARN));
    CHECK(!calls_to(&aot, EXIT));
    free(normal.code);
    free(aot.code);
}

int main(void) {
    if (harness_init(NULL)) return 1;
    check_direct_exits();
    check_site(BYTES(0xc3));       // ret
    check_site(BYTES(0xff, 0xe0)); // jmp rax
    check_site(BYTES(0xff, 0xd0)); // call rax
    return check_result();
}

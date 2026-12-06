// Guest instructions with a target relative to their own address, which the translator must point
// at the translation of that target (runtime/arch/x86_64/shadow_emit.c): the branches every
// program has, each of whose ways is a direct exit of the block, and XBEGIN's fallback, where an
// aborted transaction goes on.

#include "block_harness.h"

// Translates XBEGIN (`len` bytes, its relative fallback `rel`), then runs its translation from the
// address its fallback points to, as an abort does: the block leaves for the guest fallback with
// every register the guest's.
static void check_xbegin(const unsigned char *insn, size_t len, int64_t rel) {
    reset();
    X86TranslateResult result;
    unsigned char *entry = translate(insn, len, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (!entry) return;
    CHECK_EQ(result.guest_bytes, len);
    // The fallback and the next instruction, each an exit of the block.
    CHECK_EQ(result.exit_count, 2);
    CHECK_EQ(result.exits[0].target_rip, GUEST_RIP + len + (uint64_t)rel);
    CHECK_EQ(result.exits[1].target_rip, GUEST_RIP + len);
    free(result.code);
    CHECK(entry[0] == 0xc7 && entry[1] == 0xf8); // XBEGIN rel32, whatever the guest's size
    int32_t rel32;
    memcpy(&rel32, entry + 2, 4);
    test_entry = (uintptr_t)entry + 6 + rel32;
    CHECK(test_entry > (uintptr_t)entry + 6 && test_entry < (uintptr_t)code + CODE_BYTES / 2);
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s:%d: XBEGIN's fallback faulted\n", __FILE__, __LINE__);
        ++check_failures;
        return;
    }
    test_run_block();
    CHECK_EQ(test_exit_rip, GUEST_RIP + len + (uint64_t)rel);
    check_others_kept(0);
}

// Translates the branch (`len` bytes) after `cmp rcx, 1`, at `offset` in the code buffer, then
// runs it with `rcx`: the block leaves for `expected`, with every register the guest's. Each
// `jmp` or `jcc` the engine may link (every direct exit of an immutable block but XBEGIN's; a
// conditional branch goes on in the block, as a superblock, and leaves with a `jcc`) has its rel32
// at a 4-byte boundary, whatever the offset: the engine rewrites it while other threads run it,
// with one 4-byte store, which another CPU's instruction fetch sees whole only there
// (engine/shadow/x86_64.c, set_rel32). It once could straddle two cache lines, and a thread that
// fetched it as another thread linked it jumped anywhere (go build and HotSpot died of SIGSEGV).
static void check_branch(const unsigned char *insn, size_t len, size_t offset, uint64_t rcx, uint64_t expected) {
    reset();
    unsigned char block[16] = {0x48, 0x83, 0xf9, 0x01}; // cmp rcx, 1
    memcpy(block + 4, insn, len);
    X86TranslateResult result;
    unsigned char *entry = translate_at(block, 4 + len, GUEST_RIP, offset, &result);
    CHECK(entry != NULL);
    if (!entry) return;
    CHECK_EQ(result.guest_bytes, 4 + len);
    free(result.code);
    for (size_t i = 0; i < result.exit_count; ++i) {
        const unsigned char *rel = entry + result.exits[i].patch_offset;
        CHECK(result.exits[i].patchable && (rel[-1] == 0xe9 || (rel[-2] == 0x0f && (rel[-1] & 0xf0) == 0x80)));
        CHECK_EQ((uintptr_t)rel % 4, 0);
    }
    test_regs_in.gpr[RCX] = rcx;
    test_entry = (uintptr_t)entry;
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s:%d: the branch's translation faulted\n", __FILE__, __LINE__);
        ++check_failures;
        return;
    }
    test_run_block();
    CHECK_EQ(test_exit_rip, expected);
    check_others_kept(1u << RCX | (insn[0] == 0xe8 ? 1u << RSP : 0)); // a call pushes its return address
}

static void check_branches(void) {
    const uint64_t next = GUEST_RIP + 4; // after the cmp
    for (size_t offset = 0; offset < 16; ++offset) {
        check_branch(BYTES(0xeb, 0x10), offset, 1, next + 2 + 0x10);                         // jmp rel8
        check_branch(BYTES(0xe9, 0x00, 0x01, 0x00, 0x00), offset, 1, next + 5 + 0x100);       // jmp rel32
        check_branch(BYTES(0xe8, 0x00, 0x01, 0x00, 0x00), offset, 1, next + 5 + 0x100);       // call rel32
        check_branch(BYTES(0x74, 0x10), offset, 1, next + 2 + 0x10);                         // je, taken
        check_branch(BYTES(0x74, 0x10), offset, 2, next + 2);                                // je, not taken
        check_branch(BYTES(0x0f, 0x85, 0xf0, 0xff, 0xff, 0xff), offset, 2, next + 6 - 0x10); // jne rel32, taken
        check_branch(BYTES(0x0f, 0x85, 0xf0, 0xff, 0xff, 0xff), offset, 1, next + 6);        // jne rel32, not taken
        check_branch(BYTES(0xe2, 0x10), offset, 3, next + 2 + 0x10);                         // loop, taken
        check_branch(BYTES(0xe2, 0x10), offset, 1, next + 2);                                // loop, not taken
        check_branch(BYTES(0xe3, 0x10), offset, 0, next + 2 + 0x10);                         // jrcxz, taken
        check_branch(BYTES(0xe3, 0x10), offset, 1, next + 2);                                // jrcxz, not taken
        check_branch(BYTES(0x90), offset, 1, next + 1);                                      // the block's end
    }
}

int main(void) {
    if (harness_init(NULL)) return 1;
    check_branches();
    check_xbegin(BYTES(0xc7, 0xf8, 0x00, 0x01, 0x00, 0x00), 0x100);
    check_xbegin(BYTES(0xc7, 0xf8, 0xf0, 0xff, 0xff, 0xff), -16);
    check_xbegin(BYTES(0x66, 0xc7, 0xf8, 0x40, 0x00), 0x40);
    return check_result();
}

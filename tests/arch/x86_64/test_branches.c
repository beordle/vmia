// Guest instructions with a target relative to their own address, which the translator must point
// at the translation of that target (runtime/arch/x86_64/shadow_emit.c), beyond the branches
// every program has: XBEGIN's fallback, where an aborted transaction goes on.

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

int main(void) {
    if (harness_init(NULL)) return 1;
    check_xbegin(BYTES(0xc7, 0xf8, 0x00, 0x01, 0x00, 0x00), 0x100);
    check_xbegin(BYTES(0xc7, 0xf8, 0xf0, 0xff, 0xff, 0xff), -16);
    check_xbegin(BYTES(0x66, 0xc7, 0xf8, 0x40, 0x00), 0x40);
    return check_result();
}

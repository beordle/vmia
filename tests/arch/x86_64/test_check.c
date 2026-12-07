// Blocks that check their source (X86TranslateRequest.check_source, shadow_emit.c,
// emit_source_check): a block of each length the check reads in its own way (one byte at a time,
// 4 at a time, 8 at a time with the last 8 overlapping the ones before) runs when its guest bytes
// are the ones it was made from, and leaves the guest's red zone as it was; when any one byte
// changed, first, in the middle or last, it leaves for the engine at its guest RIP with every
// guest register as it was.

#include "block_harness.h"

// The guest's code: read by the check where it is, as the engines' guest memory is.
static _Alignas(4096) unsigned char guest[4096];

// An empty lookup table (shadow_abi.h), where a block of code that may change looks up the target
// of its direct exit, and misses: to test_exit, as the dispatcher would be. The words the block
// reads RIP-relative lie at the end of `code`: the table's address, the shared cells word (0) and
// the cells, which point to the table's empty header.
static struct {
    uint64_t empty[2];
    uintptr_t entries[X86_TABLE_SIZE * X86_TABLE_WAYS];
} table = {.empty = {X86_TABLE_EMPTY_KEY, 0}};
enum { TABLE_SLOT = CODE_BYTES - 64, SHARED_CELLS = CODE_BYTES - 56, CELLS = CODE_BYTES - 48 };

static uint64_t guest_rsp(void) { return test_regs_in.gpr[RSP]; }

// What the guest stack holds from below the spill area to RSP, which the check must not change.
static void fill_red_zone(void) {
    unsigned char *rsp = (unsigned char *)(uintptr_t)guest_rsp();
    for (size_t i = 1; i <= 128; ++i) rsp[-(ptrdiff_t)i] = (unsigned char)(0x5b ^ i);
}
static int red_zone_kept(void) {
    const unsigned char *rsp = (const unsigned char *)(uintptr_t)guest_rsp();
    for (size_t i = 1; i <= 128; ++i)
        if (rsp[-(ptrdiff_t)i] != (unsigned char)(0x5b ^ i)) return 0;
    return 1;
}

// `adds` times `lea rax, [rax + 1]` and then a `jmp rel32` to the next byte: 4 * adds + 5 bytes,
// or with `one` set, a single `jmp rel8` (2 bytes) instead.
static size_t make_code(unsigned adds, int one) {
    size_t at = 0;
    if (one) {
        guest[at++] = 0xeb;
        guest[at++] = 0;
        return at;
    }
    for (unsigned i = 0; i < adds; ++i) {
        static const unsigned char add[] = {0x48, 0x8d, 0x40, 0x01};
        memcpy(guest + at, add, sizeof add);
        at += sizeof add;
    }
    guest[at++] = 0xe9;
    memset(guest + at, 0, 4);
    return at + 4;
}

static unsigned char *translate_checked(size_t len) {
    static unsigned char source[X86_CHECK_MAX_GUEST_BYTES];
    memcpy(source, guest, len);
    X86TranslateRequest req = {
        .bytes = source,
        .max_bytes = len,
        .guest_rip = (uintptr_t)guest,
        .shadow_base = (uintptr_t)code,
        .indirect_tramp = (uintptr_t)test_exit,
        .direct_tramp = (uintptr_t)test_exit,
        .syscall_tramp = (uintptr_t)test_exit,
        .trap_tramp = (uintptr_t)test_exit,
        .exit_tramp = harness_exit_tramp(),
        .trap_exit_tramp = harness_trap_exit_tramp(),
        .learn_tramp = (uintptr_t)test_exit,
        .table_slot = (uintptr_t)code + TABLE_SLOT,
        .shared_cells_slot = (uintptr_t)code + SHARED_CELLS,
        .cell_top = (uintptr_t)code + CODE_BYTES,
        .immutable = 0,
        .check_source = 1,
    };
    X86TranslateResult result;
    if (x86_64_translate_block(&req, &result)) return NULL;
    CHECK_EQ(result.guest_bytes, len);
    memcpy(code, result.code, result.code_bytes);
    free(result.code);
    return code + X86_BLOCK_HEADER_BYTES;
}

static int run(void) {
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "the checked block faulted\n");
        ++check_failures;
        return 0;
    }
    test_run_block();
    return 1;
}

static void test_length(unsigned adds, int one) {
    size_t len = make_code(adds, one);
    unsigned char *entry = translate_checked(len);
    CHECK(entry != NULL);
    if (!entry) return;
    test_entry = (uintptr_t)entry;

    // The bytes it was made from: it runs.
    reset();
    fill_red_zone();
    if (!run()) return;
    CHECK_EQ(test_exit_rip, (uintptr_t)guest + len);
    CHECK_EQ(test_regs_out.gpr[RAX], test_regs_in.gpr[RAX] + adds);
    check_others_kept(1u << RAX);
    CHECK(red_zone_kept());

    // Any one byte changed: it leaves for the engine with the guest's registers.
    size_t changed[] = {0, len / 2, len - 1};
    for (size_t i = 0; i < sizeof changed / sizeof changed[0]; ++i) {
        guest[changed[i]] ^= 0x10;
        reset();
        fill_red_zone();
        if (run()) {
            CHECK_EQ(test_exit_rip, (uintptr_t)guest);
            check_others_kept(0);
            CHECK(red_zone_kept());
        }
        guest[changed[i]] ^= 0x10;
    }
}

int main(void) {
    if (harness_init(NULL)) return 1;
    uintptr_t table_address = (uintptr_t)&table;
    memcpy(code + TABLE_SLOT, &table_address, 8);
    for (size_t at = CELLS; at < CODE_BYTES; at += 8) memcpy(code + at, &table_address, 8);
    test_length(0, 1);  // 2 bytes: one at a time
    test_length(0, 0);  // 5: 4 at a time, the last 4 overlapping
    test_length(1, 0);  // 9: 8 at a time, the last 8 overlapping
    test_length(3, 0);  // 17
    test_length(10, 0); // 45
    test_length(40, 0); // 165: the expected values past disp8's reach
    test_length(62, 0); // 253, near X86_CHECK_MAX_GUEST_BYTES
    return check_result();
}

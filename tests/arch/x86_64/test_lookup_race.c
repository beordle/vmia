// The inline lookup of an indirect branch (shadow_emit.c, emit_indirect_jump) against a concurrent
// publish of the same table entry (engine/shadow/x86_64.c, publish_table_slot) for a guest RIP that
// collides with the one looked up. Translated code must never take the other RIP's block for the
// one it looked up: the key in the block's header decides, and a mismatch is a miss (the dispatcher
// looks again). An entry once held a key and a block, which a lookup loaded one after the other, so
// a refill between the two loads sent it to the wrong block (about 20 in 10000 lookups here).

#include "block_harness.h"

#include <pthread.h>
#include <stddef.h>
#include <stdatomic.h>
#include <time.h>

// The lookup table as the engine lays it out (shadow_abi.h): the empty header at its address, the
// entries after it, each a header's distance from the table, 0 when empty.
static struct {
    uint64_t empty[2];
    uintptr_t entries[X86_TABLE_SIZE * X86_TABLE_WAYS];
} table = {.empty = {X86_TABLE_EMPTY_KEY, 0}};
_Static_assert(offsetof(__typeof__(table), entries) == X86_TABLE_ENTRIES, "the table's entries");

enum {
    TABLE_SLOT = 0x100,  // holds the table's address
    SHARED_CELLS = 0x108, // 0: one thread runs the code (X86TranslateRequest.shared_cells_slot)
    EMPTY_HEADER = 0x110, // a header no key matches, where an unused cell points
    BLOCK_A = 0x200,
    BLOCK_B = 0x300,
    INDIRECT = 0x1000, // the translated `jmp rax`
};
static const uint64_t TAG_A = 0xa0a0a0a0, TAG_B = 0xb0b0b0b0;

// A block in `code` at `offset` for guest RIP `rip`: its header, and an entry that leaves for
// test_exit with `tag` in rax, as if it were the guest RIP it leaves for.
static uintptr_t make_block(size_t offset, uint64_t rip, uint64_t tag) {
    unsigned char *at = code + offset;
    uint64_t key = x86_table_key(rip), entry = (uintptr_t)at + X86_BLOCK_HEADER_BYTES;
    memcpy(at, &key, 8);
    memcpy(at + 8, &entry, 8);
    unsigned char *p = at + X86_BLOCK_HEADER_BYTES;
    uint64_t state_address = (uintptr_t)&state, exit_address = (uintptr_t)test_exit;
    *p++ = 0x48; *p++ = 0xb8; memcpy(p, &tag, 8); p += 8;           // movabs rax, tag
    *p++ = 0x48; *p++ = 0xba; memcpy(p, &state_address, 8); p += 8; // movabs rdx, &state
    *p++ = 0x49; *p++ = 0xbb; memcpy(p, &exit_address, 8); p += 8;  // movabs r11, test_exit
    *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;                          // jmp r11
    return entry;
}

// What publish_table_slot stores.
static void publish(uint64_t rip, uintptr_t entry) {
    __atomic_store_n(&table.entries[x86_table_slot(rip, 0)], entry - X86_BLOCK_HEADER_BYTES - (uintptr_t)&table,
                     __ATOMIC_RELEASE);
}

static uint64_t rip_a, rip_b;
static uintptr_t entry_a, entry_b;
static atomic_int stop;

static void *writer(void *unused) {
    (void)unused;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        publish(rip_b, entry_b);
        publish(rip_a, entry_a);
    }
    return NULL;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

// The race with the table hashed as `hash` (x86_64_table_hash_select), the RIPs and the block
// made anew for it.
static void race(const char *hash) {
    atomic_store(&stop, 0);
    uintptr_t table_address = (uintptr_t)&table;
    memcpy(code + TABLE_SLOT, &table_address, 8);
    uint64_t empty_key = X86_TABLE_EMPTY_KEY;
    memcpy(code + EMPTY_HEADER, &empty_key, 8);
    // Two RIPs whose entries are the same one.
    rip_a = 0x401000;
    rip_b = rip_a + 0x10000;
    while (x86_table_index(rip_b) != x86_table_index(rip_a)) rip_b += 0x10000;
    entry_a = make_block(BLOCK_A, rip_a, TAG_A);
    entry_b = make_block(BLOCK_B, rip_b, TAG_B);

    // `jmp rax` in a block of writable code, whose exits are indirect: its one cell is the 8
    // bytes below the end of `code`.
    uintptr_t cell = (uintptr_t)code + CODE_BYTES - 8;
    X86TranslateRequest req = {
        .bytes = (const unsigned char[]){0xff, 0xe0},
        .max_bytes = 2,
        .guest_rip = 0x500000,
        .shadow_base = (uintptr_t)code + INDIRECT,
        .indirect_tramp = (uintptr_t)test_exit,
        .direct_tramp = (uintptr_t)test_exit,
        .syscall_tramp = (uintptr_t)test_exit,
        .trap_tramp = (uintptr_t)test_exit,
        .exit_tramp = harness_exit_tramp(),
        .trap_exit_tramp = harness_trap_exit_tramp(),
        .table_slot = (uintptr_t)code + TABLE_SLOT,
        .shared_cells_slot = (uintptr_t)code + SHARED_CELLS,
        .cell_top = cell + 8,
        .immutable = 0,
    };
    X86TranslateResult result;
    CHECK_EQ(x86_64_translate_block(&req, &result), 0);
    CHECK_EQ(result.cell_count, 1);
    memcpy(code + INDIRECT, result.code, result.code_bytes);
    free(result.code);
    test_entry = (uintptr_t)code + INDIRECT + X86_BLOCK_HEADER_BYTES;
    uintptr_t empty_header = (uintptr_t)code + EMPTY_HEADER;

    // Without the writer: a table hit, a cell hit and a miss.
    reset();
    test_regs_in.gpr[RAX] = rip_a;
    memcpy((void *)cell, &empty_header, 8);
    publish(rip_a, entry_a);
    test_run_block();
    CHECK_EQ(test_exit_rip, TAG_A);
    test_run_block();
    CHECK_EQ(test_exit_rip, TAG_A);
    publish(rip_b, entry_b);
    memcpy((void *)cell, &empty_header, 8);
    test_run_block();
    CHECK_EQ(test_exit_rip, rip_a); // to the dispatcher, with the guest RIP
    CHECK_EQ(test_regs_out.gpr[RAX], test_regs_in.gpr[RAX]);
    CHECK_EQ(test_regs_out.gpr[RCX], test_regs_in.gpr[RCX]);
    CHECK_EQ(test_regs_out.gpr[RDX], test_regs_in.gpr[RDX]);

    // rip_a in its index's second way, behind rip_b in the first: found there.
    reset();
    test_regs_in.gpr[RAX] = rip_a;
    memcpy((void *)cell, &empty_header, 8);
    table.entries[x86_table_slot(rip_a, 1)] = entry_a - X86_BLOCK_HEADER_BYTES - (uintptr_t)&table;
    publish(rip_b, entry_b);
    test_run_block();
    CHECK_EQ(test_exit_rip, TAG_A);
    table.entries[x86_table_slot(rip_a, 1)] = 0;

    // With it: every lookup of rip_a goes to block A or to the dispatcher, never to block B.
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, writer, NULL), 0);
    unsigned long runs = 0, hits = 0, misses = 0, wrong = 0;
    double end = now() + 1.5;
    while (now() < end && !wrong) {
        for (int i = 0; i < 10000; ++i) {
            memcpy((void *)cell, &empty_header, 8); // so the table is probed every time
            test_run_block();
            ++runs;
            if (test_exit_rip == TAG_A) ++hits;
            else if (test_exit_rip == rip_a) ++misses;
            else ++wrong;
        }
    }
    atomic_store(&stop, 1);
    pthread_join(thread, NULL);
    printf("lookup race (%s): %lu runs, %lu hits, %lu misses, %lu to the wrong block\n", hash, runs, hits, misses,
           wrong);
    CHECK_EQ(wrong, 0);
    CHECK(hits > 0);
}

int main(void) {
    if (harness_init(NULL)) return 1;
    x86_64_table_hash_select(0);
    race("swap");
    x86_64_table_hash_select(1);
    if (x86_table_hash == X86_TABLE_HASH_CRC32C) race("crc32c");
    else if (x86_table_hash == X86_TABLE_HASH_CRC32C_18) race("crc32c-18");
    else printf("lookup race (crc32c) skipped: the host has no SSE4.2\n");
    return check_result();
}

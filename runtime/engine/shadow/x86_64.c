// The host-independent part of the x86-64 shadow engine (engine/shadow/x86_64.h): code banks,
// blocks, lookup, direct-branch linking, write watches, invalidation and traps. The system
// instructions are in x86_64_system.c.

#include "x86_64_internal.h"
#include "gdb_rsp.h"
#include "../../abi/guest_abi.h"
#include "../../abi/x86_64/user_desc.h"
#include "../../arch/x86_64/decode.h"
#include "../../arch/x86_64/insn_isa.h"
#include "../../arch/x86_64/store_decode.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/task/exec_hooks.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The engine's records come from the heap; metadata_bytes counts what they hold.
static void *new_record(X86ShadowSpace *engine, size_t size) {
    void *record = malloc(size);
    if (record) engine->stats.metadata_bytes += size;
    return record;
}

static void free_record(X86ShadowSpace *engine, void *record, size_t size) {
    free(record);
    engine->stats.metadata_bytes -= size;
}

static void *pool_alloc(X86ShadowSpace *engine, ShadowSlab *pool, size_t elem_size) {
    void *p = shadow_slab_alloc(pool, elem_size);
    if (p) engine->stats.metadata_bytes += elem_size;
    return p;
}

static void pool_free(X86ShadowSpace *engine, ShadowSlab *pool, void *p, size_t elem_size) {
    shadow_slab_free(pool, p);
    engine->stats.metadata_bytes -= elem_size;
}

// Fibonacci hashing: the multiply carries every bit of the address into the top bits, which
// blocks a few bytes apart, in one region of code, spread over the whole table.
// The bucket of `bits` bits is the top bits of the product, so one more bit splits bucket i into
// 2i and 2i + 1 (grow_buckets_locked).
static inline size_t bucket_of(uint64_t guest_rip, uint32_t bits) {
    return (size_t)((guest_rip * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - bits));
}

// With the engine's lock held.
static inline size_t block_bucket(const X86ShadowSpace *engine, uint64_t guest_rip) {
    return bucket_of(guest_rip, engine->bucket_bits);
}

static inline size_t code_page_bucket(uint64_t page) {
    return (size_t)(((page >> 12) ^ (page >> 24)) & (X86_CODE_PAGE_BUCKETS - 1));
}

// Where the engine writes [address, address + size) of a bank's committed code
// (X86ShadowHost.writable_code).
static unsigned char *writable(X86ShadowSpace *engine, void *address, size_t size) { return engine->host.writable_code(address, size); }

// Changes 4 bytes of code at `field`, a 4-byte boundary, while other threads may be running it: one
// aligned store, which every CPU's instruction fetch sees whole (the old bytes or the new ones). Two
// stores, or one across a 4-byte boundary, could let a CPU fetch half of each and jump anywhere.
static void set_code32(X86ShadowSpace *engine, uintptr_t field, int32_t value) {
    __atomic_store_n((int32_t *)(void *)writable(engine, (unsigned char *)field, 4), value, __ATOMIC_RELAXED);
}

// Points the `jmp rel32` at `site` elsewhere while other threads may be running it (set_code32).
static void set_rel32(X86ShadowSpace *engine, uintptr_t site, int32_t rel32) { set_code32(engine, site + 1, rel32); }

// Where bank stub `which` jumps. In a guest window, the system calls' and the exit stubs'
// trampolines (shadow_emit.c, emit_handover_stub) are those that find the thread's state without
// GS, which is the window's (arch/x86_64/window.h).
static uintptr_t stub_target(const X86ShadowSpace *engine, size_t which) {
#ifndef __APPLE__
    // A slot window's code finds the state through GS, the host's thread block, as outside one.
    if (guest_window_active(&engine->host.window) && !engine->host.window_slot) {
        if (which == X86_STUB_SYSCALL) return (uintptr_t)x86_64_shadow_syscall_window_trampoline;
        if (which == X86_STUB_EXIT) return (uintptr_t)x86_64_shadow_exit_window_trampoline;
        if (which == X86_STUB_TRAP_EXIT) return (uintptr_t)x86_64_shadow_trap_exit_window_trampoline;
    }
#else
    (void)engine;
#endif
    static void (*const targets[X86_STUB_COUNT])(void) = {
        [X86_STUB_INDIRECT] = x86_64_shadow_dispatch_indirect,
        [X86_STUB_DIRECT] = x86_64_shadow_direct_trampoline,
        [X86_STUB_SYSCALL] = x86_64_shadow_syscall_trampoline,
        [X86_STUB_TRAP] = x86_64_shadow_trap_trampoline,
        [X86_STUB_LEARN] = x86_64_shadow_learn_trampoline,
        [X86_STUB_EXIT] = x86_64_shadow_exit_trampoline,
        [X86_STUB_TRAP_EXIT] = x86_64_shadow_trap_exit_trampoline,
    };
    return (uintptr_t)targets[which];
}

// The stubs at the start of a bank: `jmp [rip + 0]` followed by the trampoline's address.
static void write_header(X86ShadowSpace *engine, unsigned char *bank) {
    _Static_assert(X86_BANK_TABLE_SLOT + 8 <= X86_BANK_HEADER_BYTES, "bank header");
    unsigned char header[X86_BANK_HEADER_BYTES] = {0};
    for (size_t i = 0; i < X86_STUB_COUNT; ++i) {
        unsigned char *stub = header + i * X86_STUB_BYTES;
        static const unsigned char jump[6] = {0xff, 0x25, 0, 0, 0, 0};
        memcpy(stub, jump, sizeof(jump));
        const uintptr_t target = stub_target(engine, i);
        memcpy(stub + 6, &target, 8);
        stub[14] = stub[15] = 0xcc;
    }
    const uintptr_t table = (uintptr_t)engine->table;
    memcpy(header + X86_BANK_TABLE_SLOT, &table, sizeof(table));
    const uint64_t empty = X86_TABLE_EMPTY_KEY;
    memcpy(header + X86_BANK_EMPTY_HEADER, &empty, sizeof(empty));
    const uint64_t shared = engine->shared_cells;
    memcpy(header + X86_BANK_SHARED_CELLS, &shared, sizeof(shared));
    // A header that is right already stays as it is: a shared bank's at execve, which a fork child
    // need then not make its own (X86ShadowHost.writable_code).
    if (memcmp(bank, header, sizeof(header))) memcpy(writable(engine, bank, sizeof(header)), header, sizeof(header));
}

// Whether more than one thread is listed (runs the process's code) is what each bank's
// X86_BANK_SHARED_CELLS says (shadow_emit.c, emit_indirect_jump): its lookups' table hits then
// fill only empty cells. One 8-byte store each, which code reads whole, old or new; either is
// right for any thread, the difference is only what a table hit costs.
static void count_threads_locked(X86ShadowSpace *engine) {
    uint64_t shared = engine->threads && engine->threads->next_thread;
    if (shared == engine->shared_cells) return;
    engine->shared_cells = shared;
    for (size_t i = 0; i < engine->bank_count; ++i)
        if (engine->banks[i])
            __atomic_store_n((uint64_t *)(void *)writable(engine, engine->banks[i] + X86_BANK_SHARED_CELLS, 8), shared,
                             __ATOMIC_RELAXED);
}

// Points the cells at [from, to) from the bank's start to its empty header, which no key matches.
static void empty_cells(unsigned char *bank, size_t from, size_t to) {
    const uintptr_t empty = (uintptr_t)bank + X86_BANK_EMPTY_HEADER;
    for (size_t at = from; at < to; at += 8) memcpy(bank + at, &empty, sizeof(empty));
}

static size_t round_up_step(size_t bytes) {
    return (bytes + X86_CODE_COMMIT_STEP - 1) & ~(size_t)(X86_CODE_COMMIT_STEP - 1);
}

// Bytes of bank `index` committed (its two parts never overlap: X86_BANK_CELL_GAP).
static size_t bank_committed(X86ShadowSpace *engine, size_t index) {
    return engine->bank_committed_low[index] + engine->bank_committed_high[index];
}

// Commits what bank `index` needs to hold `code` bytes of code and `cells` bytes of cells, in
// steps of X86_CODE_COMMIT_STEP; the gap between the two parts stays reserved only. Returns 0, or
// -1 when the host cannot commit the memory.
static int bank_commit(X86ShadowSpace *engine, size_t index, size_t code, size_t cells) {
    unsigned char *bank = engine->banks[index];
    size_t *low = &engine->bank_committed_low[index], *high = &engine->bank_committed_high[index];
    size_t before = bank_committed(engine, index), code_end = round_up_step(code), cells_end = round_up_step(cells);
    int error = 0;
    if (code_end > *low) {
        error = engine->host.commit_code(bank + *low, code_end - *low, 0);
        if (!error) *low = code_end;
    }
    if (!error && cells_end > *high) {
        error = engine->host.commit_code(bank + X86_BANK_BYTES - cells_end, cells_end - *high, 1);
        if (!error) *high = cells_end;
    }
    engine->stats.bank_bytes_committed += bank_committed(engine, index) - before;
    return error ? -1 : 0;
}

// ShadowCodeSpaceConfig.commit.
static int commit_space(void *context, size_t index, size_t code, size_t cells) {
    X86ShadowSpace *engine = context;
    return bank_commit(engine, index, code, cells);
}

static uintptr_t stub(const unsigned char *bank, size_t which) { return (uintptr_t)bank + which * X86_STUB_BYTES; }

// Address space for a bank at one of a few places from `from` on, less than 1 GiB above it; NULL
// when they are all taken.
static void *allocate_bank_after(X86ShadowSpace *engine, uintptr_t from) {
    void *mem = NULL;
    uintptr_t base = (from + (1u << 20) - 1) & ~(uintptr_t)((1u << 20) - 1);
    for (int tries = 0; tries < 8 && !mem; ++tries) {
        uintptr_t candidate = base + (uintptr_t)tries * (128u << 20);
        if (candidate < UINT64_C(0x00007fff00000000)) mem = engine->host.allocate_code(candidate, X86_BANK_BYTES);
    }
    return mem;
}

// Address space for a bank, preferably within +-1 GiB of guest address `hint` (0: anywhere), so
// that RIP-relative operands keep a disp32; else within reach of the shared banks, where there are
// any, so that its code links to theirs (link_block: a direct branch out of a `jmp rel32`'s reach
// comes back to the engine each time it is taken); else anywhere. NULL when there is none.
static void *allocate_bank(X86ShadowSpace *engine, uintptr_t hint) {
    void *mem = hint ? allocate_bank_after(engine, hint + (64u << 20)) : NULL;
    if (!mem && engine->share.count)
        mem = allocate_bank_after(engine, engine->share.base + engine->share.count * X86_BANK_BYTES);
    return mem ? mem : engine->host.allocate_code(0, X86_BANK_BYTES);
}

// Adds `mem`, from allocate_code, as a new, empty bank whose home is `home`, or gives it back when
// it cannot. Returns its index, or -1.
static long adopt_bank(X86ShadowSpace *engine, void *mem, uintptr_t home) {
    size_t index = engine->bank_count;
    if (index >= X86_MAX_BANKS) {
        engine->host.release_code(mem, X86_BANK_BYTES);
        return -1;
    }
    engine->banks[index] = mem;
    engine->bank_committed_low[index] = engine->bank_committed_high[index] = 0;
    // Banks are only ever added, and all removed at once (reset_all_locked): a bank's index in the
    // code spaces is its index here.
    if (bank_commit(engine, index, X86_BANK_HEADER_BYTES, 0) ||
        shadow_code_bank_add(&engine->spaces, (uintptr_t)mem, X86_BANK_BYTES, X86_BANK_HEADER_BYTES, NULL) !=
            (long)index) {
        engine->host.release_code(mem, X86_BANK_BYTES);
        return -1;
    }
    write_header(engine, mem);
    if (engine->host.name_code) engine->host.name_code((uintptr_t)mem, X86_BANK_HEADER_BYTES, "shadow.bank.0");
    engine->bank_filled[index] = X86_BANK_HEADER_BYTES;
    engine->bank_retired_epoch[index] = 0;
    engine->bank_home[index] = home;
    engine->stats.bank_bytes_reserved += X86_BANK_BYTES;
    engine->stats.shadow_bytes_used += X86_BANK_HEADER_BYTES;
    // Published after the bank: x86_shadow_steer reads the banks without the lock.
    __atomic_store_n(&engine->bank_count, index + 1, __ATOMIC_RELEASE);
    return (long)index;
}

// Adds a new, empty bank whose home is `hint`, preferably near it. Returns its index, or -1.
static long open_bank(X86ShadowSpace *engine, uintptr_t hint_addr) {
    if (engine->bank_count - engine->share.count >= engine->bank_limit) return -1;
    void *mem = allocate_bank(engine, hint_addr);
    if (!mem) return -1;
    return adopt_bank(engine, mem, hint_addr);
}

// Whether bank `index` has room for a new code space (X86CodeSpace).
static int bank_has_space(X86ShadowSpace *engine, size_t index) {
    return shadow_code_bank_fits(&engine->spaces, index, X86_MIN_CODE_BYTES, X86_SPACE_CELLS);
}

// The newest of the banks whose home is nearest guest_rip, -1 when there is none. Banks being
// emptied for reuse take nothing, and the shared banks take only shared code (share_reserve_locked).
static long nearest_bank(X86ShadowSpace *engine, uint64_t guest_rip) {
    long best = -1;
    uint64_t best_distance = 0;
    for (size_t i = engine->share.count; i < engine->bank_count; ++i) {
        uint64_t home = engine->bank_home[i], distance = guest_rip > home ? guest_rip - home : home - guest_rip;
        if (!engine->bank_retired[i] && (best < 0 || distance <= best_distance)) {
            best = (long)i;
            best_distance = distance;
        }
    }
    return best;
}

// The bank for a new code space for a block at guest_rip: the nearest bank (nearest_bank), or,
// when that one has no room, a new bank with the same home next to it, within reach of a `jmp
// rel32`; when no bank can be opened, the nearest one with room. -1 when there is none: the banks
// are full (recycle_locked).
static long bank_for(X86ShadowSpace *engine, uint64_t guest_rip) {
    long best = nearest_bank(engine, guest_rip), roomy = -1;
    uint64_t roomy_distance = 0;
    for (size_t i = engine->share.count; i < engine->bank_count; ++i) {
        if (engine->bank_retired[i]) continue;
        uint64_t home = engine->bank_home[i];
        uint64_t distance = guest_rip > home ? guest_rip - home : home - guest_rip;
        if (bank_has_space(engine, i) && (roomy < 0 || distance <= roomy_distance)) {
            roomy = (long)i;
            roomy_distance = distance;
        }
    }
    if (best >= 0 && roomy == best) return best;
    long opened = -1;
    if (best < 0) {
        opened = open_bank(engine, (uintptr_t)guest_rip);
    } else if (engine->bank_count - engine->share.count < engine->bank_limit) {
        uintptr_t full = (uintptr_t)engine->banks[best], home = engine->bank_home[best];
        void *mem = engine->host.allocate_code(full + X86_BANK_BYTES, X86_BANK_BYTES);
        if (!mem && full >= X86_BANK_BYTES) mem = engine->host.allocate_code(full - X86_BANK_BYTES, X86_BANK_BYTES);
        opened = mem ? adopt_bank(engine, mem, home) : open_bank(engine, home);
    }
    return opened >= 0 ? opened : roomy;
}

// The block at guest_rip, or NULL when there is none. With the engine's lock held.
static X86Block *find_block(X86ShadowSpace *engine, uint64_t guest_rip) {
    for (X86Block *b = engine->buckets[block_bucket(engine, guest_rip)]; b; b = b->next_bucket)
        if (b->guest_rip == guest_rip) return b;
    return NULL;
}

// The same without the lock, by a thread that runs code of the current epoch (continue_unlocked):
// the bucket lists only change with single pointer stores, and the records they lose stay until
// their bank is reused, which waits for the thread (forget_block). The block found may have been
// forgotten meanwhile: its header, whose key is then empty, decides.
//
// The buckets may double meanwhile (grow_buckets_locked): the lookup may then miss the block, and
// take the locked way, but every chain it follows ends.
static const X86Block *find_block_unlocked(X86ShadowSpace *engine, uint64_t guest_rip) {
    uint32_t bits = __atomic_load_n(&engine->bucket_bits, __ATOMIC_ACQUIRE);
    for (const X86Block *b = __atomic_load_n(&engine->buckets[bucket_of(guest_rip, bits)], __ATOMIC_ACQUIRE); b;
         b = __atomic_load_n(&b->next_bucket, __ATOMIC_ACQUIRE))
        if (b->guest_rip == guest_rip) return b;
    return NULL;
}

// Doubles the buckets in use, with the engine's lock held, while lookups without it go on
// (find_block_unlocked). Bucket i's chain splits into buckets 2i and 2i + 1 (bucket_of), from the
// last bucket down: each bucket the halves land on is either new, its pages untouched until now,
// or one already split, never one still to be read.
//
// A chain lists its blocks newest first (a block joins at the head), and each half keeps them in
// that order, so every link, the old ones a lookup may still be on included, leads to an older
// block, or to none: whatever count of buckets a lookup read, and whichever links change under it,
// the chain it follows ends. It may miss its block, which is still in a bucket, and takes the
// locked way, as it does for a block published after it looked.
static void grow_buckets_locked(X86ShadowSpace *engine) {
    uint32_t bits = engine->bucket_bits;
    for (size_t i = (size_t)1 << bits; i-- > 0;) {
        X86Block *halves[2] = {NULL, NULL}, **ends[2] = {&halves[0], &halves[1]};
        for (X86Block *b = engine->buckets[i], *next; b; b = next) {
            next = b->next_bucket;
            size_t half = bucket_of(b->guest_rip, bits + 1) & 1;
            __atomic_store_n(ends[half], b, __ATOMIC_RELEASE);
            ends[half] = &b->next_bucket;
        }
        __atomic_store_n(ends[0], NULL, __ATOMIC_RELEASE);
        __atomic_store_n(ends[1], NULL, __ATOMIC_RELEASE);
        // Bucket 2i is bucket i itself when i is 0: its head changes last.
        __atomic_store_n(&engine->buckets[2 * i + 1], halves[1], __ATOMIC_RELEASE);
        __atomic_store_n(&engine->buckets[2 * i], halves[0], __ATOMIC_RELEASE);
    }
    __atomic_store_n(&engine->bucket_bits, bits + 1, __ATOMIC_RELEASE);
}

// The entry for the block at shadow_pc: its header's distance from the table (shadow_abi.h).
static uintptr_t table_entry(X86ShadowSpace *engine, uintptr_t shadow_pc) {
    return shadow_pc - X86_BLOCK_HEADER_BYTES - (uintptr_t)engine->table;
}

// An entry leads to the block's header, which translated code checks the key in: one 8-byte
// store, which every thread sees whole. The block takes its index's first way; the block there
// moves to the second, unless the first was empty (or the block's already), and what was in the
// second goes: the two most recently published blocks of an index stay. Threads that publish at
// once may lose one of theirs (a later lookup misses it and publishes it again), never put a block
// where its key does not lead: every entry is one store of a whole entry.
static void publish_table_slot(X86ShadowSpace *engine, uint64_t guest_rip, uintptr_t shadow_pc) {
    uintptr_t *ways = &engine->table_entries[x86_table_slot(guest_rip, 0)], entry = table_entry(engine, shadow_pc);
    uintptr_t first = __atomic_load_n(&ways[0], __ATOMIC_ACQUIRE);
    if (first == entry) return;
    if (first && __atomic_load_n(&ways[1], __ATOMIC_ACQUIRE) != first) __atomic_store_n(&ways[1], first, __ATOMIC_RELEASE);
    __atomic_store_n(&ways[0], entry, __ATOMIC_RELEASE);
}

// Empties the block's entries, where they are the block's.
static void evict_table_slot(X86ShadowSpace *engine, uint64_t guest_rip, uintptr_t shadow_pc) {
    for (unsigned way = 0; way < X86_TABLE_WAYS; ++way) {
        uintptr_t entry = table_entry(engine, shadow_pc);
        __atomic_compare_exchange_n(&engine->table_entries[x86_table_slot(guest_rip, way)], &entry, 0, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
    }
}

// Empties every entry of the lookup table, without writing them.
static void empty_table(X86ShadowSpace *engine) { engine->host.clear_tables(engine->table_entries, TABLE_ENTRY_BYTES); }

// The tables' memory, from the host (zero: every entry and bucket empty), and the lookup table's
// empty header.
static int allocate_tables(X86ShadowSpace *engine) {
    unsigned char *memory = engine->host.allocate_tables(TABLE_PAGE_BYTES + TABLE_ENTRY_BYTES + TABLE_BUCKET_BYTES);
    if (!memory) return -1;
    engine->table = memory + TABLE_PAGE_BYTES - X86_TABLE_ENTRIES;
    engine->table_entries = (uintptr_t *)(memory + TABLE_PAGE_BYTES);
    engine->buckets = (X86Block **)(memory + TABLE_PAGE_BYTES + TABLE_ENTRY_BYTES);
    engine->bucket_bits = X86_BLOCK_BUCKET_FIRST_BITS;
    const uint64_t empty_header[2] = {X86_TABLE_EMPTY_KEY, 0};
    _Static_assert(sizeof(empty_header) <= X86_TABLE_ENTRIES, "the empty header");
    memcpy(engine->table, empty_header, sizeof(empty_header));
    return 0;
}

// ---- Write watches (engine/shadow/watch.h) ------------------------------------------------------

static int hybrid_is_native_locked(X86ShadowSpace *engine, uint64_t address);
static void hybrid_drop_page_locked(X86ShadowSpace *engine, uint64_t page);

static int watch_protect(void *context, uint64_t address, size_t size, int writable, int shared) {
    X86ShadowSpace *engine = context;
    (void)shared;
    int failed = 0;
    for (uint64_t page = address; page - address < size; page += X86_PAGE_SIZE) {
        if (writable) {
            // Never allow host W+X simultaneously: drop native X before granting W.
            hybrid_drop_page_locked(engine, page);
            failed |= engine->host.protect_page(engine->host.context, page, 1);
        } else if (hybrid_is_native_locked(engine, page)) {
            // Preserve PROT_EXEC on a verified read-only native page.
            failed |= engine->host.protect_exec(engine->host.context, page, 1);
        } else {
            failed |= engine->host.protect_page(engine->host.context, page, 0);
        }
    }
    if (failed && engine->host.trace)
        fprintf(stderr, "vmia-x86-shadow: cannot make %#llx %s\n", (unsigned long long)address,
                writable ? "writable again" : "read-only");
    return failed ? -1 : 0;
}

static int watch_write_through(void *context, uint64_t address, const void *bytes, size_t size) {
    X86ShadowSpace *engine = context;
    return engine->host.write_guest(engine->host.context, address, bytes, size);
}

static void drop_code_locked(void *context, uint64_t start, uint64_t size);

static const ShadowWatchOps watch_ops = {
    .protect = watch_protect,
    .drop_code = drop_code_locked,
    .check = 1, // X86TranslateRequest.check_source
};

// Watches a page for writes: 1 when it is watched now and was not, 0 when it was already,
// SHADOW_WATCH_CHECK when it is checked instead (its code checks its bytes), -1 when it cannot be
// (no memory for the record, or the host could not make the page read-only).
static int watch_page_locked(X86ShadowSpace *engine, uint64_t page) {
    shadow_code_bloom_mark_addr(&engine->code_bloom, page);
    return shadow_watch_arm(&engine->watch, page);
}

// The engine stops watching `page` (a block's next page watched for nothing, in translate) and
// makes it writable again. Any thread may have written it while it was read-only, and faulted: its
// fault handler may run only now, or much later, and the write is then retried, not the guest's
// fault, so the page stays recorded as released. One that forgot the page sent HotSpot's compiler
// threads, which write code next to code that runs, SIGSEGV with SEGV_ACCERR.
static void release_page_locked(X86ShadowSpace *engine, uint64_t page) { shadow_watch_release(&engine->watch, page); }

// ---- Blocks by page ---------------------------------------------------------------------------

// Where a block's guest bytes start: its identity is its RIP, or for 32-bit code its EIP with
// X86_COMPAT_KEY_BIT (shadow_emit.h), which lookups, links and the table use. Guest memory, pages
// and ranges go by the address.
static uint64_t block_start(const X86Block *b) { return x86_rip_address(b->guest_rip); }

// The identity of the block the thread goes on at: its RIP, by its code segment's mode.
static uint64_t thread_block_id(const X86ThreadState *state) {
    return state->segment_selectors[1] == X86_USER32_CS ? x86_compat_id(state->saved_rip) : state->saved_rip;
}

static CodePage **code_page_slot(X86ShadowSpace *engine, uint64_t page) {
    CodePage **slot = &engine->code_pages[code_page_bucket(page)];
    while (*slot && (*slot)->page != page) slot = &(*slot)->next;
    return slot;
}

static uint64_t first_page_of(const X86Block *b) { return block_start(b) & ~(uint64_t)(X86_PAGE_SIZE - 1); }
static uint64_t last_page_of(const X86Block *b) {
    return (block_start(b) + b->guest_bytes - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
}

// The link of block b in the list of `page`, one of its pages.
static X86Block **page_link(X86Block *b, uint64_t page) { return &b->next_on_page[page != first_page_of(b)]; }

static void unlist_from_page(X86ShadowSpace *engine, X86Block *b, uint64_t page) {
    CodePage **slot = code_page_slot(engine, page), *cp = *slot;
    if (!cp) return;
    X86Block **link = &cp->blocks;
    while (*link && *link != b) link = page_link(*link, page);
    if (*link) *link = *page_link(b, page);
    if (!cp->blocks) {
        *slot = cp->next;
        free_record(engine, cp, sizeof(*cp));
    }
}

// Lists a block of code that may change by its pages. 0, or -1 without memory.
static int list_by_page(X86ShadowSpace *engine, X86Block *b) {
    uint64_t first = first_page_of(b), last = last_page_of(b);
    for (uint64_t page = first;; page += X86_PAGE_SIZE) {
        CodePage **slot = code_page_slot(engine, page);
        if (!*slot) {
            CodePage *cp = new_record(engine, sizeof(*cp));
            if (!cp) {
                if (page != first) unlist_from_page(engine, b, first);
                return -1;
            }
            *cp = (CodePage){.page = page, .blocks = NULL, .next = NULL};
            *slot = cp;
        }
        *page_link(b, page) = (*slot)->blocks;
        (*slot)->blocks = b;
        if (page == last) return 0;
    }
}

// Whether the block identity guest_rip is in executable guest memory, and how much of it follows.
static int exec_region(X86ShadowSpace *engine, uint64_t guest_rip, size_t *avail_bytes, unsigned *perms_out) {
    const GuestMemory *mem = engine->host.memory;
    guest_rip = x86_rip_address(guest_rip);
    const GuestRegion *r = NULL;
    if (mem->region_root && mem->region_gen) {
        if (engine->last_region_gen == mem->region_gen && engine->last_region_ptr &&
            guest_rip - engine->last_region_ptr->start.value < engine->last_region_ptr->size) {
            r = engine->last_region_ptr;
        } else {
            r = guest_region_find(mem, guest_rip);
            if (!r) return 0;
            engine->last_region_gen = mem->region_gen;
            engine->last_region_ptr = r;
        }
    } else {
        if (!guest_memory_region_near(mem, guest_rip, &engine->last_region)) return 0;
        r = guest_region_at(mem, engine->last_region);
    }
    if (!(r->permissions & GUEST_EXEC)) return 0;
    uint64_t rem = r->size - (guest_rip - r->start.value);
    *avail_bytes = rem > 1024 ? 1024 : (size_t)rem;
    *perms_out = r->permissions;
    return 1;
}

static void invalidate_range(void *backend, uint64_t start, size_t size);

static void no_op(void *backend) { (void)backend; }

// The XSAVE components the engine keeps for guest code while its own C code runs: x87, SSE, AVX
// and AVX-512, as far as the host OS enabled them (XCR0). Requires at least the legacy
// x87 and SSE state and a layout that fits in X86ThreadState.
static uint64_t guest_vector_state(const GuestX86Xstate *area) {
    enum { X87_SSE = 0x3, AVX = 0x4, AVX512 = 0xe0 };
    if ((area->features & X87_SSE) != X87_SSE) return 0;
    uint64_t mask = area->features & (X87_SSE | AVX | AVX512);
    size_t end = 512 + 64; // the legacy area and the XSAVE header
    for (unsigned component = 2; component < 8; ++component)
        if (mask >> component & 1 && (size_t)area->offset[component] + area->bytes[component] > end)
            end = (size_t)area->offset[component] + area->bytes[component];
    return end <= X86_XSAVE_BYTES ? mask : 0;
}

// --debug tsc-hz=HZ: the rate the guest's TSC (emulated RDTSC/RDTSCP and the vDSO's fast clocks)
// ticks at. A deliberately low, constant HZ keeps the cycle counts that anti-tamper shells read
// between two RDTSCs (VM/debugger timing checks) within believable thresholds, without
// instrumenting the hot path: the reported cycles are the guest's real elapsed nanoseconds times
// HZ/1e9, so a low HZ absorbs translation's slowdown while every clock stays mutually consistent
// (the vDSO and clock_gettime convert the same counter back through the same HZ). Default 1 GHz
// reproduces the guest's monotonic nanoseconds exactly, so ordinary runs and their snapshots are
// unchanged (refactor/56-virtual-time.md).
static uint64_t shadow_tsc_hz(void) {
    static uint64_t tsc_hz_cached; // 0 until resolved; resolves to the same value on every thread
    uint64_t hz = __atomic_load_n(&tsc_hz_cached, __ATOMIC_RELAXED);
    if (hz) return hz;
    const char *text = debug_option("tsc-hz");
    hz = text ? strtoull(text, NULL, 0) : 0;
    if (!hz) hz = UINT64_C(1000000000);
    __atomic_store_n(&tsc_hz_cached, hz, __ATOMIC_RELAXED);
    return hz;
}

// Emulated RDTSC and RDTSCP read the guest's monotonic clock (core/task/clock.h), which a restored
// process finds where it left it, unless the host has a counter of its own. The guest's monotonic
// nanoseconds are reported at shadow_tsc_hz() ticks per second; at the default 1 GHz this is the
// nanosecond count unchanged.
static uint64_t guest_clock_counter(void) {
    uint64_t ns = (uint64_t)kernel_clock_monotonic_ns();
    uint64_t hz = shadow_tsc_hz();
    if (hz == UINT64_C(1000000000)) return ns;
    return (uint64_t)((unsigned __int128)ns * hz / UINT64_C(1000000000));
}

static uint64_t host_tsc(void) {
    uint32_t low, high;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(low), "=d"(high)::"memory");
    return (uint64_t)high << 32 | low;
}

GuestVdsoCounter x86_shadow_vdso_counter(const X86InsnPolicy *policy, uint64_t (*read_tsc)(void),
                                         int host_tsc_trusted) {
    GuestVdsoCounter none = {0};
    switch (policy->actions[X86_INSN_RDTSC]) {
    case X86_INSN_RUN:
        return guest_host_cpu()->tsc_invariant && host_tsc_trusted ? (GuestVdsoCounter){.read = host_tsc} : none;
    case X86_INSN_EMULATE:
        if (read_tsc) return (GuestVdsoCounter){.read = read_tsc};
        return (GuestVdsoCounter){.read = guest_clock_counter, .hz = shadow_tsc_hz()};
    default:
        return none;
    }
}

static void share_start(X86ShadowSpace *engine);
static void share_reset_locked(X86ShadowSpace *engine);
static void share_quiet_clear(X86ShadowSpace *engine);

// The engine's lock, as a thread that waits for another's translation lets go of it
// (engine/shadow/translation.h): the memory's lock stays held (translate_locked).
static int try_engine_mutex(void *engine) { return kernel_mutex_trylock(&((X86ShadowSpace *)engine)->lock); }
static void block_on_engine_mutex(void *engine) { kernel_mutex_lock(&((X86ShadowSpace *)engine)->lock); }
// The engine's lock (shadow_lock_briefly: its holders hold it briefly).
static void lock_engine(void *engine) { shadow_lock_briefly(try_engine_mutex, block_on_engine_mutex, engine); }
static void unlock_engine(void *engine) { kernel_mutex_unlock(&((X86ShadowSpace *)engine)->lock); }
static void wait_engine(void *context) {
    X86ShadowSpace *engine = context;
    kernel_cond_wait(&engine->translated, &engine->lock);
}
static void wake_engine(void *engine) { kernel_cond_broadcast(&((X86ShadowSpace *)engine)->translated); }
static const ShadowLockOps lock_ops = {
    .lock = lock_engine,
    .unlock = unlock_engine,
    .wait = wait_engine,
    .wake = wake_engine,
};

static void invalidate_range(void *opaque, uint64_t start, size_t size);

static int x86_gdb_init(X86ShadowSpace *engine, int port) {
    // The engine holds no lock of its own where its threads stop for the debugger.
    static const GdbRspEngineOps ops = {.invalidate_locked = invalidate_range};
    int gri = gdb_rsp_init(port, engine->host.memory, x86_gdb_ops(), &ops, engine, X86_PAGE_SIZE, 2);
    if (gri < 0) return -1;
    if (gri > 0) return 1; // port already owned by a sibling guest process: run free
    engine->gdb_entry_pending = 1;
    return 0;
}

static void x86_gdb_stop(X86ShadowSpace *engine, X86ThreadState *state, int sig, int is_swbreak) {
    gdb_rsp_set_engine(engine, state->task);
    GuestContext regs = {0};
    x86_shadow_save_context(&regs, state);
    uint64_t rip = regs.rip;
    gdb_rsp_stop_context(&regs, &rip, sig, is_swbreak, state->task);
    regs.rip = rip;
    x86_shadow_load_context(state, &regs);
    if (gdb_rsp_stepping(state->task)) {
        state->single_rip = thread_block_id(state);
        gdb_rsp_after_enter_locked(state->task);
    }
}

static void x86_gdb_before_continue(X86ShadowSpace *engine, X86ThreadState *state) {
    if (engine->gdb_entry_pending) {
        engine->gdb_entry_pending = 0;
        x86_gdb_stop(engine, state, 5, 0);
        return;
    }
    if (gdb_rsp_stepping(state->task)) {
        gdb_rsp_set_engine(engine, state->task);
        GuestContext regs = {0};
        x86_shadow_save_context(&regs, state);
        uint64_t rip = regs.rip;
        if (gdb_rsp_before_enter_context(&regs, &rip, state->task)) {
            regs.rip = rip;
            x86_shadow_load_context(state, &regs);
        }
        if (gdb_rsp_stepping(state->task)) {
            state->single_rip = thread_block_id(state);
            gdb_rsp_after_enter_locked(state->task);
        }
        return;
    }
    if (gdb_rsp_has_breakpoint(state->saved_rip)) {
        x86_gdb_stop(engine, state, 5, 1);
    }
}

X86ShadowSpace *x86_shadow_init(const X86ShadowHost *host) { return x86_shadow_init_why(host, NULL); }

X86ShadowSpace *x86_shadow_init_why(const X86ShadowHost *host, const char **why) {
    enum { XSAVEOPT = 1 }; // CPUID leaf 0xd, subleaf 1, EAX bit 0
    const char *unused;
    if (!why) why = &unused;
    X86ShadowHost with = *host;
    if (!with.monotonic_ns) {
        *why = "the host gives the engine no monotonic clock (X86ShadowHost.monotonic_ns)";
        return NULL;
    }
    if (!with.insn.read_tsc) with.insn.read_tsc = guest_clock_counter;
    if (!x86_insn_policy_supported(&with.policy, &with.insn)) {
        *why = "the instruction policy emulates RDRAND or RDSEED and the host gives no random bytes";
        return NULL;
    }
    const GuestHostCpu *cpu = guest_host_cpu();
    uint64_t xsave_mask = guest_vector_state(&cpu->xstate);
    if (!xsave_mask) {
        *why = (cpu->xstate.features & 3) != 3 ? "the host CPU record has no XSAVE state of x87 and SSE (XCR0)"
                                                : "the host's XSAVE layout does not fit the engine's save area";
        return NULL;
    }
    // --debug shadow-host-xsave, for measurements: the host's XSAVE all the same (Rosetta 2 on macOS
    // 26 runs XSAVE and XRSTOR, not XSAVEOPT; on macOS 15 the engine then faults).
    int host_xsave = debug_option("shadow-host-xsave") != NULL;
    int emulate_xsave = !host_xsave && (cpu->xsave_emulated || debug_option("shadow-emulate-xsave") != NULL);
    if (emulate_xsave) {
        // The guest's XSAVE family is the engine's, of x87, SSE and AVX: a guest whose XCR0 has
        // more (AVX-512's) cannot run so. Its XGETBV is the engine's whatever the baseline.
        uint64_t guest_xcr0 = 0;
        if (guest_cpu_x86_xgetbv(&with.policy.cpu, 0, cpu->model.words[GUEST_CPU_X86_XCR0], &guest_xcr0)) guest_xcr0 = 0;
        if (guest_xcr0 & ~(uint64_t)7) {
            *why = "the guest's CPU has XSAVE state beyond x87, SSE and AVX, which the emulated XSAVE family "
                   "does not keep (choose --cpu x86-64-v3-crypto or lower)";
            return NULL;
        }
        xsave_mask &= 7;
        if (with.policy.actions[X86_INSN_XGETBV] == X86_INSN_RUN) with.policy.actions[X86_INSN_XGETBV] = X86_INSN_EMULATE;
    }
    // --debug shadow-banks=COUNT[:BYTES], for tests: at most COUNT banks of the engine's own (the
    // shared banks are the instance's, and not counted; at least 2), each with at
    // most BYTES of code, so that a test runs out of code space soon. Its format is checked as it
    // is set (core/util/debug_options.h); its range here, before the engine's records are taken.
    size_t bank_limit = X86_MAX_BANKS, bank_code_limit = X86_BANK_BYTES;
    const char *limit = debug_option("shadow-banks");
    if (limit) {
        char *end;
        unsigned long long count = strtoull(limit, &end, 10);
        unsigned long long bytes = *end == ':' ? strtoull(end + 1, NULL, 0) : bank_code_limit;
        if (count < 2 || count > X86_MAX_BANKS || bytes < X86_BANK_HEADER_BYTES + X86_MAX_BLOCK_BYTES ||
            bytes > X86_BANK_BYTES) {
            _Static_assert(X86_MAX_BANKS == 256 && X86_BANK_HEADER_BYTES + X86_MAX_BLOCK_BYTES == 16528 &&
                               X86_BANK_BYTES == 64u << 20,
                           "the numbers the message says");
            *why = "--debug shadow-banks: COUNT is from 2 to 256, and BYTES from 16528 to 64 MiB";
            return NULL;
        }
        bank_limit = (size_t)count;
        bank_code_limit = (size_t)bytes;
    }
    // The engine's records are zero as the host hands them out: what is not set here stays so,
    // untouched until used.
    X86ShadowSpace *engine = with.allocate_tables(sizeof(X86ShadowSpace));
    if (!engine) {
        *why = "the host cannot allocate the engine's record";
        return NULL;
    }
    engine->xsave_mask = xsave_mask;
    engine->use_xsaveopt = emulate_xsave ? X86_SAVE_FXSAVE
                                         : !(host_xsave && cpu->xsave_emulated) &&
                                               (cpu->model.words[GUEST_CPU_X86_XSAVE] & XSAVEOPT) != 0;
    engine->emulate_xsave = emulate_xsave;
    engine->bank_limit = bank_limit;
    engine->bank_code_limit = bank_code_limit;
    engine->epoch = 1;
    engine->host = with;
    ShadowCodeSpaceConfig spaces = {
        .commit = commit_space,
        .space_code = X86_SPACE_CODE,
        .space_cells = X86_SPACE_CELLS,
        .gap = X86_BANK_CELL_GAP,
        .code_limit = engine->bank_code_limit,
        .align = 16, // blocks start 16-byte aligned
    };
    shadow_code_spaces_init(&engine->spaces, &spaces, engine);
    shadow_translations_init(&engine->translations, &lock_ops, engine);
    engine->trace_faults = debug_option("shadow-faults") != NULL;
    const char *sites = debug_option("shadow-trap-sites");
    if (sites) {
        engine->trap_sites = with.allocate_tables(sizeof(X86TrapSite) * X86_TRAP_SITES);
        double seconds = *sites ? strtod(sites, NULL) : 0;
        engine->trap_sites_every_ns = seconds > 0 ? (int64_t)(seconds * 1e9) : 0;
        engine->trap_sites_next_ns = engine->host.monotonic_ns() + engine->trap_sites_every_ns;
    }
    // Before anything is translated (x86_table_index).
    x86_64_table_hash_select(1);
    if (allocate_tables(engine)) {
        *why = "the host cannot allocate the engine's lookup tables";
        return NULL;
    }
    if (engine->host.shared) share_start(engine);
    engine->watch_ops = watch_ops;
    engine->watch_ops.now_ns = engine->host.monotonic_ns; // the watch's pace: the host's clock
    if (engine->host.write_guest) engine->watch_ops.write_through = watch_write_through;
    shadow_watch_init(&engine->watch, &engine->watch_ops, engine, engine->host.memory, X86_PAGE_SIZE);
    // --debug shadow-unchecked: no page is checked (engine/shadow/watch.h), whatever the guest does.
    if (debug_option("shadow-unchecked")) engine->watch.no_check = 1;
    kernel_mutex_init(&engine->lock);
    kernel_mutex_init(&engine->pause_lock);
    kernel_cond_init(&engine->pause);
    kernel_cond_init(&engine->translated);
    static const ExecHooks hooks = {
        .invalidate = invalidate_range,
        .host_block = no_op,
        .host_unblock = no_op,
    };
    exec_hooks_set(engine->host.memory, &hooks, engine);
    // A debugger (--debug gdb=PORT): one session for the host process, which a forked child keeps.
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) fprintf(stderr, "vmia: --debug gdb=%s: not a port\n", debug_option("gdb"));
    int gdb_init_rc = (gdb_port > 0 && !gdb_rsp_active()) ? x86_gdb_init(engine, gdb_port) : 0;
    if (gdb_port < 0 || gdb_init_rc < 0) {
        *why = "--debug gdb: cannot start the debugger's server";
        return NULL;
    }
    return engine;
}

void x86_shadow_thread_ia32(X86ThreadState *state) {
    state->segment_selectors[0] = X86_USER_DS;
    state->segment_selectors[1] = X86_USER32_CS;
    state->segment_selectors[2] = X86_USER_DS;
    state->segment_selectors[3] = X86_USER_DS;
    state->segment_selectors[4] = state->segment_selectors[5] = 0;
}

void x86_shadow_thread_init(X86ShadowSpace *engine, X86ThreadState *state, void *dispatch_sp, uint64_t rip,
                            uint64_t rsp) {
    // A state the engine lists (execve) stays listed, and a safe point asked of it stays asked.
    X86ThreadState *next = state->next_thread;
    int listed = state->listed;
    int safe_point = __atomic_load_n(&state->safe_point, __ATOMIC_SEQ_CST);
    X86CodeSpace space = state->space, shared_space = state->shared_space;
    uint64_t host_fs = state->host_fs;
    uint32_t has_fsgsbase = state->has_fsgsbase;
    memset(state, 0, sizeof(*state));
    state->next_thread = next;
    state->listed = listed;
    if (safe_point) x86_shadow_request_safe_point(state);
    state->space = space;
    state->engine = engine;
    state->shared_space = shared_space;
    state->host_fs = host_fs;
    state->has_fsgsbase = has_fsgsbase;
    state->dispatch_sp = dispatch_sp;
    state->saved_rflags = 0x202;
    state->segment_selectors[1] = 0x33;
    state->segment_selectors[2] = 0x2b;
    // Vector state starts in its initial state (XSTATE_BV 0), except MXCSR, which XRSTOR loads
    // from the legacy area regardless.
    state->xsave_mask = engine->xsave_mask;
    state->use_xsaveopt = engine->use_xsaveopt;
    state->x87_capture = guest_cpu_vendor(&engine->host.policy.cpu) == GUEST_CPU_VENDOR_AMD;
    uint32_t mxcsr = 0x1f80;
    memcpy(x86_xsave_area(state) + 24, &mxcsr, sizeof(mxcsr));
    state->saved_rip = rip;
    state->window = guest_window_active(&engine->host.window) ? &engine->host.window : NULL;
    x86_set_guest_rsp(state, rsp);
    state->pkru = X86_INIT_PKRU;
}

// Mirror: engine/shadow/aarch64.h:aarch64_shadow_thread_restore
int x86_shadow_thread_restore(X86ShadowSpace *engine, X86ThreadState *state, void *dispatch_sp,
                              const unsigned char *record, size_t size, uint64_t fs_base) {
    x86_shadow_thread_init(engine, state, dispatch_sp, 0, 0);
    GuestContext regs;
    x86_shadow_save_context(&regs, state); // the state's own vector area, to decode into
    int error = guest_abi_x86_64.context_decode(&regs, record, size);
    if (error) return error;
    x86_shadow_load_context(state, &regs);
    memcpy(state->compat_tls, regs.compat_tls, sizeof(state->compat_tls));
    state->fs_base = fs_base;
    return 0;
}

void x86_shadow_thread_clone(X86ThreadState *child, const X86ThreadState *parent, void *dispatch_sp, uint64_t rsp) {
    *child = *parent;
    // The vector state is at a 64-byte boundary inside each state, not at the same offset in both.
    memcpy(x86_xsave_area(child), x86_xsave_area((X86ThreadState *)parent), X86_XSAVE_BYTES);
    child->dispatch_sp = dispatch_sp;
    child->saved_rax = 0;
    if (rsp) x86_set_guest_rsp(child, rsp); // in the parent's window
    // What the parent was asked to stop for is the parent's, and so is its place in the list.
    child->safe_point = child->stepping = child->diverted = 0;
    child->step_pc = 0;
    child->fault_pc = 0;
    child->running = 0;
    child->next_thread = NULL;
    child->listed = 0;
    child->space = child->shared_space = (X86CodeSpace){0}; // the parent's to fill
    child->task = NULL; // the host's to give
}

static void reset_all_locked(X86ShadowSpace *engine);

void x86_shadow_thread_fork(X86ThreadState *child, const X86ThreadState *parent, X86ShadowSpace *engine,
                            uint64_t rsp) {
    if (!rsp) rsp = x86_guest_rsp(parent);
    x86_shadow_thread_clone(child, parent, NULL, 0);
    child->engine = engine;
    child->window = guest_window_active(&engine->host.window) ? &engine->host.window : NULL;
    x86_set_guest_rsp(child, rsp);
}

void x86_shadow_close(X86ShadowSpace *engine) {
    lock_engine(engine);
    reset_all_locked(engine);
    exec_hooks_set(engine->host.memory, NULL, NULL);
    kernel_mutex_unlock(&engine->lock);
}

// The counters of what the engine did (X86ShadowStats) become `from`'s, or zero; those of what it
// holds stay its own.
static void set_counts(X86ShadowSpace *engine, const X86ShadowStats *from) {
    X86ShadowStats held = engine->stats;
    engine->stats = from ? *from : (X86ShadowStats){0};
    engine->stats.shadow_bytes_used = held.shadow_bytes_used;
    engine->stats.bank_bytes_reserved = held.bank_bytes_reserved;
    engine->stats.bank_bytes_committed = held.bank_bytes_committed;
    engine->stats.metadata_bytes = held.metadata_bytes;
}

void x86_shadow_rebind(X86ShadowSpace *engine, GuestMemory *memory, const GuestWindow *window) {
    lock_engine(engine);
    // Another process's: its counts start from none (and a fork child's from its parent's,
    // x86_shadow_fork_space), as a new engine's would.
    set_counts(engine, NULL);
    if (engine->trap_sites) memset(engine->trap_sites, 0, sizeof(X86TrapSite) * X86_TRAP_SITES);
    engine->host.memory = memory;
    engine->host.window = *window;
    engine->watch.memory = memory;
    engine->last_region_gen = 0;
    engine->last_region_ptr = NULL;
    kernel_mutex_unlock(&engine->lock);
    static const ExecHooks hooks = {
        .invalidate = invalidate_range,
        .host_block = no_op,
        .host_unblock = no_op,
    };
    exec_hooks_set(memory, &hooks, engine);
}

// The thread got to its safe point, or went away: what diverted it is no longer needed.
static void arrived(X86ShadowSpace *engine, X86ThreadState *state) {
    if (__atomic_exchange_n(&state->diverted, 0, __ATOMIC_SEQ_CST)) __atomic_sub_fetch(&engine->diverting, 1, __ATOMIC_SEQ_CST);
}

static void unlist_locked(X86ShadowSpace *engine, X86ThreadState *state) {
    arrived(engine, state);
    for (X86ThreadState **link = &engine->threads; *link; link = &(*link)->next_thread)
        if (*link == state) {
            *link = state->next_thread;
            break;
        }
    state->next_thread = NULL;
    state->listed = 0;
    count_threads_locked(engine);
}

void x86_shadow_thread_exit(X86ThreadState *state) {
    X86ShadowSpace *engine = state->engine;
    if (!state->listed && !state->space.serial) return;
    lock_engine(engine);
    shadow_code_space_give_back(&engine->spaces, &state->space, X86_MIN_CODE_BYTES, X86_SPACE_MIN_CELLS);
    if (state->listed) unlist_locked(engine, state);
    kernel_mutex_unlock(&engine->lock);
}

void x86_shadow_thread_forget(X86ThreadState *state) {
    X86ShadowSpace *engine = state->engine;
    // x86_shadow_thread_alone took it off the list already.
    state->listed = 0;
    state->next_thread = NULL;
    if (!state->space.serial) return;
    lock_engine(engine);
    shadow_code_space_give_back(&engine->spaces, &state->space, X86_MIN_CODE_BYTES, X86_SPACE_MIN_CELLS);
    kernel_mutex_unlock(&engine->lock);
}

static void empty_retired_cells_locked(X86ShadowSpace *engine);
static size_t reuse_retired_locked(X86ShadowSpace *engine);

void x86_shadow_thread_alone(X86ShadowSpace *engine, X86ThreadState *state) {
    if (gdb_rsp_fork_child()) engine->gdb_entry_pending = 1; // follow-fork: the child stops for its own debugger
    engine->threads = NULL;
    engine->diverting = 0; // the other threads are not in the child
    if (state) state->diverted = 0;
    // The parent goes on filling the thread's shared code space: the child takes its own.
    if (state) state->shared_space = (X86CodeSpace){0};
    if (state && state->listed) {
        state->next_thread = NULL;
        engine->threads = state;
    }
    count_threads_locked(engine);
    // The fork came while another thread emptied banks for reuse (recycle_locked waits with the
    // lock let go): that thread is not in the child, where no other thread runs code any more.
    if (engine->recycling) {
        empty_table(engine);
        empty_retired_cells_locked(engine);
        reuse_retired_locked(engine);
    }
    // So did translations under way in other threads, whose records were on their stacks.
    shadow_translations_forked(&engine->translations);
    kernel_cond_init(&engine->translated);
    // And one that paused for others (pause_unlocked) may have held this at the fork: no lock the fork
    // takes keeps it out.
    kernel_mutex_init(&engine->pause_lock);
    kernel_cond_init(&engine->pause);
}

// The thread leaves the engine for a translation it got under the lock.
static void leave_locked(X86ShadowSpace *engine, X86ThreadState *state) {
    if (!state->listed) {
        state->next_thread = engine->threads;
        engine->threads = state;
        state->listed = 1;
        count_threads_locked(engine);
    }
    __atomic_store_n(&state->epoch, engine->epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&state->running, 1, __ATOMIC_RELAXED); // read under the lock (wait_for_threads_locked)
}

// The host's fault hook ends the process; the engine never continues past it.
static _Noreturn void guest_fault(X86ShadowSpace *engine, uint64_t guest_rip, X86ShadowFault fault) {
    engine->host.fault(engine->host.context, guest_rip, fault);
    abort();
}


void x86_shadow_lock(X86ShadowSpace *engine) {
    if (!engine->host.stats) {
        if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
        lock_engine(engine);
        return;
    }
    int64_t began = engine->host.monotonic_ns();
    if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
    int64_t locked = engine->host.monotonic_ns();
    lock_engine(engine);
    int64_t done = engine->host.monotonic_ns();
    // Waits counted from 1 us: the clock's own cost and an uncontended lock stay out.
    if (locked - began >= 1000) __atomic_add_fetch(&engine->stats.memory_wait_ns, (uint64_t)(locked - began), __ATOMIC_RELAXED);
    if (done - locked >= 1000) __atomic_add_fetch(&engine->stats.lock_wait_ns, (uint64_t)(done - locked), __ATOMIC_RELAXED);
}

void x86_shadow_unlock(X86ShadowSpace *engine) {
    kernel_mutex_unlock(&engine->lock);
    if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
}


// ---- Blocks by host page --------------------------------------------------------------------------

typedef struct HostPageBlocks {
    X86Block **blocks;
    uint32_t count, capacity;
} HostPageBlocks;

enum { X86_BANK_PAGES = X86_BANK_BYTES / X86_PAGE_SIZE };

static long bank_of(X86ShadowSpace *engine, uintptr_t address);

static uintptr_t code_start(const X86Block *b) { return b->shadow_pc - X86_BLOCK_HEADER_BYTES; }

// The pages of bank `bank` that block b's code is on: [*first, *last].
static void host_pages_of(X86ShadowSpace *engine, const X86Block *b, long bank, size_t *first, size_t *last) {
    uintptr_t base = (uintptr_t)engine->banks[bank];
    *first = (code_start(b) - base) / X86_PAGE_SIZE;
    *last = (code_start(b) + b->code_bytes - 1 - base) / X86_PAGE_SIZE;
}

// Lists b on the pages its code is on. 0, or -1 without memory (b is on none then).
static int index_block_in_bank(X86ShadowSpace *engine, X86Block *b, long bank) {
    if (bank < 0) bank = bank_of(engine, code_start(b));
    if (bank < 0) return -1;
    if (!engine->host_pages[bank]) {
        engine->host_pages[bank] = calloc(X86_BANK_PAGES, sizeof(HostPageBlocks));
        if (!engine->host_pages[bank]) return -1;
        engine->stats.metadata_bytes += X86_BANK_PAGES * sizeof(HostPageBlocks);
    }
    size_t first, last;
    host_pages_of(engine, b, bank, &first, &last);
    for (size_t page = first; page <= last; ++page) {
        HostPageBlocks *list = &engine->host_pages[bank][page];
        if (list->count == list->capacity) {
            uint32_t capacity = list->capacity ? 2 * list->capacity : 32;
            X86Block **grown = realloc(list->blocks, capacity * sizeof(*grown));
            if (!grown) {
                while (page-- > first) {
                    HostPageBlocks *undo = &engine->host_pages[bank][page];
                    --undo->count;
                }
                return -1;
            }
            engine->stats.metadata_bytes += (capacity - list->capacity) * sizeof(*grown);
            list->blocks = grown;
            list->capacity = capacity;
        }
        list->blocks[list->count++] = b;
    }
    return 0;
}

// Takes b off the pages its code is on.
static void unindex_block(X86ShadowSpace *engine, const X86Block *b) {
    long bank = bank_of(engine, code_start(b));
    if (bank < 0 || !engine->host_pages[bank]) return;
    size_t first, last;
    host_pages_of(engine, b, bank, &first, &last);
    for (size_t page = first; page <= last; ++page) {
        HostPageBlocks *list = &engine->host_pages[bank][page];
        for (uint32_t i = 0; i < list->count; ++i)
            if (list->blocks[i] == b) {
                list->blocks[i] = list->blocks[--list->count];
                break;
            }
    }
}

// Every bank's page lists go (its banks are released).
static void free_host_pages(X86ShadowSpace *engine) {
    for (size_t bank = 0; bank < X86_MAX_BANKS; ++bank) {
        if (!engine->host_pages[bank]) continue;
        for (size_t page = 0; page < X86_BANK_PAGES; ++page) {
            engine->stats.metadata_bytes -= engine->host_pages[bank][page].capacity * sizeof(X86Block *);
            free(engine->host_pages[bank][page].blocks);
        }
        free(engine->host_pages[bank]);
        engine->stats.metadata_bytes -= X86_BANK_PAGES * sizeof(HostPageBlocks);
        engine->host_pages[bank] = NULL;
    }
}

// The kept block (or, with `forgotten`, also the forgotten one) whose code holds host PC `pc`.
static X86Block *indexed_block_at(X86ShadowSpace *engine, uintptr_t pc, int forgotten) {
    long bank = bank_of(engine, pc);
    if (bank < 0 || !engine->host_pages[bank]) return NULL;
    const HostPageBlocks *list = &engine->host_pages[bank][(pc - (uintptr_t)engine->banks[bank]) / X86_PAGE_SIZE];
    for (uint32_t i = 0; i < list->count; ++i) {
        X86Block *b = list->blocks[i];
        if (pc - code_start(b) < b->code_bytes && (forgotten || !b->forgotten)) return b;
    }
    return NULL;
}

static void code_region_mark(X86ShadowSpace *engine, uint64_t start, uint64_t end) {
    if (end <= start) return;
    uint64_t r0 = start >> 20, r1 = (end - 1) >> 20;
    if (r1 - r0 >= 4096u) {
        memset(engine->code_region_bits, 0xff, sizeof(engine->code_region_bits));
        return;
    }
    for (uint64_t r = r0; r <= r1; ++r) {
        unsigned bit = (unsigned)(r & 4095u);
        engine->code_region_bits[bit >> 6] |= UINT64_C(1) << (bit & 63u);
    }
}

static int code_region_may_overlap(const X86ShadowSpace *engine, uint64_t start, uint64_t end) {
    if (end <= start) return 0;
    uint64_t r0 = start >> 20, r1 = (end - 1) >> 20;
    if (r1 - r0 >= 4096u) return 1;
    for (uint64_t r = r0; r <= r1; ++r) {
        unsigned bit = (unsigned)(r & 4095u);
        if (engine->code_region_bits[bit >> 6] & (UINT64_C(1) << (bit & 63u))) return 1;
    }
    return 0;
}

static size_t find_site_bank(const X86ShadowSpace *engine, uintptr_t pc) {
    for (size_t i = 0; i < engine->bank_count; ++i)
        if (pc - (uintptr_t)engine->banks[i] < X86_BANK_BYTES) return i;
    return engine->bank_count;
}

static X86Block *record_block_in_bank(X86ShadowSpace *engine, uint64_t guest_rip, size_t guest_bytes,
                                      uintptr_t shadow_pc, size_t code_bytes, int immutable, int checked, long bank) {
    X86Block *b = pool_alloc(engine, &engine->block_pool, sizeof(*b));
    if (!b) return NULL;
    b->guest_rip = guest_rip;
    b->guest_bytes = guest_bytes;
    b->shadow_pc = shadow_pc;
    b->code_bytes = code_bytes;
    b->immutable = immutable;
    b->checked = checked;
    b->transient = 0;
    b->forgotten = 0;
    b->single = 0;
    b->shared = 0;
    b->region = 0;
    b->source = NULL;
    b->in_patches = NULL;
    if (index_block_in_bank(engine, b, bank)) {
        pool_free(engine, &engine->block_pool, b, sizeof(*b));
        return NULL;
    }
    if (!immutable && list_by_page(engine, b)) {
        unindex_block(engine, b);
        pool_free(engine, &engine->block_pool, b, sizeof(*b));
        return NULL;
    }

    if (engine->bucketed >= (size_t)1 << engine->bucket_bits && engine->bucket_bits < X86_BLOCK_BUCKET_MAX_BITS)
        grow_buckets_locked(engine);
    ++engine->bucketed;
    size_t bkt = block_bucket(engine, guest_rip);
    b->next_bucket = engine->buckets[bkt];
    __atomic_store_n(&engine->buckets[bkt], b, __ATOMIC_RELEASE); // find_block_unlocked
    b->prev_all = NULL;
    b->next_all = engine->all_blocks;
    if (engine->all_blocks) engine->all_blocks->prev_all = b;
    engine->all_blocks = b;
    if (engine->min_block_rip == 0 || block_start(b) < engine->min_block_rip)
        engine->min_block_rip = block_start(b);
    if (block_start(b) + b->guest_bytes > engine->max_block_end)
        engine->max_block_end = block_start(b) + b->guest_bytes;
    code_region_mark(engine, block_start(b), block_start(b) + b->guest_bytes);

    publish_table_slot(engine, guest_rip, b->shadow_pc);
    return b;
}

static X86Block *record_block(X86ShadowSpace *engine, uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc,
                              size_t code_bytes, int immutable, int checked) {
    return record_block_in_bank(engine, guest_rip, guest_bytes, shadow_pc, code_bytes, immutable, checked, -1);
}

static void remove_patch(X86ShadowSpace *engine, DirectPatch *p) {
    if (p->s_prev) p->s_prev->s_next = p->s_next;
    else engine->bank_out_patches[p->site_bank] = p->s_next;
    if (p->s_next) p->s_next->s_prev = p->s_prev;
    if (p->target) {
        if (p->t_prev) p->t_prev->t_next = p->t_next;
        else p->target->in_patches = p->t_next;
        if (p->t_next) p->t_next->t_prev = p->t_prev;
        p->target = NULL;
    }
    pool_free(engine, &engine->patch_pool, p, sizeof(*p));
}

static void unpatch_block(X86ShadowSpace *engine, X86Block *b) {
    while (b->in_patches) {
        DirectPatch *p = b->in_patches;
        // remove_patch takes p off the head of its target's list: the head's target is b.
        assert(p->target == b && !p->t_prev);
        set_code32(engine, p->patch_site, p->orig_rel32);
        remove_patch(engine, p);
    }
}

// Block b goes: no lookup finds it any more, nor a cell (its key is emptied), and every direct
// branch or inline site linked to it is undone in O(in-degree). A thread in it runs it out; its
// code stays until its bank is reused (recycle_locked), and so does its record, on the list of
// forgotten blocks: a lookup without the lock may still be reading it (find_block_unlocked), and a
// fault in its code is still at a guest instruction (find_instruction).
static void forget_block(X86ShadowSpace *engine, X86Block *b) {
    unpatch_block(engine, b);
    evict_table_slot(engine, b->guest_rip, b->shadow_pc);
    __atomic_store_n((uint64_t *)writable(engine, (unsigned char *)(b->shadow_pc - X86_BLOCK_HEADER_BYTES), 8),
                     (uint64_t)X86_TABLE_EMPTY_KEY, __ATOMIC_RELEASE);
    X86Block **bslot = &engine->buckets[block_bucket(engine, b->guest_rip)];
    while (*bslot && *bslot != b) bslot = &(*bslot)->next_bucket;
    if (*bslot == b) {
        __atomic_store_n(bslot, b->next_bucket, __ATOMIC_RELEASE);
        --engine->bucketed;
    }
    if (b->prev_all) b->prev_all->next_all = b->next_all;
    else engine->all_blocks = b->next_all;
    if (b->next_all) b->next_all->prev_all = b->prev_all;
    if (!b->immutable) {
        unlist_from_page(engine, b, first_page_of(b));
        if (last_page_of(b) != first_page_of(b)) unlist_from_page(engine, b, last_page_of(b));
    }
    // A thread may still run it, and fault there (find_instruction): its bytes as they are now,
    // which the change that forgets it has yet to change.
    // Not in a write fault that could not have the memory's lock at once (memory_now): the memory
    // map is not to be read then, and the block is translated again from the bytes the guest has
    // when a thread faults in it (block_holding_locked).
    size_t avail;
    unsigned permissions;
    if (!b->source && !engine->map_unlocked && exec_region(engine, b->guest_rip, &avail, &permissions) &&
        avail >= b->guest_bytes) {
        b->source = malloc(b->guest_bytes);
        if (b->source) guest_memory_read(engine->host.memory, block_start(b), b->source, b->guest_bytes);
    }
    b->forgotten = 1;
    b->next_all = engine->forgotten;
    engine->forgotten = b;
}

static void free_block(X86ShadowSpace *engine, X86Block *b) {
    unindex_block(engine, b);
    free(b->source);
    pool_free(engine, &engine->block_pool, b, sizeof(*b));
}

static void free_blocks(X86ShadowSpace *engine, X86Block **list) {
    while (*list) {
        X86Block *next = (*list)->next_all;
        free_block(engine, *list);
        *list = next;
    }
}

// Whether a block listed on cp's page has bytes in [start, end).
static int page_holds_range(const CodePage *cp, uint64_t start, uint64_t end) {
    for (X86Block *b = cp->blocks; b; b = *page_link(b, cp->page))
        if (block_start(b) < end && block_start(b) + b->guest_bytes > start) return 1;
    return 0;
}

// ---- Experimental page-level native/shadow hybrid (--debug shadow-hybrid) -----------------------

static size_t hybrid_page_bucket(uint64_t page) {
    return (size_t)(((page >> 12) * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - 12)) & (X86_HYBRID_PAGE_BUCKETS - 1);
}

static HybridPage **hybrid_page_slot(X86ShadowSpace *engine, uint64_t page) {
    HybridPage **slot = &engine->hybrid_pages[hybrid_page_bucket(page)];
    while (*slot && (*slot)->page != page) slot = &(*slot)->next;
    return slot;
}

static int hybrid_is_native_locked(X86ShadowSpace *engine, uint64_t address) {
    if (!engine->host.protect_exec) return 0;
    uint64_t page = address & ~(uint64_t)(X86_PAGE_SIZE - 1);
    HybridPage *hp = *hybrid_page_slot(engine, page);
    return hp && hp->state == HYBRID_STATE_NATIVE;
}

int x86_shadow_hybrid_is_native(X86ShadowSpace *engine, uint64_t address) {
    if (!engine->host.protect_exec) return 0;
    lock_engine(engine);
    int res = hybrid_is_native_locked(engine, address);
    kernel_mutex_unlock(&engine->lock);
    return res;
}

static void hybrid_drop_page_locked(X86ShadowSpace *engine, uint64_t page) {
    if (!engine->host.protect_exec) return;
    HybridPage **slot = hybrid_page_slot(engine, page);
    HybridPage *hp = *slot;
    if (!hp) return;
    if (hp->state == HYBRID_STATE_NATIVE) engine->host.protect_exec(engine->host.context, page, 0);
    *slot = hp->next;
    free_record(engine, hp, sizeof(*hp));
}

static void hybrid_drop_range_locked(X86ShadowSpace *engine, uint64_t start, uint64_t end) {
    if (!engine->host.protect_exec) return;
    uint64_t first = start & ~(uint64_t)(X86_PAGE_SIZE - 1);
    uint64_t last = (end - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
    for (size_t i = 0; i < X86_HYBRID_PAGE_BUCKETS; ++i) {
        HybridPage **slot = &engine->hybrid_pages[i];
        while (*slot) {
            HybridPage *hp = *slot;
            if (hp->page >= first && hp->page <= last) {
                if (hp->state == HYBRID_STATE_NATIVE) engine->host.protect_exec(engine->host.context, hp->page, 0);
                *slot = hp->next;
                free_record(engine, hp, sizeof(*hp));
            } else {
                slot = &hp->next;
            }
        }
    }
}

static void hybrid_clear_locked(X86ShadowSpace *engine) {
    engine->hybrid_tripped = 0;
    for (size_t i = 0; i < X86_HYBRID_PAGE_BUCKETS; ++i) {
        while (engine->hybrid_pages[i]) {
            HybridPage *hp = engine->hybrid_pages[i];
            if (hp->state == HYBRID_STATE_NATIVE && engine->host.protect_exec)
                engine->host.protect_exec(engine->host.context, hp->page, 0);
            engine->hybrid_pages[i] = hp->next;
            free_record(engine, hp, sizeof(*hp));
        }
    }
}

static void hybrid_demote_all_locked(X86ShadowSpace *engine) {
    engine->hybrid_tripped = 1;
    for (size_t i = 0; i < X86_HYBRID_PAGE_BUCKETS; ++i) {
        for (HybridPage *hp = engine->hybrid_pages[i]; hp; hp = hp->next) {
            if (hp->state != HYBRID_STATE_NATIVE) continue;
            uint64_t p = hp->page;
            hp->state = HYBRID_STATE_SHADOW;
            if (engine->host.protect_exec) engine->host.protect_exec(engine->host.context, p, 0);
            CodePage *cp = *code_page_slot(engine, p);
            for (X86Block *b = cp ? cp->blocks : NULL; b;) {
                X86Block *next = *page_link(b, p);
                if (b->hybrid_tramp) {
                    forget_block(engine, b);
                    ++engine->stats.invalidations;
                    if (!*code_page_slot(engine, p)) break;
                }
                b = next;
            }
        }
    }
}

static int hybrid_decode_page_from(X86ShadowSpace *engine, const unsigned char *bytes, size_t max_scan,
                                   size_t start_off) {
    size_t pos = start_off;
    size_t insns = 0;
    while (pos < X86_PAGE_SIZE) {
        if (bytes[pos] == 0xccu) {
            while (pos < X86_PAGE_SIZE && bytes[pos] == 0xccu) ++pos;
            continue;
        }
        X86Decoded d;
        if (x86_decode_as(bytes + pos, max_scan - pos, &d, x86_shadow_decode_mode(&engine->host, 0))) return 0;
        if (d.has_gs || (d.has_fs && !engine->host.hybrid_enter_tramp)) {
            ++engine->stats.hybrid_fs_rejects;
            return 0;
        }
        int sys = x86_insn_system(&d);
        if (engine->emulate_xsave && x86_insn_xsave_family(&d)) sys = X86_SYSTEM_XSAVE;
        if (sys != X86_SYSTEM_NONE &&
            !(sys == X86_SYSTEM_SEGMENT_BRANCH && !d.has_gs && engine->host.hybrid_enter_tramp)) {
            ++engine->stats.hybrid_sys_rejects;
            return 0;
        }
        int policed = x86_insn_classify(d.map, d.opcode, d.has_modrm, d.modrm);
        if (policed >= 0 && !d.has_vex &&
            (policed == X86_INSN_RDTSC || policed == X86_INSN_RDTSCP ||
             engine->host.policy.actions[policed] != X86_INSN_RUN)) {
            ++engine->stats.hybrid_sys_rejects;
            return 0;
        }
        GuestIsaRequirement need = x86_isa_requirement(&d);
        if (guest_isa_action(&engine->host.policy.isa, &need) != GUEST_ISA_RUN) {
            ++engine->stats.hybrid_isa_rejects;
            return 0;
        }
        pos += d.len;
        ++insns;
    }
    return insns > 0;
}

// Scans a 4 KiB page for native hybrid execution:
//   1. `x86_hybrid_has_forbidden_bytes` sweeps ALL 4,096 byte offsets (and cross-page boundary bytes)
//      regardless of entry offset or alignment.
//   2. Decodes instructions from offset 0 across the entire page (continuing past 0xCC int3 padding
//      runs between functions!). Only when offset 0 holds an ELF file header (\x7fELF) or a writable
//      JIT page's non-code metadata header (e.g. V8 MemoryChunk) does it fall back to `start_off`.
static int hybrid_scan_page_bytes(X86ShadowSpace *engine, const unsigned char *bytes, size_t max_scan,
                                  size_t start_off, int writable_jit) {
    if (x86_hybrid_has_forbidden_bytes(bytes, X86_PAGE_SIZE, max_scan)) {
        ++engine->stats.hybrid_forbid_rejects;
        return 0;
    }
    int is_elf_hdr = bytes[0] == 0x7fu && bytes[1] == 'E' && bytes[2] == 'L' && bytes[3] == 'F';
    if (!is_elf_hdr && hybrid_decode_page_from(engine, bytes, max_scan, 0)) return 1;
    if (start_off > 0 && (writable_jit || is_elf_hdr) &&
        hybrid_decode_page_from(engine, bytes, max_scan, start_off))
        return 1;
    ++engine->stats.hybrid_decode_rejects;
    return 0;
}

static int hybrid_check_page_locked(X86ShadowSpace *engine, uint64_t page, uint64_t guest_rip) {
    // Native guest code is code below hybrid_arena_end: the host's signal shells switch FS back to
    // the worker's for a PC there (above it, only for an instruction fetch's fault), its system
    // call filter traps only calls from there, and x86_shadow_steer knows a native thread by it.
    // A page above (a guest may map one at an address of its own: Wine maps a Windows program's
    // image at 0x7ff7xxxxxxxx) stays in shadow: there a kick or a fault would reach the worker's
    // handlers with the guest's FS, which then find no guest thread (refactor/44-hybrid-native.md).
    if (page >= engine->host.hybrid_arena_end) return 0;
    HybridPage **slot = hybrid_page_slot(engine, page);
    if (*slot) return (*slot)->state == HYBRID_STATE_NATIVE;
    if (!guest_memory_region_near(engine->host.memory, page, &engine->last_region)) return 0;
    const GuestRegion *r = guest_region_at(engine->host.memory, engine->last_region);
    if (!(r->permissions & GUEST_EXEC) || (r->permissions & GUEST_SHARED) ||
        r->start.value + r->size - page < X86_PAGE_SIZE)
        return 0;
    const unsigned char *bytes = guest_memory_data(engine->host.memory, page);
    if (!bytes) return 0;
    size_t max_scan = r->start.value + r->size - page;
    if (max_scan > X86_PAGE_SIZE + 15) max_scan = X86_PAGE_SIZE + 15;
    int ok = hybrid_scan_page_bytes(engine, bytes, max_scan, (size_t)(guest_rip - page),
                                    (r->permissions & GUEST_WRITE) != 0);
    if (ok && engine->host.protect_exec(engine->host.context, page, 1)) ok = 0;
    HybridPage *hp = new_record(engine, sizeof(*hp));
    if (!hp) {
        if (ok) engine->host.protect_exec(engine->host.context, page, 0);
        return 0;
    }
    hp->page = page;
    hp->state = (uint8_t)(ok ? HYBRID_STATE_NATIVE : HYBRID_STATE_SHADOW);
    hp->nx_exits = 0;
    hp->next = *slot;
    *slot = hp;
    if (ok) ++engine->stats.hybrid_native_pages;
    else ++engine->stats.hybrid_shadow_pages;
    return ok;
}

static int reserve_locked(X86ShadowSpace *engine, X86CodeSpace *s, uint64_t guest_rip);
static int recycle_locked(X86ShadowSpace *engine);

// Emits a Native Trampoline Block in the private bank so Shadow lookup tables, cells,
// inline compare sites, and direct exits seamlessly switch FS (via hybrid_enter_tramp) and jump
// straight into native guest_rip.
static X86Block *hybrid_emit_trampoline_locked(X86ShadowSpace *engine, X86ThreadState *state, uint64_t guest_rip) {
    uint64_t start = x86_rip_address(guest_rip);
    int reserved = reserve_locked(engine, &state->space, start);
    if (reserved > 0 && recycle_locked(engine)) return NULL;
    if (reserved) return NULL;
    X86CodeSpace *space = &state->space;
    size_t bank_idx = space->bank;
    unsigned char *dst = (unsigned char *)space->code;
    unsigned char buf[64];
    uint64_t key = x86_table_key(guest_rip);
    uintptr_t shadow_pc = (uintptr_t)dst + X86_BLOCK_HEADER_BYTES;
    uint64_t entry_addr = (uint64_t)shadow_pc;
    size_t bytes = 32;
    memcpy(buf, &key, 8);
    memcpy(buf + 8, &entry_addr, 8);
    if (engine->host.hybrid_enter_tramp) {
        uint64_t enter = (uint64_t)engine->host.hybrid_enter_tramp;
        // 16..24: mov qword ptr gs:[0x20], r11
        static const unsigned char save_r11[9] = {0x65, 0x4c, 0x89, 0x1c, 0x25, 0x20, 0x00, 0x00, 0x00};
        // 25..31: mov r11, qword ptr [rip + 8]   (loads guest_rip at offset 40)
        static const unsigned char load_rip[7] = {0x4c, 0x8b, 0x1d, 0x08, 0x00, 0x00, 0x00};
        // 32..37: jmp qword ptr [rip + 10]       (jumps to enter_tramp at offset 48)
        static const unsigned char jmp_enter[6] = {0xff, 0x25, 0x0a, 0x00, 0x00, 0x00};
        memcpy(buf + 16, save_r11, 9);
        memcpy(buf + 25, load_rip, 7);
        memcpy(buf + 32, jmp_enter, 6);
        buf[38] = 0x90u;
        buf[39] = 0x90u;
        memcpy(buf + 40, &guest_rip, 8);
        memcpy(buf + 48, &enter, 8);
        memset(buf + 56, 0xcc, 8);
        bytes = 64;
    } else {
        // jmp qword ptr [rip + 0]; .quad guest_rip (14 bytes, zero regs/flags clobbered)
        buf[16] = 0xffu;
        buf[17] = 0x25u;
        memset(buf + 18, 0, 4);
        memcpy(buf + 22, &guest_rip, 8);
        buf[30] = 0xccu;
        buf[31] = 0xccu;
    }
    space->code += bytes;
    engine->bank_filled[bank_idx] += bytes;
    engine->stats.shadow_bytes_used += bytes;
    memcpy(writable(engine, dst, bytes), buf, bytes);
    X86Block *b = record_block(engine, guest_rip, 1, shadow_pc, bytes, 0, 0);
    if (b) {
        b->hybrid_tramp = 1;
        ++engine->stats.blocks_translated;
    }
    return b;
}

// The blocks listed on `page` with bytes in [start, end) go.
static void drop_page_locked(X86ShadowSpace *engine, uint64_t page, uint64_t start, uint64_t end) {
    hybrid_drop_page_locked(engine, page);
    CodePage *cp = *code_page_slot(engine, page);
    // forget_block may free the page's record: look it up again after each.
    for (X86Block *b = cp ? cp->blocks : NULL; b;) {
        X86Block *next = *page_link(b, page);
        if (block_start(b) < end && block_start(b) + b->guest_bytes > start) {
            forget_block(engine, b);
            ++engine->stats.invalidations;
            if (!*code_page_slot(engine, page)) break;
        }
        b = next;
    }
}

// ShadowWatchOps.drop_code: the blocks with bytes in [start, start + size) go, found by their pages.
// They are all of code that may change, which no direct branch is ever linked to (link_block,
// learn_site): there is nothing to undo.
static void drop_code_locked(void *context, uint64_t start, uint64_t size) {
    X86ShadowSpace *engine = context;
    if (!size) return;
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    shadow_translations_stale(&engine->translations, start, end);
    uint64_t first = start & ~(uint64_t)(X86_PAGE_SIZE - 1), last = (end - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
    if ((last - first) / X86_PAGE_SIZE < X86_CODE_PAGE_BUCKETS) {
        for (uint64_t page = first;; page += X86_PAGE_SIZE) {
            drop_page_locked(engine, page, start, end);
            if (page == last) break;
        }
        return;
    }
    // A large range (all of a shared mapping, or of a JIT's code space): the pages that hold code
    // that may change, by their records, not page by page. Dropping a page's blocks may free its
    // record and the record of the next page (a block on both), so each bucket is looked at again
    // until none of its pages in the range holds a block of the range.
    for (size_t i = 0; i < X86_CODE_PAGE_BUCKETS; ++i) {
        for (;;) {
            const CodePage *cp = engine->code_pages[i];
            while (cp && !(cp->page >= first && cp->page <= last && page_holds_range(cp, start, end))) cp = cp->next;
            if (!cp) break;
            drop_page_locked(engine, cp->page, start, end);
        }
    }
}


// How the engine's code addresses guest memory (X86TranslateRequest.window).
static int window_mode(const X86ShadowSpace *engine) {
    if (guest_window_chunked(&engine->host.window)) return X86_WINDOW_CHUNKED;
    if (!engine->host.window.base) return X86_WINDOW_NONE;
    if (!engine->host.window_slot) return X86_WINDOW_LINEAR;
    return engine->host.window_reg ? X86_WINDOW_REG : X86_WINDOW_SLOT;
}

// What takes an address of bank `bank_idx` to the one its code is translated for (block_request):
// share.shift for a shared bank, none for the engine's own.
static uintptr_t share_shift(const X86ShadowSpace *engine, size_t bank_idx) {
    return bank_idx < engine->share.count ? engine->share.shift : 0;
}

// The request that translates the block at guest_rip, from guest memory, to `shadow_base` in bank
// `bank_idx`. The same request translates it the same way again (find_instruction), also where
// the translation had less room (translate_locked sets max_code_bytes and its cells): it ends where
// that one did. `checked`: code of a checked page, which checks its source (translate_locked reads
// it from a copy).
//
// A shared bank's code is translated for the instance's address of the bank, also where this engine
// has a view of it elsewhere (x86_64.h, X86SharedBanks.view): every address in the request is that
// one's (share_shift, which `cell_top` takes too where the caller sets it), and the code position
// independent, so that it runs in every view the same.
static X86TranslateRequest block_request(X86ShadowSpace *engine, size_t bank_idx, uintptr_t shadow_base, uint64_t guest_rip, size_t avail,
                                         int immutable, int checked) {
    (void)immutable;
    uintptr_t shift = share_shift(engine, bank_idx);
    const unsigned char *bank = (const unsigned char *)((uintptr_t)engine->banks[bank_idx] + shift);
    int divert = !engine->host.refresh_code && engine->host.pause_thread;
    X86TranslateRequest req = (X86TranslateRequest){
        .guest_rip = guest_rip,
        .bytes = guest_memory_data(engine->host.memory, x86_rip_address(guest_rip)),
        .max_bytes = avail,
        .shadow_base = shadow_base + shift,
        .indirect_tramp = stub(bank, X86_STUB_INDIRECT),
        .direct_tramp = stub(bank, X86_STUB_DIRECT),
        .syscall_tramp = stub(bank, X86_STUB_SYSCALL),
        .trap_tramp = stub(bank, X86_STUB_TRAP),
        .learn_tramp = stub(bank, X86_STUB_LEARN),
        .exit_tramp = stub(bank, X86_STUB_EXIT),
        .trap_exit_tramp = stub(bank, X86_STUB_TRAP_EXIT),
        .table_slot = (uintptr_t)bank + X86_BANK_TABLE_SLOT,
        .shared_cells_slot = (uintptr_t)bank + X86_BANK_SHARED_CELLS,
        // Cells in the bank: a translation again for the block's boundaries and exits makes the same
        // code wherever they are.
        .cell_top = (uintptr_t)bank + X86_BANK_BYTES - engine->spaces.banks[bank_idx].cells,
        .insn_actions = engine->host.policy.actions,
        .isa = &engine->host.policy.isa,
        .emulate_xsave = engine->emulate_xsave,
        .immutable = !engine->host.refresh_code && !gdb_rsp_slow_needed(),
        .frames_on_stack = engine->host.frames_on_stack,
        .vendor_amd = guest_cpu_vendor(&engine->host.policy.cpu) == GUEST_CPU_VENDOR_AMD,
        .window = window_mode(engine),
        .window_shift = engine->host.window.shift,
        .position_independent = bank_idx < engine->share.count && engine->share.fingerprint.position_independent,
        .window_slot = engine->host.window_slot,
        // Code that does not change unlinks instead, where the host can (x86_shadow_divert_threads).
        .divert = divert,
        .poll_safe_points = engine->host.poll_safe_points && !divert,
        .check_source = checked,
    };
    gdb_rsp_breakpoints(&req.breakpoints, &req.breakpoint_count);
    return req;
}

static void invalidate_range_locked(X86ShadowSpace *engine, uint64_t start, uint64_t size, int fixed);

// Names the parts of a block's code for profilers (X86ShadowHost.name_code).
static void name_block(X86ShadowSpace *engine, uintptr_t code, uint64_t guest_rip, const X86TranslateResult *res) {
    const struct { const char *kind; size_t from, to; } parts[] = {
        {"body", 0, res->lookup_offset ? res->lookup_offset : res->stub_offset},
        {"lookup", res->lookup_offset ? res->lookup_offset : res->stub_offset, res->stub_offset},
        {"stub", res->stub_offset, res->code_bytes},
    };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        if (parts[i].to <= parts[i].from) continue;
        char name[48];
        snprintf(name, sizeof(name), "shadow.%s.%llx", parts[i].kind, (unsigned long long)guest_rip);
        engine->host.name_code(code + parts[i].from, parts[i].to - parts[i].from, name);
    }
}

enum { X86_LONGEST_INSN = 15 };

// Shared translations ("Shared translations", below): where a block the process shares goes, its
// region and where the region's code ends.
typedef struct {
    uint32_t region;
    uint64_t end;
    // The head of the block's bucket in the index when the process found the block missing there
    // (share_adopt_locked): publishing it looks again only when another entry joined the bucket.
    uint32_t head;
} ShareTarget;
// Whether the block at guest_rip, which the process does not have, is code it shares, and where.
static int share_target_locked(X86ShadowSpace *engine, X86ThreadState *state, uint64_t guest_rip, ShareTarget *target);
// The instance's shared banks or its index are full: the process leaves sharing.
static void share_quit_locked(X86ShadowSpace *engine);
// The block at guest_rip of `target` from the index, when another process translated it; NULL when
// none did.
static X86Block *share_adopt_locked(X86ShadowSpace *engine, uint64_t guest_rip, ShareTarget *target);
// Makes the thread's shared code space one with room for a translation: 0, or 1 when the shared
// banks have no room left (the process publishes nothing more). What was left of the space before
// stays unused: the instance never hands out the same bytes twice.
static int share_reserve_locked(X86ShadowSpace *engine, X86CodeSpace *space);
// The block the thread translated at guest_rip of `target` into its shared code space (`res`): its
// code goes into place, then into the index; or, when another process published the same block
// meanwhile, the thread keeps that one, and its own translation goes. NULL when the process has no
// memory for the block's record, or (*full) when the index is full: the block is then the
// process's own to translate.
static X86Block *share_publish_locked(X86ShadowSpace *engine, X86CodeSpace *space, uint64_t guest_rip,
                                      const ShareTarget *target, const X86TranslateResult *res, int *full);

// ---- Translating outside the lock --------------------------------------------------------------
//
// A thread translates with the engine's lock let go, so that threads that need new code at once
// translate it at once (refactor/perf-shadow.md, step 15). It holds the memory lock throughout
// (X86ShadowHost.lock_memory: the guest's memory map does not change meanwhile), and takes the
// engine's lock to start and to finish (translate_locked):
//
// - Start: the block is not there and no other thread translates it (one that does is waited for,
//   shadow_translation_wait_for). The thread's code space is one of the bank the block goes to,
//   with room for a translation; the code's pages are watched, so that a write from now on faults;
//   and the translation is listed (engine->translations, keyed by the block's guest RIP).
// - Translate: decoding and emitting into memory of its own, for the code space's address and
//   cells. Nothing of the engine's changes.
// - Finish: the code goes into the code space and the block is kept, unless the translation is
//   stale (code of its range was dropped meanwhile, shadow_translations_stale: what it read may be
//   old) or its code space was taken back (its bank was retired: shadow_code_space_good). Then it
//   is made again.
//
// Both are the parts the shadow engines share (engine/shadow/translation.h, code_space.h). Each
// thread fills a code space of its own (X86ThreadState.space): X86_SPACE_CODE of code and
// X86_SPACE_CELLS of cells of a bank, and takes another when it has too little room left or the
// next block belongs in another bank (nearest_bank, bank_for: which bank is the engine's choice).
//
// A thread looks for a block without the lock first (continue_unlocked: the lookup table, then the
// block buckets, find_block_unlocked); the records of blocks forgotten meanwhile stay until their
// bank is reused, which waits for it (forget_block).

// Makes the thread's code space one with room for a translation, in the bank for a block at
// guest_rip: 0; 1 when the banks are full (recycle_locked); -1 when the host cannot commit memory.
static int reserve_locked(X86ShadowSpace *engine, X86CodeSpace *s, uint64_t guest_rip) {
    long nearest = nearest_bank(engine, guest_rip);
    if ((long)s->bank == nearest && shadow_code_space_fits(&engine->spaces, s, X86_MIN_CODE_BYTES, X86_SPACE_MIN_CELLS))
        return 0;
    shadow_code_space_give_back(&engine->spaces, s, X86_MIN_CODE_BYTES, X86_SPACE_MIN_CELLS);
    int taken = nearest >= 0 ? shadow_code_space_take(&engine->spaces, s, (size_t)nearest, X86_MIN_CODE_BYTES,
                                                      X86_SPACE_MIN_CELLS)
                             : 1;
    if (taken <= 0) return taken;
    long index = bank_for(engine, guest_rip);
    return index < 0 ? 1 : shadow_code_space_take(&engine->spaces, s, (size_t)index, X86_MIN_CODE_BYTES, X86_SPACE_MIN_CELLS);
}

static int recycle_locked(X86ShadowSpace *engine);

// The block at guest_rip, which is not there, translated into the thread's code space (above).
// It may be another thread's translation, which this one waited for. NULL to look again: the banks
// were full and have been emptied, or what the translation read may be old; *failed when it cannot be translated. Lets go
// of the engine's lock meanwhile, not of the memory's.
static X86Block *translate_locked(X86ShadowSpace *engine, X86ThreadState *state, uint64_t guest_rip,
                                  size_t avail, unsigned perms, int *failed) {
    *failed = 0;
    // Another thread translates it: the block, once there, with the memory as it was.
    int waited = 0;
    while (state->single_rip != guest_rip && shadow_translation_wait_for(&engine->translations, guest_rip)) {
        waited = 1;
        X86Block *b = find_block(engine, guest_rip);
        if (b) return b;
    }
    uint64_t start = x86_rip_address(guest_rip); // the guest bytes' address (block_start)
    // Code every process of the instance has the same: from the index, when another process
    // translated it, else into the thread's shared code space, while the shared banks have room.
    // Experimental (--debug shadow-hybrid): check if this guest page (watched JIT page by default,
    // or also read-only .text with --debug shadow-hybrid=all) can run natively before falling back.
    if (engine->host.protect_exec && !engine->hybrid_tripped && !x86_rip_compat(guest_rip) &&
        state->single_rip != guest_rip && !gdb_rsp_active() && !guest_window_active(&engine->host.window) &&
        (!waited || exec_region(engine, guest_rip, &avail, &perms)) && !(perms & GUEST_SHARED) &&
        ((perms & GUEST_WRITE) || engine->host.hybrid_all)) {
        waited = 0;
        uint64_t page = start & ~(uint64_t)(X86_PAGE_SIZE - 1);
        int ok_watch = 1;
        if (perms & GUEST_WRITE) {
            int watched = watch_page_locked(engine, page);
            ok_watch = watched >= 0 && watched != SHADOW_WATCH_CHECK;
        }
        if (ok_watch && hybrid_check_page_locked(engine, page, start)) {
            X86Block *nb = hybrid_emit_trampoline_locked(engine, state, guest_rip);
            if (nb) return nb;
        }
    }

    ShareTarget target;
    int shared = share_target_locked(engine, state, guest_rip, &target);
    if (shared) {
        X86Block *b = share_adopt_locked(engine, guest_rip, &target);
        if (b) return b;
        // The instance has no room for more: the process leaves sharing (share_quit_locked), with the
        // locks let go meanwhile, and looks again.
        if (__atomic_load_n(&engine->share.area->full, __ATOMIC_ACQUIRE) ||
            share_reserve_locked(engine, &state->shared_space)) {
            share_quit_locked(engine);
            return NULL;
        }
    }
    int reserved = shared ? 0 : reserve_locked(engine, &state->space, start);
    if (reserved > 0 && recycle_locked(engine)) return NULL;
    if (reserved || (waited && !exec_region(engine, guest_rip, &avail, &perms))) {
        *failed = 1;
        return NULL;
    }
    // A shared block ends with its region: the bytes after it may be another's in another process.
    if (shared && avail > target.end - start) avail = (size_t)(target.end - start);
    // Mark the range before arming watches or releasing the lock to translate, so lock-free
    // invalidate_range cannot skip a range with watched or in-flight code.
    shadow_code_bloom_mark_range(&engine->code_bloom, start, avail);
    // Shared code can change through another mapping, so it is never immutable.
    int immutable = !(perms & (GUEST_WRITE | GUEST_SHARED));
    // Shared code: the writable views of the pages it may come from are watched (by object where the
    // memory says it), the next page's too (as below).
    if ((perms & GUEST_SHARED) && (shadow_watch_arm_shared(&engine->watch, start) ||
                                   shadow_watch_arm_shared(&engine->watch, start + avail - 1))) {
        *failed = 1;
        return NULL;
    }
    // Code that may change is watched before its bytes are read: a write after that faults and
    // drops the block (x86_shadow_write_fault, which waits for the lock), or makes the translation
    // stale, and one before it is in the bytes read. The block may span the next page too (avail is
    // at most 1024 bytes); that one is watched only for as long as the block turns out to need it,
    // and then released as a page a write unwatched is (another thread may have written it
    // meanwhile). A page that cannot be watched leaves the block transient: run once, never kept or
    // linked. Code of a page that is checked instead (engine/shadow/watch.h, "Checked pages"; either
    // page) is translated from a copy of its bytes, which the block compares the guest's with each
    // time it is entered: a write any time after the copy is seen there.
    uint64_t first_page = start & ~(uint64_t)(X86_PAGE_SIZE - 1);
    uint64_t last_page = (start + avail - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
    int watched[2] = {0, 0}, transient = 0, checked = 0;
    for (uint64_t p = first_page; (perms & GUEST_WRITE) && p <= last_page; p += X86_PAGE_SIZE) {
        watched[p != first_page] = watch_page_locked(engine, p);
        transient |= watched[p != first_page] < 0;
        checked |= watched[p != first_page] == SHADOW_WATCH_CHECK;
    }
    // An instruction restarted after it wrote the code after it in its block: it runs alone, once.
    int single = state->single_rip == guest_rip;
    if (single) state->single_rip = 0, transient = 1;
    // A first instruction that goes on past its region's end, into another that may be executed
    // (a mapping of other permissions, which Linux keeps apart): the translator takes it from a
    // copy of the bytes the CPU would fetch there, alone and transient (one that ends within its
    // region is translated as any other, the block ending before the one that does not). Where
    // those bytes end before the instruction does, the translation raises the page fault there
    // (X86_SYSTEM_FETCH, which translates it again alone when the memory after it became
    // executable since).
    unsigned char across[X86_LONGEST_INSN];
    size_t across_bytes = 0;
    if (!shared && avail < X86_LONGEST_INSN) {
        size_t reach = guest_memory_prefix(engine->host.memory, (GuestAddress){start}, sizeof(across), GUEST_EXEC);
        if (reach > avail) {
            guest_memory_read(engine->host.memory, start, across, reach);
            X86Decoded first;
            if ((x86_rip_compat(guest_rip) ? x86_decode_compat : x86_decode)(across, avail, &first) == X86_DECODE_CUT) {
                across_bytes = reach;
                single = transient = 1;
            }
        }
    }
    X86CodeSpace *space = shared ? &state->shared_space : &state->space;
    size_t bank_idx = space->bank;
    X86TranslateRequest req = block_request(engine, bank_idx, space->code, guest_rip, avail, immutable, checked);
    if (across_bytes) req.bytes = across, req.max_bytes = across_bytes;
    req.single_instruction = single;
    req.step = single && (state->guest_tf || state->guest_ac);
    req.cell_top = space->cells + share_shift(engine, bank_idx);
    req.max_code_bytes = space->code_end - space->code;
    unsigned char code_buf[X86_MAX_BLOCK_BYTES];
    req.code_buf = code_buf;
    unsigned char source[X86_CHECK_MAX_GUEST_BYTES];
    // The bytes it is translated from, a copy for a checked page: those of the request, the copy
    // across into the next region included, whose block checks them all.
    if (checked) {
        if (req.max_bytes > sizeof(source)) req.max_bytes = sizeof(source);
        memcpy(source, req.bytes, req.max_bytes);
        req.bytes = source;
    }
    ShadowTranslation self;
    shadow_translation_begin(&engine->translations, &self, guest_rip, start, start + (across_bytes ? across_bytes : avail));
    kernel_mutex_unlock(&engine->lock);
    X86TranslateResult res;
    int64_t began = engine->host.stats ? engine->host.monotonic_ns() : 0;
    int bad = x86_64_translate_block(&req, &res);
    int64_t took = engine->host.stats ? engine->host.monotonic_ns() - began : 0;
    lock_engine(engine);
    if (took > 0) engine->stats.translate_ns += (uint64_t)took;
    int again = shadow_translation_end(&engine->translations, &self, shadow_code_space_good(&engine->spaces, space));
    // A page it watched for nothing, unless other threads translated code of it meanwhile, or
    // translate it now, which found it watched: then it stays watched for them.
    if (watched[1] == 1 && !*code_page_slot(engine, last_page) && !shadow_translations_reading(&engine->translations, last_page, last_page + X86_PAGE_SIZE) &&
        (bad || again || ((start + res.guest_bytes - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1)) == first_page))
        release_page_locked(engine, last_page);
    if (bad || again) {
        *failed = bad && !again;
        return NULL;
    }
    // A block whose last instruction may have been cut short by its region's end (an instruction is
    // at most X86_LONGEST_INSN bytes): the translator ends it there, or makes the instruction a
    // SIGILL, where another process may have bytes past the end that continue it. Such a block is the
    // process's own, translated again for it alone.
    if (shared && start + res.guest_bytes + X86_LONGEST_INSN > target.end) {
        state->private_rip = guest_rip;
        return NULL;
    }
    if (shared) {
        int full;
        X86Block *b = share_publish_locked(engine, space, guest_rip, &target, &res, &full);
        // An index that filled up meanwhile: the process leaves sharing and looks again.
        if (full) share_quit_locked(engine);
        *failed = !b && !full;
        return b;
    }

    // The block goes where it was translated for, the start of the code space, which had room.
    size_t code_bytes = (res.code_bytes + 15u) & ~(size_t)15u, cell_bytes = 8 * res.cell_count;
    unsigned char *bank = engine->banks[bank_idx], *dst = (unsigned char *)space->code;
    empty_cells(bank, space->cells - cell_bytes - (uintptr_t)bank, space->cells - (uintptr_t)bank);
    space->code += code_bytes;
    space->cells -= cell_bytes;
    engine->bank_filled[bank_idx] += code_bytes + cell_bytes;
    engine->stats.shadow_bytes_used += code_bytes + cell_bytes;
    memcpy(writable(engine, dst, res.code_bytes), res.code, res.code_bytes);
    if (engine->host.name_code) name_block(engine, (uintptr_t)dst, guest_rip, &res);

    if (transient) {
        // No lookup finds it: its key matches no RIP.
        uint64_t key = X86_TABLE_EMPTY_KEY;
        memcpy(writable(engine, dst, sizeof(key)), &key, sizeof(key));
        engine->transient = (X86Block){.guest_rip = guest_rip, .guest_bytes = res.guest_bytes,
                                      .shadow_pc = (uintptr_t)dst + X86_BLOCK_HEADER_BYTES,
                                      .code_bytes = res.code_bytes, .checked = checked, .transient = 1,
                                      .single = single};
        ++engine->stats.blocks_translated;
        return &engine->transient;
    }
    X86Block *b = record_block_in_bank(engine, guest_rip, res.guest_bytes, (uintptr_t)dst + X86_BLOCK_HEADER_BYTES,
                                       res.code_bytes, immutable, checked, (long)bank_idx);
    if (b && checked && (b->source = malloc(res.guest_bytes))) memcpy(b->source, source, res.guest_bytes);
    if (b) {
        b->check_offset = (uint16_t)res.check_offset;
        b->check_end = (uint16_t)res.check_end;
    }
    if (b) ++engine->stats.blocks_translated;
    else *failed = 1;
    return b;
}

// ---- Reusing code space ---------------------------------------------------------------------------
//
// Translations of code that changes (a JIT's) are dropped and made again, and the space of the
// dropped ones stays used: an engine that runs long enough fills every bank. Then the engine
// empties the oldest bank (the one opened or last reused first, oldest_bank: first in, first
// out, so that the code translated last, which threads most likely run now, stays) and reuses
// it, once no thread can still be in its code or reach it:
//
// 1. Retire: the bank takes no code (the code spaces cut from it are taken back, and a
//    translation into one is made again), and every way into its blocks goes (their keys are
//    emptied, the table's entries for them are cleared, links to them are undone, cells that point
//    to them are emptied), so a thread that leaves the engine from now on never reaches them. The
//    epoch advances.
// 2. Wait until no thread runs code of the epoch before (X86ThreadState.running and .epoch),
//    kicking those that do (X86ShadowHost.kick: a thread in a loop of linked blocks never leaves
//    it on its own). Threads of that epoch may have put a retired block back into a cell (they loaded it
//    before step 1 emptied it), or into the table (they found it in its bucket before step 1 forgot
//    it, continue_unlocked): empty those entries and cells again, which nothing fills any more,
//    and advance the epoch.
// 3. Wait the same for that epoch: a thread may have loaded such a cell before it was emptied
//    again, and read the header it points to only once the space holds other code.
// 4. The bank is empty and takes code again.
//
// The thread that does it waits with no lock held. Code a thread ran in an epoch before the bank's
// retirement may be gone (code_alive): a direct branch there is not linked, and a fault there is
// reported as not at a guest instruction (find_instruction).

// The oldest of the banks that are not retired, by serial (ShadowCodeBank.serial: they grow as banks
// are opened, retired and reused), -1 when there is none. The shared banks, the first `shared`, are
// never reused.
static long oldest_bank(const ShadowCodeSpaces *spaces, const unsigned char *retired, size_t shared) {
    long oldest = -1;
    for (size_t i = shared; i < spaces->bank_count; ++i)
        if (!retired[i] && (oldest < 0 || spaces->banks[i].serial < spaces->banks[oldest].serial)) oldest = (long)i;
    return oldest;
}

static long bank_of(X86ShadowSpace *engine, uintptr_t address) {
    for (size_t i = 0; i < engine->bank_count; ++i)
        if (address - (uintptr_t)engine->banks[i] < X86_BANK_BYTES) return (long)i;
    return -1;
}

// Whether code at `address` that a thread ran in `epoch` is still there: its bank was neither
// released (reset_all_locked) nor retired since (bank_retired_epoch: the last epoch whose threads
// may have run the bank's code before it was retired).
static int code_alive(X86ShadowSpace *engine, uint64_t epoch, uintptr_t address) {
    long bank = bank_of(engine, address);
    return epoch > engine->reset_epoch && bank >= 0 && epoch > engine->bank_retired_epoch[bank];
}

// Whether `address` is in a bank being emptied.
static int in_retired(X86ShadowSpace *engine, uintptr_t address) {
    for (size_t i = 0; i < engine->bank_count; ++i)
        if (engine->bank_retired[i] && address - (uintptr_t)engine->banks[i] < X86_BANK_BYTES) return 1;
    return 0;
}

static size_t share_cells_used(X86ShadowSpace *engine, size_t bank);

// Points every cell that points to code `gone` names, of the banks it does not name (and of the
// shared banks too unless `private_only`), to its own bank's empty header: the cells of the bank's
// code spaces, and of a shared bank all the instance handed out, which this process's code may
// have written (a shared block's cell is the process's own, and may lead to its private code).
static void empty_cells_locked(X86ShadowSpace *engine, int (*gone)(X86ShadowSpace *engine, uintptr_t address),
                               int private_only) {
    for (size_t i = private_only || engine->share_x86.cells_out ? engine->share.count : 0; i < engine->bank_count; ++i) {
        unsigned char *bank = engine->banks[i];
        if (gone(engine, (uintptr_t)bank)) continue;
        uintptr_t empty = (uintptr_t)bank + X86_BANK_EMPTY_HEADER;
        size_t cells = i < engine->share.count ? share_cells_used(engine, i) : engine->spaces.banks[i].cells;
        // Of a shared bank, only the pages this process wrote: the others are the template's, empty.
        enum { PAGES = X86_SHARED_CELL_BYTES / X86_PAGE_SIZE };
        unsigned char written[PAGES];
        size_t pages = cells / X86_PAGE_SIZE;
        if (i < engine->share.count &&
            (pages > PAGES ||
             engine->share.banks->written_cells((uintptr_t)bank + X86_BANK_BYTES - cells, pages, written)))
            memset(written, 1, PAGES);
        for (size_t at = X86_BANK_BYTES - cells; at < X86_BANK_BYTES; at += 8) {
            size_t page = (at - (X86_BANK_BYTES - cells)) / X86_PAGE_SIZE;
            if (i < engine->share.count && !written[page]) {
                at += X86_PAGE_SIZE - 8;
                continue;
            }
            uintptr_t *cell = (uintptr_t *)(bank + at);
            if (gone(engine, __atomic_load_n(cell, __ATOMIC_RELAXED))) __atomic_store_n(cell, empty, __ATOMIC_RELEASE);
        }
    }
}

// Points every cell that points into a bank being emptied, of the banks that are not, to its own
// bank's empty header.
static void empty_retired_cells_locked(X86ShadowSpace *engine) { empty_cells_locked(engine, in_retired, 0); }

// Empties the lookup table's entries for blocks in a bank being emptied.
static void empty_retired_entries_locked(X86ShadowSpace *engine) {
    for (size_t b = 0; b < engine->bank_count; ++b) {
        if (!engine->bank_retired[b]) continue;
        // Entries are distances from the table (table_entry).
        uintptr_t from = (uintptr_t)engine->banks[b] - (uintptr_t)engine->table;
        for (size_t i = 0; i < X86_TABLE_SIZE * X86_TABLE_WAYS; ++i) {
            uintptr_t entry = __atomic_load_n(&engine->table_entries[i], __ATOMIC_RELAXED);
            if (entry && entry - from < X86_BANK_BYTES)
                __atomic_compare_exchange_n(&engine->table_entries[i], &entry, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
}

// Step 1, for the bank marked retired.
static void drop_retired_locked(X86ShadowSpace *engine) {
    // The code spaces cut from it are taken back (shadow_code_space_good).
    for (size_t i = 0; i < engine->bank_count; ++i)
        if (engine->bank_retired[i]) shadow_code_bank_retire(&engine->spaces, i);
    empty_retired_entries_locked(engine);
    for (X86Block *b = engine->all_blocks, *next; b; b = next) {
        next = b->next_all;
        if (in_retired(engine, b->shadow_pc)) forget_block(engine, b);
    }
    // Links into retired blocks were undone by forget_block above; links out of retired banks are forgotten.
    for (size_t i = 0; i < engine->bank_count; ++i) {
        if (!engine->bank_retired[i]) continue;
        while (engine->bank_out_patches[i]) {
            DirectPatch *p = engine->bank_out_patches[i];
            // remove_patch takes p off the head of its site's bank list: that bank is i.
            assert(p->site_bank == i && !p->s_prev);
            remove_patch(engine, p);
        }
    }
    empty_retired_cells_locked(engine);
}

// Sleeps a millisecond.
static void pause_unlocked(X86ShadowSpace *engine) {
    kernel_mutex_lock(&engine->pause_lock);
    kernel_cond_wait_ns(&engine->pause, &engine->pause_lock, 1000 * 1000);
    kernel_mutex_unlock(&engine->pause_lock);
}

// Returns once no thread runs code of `epoch` or of an epoch before; lets go of the locks meanwhile.
static void wait_for_threads_locked(X86ShadowSpace *engine, uint64_t epoch) {
    for (;;) {
        int waiting = 0;
        // After the table was emptied and `recycling` set: pairs with continue_unlocked's fence.
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (X86ThreadState *t = engine->threads; t; t = t->next_thread)
            if (__atomic_load_n(&t->running, __ATOMIC_RELAXED) && __atomic_load_n(&t->epoch, __ATOMIC_RELAXED) <= epoch) {
                waiting = 1;
                if (engine->host.kick) engine->host.kick(t);
            }
        if (!waiting) return;
        x86_shadow_unlock(engine);
        pause_unlocked(engine);
        x86_shadow_lock(engine);
    }
}

// Step 4: returns the bytes the retired banks free.
static size_t reuse_retired_locked(X86ShadowSpace *engine) {
    size_t freed = 0;
    // The records of the blocks that were in them (forget_block).
    for (X86Block **link = &engine->forgotten; *link;) {
        X86Block *b = *link;
        if (in_retired(engine, b->shadow_pc)) {
            *link = b->next_all;
            free_block(engine, b);
        } else {
            link = &b->next_all;
        }
    }
    for (size_t i = 0; i < engine->bank_count; ++i) {
        if (!engine->bank_retired[i]) continue;
        if (engine->host.refresh_code) engine->host.refresh_code(engine->banks[i], engine->bank_committed_low[i]);
        freed += engine->bank_filled[i] - X86_BANK_HEADER_BYTES;
        engine->bank_filled[i] = X86_BANK_HEADER_BYTES;
        shadow_code_bank_empty(&engine->spaces, i, X86_BANK_HEADER_BYTES);
        engine->bank_retired[i] = 0;
    }
    engine->stats.shadow_bytes_used -= freed;
    ++engine->stats.recycles;
    __atomic_store_n(&engine->recycling, 0, __ATOMIC_RELEASE);
    return freed;
}

// Every bank is full: empties the oldest for reuse, or waits for the thread that does so. Returns 1
// when there may be room now, 0 when there are no banks. Lets go of the locks meanwhile, so what
// the caller found out under them is to be found out again.
static int recycle_locked(X86ShadowSpace *engine) {
    if (engine->recycling) {
        while (engine->recycling) {
            x86_shadow_unlock(engine);
            pause_unlocked(engine);
            x86_shadow_lock(engine);
        }
        return 1;
    }
    long oldest = oldest_bank(&engine->spaces, engine->bank_retired, engine->share.count);
    if (oldest < 0) return 0;
    size_t freed = 0;
    engine->bank_retired[oldest] = 1;
    // Atomic stores: threads read these without the lock (continue_unlocked).
    __atomic_store_n(&engine->recycling, 1, __ATOMIC_RELAXED);
    uint64_t epoch = engine->epoch;
    __atomic_store_n(&engine->epoch, epoch + 1, __ATOMIC_RELEASE);
    // Threads that enter translated code in epoch + 1 may still reach the bank's blocks (a stale
    // table entry or cell, below): code run in either epoch may be the bank's old code.
    engine->bank_retired_epoch[oldest] = epoch + 1;
    drop_retired_locked(engine);
    wait_for_threads_locked(engine, epoch);
    // A thread that found a retired block in its bucket before it was forgotten may have put it
    // back into the table (continue_unlocked), as one may have into a cell.
    empty_retired_entries_locked(engine);
    empty_retired_cells_locked(engine);
    __atomic_store_n(&engine->epoch, epoch + 2, __ATOMIC_RELEASE);
    wait_for_threads_locked(engine, epoch + 1);
    freed = reuse_retired_locked(engine);
    if (engine->host.trace)
        fprintf(stderr, "vmia-x86-shadow: bank %ld emptied for reuse (%zu bytes)\n", oldest, freed);
    return 1;
}

// ---- Shared translations (refactor/27-shared-translations.md) ---------------------------------------
//
// Code that is the same in every process of the instance that maps it is translated once for all
// of them, into the shared banks (x86_64.h, X86SharedBanks), and the instance's index says where
// each of its blocks is (share.h). A process that misses a block looks there before it
// translates it, and takes the block from there when another process translated it already (it
// adopts it); one that translates such a block puts it there.
//
// What is the same everywhere. A block is shared only when all of its bytes lie in a region
// (share.h): code mapped from a program image (core/task/image.h), or privately from a file
// that was settled as it was mapped (x86_shadow_mapped_file); executable, not writable, and
// unchanged since it was mapped. The process records such code as it is mapped (share.h,
// ShadowShareRecord), the program's images once the loader laid them out (shadow_share_target), and
// forgets every part that any change of memory touches (share_changed_locked) until something is
// mapped there anew: that is the engine's taint of a page. A process joins a region whole, the first
// time it looks one of its blocks up (shadow_share_target): from then on any of the region's blocks may run in it,
// whoever translated them. Everything else the process translates for itself, as it does checked,
// transient and single-step blocks, 32-bit code, and all of its code once it left sharing.
//
// What is written into shared code. Translated code changes after it is published (links, inline
// sites), and what changes in shared code changes for every process. So a branch of a shared block
// is linked only to a shared block of the same region (share_link_locked, learn_site): the target
// is then the same translation at the same address in every process that runs the branch. A
// direct branch to another region or to a block the process keeps to itself is not linked, and the
// process asks the engine no more for it (share_quiet). An inline site whose first target is in
// another region (a call through the PLT, for one) compares no more, for every process, as a site
// of many targets does: the miss counts and skipped compares are heuristics, which any process may
// write; the site then goes to its cell. One whose first target is the process's own code is left
// alone, and asks this process's engine no more, so that one process does not turn a site off for
// all. A shared block's key is never emptied: a process that may not run its shared blocks any more
// leaves sharing whole ("Leaving", below). Each write is one aligned store, as every write to code
// that runs is, under the instance's lock word, which the engine only tries (it holds its own lock
// already; a site that finds it taken asks again later).
//
// Where the code goes. A thread translates shared code into a shared code space of its own
// (X86ThreadState.shared_space), cut from what the instance hands out (share_reserve_locked), and
// publishes the block once its code is in place; when another process published the same block
// meanwhile, the thread adopts that one and its own translation goes. What is handed out stays
// used for as long as the instance lives: what a thread does not fill is lost with its thread, its
// program or the process's sharing, which costs address space only (a page of the banks takes memory
// once written). The cells of a shared block are each process's own, at the same address in all of
// them: the instance's template holds every one empty (X86SharedBanks.cells_template), whole pages,
// filled as they are handed out, so that a process finds them so wherever another's link leads it.

static int rel32_to(uintptr_t field, uintptr_t target, int32_t *orig_rel32, int32_t *rel32);

static int in_shared(X86ShadowSpace *engine, uintptr_t address) { return shadow_share_holds(&engine->share, address); }

// What the header of the block whose entry is at `pc` holds as its entry's address (shadow_abi.h):
// pc, or for code of a shared bank, which is translated for the instance's address of the bank, that
// address's (block_request), which is pc but in a view.
static uintptr_t header_entry(X86ShadowSpace *engine, uintptr_t pc) {
    return in_shared(engine, pc) ? pc + engine->share.shift : pc;
}

static size_t share_cells_used(X86ShadowSpace *engine, size_t bank) {
    return __atomic_load_n(&engine->share.area->banks[bank].cells, __ATOMIC_RELAXED);
}

void x86_shadow_mapped_images(X86ShadowSpace *engine, uint64_t start, uint64_t size) {
    if (!engine->share.count || !size || start + size < start) return;
    shadow_code_bloom_mark_range(&engine->code_bloom, start, size);
    lock_engine(engine);
    shadow_share_mapped_images(&engine->share, engine->host.memory, start, size);
    kernel_mutex_unlock(&engine->lock);
}

void x86_shadow_mapped_file(X86ShadowSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                            const X86FileIdentity *file) {
    if (!engine->share.count || !size || start + size < start) return;
    shadow_code_bloom_mark_range(&engine->code_bloom, start, size);
    lock_engine(engine);
    shadow_share_mapped_file(&engine->share, start, size, offset, file);
    kernel_mutex_unlock(&engine->lock);
}

// What the translator's code depends on but a block's bytes and address (share.h), as this
// process's engine translates now.
static void share_fingerprint_set(X86ShadowSpace *engine) {
    ShadowShareFingerprint *f = &engine->share.fingerprint;
    X86ShareEngine own;
    memset(f, 0, sizeof(*f));
    memset(&own, 0, sizeof(own));
    f->format = SHADOW_SHARE_FORMAT;
    f->translator_id = SHADOW_SHARE_X86_64;
    f->version = X86_SHARE_VERSION;
    // As block_request makes them for shared code, which is immutable.
    own.immutable = !engine->host.refresh_code;
    own.frames_on_stack = engine->host.frames_on_stack != 0;
    own.vendor_amd = guest_cpu_vendor(&engine->host.policy.cpu) == GUEST_CPU_VENDOR_AMD;
    own.emulate_xsave = engine->emulate_xsave != 0;
    own.divert = !engine->host.refresh_code && engine->host.pause_thread;
    own.poll_safe_points = engine->host.poll_safe_points && !own.divert;
    own.table_hash = (uint8_t)x86_table_hash;
    own.table_size = X86_TABLE_SIZE;
    own.counting = X86_SHADOW_COUNTERS;
#if X86_SHADOW_COUNTERS
    own.counts = (uintptr_t)x86_64_site_counts;
#endif
    memcpy(own.actions, engine->host.policy.actions, sizeof(own.actions));
    own.window_slot = engine->host.window_slot;
    memcpy(f->engine, &own, sizeof(own));
    f->isa = engine->host.policy.isa;
    f->window = (uint8_t)window_mode(engine);
    f->window_shift = f->window ? (uint8_t)engine->host.window.shift : 0;
    f->position_independent = f->window != X86_WINDOW_NONE;
    engine->share.fingerprint_number = 0;
    engine->share.fingerprint_refused = 0;
}

// The shared banks become the first banks again, which take only shared code: their code spaces are
// cut by the instance (share_reserve_locked), never from engine->spaces, where they are full.
static void share_add_banks(X86ShadowSpace *engine) {
    for (size_t i = 0; i < engine->share.count; ++i) {
        long index = shadow_code_bank_add(&engine->spaces, (uintptr_t)engine->banks[i], X86_BANK_BYTES,
                                          X86_SHARED_HEADER_BYTES, NULL);
        // The first records are free (code_space.h): the shared banks take the first indexes.
        if (index == (long)i) engine->spaces.banks[i].used = X86_BANK_BYTES;
    }
}

// The shared banks, at x86_shadow_init: the instance's index takes this process's banks (every
// process of the instance has the same: the host made them before its first fork), and each bank's
// header is committed and written for this process. Without them, the process shares nothing.
static void share_start(X86ShadowSpace *engine) {
    const X86SharedBanks *banks = engine->host.shared;
    engine->share.metadata_bytes = &engine->stats.metadata_bytes;
    // A view of the banks elsewhere runs only position-independent code, which the engine makes in a
    // guest window (share_fingerprint_set).
    if (shadow_share_attach_banks(&engine->share, banks, window_mode(engine) != X86_WINDOW_NONE)) return;
    uintptr_t base = engine->share.base;
    for (size_t i = 0; i < banks->count; ++i) {
        unsigned char *bank = (unsigned char *)(base + i * X86_BANK_BYTES);
        if (engine->host.commit_code(bank, X86_SHARED_HEADER_BYTES, 0)) return;
        engine->banks[i] = bank;
    }
    engine->share.count = banks->count;
    share_add_banks(engine);
    for (size_t i = 0; i < banks->count; ++i) {
        write_header(engine, engine->banks[i]);
        if (engine->host.name_code)
            engine->host.name_code((uintptr_t)engine->banks[i], X86_BANK_HEADER_BYTES, "shadow.bank.0");
    }
    // Published after the banks: x86_shadow_steer reads them without the lock.
    __atomic_store_n(&engine->bank_count, banks->count, __ATOMIC_RELEASE);
    share_fingerprint_set(engine);
    engine->share.scan_images = 1;
}

// A new program (reset_all_locked): the process shares again, from its first block on; the shared
// banks' headers are written for it and their cells are empty.
static void share_reset_locked(X86ShadowSpace *engine) {
    if (!engine->share.count) return;
    share_add_banks(engine);
    int reset = 1;
    for (size_t i = 0; i < engine->share.count; ++i) {
        write_header(engine, engine->banks[i]);
        reset &= !engine->share.banks->reset_cells((uintptr_t)engine->banks[i] + X86_BANK_BYTES - X86_SHARED_CELL_BYTES,
                                                   X86_SHARED_CELL_BYTES);
    }
    // Cells it could not reset, now or before: the new program does not share.
    engine->share_x86.cells_out = !reset;
    engine->share.out = !reset;
    if (!reset && engine->host.trace)
        fprintf(stderr, "vmia-x86-shadow: the shared banks' cells cannot be reset: the process does not share\n");
    shadow_share_reset(&engine->share);
    share_quiet_clear(engine);
}

static void share_prefill_entry_locked(void *context, uint32_t region, const ShadowShareHit *hit) {
    (void)region;
    X86ShadowSpace *engine = context;
    publish_table_slot(engine, hit->rip, hit->code + X86_BLOCK_HEADER_BYTES);
    ++engine->stats.shared_adopted;
}

static int share_target_locked(X86ShadowSpace *engine, X86ThreadState *state, uint64_t guest_rip,
                               ShareTarget *target) {
    if (state->private_rip == guest_rip) {
        state->private_rip = 0;
        return 0;
    }
    if (!engine->share.count || engine->share.out || engine->share_x86.leaving || x86_rip_compat(guest_rip) ||
        state->single_rip == guest_rip)
        return 0;
    *target = (ShareTarget){0};
    if (!shadow_share_target(&engine->share, engine->host.memory, engine->last_region, guest_rip, &target->region,
                             &target->end))
        return 0;
    shadow_share_prefill_region(&engine->share, guest_rip, share_prefill_entry_locked, engine);
    return 1;
}

// Keeps the shared block of `target` at guest_rip that `hit` found. NULL without memory.
static X86Block *share_keep_locked(X86ShadowSpace *engine, uint64_t guest_rip, const ShareTarget *target,
                                   const ShadowShareHit *hit) {
    X86Block *b = record_block(engine, guest_rip, hit->entry->guest_bytes, hit->code + X86_BLOCK_HEADER_BYTES,
                               hit->entry->code_bytes, 1, 0);
    if (b) {
        b->shared = 1;
        b->region = target->region;
    }
    return b;
}

static X86Block *share_adopt_locked(X86ShadowSpace *engine, uint64_t guest_rip, ShareTarget *target) {
    ShadowShareHit hit;
    if (!shadow_share_adopt(&engine->share, target->region, guest_rip, &target->head, &hit) ||
        hit.entry->guest_bytes > target->end - guest_rip)
        return NULL;
    X86Block *b = share_keep_locked(engine, guest_rip, target, &hit);
    if (b) ++engine->stats.shared_adopted;
    return b;
}

// How the engine lays out a shared bank (share.h).
static const ShadowShareLayout share_layout = {
    .code_end = X86_SHARED_CODE_END, .cell_bytes = X86_SHARED_CELL_BYTES, .max_code_bytes = X86_MAX_BLOCK_BYTES,
};

static int share_reserve_locked(X86ShadowSpace *engine, X86CodeSpace *space) {
    if (shadow_code_space_fits(&engine->spaces, space, X86_MIN_CODE_BYTES, X86_SPACE_MIN_CELLS)) return 0;
    *space = (X86CodeSpace){0};
    ShadowShareArea *area = engine->share.area;
    engine->share.banks->lock();
    for (size_t i = 0; i < engine->share.count && !space->serial; ++i) {
        size_t code, cells;
        if (!shadow_share_room(area, (uint32_t)i, &share_layout, X86_SPACE_CODE, X86_SHARED_SPACE_CELLS, &code, &cells))
            continue;
        uintptr_t bank = (uintptr_t)engine->banks[i], top = bank + X86_BANK_BYTES - cells;
        uintptr_t bottom = top - X86_SHARED_SPACE_CELLS;
        // The page of the space's cells holds empty cells in the template before any block has a cell
        // there.
        unsigned char *template = engine->share.banks->cells_template(bottom, X86_SHARED_SPACE_CELLS);
        if (!template) break; // the host has no memory for it: as full
        // The instance's empty header, which every process has there, whatever its view.
        const uintptr_t empty = bank + engine->share.shift + X86_BANK_EMPTY_HEADER;
        for (size_t at = 0; at < X86_SHARED_SPACE_CELLS; at += sizeof(empty)) memcpy(template + at, &empty, sizeof(empty));
        shadow_share_hand_out(area, (uint32_t)i, code + X86_SPACE_CODE, cells + X86_SHARED_SPACE_CELLS);
        *space = (X86CodeSpace){.code = bank + code, .code_end = bank + code + X86_SPACE_CODE, .cells = top,
                                .cells_end = bottom, .serial = engine->spaces.banks[i].serial, .bank = i};
    }
    if (!space->serial) shadow_share_set_full(area);
    engine->share.banks->unlock();
    // A host that cannot take the space's pages in has no memory for more shared code: as full.
    if (space->serial && engine->share.banks->prepare_code(space->code, space->code_end - space->code)) {
        *space = (X86CodeSpace){0};
        shadow_share_set_full(area);
    }
    return !space->serial;
}

// What share_publish_locked writes before the entry is published: the block's code.
typedef struct {
    X86ShadowSpace *engine;
    uintptr_t code;
    const X86TranslateResult *res;
} SharePlace;

static void share_place(void *context) {
    const SharePlace *place = context;
    memcpy(writable(place->engine, (unsigned char *)place->code, place->res->code_bytes), place->res->code,
           place->res->code_bytes);
}

static X86Block *share_publish_locked(X86ShadowSpace *engine, X86CodeSpace *space, uint64_t guest_rip,
                                      const ShareTarget *target, const X86TranslateResult *res, int *full) {
    uintptr_t base = engine->share.base, code = space->code;
    ShadowShareEntry entry = {
        .region = target->region & 0xffffff, .fingerprint = engine->share.fingerprint_number & 0xff,
        .code = (uint32_t)(code - base), .code_bytes = (uint16_t)res->code_bytes,
        .guest_bytes = (uint16_t)res->guest_bytes,
    };
    SharePlace place = {.engine = engine, .code = code, .res = res};
    const ShadowShareEntry *found =
        shadow_share_publish_entry(&engine->share, guest_rip, &entry, target->head, share_place, &place);
    *full = !found;
    if (!found) return NULL;
    int own = found->code == entry.code;
    if (own) {
        shadow_code_space_fill(space, (res->code_bytes + 15u) & ~(size_t)15u, 8 * res->cell_count);
        ++engine->stats.blocks_translated;
        ++engine->stats.shared_published;
        if (engine->host.name_code) name_block(engine, code, guest_rip, res);
    }
    ShadowShareHit hit = {.entry = found, .code = base + found->code};
    X86Block *b = share_keep_locked(engine, guest_rip, target, &hit);
    if (b && !own) ++engine->stats.shared_adopted;
    return b;
}

// The region of the shared block whose code holds `site`: this process's record of the block, or
// the index's (a link another process wrote may have led the thread into a block this one never
// looked up). 0 when there is none. The block's code is [*code, *code + *bytes).
static uint32_t share_site_region(X86ShadowSpace *engine, uintptr_t site, uintptr_t *code, size_t *bytes) {
    const X86Block *b = indexed_block_at(engine, site, 0);
    if (b) {
        *code = b->shadow_pc - X86_BLOCK_HEADER_BYTES;
        *bytes = b->code_bytes;
        return b->shared ? b->region : 0;
    }
    ShadowShareHit hit;
    if (!shadow_share_locate(&engine->share, site, X86_MAX_BLOCK_BYTES, &hit)) return 0;
    *code = hit.code;
    *bytes = hit.entry->code_bytes;
    return hit.entry->region;
}

// Whether guest_rip is code of region `region` as this process has it.
static int share_in_region(X86ShadowSpace *engine, uint64_t guest_rip, uint32_t region) {
    return shadow_share_in_region(&engine->share, guest_rip, region);
}

// Sites of shared code this process asks the engine nothing more for: a direct branch it may not
// link, an inline site whose first target is its own code. Their translations go on to the lookup,
// but to link them would be wrong for other processes, and so would be to stop them comparing. A
// table read without the lock: a slot holds one site, and a site that lost its slot to another
// asks again.
static size_t quiet_slot(uintptr_t site) {
    _Static_assert((X86_SHARE_QUIET_SLOTS & (X86_SHARE_QUIET_SLOTS - 1)) == 0, "a power of two");
    return (size_t)((site * UINT64_C(0x9e3779b97f4a7c15)) >> 40) & (X86_SHARE_QUIET_SLOTS - 1);
}

static int share_quiet(X86ShadowSpace *engine, uintptr_t site) {
    return in_shared(engine, site) &&
           __atomic_load_n(&engine->share_x86.quiet[quiet_slot(site)], __ATOMIC_RELAXED) == site;
}

static void share_quiet_add(X86ShadowSpace *engine, uintptr_t site) {
    __atomic_store_n(&engine->share_x86.quiet[quiet_slot(site)], site, __ATOMIC_RELAXED);
}

// Takes the instance's lock word, when it is free, to change shared code [code, code + bytes), which
// is then the instance's own (ShadowSharedBanks.own_code). 0 when the change is not to be made.
static int share_begin_change(X86ShadowSpace *engine, uintptr_t site, uintptr_t code, size_t bytes) {
    const X86SharedBanks *banks = engine->share.banks;
    if (!banks->try_lock()) return 0;
    if (!banks->own_code || !banks->own_code(code, bytes)) return 1;
    banks->unlock();
    share_quiet_add(engine, site);
    return 0;
}

static void share_quiet_clear(X86ShadowSpace *engine) {
    for (size_t i = 0; i < X86_SHARE_QUIET_SLOTS; ++i)
        __atomic_store_n(&engine->share_x86.quiet[i], 0, __ATOMIC_RELAXED);
}

// A block of a shared bank that this process keeps no record of, for block_holding_locked: the
// index's, which find_instruction translates again from the guest's bytes (its region's, which the
// process joined: a link within the region led the thread there). NULL when there is none, and once
// the process left sharing: its regions may have changed since, and the bytes with them (the blocks
// it kept records of keep theirs, share_leave_locked).
static const X86Block *share_block_at_locked(X86ShadowSpace *engine, uintptr_t pc) {
    // While the process leaves, its threads may still be in such blocks (share_leave_locked), and
    // their bytes are still the blocks': a change of memory that makes it leave is made once it is
    // done (the memory locked for writing meanwhile), and leaving because the instance is full
    // changes nothing.
    if (!in_shared(engine, pc) || (engine->share.out && !engine->share_x86.leaving)) return NULL;
    ShadowShareHit hit;
    if (!shadow_share_locate(&engine->share, pc, X86_MAX_BLOCK_BYTES, &hit)) return NULL;
    size_t avail;
    unsigned permissions;
    uint64_t rip = shadow_share_rip(engine->share.area, hit.entry);
    if (!exec_region(engine, rip, &avail, &permissions) || avail < hit.entry->guest_bytes) return NULL;
    engine->share_x86.found = (X86Block){
        .guest_rip = rip, .guest_bytes = hit.entry->guest_bytes,
        .shadow_pc = hit.code + X86_BLOCK_HEADER_BYTES,
        .code_bytes = hit.entry->code_bytes,
        .immutable = 1, .shared = 1, .region = hit.entry->region,
    };
    ++engine->stats.shared_located;
    return &engine->share_x86.found;
}

// ---- Leaving ----------------------------------------------------------------------------------------
//
// A link in shared code cannot be undone for one process, so a process that may no longer run some
// shared block (a change of its memory touched a region it joined) runs none any more
// (refactor/27-shared-translations.md, section 5, as section 9 amends it):
//
// 1. It looks nothing up in the index and translates nothing into the shared banks any more: the
//    threads' shared code spaces are taken back (a translation into one is made again, privately).
// 2. Every way into shared code goes: its records of shared blocks leave the block buckets and the
//    list of blocks (no lookup finds them), the lookup table's entries and the cells that lead
//    there are emptied, and the links from its own code into shared blocks are undone. Its links in
//    shared code are other processes' too: they stay, and so does what the process learned there.
// 3. Its threads leave shared code. Each round empties the table and the cells again, advances the
//    epoch and waits until no thread runs code of the one before, kicking those that do
//    (wait_for_threads_locked, as recycle_locked does): a thread of that epoch may have found a
//    shared block in a bucket before step 2 and put it back into the table, one of the next round's
//    may have found that in the table and put it into a cell, and one of the round after may have
//    loaded such a cell and run the block. Shared blocks keep their keys, so it takes a round for
//    each.
// 4. Its records of shared blocks go, once no thread can be reading one, and the shared cells it
//    wrote are given back. Those of blocks with bytes in the change that made the process leave stay
//    as forgotten blocks do (forget_block), with a copy of their bytes as they were, until the next
//    program: a thread that faulted in one before it left and has yet to say where
//    (find_instruction, which waits for the memory the change holds) finds the instruction in the
//    bytes the code was made from.
//
// From then on the process translates its code for itself, until its next program; other processes
// are not affected. A change of memory leaves with the memory locked for writing, so no thread
// translates meanwhile.

static void share_empty_ways_locked(X86ShadowSpace *engine) {
    uintptr_t from = engine->share.base - (uintptr_t)engine->table;
    for (size_t i = 0; i < X86_TABLE_SIZE * X86_TABLE_WAYS; ++i) {
        uintptr_t entry = __atomic_load_n(&engine->table_entries[i], __ATOMIC_RELAXED);
        if (entry && entry - from < engine->share.count * X86_BANK_BYTES)
            __atomic_compare_exchange_n(&engine->table_entries[i], &entry, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    empty_cells_locked(engine, in_shared, 1);
}

// [start, end): what changed (none for a process that leaves because the instance is full).
static void share_leave_locked(X86ShadowSpace *engine, uint64_t start, uint64_t end) {
    if (engine->share.out) return; // another thread of the process leaves already
    engine->share.out = 1;
    ++engine->stats.shared_exits;
    if (engine->host.trace) fprintf(stderr, "vmia-x86-shadow: the process leaves shared code\n");
    for (size_t i = 0; i < engine->share.count; ++i) shadow_code_bank_retire(&engine->spaces, i);
    X86Block *leaving = NULL;
    for (X86Block *b = engine->all_blocks, *next; b; b = next) {
        next = b->next_all;
        if (!b->shared) continue;
        unpatch_block(engine, b);
        X86Block **slot = &engine->buckets[block_bucket(engine, b->guest_rip)];
        while (*slot != b) slot = &(*slot)->next_bucket;
        __atomic_store_n(slot, b->next_bucket, __ATOMIC_RELEASE); // find_block_unlocked
        --engine->bucketed;
        if (b->prev_all) b->prev_all->next_all = b->next_all;
        else engine->all_blocks = b->next_all;
        if (b->next_all) b->next_all->prev_all = b->prev_all;
        if (block_start(b) < end && block_start(b) + b->guest_bytes > start &&
            (b->source = malloc(b->guest_bytes))) {
            // Its bytes as they are now, which the change is yet to make (step 4).
            guest_memory_read(engine->host.memory, block_start(b), b->source, b->guest_bytes);
            b->forgotten = 1;
            b->next_all = engine->forgotten;
            engine->forgotten = b;
        } else {
            b->next_all = leaving;
            leaving = b;
        }
    }
    shadow_share_records_clear(&engine->share);
    share_quiet_clear(engine);
    engine->share_x86.leaving = 1;
    for (int round = 0; round < 3; ++round) {
        share_empty_ways_locked(engine);
        uint64_t epoch = engine->epoch;
        __atomic_store_n(&engine->epoch, epoch + 1, __ATOMIC_RELEASE);
        wait_for_threads_locked(engine, epoch);
    }
    engine->share_x86.leaving = 0;
    free_blocks(engine, &leaving);
    // Only to give back the pages the process wrote: one that cannot keeps them, or has no cells
    // there any more (the engine touches them no more), until its next program resets them.
    for (size_t i = 0; i < engine->share.count && !engine->share_x86.cells_out; ++i)
        engine->share_x86.cells_out =
            engine->share.banks->reset_cells((uintptr_t)engine->banks[i] + X86_BANK_BYTES - X86_SHARED_CELL_BYTES,
                                             X86_SHARED_CELL_BYTES) != 0;
}

static void share_quit_locked(X86ShadowSpace *engine) {
    if (engine->share.out) return;
    shadow_share_set_full(engine->share.area);
    if (!engine->stats.shared_full && engine->host.trace)
        fprintf(stderr, "vmia-x86-shadow: the instance's shared banks are full: the process translates for "
                        "itself from now on\n");
    engine->stats.shared_full = 1;
    // A branch of its shared code to code it can no longer share could not be linked, and would go
    // to the engine every time: the process leaves sharing, and so links all of its code again.
    share_leave_locked(engine, 0, 0);
}

static int region_in_list(uint32_t region, const uint32_t *list, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (list[i] == region) return 1;
    return 0;
}

// Evicts only the joined shared regions in `regions[0..count-1]` without kicking the process out
// of sharing for all other regions. Safe because shared direct branches only link within the same
// region (share_link_locked), and share_empty_ways_locked clears all shared table entries and cells.
static void share_evict_regions_locked(X86ShadowSpace *engine, const uint32_t *regions, size_t count,
                                       uint64_t start, uint64_t end) {
    X86Block *leaving = NULL;
    for (X86Block *b = engine->all_blocks, *next; b; b = next) {
        next = b->next_all;
        if (!b->shared || !region_in_list(b->region, regions, count)) continue;
        unpatch_block(engine, b);
        X86Block **slot = &engine->buckets[block_bucket(engine, b->guest_rip)];
        while (*slot != b) slot = &(*slot)->next_bucket;
        __atomic_store_n(slot, b->next_bucket, __ATOMIC_RELEASE); // find_block_unlocked
        --engine->bucketed;
        if (b->prev_all) b->prev_all->next_all = b->next_all;
        else engine->all_blocks = b->next_all;
        if (b->next_all) b->next_all->prev_all = b->prev_all;
        if (block_start(b) < end && block_start(b) + b->guest_bytes > start &&
            (b->source = malloc(b->guest_bytes))) {
            guest_memory_read(engine->host.memory, block_start(b), b->source, b->guest_bytes);
            b->forgotten = 1;
            b->next_all = engine->forgotten;
            engine->forgotten = b;
        } else {
            b->next_all = leaving;
            leaving = b;
        }
    }
    share_quiet_clear(engine);
    engine->share_x86.leaving = 1;
    for (int round = 0; round < 3; ++round) {
        share_empty_ways_locked(engine);
        uint64_t epoch = engine->epoch;
        __atomic_store_n(&engine->epoch, epoch + 1, __ATOMIC_RELEASE);
        wait_for_threads_locked(engine, epoch);
    }
    engine->share_x86.leaving = 0;
    free_blocks(engine, &leaving);
}

// Guest memory [start, start + size) changes: what the records hold there goes, and any joined
// regions overlapping the range are evicted while keeping all other shared regions active.
static void share_changed_locked(X86ShadowSpace *engine, uint64_t start, uint64_t size) {
    if (engine->share.out) return;
    uint32_t evicted[64];
    size_t count = shadow_share_evict_joined(&engine->share, start, size, evicted, 64);
    if (!count) return;
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    __atomic_store_n(&engine->share_x86.leaving_with_memory, 1, __ATOMIC_SEQ_CST);
    if (count > 64) share_leave_locked(engine, start, end);
    else share_evict_regions_locked(engine, evicted, count, start, end);
    __atomic_store_n(&engine->share_x86.leaving_with_memory, 0, __ATOMIC_SEQ_CST);
}

// Links the direct branch of shared code whose rel32 is at patch_site to block b when b is a shared
// block of the branch's region: then b is the same translation at the same address in every process
// that runs the branch. Otherwise this process asks no more (share_quiet).
static void share_link_locked(X86ShadowSpace *engine, uintptr_t patch_site, const X86Block *b) {
    uintptr_t code;
    size_t bytes;
    uint32_t region = share_site_region(engine, patch_site, &code, &bytes);
    if (!region || !b->shared || b->region != region) {
        share_quiet_add(engine, patch_site);
        return;
    }
    if (!share_begin_change(engine, patch_site, code, bytes)) return;
    int32_t orig_rel, new_rel;
    if (rel32_to(patch_site, b->shadow_pc, &orig_rel, &new_rel)) {
        set_code32(engine, patch_site, new_rel);
        ++engine->stats.direct_patches;
    }
    engine->share.banks->unlock();
}

// A fork child in another engine of the host process (x86_64.h, x86_shadow_fork_space). Its memory is
// the parent's as it is now, so what the parent recorded of it holds for the child: the regions it
// may share (joined or refused as they were) and whether its images are yet to be recorded. The
// blocks are the index's, which the child adopts as it looks each up (share_adopt_locked): the
// parent's shared blocks are those, the same code at the same offset of the child's view of the
// banks. To record them all here instead costs more than the child saves: about 450 ns each, 0.7 ms
// for the 1,600 of a busybox shell, of which a subshell runs a few hundred before it exits or execs.
// A parent that no longer shares may have changed code of its images, which the child's memory has
// as it changed it, and nothing in the region table says so: the child, which would scan its images
// anew, shares nothing until its next program. The engines' locks: the parent's, then the child's,
// which no thread of the child can want yet.
// Copies `parent`'s LDT into `child`'s (Linux's ldt_dup_context), under both locks.
static void copy_ldt_locked(X86ShadowSpace *child, const X86ShadowSpace *parent) {
    if (!parent->ldt) return;
    if (!child->ldt) child->ldt = calloc(X86_LDT_ENTRIES, sizeof(uint64_t));
    if (!child->ldt) return; // as a fork child's LDT when Linux cannot allocate it: none
    memcpy(child->ldt, parent->ldt, X86_LDT_ENTRIES * sizeof(uint64_t));
    child->ldt_entries = parent->ldt_entries;
}

void x86_shadow_fork_space(X86ShadowSpace *child, X86ShadowSpace *parent) {
    if (child == parent) return;
    lock_engine(parent);
    lock_engine(child);
    // Its counts are its parent's until the fork, as a host fork's child's are.
    set_counts(child, &parent->stats);
    copy_ldt_locked(child, parent);
    if (!child->share.count) {
        kernel_mutex_unlock(&child->lock);
        kernel_mutex_unlock(&parent->lock);
        return;
    }
    shadow_share_fork(&child->share, &parent->share);
    shadow_code_bloom_copy(&child->code_bloom, &parent->code_bloom);
    kernel_mutex_unlock(&child->lock);
    kernel_mutex_unlock(&parent->lock);
}

// The block at guest_rip, translated if needed, for `state`. A guest fault when guest_rip is not
// executable. NULL, with the locks let go, to look again (translate_locked).
enum {
    LINUX_SIGILL = 4,
    LINUX_SIGTRAP = 5,
    LINUX_TRAP_TRACE = 2,
    LINUX_SIGBUS = 7,
    LINUX_SIGFPE = 8,
    LINUX_SIGSEGV = 11,
    LINUX_ILL_ILLOPN = 2,
    LINUX_FPE_INTDIV = 1,
    LINUX_FPE_INTOVF = 2,
    LINUX_FPE_FLTDIV = 3,
    LINUX_FPE_FLTOVF = 4,
    LINUX_FPE_FLTUND = 5,
    LINUX_FPE_FLTRES = 6,
    LINUX_FPE_FLTINV = 7,
    LINUX_SEGV_MAPERR = 1,
    LINUX_SEGV_ACCERR = 2,
    LINUX_BUS_ADRALN = 1,
    LINUX_BUS_ADRERR = 2,
};

// Whether guest memory at `address` is mapped at all.
static int guest_mapped(X86ShadowSpace *engine, uint64_t address) {
    return guest_region_find(engine->host.memory, address) != NULL;
}

// Hands a synchronous signal of the guest instruction at state->saved_rip, whose registers the
// state holds, to the host, which enters the guest's handler or ends the process.
static void raise_guest_signal(X86ShadowSpace *engine, X86ThreadState *state, X86ShadowSignal signal) {
    signal.precise = 1;
    x86_shadow_guest_fip(state); // as the signal frame shows it
    if (gdb_rsp_active() &&
        (signal.signal == LINUX_SIGSEGV || signal.signal == LINUX_SIGILL ||
         signal.signal == LINUX_SIGTRAP || signal.signal == LINUX_SIGFPE || signal.signal == LINUX_SIGBUS)) {
        x86_gdb_stop(engine, state, signal.signal, 0);
    }
    engine->host.safe_point(state, &signal);
}

void x86_shadow_raise(X86ThreadState *state, X86ShadowSignal signal) {
    X86ShadowSpace *engine = state->engine;
    if (!engine->host.safe_point)
        guest_fault(engine, state->saved_rip, signal.signal == LINUX_SIGILL ? X86_SHADOW_FAULT_ILLEGAL : X86_SHADOW_FAULT_SEGV);
    raise_guest_signal(engine, state, signal);
}


static int add_patch(X86ShadowSpace *engine, uintptr_t patch_site, int32_t orig_rel32, X86Block *target) {
    size_t site_bank = find_site_bank(engine, patch_site);
    if (site_bank >= engine->bank_count) return -1;
    DirectPatch *p = pool_alloc(engine, &engine->patch_pool, sizeof(*p));
    if (!p) return -1;
    p->patch_site = patch_site;
    p->orig_rel32 = orig_rel32;
    p->site_bank = (uint16_t)site_bank;
    p->s_prev = NULL;
    p->s_next = engine->bank_out_patches[site_bank];
    if (engine->bank_out_patches[site_bank]) engine->bank_out_patches[site_bank]->s_prev = p;
    engine->bank_out_patches[site_bank] = p;
    p->target = target;
    p->t_prev = NULL;
    p->t_next = target->in_patches;
    if (target->in_patches) target->in_patches->t_prev = p;
    target->in_patches = p;
    return 0;
}

// The rel32 at `field` of a `jmp rel32` or `jcc rel32` that points it to `target`, and the one it
// has now: 1 when they differ and the branch reaches, 0 when it is not to be patched. Only a rel32
// at a 4-byte boundary is (set_code32): the translator aligns those of the exits it lets the
// engine link. XBEGIN's, whose opcode is neither, never is.
static int rel32_to(uintptr_t field, uintptr_t target, int32_t *orig_rel32, int32_t *rel32) {
    const unsigned char *op = (const unsigned char *)field;
    int64_t delta = (int64_t)target - (int64_t)(field + 4);
    int branch = op[-1] == 0xe9u || (op[-2] == 0x0fu && (op[-1] & 0xf0u) == 0x80u);
    if (delta < INT32_MIN || delta > INT32_MAX || !branch || field % 4) return 0;
    memcpy(orig_rel32, op, 4);
    *rel32 = (int32_t)delta;
    return *orig_rel32 != *rel32;
}

// Points the branch whose rel32 is at patch_site to block b, remembering how to undo it. A branch of
// shared code is linked only within its region, and never undone (share_link_locked).
static void link_block(X86ShadowSpace *engine, uintptr_t patch_site, X86Block *b) {
    if (b->forgotten || b->transient) return;
    if (__atomic_load_n(&engine->diverting, __ATOMIC_SEQ_CST)) return; // x86_shadow_divert_threads
    if (in_shared(engine, patch_site)) {
        share_link_locked(engine, patch_site, b);
        return;
    }
    int32_t orig_rel, new_rel;
    if (!rel32_to(patch_site, b->shadow_pc, &orig_rel, &new_rel) ||
        add_patch(engine, patch_site, orig_rel, b))
        return;
    set_code32(engine, patch_site, new_rel);
    ++engine->stats.direct_patches;
}

// The site whose jumps A and B are at learn_jump and link_jump compares no more: it goes to the
// lookup for every target (shadow_emit.c, emit_inline_compare).
static void skip_compare(X86ShadowSpace *engine, uintptr_t learn_jump, uintptr_t link_jump) {
    uintptr_t word;
    int32_t value;
    if (x86_64_inline_skip(learn_jump, link_jump, &word, &value)) {
        set_code32(engine, word, value);
        ++engine->stats.inline_skips;
    }
    set_rel32(engine, learn_jump, (int32_t)(link_jump - learn_jump));
}

// An inline target site (shadow_emit.c, emit_inline_compare) took the guest RIP of block b
// (NULL: none to keep). The first target it takes is the one the engine learns for it: B leads to
// b's translation and the compare's D to b's RIP, when b is immutable and the two reach. D changes
// only once, from X86_INLINE_UNLEARNED, and before B: a thread that sees the new B with the old D
// compares with an address no code runs at, and goes to b's block only with b's RIP in hand. B's
// link is undone as a direct exit's is (DirectPatch), back to where the translator made it lead:
// its hit stub, where the block has one, which asks the engine to link B again, or the lookup.
// A site whose block is mutable has none (its code is never rewritten).
//
// Every other target the site takes is a miss, which the engine counts in the word before the
// site's stub (emit_learn_stub). At SHADOW_INLINE_MISSES, or at once when the first target cannot be
// linked, the site's compare is skipped, and A leads to the lookup: the site never asks again.
//
// A site the engine diverted a thread out of (divert_locked) asks again, from A or from B's hit
// stub: D stays, and B leads to the translation of D's target again where there is one; where
// there is none, the compare is skipped.
//
// A site of shared code (in_shared) learns, links and is relinked only to a shared block of its own
// region (learn_choice); its other writes are heuristics, which any process makes. Each is made
// under the instance's lock word, which the engine only tries: a site that finds it taken asks
// again later.
enum { LEARN_LINK, LEARN_SKIP, LEARN_QUIET };

// What the site, of shared code of `region` (0: of the process's own code), does with target `to`:
// link to it; stop comparing; or, at a site of shared code whose target is code of its own region
// that this process keeps to itself, neither, and this process asks no more (share_quiet): another
// process may link the site, and the site compares for it.
static int learn_choice(X86ShadowSpace *engine, uint32_t region, const X86Block *to) {
    if (!region) return to && !to->transient && !to->forgotten ? LEARN_LINK : LEARN_SKIP;
    if (to && to->shared && to->region == region) return LEARN_LINK;
    return to && share_in_region(engine, to->guest_rip, region) ? LEARN_QUIET : LEARN_SKIP;
}

static void learn_site_in(X86ShadowSpace *engine, uintptr_t learn_jump, uintptr_t link_jump, X86Block *b,
                          uint32_t region) {
    const unsigned char *a = (const unsigned char *)learn_jump;
    int32_t a_rel, lookup_rel = (int32_t)(link_jump - learn_jump);
    memcpy(&a_rel, a + 1, 4);
    if (a[0] != 0xe9u || a_rel == lookup_rel) return; // skipped already, for another thread
    X86InlineCompare c = x86_64_inline_compare(learn_jump);
    int64_t learned = c.wide ? __atomic_load_n((const int64_t *)c.d, __ATOMIC_RELAXED)
                             : (int64_t)__atomic_load_n((const int32_t *)c.d, __ATOMIC_RELAXED);
    if (learned == (c.wide ? X86_INLINE_UNLEARNED : X86_INLINE_UNLEARNED_NARROW)) {
        int32_t orig_rel, new_rel;
        int64_t compare = -(int64_t)(b ? b->guest_rip : 0);
        int choice = learn_choice(engine, region, b);
        assert(choice != LEARN_LINK || b); // only a block is linked to
        ++engine->stats.inline_sites;
        // A link in shared code is never undone (share_leave_locked): it has no DirectPatch.
        if (choice == LEARN_LINK && (c.wide || (compare >= INT32_MIN && compare <= INT32_MAX)) &&
            rel32_to(link_jump + 1, b->shadow_pc, &orig_rel, &new_rel) &&
            (region || !add_patch(engine, link_jump + 1, orig_rel, b))) {
            // D at a boundary of its size: one store, which the compare reads whole.
            if (c.wide) __atomic_store_n((int64_t *)(void *)writable(engine, (unsigned char *)c.d, 8), compare, __ATOMIC_RELAXED);
            else set_code32(engine, c.d, (int32_t)compare);
            set_rel32(engine, link_jump, new_rel);
            ++engine->stats.inline_links;
        } else if (choice == LEARN_QUIET) {
            share_quiet_add(engine, learn_jump);
        } else {
            skip_compare(engine, learn_jump, link_jump);
        }
        return;
    }
    uint64_t first = (uint64_t)-(int64_t)learned;
    int32_t b_rel;
    memcpy(&b_rel, (const void *)(link_jump + 1), 4);
    uintptr_t b_to = link_jump + 5 + (uintptr_t)(intptr_t)b_rel;
    if (!b_rel || *(const uintptr_t *)(b_to - 8) != header_entry(engine, b_to)) {
        // B leads where the translator made it (the link was undone, or the thread diverted):
        // link it again, to undo back to there, or stop comparing. B itself stays: the lookup
        // cannot take its threads where the block has a hit stub (shadow_emit.c, emit_hit_stub).
        X86Block *to = b && b->guest_rip == first ? b : find_block(engine, first);
        int32_t orig_rel, new_rel;
        int choice = learn_choice(engine, region, to);
        if (choice == LEARN_LINK && rel32_to(link_jump + 1, to->shadow_pc, &orig_rel, &new_rel) &&
            (region || !add_patch(engine, link_jump + 1, orig_rel, to))) {
            set_rel32(engine, link_jump, new_rel);
        } else {
            if (choice == LEARN_QUIET) share_quiet_add(engine, learn_jump);
            else skip_compare(engine, learn_jump, link_jump);
            return;
        }
    }
    if (b && b->guest_rip == first) return; // it compared before D was set, or came by B
    uintptr_t misses = learn_jump + 5 + (uintptr_t)(intptr_t)a_rel - 4;
    int32_t count;
    memcpy(&count, (const void *)misses, 4);
    set_code32(engine, misses, ++count);
    if (count >= SHADOW_INLINE_MISSES) {
        skip_compare(engine, learn_jump, link_jump);
    }
}

static void learn_site(X86ShadowSpace *engine, uintptr_t learn_jump, uintptr_t link_jump, X86Block *b) {
    if (__atomic_load_n(&engine->diverting, __ATOMIC_SEQ_CST)) return; // x86_shadow_divert_threads
    if (!in_shared(engine, learn_jump)) {
        learn_site_in(engine, learn_jump, link_jump, b, 0);
        return;
    }
    uintptr_t code;
    size_t bytes;
    uint32_t region = share_site_region(engine, learn_jump, &code, &bytes);
    if (!region || !share_begin_change(engine, learn_jump, code, bytes)) return;
    learn_site_in(engine, learn_jump, link_jump, b, region);
    engine->share.banks->unlock();
}

// The translation to continue the thread at, at state->saved_rip, linking the direct branch at
// patch_site (or 0) to it, or learning the inline target site whose jumps are at learn_jump and
// link_jump (or 0). Code the guest cannot execute raises SIGSEGV there when the host takes
// signals (Linux reports the jump's target as the faulting RIP and address); otherwise it ends
// the process.
// A thread that goes back to code translated already (after a system call, nearly always) finds
// it in the lookup table as translated code's own indirect branches do, without the engine's
// locks. It says first that it runs code of the current epoch (running, epoch), then fences, then
// reads `recycling` and the table; recycle_locked sets `recycling` and empties the table before its
// own fence and its look at the threads (wait_for_threads_locked). So either this thread finds
// the recycling (and takes the locked way) or the cleared table, or the recycler sees it running
// with an epoch it waits for (an epoch read before the first or the second advance, both of which
// it waits out). A block the table misses it looks for in the block buckets (find_block_unlocked),
// whose records the recycler frees only after that wait, and puts it into the table when its
// header still has its key (recycle_locked empties the table again for those it puts
// back too late). Returns 0 for the locked way, with the thread not running again: the locked way
// may wait for a recycling, which must not wait for it.
static uintptr_t continue_unlocked(X86ShadowSpace *engine, X86ThreadState *state, int skip_table) {
    if (!state->listed) return 0;
    uint64_t rip = thread_block_id(state), key = x86_table_key(rip);
    __atomic_store_n(&state->epoch, __atomic_load_n(&engine->epoch, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
    __atomic_store_n(&state->running, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uintptr_t pc = 0;
    if (!__atomic_load_n(&engine->recycling, __ATOMIC_RELAXED)) {
        if (!skip_table) {
            for (unsigned way = 0; way < X86_TABLE_WAYS && !pc; ++way) {
                uintptr_t entry = __atomic_load_n(&engine->table_entries[x86_table_slot(rip, way)], __ATOMIC_ACQUIRE);
                // An entry is the header's distance from the table modulo 2^64 (table_entry): a block
                // below the table (a shared translation) wraps, so the sum is an integer's, not a pointer's.
                const uint64_t *header = (const uint64_t *)((uintptr_t)engine->table + entry);
                if (entry && __atomic_load_n(header, __ATOMIC_ACQUIRE) == key) pc = (uintptr_t)header + X86_BLOCK_HEADER_BYTES;
            }
        }
        if (!pc) {
            const X86Block *b = find_block_unlocked(engine, rip);
            if (b && __atomic_load_n((const uint64_t *)(b->shadow_pc - X86_BLOCK_HEADER_BYTES), __ATOMIC_ACQUIRE) == key) {
                publish_table_slot(engine, rip, b->shadow_pc);
                pc = b->shadow_pc;
            }
        }
    }
    if (!pc) __atomic_store_n(&state->running, 0, __ATOMIC_RELAXED);
    return pc;
}

// The direct branch at patch_site, or the inline target site at learn_jump, of code the thread ran
// in epoch `ran`, led to the block at pc, of guest RIP `rip`, found without the lock (continue_unlocked): it is linked
// to it as under the lock (continue_learning) when the engine's lock is free. When it is not, the
// thread goes on rather than wait, and the branch asks again the next time it is taken.
//
// Returns 0, or 1 when the process keeps no record of the block: a shared block the lookup table
// has from a region's prefill (share_prefill_entry_locked) and no lookup under the lock adopted
// yet. Nothing links to such a block until a record says what it is (its region, whether it was
// forgotten): the caller takes the locked way, which adopts it (translate_locked) and links the
// branch, once. Going on instead, the branch would come back to the engine every time it is
// taken, for good: a call through another library's PLT in a process started by another, 33 times
// a native call's cost (05-engine.md, "预填的共享块").
static int link_if_free(X86ShadowSpace *engine, uint64_t ran, uint64_t rip, uintptr_t pc, uintptr_t patch_site, uintptr_t learn_jump,
                        uintptr_t link_jump) {
    if (!kernel_mutex_trylock(&engine->lock)) return 0;
    X86Block *b = find_block(engine, rip);
    if (!b && in_shared(engine, pc)) {
        kernel_mutex_unlock(&engine->lock);
        return 1;
    }
    // The block may have gone meanwhile, and the branch's code with its bank (recycle_locked).
    if (b && b->shadow_pc == pc && code_alive(engine, ran, patch_site ? patch_site : learn_jump)) {
        if (patch_site) link_block(engine, patch_site, b);
        else learn_site(engine, learn_jump, link_jump, b);
    }
    kernel_mutex_unlock(&engine->lock);
    return 0;
}

// Whether the thread runs 32-bit code on the host's compatibility CPU (X86ShadowHost.run_compat)
// rather than translated to 64-bit code (arch/x86_64/compat.h).
static int on_compat_cpu(X86ShadowSpace *engine, const X86ThreadState *state) {
    return engine->host.run_compat && state->segment_selectors[1] == X86_USER32_CS;
}

static void note_site(X86ShadowSpace *engine, uint64_t guest_rip, unsigned kind, unsigned op); // trap sites, below
enum { SITE_SAFE_POINT = 0xf0, SITE_WRITE_WATCH = 0xf1, SITE_FAULT = 0xf2, SITE_EXIT = 0xf3 };

static uintptr_t continue_learning_ex(X86ShadowSpace *engine, X86ThreadState *state, uintptr_t patch_site, uintptr_t learn_jump,
                                      uintptr_t link_jump, int skip_table) {
    // --debug shadow-trap-sites: where translated code left for the engine to find its next block
    // (by that block's guest RIP), and from what: a direct branch not linked yet or not linkable,
    // a branch that learns its targets, or neither (an indirect branch the table missed, a return).
    // From shared code it adds 4 (shared), and 8 when the site is one the process may not link
    // (share_quiet).
    uintptr_t site = patch_site ? patch_site : learn_jump;
    int quiet = share_quiet(engine, site);
    if (engine->trap_sites)
        note_site(engine, thread_block_id(state), SITE_EXIT,
                  (patch_site ? 1u : learn_jump ? 2u : 0u) | (site && in_shared(engine, site) ? 4u : 0u) | (quiet ? 8u : 0u));
    // The epoch of the code the branch is in, which the thread ran since it last left the engine:
    // continue_unlocked, and leave_locked, give the thread the current one.
    uint64_t ran = state->epoch;
    // A site of shared code this process may not link goes on to its target alone (share_quiet).
    if (quiet) patch_site = learn_jump = 0;
    // The guest single-steps (its TF): a SIGTRAP after each instruction that ran with TF set at its
    // start, as Linux sends it for the CPU's #DB (si_addr the next instruction's), then the next
    // instruction alone (X86ThreadState.single_rip, X86TranslateRequest.step).
    if (state->step_pending) {
        state->step_pending = 0;
        raise_guest_signal(engine, state, (X86ShadowSignal){.signal = LINUX_SIGTRAP, .code = LINUX_TRAP_TRACE,
                                                    .address = state->saved_rip, .has_trap = 1, .trapno = 1});
        patch_site = learn_jump = 0;
    }
    // AC set (X86ThreadState.guest_ac): the same one at a time, without the SIGTRAP.
    if ((state->guest_tf || state->guest_ac) && !on_compat_cpu(engine, state)) {
        state->step_pending = state->guest_tf;
        state->single_rip = state->step_from = thread_block_id(state);
        patch_site = learn_jump = 0;
    }
    if (gdb_rsp_active() && !on_compat_cpu(engine, state)) {
        x86_gdb_before_continue(engine, state);
        patch_site = learn_jump = 0;
    }
    if (!on_compat_cpu(engine, state) && !state->single_rip && !gdb_rsp_slow_needed()) {
        uintptr_t pc = continue_unlocked(engine, state, skip_table);
        if (pc && (patch_site || learn_jump) &&
            link_if_free(engine, ran, thread_block_id(state), pc, patch_site, learn_jump, link_jump)) {
            __atomic_store_n(&state->running, 0, __ATOMIC_RELAXED); // the locked way, as continue_unlocked's 0
            pc = 0;
        }
        if (pc) return pc;
    }
    for (;;) {
        if (on_compat_cpu(engine, state)) {
            if (__atomic_exchange_n(&state->safe_point, 0, __ATOMIC_SEQ_CST)) {
                arrived(engine, state);
                if (engine->host.safe_point) engine->host.safe_point(state, NULL);
            }
            if (on_compat_cpu(engine, state)) engine->host.run_compat(state);
            patch_site = learn_jump = 0;
            continue;
        }
        uint64_t rip = thread_block_id(state);
        size_t avail;
        unsigned permissions;
        int64_t began = engine->host.stats ? engine->host.monotonic_ns() : 0;
        x86_shadow_lock(engine);
        ++engine->stats.lookups;
        X86Block *b = state->single_rip == rip ? NULL : find_block(engine, rip);
        int newly_translated = 0;
        if (!b) {
            if (!exec_region(engine, rip, &avail, &permissions)) {
                if (engine->host.safe_point) {
                    int access = guest_memory_access_at(engine->host.memory, state->saved_rip);
                    x86_shadow_unlock(engine);
                    // A page fault of the instruction fetch: user mode, I/D, present for a mapping the guest
                    // may access somehow (x86_cpu_fetch_fault says why).
                    raise_guest_signal(engine, state, (X86ShadowSignal){
                        .signal = LINUX_SIGSEGV, .code = access < 0 ? LINUX_SEGV_MAPERR : LINUX_SEGV_ACCERR,
                        .address = state->saved_rip, .has_trap = 1, .trapno = 14, .error = 0x14u | (access > 0 ? 1u : 0)});
                    patch_site = learn_jump = 0; // the thread continues in its handler now
                    continue;
                }
                x86_shadow_unlock(engine);
                if (engine->host.trace)
                    fprintf(stderr, "vmia-x86-shadow: %s to non-executable guest RIP %#llx\n",
                            patch_site ? "direct branch" : "jump", (unsigned long long)rip);
                guest_fault(engine, rip, X86_SHADOW_FAULT_SEGV);
            }
            int failed;
            b = translate_locked(engine, state, rip, avail, permissions, &failed);
            if (failed) {
                x86_shadow_unlock(engine);
                fprintf(stderr, "vmia-x86-shadow: translation failed at %#llx\n", (unsigned long long)rip);
                guest_fault(engine, rip, X86_SHADOW_FAULT_INTERNAL);
            }
            if (!b) {
                x86_shadow_unlock(engine);
                continue; // look again
            }
            newly_translated = 1;
            if (engine->host.trace)
                fprintf(stderr, "vmia-x86-shadow: block %#llx translated\n", (unsigned long long)rip);
        }
        // The branch is in code the thread ran in epoch `ran`, which may have been emptied for
        // reuse since (recycle_locked).
        if (!newly_translated && !b->transient) publish_table_slot(engine, rip, b->shadow_pc);
        if (patch_site && code_alive(engine, ran, patch_site) && !b->transient) link_block(engine, patch_site, b);
        if (learn_jump && code_alive(engine, ran, learn_jump)) learn_site(engine, learn_jump, link_jump, b);
        uintptr_t pc = b->shadow_pc;
        leave_locked(engine, state);
        if (engine->host.stats) {
            int64_t took = engine->host.monotonic_ns() - began;
            engine->stats.learn_ns += took > 0 ? (uint64_t)took : 0;
        }
        x86_shadow_unlock(engine);
        return pc;
    }
}

static uintptr_t continue_learning(X86ShadowSpace *engine, X86ThreadState *state, uintptr_t patch_site, uintptr_t learn_jump,
                                   uintptr_t link_jump) {
    return continue_learning_ex(engine, state, patch_site, learn_jump, link_jump, 0);
}

static uintptr_t continue_at(X86ShadowSpace *engine, X86ThreadState *state, uintptr_t patch_site) {
    return continue_learning_ex(engine, state, patch_site, 0, 0, 0);
}

uintptr_t x86_shadow_continue(X86ThreadState *state) {
    X86ShadowSpace *engine = state->engine; return continue_at(engine, state, 0); }

uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip) {
    X86ShadowSpace *engine = state->engine;
    __atomic_add_fetch(&engine->stats.indirect_misses, 1, __ATOMIC_RELAXED);
    state->saved_rip = x86_rip_address(guest_rip); // a block identity (32-bit code's has its bit)
    return continue_learning_ex(engine, state, 0, 0, 0, 1);
}

uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip) {
    X86ShadowSpace *engine = state->engine;
    state->saved_rip = x86_rip_address(target_rip);
    return continue_at(engine, state, patch_site);
}

uintptr_t x86_64_shadow_resolve_learn(X86ThreadState *state, uintptr_t learn_jump, uintptr_t link_jump,
                                      uint64_t target_rip) {
    X86ShadowSpace *engine = state->engine;
    state->saved_rip = target_rip;
    return continue_learning(engine, state, 0, learn_jump, link_jump);
}

// ---- Trap sites (--debug shadow-trap-sites) ----------------------------------------------------
//
// A count per (guest RIP, kind, operation), in a table of X86_TRAP_SITES slots the threads fill
// without a lock: a slot's key is set once (compare and exchange from 0), its count only grows.
// Signal handlers note sites too (kicks, write watches, faults): nothing here takes a lock or
// allocates. Kinds are a trap's class (insn_policy.h: X86InsnClass, X86_TRAP_*), or SITE_* (above
// continue_learning).
static void note_site(X86ShadowSpace *engine, uint64_t guest_rip, unsigned kind, unsigned op) {
    X86TrapSite *sites = engine->trap_sites;
    if (!sites) return;
    uint64_t key = (guest_rip & UINT64_C(0xffffffffffff)) | (uint64_t)(kind & 0xffu) << 48 | (uint64_t)(op & 0xffu) << 56;
    if (!key) key = 1;
    size_t at = (size_t)((key * UINT64_C(0x9e3779b97f4a7c15)) >> 40);
    for (size_t probe = 0; probe < 64; ++probe) {
        X86TrapSite *site = &sites[(at + probe) % X86_TRAP_SITES];
        uint64_t held = __atomic_load_n(&site->key, __ATOMIC_ACQUIRE);
        if (!held && !__atomic_compare_exchange_n(&site->key, &held, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
            held != key)
            continue;
        if (held && held != key) continue;
        __atomic_add_fetch(&site->count, 1, __ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&engine->trap_sites_lost, 1, __ATOMIC_RELAXED);
}

static const char *site_kind(unsigned kind, unsigned op, char *buffer, size_t size) {
    static const char *const policed[X86_INSN_CLASS_COUNT] = {"cpuid", "rdtsc", "rdtscp", "rdrand", "rdseed", "xgetbv"};
    static const char *const system[] = {
        [X86_SYSTEM_INT] = "int", [X86_SYSTEM_INT1] = "int1", [X86_SYSTEM_SYSENTER] = "sysenter",
        [X86_SYSTEM_FAR_CALL] = "far-call", [X86_SYSTEM_FAR_JMP] = "far-jmp", [X86_SYSTEM_RETF] = "retf",
        [X86_SYSTEM_IRET] = "iret", [X86_SYSTEM_SEGMENT] = "segment", [X86_SYSTEM_FSGSBASE] = "fsgsbase",
        [X86_SYSTEM_RDPKRU] = "rdpkru", [X86_SYSTEM_WRPKRU] = "wrpkru", [X86_SYSTEM_XRSTOR] = "xrstor",
        [X86_SYSTEM_SEGMENT_BRANCH] = "segment-branch", [X86_SYSTEM_FPENV] = "fpenv", [X86_SYSTEM_PUSHF] = "pushf",
        [X86_SYSTEM_POPF] = "popf", [X86_SYSTEM_FAR_CALL_PTR] = "far-call-ptr", [X86_SYSTEM_FAR_JMP_PTR] = "far-jmp-ptr",
        [X86_SYSTEM_COMPAT] = "compat", [X86_SYSTEM_FORBIDDEN] = "forbidden", [X86_SYSTEM_XSAVE] = "xsave",
        [X86_SYSTEM_SEGMENT_STRING] = "segment-string",
    };
    if (kind < X86_INSN_CLASS_COUNT) return policed[kind];
    switch (kind) {
    case X86_TRAP_ISA_MISSING: return "isa-missing";
    case X86_TRAP_ISA_EMULATE: snprintf(buffer, size, "isa-emulate:%u", op); return buffer;
    case X86_TRAP_SYSTEM:
        if (op < sizeof(system) / sizeof(system[0]) && system[op]) snprintf(buffer, size, "system:%s", system[op]);
        else snprintf(buffer, size, "system:%u", op);
        return buffer;
    case X86_TRAP_STALE: return "stale-code";
    case SITE_SAFE_POINT: return "safe-point";
    case SITE_WRITE_WATCH: return "write-watch";
    case SITE_FAULT: snprintf(buffer, size, "fault:SIG%u", op); return buffer;
    case SITE_EXIT:
        snprintf(buffer, size, "exit:%s%s%s", (op & 3u) == 1 ? "direct" : (op & 3u) == 2 ? "learning" : "indirect",
                 op & 4u ? ":shared" : "", op & 8u ? ":quiet" : "");
        return buffer;
    default: snprintf(buffer, size, "class:%#x", kind); return buffer;
    }
}

static int by_count(const void *a, const void *b) {
    uint64_t x = ((const X86TrapSite *)a)->count, y = ((const X86TrapSite *)b)->count;
    return x < y ? 1 : x > y ? -1 : 0;
}

void x86_shadow_print_trap_sites(X86ShadowSpace *engine) {
    if (!engine->trap_sites) return;
    X86TrapSite *copy = malloc(sizeof(X86TrapSite) * X86_TRAP_SITES);
    if (!copy) return;
    size_t used = 0;
    uint64_t total = 0;
    for (size_t i = 0; i < X86_TRAP_SITES; ++i) {
        X86TrapSite site = {__atomic_load_n(&engine->trap_sites[i].key, __ATOMIC_ACQUIRE),
                            __atomic_load_n(&engine->trap_sites[i].count, __ATOMIC_RELAXED)};
        if (!site.key || !site.count) continue;
        copy[used++] = site;
        total += site.count;
    }
    qsort(copy, used, sizeof(X86TrapSite), by_count);
    // Each line in one write: the processes of an instance share stderr.
    long id = engine->host.report_id ? engine->host.report_id() : 0L;
    char line[1024];
    snprintf(line, sizeof(line),
             "vmia-x86-shadow[%ld]: trap-sites at %.3f s: %llu at %zu sites (%llu found no room); traps=%llu kicks=%llu "
             "kick_steps=%llu kick_stops_at_once=%llu lookups=%llu indirect_misses=%llu shared_exits=%llu blocks=%llu "
             "watch_faults=%llu invalidations=%llu translation_waits=%llu shared_adopted=%llu shared_published=%llu "
             "translate_ms=%llu learn_ms=%llu memory_wait_ms=%llu lock_wait_ms=%llu\n",
             id, (double)engine->host.monotonic_ns() / 1e9, (unsigned long long)total, used,
             (unsigned long long)__atomic_load_n(&engine->trap_sites_lost, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.traps, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.kicks, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.kick_steps, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.kick_stops_at_once, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.lookups, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.indirect_misses, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.shared_exits, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.blocks_translated, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.write_watch_faults, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.invalidations, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.translation_waits, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.shared_adopted, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&engine->stats.shared_published, __ATOMIC_RELAXED),
             (unsigned long long)(__atomic_load_n(&engine->stats.translate_ns, __ATOMIC_RELAXED) / 1000000),
             (unsigned long long)(__atomic_load_n(&engine->stats.learn_ns, __ATOMIC_RELAXED) / 1000000),
             (unsigned long long)(__atomic_load_n(&engine->stats.memory_wait_ns, __ATOMIC_RELAXED) / 1000000),
             (unsigned long long)(__atomic_load_n(&engine->stats.lock_wait_ns, __ATOMIC_RELAXED) / 1000000));
    fputs(line, stderr);
    for (size_t i = 0; i < used && i < 40; ++i) {
        uint64_t rip = copy[i].key & UINT64_C(0xffffffffffff);
        unsigned kind = (unsigned)(copy[i].key >> 48) & 0xffu, op = (unsigned)(copy[i].key >> 56);
        unsigned char bytes[8] = {0};
        int readable = !guest_copy_in(engine->host.memory, rip, bytes, sizeof(bytes));
        char name[40];
        int length = snprintf(line, sizeof(line), "vmia-x86-shadow[%ld]: trap-site %#14llx %-22s %10llu", id,
                              (unsigned long long)rip, site_kind(kind, op, name, sizeof(name)),
                              (unsigned long long)copy[i].count);
        for (size_t b = 0; readable && b < sizeof(bytes) && length > 0 && (size_t)length + 4 < sizeof(line); ++b)
            length += snprintf(line + length, sizeof(line) - (size_t)length, " %02x", bytes[b]);
        if (length > 0 && (size_t)length + 2 <= sizeof(line)) {
            line[length] = '\n';
            line[length + 1] = 0;
        }
        fputs(line, stderr);
    }
    free(copy);
}

void x86_shadow_trap_sites_due(X86ShadowSpace *engine) {
    if (!engine->trap_sites || !engine->trap_sites_every_ns) return;
    int64_t now = engine->host.monotonic_ns(), next = __atomic_load_n(&engine->trap_sites_next_ns, __ATOMIC_RELAXED);
    if (now < next ||
        !__atomic_compare_exchange_n(&engine->trap_sites_next_ns, &next, now + engine->trap_sites_every_ns, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    x86_shadow_print_trap_sites(engine);
}

uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info) {
    X86ShadowSpace *engine = state->engine;
    __atomic_add_fetch(&engine->stats.traps, 1, __ATOMIC_RELAXED);
    if (engine->trap_sites) {
        note_site(engine, guest_rip, x86_trap_class(info), x86_trap_op(info));
        x86_shadow_trap_sites_due(engine);
    }
    if (x86_trap_class(info) == X86_TRAP_STALE) {
        // Code of a checked page found its bytes changed when it was entered: it goes, and the
        // guest's code as it is now is translated in its place.
        x86_shadow_lock(engine);
        drop_code_locked(engine, guest_rip, 1);
        ++engine->stats.stale_entries;
        x86_shadow_unlock(engine);
        state->saved_rip = guest_rip;
        return continue_at(engine, state, 0);
    }
    if (x86_trap_class(info) == X86_TRAP_SYSTEM) {
        x86_shadow_system(state, guest_rip, info);
        // int $0x80 that the host answers: its system call, as SYSCALL's (the vector state is saved).
        if (state->ia32_call) return x86_shadow_host_syscall(state, state->saved_rip);
        return continue_at(engine, state, 0);
    }
    if (x86_insn_emulate(&engine->host.policy, &engine->host.insn, info, state)) {
        if (engine->host.trace)
            fprintf(stderr, "vmia-x86-shadow: forbidden instruction at guest RIP %#llx\n",
                    (unsigned long long)guest_rip);
        if (!engine->host.safe_point) guest_fault(engine, guest_rip, X86_SHADOW_FAULT_ILLEGAL);
        // SIGILL at the instruction, as the CPU raises it for an instruction it does not have.
        state->saved_rip = guest_rip;
        raise_guest_signal(engine, state, (X86ShadowSignal){.signal = LINUX_SIGILL, .code = LINUX_ILL_ILLOPN,
                                                    .address = guest_rip});
        return continue_at(engine, state, 0);
    }
    state->saved_rip = guest_rip + x86_trap_length(info);
    return continue_at(engine, state, 0);
}

// ---- Safe points ----------------------------------------------------------------------------------

enum { RFLAGS_TF = 0x100, RFLAGS_AC = 0x40000 };

void x86_shadow_request_safe_point(X86ThreadState *state) {
    __atomic_store_n(&state->safe_point, 1, __ATOMIC_SEQ_CST);
}

// Whether `pc` is in a code bank. Without the lock: banks are only ever added (adopt_bank), but
// for x86_shadow_reset_all, which drops them all while no other thread runs.
static int in_bank(X86ShadowSpace *engine, uintptr_t pc) {
    size_t count = __atomic_load_n(&engine->bank_count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i)
        if (pc - (uintptr_t)engine->banks[i] < X86_BANK_BYTES) return 1;
    return 0;
}

// Whether `pc`, in a code bank, is the entry of a live block, and its guest RIP: the header before
// an entry holds the entry's address and the block's key (shadow_abi.h).
static int block_entry(X86ShadowSpace *engine, uintptr_t pc, uint64_t *guest_rip) {
    uint64_t self;
    if (!in_bank(engine, pc - X86_BLOCK_HEADER_BYTES)) return 0;
    memcpy(&self, (const void *)(pc - 8), sizeof(self));
    if (self != header_entry(engine, pc)) return 0;
    uint64_t key = __atomic_load_n((const uint64_t *)(pc - X86_BLOCK_HEADER_BYTES), __ATOMIC_ACQUIRE);
    if (key == X86_TABLE_EMPTY_KEY) return 0; // evicted: the thread runs it out and steps on
    *guest_rip = x86_rip_address(0 - key);
    return 1;
}

// Sends the thread, interrupted at `regs`, to x86_64_shadow_interrupt_trampoline with its general
// registers and RFLAGS in `state`, and guest_rip as its RIP.
static void load_host_registers(X86ThreadState *state, const GuestContext *regs);

static void stop_at(X86ThreadState *state, GuestContext *regs, uint64_t guest_rip) {
    regs->rflags &= ~(uint64_t)RFLAGS_TF;
    state->stepping = 0;
    load_host_registers(state, regs);
    state->saved_rip = guest_rip;
    regs->rip = (uintptr_t)x86_64_shadow_interrupt_trampoline;
    regs->rsp = (uintptr_t)state->dispatch_sp;
    regs->rbx = (uintptr_t)state;
}

// The length of the PUSHF at `pc` (legacy prefixes and a REX, then 9C), 0 for another instruction.
static size_t pushf_length(const unsigned char *pc) {
    size_t n = 0;
    for (; n < 14; ++n) {
        unsigned char b = pc[n];
        if (b != 0x66 && b != 0x67 && b != 0xf0 && b != 0xf2 && b != 0xf3 && b != 0x2e && b != 0x36 &&
            b != 0x3e && b != 0x26 && b != 0x64 && b != 0x65 && (b & 0xf0) != 0x40)
            break;
    }
    return pc[n] == 0x9c ? n + 1 : 0;
}

// The step that brought the thread to `regs` ran the instruction at state->step_pc. Translated code
// runs the guest's PUSHF as the CPU's (and 32-bit code's through a slot of the thread state,
// shadow_emit.c, X86_COMPAT_PUSHF), whose image has the TF of this step: the guest's own TF is
// never on in translated code, so a TF there would be the engine's, and the POPF that takes the
// image back would turn the guest's single-stepping on (a SIGTRAP after its next instruction). The
// image is at RSP, 8 bytes or, with 66, 2: TF (bit 8) is in the first two either way. The thread
// is past the PUSHF only when RIP follows it: a fault would have left it there.
static void step_past(X86ThreadState *state, const GuestContext *regs) {
    uintptr_t from = state->step_pc;
    state->step_pc = 0;
    if (!state->stepping || !from) return;
    size_t length = pushf_length((const unsigned char *)from);
    if (!length || regs->rip != from + length) return;
    uint16_t image;
    memcpy(&image, (const void *)(uintptr_t)regs->rsp, sizeof(image));
    image &= (uint16_t)~RFLAGS_TF;
    memcpy((void *)(uintptr_t)regs->rsp, &image, sizeof(image));
}

// Mirror: arch/aarch64/shadow_emit.c:aarch64_shadow_guest_pc_exact
int x86_shadow_steer(X86ThreadState *state, GuestContext *regs) {
    X86ShadowSpace *engine = state->engine;
    // A state with no engine yet runs no translated code: attached to a thread that has not yet
    // started or been restored (x86_shadow_thread_init, which also clears it for a moment). A kick
    // there has nothing to steer: the host asks for the safe point as the thread enters.
    if (!engine) return 0;
    step_past(state, regs);
    uintptr_t pc = regs->rip;
    uint64_t guest_rip;
    // The last two instructions of an indirect branch (or of the dispatcher's return into
    // translated code) jump through a slot below RSP, which the exception frame of a single step
    // between them would overwrite on Windows: the thread goes past them here instead.
    int restoring = pc >= (uintptr_t)x86_64_shadow_restore_guest_flags && pc < (uintptr_t)x86_64_shadow_restore_end;
    if ((restoring || in_bank(engine, pc)) && x86_64_staging_jump((const unsigned char *)pc, &regs->rip, &regs->rsp))
        pc = regs->rip;
    if (in_bank(engine, pc)) {
        if (!state->stepping) __atomic_add_fetch(&engine->stats.kicks, 1, __ATOMIC_RELAXED);
        if (block_entry(engine, pc, &guest_rip)) {
            if (!state->stepping) __atomic_add_fetch(&engine->stats.kick_stops_at_once, 1, __ATOMIC_RELAXED);
            note_site(engine, guest_rip, SITE_SAFE_POINT, 0);
            stop_at(state, regs, guest_rip);
        } else {
            __atomic_add_fetch(&engine->stats.kick_steps, 1, __ATOMIC_RELAXED);
            regs->rflags |= RFLAGS_TF;
            state->stepping = 1;
            state->step_pc = pc;
        }
        return 1;
    }
    if (engine->host.protect_exec && pc < engine->host.hybrid_arena_end) {
        stop_at(state, regs, (uint64_t)pc);
        return 1;
    }
    if (pc >= (uintptr_t)x86_64_shadow_restore_check && pc < (uintptr_t)x86_64_shadow_restore_guest_flags) {
        regs->rip = (uintptr_t)x86_64_shadow_restore_check;
        return 1;
    }
    if (pc >= (uintptr_t)x86_64_shadow_restore_guest_flags && pc < (uintptr_t)x86_64_shadow_restore_end) {
        regs->rflags |= RFLAGS_TF;
        state->stepping = 1;
        return 1;
    }
    if (!state->stepping) return 0;
    // Stepped out of translated code into the engine's, which looks at the request itself.
    regs->rflags &= ~(uint64_t)RFLAGS_TF;
    state->stepping = 0;
    return 1;
}

// The dispatcher's return into translated code faulted while it staged its target below the
// guest's red zone (shadow_entry.S, restore_stage): Linux promises the guest nothing there, and
// a thread that unmapped its own stack to exit has nothing there. The return is finished here
// as the rest of it would have: the guest's rax, rbx and rsp from the state, and the target.
static int finish_restore(X86ThreadState *state, GuestContext *regs) {
    uintptr_t pc = regs->rip;
    if (pc < (uintptr_t)x86_64_shadow_restore_stage || pc >= (uintptr_t)x86_64_shadow_restore_staged ||
        regs->rbx != (uintptr_t)state)
        return 0;
    regs->rax = state->saved_rax;
    regs->rbx = state->saved_rbx;
    regs->rsp = state->saved_rsp;
    regs->rip = state->scratch[3];
    return 1;
}

int x86_shadow_catch_fault(X86ThreadState *state, GuestContext *regs, const X86ShadowSignal *signal) {
    X86ShadowSpace *engine = state->engine;
    uintptr_t pc = regs->rip;
    if (signal->signal == LINUX_SIGSEGV && finish_restore(state, regs)) return 1;
    // Native guest code: below the arena, or wherever the host's signal shell took the thread from
    // native code (an instruction fetch's PC is its target's, which may be above the arena).
    int native = engine && engine->host.protect_exec &&
                 (pc < engine->host.hybrid_arena_end || state->in_native_fs == X86_NATIVE_FS_SIGNAL);
    if (!engine || !engine->host.safe_point || (!in_bank(engine, pc) && !native))
        return 0;
    state->fault_pc = pc;
    state->fault_signal = signal->signal;
    state->fault_code = signal->code;
    state->fault_address = signal->address;
    state->fault_after = signal->after;
    state->fault_has_trap = signal->has_trap;
    state->fault_trapno = signal->trapno;
    state->fault_error = signal->error;
    stop_at(state, regs, 0);
    return 1;
}

int x86_shadow_catch_syscall(X86ThreadState *state, GuestContext *regs) {
    X86ShadowSpace *engine = state->engine;
    if (!engine || !engine->host.protect_exec) return 0;
    __atomic_add_fetch(&engine->stats.hybrid_sigsys, 1, __ATOMIC_RELAXED);
    regs->rcx = regs->rip;
    regs->r11 = regs->rflags;
    state->native_syscall = 1;
    stop_at(state, regs, regs->rip);
    return 1;
}

uintptr_t x86_shadow_hybrid_enter(X86ShadowSpace *engine, X86ThreadState *state, uint64_t guest_rip,
                                    uint64_t fault_addr, uint64_t guest_rsp) {
    if (!engine->host.protect_exec) return 0;
    uint64_t page = guest_rip & ~(uint64_t)(X86_PAGE_SIZE - 1);
    uint64_t fpage = fault_addr & ~(uint64_t)(X86_PAGE_SIZE - 1);
    if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
    lock_engine(engine);
    // Fast path: cold first-touch of an unexamined executable page from native code.
    // Promote it directly to PROT_READ|PROT_EXEC and resume at guest_rip without counting
    // it as a native<->shadow ping-pong fault or creating a trampoline block.
    if (!engine->hybrid_tripped && !gdb_rsp_slow_needed() && !guest_window_active(&engine->host.window)) {
        uint64_t target_page = fpage;
        uint64_t scan_rip = fpage == page ? guest_rip : fpage;
        HybridPage **tslot = hybrid_page_slot(engine, target_page);
        if (!*tslot) {
            size_t tavail = 0;
            unsigned tperms = 0;
            if (exec_region(engine, scan_rip, &tavail, &tperms) && !(tperms & GUEST_SHARED) &&
                ((tperms & GUEST_WRITE) || engine->host.hybrid_all)) {
                int ok_w = 1;
                if (tperms & GUEST_WRITE) {
                    int tw = watch_page_locked(engine, target_page);
                    ok_w = tw >= 0 && tw != SHADOW_WATCH_CHECK;
                }
                if (ok_w && hybrid_check_page_locked(engine, target_page, scan_rip)) {
                    kernel_mutex_unlock(&engine->lock);
                    if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
                    return (uintptr_t)guest_rip;
                }
            }
        }
    }
    uint64_t nx_total = __atomic_add_fetch(&engine->stats.hybrid_nx_entries, 1, __ATOMIC_RELAXED);
    // Tail-call / ret ping-pong circuit breaker: if native->NX transitions exceed 4096,
    // demote all active native pages back to Shadow so ping-pong workloads never regress.
    if (nx_total >= 4096 && !engine->hybrid_tripped) {
        hybrid_demote_all_locked(engine);
    }
    // Ping-pong hysteresis: if a native page is repeatedly calling into NX shadow code,
    // [guest_rsp] holds the return address inside the native caller page. After 64 NX exits,
    // demote that caller page to SHADOW so tight native->shadow loops converge into Shadow.
    uint64_t caller_ret = 0;
    size_t rsp_idx = 0;
    if (guest_rsp && guest_memory_region_near(engine->host.memory, guest_rsp, &rsp_idx)) {
        const GuestRegion *rr = guest_region_at(engine->host.memory, rsp_idx);
        if ((rr->permissions & GUEST_READ) && rr->start.value + rr->size - guest_rsp >= sizeof(caller_ret)) {
            guest_memory_read(engine->host.memory, guest_rsp, &caller_ret, sizeof(caller_ret));
            uint64_t cpage = caller_ret & ~(uint64_t)(X86_PAGE_SIZE - 1);
            HybridPage **cslot = hybrid_page_slot(engine, cpage);
            if (*cslot && (*cslot)->state == HYBRID_STATE_NATIVE && ++(*cslot)->nx_exits >= 64) {
                drop_page_locked(engine, cpage, cpage, cpage + X86_PAGE_SIZE);
                HybridPage *chp = new_record(engine, sizeof(*chp));
                if (chp) {
                    chp->page = cpage;
                    chp->state = HYBRID_STATE_SHADOW;
                    chp->nx_exits = 0;
                    chp->next = *hybrid_page_slot(engine, cpage);
                    *hybrid_page_slot(engine, cpage) = chp;
                }
            }
        }
    }
    if (fpage != page) {
        // Cross-page instruction fetch from a native page onto an NX next page: try promoting
        // the next page first; if not native-eligible, demote the current page to Shadow.
        size_t favail = 0;
        unsigned fperms = 0;
        if (exec_region(engine, fpage, &favail, &fperms) && !(fperms & GUEST_SHARED) &&
            ((fperms & GUEST_WRITE) || engine->host.hybrid_all)) {
            int ok_w = 1;
            if (fperms & GUEST_WRITE) {
                int fw = watch_page_locked(engine, fpage);
                ok_w = fw >= 0 && fw != SHADOW_WATCH_CHECK;
            }
            if (ok_w && hybrid_check_page_locked(engine, fpage, fpage)) {
                kernel_mutex_unlock(&engine->lock);
                if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
                return (uintptr_t)guest_rip;
            }
        }
    }
    // If `page` was marked NATIVE OR has a stale Native Trampoline block while physically
    // NX (which would otherwise loop infinitely), unconditionally mark `page` SHADOW and drop all
    // blocks on `page` before translating a real Shadow block.
    HybridPage **slot = hybrid_page_slot(engine, page);
    const X86Block *existing = find_block(engine, guest_rip);
    int is_tramp = existing && existing->hybrid_tramp;
    if ((*slot && (*slot)->state == HYBRID_STATE_NATIVE) || is_tramp) {
        drop_page_locked(engine, page, page, page + X86_PAGE_SIZE);
        HybridPage **nslot = hybrid_page_slot(engine, page);
        if (*nslot) {
            (*nslot)->state = HYBRID_STATE_SHADOW;
        } else {
            HybridPage *hp = new_record(engine, sizeof(*hp));
            if (hp) {
                hp->page = page;
                hp->state = HYBRID_STATE_SHADOW;
                hp->nx_exits = 0;
                hp->next = *nslot;
                *nslot = hp;
            }
        }
    }
    size_t avail = 0;
    unsigned perms = 0;
    int ok = exec_region(engine, guest_rip, &avail, &perms);
    kernel_mutex_unlock(&engine->lock);
    if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
    if (!ok) return 0;
    const X86Block *fast = find_block_unlocked(engine, guest_rip);
    if (fast) return fast->shadow_pc;
    state->saved_rip = guest_rip;
    return x86_shadow_continue(state);
}

// The si_code of a floating-point exception, as Linux picks it (fpu__exception_code).
static int32_t fp_code(uint32_t raised) {
    if (raised & 0x01) return LINUX_FPE_FLTINV;
    if (raised & 0x04) return LINUX_FPE_FLTDIV;
    if (raised & 0x08) return LINUX_FPE_FLTOVF;
    if (raised & 0x12) return LINUX_FPE_FLTUND;
    if (raised & 0x20) return LINUX_FPE_FLTRES;
    return LINUX_FPE_FLTINV;
}

// The guest's signal for a processor exception at host PC `pc`, as Linux's trap handlers send it
// (arch/x86/kernel/traps.c, fault.c). A fault whose si_addr is the instruction's address names
// `pc` here; x86_64_shadow_safe_point puts the guest's address there.
void x86_shadow_fault_context(GuestContext *regs, const X86ShadowSignal *signal) {
    enum { TRAP_DE = 0, TRAP_DB = 1, TRAP_BP = 3, TRAP_UD = 6, TRAP_GP = 13, TRAP_PF = 14, TRAP_MF = 16, TRAP_AC = 17,
           PF_PROTECTION = 1, PF_USER = 4 };
    regs->trapno = regs->error = regs->cr2 = 0;
    int page_fault = (signal->signal == LINUX_SIGSEGV && signal->code != LINUX_SI_KERNEL) ||
                     (signal->signal == LINUX_SIGBUS && signal->code != LINUX_BUS_ADRALN);
    if (signal->has_trap) {
        regs->trapno = signal->trapno;
        regs->error = signal->error;
    } else if (page_fault) {
        regs->trapno = TRAP_PF;
        regs->error = PF_USER | (signal->code == LINUX_SEGV_ACCERR ? PF_PROTECTION : 0);
    } else if (signal->signal == LINUX_SIGSEGV) {
        regs->trapno = TRAP_GP;
    } else if (signal->signal == LINUX_SIGBUS) {
        regs->trapno = TRAP_AC;
    } else if (signal->signal == LINUX_SIGILL) {
        regs->trapno = TRAP_UD;
    } else if (signal->signal == LINUX_SIGTRAP) {
        regs->trapno = signal->code == LINUX_SI_KERNEL ? TRAP_BP : TRAP_DB;
    } else if (signal->signal == LINUX_SIGFPE) {
        regs->trapno = signal->code == LINUX_FPE_INTDIV || signal->code == LINUX_FPE_INTOVF ? TRAP_DE : TRAP_MF;
    }
    if (regs->trapno == TRAP_PF) regs->cr2 = signal->address;
    // The CPU sets RF in the EFLAGS it saves for a fault (the frame shows the instruction), not
    // for a trap (past it: #DB, #BP, #OF).
    enum { RFLAGS_RF = 0x10000, TRAP_OF = 4 };
    if (regs->trapno != TRAP_DB && regs->trapno != TRAP_BP && regs->trapno != TRAP_OF) regs->rflags |= RFLAGS_RF;
}

static X86ShadowSignal exception_signal(X86ShadowSpace *engine, const X86Exception *exception, uintptr_t pc) {
    switch (exception->kind) {
    case X86_EXCEPTION_DIVIDE:
        return (X86ShadowSignal){.signal = LINUX_SIGFPE, .code = LINUX_FPE_INTDIV, .address = pc};
    case X86_EXCEPTION_BREAKPOINT:
        return (X86ShadowSignal){.signal = LINUX_SIGTRAP, .code = LINUX_SI_KERNEL, .after = 1};
    case X86_EXCEPTION_INVALID_OPCODE:
        return (X86ShadowSignal){.signal = LINUX_SIGILL, .code = LINUX_ILL_ILLOPN, .address = pc};
    case X86_EXCEPTION_PAGE_FAULT: {
        if (exception->unbacked)
            return (X86ShadowSignal){.signal = LINUX_SIGBUS, .code = LINUX_BUS_ADRERR, .address = exception->address};
        if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
        int mapped = guest_mapped(engine, exception->address);
        if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
        unsigned error = 4u | (mapped ? 1u : 0) | (exception->write ? 2u : 0) | (exception->fetch ? 16u : 0);
        return (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = mapped ? LINUX_SEGV_ACCERR : LINUX_SEGV_MAPERR,
                                 .address = exception->address, .has_trap = 1, .trapno = 14, .error = error};
    }
    case X86_EXCEPTION_ALIGNMENT:
        return (X86ShadowSignal){.signal = LINUX_SIGBUS, .code = LINUX_BUS_ADRALN, .address = exception->address};
    case X86_EXCEPTION_FLOATING_POINT:
        return (X86ShadowSignal){.signal = LINUX_SIGFPE, .code = fp_code(exception->fp_exceptions), .address = pc};
    case X86_EXCEPTION_GENERAL_PROTECTION:
    default:
        return (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = LINUX_SI_KERNEL};
    }
}

int x86_shadow_catch_exception(X86ThreadState *state, GuestContext *regs, const X86Exception *exception) {
    X86ShadowSpace *engine = state->engine;
    // Only translated code's exceptions are the guest's; the memory map is looked at for those.
    if (!engine->host.safe_point || !in_bank(engine, regs->rip)) return 0;
    X86ShadowSignal signal = exception_signal(engine, exception, regs->rip);
    return x86_shadow_catch_fault(state, regs, &signal);
}

// The guest instruction whose translation faulted at host PC `pc`, and the guest RIP the fault is
// reported at: the instruction's, or the next one's for a trap reported `after` it. 0 when the
// fault was not at the start of an instruction's translation (there the registers need not be the
// guest's), or when the block is gone. Translates the block again, with the request that made it,
// to find its instructions.
// The block whose code holds host PC `pc`: a kept one, the transient one, or (`forgotten`) one
// forgotten since a thread entered it that can be translated again (from the bytes it was made from,
// X86Block.source, or the guest's code as it is now, which must still be there); or a block of a
// shared bank that this process keeps no record of (share_block_at_locked). Called with the
// engine's lock held.
static const X86Block *block_holding_locked(X86ShadowSpace *engine, uintptr_t pc, int forgotten) {
    const X86Block *kept = indexed_block_at(engine, pc, 0);
    if (kept) return kept;
    const X86Block *transient = &engine->transient;
    if (transient->code_bytes && pc - (transient->shadow_pc - X86_BLOCK_HEADER_BYTES) < transient->code_bytes)
        return transient;
    size_t avail = 0;
    unsigned perms;
    const X86Block *b = forgotten ? indexed_block_at(engine, pc, 1) : NULL;
    if (b && (b->source || (exec_region(engine, b->guest_rip, &avail, &perms) && avail >= b->guest_bytes))) return b;
    return share_block_at_locked(engine, pc);
}

// Translates `found` again, with the request that made it, for its instructions' boundaries and
// its fault fixups (either may be NULL): 0, or -1.
static int translate_again_locked(X86ShadowSpace *engine, const X86Block *found, X86InsnBoundary *boundaries, X86FaultFixup *fixups,
                                  X86TranslateResult *res) {
    size_t bank_idx = 0;
    while (bank_idx < engine->bank_count && found->shadow_pc - (uintptr_t)engine->banks[bank_idx] >= X86_BANK_BYTES)
        ++bank_idx;
    if (bank_idx == engine->bank_count) return -1;
    uintptr_t base = found->shadow_pc - X86_BLOCK_HEADER_BYTES;
    X86TranslateRequest req =
        block_request(engine, bank_idx, base, found->guest_rip, found->guest_bytes, found->immutable, found->checked);
    if (found->source) req.bytes = found->source;
    req.single_instruction = found->single;
    req.boundaries = boundaries;
    req.fixups = fixups;
    if (x86_64_translate_block(&req, res)) return -1;
    free(res->code);
    return 0;
}

// The guest instruction whose translation faulted at host PC `pc`, and the guest RIP the fault is
// reported at: the instruction's, or the next one's for a trap reported `after` it. 0 when the
// fault was not at the start of an instruction's translation (there the registers need not be the
// guest's), or when the block is gone. Translates the block again, with the request that made it,
// to find its instructions.
static int find_instruction(X86ShadowSpace *engine, X86ThreadState *state, uintptr_t pc, int after, uint64_t *guest_rip) {
    x86_shadow_lock(engine);
    // Code the engine emptied for reuse since the thread ran it is gone (recycle_locked).
    if (!code_alive(engine, state->epoch, pc)) {
        x86_shadow_unlock(engine);
        return 0;
    }
    const X86Block *found = block_holding_locked(engine, pc, 0);
    // The check of a block of a checked page read code the guest unmapped meanwhile (the block is
    // forgotten by then): the first instruction's fault, once the guest registers the check set
    // aside are back (X86_CHECK_SPILL).
    const X86Block *check = found ? found : indexed_block_at(engine, pc, 1);
    if (check && check->checked && !after &&
        pc - (check->shadow_pc - X86_BLOCK_HEADER_BYTES) - check->check_offset < (uintptr_t)(check->check_end - check->check_offset)) {
        if (x86_rip_compat(check->guest_rip)) { // RCX in r11 (emit_source_check)
            state->saved_rcx = state->saved_r11;
        } else {
            const uint64_t *spill = (const uint64_t *)(uintptr_t)state->saved_rsp;
            state->saved_rcx = spill[0];
            state->saved_rax = spill[1];
            state->saved_rdx = spill[2];
            state->saved_rsp += X86_CHECK_SPILL;
        }
        *guest_rip = block_start(check);
        x86_shadow_unlock(engine);
        return 1;
    }
    // A block forgotten since the thread entered it (code that changed, forget_block): translated
    // again from the bytes it was made from, which gives the block's boundaries only where the
    // change left the bytes before the instruction alone.
    if (!found) found = block_holding_locked(engine, pc, 1);
    int precise = 0;
    X86InsnBoundary boundaries[X86_MAX_BLOCK_INSNS + 1];
    X86FaultFixup fixups[X86_MAX_BLOCK_FIXUPS];
    X86TranslateResult res;
    if (found && !translate_again_locked(engine, found, boundaries, fixups, &res)) {
        size_t offset = pc - (found->shadow_pc - X86_BLOCK_HEADER_BYTES);
        for (size_t i = 0; i + 1 < res.boundary_count && !precise; ++i) {
            const X86InsnBoundary *at = &boundaries[i], *next = &boundaries[i + 1];
            size_t guest_length = (size_t)next->guest_offset - at->guest_offset;
            if (!after && at->shadow_offset == offset) {
                *guest_rip = block_start(found) + at->guest_offset;
                precise = 1;
            } else if (after && at->shadow_offset + guest_length == offset &&
                       (size_t)next->shadow_offset - at->shadow_offset == guest_length) {
                // A trap of an instruction copied as it is: the guest's registers are past it.
                *guest_rip = block_start(found) + next->guest_offset;
                precise = 1;
            }
        }
        // Inside an instruction's translation, where it accesses the guest's memory with guest
        // registers set aside (X86FaultFixup): those come back, and RSP is the guest's.
        for (size_t i = 0; i < res.fixup_count && !precise && !after; ++i) {
            const X86FaultFixup *f = &fixups[i];
            if (f->shadow_offset != offset) continue;
            uint64_t *regs = &state->saved_rax; // rax to r15, in encoding order
            for (unsigned r = 0; r < f->restore_count; ++r) {
                const X86FixupRestore *from = &f->restore[r];
                uint64_t value;
                switch (from->kind) {
                case X86_RESTORE_STAGE: value = state->stage[from->disp]; break;
                case X86_RESTORE_LESS: value = regs[from->reg] - regs[from->disp & 15]; break;
                case X86_RESTORE_COPY: value = regs[from->disp & 15]; break;
                case X86_RESTORE_HOLD:
                    value = state->window_words ? state->window_words[(unsigned)(from->disp / 8) % X86_WINDOW_WORDS] : 0;
                    break;
                case X86_RESTORE_UNBASE: value = regs[from->reg] - (state->window ? state->window->base : 0); break;
                default: memcpy(&value, (const void *)(uintptr_t)(state->saved_rsp + (uint64_t)(int64_t)from->disp), 8);
                }
                regs[from->reg] = value;
            }
            state->saved_rsp += (uint64_t)(int64_t)f->rsp_adjust;
            *guest_rip = block_start(found) + f->guest_offset;
            precise = 1;
        }
    }
    x86_shadow_unlock(engine);
    return precise;
}

// The guest instruction whose translation holds host address `fip`, a block's (the last that
// starts at or before it), 0 for none; and *fop its FOP, (opcode & 7) << 8 | ModRM, when it is an
// x87 instruction with a ModRM, else -1.
static uint64_t guest_insn_holding_locked(X86ShadowSpace *engine, uintptr_t fip, int *fop) {
    *fop = -1;
    const X86Block *found = block_holding_locked(engine, fip, 1);
    X86InsnBoundary boundaries[X86_MAX_BLOCK_INSNS + 1];
    X86TranslateResult res;
    if (!found || translate_again_locked(engine, found, boundaries, NULL, &res)) return 0;
    size_t offset = fip - (found->shadow_pc - X86_BLOCK_HEADER_BYTES), at = 0;
    int any = 0;
    for (size_t i = 0; i + 1 < res.boundary_count && boundaries[i].shadow_offset <= offset; ++i)
        at = boundaries[i].guest_offset, any = 1;
    if (!any) return 0;
    uint64_t guest = block_start(found) + at;
    // Its bytes, as the block was translated from (translate_again_locked reads them so too).
    const unsigned char *code = found->source;
    if (!code) code = guest_memory_data(engine->host.memory, block_start(found));
    X86Decoded d;
    int compat = x86_rip_compat(found->guest_rip);
    if (code && at < found->guest_bytes &&
        !(compat ? x86_decode_compat : x86_decode)(code + at, found->guest_bytes - at, &d) && !d.has_vex && d.map == 0 &&
        (d.opcode & 0xf8u) == 0xd8 && d.has_modrm)
        *fop = (int)((d.opcode & 7u) << 8 | d.modrm);
    return guest;
}

// The x87's last instruction pointer (FIP) in the thread state's image, which the CPU set to the
// translated code's address, becomes the guest instruction's whose translation that is (the last
// that starts at or before it), as the guest's images and signal frames show it, and a FOP of it
// (which the translation may encode with another ModRM) the guest instruction's. An FIP that is
// not translated code's (the guest's own, loaded with FLDENV or FXRSTOR, or none) stays. A guest of
// AMD's (X86ThreadState.x87_capture) has the guest's own in the image while FSW.ES is clear (the exit
// stub puts in what translated code noted, shadow_entry.S, x86_save_vector), and the CPU's, a
// translated FIP, only with ES set.
void x86_shadow_guest_fip(X86ThreadState *state) {
    X86ShadowSpace *engine = state->engine;
    unsigned char *image = x86_xsave_area(state);
    uint64_t xstate_bv, fip;
    memcpy(&xstate_bv, image + 512, 8);
    memcpy(&fip, image + 8, 8); // FXSAVE64's layout: a 64-bit FIP
    if (!(xstate_bv & 1) || !fip || !in_bank(engine, (uintptr_t)fip)) return;
    x86_shadow_lock(engine);
    int fop = -1;
    uint64_t guest = guest_insn_holding_locked(engine, (uintptr_t)fip, &fop);
    x86_shadow_unlock(engine);
    if (!guest) return;
    memcpy(image + 8, &guest, 8);
    uint16_t old_fop;
    memcpy(&old_fop, image + 6, 2);
    if (fop >= 0 && (old_fop || state->x87_capture)) {
        uint16_t value = (uint16_t)fop;
        memcpy(image + 6, &value, 2);
    }
}

// --debug shadow-faults: each fault of translated code the engine hands to the guest goes to stderr,
// with what the engine knows of the page it names: whether it watches the page for writes or
// released it (release_page_locked), and the guest's permissions there.
static void trace_fault(X86ShadowSpace *engine, const X86ThreadState *state, uintptr_t pc, const X86ShadowSignal *signal) {
    uint64_t page = signal->address & ~(uint64_t)(X86_PAGE_SIZE - 1);
    x86_shadow_lock(engine);
    int watch = shadow_watch_page_state(&engine->watch, page), watched = watch == 1, released = watch == 2;
    const GuestMemory *memory = engine->host.memory;
    const GuestRegion *holder = guest_region_find(memory, signal->address);
    int mapped = holder != NULL;
    unsigned permissions = holder ? holder->permissions : 0;
    x86_shadow_unlock(engine);
    fprintf(stderr,
            "vmia-x86-shadow: fault: signal %d code %d address %#llx at host PC %#llx, guest RIP %#llx%s; "
            "the page is %s, %s, guest permissions %#x\n",
            signal->signal, signal->code, (unsigned long long)signal->address, (unsigned long long)pc,
            (unsigned long long)state->saved_rip, signal->precise ? "" : " (not at a guest instruction)",
            watched ? "watched" : released ? "released" : "not watched", mapped ? "mapped" : "unmapped", permissions);
}

// ---- Diverting threads toward safe points (x86_shadow_divert_threads) ------------------------
//
// (refactor/perf-shadow.md, step 12.)
//
// A host whose threads cannot be single-stepped (Windows: a single step builds an exception frame
// below the guest's RSP) and whose blocks therefore polled for safe points at every entry pauses
// the thread instead, and the engine unlinks the block the thread is paused in: each direct exit's
// `jmp` or `jcc` goes back to its stub, and its inline target site's A to the site's learn stub
// and B to its hit stub (shadow_emit.c), each one aligned 4-byte store, as linking makes them.
// Every way out of the block then leads to the engine, which stops the thread at its safe point;
// the stubs link the block again for the threads that pass later. No thread links anything until
// the diverted ones got there (engine->diverting), so another thread cannot link a way out back
// before the diverted one took it. A thread paused where its block's exits are behind it (in the
// lookup of its indirect branch, from where the cell or the table take it to the next block) or
// between blocks is left to run a little and paused again; one in a block of code that changes
// (mutable) too, until it is in one that does not, or has polled its way to the safe point.

// The block whose code holds `pc`, and the request that made it (find_instruction). A shared block
// the process forgot as it left sharing (share_leave_locked) is one too, with its bytes as they
// were: a thread of the process may still run it until it leaves (stop_in_shared_locked).
static const X86Block *block_at_locked(X86ShadowSpace *engine, uintptr_t pc, X86TranslateRequest *req) {
    const X86Block *found = block_holding_locked(engine, pc, 0);
    if (!found) {
        const X86Block *left = indexed_block_at(engine, pc, 1);
        if (left && left->shared && left->source) found = left;
    }
    if (found && found->transient) found = NULL;
    size_t bank_idx = 0;
    while (found && bank_idx < engine->bank_count &&
           found->shadow_pc - (uintptr_t)engine->banks[bank_idx] >= X86_BANK_BYTES)
        ++bank_idx;
    if (!found || bank_idx == engine->bank_count) return NULL;
    *req = block_request(engine, bank_idx, found->shadow_pc - X86_BLOCK_HEADER_BYTES, found->guest_rip, found->guest_bytes,
                         found->immutable, found->checked);
    if (found->source) req->bytes = found->source;
    return found;
}

// A thread paused in a shared block. The block's exits are every process's: unlinked, another
// process's thread could link them again before this one took them, and this one would run on
// without ever reaching the engine (its process's `diverting` stops only its own links). So they stay,
// and the thread is stopped where it is instead (stop_at, as x86_shadow_steer stops one at a block
// entry), when it is paused at the start of a guest instruction's translation, where every guest
// register is the guest's (find_instruction): its registers are taken, made the guest's at that
// instruction in the thread state, and the thread is sent to the engine. Elsewhere in the block (in
// an instruction's translation, the lookup after the block, a stub) it is left to run a little and
// paused again. A host without the paused thread's registers leaves it to poll, as code that changes
// does. Shared code costs nothing for it while no thread is stopped: its translation is the same.
// 1 when the thread is on its way to the engine, 0 when it is to be paused again later.
static int stop_in_shared_locked(X86ShadowSpace *engine, X86ThreadState *state, uintptr_t pc, X86TranslateRequest *req,
                                 const X86Block *b) {
    if (!engine->host.paused_registers || !engine->host.set_paused_registers) return 0;
    X86InsnBoundary boundaries[X86_MAX_BLOCK_INSNS + 1];
    X86TranslateResult res;
    req->boundaries = boundaries;
    if (x86_64_translate_block(req, &res)) return 0;
    free(res.code);
    size_t offset = pc - req->shadow_base;
    for (size_t i = 0; i + 1 < res.boundary_count; ++i) {
        if (boundaries[i].shadow_offset != offset) continue;
        GuestContext regs;
        if (engine->host.paused_registers(state, &regs)) return 0;
        stop_at(state, &regs, block_start(b) + boundaries[i].guest_offset);
        if (engine->host.set_paused_registers(state, &regs)) return 0;
        ++engine->stats.diversions;
        ++engine->stats.shared_diversions;
        return 1;
    }
    return 0;
}

// Unlinks the block of the thread paused at `pc`, as above: 1 when the thread is on its way to the
// engine, 0 when it is to be paused again later. A thread in shared code is stopped where it is
// instead (stop_in_shared_locked).
static int divert_locked(X86ShadowSpace *engine, X86ThreadState *state, uintptr_t pc) {
    // It got there meanwhile, or it is in the engine's code, which checks before it runs code again.
    if (!__atomic_load_n(&state->safe_point, __ATOMIC_SEQ_CST) || !__atomic_load_n(&state->running, __ATOMIC_SEQ_CST))
        return 1;
    if (!in_bank(engine, pc) || !code_alive(engine, state->epoch, pc)) return 0;
    X86TranslateRequest req;
    const X86Block *b = block_at_locked(engine, pc, &req);
    if (!b || req.poll_safe_points) return 0;
    if (b->shared) return stop_in_shared_locked(engine, state, pc, &req, b);
    X86TranslateResult res;
    if (x86_64_translate_block(&req, &res)) return 0;
    uintptr_t base = req.shadow_base;
    size_t offset = pc - base;
    int done = 1;
    if (offset < res.stub_offset && !(res.inline_link_offset && offset > res.inline_link_offset)) {
        // Before every way out: each goes back as the block was made, B to its hit stub, and a
        // skipped compare (skip_compare) compares again, so that A takes the thread to its stub.
        for (size_t i = 0; i < res.exit_count; ++i) {
            if (!res.exits[i].patchable) continue;
            size_t at = res.exits[i].patch_offset + X86_BLOCK_HEADER_BYTES;
            int32_t made, now;
            memcpy(&made, res.code + at, 4);
            memcpy(&now, (const void *)(base + at), 4);
            if (made != now) set_code32(engine, base + at, made);
        }
        if (res.inline_link_offset) {
            int32_t made, to_stub = (int32_t)(res.inline_hit_stub_offset - (res.inline_link_offset + 5));
            memcpy(&made, res.code + res.inline_learn_offset + 1, 4);
            set_code32(engine, base + res.inline_learn_offset + 1, made);
            set_code32(engine, base + res.inline_link_offset + 1, to_stub);
            size_t compare = x86_64_inline_compare((uintptr_t)res.code + res.inline_learn_offset).word - (uintptr_t)res.code;
            memcpy(&made, res.code + compare, 4);
            if (memcmp(&made, (const void *)(base + compare), 4)) set_code32(engine, base + compare, made);
        }
        size_t site_bank = find_site_bank(engine, base);
        if (site_bank < engine->bank_count) {
            for (DirectPatch *p = engine->bank_out_patches[site_bank], *next; p; p = next) {
                next = p->s_next;
                if (p->patch_site - base < b->code_bytes) remove_patch(engine, p);
            }
        }
        if (!__atomic_exchange_n(&state->diverted, 1, __ATOMIC_SEQ_CST)) __atomic_add_fetch(&engine->diverting, 1, __ATOMIC_SEQ_CST);
        ++engine->stats.diversions;
    } else if (offset < res.stub_offset || (b->checked && offset >= res.check_offset)) {
        done = 0; // past B in the lookup, or inside emit_source_check: retry on next tick
    }
    free(res.code);
    return done;
}

int x86_shadow_divert_threads(X86ShadowSpace *engine) {
    if (!engine->host.pause_thread) return 0;
    int again = 0;
    // A thread that leaves sharing waits for the others with the memory locked for writing
    // (share_changed_locked), which it does not change meanwhile: the memory's lock would never come,
    // and is not needed. The engine's lock taken, the flag says whether that thread still waits.
    //
    // So the diverter never waits for the memory's lock, which may also be queued behind a thread
    // that asks for it for writing and then leaves sharing: it looks at the flag (with the engine's
    // lock, under which that thread sets it); else it takes the memory's lock if it can at once
    // (try_lock_memory); else it sleeps a millisecond, holding nothing, and looks again. The
    // engine's lock it does wait for: no thread that holds it waits for the diverter but in
    // wait_for_threads_locked, which lets go of it to wait.
    int memory_held = 0;
    for (;;) {
        if (__atomic_load_n(&engine->share_x86.leaving_with_memory, __ATOMIC_SEQ_CST)) {
            lock_engine(engine);
            if ((memory_held = __atomic_load_n(&engine->share_x86.leaving_with_memory, __ATOMIC_SEQ_CST))) break;
            kernel_mutex_unlock(&engine->lock);
        }
        if (!engine->host.lock_memory || !engine->host.try_lock_memory) {
            x86_shadow_lock(engine); // a host that cannot try: as any other thread
            break;
        }
        if (engine->host.try_lock_memory(engine->host.context)) {
            lock_engine(engine);
            break;
        }
        pause_unlocked(engine);
    }
    for (X86ThreadState *t = engine->threads; t; t = t->next_thread) {
        if (!__atomic_load_n(&t->safe_point, __ATOMIC_SEQ_CST) || __atomic_load_n(&t->diverted, __ATOMIC_SEQ_CST) ||
            !__atomic_load_n(&t->running, __ATOMIC_SEQ_CST))
            continue;
        uintptr_t pc = engine->host.pause_thread(t);
        if (!pc) {
            ++again;
            continue;
        }
        if (!divert_locked(engine, t, pc)) ++again;
        engine->host.resume_thread(t);
    }
    if (memory_held) kernel_mutex_unlock(&engine->lock);
    else x86_shadow_unlock(engine);
    return again;
}

// The address an instruction without a ModRM memory operand faulted at, in a chunked window, from
// the guest's registers (the fault's fixup put back those the translation had set aside): its
// first operand the guest has not mapped, in the order it accesses them, or else the last (one it
// may not write). String instructions (where a REP one got to), XLAT, MOV moffs, MASKMOVDQU,
// ENTER's frame pointers and LEAVE's [rbp]. 0: not one of them.
static int implicit_operand_address(X86ShadowSpace *engine, const X86Decoded *d, const unsigned char *raw,
                                    const X86ThreadState *state, uint64_t *address) {
    uint64_t candidates[31];
    unsigned count = 0;
    uint8_t op = d->opcode;
    if (d->map == 1 && op == 0xf7u) { // MASKMOVQ, (V)MASKMOVDQU
        candidates[count++] = state->saved_rdi;
    } else if (d->has_vex || d->map != 0) {
        return 0;
    } else if (op >= 0xa4u && op <= 0xafu && op != 0xa8u && op != 0xa9u) { // MOVS .. SCAS
        if (op <= 0xa7u || op == 0xacu || op == 0xadu) candidates[count++] = state->saved_rsi;
        if (op != 0xacu && op != 0xadu) candidates[count++] = state->saved_rdi;
    } else if (op == 0xd7u) { // XLAT
        candidates[count++] = state->saved_rbx + (state->saved_rax & 0xffu);
    } else if (op >= 0xa0u && op <= 0xa3u) { // MOV moffs
        uint64_t at = 0;
        memcpy(&at, raw + d->imm_pos, d->imm_size < 8 ? d->imm_size : 8);
        candidates[count++] = at;
    } else if (op == 0xc8u) { // ENTER: the frame pointers it pushes, below rbp
        unsigned level = raw[d->imm_pos + 2] & 31u;
        for (unsigned i = 1; i < level; ++i) candidates[count++] = state->saved_rbp - 8 * i;
    } else if (op == 0xc9u) { // LEAVE
        candidates[count++] = state->saved_rbp;
    } else {
        return 0;
    }
    if (!count) return 0;
    if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
    unsigned at = 0;
    while (at + 1 < count && guest_mapped(engine, candidates[at])) ++at;
    if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
    *address = candidates[at];
    return 1;
}

// A chunked window's page fault (or #GP) at the instruction at state->saved_rip, whose registers the
// state holds: the address its ModRM memory operand names, as the guest computes it (one based on
// RSP, or none such: the host's, which the host converted). An address no chunk can have (past the
// guest's 47 bits, not canonical) is Linux's #GP: SI_KERNEL, at no address.
static void window_fault_address(X86ShadowSpace *engine, X86ThreadState *state, X86ShadowSignal *signal) {
    const GuestMemory *memory = engine->host.memory;
    unsigned char raw[15];
    size_t length = 0;
    if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
    length = guest_memory_piece_prefix(memory, (GuestAddress){state->saved_rip}, sizeof raw, GUEST_EXEC);
    if (length) guest_memory_read(memory, state->saved_rip, raw, length);
    if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
    X86Decoded d;
    if (!length || x86_decode_as(raw, length, &d, x86_shadow_decode_mode(&engine->host, 0))) return;
    uint64_t address;
    if (!implicit_operand_address(engine, &d, raw, state, &address)) {
        if (!d.has_modrm || (d.modrm >> 6) == 3) return;
        int base = d.is_rip_rel ? -1 : !d.has_sib ? (int)((d.modrm & 7u) | (d.ext & 1u) << 3)
                                     : (d.modrm >> 6) == 0 && (d.sib & 7u) == 5 ? -1 : (int)((d.sib & 7u) | (d.ext & 1u) << 3);
        if (base == 4) return;
        address = x86_insn_operand_address(&d, raw, state, state->saved_rip + d.len);
    }
    uint64_t top = address >> (GUEST_WINDOW_ADDRESS_BITS - 1);
    if (top && top != (UINT64_MAX >> (GUEST_WINDOW_ADDRESS_BITS - 1))) {
        *signal = (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = LINUX_SI_KERNEL, .precise = 1, .has_trap = 1,
                                    .trapno = 13};
        return;
    }
    if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
    int mapped = guest_mapped(engine, address);
    if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
    signal->address = address;
    signal->code = mapped ? LINUX_SEGV_ACCERR : LINUX_SEGV_MAPERR;
    if (signal->has_trap && signal->trapno == 14) signal->error = (signal->error & ~1u) | (mapped ? 1u : 0u);
    else signal->has_trap = 0;
}

uintptr_t x86_64_shadow_safe_point(X86ThreadState *state) {
    X86ShadowSpace *engine = state->engine;
    if (state->native_syscall) {
        state->native_syscall = 0;
        return x86_shadow_host_syscall(state, state->saved_rip);
    }
    x86_shadow_guest_fip(state); // as a signal frame the host may build shows it
    if (state->fault_pc) {
        X86ShadowSignal signal = {.signal = state->fault_signal, .code = state->fault_code,
                                  .address = state->fault_address, .after = state->fault_after,
                                  .has_trap = state->fault_has_trap, .trapno = state->fault_trapno,
                                  .error = state->fault_error};
        uintptr_t pc = state->fault_pc;
        state->fault_pc = 0;
        if (!in_bank(engine, pc)) {
            state->saved_rip = (uint64_t)pc;
            signal.precise = 1;
        } else {
            signal.precise = find_instruction(engine, state, pc, signal.after, &state->saved_rip);
        }
        // A fault whose si_addr is its instruction's address (SIGILL, SIGFPE) was reported with
        // the host's: the guest's is the one it sees.
        if (signal.precise && !signal.after && signal.address == pc) signal.address = state->saved_rip;
        // In a chunked guest window the host's fault is at a host address the guest's operand led to,
        // where nothing may be the guest's (the slot that faults, the table's guard): the guest's
        // address is its operand's.
        // A slot window's operands address the host through a register too (X86_WINDOW_SLOT).
        // The host reported a host address, the guest's where the window holds it, and an operand's
        // guest address in place of that where window_fault_address finds one.
        int by_delta = guest_window_chunked(&engine->host.window) || engine->host.window_slot;
        if (engine->host.window_slot && guest_window_holds(&engine->host.window, (uintptr_t)signal.address))
            signal.address = guest_window_guest(&engine->host.window, (uintptr_t)signal.address);
        if (by_delta && signal.signal == LINUX_SIGSEGV && signal.precise && !signal.after)
            window_fault_address(engine, state, &signal);
        // What the guest has not mapped, the host may have: a guest window's reservation, or the
        // worker's own memory above the arena, where native guest code can jump. The host reports
        // it as protected; Linux reports it as not mapped.
        if (signal.signal == LINUX_SIGSEGV && signal.code == LINUX_SEGV_ACCERR) {
            if (engine->host.lock_memory) engine->host.lock_memory(engine->host.context);
            int mapped = guest_mapped(engine, signal.address);
            if (engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
            if (!mapped) {
                signal.code = LINUX_SEGV_MAPERR;
                signal.error &= ~1u; // the page fault's P bit: no page there
            }
        }
        if (engine->trace_faults) trace_fault(engine, state, pc, &signal);
        note_site(engine, state->saved_rip, SITE_FAULT, (unsigned)signal.signal);
        if (gdb_rsp_active()) x86_gdb_stop(engine, state, signal.signal, 0);
        engine->host.safe_point(state, &signal);
    } else {
        __atomic_store_n(&state->safe_point, 0, __ATOMIC_SEQ_CST);
        // A safe point at the instruction the guest steps (a kick that came as its block was
        // entered: a tracer's PTRACE_SINGLESTEP from a stop in a system call) is before it ran: a
        // CPU takes the interrupt first, and raises no #DB. It runs alone next, then the SIGTRAP.
        if (state->step_pending && thread_block_id(state) == state->step_from) state->step_pending = 0;
        arrived(engine, state);
        if (engine->host.safe_point) engine->host.safe_point(state, NULL);
    }
    return continue_at(engine, state, 0);
}

// The blocks with bytes in [start, start + size) go, and the direct branches linked to them are
// undone. `fixed`: the range holds code that cannot change (holds_code), the only code blocks of
// which are immutable (translate_locked), and so the only code links lead to (link_block,
// learn_site). Without it, the range's blocks are all of code that may change, listed by page: a
// JIT that gives its code space back (madvise, mprotect) costs what its pages hold, not a walk of
// every block and link.
static void invalidate_range_locked(X86ShadowSpace *engine, uint64_t start, uint64_t size, int fixed) {
    if (!size) return;
    uint64_t end = start + size;
    if (end < start) end = UINT64_MAX;
    hybrid_drop_range_locked(engine, start, end);
    if (!fixed) {
        drop_code_locked(engine, start, size);
        return;
    }
    shadow_translations_stale(&engine->translations, start, end);

    if (engine->max_block_end != 0 && start < engine->max_block_end && end > engine->min_block_rip &&
        code_region_may_overlap(engine, start, end)) {
        // Evict all blocks overlapping [start, end) from exact map and lock-free table.
        // forget_block() unpatches every incoming direct branch via b->in_patches in O(in-degree)
        // and empties the block's key so indirect cells miss from now on.
        for (X86Block *b = engine->all_blocks, *next; b; b = next) {
            next = b->next_all;
            if (block_start(b) < end && block_start(b) + b->guest_bytes > start) {
                forget_block(engine, b);
                ++engine->stats.invalidations;
            }
        }
    }
}

// Whether [start, start + size) holds executable guest memory. The callers of the hook (core/mm/mm.c)
// hold the memory locked for writing, with the region list as it was before the change.
// CODE when it does, and FIXED_CODE too when some of it cannot change (neither writable nor
// shared: what immutable blocks come from, translate_locked).
enum { HOLDS_CODE = 1, HOLDS_FIXED_CODE = 2 };
static unsigned holds_code(X86ShadowSpace *engine, uint64_t start, size_t size) {
    const GuestMemory *memory = engine->host.memory;
    unsigned holds = 0;
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    for (const GuestRegion *r = guest_region_overlapping(memory, start, end, NULL); r;
         r = guest_region_overlapping(memory, start, end, r)) {
        if (r->permissions & GUEST_EXEC) {
            holds |= HOLDS_CODE;
            if (!(r->permissions & (GUEST_WRITE | GUEST_SHARED))) return HOLDS_CODE | HOLDS_FIXED_CODE;
        }
    }
    return holds;
}

#define COMPAT_ADDRESS_LIMIT (UINT64_C(1) << 32)
static void compat_mapping_changed_locked(X86ShadowSpace *engine, uint64_t start, uint64_t end) {
    uint64_t epoch = __atomic_load_n(&engine->compat_memory_epoch, __ATOMIC_RELAXED);
    engine->compat_mapping_history[epoch % X86_COMPAT_MAPPING_HISTORY] = (X86CompatMappingChange){start, end};
    __atomic_store_n(&engine->compat_memory_epoch, epoch + 1, __ATOMIC_RELEASE);
}

size_t x86_shadow_compat_mapping_changes(X86ShadowSpace *engine, uint64_t *epoch, X86CompatMappingChange *changes) {
    if (*epoch == __atomic_load_n(&engine->compat_memory_epoch, __ATOMIC_ACQUIRE)) return 0;
    lock_engine(engine);
    uint64_t current = __atomic_load_n(&engine->compat_memory_epoch, __ATOMIC_RELAXED);
    uint64_t count = current - *epoch;
    // A thread that missed the retained history must discard all of its cached mappings.
    if (count > X86_COMPAT_MAPPING_HISTORY) {
        changes[0] = (X86CompatMappingChange){0, COMPAT_ADDRESS_LIMIT};
        count = 1;
    } else {
        for (uint64_t i = 0; i < count; ++i)
            changes[i] = engine->compat_mapping_history[(*epoch + i) % X86_COMPAT_MAPPING_HISTORY];
    }
    *epoch = current;
    kernel_mutex_unlock(&engine->lock);
    return (size_t)count;
}

// Native translations only derive from executable memory. The compatibility CPU also
// caches data mappings and must retire any cached mapping overlapping a guest change.
static void invalidate_range(void *backend, uint64_t start, size_t size) {
    X86ShadowSpace *engine = backend;
    if (engine->host.run_compat && size && start < COMPAT_ADDRESS_LIMIT) {
        uint64_t end = size < COMPAT_ADDRESS_LIMIT - start ? start + size : COMPAT_ADDRESS_LIMIT;
        lock_engine(engine);
        compat_mapping_changed_locked(engine, start, end);
        kernel_mutex_unlock(&engine->lock);
    }
    // The watches of the range end, and shared code a view of which the change may make writable
    // goes (shadow_watch_changed).
    int shared_watch = shadow_watch_has_shared(&engine->watch);
    if (!shared_watch && !shadow_code_bloom_may_contain(&engine->code_bloom, start, size)) return;
    int watched = !shadow_watch_idle(&engine->watch);
    unsigned code = holds_code(engine, start, size);
    if (!watched && !code) return;
    lock_engine(engine);
    if (code) {
        // Code this process shares changes first: the process leaves sharing before any of its
        // blocks would be forgotten (share_changed_locked).
        share_changed_locked(engine, start, size);
        invalidate_range_locked(engine, start, size, (code & HOLDS_FIXED_CODE) != 0);
    }
    if (watched) shadow_watch_changed(&engine->watch, start, size, 1);
    kernel_mutex_unlock(&engine->lock);
}

static void reset_all_locked(X86ShadowSpace *engine) {
    if (engine->host.run_compat)
        compat_mapping_changed_locked(engine, 0, COMPAT_ADDRESS_LIMIT);
    shadow_code_bloom_clear(&engine->code_bloom);
    engine->host.clear_tables(engine->table_entries, TABLE_ENTRY_BYTES + TABLE_BUCKET_BYTES);
    engine->bucket_bits = X86_BLOCK_BUCKET_FIRST_BITS;
    engine->bucketed = 0;
    // The process runs one thread (execve, its first clone): none looks for blocks without the lock.
    free_blocks(engine, &engine->all_blocks);
    free_blocks(engine, &engine->forgotten);
    free_host_pages(engine);
    for (size_t i = 0; i < X86_CODE_PAGE_BUCKETS; ++i)
        while (engine->code_pages[i]) {
            CodePage *next = engine->code_pages[i]->next;
            free_record(engine, engine->code_pages[i], sizeof(CodePage));
            engine->code_pages[i] = next;
        }
    for (size_t i = 0; i < engine->bank_count; ++i) {
        while (engine->bank_out_patches[i]) {
            DirectPatch *next = engine->bank_out_patches[i]->s_next;
            pool_free(engine, &engine->patch_pool, engine->bank_out_patches[i], sizeof(DirectPatch));
            engine->bank_out_patches[i] = next;
        }
    }
    shadow_slab_destroy(&engine->block_pool);
    shadow_slab_destroy(&engine->patch_pool);
    memset(engine->code_region_bits, 0, sizeof(engine->code_region_bits));
    hybrid_clear_locked(engine);
    shadow_watch_reset(&engine->watch);
    engine->min_block_rip = 0;
    engine->max_block_end = 0;
    // The banks go whole: the next program opens its own near its code, and a process a host fork
    // made copies none of the old ones' pages. The shared banks are the instance's and stay; their
    // headers are this process's again, and their cells empty.
    for (size_t i = engine->share.count; i < engine->bank_count; ++i)
        engine->host.release_code(engine->banks[i], X86_BANK_BYTES);
    __atomic_store_n(&engine->bank_count, engine->share.count, __ATOMIC_RELEASE);
    shadow_code_spaces_reset(&engine->spaces);
    engine->stats.shadow_bytes_used = engine->stats.bank_bytes_reserved = engine->stats.bank_bytes_committed = 0;
    engine->reset_epoch = engine->epoch;
    __atomic_store_n(&engine->epoch, engine->epoch + 1, __ATOMIC_RELEASE);
    share_reset_locked(engine);
}

void x86_shadow_reset_all(X86ShadowSpace *engine) {
    lock_engine(engine);
    reset_all_locked(engine);
    kernel_mutex_unlock(&engine->lock);
}

void x86_shadow_exec(X86ShadowSpace *engine) {
    lock_engine(engine);
    reset_all_locked(engine);
    // The table stays allocated for the next program; it starts with no entries.
    if (engine->ldt) memset(engine->ldt, 0, (size_t)engine->ldt_entries * sizeof(uint64_t));
    engine->ldt_entries = 0;
    kernel_mutex_unlock(&engine->lock);
}

// ---- The local descriptor table (modify_ldt) ----------------------------------------------------
//
// Descriptors as Linux's fill_ldt makes them from a user_desc: base and limit split as the CPU
// reads them, type (read_exec_only ^ 1) << 1 | contents << 2 | accessed, S, DPL 3, present
// = !seg_not_present, AVL = useable (0 in the old mode), L = lm, D = seg_32bit, G = limit_in_pages.

static uint64_t ldt_descriptor(const X86TlsDescriptor *desc, int old_mode) {
    uint32_t base = desc->base, limit = desc->limit, flags = desc->flags;
    uint32_t type = ((flags & X86_DESC_READ_EXEC_ONLY) ? 0u : 2u) | ((flags & X86_DESC_CONTENTS) >> 1 << 2) | 1u;
    uint32_t low = (limit & 0xffffu) | (base & 0xffffu) << 16;
    uint32_t high = ((base >> 16) & 0xffu) | type << 8 | 1u << 12 | 3u << 13 |
                    (uint32_t)!(flags & X86_DESC_SEG_NOT_PRESENT) << 15 | ((limit >> 16) & 0xfu) << 16 |
                    (uint32_t)(!old_mode && (flags & X86_DESC_USEABLE)) << 20 | (uint32_t)!!(flags & X86_DESC_LM) << 21 |
                    (uint32_t)!!(flags & X86_DESC_SEG_32BIT) << 22 | (uint32_t)!!(flags & X86_DESC_LIMIT_IN_PAGES) << 23 |
                    (base >> 24) << 24;
    return low | (uint64_t)high << 32;
}

int x86_shadow_ldt_base(const X86ThreadState *state, unsigned index, uint64_t *base) {
    const X86ShadowSpace *engine = state->engine;
    const uint64_t *table = __atomic_load_n(&engine->ldt, __ATOMIC_ACQUIRE);
    if (!table || index >= __atomic_load_n(&engine->ldt_entries, __ATOMIC_ACQUIRE)) return -1;
    uint64_t d = __atomic_load_n(&table[index], __ATOMIC_RELAXED);
    uint32_t type = (uint32_t)(d >> 40) & 0xfu, present = (uint32_t)(d >> 47) & 1u, s = (uint32_t)(d >> 44) & 1u,
             dpl = (uint32_t)(d >> 45) & 3u;
    // A data segment, or a code segment that can be read (type bit 3 code, bit 1 readable).
    if (!present || !s || dpl != 3 || ((type & 8u) && !(type & 2u))) return -1;
    *base = (uint32_t)(((d >> 16) & 0xffffffu) | ((d >> 56) & 0xffu) << 24);
    return 0;
}

int64_t x86_shadow_modify_ldt(X86ThreadState *state, const X86TlsDescriptor *desc, int old_mode, void *bytes,
                              size_t size) {
    X86ShadowSpace *engine = state->engine;
    lock_engine(engine);
    if (!desc) { // read_ldt
        size_t have = engine->ldt ? (size_t)engine->ldt_entries * sizeof(uint64_t) : 0;
        if (have > size) have = size;
        if (have) memcpy(bytes, engine->ldt, have);
        kernel_mutex_unlock(&engine->lock);
        return (int64_t)have;
    }
    uint32_t flags = desc->flags, contents = (flags & X86_DESC_CONTENTS) >> 1;
    int64_t result = 0;
    if (desc->entry < 0 || desc->entry >= X86_LDT_ENTRIES) result = -LINUX_EINVAL;
    // Contents 3 is a non-conforming code segment, which only the new mode may write, not present.
    else if (contents == 3 && (old_mode || !(flags & X86_DESC_SEG_NOT_PRESENT))) result = -LINUX_EINVAL;
    if (!result && !engine->ldt) {
        uint64_t *table = calloc(X86_LDT_ENTRIES, sizeof(uint64_t));
        if (!table) result = -LINUX_ENOMEM;
        else __atomic_store_n(&engine->ldt, table, __ATOMIC_RELEASE);
    }
    if (result) {
        kernel_mutex_unlock(&engine->lock);
        return result;
    }
    // LDT_empty, or an old-mode write of base and limit 0: the entry is cleared.
    int empty = (old_mode && !desc->base && !desc->limit) || x86_user_desc_empty(desc->base, desc->limit, flags);
    uint64_t value = empty ? 0 : ldt_descriptor(desc, old_mode);
    unsigned index = (unsigned)desc->entry;
    __atomic_store_n(&engine->ldt[index], value, __ATOMIC_RELAXED);
    if (index >= engine->ldt_entries) __atomic_store_n(&engine->ldt_entries, index + 1, __ATOMIC_RELEASE);
    // FS and GS keep the base they were loaded with until they are loaded again: Linux's
    // refresh_ldt_segments reloads DS and ES alone, whose bases the engine does not use.
    kernel_mutex_unlock(&engine->lock);
    return 0;
}

void x86_shadow_reset_with_polling(X86ShadowSpace *engine, int enabled) {
    lock_engine(engine);
    // The first clone changes how code is generated while retaining the current guest address space.
    shadow_watch_changed(&engine->watch, 0, UINT64_MAX, 1); // every watched page writable again
    reset_all_locked(engine);
    engine->host.poll_safe_points = enabled;
    share_fingerprint_set(engine);
    kernel_mutex_unlock(&engine->lock);
}

// The store at regs->rip, in translated code, decoded (arch/x86_64/store_decode.h): 0, or -1 when
// it is not one the engine can replay. Called with the engine's lock held.
static int decode_store(X86ShadowSpace *engine, const GuestContext *regs, const unsigned char (*xmm)[16], ArchStore *store) {
    uintptr_t pc = (uintptr_t)regs->rip;
    size_t bank = 0;
    while (bank < engine->bank_count && pc - (uintptr_t)engine->banks[bank] >= X86_BANK_BYTES) ++bank;
    // Only translated code: the engine's and the host's own C code take the release. The bytes after
    // the instruction may be past the bank's committed code.
    if (bank == engine->bank_count || engine->bank_retired[bank]) return -1;
    size_t offset = pc - (uintptr_t)engine->banks[bank];
    size_t used = engine->spaces.banks[bank].used;
    if (offset >= used) return -1;
    size_t available = used - offset;
    // In a linear window the machine's RSP is the host's, and a gs: operand the guest's address. A
    // chunked window's stores address the host (their operands' registers hold host addresses): the
    // store's address is the guest's of that.
    const GuestWindow *window = &engine->host.window;
    // A slot window's stores address the host as a chunked window's do.
    int by_delta = guest_window_chunked(window) || engine->host.window_slot;
    uint64_t base = by_delta ? 0 : window->base;
    X86StoreRegs store_regs = {
        .gpr = {regs->rax, regs->rcx, regs->rdx, regs->rbx, regs->rsp - base, regs->rbp, regs->rsi, regs->rdi,
                regs->r8, regs->r9, regs->r10, regs->r11, regs->r12, regs->r13, regs->r14, regs->r15},
        .rip = regs->rip,
        .xmm = xmm,
        .window = base != 0,
    };
    int error = x86_store_decode((const unsigned char *)pc, available < 15 ? available : 15, &store_regs, store);
    if (error || !by_delta) return error;
    if (!guest_window_holds(window, (uintptr_t)store->address)) return -1;
    store->address = guest_window_guest(window, (uintptr_t)store->address);
    return 0;
}

// Whether a write at `address` lands in the guest code of the block the thread runs at host PC `pc`:
// the block goes on as it was translated, but the CPU runs what follows the store as it is after
// it. Transient blocks are not looked at: a restarted instruction's (restart_after_write) ends
// with the instruction, whatever it writes. Called with the engine's lock held.
static int writes_running_block_locked(X86ShadowSpace *engine, uintptr_t pc, uint64_t address) {
    const X86Block *b = indexed_block_at(engine, pc, 0);
    return b && address - block_start(b) < b->guest_bytes;
}

// A write fault comes in a host signal handler, on a thread that may run translated code of an
// epoch another thread waits out with the memory locked for writing (share_changed_locked,
// wait_for_threads_locked): it must not wait for the memory's lock, yet what a write drops reads
// the memory map (forget_block), which a change of the address space edits meanwhile (a tree of
// regions whose nodes it frees: core/mm/gap_tree.h). So the fault takes the memory's read side if
// it can at once, or the thread holds the address space already (the host's try_lock_memory), and
// otherwise drops the code without reading the map (X86ShadowSpace.map_unlocked). 1: taken, to be
// let go with memory_done. With the engine's lock taken after it.
static int memory_now(X86ShadowSpace *engine) {
    int taken = engine->host.try_lock_memory ? engine->host.try_lock_memory(engine->host.context) != 0
                                             : !engine->host.lock_memory;
    lock_engine(engine);
    engine->map_unlocked = !taken;
    return taken;
}

static void memory_done(X86ShadowSpace *engine, int taken) {
    engine->map_unlocked = 0;
    kernel_mutex_unlock(&engine->lock);
    if (taken && engine->host.unlock_memory) engine->host.unlock_memory(engine->host.context);
}

// The store at regs->rip wrote the code of its own block (writes_running_block_locked): its page is
// released, and with it its code, and the thread starts the store's instruction again from its
// first byte, as a fault there would (find_instruction), in a block of that instruction alone
// (X86ThreadState.single_rip); what follows it is translated from the bytes the store leaves.
// 1 when regs now lead there, 0 when the store goes on as any other (its instruction cannot be
// found again).
static int restart_after_write(X86ShadowSpace *engine, X86ThreadState *state, uint64_t address, GuestContext *regs) {
    uintptr_t pc = regs->rip;
    load_host_registers(state, regs);
    uint64_t rip;
    if (!find_instruction(engine, state, pc, 0, &rip)) return 0;
    int memory = memory_now(engine);
    ShadowWatchResult result = shadow_watch_fault(&engine->watch, address, NULL);
    // A guest whose code writes the rest of the block it runs in: on a checked page the write would
    // be seen only on the block's next entry, so none is checked from now on.
    if (result == SHADOW_WATCH_RETRY && !engine->watch.no_check) {
        shadow_watch_no_check(&engine->watch);
        if (engine->host.trace)
            fprintf(stderr, "vmia-x86-shadow: code writes the block it runs in (guest RIP %#llx): pages are "
                            "watched, not checked, from now on\n", (unsigned long long)rip);
    }
    memory_done(engine, memory);
    if (result != SHADOW_WATCH_RETRY) return 0;
    regs->rflags &= ~(uint64_t)RFLAGS_TF;
    state->stepping = 0;
    state->saved_rip = rip;
    state->single_rip = thread_block_id(state);
    regs->rip = (uintptr_t)x86_64_shadow_interrupt_trampoline;
    regs->rsp = (uintptr_t)state->dispatch_sp;
    regs->rbx = (uintptr_t)state;
    return 1;
}

int x86_shadow_write_fault(X86ShadowSpace *engine, X86ThreadState *state, uint64_t address, GuestContext *regs,
                           const unsigned char (*xmm)[16]) {
    int memory = memory_now(engine);
    if (state && regs && engine->host.safe_point && in_bank(engine, regs->rip) &&
        writes_running_block_locked(engine, regs->rip, address)) {
        memory_done(engine, memory);
        if (restart_after_write(engine, state, address, regs)) return X86_WRITE_REPLAYED;
        memory = memory_now(engine);
    }
    note_site(engine, address & ~(uint64_t)(X86_PAGE_SIZE - 1), SITE_WRITE_WATCH, 0); // the page written
    ArchStore store;
    int decoded = regs && engine->host.write_guest && !decode_store(engine, regs, xmm, &store);
    ShadowWatchResult result = shadow_watch_fault(&engine->watch, address, decoded ? &store : NULL);
    if (result == SHADOW_WATCH_REPLAYED) regs->rip += store.length;
    memory_done(engine, memory);
    return result == SHADOW_WATCH_REPLAYED ? X86_WRITE_REPLAYED : result == SHADOW_WATCH_RETRY ? X86_WRITE_RETRY : 0;
}

X86ShadowStats x86_shadow_stats(X86ShadowSpace *engine) {
    lock_engine(engine);
    X86ShadowStats stats = engine->stats;
    const ShadowWatchStats *watch = &engine->watch.stats;
    stats.write_watch_faults = watch->faults;
    stats.watch_replays = watch->replays;
    stats.watch_bursts = watch->bursts;
    stats.watch_protections = watch->protections;
    stats.shared_code_drops = watch->shared_drops;
    stats.object_code_drops = watch->object_drops;
    stats.checked_pages = watch->checked;
    stats.translation_waits = engine->translations.stats.waits;
    stats.translation_retries = engine->translations.stats.retries;
    for (size_t i = 0; i < engine->share.count; ++i)
        stats.shared_bytes +=
            __atomic_load_n(&engine->share.area->banks[i].code, __ATOMIC_RELAXED) + share_cells_used(engine, i);
    kernel_mutex_unlock(&engine->lock);
    return stats;
}

void x86_shadow_print_stats(X86ShadowSpace *engine) {
    X86ShadowStats s = x86_shadow_stats(engine);
    fprintf(stderr,
            "vmia-x86-shadow: stats blocks=%llu translate_ms=%llu learn_ms=%llu memory_wait_ms=%llu lock_wait_ms=%llu direct_patches=%llu invalidations=%llu "
            "watch_faults=%llu watch_replays=%llu watch_bursts=%llu watch_protections=%llu shared_drops=%llu "
            "object_drops=%llu traps=%llu lookups=%llu indirect_misses=%llu recycles=%llu "
            "inline_sites=%llu inline_links=%llu inline_skips=%llu diversions=%llu shadow_bytes=%llu "
            "bank_reserved=%llu bank_committed=%llu metadata_bytes=%llu table_bytes=%llu bucket_bytes=%llu "
            "translation_waits=%llu translation_retries=%llu checked_pages=%llu stale_entries=%llu shared_adopted=%llu "
            "shared_published=%llu shared_exits=%llu shared_bytes=%llu shared_located=%llu shared_full=%llu "
            "shared_diversions=%llu kicks=%llu kick_steps=%llu kick_stops_at_once=%llu\n",
            (unsigned long long)s.blocks_translated, (unsigned long long)(s.translate_ns / 1000000),
            (unsigned long long)(s.learn_ns / 1000000), (unsigned long long)(s.memory_wait_ns / 1000000),
            (unsigned long long)(s.lock_wait_ns / 1000000), (unsigned long long)s.direct_patches, (unsigned long long)s.invalidations,
            (unsigned long long)s.write_watch_faults, (unsigned long long)s.watch_replays,
            (unsigned long long)s.watch_bursts, (unsigned long long)s.watch_protections,
            (unsigned long long)s.shared_code_drops, (unsigned long long)s.object_code_drops,
            (unsigned long long)s.traps, (unsigned long long)s.lookups,
            (unsigned long long)s.indirect_misses, (unsigned long long)s.recycles,
            (unsigned long long)s.inline_sites, (unsigned long long)s.inline_links,
            (unsigned long long)s.inline_skips, (unsigned long long)s.diversions,
            (unsigned long long)s.shadow_bytes_used,
            (unsigned long long)s.bank_bytes_reserved, (unsigned long long)s.bank_bytes_committed,
            (unsigned long long)s.metadata_bytes, (unsigned long long)TABLE_ENTRY_BYTES,
            (unsigned long long)(sizeof(X86Block *) << engine->bucket_bits),
            (unsigned long long)s.translation_waits, (unsigned long long)s.translation_retries,
            (unsigned long long)s.checked_pages, (unsigned long long)s.stale_entries,
            (unsigned long long)s.shared_adopted, (unsigned long long)s.shared_published,
            (unsigned long long)s.shared_exits, (unsigned long long)s.shared_bytes,
            (unsigned long long)s.shared_located, (unsigned long long)s.shared_full,
            (unsigned long long)s.shared_diversions, (unsigned long long)s.kicks, (unsigned long long)s.kick_steps,
            (unsigned long long)s.kick_stops_at_once);
    x86_shadow_print_trap_sites(engine);
    if (engine->host.protect_exec) {
        fprintf(stderr,
                "vmia-x86-shadow: hybrid native_pages=%llu shadow_pages=%llu "
                "rejects(fs=%llu forbid=%llu decode=%llu sys=%llu isa=%llu) "
                "nx_entries=%llu sigsys=%llu\n",
                (unsigned long long)s.hybrid_native_pages, (unsigned long long)s.hybrid_shadow_pages,
                (unsigned long long)s.hybrid_fs_rejects, (unsigned long long)s.hybrid_forbid_rejects,
                (unsigned long long)s.hybrid_decode_rejects, (unsigned long long)s.hybrid_sys_rejects,
                (unsigned long long)s.hybrid_isa_rejects,
                (unsigned long long)s.hybrid_nx_entries, (unsigned long long)s.hybrid_sigsys);
    }
#if X86_SHADOW_COUNTERS
    // The counting build: how each kind of indirect branch found its target (shadow_emit.h).
    static const char *const kinds[X86_SITE_KINDS] = {"ret", "call", "jmp", "exit"};
    static const char *const ways[X86_FOUND_WAYS] = {"inline", "cell", "table", "miss"};
    fprintf(stderr, "vmia-x86-shadow: counts");
    for (size_t k = 0; k < X86_SITE_KINDS; ++k)
        for (size_t w = 0; w < X86_FOUND_WAYS; ++w)
            fprintf(stderr, " %s_%s=%llu", kinds[k], ways[w], (unsigned long long)x86_64_site_counts[k][w]);
    fprintf(stderr, "\n");
#endif
    // The host may end the process right after (ExitProcess), with stderr buffered.
    fflush(stderr);
}

void x86_shadow_save_context(GuestContext *regs, X86ThreadState *state) {
    // In 32-bit code r8 to r15 are the translation's; the guest's wait in compat_high.
    const uint64_t *high = state->segment_selectors[1] == X86_USER32_CS ? state->compat_high : &state->saved_r8;
    *regs = (GuestContext){
        .r8 = high[0], .r9 = high[1], .r10 = high[2], .r11 = high[3],
        .r12 = high[4], .r13 = high[5], .r14 = high[6], .r15 = high[7],
        .rdi = state->saved_rdi, .rsi = state->saved_rsi, .rbp = state->saved_rbp, .rbx = state->saved_rbx,
        .rdx = state->saved_rdx, .rax = state->saved_rax, .rcx = state->saved_rcx,
        .rsp = x86_guest_rsp(state),
        .rip = state->saved_rip, .rflags = state->saved_rflags | (state->guest_tf ? RFLAGS_TF : 0) | (state->guest_ac ? RFLAGS_AC : 0),
        .cs = state->segment_selectors[1], .ss = state->segment_selectors[2],
        .fs = state->segment_selectors[4], .gs = state->segment_selectors[5],
        .ds = state->segment_selectors[3], .es = state->segment_selectors[0],
        .compat_mode = 1,
        .xsave = x86_xsave_area(state), .xsave_size = X86_XSAVE_BYTES, .xsave_features = state->xsave_mask,
    };
    memcpy(regs->compat_tls, state->compat_tls, sizeof(regs->compat_tls));
}

void x86_shadow_load_context(X86ThreadState *state, const GuestContext *regs) {
    state->saved_r8 = regs->r8;
    state->saved_r9 = regs->r9;
    state->saved_r10 = regs->r10;
    state->saved_r11 = regs->r11;
    state->saved_r12 = regs->r12;
    state->saved_r13 = regs->r13;
    state->saved_r14 = regs->r14;
    state->saved_r15 = regs->r15;
    state->saved_rdi = regs->rdi;
    state->saved_rsi = regs->rsi;
    state->saved_rbp = regs->rbp;
    state->saved_rbx = regs->rbx;
    state->saved_rdx = regs->rdx;
    state->saved_rax = regs->rax;
    state->saved_rcx = regs->rcx;
    x86_set_guest_rsp(state, regs->rsp);
    // A context elsewhere (a signal's handler, a sigreturn) is not after the instruction the guest
    // stepped. TF is the guest's own (guest_tf), which translated code runs without.
    if (regs->rip != state->saved_rip) state->step_pending = 0;
    state->saved_rip = regs->rip;
    state->guest_tf = (regs->rflags & RFLAGS_TF) != 0;
    state->guest_ac = (regs->rflags & RFLAGS_AC) != 0;
    state->saved_rflags = regs->rflags & ~(uint64_t)(RFLAGS_TF | RFLAGS_AC);
    if (regs->cs) state->segment_selectors[1] = regs->cs;
    if (regs->ss) state->segment_selectors[2] = regs->ss;
    if (regs->ds) state->segment_selectors[3] = regs->ds;
    if (regs->es) state->segment_selectors[0] = regs->es;
    // As Linux's sigreturn and PTRACE_SETREGS reload FS and GS: a selector that changes brings its
    // base (one that cannot be loaded is the null selector, as Linux's fixup leaves it).
    for (unsigned i = 4; i <= 5; ++i) {
        uint16_t selector = i == 4 ? regs->fs : regs->gs;
        if (selector == state->segment_selectors[i]) continue;
        uint64_t base;
        if (x86_shadow_selector_base(state, selector, &base)) {
            selector = 0;
            base = 0;
        }
        state->segment_selectors[i] = selector;
        if (i == 4) state->fs_base = base;
        else state->gs_base = base;
    }
    if (state->segment_selectors[1] == X86_USER32_CS) memcpy(state->compat_high, &regs->r8, sizeof(state->compat_high));
}

// The registers of a thread interrupted in translated code (regs, the host's): its general
// registers and RFLAGS, but not its segment registers, which are the host's there (the guest's
// are the engine's: IA-32's GS names its TLS entry); nor, in 32-bit code, r8 to r15, which hold
// the translation's values (compat_high keeps the guest's).
static void load_host_registers(X86ThreadState *state, const GuestContext *regs) {
    uint16_t cs = state->segment_selectors[1];
    GuestContext guest = *regs;
    guest.cs = cs;
    guest.ss = state->segment_selectors[2];
    guest.ds = state->segment_selectors[3];
    guest.es = state->segment_selectors[0];
    guest.fs = state->segment_selectors[4];
    guest.gs = state->segment_selectors[5];
    // The machine's RSP is the host's (X86ThreadState.window); in a reg window its r15 the base, the
    // guest's in its word.
    guest.rsp = state->window ? guest_window_guest(state->window, (uintptr_t)regs->rsp) : regs->rsp;
    if (state->window_words && x86_window_reg_slot) guest.r15 = state->window_words[X86_WINDOW_WORD_R15 / 8];
    // The host's TF is the engine's (x86_shadow_steer): the guest's stays, as its AC does.
    guest.rflags = (guest.rflags & ~(uint64_t)(RFLAGS_TF | RFLAGS_AC)) | (state->guest_tf ? RFLAGS_TF : 0) |
                   (state->guest_ac ? RFLAGS_AC : 0);
    if (cs == X86_USER32_CS) memcpy(&guest.r8, state->compat_high, sizeof(state->compat_high));
    x86_shadow_load_context(state, &guest);
}

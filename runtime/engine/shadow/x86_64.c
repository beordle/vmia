// The host-independent part of the x86-64 shadow engine (engine/shadow/x86_64.h): code banks,
// blocks, lookup, direct-branch linking, write watches, invalidation and traps. Ahead-of-time
// translation is in x86_64_image.c.

#include "x86_64_internal.h"
#include "../../core/exec_hooks.h"
#include "../../core/host_sync.h"

#include <cpuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    X86_MAX_BANKS = 32,
    X86_BLOCK_BUCKETS = 1u << 16,    // 65536 hash buckets for exact block lookup
    X86_WATCH_BUCKETS = 1u << 12,    // 4096 hash buckets for RWX write-watch pages
};

typedef X86DirectPatch DirectPatch;

typedef struct WatchPage {
    uint64_t page;
    struct WatchPage *next;
} WatchPage;

static X86BlockEntry x86_shadow_table[X86_TABLE_SIZE];

static struct {
    X86ShadowHost host;
    KernelMutex lock;
    uint64_t xsave_mask; // the guest vector state threads keep (guest_vector_state)

    unsigned char *banks[X86_MAX_BANKS];
    size_t bank_used[X86_MAX_BANKS];
    size_t bank_cells[X86_MAX_BANKS]; // bytes of cells at the bank's end
    // How much of each bank is committed: bytes from its start, and bytes before its end.
    size_t bank_committed_low[X86_MAX_BANKS];
    size_t bank_committed_high[X86_MAX_BANKS];
    uint64_t bank_home[X86_MAX_BANKS];
    int bank_guest_relative[X86_MAX_BANKS];
    size_t bank_count;

    X86Block *buckets[X86_BLOCK_BUCKETS];
    X86Block *all_blocks;
    DirectPatch *patches;
    WatchPage *watch[X86_WATCH_BUCKETS];
    size_t watched_count;
    uint64_t min_block_rip;
    uint64_t max_block_end;

    X86ShadowStats stats;
} engine;

// The engine's records come from the heap; metadata_bytes counts what they hold.
static void *new_record(size_t size) {
    void *record = malloc(size);
    if (record) engine.stats.metadata_bytes += size;
    return record;
}

static void free_record(void *record, size_t size) {
    free(record);
    engine.stats.metadata_bytes -= size;
}

static inline size_t block_bucket(uint64_t guest_rip) {
    return (size_t)((guest_rip ^ (guest_rip >> 11) ^ (guest_rip >> 23)) & (X86_BLOCK_BUCKETS - 1));
}

static inline size_t watch_bucket(uint64_t page) {
    return (size_t)(((page >> 12) ^ (page >> 24)) & (X86_WATCH_BUCKETS - 1));
}

// The stubs at the start of a bank: `jmp [rip + 0]` followed by the trampoline's address.
static void write_stubs(unsigned char *bank) {
    const uintptr_t targets[X86_STUB_COUNT] = {
        [X86_STUB_INDIRECT] = (uintptr_t)x86_64_shadow_dispatch_indirect,
        [X86_STUB_DIRECT] = (uintptr_t)x86_64_shadow_direct_trampoline,
        [X86_STUB_SYSCALL] = (uintptr_t)x86_64_shadow_syscall_trampoline,
        [X86_STUB_TRAP] = (uintptr_t)x86_64_shadow_trap_trampoline,
    };
    _Static_assert(X86_BANK_TABLE_SLOT + 8 <= X86_BANK_HEADER_BYTES, "bank header");
    for (size_t i = 0; i < X86_STUB_COUNT; ++i) {
        unsigned char *stub = bank + i * X86_STUB_BYTES;
        static const unsigned char jump[6] = {0xff, 0x25, 0, 0, 0, 0};
        memcpy(stub, jump, sizeof(jump));
        memcpy(stub + 6, &targets[i], 8);
        stub[14] = stub[15] = 0xcc;
    }
    const uintptr_t table = (uintptr_t)x86_shadow_table;
    memcpy(bank + X86_BANK_TABLE_SLOT, &table, sizeof(table));
    const uint64_t empty = X86_TABLE_EMPTY_KEY;
    memcpy(bank + X86_BANK_EMPTY_HEADER, &empty, sizeof(empty));
}

// Points cells to the bank's empty header, which no key matches.
static void empty_cells(unsigned char *bank, size_t from, size_t to) {
    const uintptr_t empty = (uintptr_t)bank + X86_BANK_EMPTY_HEADER;
    for (size_t at = from; at < to; at += 8) memcpy(bank + at, &empty, sizeof(empty));
}

static size_t round_up_step(size_t bytes) {
    return (bytes + X86_CODE_COMMIT_STEP - 1) & ~(size_t)(X86_CODE_COMMIT_STEP - 1);
}

// Bytes of bank `index` committed: its two committed parts may overlap once it is nearly full.
static size_t bank_committed(size_t index) {
    size_t both = engine.bank_committed_low[index] + engine.bank_committed_high[index];
    return both < X86_BANK_BYTES ? both : X86_BANK_BYTES;
}

// Commits what bank `index` needs to hold `code` bytes of code and `cells` bytes of cells, in
// steps of X86_CODE_COMMIT_STEP; the gap between the two parts stays reserved only. Returns 0, or
// -1 when the host cannot commit the memory.
static int bank_commit(size_t index, size_t code, size_t cells) {
    unsigned char *bank = engine.banks[index];
    size_t low = round_up_step(code), high = round_up_step(cells), before = bank_committed(index);
    size_t *committed_low = &engine.bank_committed_low[index], *committed_high = &engine.bank_committed_high[index];
    if (low > *committed_low) {
        if (engine.host.commit_code(bank + *committed_low, low - *committed_low)) return -1;
        *committed_low = low;
    }
    if (high > *committed_high) {
        if (engine.host.commit_code(bank + X86_BANK_BYTES - high, high - *committed_high)) return -1;
        *committed_high = high;
    }
    engine.stats.bank_bytes_committed += bank_committed(index) - before;
    return 0;
}

// Whether the bank has room for `code` more bytes of code and `cells` more bytes of cells.
static int bank_fits(size_t index, size_t code, size_t cells) {
    return engine.bank_used[index] + code + X86_BANK_CELL_GAP + engine.bank_cells[index] + cells <= X86_BANK_BYTES;
}

static uintptr_t stub(const unsigned char *bank, size_t which) { return (uintptr_t)bank + which * X86_STUB_BYTES; }

long x86_shadow_adopt_bank(const X86BankUse *use) {
    if (engine.bank_count >= X86_MAX_BANKS || use->code_bytes < X86_BANK_HEADER_BYTES || use->cell_bytes % 8 ||
        use->code_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP ||
        use->cell_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP - use->code_bytes)
        return -1;
    size_t index = engine.bank_count;
    engine.banks[index] = use->base;
    // Memory from a host without commit_code is committed from the start.
    engine.bank_committed_low[index] = engine.host.commit_code ? 0 : X86_BANK_BYTES;
    engine.bank_committed_high[index] = 0;
    engine.stats.bank_bytes_reserved += X86_BANK_BYTES;
    engine.stats.bank_bytes_committed += bank_committed(index);
    if (bank_commit(index, use->code_bytes, use->cell_bytes)) return -1;
    write_stubs(use->base);
    empty_cells(use->base, X86_BANK_BYTES - use->cell_bytes, X86_BANK_BYTES);
    engine.bank_used[index] = use->code_bytes;
    engine.bank_cells[index] = use->cell_bytes;
    engine.bank_home[index] = use->home;
    engine.bank_guest_relative[index] = use->guest_relative;
    ++engine.bank_count;
    engine.stats.shadow_bytes_used += use->code_bytes + use->cell_bytes;
    return (long)index;
}

size_t x86_shadow_bank_count(void) { return engine.bank_count; }

int x86_shadow_bank(size_t index, X86BankUse *use) {
    if (index >= engine.bank_count) return -1;
    *use = (X86BankUse){engine.banks[index], engine.bank_used[index], engine.bank_cells[index], engine.bank_home[index],
                        engine.bank_guest_relative[index]};
    return 0;
}

long x86_shadow_open_bank(uintptr_t hint_addr) {
    if (engine.bank_count >= X86_MAX_BANKS) return -1;
    void *mem = NULL;
    // Prefer a bank within +-1 GiB of the guest code, so RIP-relative operands keep a disp32.
    if (hint_addr) {
        uintptr_t base = (hint_addr + (64u << 20)) & ~(uintptr_t)((1u << 20) - 1);
        for (int tries = 0; tries < 8 && !mem; ++tries) {
            uintptr_t cand = base + (uintptr_t)tries * (128u << 20);
            if (cand < UINT64_C(0x00007fff00000000)) mem = engine.host.allocate_code(cand, X86_BANK_BYTES);
        }
    }
    if (!mem) mem = engine.host.allocate_code(0, X86_BANK_BYTES);
    if (!mem) return -1;
    return x86_shadow_adopt_bank(&(X86BankUse){.base = mem, .code_bytes = X86_BANK_HEADER_BYTES, .home = hint_addr});
}

// The bank for a block at guest_rip: the newest of the banks whose home is nearest it, or, when
// that one has no room, a new bank with the same home next to it, within reach of a `jmp rel32`.
// -1 when there is no bank and none can be opened.
static long bank_for(uint64_t guest_rip) {
    long best = -1;
    uint64_t best_distance = 0;
    for (size_t i = 0; i < engine.bank_count; ++i) {
        uint64_t home = engine.bank_home[i];
        uint64_t distance = guest_rip > home ? guest_rip - home : home - guest_rip;
        if (best < 0 || distance <= best_distance) {
            best = (long)i;
            best_distance = distance;
        }
    }
    if (best < 0) return x86_shadow_open_bank((uintptr_t)guest_rip);
    if (bank_fits((size_t)best, X86_MAX_BLOCK_BYTES, 8 * X86_MAX_BLOCK_CELLS)) return best;
    if (engine.bank_count >= X86_MAX_BANKS) return -1;
    uintptr_t full = (uintptr_t)engine.banks[best], home = engine.bank_home[best];
    void *mem = engine.host.allocate_code(full + X86_BANK_BYTES, X86_BANK_BYTES);
    if (!mem && full >= X86_BANK_BYTES) mem = engine.host.allocate_code(full - X86_BANK_BYTES, X86_BANK_BYTES);
    if (!mem) return x86_shadow_open_bank(home);
    return x86_shadow_adopt_bank(&(X86BankUse){.base = mem, .code_bytes = X86_BANK_HEADER_BYTES, .home = home});
}

X86Block *x86_shadow_find_block(uint64_t guest_rip) {
    for (X86Block *b = engine.buckets[block_bucket(guest_rip)]; b; b = b->next_bucket)
        if (b->guest_rip == guest_rip) return b;
    return NULL;
}

// Translated code reads an entry's key, then its shadow PC (shadow_emit.c): the key is published
// last, so a reader that sees it also sees the PC that goes with it.
static void publish_table_slot(uint64_t guest_rip, uintptr_t shadow_pc) {
    X86BlockEntry *entry = &x86_shadow_table[x86_table_index(guest_rip)];
    __atomic_store_n(&entry->key, (uint64_t)X86_TABLE_EMPTY_KEY, __ATOMIC_RELEASE);
    __atomic_store_n(&entry->shadow_pc, shadow_pc, __ATOMIC_RELEASE);
    __atomic_store_n(&entry->key, x86_table_key(guest_rip), __ATOMIC_RELEASE);
}

static void evict_table_slot(uint64_t guest_rip) {
    X86BlockEntry *entry = &x86_shadow_table[x86_table_index(guest_rip)];
    uint64_t key = x86_table_key(guest_rip);
    __atomic_compare_exchange_n(&entry->key, &key, (uint64_t)X86_TABLE_EMPTY_KEY, 0, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
}

static void clear_table(void) {
    for (size_t i = 0; i < X86_TABLE_SIZE; ++i)
        x86_shadow_table[i] = (X86BlockEntry){.key = X86_TABLE_EMPTY_KEY};
}

static void watch_page_locked(uint64_t page) {
    size_t b = watch_bucket(page);
    for (WatchPage *w = engine.watch[b]; w; w = w->next)
        if (w->page == page) return;
    WatchPage *w = new_record(sizeof(*w));
    if (!w) return;
    w->page = page;
    w->next = engine.watch[b];
    engine.watch[b] = w;
    ++engine.watched_count;
    engine.host.protect_page(page, 0);
}

static int unwatch_page_locked(uint64_t page) {
    size_t b = watch_bucket(page);
    WatchPage **slot = &engine.watch[b];
    while (*slot) {
        if ((*slot)->page == page) {
            WatchPage *victim = *slot;
            *slot = victim->next;
            free_record(victim, sizeof(*victim));
            --engine.watched_count;
            return 1;
        }
        slot = &(*slot)->next;
    }
    return 0;
}

int x86_shadow_exec_region(uint64_t guest_rip, size_t *avail_bytes, unsigned *perms_out) {
    const GuestMemory *mem = engine.host.memory;
    for (size_t i = 0; i < mem->region_count; ++i) {
        GuestRegion r = mem->regions[i];
        if (guest_rip >= r.start.value && guest_rip - r.start.value < r.size) {
            if (!(r.permissions & GUEST_EXEC)) return 0;
            uint64_t rem = r.size - (guest_rip - r.start.value);
            *avail_bytes = rem > 1024 ? 1024 : (size_t)rem;
            *perms_out = r.permissions;
            return 1;
        }
    }
    return 0;
}

static void invalidate_range(uint64_t start, size_t size);
static void no_op(void) {}

// The XSAVE components the engine keeps for guest code while its own C code runs: x87, SSE, AVX
// and AVX-512, as far as the host's OS has enabled them (XCR0). 0 without XSAVEOPT (which skips
// what the guest left alone since it was restored), or when they do not fit in X86ThreadState.
static uint64_t guest_vector_state(void) {
    enum { X87_SSE_AVX = 0x7, AVX512 = 0xe0, OSXSAVE = 1u << 27, XSAVEOPT = 1 };
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(ecx & OSXSAVE)) return 0;
    __cpuid_count(0xd, 1, eax, ebx, ecx, edx);
    if (!(eax & XSAVEOPT)) return 0;
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    uint64_t mask = (((uint64_t)high << 32) | low) & (X87_SSE_AVX | AVX512);
    size_t end = 512 + 64; // the legacy area and the XSAVE header
    for (unsigned component = 2; component < 8; ++component) {
        if (!(mask & (UINT64_C(1) << component))) continue;
        __cpuid_count(0xd, component, eax, ebx, ecx, edx);
        if ((size_t)ebx + eax > end) end = (size_t)ebx + eax; // offset + size
    }
    return end <= X86_XSAVE_BYTES ? mask : 0;
}

int x86_shadow_init(const X86ShadowHost *host) {
    if (!x86_insn_policy_supported(&host->policy, &host->insn)) return -1;
    uint64_t xsave_mask = guest_vector_state();
    if (!xsave_mask) return -1;
    memset(&engine, 0, sizeof(engine));
    engine.xsave_mask = xsave_mask;
    clear_table();
    engine.host = *host;
    kernel_mutex_init(&engine.lock);
    static const ExecHooks hooks = {
        .invalidate = invalidate_range,
        .host_block = no_op,
        .host_unblock = no_op,
        .translates_all = 1,
    };
    exec_hooks_set(&hooks);
    return 0;
}

void x86_shadow_thread_init(X86ThreadState *state, void *dispatch_sp, uint64_t rip, uint64_t rsp) {
    memset(state, 0, sizeof(*state));
    state->dispatch_sp = dispatch_sp;
    state->saved_rflags = 0x202;
    // Vector state starts in its initial state (XSTATE_BV 0), except MXCSR, which XRSTOR loads
    // from the legacy area regardless.
    state->xsave_mask = engine.xsave_mask;
    uint32_t mxcsr = 0x1f80;
    memcpy(x86_xsave_area(state) + 24, &mxcsr, sizeof(mxcsr));
    state->saved_rip = rip;
    state->saved_rsp = rsp;
}

void x86_shadow_thread_clone(X86ThreadState *child, const X86ThreadState *parent, void *dispatch_sp, uint64_t rsp) {
    *child = *parent;
    // The vector state is at a 64-byte boundary inside each state, not at the same offset in both.
    memcpy(x86_xsave_area(child), x86_xsave_area((X86ThreadState *)parent), X86_XSAVE_BYTES);
    child->dispatch_sp = dispatch_sp;
    child->saved_rax = 0;
    if (rsp) child->saved_rsp = rsp;
}

// The host's fault hook ends the process; the engine never continues past it.
static _Noreturn void guest_fault(uint64_t guest_rip, X86ShadowFault fault) {
    engine.host.fault(guest_rip, fault);
    abort();
}

const X86ShadowHost *x86_shadow_host(void) { return &engine.host; }
X86ShadowStats *x86_shadow_stats_mut(void) { return &engine.stats; }
const DirectPatch *x86_shadow_patches(void) { return engine.patches; }
const X86Block *x86_shadow_blocks(void) { return engine.all_blocks; }

void x86_shadow_lock(void) {
    if (engine.host.lock_memory) engine.host.lock_memory();
    kernel_mutex_lock(&engine.lock);
}

void x86_shadow_unlock(void) {
    kernel_mutex_unlock(&engine.lock);
    if (engine.host.unlock_memory) engine.host.unlock_memory();
}

static X86Block *record_block(uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc, size_t code_bytes,
                              int immutable) {
    X86Block *b = new_record(sizeof(*b));
    if (!b) return NULL;
    b->guest_rip = guest_rip;
    b->guest_bytes = guest_bytes;
    b->shadow_pc = shadow_pc;
    b->code_bytes = code_bytes;
    b->immutable = immutable;

    size_t bkt = block_bucket(guest_rip);
    b->next_bucket = engine.buckets[bkt];
    engine.buckets[bkt] = b;
    b->next_all = engine.all_blocks;
    engine.all_blocks = b;
    if (engine.min_block_rip == 0 || b->guest_rip < engine.min_block_rip)
        engine.min_block_rip = b->guest_rip;
    if (b->guest_rip + b->guest_bytes > engine.max_block_end)
        engine.max_block_end = b->guest_rip + b->guest_bytes;

    publish_table_slot(guest_rip, b->shadow_pc);
    return b;
}

X86Block *x86_shadow_add_block(uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc, size_t code_bytes) {
    return record_block(guest_rip, guest_bytes, shadow_pc, code_bytes, 1);
}

X86Block *x86_shadow_translate(uint64_t guest_rip, X86TranslateResult *info) {
    long index = bank_for(guest_rip);
    return index < 0 ? NULL : x86_shadow_translate_in((size_t)index, guest_rip, info);
}

X86Block *x86_shadow_translate_in(size_t bank_idx, uint64_t guest_rip, X86TranslateResult *info) {
    size_t avail = 0;
    unsigned perms = 0;
    if (!x86_shadow_exec_region(guest_rip, &avail, &perms)) return NULL;
    int immutable = !(perms & GUEST_WRITE);
    // The translator needs the block's address before it emits it: the end of the bank's code.
    if (!bank_fits(bank_idx, X86_MAX_BLOCK_BYTES, 8 * X86_MAX_BLOCK_CELLS)) return NULL;
    unsigned char *bank = engine.banks[bank_idx], *dst = bank + engine.bank_used[bank_idx];
    X86TranslateRequest req = {
        .guest_rip = guest_rip,
        .bytes = (const unsigned char *)(uintptr_t)guest_rip,
        .max_bytes = avail,
        .shadow_base = (uintptr_t)dst,
        .indirect_tramp = stub(bank, X86_STUB_INDIRECT),
        .direct_tramp = stub(bank, X86_STUB_DIRECT),
        .syscall_tramp = stub(bank, X86_STUB_SYSCALL),
        .trap_tramp = stub(bank, X86_STUB_TRAP),
        .table_slot = (uintptr_t)bank + X86_BANK_TABLE_SLOT,
        .cell_top = (uintptr_t)bank + X86_BANK_BYTES - engine.bank_cells[bank_idx],
        .insn_actions = engine.host.policy.actions,
        .immutable = immutable,
    };
    X86TranslateResult res = {0};
    if (x86_64_translate_block(&req, &res)) return NULL;

    // The block goes where it was translated for, which bank_fits made sure has room.
    size_t code_bytes = (res.code_bytes + 15u) & ~(size_t)15u, cell_bytes = 8 * res.cell_count;
    if (bank_commit(bank_idx, engine.bank_used[bank_idx] + code_bytes, engine.bank_cells[bank_idx] + cell_bytes)) {
        free(res.code);
        return NULL;
    }
    engine.bank_used[bank_idx] += code_bytes;
    empty_cells(bank, X86_BANK_BYTES - engine.bank_cells[bank_idx] - cell_bytes,
                X86_BANK_BYTES - engine.bank_cells[bank_idx]);
    engine.bank_cells[bank_idx] += cell_bytes;
    engine.stats.shadow_bytes_used += code_bytes + cell_bytes;
    engine.bank_guest_relative[bank_idx] |= res.guest_relative;
    memcpy(dst, res.code, res.code_bytes);
    free(res.code);
    res.code = NULL;
    if (info) *info = res;

    if (!immutable) {
        uint64_t p0 = guest_rip & ~(uint64_t)(X86_PAGE_SIZE - 1);
        uint64_t p1 = (guest_rip + res.guest_bytes - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
        for (uint64_t p = p0; p <= p1; p += X86_PAGE_SIZE)
            watch_page_locked(p);
    }

    X86Block *b = record_block(guest_rip, res.guest_bytes, (uintptr_t)dst + X86_BLOCK_HEADER_BYTES,
                               res.code_bytes, immutable);
    if (b) ++engine.stats.blocks_translated;
    return b;
}

// The block at guest_rip, translated if needed. A guest fault when guest_rip is not executable.
static X86Block *find_or_translate_locked(uint64_t guest_rip, const char *how) {
    X86Block *b = x86_shadow_find_block(guest_rip);
    if (b) return b;
    size_t avail = 0;
    unsigned perms = 0;
    if (!x86_shadow_exec_region(guest_rip, &avail, &perms)) {
        x86_shadow_unlock();
        if (engine.host.trace)
            fprintf(stderr, "elfrun-x86-shadow: %s to non-executable guest RIP %#llx\n", how,
                    (unsigned long long)guest_rip);
        guest_fault(guest_rip, X86_SHADOW_FAULT_SEGV);
    }
    b = x86_shadow_translate(guest_rip, NULL);
    if (!b) {
        x86_shadow_unlock();
        fprintf(stderr, "elfrun-x86-shadow: translation failed at %#llx\n", (unsigned long long)guest_rip);
        guest_fault(guest_rip, X86_SHADOW_FAULT_INTERNAL);
    }
    return b;
}

uintptr_t x86_shadow_lookup_or_translate(uint64_t guest_rip) {
    x86_shadow_lock();
    ++engine.stats.lookups;
    X86Block *b = x86_shadow_find_block(guest_rip);
    if (b) {
        publish_table_slot(guest_rip, b->shadow_pc);
        uintptr_t pc = b->shadow_pc;
        x86_shadow_unlock();
        return pc;
    }
    b = find_or_translate_locked(guest_rip, "jump");
    uintptr_t pc = b->shadow_pc;
    x86_shadow_unlock();
    return pc;
}

uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip) {
    (void)state;
    __atomic_add_fetch(&engine.stats.indirect_misses, 1, __ATOMIC_RELAXED);
    return x86_shadow_lookup_or_translate(guest_rip);
}

uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip) {
    (void)state;
    x86_shadow_lock();
    X86Block *b = find_or_translate_locked(target_rip, "direct branch");
    if (patch_site) x86_shadow_link(patch_site, b);
    uintptr_t target_pc = b->shadow_pc;
    x86_shadow_unlock();
    return target_pc;
}

int x86_shadow_add_patch(uintptr_t patch_site, int32_t orig_rel32, uint64_t target_rip, size_t target_bytes) {
    DirectPatch *p = new_record(sizeof(*p));
    if (!p) return -1;
    p->patch_site = patch_site;
    p->orig_rel32 = orig_rel32;
    p->target_rip = target_rip;
    p->target_bytes = target_bytes;
    p->next = engine.patches;
    engine.patches = p;
    return 0;
}

void x86_shadow_link(uintptr_t patch_site, const X86Block *b) {
    if (!b->immutable) return; // a mutable target can go away without its page being watched
    int64_t delta = (int64_t)b->shadow_pc - (int64_t)(patch_site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) return;
    unsigned char *site = (unsigned char *)patch_site;
    if (site[0] != 0xe9u) return;
    int32_t orig_rel;
    memcpy(&orig_rel, site + 1, 4);
    int32_t new_rel = (int32_t)delta;
    if (orig_rel == new_rel || x86_shadow_add_patch(patch_site, orig_rel, b->guest_rip, b->guest_bytes)) return;
    memcpy(site + 1, &new_rel, 4);
    ++engine.stats.direct_patches;
}

uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info) {
    __atomic_add_fetch(&engine.stats.traps, 1, __ATOMIC_RELAXED);
    if (x86_insn_emulate(&engine.host.policy, &engine.host.insn, info, state)) {
        if (engine.host.trace)
            fprintf(stderr, "elfrun-x86-shadow: forbidden instruction at guest RIP %#llx\n",
                    (unsigned long long)guest_rip);
        guest_fault(guest_rip, X86_SHADOW_FAULT_ILLEGAL);
    }
    state->saved_rip = guest_rip + x86_trap_length(info);
    return x86_shadow_lookup_or_translate(state->saved_rip);
}

static void invalidate_range_locked(uint64_t start, uint64_t size) {
    if (!size) return;
    uint64_t end = start + size;
    if (end < start) end = UINT64_MAX;

    if (engine.max_block_end != 0 && start < engine.max_block_end && end > engine.min_block_rip) {
        // 1. Unpatch any direct jumps whose target overlaps [start, end).
        DirectPatch **pslot = &engine.patches;
        while (*pslot) {
            DirectPatch *p = *pslot;
            uint64_t p_end = p->target_rip + p->target_bytes;
            if (p->target_rip < end && p_end > start) {
                memcpy((unsigned char *)p->patch_site + 1, &p->orig_rel32, 4);
                *pslot = p->next;
                free_record(p, sizeof(*p));
            } else {
                pslot = &p->next;
            }
        }

        // 2. Evict all blocks overlapping [start, end) from exact map and lock-free table.
        X86Block **aslot = &engine.all_blocks;
        while (*aslot) {
            X86Block *b = *aslot;
            uint64_t b_end = b->guest_rip + b->guest_bytes;
            if (b->guest_rip < end && b_end > start) {
                evict_table_slot(b->guest_rip);
                // Cells that point to the block miss from now on.
                __atomic_store_n((uint64_t *)(b->shadow_pc - X86_BLOCK_HEADER_BYTES), (uint64_t)X86_TABLE_EMPTY_KEY,
                                 __ATOMIC_RELEASE);
                size_t bkt = block_bucket(b->guest_rip);
                X86Block **bslot = &engine.buckets[bkt];
                while (*bslot && *bslot != b) bslot = &(*bslot)->next_bucket;
                if (*bslot == b) *bslot = b->next_bucket;
                *aslot = b->next_all;
                free_record(b, sizeof(*b));
                ++engine.stats.invalidations;
            } else {
                aslot = &b->next_all;
            }
        }
    }

    // 3. Remove any write-watched pages in [start, end) in O(watched_count), NOT O(size/4096)!
    if (engine.watched_count) {
        uint64_t p0 = start & ~(uint64_t)(X86_PAGE_SIZE - 1);
        uint64_t p1 = (end - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
        for (size_t b = 0; b < X86_WATCH_BUCKETS; ++b) {
            WatchPage **slot = &engine.watch[b];
            while (*slot) {
                uint64_t p = (*slot)->page;
                if (p >= p0 && p <= p1) {
                    engine.host.protect_page(p, 1);
                    WatchPage *victim = *slot;
                    *slot = victim->next;
                    free_record(victim, sizeof(*victim));
                    --engine.watched_count;
                } else {
                    slot = &(*slot)->next;
                }
            }
        }
    }
}

static void invalidate_range(uint64_t start, size_t size) {
    kernel_mutex_lock(&engine.lock);
    invalidate_range_locked(start, size);
    kernel_mutex_unlock(&engine.lock);
}

void x86_shadow_reset_all(void) {
    kernel_mutex_lock(&engine.lock);
    clear_table();
    memset(engine.buckets, 0, sizeof(engine.buckets));
    while (engine.all_blocks) {
        X86Block *next = engine.all_blocks->next_all;
        free_record(engine.all_blocks, sizeof(X86Block));
        engine.all_blocks = next;
    }
    while (engine.patches) {
        DirectPatch *next = engine.patches->next;
        free_record(engine.patches, sizeof(DirectPatch));
        engine.patches = next;
    }
    for (size_t i = 0; i < X86_WATCH_BUCKETS; ++i) {
        while (engine.watch[i]) {
            WatchPage *next = engine.watch[i]->next;
            free_record(engine.watch[i], sizeof(WatchPage));
            engine.watch[i] = next;
        }
    }
    engine.watched_count = 0;
    engine.min_block_rip = 0;
    engine.max_block_end = 0;
    for (size_t i = 0; i < engine.bank_count; ++i) {
        engine.bank_used[i] = X86_BANK_HEADER_BYTES;
        engine.bank_cells[i] = 0;
    }
    engine.stats.shadow_bytes_used = engine.bank_count * X86_BANK_HEADER_BYTES;
    kernel_mutex_unlock(&engine.lock);
}

int x86_shadow_write_fault(uint64_t address) {
    uint64_t page = address & ~(uint64_t)(X86_PAGE_SIZE - 1);
    kernel_mutex_lock(&engine.lock);
    int watched = unwatch_page_locked(page);
    if (watched) {
        invalidate_range_locked(page, X86_PAGE_SIZE);
        engine.host.protect_page(page, 1);
        ++engine.stats.write_watch_faults;
    }
    kernel_mutex_unlock(&engine.lock);
    return watched;
}

X86ShadowStats x86_shadow_stats(void) {
    kernel_mutex_lock(&engine.lock);
    X86ShadowStats stats = engine.stats;
    kernel_mutex_unlock(&engine.lock);
    return stats;
}

void x86_shadow_print_stats(void) {
    X86ShadowStats s = x86_shadow_stats();
    fprintf(stderr,
            "elfrun-x86-shadow: stats blocks=%llu image_blocks=%llu image_hits=%llu image_mapped=%llu direct_patches=%llu invalidations=%llu "
            "watch_faults=%llu traps=%llu lookups=%llu indirect_misses=%llu shadow_bytes=%llu "
            "bank_reserved=%llu bank_committed=%llu metadata_bytes=%llu table_bytes=%llu\n",
            (unsigned long long)s.blocks_translated, (unsigned long long)s.image_blocks,
            (unsigned long long)s.image_cache_hits, (unsigned long long)s.image_bytes_mapped,
            (unsigned long long)s.direct_patches, (unsigned long long)s.invalidations,
            (unsigned long long)s.write_watch_faults, (unsigned long long)s.traps, (unsigned long long)s.lookups,
            (unsigned long long)s.indirect_misses, (unsigned long long)s.shadow_bytes_used,
            (unsigned long long)s.bank_bytes_reserved, (unsigned long long)s.bank_bytes_committed,
            (unsigned long long)s.metadata_bytes, (unsigned long long)sizeof(x86_shadow_table));
}

void x86_shadow_save_context(GuestContext *regs, X86ThreadState *state) {
    *regs = (GuestContext){
        .r8 = state->saved_r8, .r9 = state->saved_r9, .r10 = state->saved_r10, .r11 = state->saved_r11,
        .r12 = state->saved_r12, .r13 = state->saved_r13, .r14 = state->saved_r14, .r15 = state->saved_r15,
        .rdi = state->saved_rdi, .rsi = state->saved_rsi, .rbp = state->saved_rbp, .rbx = state->saved_rbx,
        .rdx = state->saved_rdx, .rax = state->saved_rax, .rcx = state->saved_rcx, .rsp = state->saved_rsp,
        .rip = state->saved_rip, .rflags = state->saved_rflags,
        .xsave = x86_xsave_area(state), .xsave_size = X86_XSAVE_BYTES, .xsave_features = state->xsave_mask,
    };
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
    state->saved_rsp = regs->rsp;
    state->saved_rip = regs->rip;
    state->saved_rflags = regs->rflags;
}

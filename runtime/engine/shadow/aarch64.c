// The AArch64 shadow engine (aarch64.h): the translations of guest pages in banks of code memory,
// the table translated code looks them up in, the write watches and direct branch patches that
// keep them current, and the entries translated code calls (arch/aarch64/shadow_emit.h). What the
// host provides is in AArch64ShadowHost; the engine holds no host system call of its own.
#include "aarch64.h"
#include "core/util/sha256.h"
#include "core/task/clock.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SHARED_NONE, SHARED_ARMED, SHARED_DROPPED };

enum {
    STATIC_BANK_BYTES = 64 << 20,
    // Rotate writable banks after roughly the same number of translated regions.
    JIT_BANK_BYTES = FN_CODE_SIZE * 1024,
    RESERVE_PAGE_BYTES = FN_MAX_TRANSLATION_WORDS * sizeof(uint32_t),
    PAGE_BUCKETS = FN_TABLE_SIZE / 4,
    REENTRY_INTERVAL_NS = 10 * 1000 * 1000,
};

// Translated code reaches its bank's header (the trampolines, at the bank's start) with a B, and
// the code of one translation, stubs included, with CBZ and B.cond: no veneers.
_Static_assert(STATIC_BANK_BYTES <= 128 << 20 && JIT_BANK_BYTES <= 128 << 20, "a bank is within B's reach");
_Static_assert(RESERVE_PAGE_BYTES < 1 << 20, "a translation is within CBZ's reach");

typedef struct AArch64CodeBank {
    unsigned char *base;
    size_t capacity;
    size_t used;
    size_t live_bytes;
    uint64_t retired_at;
    _Atomic(AArch64ShadowPage *) pages;
    _Atomic(struct AArch64CodeBank *) next;
    struct AArch64CodeBank *detached_next;
} CodeBank;

typedef struct {
    uintptr_t page;
    int protected;
} Watch;

typedef struct {
    uintptr_t patch_site;
    uint32_t orig_insn;
    uint64_t target_page;
    CodeBank *source, *target;
} DirectPatch;

AArch64ShadowStats aarch64_shadow_stats;

static _Atomic(AArch64ShadowPage *) shadow_table[FN_TABLE_SIZE];
static AArch64ShadowPage *page_buckets[PAGE_BUCKETS];
static _Atomic(size_t) bank_readers;

static inline size_t page_bucket_index(uint64_t guest_page) {
    uint64_t k = guest_page >> FN_CODE_SHIFT;
    return (size_t)((k ^ (k >> 12)) & (PAGE_BUCKETS - 1));
}

static struct {
    const AArch64ShadowHost *host;
    _Atomic(CodeBank *) banks;
    CodeBank *static_bank, *jit_bank, *detached;
    size_t retired_count;
    int sparse_pending;
    uint64_t epoch;
    int64_t next_kick_ns;
    AArch64ThreadState *active;
    _Atomic(uint64_t) next_gen;
    // The threads' return stacks (arch/aarch64/shadow_emit.c, "The return stack") hold host
    // addresses of translations: `returns_stale` once one of those goes or stops being right (its
    // page dropped or replaced, its bank retired), until drop_return_stacks empties them all.
    // return_gen counts those drops: a thread's stack is of the one in its ret_gen.
    uint64_t return_gen;
    int returns_stale;
    Watch *watches;
    size_t watch_count, watch_capacity;
    DirectPatch *patches;
    size_t patch_count, patch_capacity;
    // Host threads in a host write scope (aarch64_shadow_host_enter): the watches stay released.
    size_t host_writers;
    // Shared code: pages translated from a shared executable mapping, which another mapping of the
    // same object may write at another address (a dual-mapped JIT). While the engine holds such
    // pages (SHARED_ARMED) every writable shared mapping is read-only on the host, and a write to
    // one, a host write scope or any change of guest memory drops all of shared code. `shared`
    // holds the shared mappings as they were when it was armed; after a write dropped it
    // (SHARED_DROPPED) it tells a write another thread made at the same time to retry. Only with
    // AArch64ShadowHost.protect_shared.
    GuestRegion *shared;
    size_t shared_count;
    int shared_state;
} engine;

static _Thread_local size_t host_scopes, blocked_scopes;

void aarch64_shadow_init(const AArch64ShadowHost *host) {
    engine.host = host;
    engine.return_gen = 1; // the threads' states start zeroed, their ret_gen 0
}

// Every thread's return stack forgets what it holds: the pinned threads' now, which may be running
// translated code meanwhile (aarch64_return_stack_clear), the others' when they enter it again
// (pin_entry). Before anything that made the stacks stale gives up the engine lock, so that a
// thread that synchronises with it through the guest's memory no longer returns into the old code.
static void drop_return_stacks(void) {
    if (!engine.returns_stale) return;
    engine.returns_stale = 0;
    ++engine.return_gen;
    for (AArch64ThreadState *thread = engine.active; thread; thread = thread->shadow_next) {
        aarch64_return_stack_clear(thread);
        thread->ret_gen = engine.return_gen;
    }
}

uintptr_t aarch64_shadow_table(void) { return (uintptr_t)shadow_table; }

static uintptr_t fixed_bias(void) { return *engine.host->fixed_bias; }

static int redirect_low_window(void) {
    return engine.host->redirect_low_window ? *engine.host->redirect_low_window : fixed_bias() != 0;
}

static size_t table_index(uint64_t guest_page) {
    return (size_t)((guest_page >> FN_CODE_SHIFT) & (FN_TABLE_SIZE - 1));
}

static CodeBank *allocate_bank(size_t size) {
    unsigned char *mem = engine.host->allocate_code(size);
    if (!mem) return NULL;
    CodeBank *bank = calloc(1, sizeof(*bank));
    if (!bank) { engine.host->release_code(mem, size); return NULL; }
    uint32_t header[FN_BANK_HEADER_SIZE / 4];
    if (aarch64_build_bank_header(header, sizeof(header))) {
        free(bank);
        engine.host->release_code(mem, size);
        return NULL;
    }
    engine.host->write_code(mem, header, sizeof(header));
    bank->base = mem;
    bank->capacity = size;
    bank->used = FN_BANK_HEADER_SIZE;
    atomic_init(&bank->pages, NULL);
    atomic_init(&bank->next, atomic_load_explicit(&engine.banks, memory_order_relaxed));
    atomic_store(&engine.banks, bank);
    return bank;
}

static void free_bank(CodeBank *bank) {
    AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_relaxed);
    while (page) {
        AArch64ShadowPage *next = page->next_in_bank;
        aarch64_page_free_offsets(page);
        free(page->stub_pcs);
        free(page->snapshot);
        free(page);
        page = next;
    }
    engine.host->release_code(bank->base, bank->capacity);
    free(bank);
    ++aarch64_shadow_stats.reclaimed_banks;
}

static void retire_bank(CodeBank *bank) {
    if (bank->retired_at) return;
    // The bank is already out of the guest page cache. Remove both incoming and outgoing direct
    // links before allowing new entries on the next epoch. Older entries may have fetched a
    // patched instruction already, and keep the bank alive until their next host continuation.
    for (size_t i = 0; i < engine.patch_count;) {
        DirectPatch patch = engine.patches[i];
        if (patch.source != bank && patch.target != bank) {
            ++i;
            continue;
        }
        engine.host->patch_code((uint32_t *)patch.patch_site, patch.orig_insn);
        engine.patches[i] = engine.patches[--engine.patch_count];
    }
    bank->retired_at = ++engine.epoch;
    ++engine.retired_count;
    engine.returns_stale = 1;
}

static int bank_is_sparse(const CodeBank *bank) {
    return bank->live_bytes <= (bank->used - FN_BANK_HEADER_SIZE) / 4;
}

static void retire_sparse_banks(void) {
    engine.sparse_pending = 0;
    for (CodeBank *bank = atomic_load(&engine.banks); bank; bank = atomic_load(&bank->next)) {
        if (bank->retired_at || bank == engine.static_bank || bank == engine.jit_bank || !bank_is_sparse(bank))
            continue;
        for (AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_relaxed);
             page; page = page->next_in_bank) {
            AArch64ShadowPage **link = &page_buckets[page_bucket_index(page->guest_page)];
            while (*link && *link != page) link = &(*link)->next_in_bucket;
            if (!*link) continue;
            *link = page->next_in_bucket;
            size_t idx = table_index(page->guest_page);
            if (atomic_load_explicit(&shadow_table[idx], memory_order_relaxed) == page)
                atomic_store_explicit(&shadow_table[idx], NULL, memory_order_release);
        }
        bank->live_bytes = 0;
        retire_bank(bank);
    }
}

static void consider_retiring(CodeBank *bank) {
    if (bank == engine.static_bank || bank == engine.jit_bank) return;
    if (!bank->live_bytes) retire_bank(bank);
    else if (bank_is_sparse(bank)) engine.sparse_pending = 1;
}

static void request_reentry(uint64_t oldest) {
    if (!engine.host->request_reentry || oldest == engine.epoch) return;
    int64_t now = kernel_clock_monotonic_ns();
    if (now < engine.next_kick_ns) return;
    engine.next_kick_ns = now + REENTRY_INTERVAL_NS;
    for (AArch64ThreadState *thread = engine.active; thread; thread = thread->shadow_next) {
        if (thread->shadow_epoch == engine.epoch) continue;
        atomic_store_explicit(&thread->shadow_reentry, 1, memory_order_relaxed);
        engine.host->request_reentry(thread);
    }
}

static void collect_banks(void) {
    if (engine.sparse_pending) retire_sparse_banks();
    if (!engine.retired_count) return;
    uint64_t oldest = engine.epoch;
    for (AArch64ThreadState *thread = engine.active; thread; thread = thread->shadow_next)
        if (thread->shadow_epoch < oldest) oldest = thread->shadow_epoch;
    request_reentry(oldest);
    _Atomic(CodeBank *) *link = &engine.banks;
    for (CodeBank *bank = atomic_load(link); bank;) {
        CodeBank *next = atomic_load(&bank->next);
        if (bank->retired_at && bank->retired_at <= oldest) {
            atomic_store(link, next);
            bank->detached_next = engine.detached;
            engine.detached = bank;
        } else {
            link = &bank->next;
        }
        bank = next;
    }
    // Signal and exception handlers walk the bank list without the engine lock. The sequentially
    // consistent links and reader count ensure that readers starting after this check can only
    // see the new list, while readers of the old links must finish before their metadata is freed.
    if (atomic_load(&bank_readers)) return;
    while (engine.detached) {
        CodeBank *bank = engine.detached;
        engine.detached = bank->detached_next;
        free_bank(bank);
        --engine.retired_count;
    }
}

static void pin_entry(AArch64ThreadState *state) {
    drop_return_stacks();
    if (state->ret_gen != engine.return_gen) {
        aarch64_return_stack_clear(state);
        state->ret_gen = engine.return_gen;
    }
    state->shadow_epoch = engine.epoch;
    atomic_store_explicit(&state->shadow_reentry, 0, memory_order_relaxed);
    if (state->shadow_link) return;
    state->shadow_next = engine.active;
    state->shadow_link = &engine.active;
    if (engine.active) engine.active->shadow_link = &state->shadow_next;
    engine.active = state;
}

void aarch64_shadow_leave_locked(AArch64ThreadState *state) {
#if AARCH64_SHADOW_COUNTERS
    for (int kind = 0; kind < AARCH64_COUNT_KINDS; ++kind) {
        aarch64_shadow_stats.counts[kind] += state->counts[kind];
        state->counts[kind] = 0;
    }
#endif
    if (!state->shadow_link) return;
    *state->shadow_link = state->shadow_next;
    if (state->shadow_next) state->shadow_next->shadow_link = state->shadow_link;
    state->shadow_link = NULL;
    state->shadow_next = NULL;
    atomic_store_explicit(&state->shadow_reentry, 0, memory_order_relaxed);
    // This can be the last user before the guest blocks indefinitely in the host.
    collect_banks();
    drop_return_stacks();
}

static void evict_page_from_table(uint64_t guest_page) {
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[idx], memory_order_relaxed);
    if (cur && cur->guest_page == guest_page) {
        atomic_store_explicit(&shadow_table[idx], NULL, memory_order_release);
        ++aarch64_shadow_stats.invalidated_pages;
        engine.returns_stale = 1;
    }
}

static void remove_cached_page(AArch64ShadowPage **link) {
    AArch64ShadowPage *page = *link;
    *link = page->next_in_bucket;
    CodeBank *bank = page->bank;
    bank->live_bytes -= page->shadow_bytes;
    consider_retiring(bank);
}

static void remove_cached_range(uint64_t start, size_t size) {
    uint64_t first = start & ~(uint64_t)(FN_CODE_SIZE - 1);
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) &
                    ~(uint64_t)(FN_CODE_SIZE - 1);
    if ((last - first) / FN_CODE_SIZE < PAGE_BUCKETS) {
        for (uint64_t address = first;; address += FN_CODE_SIZE) {
            AArch64ShadowPage **link = &page_buckets[page_bucket_index(address)];
            while (*link && (*link)->guest_page != address) link = &(*link)->next_in_bucket;
            if (*link) remove_cached_page(link);
            if (address == last) break;
        }
    } else {
        for (size_t i = 0; i < PAGE_BUCKETS; ++i) {
            AArch64ShadowPage **link = &page_buckets[i];
            while (*link) {
                if ((*link)->guest_page >= first && (*link)->guest_page <= last) remove_cached_page(link);
                else link = &(*link)->next_in_bucket;
            }
        }
    }
}

static void evict_watched_page(uint64_t page) {
    for (size_t offset = 0; offset < FN_PAGE_SIZE; offset += FN_CODE_SIZE)
        evict_page_from_table(page + offset);
}

static int release_watch(Watch *watch) {
    if (!watch->protected) return 0;
    evict_watched_page(watch->page);
    if (engine.host->protect(watch->page, FN_PAGE_SIZE, 1)) return -1;
    watch->protected = 0;
    return 0;
}

// The watches of the pages of [start, start + size) end: with restore_on_invalidate their pages are
// writable again, otherwise the change of guest memory that invalidates them sets their protection.
static void drop_watch_range(uint64_t start, size_t size) {
    uint64_t mask = FN_PAGE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (engine.watches[i].page >= first && engine.watches[i].page <= last) {
            if (engine.host->restore_on_invalidate) {
                if (!engine.watches[i].protected) continue;
                engine.host->protect(engine.watches[i].page, FN_PAGE_SIZE, 1);
            }
            engine.watches[i].protected = 0;
        }
}

static void invalidate_locked(uint64_t start, size_t size);
static void invalidate_code_locked(uint64_t start, size_t size);

static void protect_shared(GuestRegion region, int writable) {
    engine.host->protect_shared(region.start.value, (size_t)region.size, writable);
}

// Shared code is about to be translated: makes every writable shared mapping read-only, unless
// that is done already or a thread is in a host write scope (as arm_watch). 0, or -1 without
// memory for the list.
//
// Mirror: engine/shadow/x86_64.c arm_shared_locked; the same scheme on the x86-64 engine.
static int arm_shared_locked(void) {
    if (engine.shared_state == SHARED_ARMED || !engine.host->watch || engine.host_writers) return 0;
    const GuestMemory *memory = engine.host->memory;
    size_t count = 0;
    for (size_t i = 0; i < memory->region_count; ++i) count += !!(memory->regions[i].permissions & GUEST_SHARED);
    GuestRegion *list = realloc(engine.shared, count * sizeof(*list));
    if (!list) return -1;
    engine.shared = list;
    engine.shared_count = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if (!(region.permissions & GUEST_SHARED)) continue;
        list[engine.shared_count++] = region;
        if (region.permissions & GUEST_WRITE) protect_shared(region, 0);
    }
    engine.shared_state = SHARED_ARMED;
    return 0;
}

// Makes the writable shared mappings writable again.
static void unprotect_shared_locked(void) {
    if (engine.shared_state != SHARED_ARMED) return;
    for (size_t i = 0; i < engine.shared_count; ++i)
        if (engine.shared[i].permissions & GUEST_WRITE) protect_shared(engine.shared[i], 1);
}

// Makes the writable shared mappings writable again and drops every page of shared code. `keep`:
// the list stays, to retry writes that faulted at the same time; otherwise guest memory is about to
// change and the list goes.
static void drop_shared_locked(int keep) {
    if (engine.shared_state == SHARED_ARMED) {
        unprotect_shared_locked();
        for (size_t i = 0; i < engine.shared_count; ++i)
            if (engine.shared[i].permissions & GUEST_EXEC)
                invalidate_locked(engine.shared[i].start.value, (size_t)engine.shared[i].size);
        ++aarch64_shadow_stats.shared_code_drops;
    }
    if (!keep) engine.shared_count = 0;
    engine.shared_state = keep && engine.shared_count ? SHARED_DROPPED : SHARED_NONE;
}

static int in_shared_locked(uint64_t address) {
    for (size_t i = 0; i < engine.shared_count; ++i) {
        GuestRegion region = engine.shared[i];
        if ((region.permissions & GUEST_WRITE) && address - region.start.value < region.size) return 1;
    }
    return 0;
}

void aarch64_shadow_invalidate(uint64_t start, size_t size) {
    // Any change may add or remove a mapping of the objects shared code comes from.
    if (engine.shared_state != SHARED_NONE) drop_shared_locked(0);
    invalidate_locked(start, size);
    if (size) remove_cached_range(start, size);
    drop_return_stacks();
}

static void invalidate_locked(uint64_t start, size_t size) {
    if (!size) return;
    drop_watch_range(start, size);
    invalidate_code_locked(start, size);
}

static void invalidate_code_locked(uint64_t start, size_t size) {
    uint64_t mask = FN_CODE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    for (size_t i = 0; i < engine.patch_count; ++i) {
        if (engine.patches[i].target_page >= first && engine.patches[i].target_page <= last) {
            engine.host->patch_code((uint32_t *)engine.patches[i].patch_site, engine.patches[i].orig_insn);
            engine.patches[i] = engine.patches[--engine.patch_count];
            --i;
        }
    }
    if ((last - first) / FN_CODE_SIZE < FN_TABLE_SIZE) {
        for (uint64_t page = first;; page += FN_CODE_SIZE) {
            evict_page_from_table(page);
            if (page == last) break;
        }
    } else {
        for (size_t i = 0; i < FN_TABLE_SIZE; ++i) {
            AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[i], memory_order_relaxed);
            if (cur && cur->guest_page >= first && cur->guest_page <= last) {
                atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
                ++aarch64_shadow_stats.invalidated_pages;
                engine.returns_stale = 1;
            }
        }
    }
}

static void invalidate_copy_aliases(const GuestMemory *memory, GuestRegion dst, uint64_t start, size_t size) {
    uint64_t base = start < dst.start.value ? dst.start.value : start;
    uint64_t offset = dst.offset + (base - dst.start.value);
    uint64_t bytes = size - (base - start);
    uint64_t available = dst.size - (base - dst.start.value);
    if (bytes > available) bytes = available;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion alias = memory->regions[i];
        if ((alias.permissions & (GUEST_SHARED | GUEST_EXEC)) != (GUEST_SHARED | GUEST_EXEC)) continue;
        if (!kernel_object_valid(dst.object) || !kernel_object_valid(alias.object)) {
            // Without an object identity these views may overlap anywhere.
            invalidate_code_locked(alias.start.value, (size_t)alias.size);
            continue;
        }
        if (!kernel_object_same(dst.object, alias.object)) continue;
        uint64_t common = offset > alias.offset ? offset : alias.offset;
        uint64_t in_write = common - offset, in_alias = common - alias.offset;
        if (in_write >= bytes || in_alias >= alias.size) continue;
        uint64_t overlap = bytes - in_write;
        if (overlap > alias.size - in_alias) overlap = alias.size - in_alias;
        invalidate_code_locked(alias.start.value + in_alias, (size_t)overlap);
    }
}

// The copy runs under the process lock, so another thread can only publish a translation after
// the bytes and write protections below are final. A lookup already in flight keeps its old code
// through the existing execution epoch.
size_t aarch64_shadow_copy_out(const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                               const void *src, size_t size) {
    unsigned permissions = region->permissions;
    if (!(permissions & (GUEST_SHARED | GUEST_EXEC))) {
        memcpy(guest_memory_data(memory, dst.value), src, size);
        return size;
    }

    uint64_t first = dst.value & ~(uint64_t)(FN_PAGE_SIZE - 1);
    uint64_t last = (dst.value + size - 1) & ~(uint64_t)(FN_PAGE_SIZE - 1);
    size_t page_bytes = (size_t)(last - first) + FN_PAGE_SIZE;
    int guarded = (permissions & GUEST_SHARED) && engine.shared_state == SHARED_ARMED;
    if (permissions & GUEST_SHARED) invalidate_copy_aliases(memory, *region, first, page_bytes);
    else invalidate_code_locked(first, page_bytes);
    drop_return_stacks();

    if (guarded) {
        // Any byte in the reopened pages may be written by another guest thread during the copy.
        if (engine.host->protect(first, page_bytes, 1)) return 0;
    } else if (permissions & GUEST_EXEC) {
        for (size_t i = 0; i < engine.watch_count; ++i) {
            Watch *watch = &engine.watches[i];
            if (watch->page >= first && watch->page <= last && release_watch(watch)) return 0;
        }
    }
    memcpy(guest_memory_data(memory, dst.value), src, size);
    if (guarded && engine.host->protect(first, page_bytes, 0)) abort();
    return size;
}

void aarch64_shadow_host_enter(void) {
    ++host_scopes;
    ++engine.host_writers;
    if (engine.shared_state == SHARED_ARMED) drop_shared_locked(1);
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (release_watch(&engine.watches[i])) abort();
    drop_return_stacks();
}

void aarch64_shadow_host_leave(void) {
    if (!engine.host_writers || !host_scopes) abort();
    --host_scopes;
    --engine.host_writers;
}

void aarch64_shadow_host_block(void) {
    if (blocked_scopes) abort();
    blocked_scopes = host_scopes;
    engine.host_writers -= host_scopes;
    host_scopes = 0;
}

void aarch64_shadow_host_unblock(void) {
    host_scopes = blocked_scopes;
    engine.host_writers += blocked_scopes;
    blocked_scopes = 0;
    if (!host_scopes) return;
    if (engine.shared_state == SHARED_ARMED) drop_shared_locked(1);
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (release_watch(&engine.watches[i])) abort();
    drop_return_stacks();
}

static int arm_watch(uint64_t guest_page) {
    if (!engine.host->watch || engine.host_writers) return 0;
    size_t i;
    for (i = 0; i < engine.watch_count; ++i)
        if (engine.watches[i].page == guest_page) break;
    if (i == engine.watch_count) {
        if (engine.watch_count == engine.watch_capacity) {
            size_t cap = engine.watch_capacity ? engine.watch_capacity * 2 : 32;
            Watch *next = realloc(engine.watches, cap * sizeof(*next));
            if (!next) return 0;
            engine.watches = next;
            engine.watch_capacity = cap;
        }
        engine.watches[engine.watch_count++] = (Watch){.page = guest_page, .protected = 0};
    }
    Watch *watch = &engine.watches[i];
    if (!watch->protected) {
        if (engine.host->protect(guest_page, FN_PAGE_SIZE, 0)) return 0;
        watch->protected = 1;
    }
    return 1;
}

int aarch64_shadow_write_fault(uint64_t guest_addr) {
    if (engine.shared_state != SHARED_NONE && in_shared_locked(guest_addr)) {
        // A write to a writable shared mapping (or a retry of one that faulted with it).
        drop_shared_locked(1);
        drop_return_stacks();
        return 1;
    }
    uint64_t guest_page = guest_addr & ~(uint64_t)(FN_PAGE_SIZE - 1);
    for (size_t i = 0; i < engine.watch_count; ++i) {
        if (engine.watches[i].page != guest_page) continue;
        if (guest_memory_prefix(engine.host->memory, (GuestAddress){guest_addr}, 1, GUEST_WRITE) != 1)
            return 0;
        if (!engine.watches[i].protected) return 1;
        int failed = release_watch(&engine.watches[i]);
        drop_return_stacks();
        if (failed) return 0;
        ++aarch64_shadow_stats.rwx_write_faults;
        return 1;
    }
    return 0;
}

int aarch64_shadow_unwatch(uint64_t guest_page) {
    for (size_t i = 0; i < engine.watch_count; ++i) {
        if (engine.watches[i].page == guest_page && engine.watches[i].protected) {
            evict_watched_page(guest_page);
            drop_return_stacks();
            engine.host->protect(guest_page, FN_PAGE_SIZE, 1);
            engine.watches[i].protected = 0;
            return 1;
        }
    }
    return 0;
}

static int page_is_immutable(const GuestMemory *memory, uint64_t guest_page) {
    // Shared code can change through another mapping, which the engine watches for only with
    // protect_shared.
    unsigned shared = engine.host->protect_shared ? GUEST_SHARED : 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t off = guest_page - r.start.value;
        if (off < r.size && FN_CODE_SIZE <= r.size - off)
            return (r.permissions & (GUEST_EXEC | GUEST_WRITE | shared)) == GUEST_EXEC;
    }
    return 0;
}

static AArch64ShadowPage *translate_page_locked(uint64_t guest_page) {
    const GuestMemory *memory = engine.host->memory;
    const uint32_t *source = guest_memory_data(memory, guest_page);
    int immutable = page_is_immutable(memory, guest_page);
    int writable = guest_memory_prefix(memory, (GuestAddress){guest_page}, FN_CODE_SIZE, GUEST_WRITE) == FN_CODE_SIZE;
    if (writable) arm_watch(guest_page & ~(uint64_t)(FN_PAGE_SIZE - 1));
    if (engine.host->protect_shared &&
        guest_memory_prefix(memory, (GuestAddress){guest_page}, 1, GUEST_SHARED) == 1 && arm_shared_locked())
        return NULL;

    size_t bucket = page_bucket_index(guest_page);
    unsigned char digest[SHA256_DIGEST_BYTES] = {0};
    if (immutable) sha256(source, FN_CODE_SIZE, digest);
    AArch64ShadowPage **cached = &page_buckets[bucket];
    while (*cached && (*cached)->guest_page != guest_page) cached = &(*cached)->next_in_bucket;
    if (*cached && aarch64_page_same_source(*cached, source, immutable, digest)) {
        atomic_store_explicit(&shadow_table[table_index(guest_page)], *cached, memory_order_release);
        return *cached;
    }

    // A page the guest cannot write is translated in place (see AArch64ShadowPage.snapshot).
    uint32_t *snapshot = NULL;
    if (!immutable) {
        snapshot = malloc(FN_CODE_SIZE);
        if (!snapshot) return NULL;
        memcpy(snapshot, source, FN_CODE_SIZE);
    }

    CodeBank **current = immutable ? &engine.static_bank : &engine.jit_bank;
    CodeBank *bank = *current;
    if (!bank || bank->capacity - bank->used < RESERVE_PAGE_BYTES) {
        CodeBank *fresh = allocate_bank(immutable ? STATIC_BANK_BYTES : JIT_BANK_BYTES);
        if (!fresh) { free(snapshot); return NULL; }
        *current = fresh;
        if (bank) consider_retiring(bank);
        bank = fresh;
    }

    uintptr_t shadow_base = (uintptr_t)(bank->base + bank->used);
    AArch64TranslateRequest req = {
        .source = immutable ? source : snapshot, .guest_page = guest_page,
        .bank_base = (uintptr_t)bank->base, .shadow_base = shadow_base,
        .fixed_bias = fixed_bias(), .redirect_low_window = redirect_low_window(),
        .immutable = immutable, .cpu = engine.host->cpu, .isa = engine.host->isa,
    };
    AArch64TranslateResult res;
    if (aarch64_translate_page(&req, &res)) {
        free(snapshot);
        return NULL;
    }

    size_t shadow_bytes = (res.code_bytes + 15u) & ~(size_t)15u;
    AArch64ShadowPage *page = calloc(1, sizeof(*page));
    if (!page) {
        free(res.code); aarch64_offset_map_free(res.offsets); free(res.stub_pcs); free(snapshot);
        return NULL;
    }

    engine.host->write_code((void *)shadow_base, res.code, res.code_bytes);
    free(res.code);
    bank->used += shadow_bytes;

    uint64_t gen = atomic_fetch_add_explicit(&engine.next_gen, 1, memory_order_acq_rel) + 1;
    *page = (AArch64ShadowPage){
        .guest_page = guest_page, .shadow_base = shadow_base,
        .shadow_bytes = shadow_bytes, .main_code_bytes = res.main_code_bytes,
        .stub_pcs = res.stub_pcs, .stub_pc_count = res.stub_pc_count,
        .snapshot = snapshot, .immutable = immutable, .bank = bank,
        .next_in_bank = atomic_load_explicit(&bank->pages, memory_order_relaxed),
    };
    memcpy(page->digest, digest, sizeof(page->digest));
    aarch64_page_take_offsets(page, res.offsets, gen);
    bank->live_bytes += shadow_bytes;
    atomic_store_explicit(&bank->pages, page, memory_order_release);
    if (*cached) {
        remove_cached_page(cached);
        engine.returns_stale = 1; // the page's old translation, which the table may still hold
    }
    page->next_in_bucket = page_buckets[bucket];
    page_buckets[bucket] = page;
    ++aarch64_shadow_stats.translated_pages;

    atomic_store_explicit(&shadow_table[table_index(guest_page)], page, memory_order_release);
    return page;
}

uintptr_t aarch64_shadow_enter_locked(AArch64ThreadState *state, uint64_t guest_pc) {
    // A direct resolver can still be using its old patch site. Collect before moving its
    // pin, and before looking up the next entry, which might be in a sparse bank.
    collect_banks();
    if (guest_pc & 3) return 0;
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    if (guest_memory_prefix(engine.host->memory, (GuestAddress){guest_page}, FN_CODE_SIZE, GUEST_EXEC) != FN_CODE_SIZE)
        return 0;
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *page = atomic_load_explicit(&shadow_table[idx], memory_order_acquire);
    if (!page || page->guest_page != guest_page) {
        page = translate_page_locked(guest_page);
        if (!page) return 0;
    }
    if (state) {
        pin_entry(state);
        state->seen_gen = atomic_load_explicit(&engine.next_gen, memory_order_acquire);
    }
    drop_return_stacks();
    size_t word = (size_t)((guest_pc - guest_page) >> 2);
    return page->shadow_base + aarch64_offset_bytes(&page->offsets, word);
}

// SIGSEGV, SIGILL and SIGTRAP, as the guest knows them.
enum { LINUX_SIGILL_ = 4, LINUX_SIGTRAP_ = 5, LINUX_SIGSEGV_ = 11 };

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    engine.host->lock();
    ++aarch64_shadow_stats.indirect_misses;
    aarch64_shadow_leave_locked(state);
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    engine.host->unlock();
    if (!shadow) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

// The bank that holds `code`, or NULL.
static CodeBank *bank_of(uintptr_t code) {
    CodeBank *bank = atomic_load_explicit(&engine.banks, memory_order_relaxed);
    while (bank && code - (uintptr_t)bank->base >= bank->capacity)
        bank = atomic_load_explicit(&bank->next, memory_order_relaxed);
    return bank;
}

// Whether the B at `patch_site` can be linked to `shadow`, the translation of a guest pc in `target`:
// a page the guest cannot write (a write to one is not watched for), from a live bank, in reach.
static int linkable(uintptr_t patch_site, CodeBank *source, uintptr_t shadow, const AArch64ShadowPage *target) {
    int64_t delta = (int64_t)shadow - (int64_t)patch_site;
    return shadow && source && !source->retired_at && target && target->immutable && !(delta & 3) &&
           delta >= -(1LL << 27) && delta < (1LL << 27);
}

// Points the B at `patch_site` (linkable) to `shadow` in `target`, remembering how to undo it.
static void link_branch(uintptr_t patch_site, CodeBank *source, uintptr_t shadow, const AArch64ShadowPage *target) {
    uint32_t orig = __atomic_load_n((uint32_t *)patch_site, __ATOMIC_RELAXED);
    uint32_t patched = aarch64_encode_b(((int64_t)shadow - (int64_t)patch_site) / 4);
    if (orig == patched) return;
    if (engine.patch_count == engine.patch_capacity) {
        size_t cap = engine.patch_capacity ? engine.patch_capacity * 2 : 1024;
        DirectPatch *next = realloc(engine.patches, cap * sizeof(*next));
        if (!next) return;
        engine.patches = next;
        engine.patch_capacity = cap;
    }
    engine.patches[engine.patch_count++] = (DirectPatch){
        .patch_site = patch_site, .orig_insn = orig, .target_page = target->guest_page,
        .source = source, .target = target->bank,
    };
    engine.host->patch_code((uint32_t *)patch_site, patched);
    ++aarch64_shadow_stats.direct_patches;
}

// The page that translates guest pc `guest_pc`, as the table has it.
static AArch64ShadowPage *published_page(uint64_t guest_pc) {
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    AArch64ShadowPage *page = atomic_load_explicit(&shadow_table[table_index(guest_page)], memory_order_relaxed);
    return page && page->guest_page == guest_page ? page : NULL;
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc) {
    engine.host->lock();
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    CodeBank *source = bank_of(patch_site);
    AArch64ShadowPage *target = published_page(guest_pc);
    if (linkable(patch_site, source, shadow, target)) link_branch(patch_site, source, shadow, target);
    engine.host->unlock();
    if (!shadow) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

// An inline target site's compare missed (arch/aarch64/shadow_emit.c, "Inline target sites"): the
// site learns its first target, whose translation its B is then linked to as a direct branch's
// (undone as one), or counts another (../../arch/inline_site.h).
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *state, uintptr_t site, uint64_t guest_pc) {
    engine.host->lock();
    ++aarch64_shadow_stats.inline_misses;
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    CodeBank *source = bank_of(site);
    AArch64InlineSite words;
    if (shadow && source && !source->retired_at && aarch64_inline_site(site, &words)) {
        AArch64ShadowPage *target = published_page(guest_pc);
        uintptr_t link = (uintptr_t)words.link;
        switch (aarch64_inline_site_learn(&words, guest_pc, linkable(link, source, shadow, target),
                                          engine.host->patch_code)) {
        case AARCH64_SITE_LEARNED:
            ++aarch64_shadow_stats.inline_sites;
            link_branch(link, source, shadow, target);
            break;
        case AARCH64_SITE_SKIPPED: ++aarch64_shadow_stats.inline_skips; break;
        case AARCH64_SITE_KEPT:
        case AARCH64_SITE_MISSED: break;
        }
    }
    engine.host->unlock();
    if (!shadow) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

// Entry point of the shared async-signal trampoline (arch/aarch64/shadow_entry.S), where a kick or
// a host signal steered the thread: its safe point (aarch64.h).
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *state, uint64_t guest_pc) {
    engine.host->lock();
    aarch64_shadow_leave_locked(state);
    guest_pc = aarch64_shadow_safe_point(engine.host->task(state), state, guest_pc);
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    engine.host->unlock();
    if (!shadow) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid async signal target PC");
    return shadow;
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    uint64_t pc;
    engine.host->lock();
    aarch64_shadow_leave_locked(state);
    uintptr_t shadow = 0;
    if (!aarch64_shadow_trap_signal(engine.host->task(state), state, guest_pc, kind, &pc))
        shadow = aarch64_shadow_enter_locked(state, pc);
    engine.host->unlock();
    if (shadow) return shadow;
    if (kind == FN_TRAP_RAW_SVC) engine.host->fatal(guest_pc, 0, LINUX_SIGILL_, "expected Linux SVC");
    if (kind == FN_TRAP_BRK) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGTRAP_, "guest BRK");
    if (kind == FN_TRAP_ILLEGAL)
        engine.host->fatal(guest_pc, guest_pc, LINUX_SIGILL_, "an instruction the guest's CPU lacks");
    engine.host->fatal(guest_pc, guest_pc, LINUX_SIGILL_, "unsupported instruction");
}

static int find_guest_pc(uintptr_t host_pc, uint64_t *guest_pc, int *in_bank, int exact) {
    int found = 0;
    atomic_fetch_add(&bank_readers, 1);
    for (CodeBank *bank = atomic_load(&engine.banks); bank; bank = atomic_load(&bank->next)) {
        if (host_pc - (uintptr_t)bank->base >= bank->capacity) continue;
        if (in_bank) *in_bank = 1;
        AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_acquire);
        for (; page; page = page->next_in_bank) {
            if (host_pc - page->shadow_base >= page->shadow_bytes) continue;
            if (exact) found = aarch64_shadow_guest_pc_exact(page, host_pc, guest_pc);
            else {
                *guest_pc = aarch64_shadow_guest_pc(page, host_pc);
                found = 1;
            }
            break;
        }
        break;
    }
    atomic_fetch_sub(&bank_readers, 1);
    return found;
}

int aarch64_shadow_find_exact(uintptr_t host_pc, uint64_t *guest_pc, int *in_bank) {
    return find_guest_pc(host_pc, guest_pc, in_bank, 1);
}

int aarch64_shadow_find(uintptr_t host_pc, uint64_t *guest_pc) {
    return find_guest_pc(host_pc, guest_pc, NULL, 0);
}

void aarch64_shadow_reset(void) {
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
        atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
    memset(page_buckets, 0, sizeof(page_buckets));
    engine.watch_count = 0;
    engine.shared_count = 0;
    engine.shared_state = SHARED_NONE;
    engine.static_bank = engine.jit_bank = NULL;
    for (CodeBank *bank = atomic_load(&engine.banks); bank; bank = atomic_load(&bank->next))
        retire_bank(bank);
    collect_banks();
    drop_return_stacks();
}

void aarch64_shadow_forked(int host_writes) {
    engine.host_writers = host_writes ? 1 : 0;
    host_scopes = host_writes ? 1 : 0;
    blocked_scopes = 0;
    unprotect_shared_locked();
    engine.shared_count = 0;
    engine.shared_state = SHARED_NONE;
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
        atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
    memset(page_buckets, 0, sizeof(page_buckets));
    atomic_store(&engine.banks, NULL);
    atomic_store(&bank_readers, 0);
    engine.static_bank = engine.jit_bank = engine.detached = NULL;
    engine.retired_count = 0;
    engine.sparse_pending = 0;
    engine.next_kick_ns = 0;
    engine.active = NULL;
    engine.watch_count = 0;
    engine.patch_count = 0;
    // The forking thread's return stack holds the parent's banks: it starts over when the thread
    // enters translated code again.
    ++engine.return_gen;
    engine.returns_stale = 0;
}

size_t aarch64_shadow_format_stats(char *out, size_t size) {
    const AArch64ShadowStats *s = &aarch64_shadow_stats;
    int used = snprintf(out, size,
                        "pages=%llu indirect_misses=%llu direct_patches=%llu inline_sites=%llu inline_misses=%llu "
                        "inline_skips=%llu reclaimed_banks=%llu rwx_write_faults=%llu invalidated_pages=%llu "
                        "shared_drops=%llu",
                        (unsigned long long)s->translated_pages, (unsigned long long)s->indirect_misses,
                        (unsigned long long)s->direct_patches, (unsigned long long)s->inline_sites,
                        (unsigned long long)s->inline_misses, (unsigned long long)s->inline_skips,
                        (unsigned long long)s->reclaimed_banks, (unsigned long long)s->rwx_write_faults,
                        (unsigned long long)s->invalidated_pages, (unsigned long long)s->shared_code_drops);
#if AARCH64_SHADOW_COUNTERS
    static const char *const kinds[AARCH64_COUNT_KINDS] = {
        "ret_stack", "ret_lookup", "ret_bank", "jump_inline", "jump_lookup", "jump_bank",
    };
    for (int kind = 0; kind < AARCH64_COUNT_KINDS && used >= 0 && (size_t)used < size; ++kind)
        used += snprintf(out + used, size - (size_t)used, " %s=%llu", kinds[kind],
                         (unsigned long long)s->counts[kind]);
#endif
    if (used < 0) return 0;
    return (size_t)used < size ? (size_t)used : size ? size - 1 : 0;
}

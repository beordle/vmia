// The AArch64 shadow engine (aarch64.h): the translations of guest pages in banks of code memory,
// the table translated code looks them up in, the write watches and direct branch patches that
// keep them current, and the entries translated code calls (arch/aarch64/shadow_emit.h). What the
// host provides is in AArch64ShadowHost; the engine holds no host system call of its own.
#include "aarch64.h"
#include "../../core/sha256.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { SHARED_NONE, SHARED_ARMED, SHARED_DROPPED };

enum {
    BANK_BYTES = 64 << 20,
    RESERVE_PAGE_BYTES = FN_PAGE_WORDS * 24 * sizeof(uint32_t),
    PAGE_BUCKETS = 4096,
};

typedef struct CodeBank {
    unsigned char *base;
    size_t capacity;
    size_t used;
    AArch64ShadowPage *pages;
    struct CodeBank *next;
} CodeBank;

typedef struct {
    uintptr_t page;
    int protected;
} Watch;

typedef struct {
    uintptr_t patch_site;
    uint32_t orig_insn;
    uint64_t target_page;
} DirectPatch;

AArch64ShadowStats aarch64_shadow_stats;

static _Atomic(AArch64ShadowPage *) shadow_table[FN_TABLE_SIZE];
static AArch64ShadowPage *page_buckets[PAGE_BUCKETS];

static inline size_t page_bucket_index(uint64_t guest_page) {
    uint64_t k = guest_page >> FN_PAGE_SHIFT;
    return (size_t)((k ^ (k >> 12)) & (PAGE_BUCKETS - 1));
}

static struct {
    const AArch64ShadowHost *host;
    _Atomic(CodeBank *) banks;
    _Atomic(uint64_t) next_gen;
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

void aarch64_shadow_init(const AArch64ShadowHost *host) { engine.host = host; }

uintptr_t aarch64_shadow_table(void) { return (uintptr_t)shadow_table; }

static uintptr_t fixed_bias(void) { return *engine.host->fixed_bias; }

static int redirect_low_window(void) {
    return engine.host->redirect_low_window ? *engine.host->redirect_low_window : fixed_bias() != 0;
}

static size_t table_index(uint64_t guest_page) {
    return (size_t)((guest_page >> FN_PAGE_SHIFT) & (FN_TABLE_SIZE - 1));
}

static CodeBank *allocate_bank(void) {
    unsigned char *mem = engine.host->allocate_code(BANK_BYTES);
    if (!mem) return NULL;
    CodeBank *bank = calloc(1, sizeof(*bank));
    if (!bank) { engine.host->release_code(mem, BANK_BYTES); return NULL; }
    uint32_t header[FN_BANK_HEADER_SIZE / 4];
    if (aarch64_build_bank_header(header, sizeof(header))) {
        free(bank);
        engine.host->release_code(mem, BANK_BYTES);
        return NULL;
    }
    engine.host->write_code(mem, header, sizeof(header));
    bank->base = mem;
    bank->capacity = BANK_BYTES;
    bank->used = FN_BANK_HEADER_SIZE;
    bank->next = atomic_load_explicit(&engine.banks, memory_order_relaxed);
    atomic_store_explicit(&engine.banks, bank, memory_order_release);
    return bank;
}

static void evict_page_from_table(uint64_t guest_page) {
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[idx], memory_order_relaxed);
    if (cur && cur->guest_page == guest_page) {
        atomic_store_explicit(&shadow_table[idx], NULL, memory_order_release);
        ++aarch64_shadow_stats.invalidated_pages;
    }
}

static int release_watch(Watch *watch) {
    if (!watch->protected) return 0;
    evict_page_from_table(watch->page);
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
}

static void invalidate_locked(uint64_t start, size_t size) {
    if (!size) return;
    uint64_t mask = FN_PAGE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    drop_watch_range(start, size);
    for (size_t i = 0; i < engine.patch_count; ++i) {
        if (engine.patches[i].target_page >= first && engine.patches[i].target_page <= last) {
            engine.host->patch_code((uint32_t *)engine.patches[i].patch_site, engine.patches[i].orig_insn);
            engine.patches[i] = engine.patches[--engine.patch_count];
            --i;
        }
    }
    if ((last - first) / FN_PAGE_SIZE < FN_TABLE_SIZE) {
        for (uint64_t page = first;; page += FN_PAGE_SIZE) {
            evict_page_from_table(page);
            if (page == last) break;
        }
    } else {
        for (size_t i = 0; i < FN_TABLE_SIZE; ++i) {
            AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[i], memory_order_relaxed);
            if (cur && cur->guest_page >= first && cur->guest_page <= last) {
                atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
                ++aarch64_shadow_stats.invalidated_pages;
            }
        }
    }
}

void aarch64_shadow_host_enter(void) {
    ++host_scopes;
    ++engine.host_writers;
    if (engine.shared_state == SHARED_ARMED) drop_shared_locked(1);
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (release_watch(&engine.watches[i])) abort();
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
        return 1;
    }
    uint64_t guest_page = guest_addr & ~(uint64_t)(FN_PAGE_SIZE - 1);
    for (size_t i = 0; i < engine.watch_count; ++i) {
        if (engine.watches[i].page != guest_page) continue;
        if (guest_memory_prefix(engine.host->memory, (GuestAddress){guest_addr}, 1, GUEST_WRITE) != 1)
            return 0;
        if (!engine.watches[i].protected) return 1;
        if (release_watch(&engine.watches[i])) return 0;
        ++aarch64_shadow_stats.rwx_write_faults;
        return 1;
    }
    return 0;
}

int aarch64_shadow_unwatch(uint64_t guest_page) {
    for (size_t i = 0; i < engine.watch_count; ++i) {
        if (engine.watches[i].page == guest_page && engine.watches[i].protected) {
            evict_page_from_table(guest_page);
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
        if (off < r.size && FN_PAGE_SIZE <= r.size - off)
            return (r.permissions & (GUEST_EXEC | GUEST_WRITE | shared)) == GUEST_EXEC;
    }
    return 0;
}

static AArch64ShadowPage *translate_page_locked(uint64_t guest_page) {
    const GuestMemory *memory = engine.host->memory;
    const uint32_t *source = guest_memory_data(memory, guest_page);
    int immutable = page_is_immutable(memory, guest_page);
    int writable = guest_memory_prefix(memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_WRITE) == FN_PAGE_SIZE;
    if (writable) arm_watch(guest_page);
    if (engine.host->protect_shared &&
        guest_memory_prefix(memory, (GuestAddress){guest_page}, 1, GUEST_SHARED) == 1 && arm_shared_locked())
        return NULL;

    size_t bucket = page_bucket_index(guest_page);
    unsigned char digest[SHA256_DIGEST_BYTES] = {0};
    if (immutable) sha256(source, FN_PAGE_SIZE, digest);
    for (AArch64ShadowPage *p = page_buckets[bucket]; p; p = p->next_in_bucket) {
        if (p->guest_page == guest_page && aarch64_page_same_source(p, source, immutable, digest)) {
            atomic_store_explicit(&shadow_table[table_index(guest_page)], p, memory_order_release);
            return p;
        }
    }

    // A page the guest cannot write is translated in place (see AArch64ShadowPage.snapshot).
    uint32_t *snapshot = NULL;
    if (!immutable) {
        snapshot = malloc(FN_PAGE_SIZE);
        if (!snapshot) return NULL;
        memcpy(snapshot, source, FN_PAGE_SIZE);
    }

    CodeBank *bank = atomic_load_explicit(&engine.banks, memory_order_relaxed);
    if (!bank || bank->capacity - bank->used < RESERVE_PAGE_BYTES) {
        bank = allocate_bank();
        if (!bank) { free(snapshot); return NULL; }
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
        free(res.code); free(res.offset_map); free(res.stub_pcs); free(snapshot);
        return NULL;
    }

    engine.host->write_code((void *)shadow_base, res.code, res.code_bytes);
    free(res.code);
    bank->used += shadow_bytes;

    uint64_t gen = atomic_fetch_add_explicit(&engine.next_gen, 1, memory_order_acq_rel) + 1;
    *page = (AArch64ShadowPage){
        .guest_page = guest_page, .shadow_base = shadow_base,
        .offset_map = res.offset_map, .generation = gen,
        .shadow_bytes = shadow_bytes, .main_code_bytes = res.main_code_bytes,
        .stub_pcs = res.stub_pcs, .stub_pc_count = res.stub_pc_count,
        .snapshot = snapshot, .immutable = immutable, .next_in_bank = bank->pages,
        .next_in_bucket = page_buckets[bucket],
    };
    memcpy(page->digest, digest, sizeof(page->digest));
    bank->pages = page;
    page_buckets[bucket] = page;
    ++aarch64_shadow_stats.translated_pages;

    atomic_store_explicit(&shadow_table[table_index(guest_page)], page, memory_order_release);
    return page;
}

uintptr_t aarch64_shadow_enter_locked(AArch64ThreadState *state, uint64_t guest_pc) {
    if (guest_pc & 3) return 0;
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (guest_memory_prefix(engine.host->memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_EXEC) != FN_PAGE_SIZE)
        return 0;
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *page = atomic_load_explicit(&shadow_table[idx], memory_order_acquire);
    if (!page || page->guest_page != guest_page) {
        page = translate_page_locked(guest_page);
        if (!page) return 0;
    }
    if (state) state->seen_gen = atomic_load_explicit(&engine.next_gen, memory_order_acquire);
    size_t word = (size_t)((guest_pc - guest_page) >> 2);
    return page->shadow_base + page->offset_map[word];
}

// SIGSEGV, SIGILL and SIGTRAP, as the guest knows them.
enum { LINUX_SIGILL_ = 4, LINUX_SIGTRAP_ = 5, LINUX_SIGSEGV_ = 11 };

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    engine.host->lock();
    ++aarch64_shadow_stats.indirect_misses;
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    engine.host->unlock();
    if (!shadow) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc) {
    engine.host->lock();
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    uint64_t target_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (shadow && page_is_immutable(engine.host->memory, target_page)) {
        int64_t delta = (int64_t)shadow - (int64_t)patch_site;
        if (!(delta & 3) && delta >= -(1LL << 27) && delta < (1LL << 27)) {
            uint32_t orig = __atomic_load_n((uint32_t *)patch_site, __ATOMIC_RELAXED);
            uint32_t patched = aarch64_encode_b(delta / 4);
            if (orig != patched) {
                if (engine.patch_count == engine.patch_capacity) {
                    size_t cap = engine.patch_capacity ? engine.patch_capacity * 2 : 1024;
                    DirectPatch *next = realloc(engine.patches, cap * sizeof(*next));
                    if (next) { engine.patches = next; engine.patch_capacity = cap; }
                }
                if (engine.patch_count < engine.patch_capacity) {
                    engine.patches[engine.patch_count++] = (DirectPatch){
                        .patch_site = patch_site, .orig_insn = orig, .target_page = target_page,
                    };
                    engine.host->patch_code((uint32_t *)patch_site, patched);
                    ++aarch64_shadow_stats.direct_patches;
                }
            }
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
    guest_pc = aarch64_shadow_safe_point(engine.host->task(state), state, guest_pc);
    uintptr_t shadow = aarch64_shadow_enter_locked(state, guest_pc);
    engine.host->unlock();
    if (!shadow) engine.host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid async signal target PC");
    return shadow;
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    uint64_t pc;
    engine.host->lock();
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

int aarch64_shadow_find_exact(uintptr_t host_pc, uint64_t *guest_pc, int *in_bank) {
    for (CodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire); b; b = b->next) {
        if (host_pc < (uintptr_t)b->base || host_pc >= (uintptr_t)b->base + b->capacity) continue;
        if (in_bank) *in_bank = 1;
        for (AArch64ShadowPage *p = b->pages; p; p = p->next_in_bank)
            if (host_pc >= p->shadow_base && host_pc < p->shadow_base + p->shadow_bytes)
                return aarch64_shadow_guest_pc_exact(p, host_pc, guest_pc);
        return 0;
    }
    return 0;
}

int aarch64_shadow_find(uintptr_t host_pc, uint64_t *guest_pc) {
    for (CodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire); b; b = b->next) {
        if (host_pc < (uintptr_t)b->base + FN_BANK_HEADER_SIZE || host_pc >= (uintptr_t)b->base + b->capacity)
            continue;
        for (AArch64ShadowPage *p = b->pages; p; p = p->next_in_bank) {
            if (host_pc >= p->shadow_base && host_pc < p->shadow_base + p->shadow_bytes) {
                *guest_pc = aarch64_shadow_guest_pc(p, host_pc);
                return 1;
            }
        }
    }
    return 0;
}

void aarch64_shadow_reset(void) {
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
        atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
    memset(page_buckets, 0, sizeof(page_buckets));
    engine.watch_count = 0;
    engine.patch_count = 0;
    engine.shared_count = 0;
    engine.shared_state = SHARED_NONE;
    CodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire);
    while (b) {
        AArch64ShadowPage *p = b->pages;
        while (p) {
            AArch64ShadowPage *next = p->next_in_bank;
            free(p);
            p = next;
        }
        b->pages = NULL;
        b->used = FN_BANK_HEADER_SIZE;
        b = b->next;
    }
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
    atomic_store_explicit(&engine.banks, NULL, memory_order_release);
    engine.watch_count = 0;
    engine.patch_count = 0;
}

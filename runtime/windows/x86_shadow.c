#include "x86_shadow.h"
#include "../core/exec_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    X86_BANK_BYTES = 64u << 20,      // 64 MiB per RWX shadow code bank
    X86_MAX_BANKS = 32,
    X86_BLOCK_BUCKETS = 1u << 16,    // 65536 hash buckets for exact block lookup
    X86_WATCH_BUCKETS = 1u << 12,    // 4096 hash buckets for RWX write-watch pages
    X86_PAGE_SIZE = 4096,
};

typedef struct X86Block {
    uint64_t guest_rip;
    size_t guest_bytes;
    uintptr_t shadow_pc;
    size_t code_bytes;
    int immutable;
    struct X86Block *next_bucket;
    struct X86Block *next_all;
} X86Block;

typedef struct DirectPatch {
    uintptr_t patch_site;
    int32_t orig_rel32;
    uint64_t target_rip;
    size_t target_bytes;
    struct DirectPatch *next;
} DirectPatch;

typedef struct WatchPage {
    uint64_t page;
    struct WatchPage *next;
} WatchPage;

X86BlockEntry x86_shadow_table[X86_TABLE_SIZE];

static struct {
    GuestMemory *memory;
    SRWLOCK *memory_lock;
    SRWLOCK lock;
    int trace;

    unsigned char *banks[X86_MAX_BANKS];
    size_t bank_used[X86_MAX_BANKS];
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

static inline size_t table_slot(uint64_t guest_rip) {
    return (size_t)((guest_rip ^ (guest_rip >> 12)) & (X86_TABLE_SIZE - 1));
}

static inline size_t block_bucket(uint64_t guest_rip) {
    return (size_t)((guest_rip ^ (guest_rip >> 11) ^ (guest_rip >> 23)) & (X86_BLOCK_BUCKETS - 1));
}

static inline size_t watch_bucket(uint64_t page) {
    return (size_t)(((page >> 12) ^ (page >> 24)) & (X86_WATCH_BUCKETS - 1));
}

static unsigned char *alloc_bank(uintptr_t hint_addr) {
    if (engine.bank_count >= X86_MAX_BANKS) return NULL;
    void *mem = NULL;
    // Try allocating within +-1 GiB of guest code so RIP-relative stays disp32!
    if (hint_addr) {
        uintptr_t base = (hint_addr + (64u << 20)) & ~(uintptr_t)((1u << 20) - 1);
        for (int tries = 0; tries < 8 && !mem; ++tries) {
            uintptr_t cand = base + (uintptr_t)tries * (128u << 20);
            if (cand < UINT64_C(0x00007fff00000000))
                mem = VirtualAlloc((void *)cand, X86_BANK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        }
    }
    if (!mem)
        mem = VirtualAlloc(NULL, X86_BANK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!mem) return NULL;
    engine.banks[engine.bank_count] = mem;
    engine.bank_used[engine.bank_count] = 0;
    ++engine.bank_count;
    return mem;
}

static unsigned char *reserve_shadow_space(size_t bytes, uintptr_t hint_addr) {
    size_t aligned = (bytes + 15u) & ~(size_t)15u;
    if (engine.bank_count == 0 || engine.bank_used[engine.bank_count - 1] + aligned > X86_BANK_BYTES) {
        if (!alloc_bank(hint_addr)) return NULL;
    }
    size_t idx = engine.bank_count - 1;
    unsigned char *ptr = engine.banks[idx] + engine.bank_used[idx];
    engine.bank_used[idx] += aligned;
    engine.stats.shadow_bytes_used += aligned;
    return ptr;
}

static X86Block *find_block_locked(uint64_t guest_rip) {
    for (X86Block *b = engine.buckets[block_bucket(guest_rip)]; b; b = b->next_bucket)
        if (b->guest_rip == guest_rip) return b;
    return NULL;
}

static void publish_table_slot(uint64_t guest_rip, uintptr_t shadow_pc) {
    size_t idx = table_slot(guest_rip);
    __atomic_store_n(&x86_shadow_table[idx].shadow_pc, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&x86_shadow_table[idx].guest_rip, guest_rip, __ATOMIC_RELEASE);
    __atomic_store_n(&x86_shadow_table[idx].shadow_pc, shadow_pc, __ATOMIC_RELEASE);
}

static void watch_page_locked(uint64_t page) {
    size_t b = watch_bucket(page);
    for (WatchPage *w = engine.watch[b]; w; w = w->next)
        if (w->page == page) return;
    WatchPage *w = malloc(sizeof(*w));
    if (!w) return;
    w->page = page;
    w->next = engine.watch[b];
    engine.watch[b] = w;
    ++engine.watched_count;
    DWORD old;
    VirtualProtect((void *)(uintptr_t)page, X86_PAGE_SIZE, PAGE_READONLY, &old);
}

static int unwatch_page_locked(uint64_t page) {
    size_t b = watch_bucket(page);
    WatchPage **slot = &engine.watch[b];
    while (*slot) {
        if ((*slot)->page == page) {
            WatchPage *victim = *slot;
            *slot = victim->next;
            free(victim);
            --engine.watched_count;
            return 1;
        }
        slot = &(*slot)->next;
    }
    return 0;
}

static int find_exec_region(uint64_t guest_rip, size_t *avail_bytes, unsigned *perms_out) {
    const GuestMemory *mem = engine.memory;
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
static int no_signal(void) { return 0; }

int x86_shadow_init(GuestMemory *memory, SRWLOCK *memory_lock, int trace) {
    memset(&engine, 0, sizeof(engine));
    memset(x86_shadow_table, 0, sizeof(x86_shadow_table));
    engine.memory = memory;
    engine.memory_lock = memory_lock;
    engine.trace = trace;
    InitializeSRWLock(&engine.lock);
    static const ExecHooks hooks = {
        .invalidate = invalidate_range,
        .host_block = no_op,
        .host_unblock = no_op,
        .thread_signal_pending = no_signal,
        .translates_all = 1,
    };
    exec_hooks_set(&hooks);
    return 0;
}

static X86Block *translate_block_locked(uint64_t guest_rip, size_t avail, unsigned perms) {
    int immutable = !(perms & GUEST_WRITE);

    // Reserve a preliminary shadow address by checking current bank head (we need exact shadow_base
    // BEFORE emitting RIP-relative disp32 and direct jmp patch sites!).
    if (engine.bank_count == 0 || engine.bank_used[engine.bank_count - 1] + 16384 > X86_BANK_BYTES) {
        if (!alloc_bank((uintptr_t)guest_rip)) return NULL;
    }
    size_t bank_idx = engine.bank_count - 1;
    unsigned char *dst = engine.banks[bank_idx] + engine.bank_used[bank_idx];

    X86TranslateRequest req = {
        .guest_rip = guest_rip,
        .bytes = (const unsigned char *)(uintptr_t)guest_rip,
        .max_bytes = avail,
        .shadow_base = (uintptr_t)dst,
        .indirect_tramp = (uintptr_t)x86_64_shadow_dispatch_indirect,
        .direct_tramp = (uintptr_t)x86_64_shadow_direct_trampoline,
        .syscall_tramp = (uintptr_t)x86_64_shadow_syscall_trampoline,
        .immutable = immutable,
    };
    X86TranslateResult res = {0};
    if (x86_64_translate_block(&req, &res)) return NULL;

    // Commit exact aligned length in the SAME bank!
    unsigned char *actual = reserve_shadow_space(res.code_bytes, (uintptr_t)guest_rip);
    if (actual != dst) {
        // Should never happen because we checked headroom above, but stay safe:
        free(res.code);
        return NULL;
    }
    memcpy(actual, res.code, res.code_bytes);
    free(res.code);

    if (!immutable) {
        uint64_t p0 = guest_rip & ~(uint64_t)(X86_PAGE_SIZE - 1);
        uint64_t p1 = (guest_rip + res.guest_bytes - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
        for (uint64_t p = p0; p <= p1; p += X86_PAGE_SIZE)
            watch_page_locked(p);
    }

    X86Block *b = malloc(sizeof(*b));
    if (!b) return NULL;
    b->guest_rip = guest_rip;
    b->guest_bytes = res.guest_bytes;
    b->shadow_pc = (uintptr_t)actual;
    b->code_bytes = res.code_bytes;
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
    ++engine.stats.blocks_translated;
    return b;
}

uintptr_t x86_shadow_lookup_or_translate(uint64_t guest_rip) {
    AcquireSRWLockShared(engine.memory_lock);
    AcquireSRWLockExclusive(&engine.lock);

    X86Block *b = find_block_locked(guest_rip);
    if (b) {
        publish_table_slot(guest_rip, b->shadow_pc);
        uintptr_t pc = b->shadow_pc;
        ReleaseSRWLockExclusive(&engine.lock);
        ReleaseSRWLockShared(engine.memory_lock);
        return pc;
    }

    size_t avail = 0;
    unsigned perms = 0;
    if (!find_exec_region(guest_rip, &avail, &perms)) {
        ReleaseSRWLockExclusive(&engine.lock);
        ReleaseSRWLockShared(engine.memory_lock);
        if (engine.trace)
            fprintf(stderr, "elfrun-x86-shadow: jump to non-executable guest RIP %#llx\n",
                    (unsigned long long)guest_rip);
        ExitProcess(139);
    }

    b = translate_block_locked(guest_rip, avail, perms);
    uintptr_t pc = b ? b->shadow_pc : 0;
    ReleaseSRWLockExclusive(&engine.lock);
    ReleaseSRWLockShared(engine.memory_lock);
    if (!pc) {
        fprintf(stderr, "elfrun-x86-shadow: translation failed at %#llx\n", (unsigned long long)guest_rip);
        ExitProcess(125);
    }
    return pc;
}

uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip) {
    (void)state;
    return x86_shadow_lookup_or_translate(guest_rip);
}

uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip) {
    (void)state;
    AcquireSRWLockShared(engine.memory_lock);
    AcquireSRWLockExclusive(&engine.lock);

    X86Block *b = find_block_locked(target_rip);
    if (!b) {
        size_t avail = 0;
        unsigned perms = 0;
        if (!find_exec_region(target_rip, &avail, &perms)) {
            ReleaseSRWLockExclusive(&engine.lock);
            ReleaseSRWLockShared(engine.memory_lock);
            if (engine.trace)
                fprintf(stderr, "elfrun-x86-shadow: direct branch to non-executable guest RIP %#llx\n",
                        (unsigned long long)target_rip);
            ExitProcess(139);
        }
        b = translate_block_locked(target_rip, avail, perms);
    }

    uintptr_t target_pc = b ? b->shadow_pc : 0;
    if (b && b->immutable && patch_site) {
        int64_t delta = (int64_t)target_pc - (int64_t)(patch_site + 5);
        if (delta >= INT32_MIN && delta <= INT32_MAX) {
            unsigned char *site = (unsigned char *)patch_site;
            if (site[0] == 0xe9u) {
                int32_t orig_rel;
                memcpy(&orig_rel, site + 1, 4);
                int32_t new_rel = (int32_t)delta;
                if (orig_rel != new_rel) {
                    DirectPatch *p = malloc(sizeof(*p));
                    if (p) {
                        p->patch_site = patch_site;
                        p->orig_rel32 = orig_rel;
                        p->target_rip = b->guest_rip;
                        p->target_bytes = b->guest_bytes;
                        p->next = engine.patches;
                        engine.patches = p;
                        memcpy(site + 1, &new_rel, 4);
                        ++engine.stats.direct_patches;
                    }
                }
            }
        }
    }

    ReleaseSRWLockExclusive(&engine.lock);
    ReleaseSRWLockShared(engine.memory_lock);
    if (!target_pc) ExitProcess(125);
    return target_pc;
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
                free(p);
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
                size_t idx = table_slot(b->guest_rip);
                if (__atomic_load_n(&x86_shadow_table[idx].guest_rip, __ATOMIC_ACQUIRE) == b->guest_rip) {
                    __atomic_store_n(&x86_shadow_table[idx].shadow_pc, 0, __ATOMIC_RELEASE);
                    __atomic_store_n(&x86_shadow_table[idx].guest_rip, 0, __ATOMIC_RELEASE);
                }
                size_t bkt = block_bucket(b->guest_rip);
                X86Block **bslot = &engine.buckets[bkt];
                while (*bslot && *bslot != b) bslot = &(*bslot)->next_bucket;
                if (*bslot == b) *bslot = b->next_bucket;
                *aslot = b->next_all;
                free(b);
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
                    DWORD old_prot;
                    VirtualProtect((void *)(uintptr_t)p, X86_PAGE_SIZE, PAGE_READWRITE, &old_prot);
                    WatchPage *victim = *slot;
                    *slot = victim->next;
                    free(victim);
                    --engine.watched_count;
                } else {
                    slot = &(*slot)->next;
                }
            }
        }
    }
}

static void invalidate_range(uint64_t start, size_t size) {
    AcquireSRWLockExclusive(&engine.lock);
    invalidate_range_locked(start, size);
    ReleaseSRWLockExclusive(&engine.lock);
}

void x86_shadow_reset_all(void) {
    AcquireSRWLockExclusive(&engine.lock);
    memset(x86_shadow_table, 0, sizeof(x86_shadow_table));
    memset(engine.buckets, 0, sizeof(engine.buckets));
    while (engine.all_blocks) {
        X86Block *next = engine.all_blocks->next_all;
        free(engine.all_blocks);
        engine.all_blocks = next;
    }
    while (engine.patches) {
        DirectPatch *next = engine.patches->next;
        free(engine.patches);
        engine.patches = next;
    }
    for (size_t i = 0; i < X86_WATCH_BUCKETS; ++i) {
        while (engine.watch[i]) {
            WatchPage *next = engine.watch[i]->next;
            free(engine.watch[i]);
            engine.watch[i] = next;
        }
    }
    engine.watched_count = 0;
    engine.min_block_rip = 0;
    engine.max_block_end = 0;
    for (size_t i = 0; i < engine.bank_count; ++i)
        engine.bank_used[i] = 0;
    engine.stats.shadow_bytes_used = 0;
    ReleaseSRWLockExclusive(&engine.lock);
}

LONG WINAPI x86_shadow_handle_veh(EXCEPTION_POINTERS *exception) {
    if (exception->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (exception->ExceptionRecord->NumberParameters < 2 ||
        exception->ExceptionRecord->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH; // not a write fault

    uint64_t fault_addr = (uint64_t)exception->ExceptionRecord->ExceptionInformation[1];
    uint64_t fault_page = fault_addr & ~(uint64_t)(X86_PAGE_SIZE - 1);

    AcquireSRWLockExclusive(&engine.lock);
    if (!unwatch_page_locked(fault_page)) {
        ReleaseSRWLockExclusive(&engine.lock);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    invalidate_range_locked(fault_page, X86_PAGE_SIZE);
    DWORD old;
    VirtualProtect((void *)(uintptr_t)fault_page, X86_PAGE_SIZE, PAGE_READWRITE, &old);
    ++engine.stats.write_watch_faults;
    ReleaseSRWLockExclusive(&engine.lock);
    return EXCEPTION_CONTINUE_EXECUTION;
}

X86ShadowStats x86_shadow_stats(void) {
    return engine.stats;
}

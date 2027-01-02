// The AArch64 shadow engine (aarch64.h): the translations of guest pages in banks of code memory,
// the table translated code looks them up in, the write watches and direct branch patches that
// keep them current, and the entries translated code calls (arch/aarch64/shadow_emit.h). What the
// host provides is in AArch64ShadowHost; the engine holds no host system call of its own.
#include "aarch64.h"
#include "aarch64_aot.h"
#include "code_bloom.h"
#include "code_space.h"
#include "gdb_rsp.h"
#include "slab.h"
#include "translation.h"
#include "watch.h"
#include "../../arch/aarch64/access_decode.h"
#include "../../arch/aarch64/amx.h"
#include "../../arch/aarch64/store_decode.h"
#include "../../arch/aarch64/threaded.h"
#include "core/util/debug_options.h"
#include "core/util/sha256.h"
#include "core/task/clock.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    STATIC_BANK_BYTES = 64 << 20,
    // Rotate writable banks after roughly the same number of translated regions.
    JIT_BANK_BYTES = FN_CODE_SIZE * 1024,
    // The threaded tier's banks (arrays, not code: "The threaded tier") of units the guest cannot
    // change, and of those it can: the latter rotate after the same number of units as code's, an
    // array being about four times a unit (arch/aarch64/threaded.c).
    THREADED_BANK_BYTES = 8 << 20,
    THREADED_JIT_BANK_BYTES = 5 * JIT_BANK_BYTES,
    // The most code a translation of a unit can be (aarch64_translate_page), and the room a thread's
    // code space has at least for the next one (reserve_locked): a translation that does not fit
    // is made again in a space with the most room.
    RESERVE_PAGE_BYTES = FN_MAX_TRANSLATION_WORDS * sizeof(uint32_t),
    SPACE_MIN_CODE = 16 * 1024,
    // What a thread's code space is cut as (code_space.h).
    SPACE_CODE = RESERVE_PAGE_BYTES,
    PAGE_BUCKETS = FN_TABLE_SIZE / 4,
    READ_EPOCHS = 256,
    REENTRY_INTERVAL_NS = 10 * 1000 * 1000,
};

// Translated code reaches its bank's header (the trampolines, at the bank's start) with a B, and
// the code of one translation, stubs included, with CBZ and B.cond: no veneers.
_Static_assert(STATIC_BANK_BYTES <= 128 << 20 && JIT_BANK_BYTES <= 128 << 20, "a bank is within B's reach");
_Static_assert(RESERVE_PAGE_BYTES < 1 << 20, "a translation is within CBZ's reach");

typedef struct AArch64CodeBank {
    unsigned char *base;
    size_t capacity;
    // Its index in engine->spaces, which hands its room out to the threads' code spaces.
    size_t slot;
    // Bytes of translations put into it, its header included, and of those that live still.
    size_t filled;
    size_t live_bytes;
    uint64_t retired_at;
    _Atomic(AArch64ShadowPage *) pages;
    _Atomic(struct AArch64CodeBank *) next;
    struct AArch64CodeBank *detached_next;
    struct AArch64DirectPatch *out_patches;
    // One of the instance's shared banks ("Shared translations"): the engine's record of it, whose
    // memory is the host's (never released), whose room the instance hands out, and which the engine
    // retires only as it leaves sharing or starts a new program.
    int shared;
    // The bank of the image made ahead of time (with `shared`): nothing writes its code, no link
    // and no learning ("Shared translations").
    int fixed;
} CodeBank;

typedef struct AArch64DirectPatch {
    uintptr_t patch_site;
    uint32_t orig_insn;
    uint64_t target_page;
    CodeBank *source, *target;
    struct AArch64DirectPatch *s_prev, *s_next;
    AArch64ShadowPage *target_obj;
    struct AArch64DirectPatch *t_prev, *t_next;
} DirectPatch;

static inline size_t page_bucket_index(uint64_t guest_page) {
    uint64_t k = guest_page >> FN_CODE_SHIFT;
    return (size_t)((k ^ (k >> 12)) & (PAGE_BUCKETS - 1));
}

// The engine of one guest address space (aarch64.h): everything it keeps of the code it translated
// from that memory, and the threads that run it. Each thread's state points to its own
// (AArch64ThreadState.engine).
struct AArch64ShadowSpace {
    const AArch64ShadowHost *host;
    // The table translated code looks pages up in (AArch64ThreadState.table_base), and the pages by
    // guest page; how many threads read the list of banks without the lock (collect_banks).
    _Atomic(AArch64ShadowPage *) table[FN_TABLE_SIZE];
    AArch64ShadowPage *page_buckets[PAGE_BUCKETS];
    ShadowCodeBloom code_bloom;
    _Atomic(size_t) bank_readers;
    AArch64ShadowStats stats;
    _Atomic(CodeBank *) banks;
    CodeBank *static_bank, *jit_bank, *detached;
    size_t retired_count;
    int sparse_pending;
    uint64_t epoch;
    int64_t next_kick_ns;
    AArch64ThreadState *active;
    _Atomic(uint64_t) next_gen;
    _Atomic uint64_t read_epochs[READ_EPOCHS];
    size_t read_region;
    // The threads' return stacks (arch/aarch64/shadow_emit.c, "The return stack") hold host
    // addresses of translations: `returns_stale` once one of those goes or stops being right (its
    // page dropped or replaced, its bank retired), until drop_return_stacks empties them all.
    // return_gen counts those drops: a thread's stack is of the one in its ret_gen.
    uint64_t return_gen;
    int returns_stale;
    // The write watches on pages the guest can write (engine/shadow/watch.h), shared code by object
    // (with AArch64ShadowHost.protect_shared), and the host write scopes, in which nothing is watched.
    ShadowWatch watch;
    // Translations under way with the host's lock let go (translation.h), and the code spaces of
    // the banks (code_space.h); own_spaces are those of translations for no thread.
    ShadowTranslations translations;
    ShadowCodeSpaces spaces;
    ShadowCodeSpace own_spaces[2];
    ShadowWatchOps watch_ops; // the engine's, with write_through when the host can write guest memory
    // The translations the engine shares with the instance's other processes ("Shared
    // translations"): what it keeps of them (share.h), its records of the shared banks (NULL once it
    // left sharing), the shared code space of translations for no thread, and a unit to translate
    // for itself once (plus one; 0: none), whose shared translation could not be published.
    ShadowShare share;
    CodeBank *shared_banks[SHADOW_SHARED_MAX_BANKS];
    CodeBank *aot_bank; // the record of the image made ahead of time's bank, NULL for none
    ShadowCodeSpace own_shared_space;
    uint64_t private_unit;
    // The engine runs the threaded tier, not translated code ("The threaded tier").
    int threaded;
    ShadowSlab patch_pool;
    ShadowSlab page_pool;
};

static _Thread_local size_t host_scopes, blocked_scopes;

// ---- The threaded tier (arch/aarch64/threaded.h; refactor/32-no-jit.md, section 4.1) -------------
//
// An engine whose host cannot generate code (AArch64ShadowHost.allocate_code NULL), or that is told
// to behave as one (`--debug engine=threaded`), runs every guest thread in the threaded tier: a unit
// of guest code becomes an array of operations instead of a translation. Nothing else changes: an
// array is made where a translation would be (translate_unit_locked), from the same copy of the
// unit, into a bank of the same kind (of ordinary memory, CodeBank.base malloc'ed), published in the
// same table by the same page record (shadow_base its array, its offsets an operation's), watched,
// dropped, reclaimed and found again by its source as a translation is. aarch64_shadow_enter_locked
// sends the thread to aarch64_threaded_entry with the guest pc in its state; the tier's loop looks
// units up through aarch64_shadow_threaded_lookup, as translated code looks pages up through the
// table. An engine runs one or the other for all its life; no check is added to translated code or
// its entries.

const DebugOptionInfo aarch64_shadow_debug_options[] = {
    {"engine", "jit|threaded|threaded-only",
     "how guest code runs: translated (the default where the host can generate code), or in the threaded "
     "tier, as on a host that cannot (refactor/32-no-jit.md); threaded-only will also adopt no "
     "translation made ahead of time (none exists yet)"},
    {"amx-emu", NULL,
     "emulate Apple Silicon AMX instructions in pure C instead of native hardware passthrough"},
    {NULL, NULL, NULL},
};

int aarch64_shadow_wants_threaded(const AArch64ShadowHost *host) {
    const char *engine = debug_option("engine");
    return !host->allocate_code ||
           (engine && (!strcmp(engine, "threaded") || !strcmp(engine, "threaded-only")));
}

static const ShadowWatchOps watch_ops;
static int watch_write_through(void *context, uint64_t address, const void *bytes, size_t size);
static const ShadowLockOps lock_ops;
static void share_start(AArch64ShadowSpace *engine);

AArch64ShadowSpace *aarch64_shadow_init(const AArch64ShadowHost *host) {
    // Zero, and untouched until used: the table and the buckets are most of it.
    if (!host->monotonic_ns) return NULL; // AArch64ShadowHost.monotonic_ns
    AArch64ShadowSpace *engine = calloc(1, sizeof(*engine));
    if (!engine) return NULL;
    engine->host = host;
    engine->threaded = aarch64_shadow_wants_threaded(host);
    engine->return_gen = 1; // the threads' states start zeroed, their ret_gen 0
    engine->watch_ops = watch_ops;
    engine->watch_ops.now_ns = host->monotonic_ns; // the watch's pace: the host's clock
    if (host->write_guest) engine->watch_ops.write_through = watch_write_through;
    shadow_watch_init(&engine->watch, &engine->watch_ops, engine, host->memory, FN_PAGE_SIZE);
    shadow_translations_init(&engine->translations, &lock_ops, engine);
    static const ShadowCodeSpaceConfig spaces = {.space_code = SPACE_CODE, .align = 16};
    shadow_code_spaces_init(&engine->spaces, &spaces, engine);
    if (host->shared && !engine->threaded) share_start(engine);
    return engine;
}

// The guest window the engine's code is translated for, NULL for none (AArch64ShadowHost.window).
static const GuestWindow *window_of(const AArch64ShadowSpace *engine) {
    const GuestWindow *window = engine->host->window;
    return window && guest_window_active(window) ? window : NULL;
}

void aarch64_shadow_thread_attach(AArch64ShadowSpace *engine, AArch64ThreadState *state) {
    state->engine = engine;
    state->table_base = (uintptr_t)engine->table;
    // Generations are unique only within this engine.
    memset(&state->threaded.cache, 0, sizeof(state->threaded.cache));
    const GuestWindow *window = window_of(engine);
    if (window) {
        // x27 (the trampolines load it from here): the base, or a chunked window's delta table.
        state->window = window;
        state->fixed_bias = guest_window_chunked(window) ? (uintptr_t)window->delta : window->base;
    }
}

// Every thread's return stack forgets what it holds: the pinned threads' now, which may be running
// translated code meanwhile (aarch64_return_stack_clear), the others' when they enter it again
// (pin_entry). Before anything that made the stacks stale gives up the engine lock, so that a
// thread that synchronises with it through the guest's memory no longer returns into the old code.
static void drop_return_stacks(AArch64ShadowSpace *engine) {
    if (!engine->returns_stale) return;
    engine->returns_stale = 0;
    ++engine->return_gen;
    for (AArch64ThreadState *thread = engine->active; thread; thread = thread->shadow_next) {
        aarch64_return_stack_clear(thread);
        thread->ret_gen = engine->return_gen;
    }
}

// The host's lock as a thread that waits for another's translation lets go of it (translation.h):
// what made the return stacks stale is undone first, as wherever the lock is let go.
static int try_host_lock(void *engine) { return ((AArch64ShadowSpace *)engine)->host->trylock(); }
static void block_on_host_lock(void *engine) { ((AArch64ShadowSpace *)engine)->host->lock(); }
static void lock_engine(void *engine) { shadow_lock_briefly(try_host_lock, block_on_host_lock, engine); }

static void unlock_engine(void *context) {
    AArch64ShadowSpace *engine = context;
    drop_return_stacks(engine);
    engine->host->unlock();
}

static void wait_engine(void *context) {
    AArch64ShadowSpace *engine = context;
    drop_return_stacks(engine);
    engine->host->wait();
}

static void wake_engine(void *context) {
    AArch64ShadowSpace *engine = context;
    engine->host->wake();
}

static const ShadowLockOps lock_ops = {
    .lock = lock_engine, .unlock = unlock_engine, .wait = wait_engine, .wake = wake_engine,
};

// A guest window holds what the low window of fixed programs would (AArch64ShadowHost.window).
static uintptr_t fixed_bias(AArch64ShadowSpace *engine) { return window_of(engine) ? 0 : *engine->host->fixed_bias; }

static int redirect_low_window(AArch64ShadowSpace *engine) {
    if (window_of(engine)) return 0;
    return engine->host->redirect_low_window ? *engine->host->redirect_low_window : fixed_bias(engine) != 0;
}

static size_t table_index(uint64_t guest_page) {
    return (size_t)((guest_page >> FN_CODE_SHIFT) & (FN_TABLE_SIZE - 1));
}

// A bank's memory: code memory, or for the threaded tier's arrays ordinary memory.
static void release_bank_memory(AArch64ShadowSpace *engine, void *mem, size_t size) {
    if (engine->threaded) free(mem);
    else engine->host->release_code(mem, size);
}

// Writes a translation, or an array, into its bank.
static void write_unit(AArch64ShadowSpace *engine, void *destination, const void *source, size_t size) {
    if (engine->threaded) memcpy(destination, source, size);
    else engine->host->write_code(destination, source, size);
}

static CodeBank *allocate_bank(AArch64ShadowSpace *engine, size_t size) {
    unsigned char *mem = engine->threaded ? malloc(size) : engine->host->allocate_code(size);
    if (!mem) return NULL;
    CodeBank *bank = calloc(1, sizeof(*bank));
    if (!bank) { release_bank_memory(engine, mem, size); return NULL; }
    uint32_t header[FN_BANK_HEADER_SIZE / 4];
    if (!engine->threaded && aarch64_build_bank_header(header, sizeof(header))) {
        free(bank);
        release_bank_memory(engine, mem, size);
        return NULL;
    }
    long slot = shadow_code_bank_add(&engine->spaces, (uintptr_t)mem, size, FN_BANK_HEADER_SIZE, bank);
    if (slot < 0) {
        free(bank);
        release_bank_memory(engine, mem, size);
        return NULL;
    }
    if (!engine->threaded) engine->host->write_code(mem, header, sizeof(header));
    bank->base = mem;
    bank->capacity = size;
    bank->slot = (size_t)slot;
    bank->filled = FN_BANK_HEADER_SIZE;
    atomic_init(&bank->pages, NULL);
    atomic_init(&bank->next, atomic_load_explicit(&engine->banks, memory_order_relaxed));
    atomic_store(&engine->banks, bank);
    return bank;
}

static void free_bank(AArch64ShadowSpace *engine, CodeBank *bank) {
    AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_relaxed);
    while (page) {
        AArch64ShadowPage *next = page->next_in_bank;
        if (!page->borrowed_meta) {
            aarch64_page_free_offsets(page);
            free(page->stub_pcs);
        }
        free(page->snapshot);
        shadow_slab_free(&engine->page_pool, page);
        page = next;
    }
    shadow_code_bank_remove(&engine->spaces, bank->slot);
    if (!bank->shared) release_bank_memory(engine, bank->base, bank->capacity);
    free(bank);
    ++engine->stats.reclaimed_banks;
}

static void remove_patch(AArch64ShadowSpace *engine, DirectPatch *p) {
    if (p->source) {
        if (p->s_prev) p->s_prev->s_next = p->s_next;
        else p->source->out_patches = p->s_next;
        if (p->s_next) p->s_next->s_prev = p->s_prev;
        p->source = NULL;
    }
    if (p->target_obj) {
        if (p->t_prev) p->t_prev->t_next = p->t_next;
        else p->target_obj->in_patches = p->t_next;
        if (p->t_next) p->t_next->t_prev = p->t_prev;
        p->target_obj = NULL;
    }
    shadow_slab_free(&engine->patch_pool, p);
}

static void unpatch_page(AArch64ShadowSpace *engine, AArch64ShadowPage *page) {
    while (page->in_patches) {
        DirectPatch *p = page->in_patches;
        engine->host->patch_code((uint32_t *)p->patch_site, p->orig_insn);
        remove_patch(engine, p);
    }
}

static void retire_bank(AArch64ShadowSpace *engine, CodeBank *bank) {
    if (bank->retired_at) return;
    // The bank is already out of the guest page cache. Remove both outgoing and incoming direct
    // links before allowing new entries on the next epoch. Older entries may have fetched a
    // patched instruction already, and keep the bank alive until their next host continuation.
    while (bank->out_patches) {
        DirectPatch *p = bank->out_patches;
        engine->host->patch_code((uint32_t *)p->patch_site, p->orig_insn);
        remove_patch(engine, p);
    }
    for (AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_relaxed);
         page; page = page->next_in_bank)
        unpatch_page(engine, page);
    // The threads' code spaces in it are taken back: translations into them are made again.
    shadow_code_bank_retire(&engine->spaces, bank->slot);
    // Atomic: threads read the epoch without the lock (lookup_unlocked).
    __atomic_store_n(&engine->epoch, engine->epoch + 1, __ATOMIC_RELEASE);
    bank->retired_at = engine->epoch;
    ++engine->retired_count;
    engine->returns_stale = 1;
}

static int bank_is_sparse(const CodeBank *bank) {
    return !bank->shared && bank->live_bytes <= (bank->filled - FN_BANK_HEADER_SIZE) / 4;
}

static void retire_sparse_banks(AArch64ShadowSpace *engine) {
    engine->sparse_pending = 0;
    for (CodeBank *bank = atomic_load(&engine->banks); bank; bank = atomic_load(&bank->next)) {
        if (bank->retired_at || bank == engine->static_bank || bank == engine->jit_bank || !bank_is_sparse(bank))
            continue;
        for (AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_relaxed);
             page; page = page->next_in_bank) {
            AArch64ShadowPage **link = &engine->page_buckets[page_bucket_index(page->guest_page)];
            while (*link && *link != page) link = &(*link)->next_in_bucket;
            if (!*link) continue;
            *link = page->next_in_bucket;
            size_t idx = table_index(page->guest_page);
            if (atomic_load_explicit(&engine->table[idx], memory_order_relaxed) == page)
                atomic_store_explicit(&engine->table[idx], NULL, memory_order_release);
        }
        bank->live_bytes = 0;
        retire_bank(engine, bank);
    }
}

static void consider_retiring(AArch64ShadowSpace *engine, CodeBank *bank) {
    if (bank == engine->static_bank || bank == engine->jit_bank || bank->shared) return;
    if (!bank->live_bytes) retire_bank(engine, bank);
    else if (bank_is_sparse(bank)) engine->sparse_pending = 1;
}

static void request_reentry(AArch64ShadowSpace *engine, uint64_t oldest) {
    if (!engine->host->request_reentry || oldest == engine->epoch) return;
    int64_t now = engine->host->monotonic_ns(); // the engine's own pace, not the guest's clock
    if (now < engine->next_kick_ns) return;
    engine->next_kick_ns = now + REENTRY_INTERVAL_NS;
    for (AArch64ThreadState *thread = engine->active; thread; thread = thread->shadow_next) {
        if (__atomic_load_n(&thread->shadow_epoch, __ATOMIC_RELAXED) == engine->epoch) continue;
        atomic_store_explicit(&thread->shadow_reentry, 1, memory_order_relaxed);
        engine->host->request_reentry(thread);
    }
}

static void collect_banks(AArch64ShadowSpace *engine) {
    if (engine->sparse_pending) retire_sparse_banks(engine);
    if (!engine->retired_count) return;
    // After the banks' pages left the table and their retirement advanced the epoch: pairs with
    // lookup_unlocked's fence. A thread either finds a page gone or says it runs code of an epoch
    // that began after it went.
    atomic_thread_fence(memory_order_seq_cst);
    uint64_t oldest = engine->epoch;
    for (AArch64ThreadState *thread = engine->active; thread; thread = thread->shadow_next) {
        uint64_t epoch = __atomic_load_n(&thread->shadow_epoch, __ATOMIC_RELAXED);
        if (epoch < oldest) oldest = epoch;
    }
    request_reentry(engine, oldest);
    _Atomic(CodeBank *) *link = &engine->banks;
    for (CodeBank *bank = atomic_load(link); bank;) {
        CodeBank *next = atomic_load(&bank->next);
        if (bank->retired_at && bank->retired_at <= oldest) {
            atomic_store(link, next);
            bank->detached_next = engine->detached;
            engine->detached = bank;
        } else {
            link = &bank->next;
        }
        bank = next;
    }
    // Signal and exception handlers walk the bank list without the engine lock. The sequentially
    // consistent links and reader count ensure that readers starting after this check can only
    // see the new list, while readers of the old links must finish before their metadata is freed.
    if (atomic_load(&engine->bank_readers)) return;
    while (engine->detached) {
        CodeBank *bank = engine->detached;
        engine->detached = bank->detached_next;
        free_bank(engine, bank);
        --engine->retired_count;
    }
}

// The thread says it runs code of `epoch` from now on (shadow_epoch), the newest or one it read
// (lookup_unlocked), by itself: the banks retired before it may go once it does. Its return stack
// forgets what it holds first when the epoch is a newer one. drop_return_stacks emptied it as those
// banks retired, but a thread pinned to an older epoch may still run their code meanwhile, as that
// epoch allows, and push the host address of a translation of theirs after that (a BL or BLR): an
// entry no one else empties, which a RET would take into the bank's memory after it went
// (refactor/perf-shadow.md, "返回栈与 bank 回收").
static void advance_epoch(AArch64ThreadState *state, uint64_t epoch) {
    if (__atomic_load_n(&state->shadow_epoch, __ATOMIC_RELAXED) != epoch) aarch64_return_stack_clear(state);
    __atomic_store_n(&state->shadow_epoch, epoch, __ATOMIC_RELAXED);
}

static void pin_entry(AArch64ShadowSpace *engine, AArch64ThreadState *state) {
    drop_return_stacks(engine);
    if (state->ret_gen != engine->return_gen) {
        aarch64_return_stack_clear(state);
        state->ret_gen = engine->return_gen;
    }
    advance_epoch(state, engine->epoch);
    atomic_store_explicit(&state->shadow_reentry, 0, memory_order_relaxed);
    if (state->shadow_link) return;
    state->shadow_next = engine->active;
    state->shadow_link = &engine->active;
    if (engine->active) engine->active->shadow_link = &state->shadow_next;
    engine->active = state;
}

static void flush_synced(AArch64ShadowSpace *engine, AArch64ThreadState *state);

void aarch64_shadow_leave_locked(AArch64ThreadState *state) {
    AArch64ShadowSpace *engine = state->engine;
    flush_synced(engine, state);
#if AARCH64_SHADOW_COUNTERS
    for (int kind = 0; kind < AARCH64_COUNT_KINDS; ++kind) {
        engine->stats.counts[kind] += state->counts[kind];
        state->counts[kind] = 0;
    }
#endif
    if (!state->shadow_link) {
        drop_return_stacks(engine);
        return;
    }
    *state->shadow_link = state->shadow_next;
    if (state->shadow_next) state->shadow_next->shadow_link = state->shadow_link;
    state->shadow_link = NULL;
    state->shadow_next = NULL;
    atomic_store_explicit(&state->shadow_reentry, 0, memory_order_relaxed);
    if (engine->host->on_leave) engine->host->on_leave(state);
    // This can be the last user before the guest blocks indefinitely in the host.
    collect_banks(engine);
    drop_return_stacks(engine);
}

size_t aarch64_shadow_rendezvous_kick_locked(AArch64ShadowSpace *engine,
                                             const AArch64ThreadState *caller,
                                             int (*predicate)(const AArch64ThreadState *)) {
    if (!engine) return 0;
    size_t waiting = 0;
    for (AArch64ThreadState *thread = engine->active; thread; thread = thread->shadow_next) {
        if (thread == caller) continue;
        if (predicate && !predicate(thread)) continue;
        atomic_store_explicit(&thread->shadow_reentry, 1, memory_order_relaxed);
        if (engine->host->request_reentry) engine->host->request_reentry(thread);
        ++waiting;
    }
    return waiting;
}

static void evict_page_from_table(AArch64ShadowSpace *engine, uint64_t guest_page) {
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *cur = atomic_load_explicit(&engine->table[idx], memory_order_relaxed);
    if (cur && cur->guest_page == guest_page) {
        unpatch_page(engine, cur);
        atomic_store_explicit(&engine->table[idx], NULL, memory_order_release);
        ++engine->stats.invalidated_pages;
        engine->returns_stale = 1;
    }
}

static void remove_cached_page(AArch64ShadowSpace *engine, AArch64ShadowPage **link) {
    AArch64ShadowPage *page = *link;
    unpatch_page(engine, page);
    *link = page->next_in_bucket;
    CodeBank *bank = page->bank;
    bank->live_bytes -= page->shadow_bytes;
    consider_retiring(engine, bank);
}

static inline void mark_code_region(AArch64ShadowSpace *engine, uint64_t guest_page) {
    shadow_code_bloom_mark_addr(&engine->code_bloom, guest_page);
}

static inline int range_may_have_code(const AArch64ShadowSpace *engine, uint64_t first, uint64_t last) {
    return shadow_code_bloom_may_contain_inclusive(&engine->code_bloom, first, last);
}

static void remove_cached_range(AArch64ShadowSpace *engine, uint64_t start, size_t size) {
    uint64_t first = start & ~(uint64_t)(FN_CODE_SIZE - 1);
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) &
                    ~(uint64_t)(FN_CODE_SIZE - 1);
    if (!range_may_have_code(engine, first, last)) return;
    if ((last - first) / FN_CODE_SIZE < PAGE_BUCKETS) {
        for (uint64_t address = first;; address += FN_CODE_SIZE) {
            AArch64ShadowPage **link = &engine->page_buckets[page_bucket_index(address)];
            while (*link && (*link)->guest_page != address) link = &(*link)->next_in_bucket;
            if (*link) remove_cached_page(engine, link);
            if (address == last) break;
        }
    } else {
        for (size_t i = 0; i < PAGE_BUCKETS; ++i) {
            AArch64ShadowPage **link = &engine->page_buckets[i];
            while (*link) {
                if ((*link)->guest_page >= first && (*link)->guest_page <= last) remove_cached_page(engine, link);
                else link = &(*link)->next_in_bucket;
            }
        }
    }
}

static void invalidate_code_locked(AArch64ShadowSpace *engine, uint64_t start, size_t size);

// ---- Write watches (engine/shadow/watch.h) ------------------------------------------------------

// The end of [start, start + size), or UINT64_MAX when that is past the address space.
static uint64_t range_end(uint64_t start, uint64_t size) { return size > UINT64_MAX - start ? UINT64_MAX : start + size; }

static int watch_protect(void *context, uint64_t address, size_t size, int writable, int shared) {
    AArch64ShadowSpace *engine = context;
    if (shared && engine->host->protect_shared) {
        engine->host->protect_shared(address, size, writable);
        return 0;
    }
    return engine->host->protect(address, size, writable);
}

static int watch_write_through(void *context, uint64_t address, const void *bytes, size_t size) {
    AArch64ShadowSpace *engine = context;
    return engine->host->write_guest(address, bytes, size);
}

// ShadowWatchOps.drop_code: the translations of the 1 KiB units with bytes in [start, start + size)
// leave the table, which is all a write needs: the pages of code that changes are never what a
// direct branch is linked to (linkable). A unit whose bytes did not change is found again by its
// snapshot (aarch64_page_same_source) when it runs next.
static void drop_code(void *context, uint64_t start, uint64_t size) {
    AArch64ShadowSpace *engine = context;
    if (!size) return;
    shadow_translations_stale(&engine->translations, start, range_end(start, size));
    uint64_t first = start & ~(uint64_t)(FN_CODE_SIZE - 1);
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~(uint64_t)(FN_CODE_SIZE - 1);
    if ((last - first) / FN_CODE_SIZE >= FN_TABLE_SIZE) {
        invalidate_code_locked(engine, start, (size_t)size);
        return;
    }
    for (uint64_t unit = first;; unit += FN_CODE_SIZE) {
        evict_page_from_table(engine, unit);
        if (unit == last) break;
    }
}

// ShadowWatchOps.verify: the translations of [start, start + size) the table still has whose
// snapshot is no longer the guest's bytes leave it (code of a trusted page that changed without an
// IC IVAU). The guest names its code by line (FN_ICACHE_LINE), the watch counts by them.
_Static_assert(FN_ICACHE_LINE == SHADOW_WATCH_LINE, "the watch's line is the one the guest is shown");

static int verify_code(void *context, uint64_t start, uint64_t size) {
    AArch64ShadowSpace *engine = context;
    int changed = 0;
    // A translation under way of the range read a copy of what may have changed as well.
    shadow_translations_stale(&engine->translations, start, range_end(start, size));
    for (uint64_t unit = start & ~(uint64_t)(FN_CODE_SIZE - 1); unit - start < size; unit += FN_CODE_SIZE) {
        AArch64ShadowPage *page = atomic_load_explicit(&engine->table[table_index(unit)], memory_order_relaxed);
        if (!page || page->guest_page != unit || page->immutable || !page->snapshot) continue;
        if (!memcmp(page->snapshot, guest_memory_data(engine->host->memory, unit), FN_CODE_SIZE)) continue;
        evict_page_from_table(engine, unit);
        changed = 1;
    }
    return changed;
}

static const ShadowWatchOps watch_ops = {
    .protect = watch_protect,
    .drop_code = drop_code,
    .verify = verify_code,
};

// The code the thread named with IC IVAU (arch/aarch64/shadow_emit.c, "Cache maintenance") goes,
// and counts toward trusting its pages.
static void flush_synced(AArch64ShadowSpace *engine, AArch64ThreadState *state) {
    if (!state->sync_hi) return;
    uint64_t start = FN_SYNC_EMPTY - state->sync_flo, end = state->sync_hi;
    state->sync_flo = state->sync_hi = 0;
    if (end > start) shadow_watch_synced(&engine->watch, start, end - start);
}

static void share_changed_locked(AArch64ShadowSpace *engine, uint64_t start, uint64_t size);

// An epoch is shared by pages whose page numbers hash to the same bucket. A
// collision discards an optimization, never grants a guest memory access.
// Only engine-private threaded banks hold these pointers.
// Fold high bits too. The heap and loader mappings often grow down
// from different large powers of two with the same low page numbers.
static inline uint64_t read_bucket(uint64_t page) {
    page ^= page >> 32;
    page ^= page >> 16;
    page ^= page >> 8;
    return page % READ_EPOCHS;
}

static void invalidate_reads(AArch64ShadowSpace *engine, uint64_t start, size_t size) {
    if (!engine->threaded || !size) return;
    uint64_t first = start >> FN_PAGE_SHIFT;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) >> FN_PAGE_SHIFT;
    if (last - first >= READ_EPOCHS - 1) {
        for (unsigned i = 0; i < READ_EPOCHS; ++i)
            atomic_fetch_add_explicit(&engine->read_epochs[i], 1, memory_order_release);
        return;
    }
    for (uint64_t page = first; page <= last; ++page)
        atomic_fetch_add_explicit(&engine->read_epochs[read_bucket(page)], 1, memory_order_release);
}

static const _Atomic uint64_t *read_epoch(void *context, uint64_t addr, unsigned width) {
    AArch64ShadowSpace *engine = context;
    const GuestMemory *memory = engine->host->memory;
    if (memory->lazy || memory->swap || !guest_memory_region_near(memory, addr, &engine->read_region)) return NULL;
    const GuestRegion *r = guest_region_at(memory, engine->read_region);
    unsigned access = GUEST_READ | GUEST_WRITE | GUEST_SHARED | GUEST_SYSV_SHARED | GUEST_NO_ACCESS;
    if ((r->permissions & access) != GUEST_READ || r->file || width > r->size - (addr - r->start.value))
        return NULL;
    // Exclude private mappings of external files without an owned image.
    if (!(r->permissions & GUEST_ANONYMOUS) && !kernel_object_valid(r->object)) return NULL;
    return &engine->read_epochs[read_bucket(addr >> FN_PAGE_SHIFT)];
}

void aarch64_shadow_invalidate(AArch64ShadowSpace *engine, uint64_t start, size_t size) {
    if (size) {
        share_changed_locked(engine, start, size);
        invalidate_code_locked(engine, start, size);
        // The watches of the range end: with restore_on_invalidate their pages are writable again,
        // otherwise the change of guest memory sets their protection. Shared code that the change
        // may make writable through another view goes.
        shadow_watch_changed(&engine->watch, start, size, engine->host->restore_on_invalidate);
        remove_cached_range(engine, start, size);
    }
    drop_return_stacks(engine);
}

static void invalidate_code_locked(AArch64ShadowSpace *engine, uint64_t start, size_t size) {
    invalidate_reads(engine, start, size);
    uint64_t mask = FN_CODE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    shadow_translations_stale(&engine->translations, first, range_end(last, FN_CODE_SIZE));
    if (!range_may_have_code(engine, first, last)) return;
    if ((last - first) / FN_CODE_SIZE < PAGE_BUCKETS) {
        for (uint64_t page = first;; page += FN_CODE_SIZE) {
            for (AArch64ShadowPage *cur = engine->page_buckets[page_bucket_index(page)];
                 cur; cur = cur->next_in_bucket) {
                if (cur->guest_page == page) {
                    unpatch_page(engine, cur);
                    break;
                }
            }
            evict_page_from_table(engine, page);
            if (page == last) break;
        }
    } else {
        for (size_t i = 0; i < PAGE_BUCKETS; ++i) {
            for (AArch64ShadowPage *cur = engine->page_buckets[i]; cur; cur = cur->next_in_bucket) {
                if (cur->guest_page >= first && cur->guest_page <= last)
                    unpatch_page(engine, cur);
            }
        }
        for (size_t i = 0; i < FN_TABLE_SIZE; ++i) {
            AArch64ShadowPage *cur = atomic_load_explicit(&engine->table[i], memory_order_relaxed);
            if (cur && cur->guest_page >= first && cur->guest_page <= last) {
                unpatch_page(engine, cur);
                atomic_store_explicit(&engine->table[i], NULL, memory_order_release);
                ++engine->stats.invalidated_pages;
                engine->returns_stale = 1;
            }
        }
    }
}

static void invalidate_copy_aliases(AArch64ShadowSpace *engine, const GuestMemory *memory, GuestRegion dst, uint64_t start, size_t size) {
    uint64_t base = start < dst.start.value ? dst.start.value : start;
    uint64_t offset = dst.offset + (base - dst.start.value);
    uint64_t bytes = size - (base - start);
    uint64_t available = dst.size - (base - dst.start.value);
    if (bytes > available) bytes = available;
    for (const GuestRegion *view = guest_region_next(memory, NULL); view; view = guest_region_next(memory, view)) {
        GuestRegion alias = *view;
        if ((alias.permissions & (GUEST_SHARED | GUEST_EXEC)) != (GUEST_SHARED | GUEST_EXEC)) continue;
        if (!kernel_object_valid(dst.object) || !kernel_object_valid(alias.object)) {
            // Without an object identity these views may overlap anywhere.
            invalidate_code_locked(engine, alias.start.value, (size_t)alias.size);
            continue;
        }
        if (!kernel_object_same(dst.object, alias.object)) continue;
        uint64_t common = offset > alias.offset ? offset : alias.offset;
        uint64_t in_write = common - offset, in_alias = common - alias.offset;
        if (in_write >= bytes || in_alias >= alias.size) continue;
        uint64_t overlap = bytes - in_write;
        if (overlap > alias.size - in_alias) overlap = alias.size - in_alias;
        invalidate_code_locked(engine, alias.start.value + in_alias, (size_t)overlap);
    }
}

// The copy runs under the process lock, so another thread can only publish a translation after
// the bytes and write protections below are final. A lookup already in flight keeps its old code
// through the existing execution epoch.
size_t aarch64_shadow_copy_out(AArch64ShadowSpace *engine, const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                               const void *src, size_t size) {
    unsigned permissions = region->permissions;
    if (!(permissions & (GUEST_SHARED | GUEST_EXEC))) {
        if (!(permissions & GUEST_WRITE)) invalidate_reads(engine, dst.value, size);
        guest_memory_write(memory, dst.value, src, size);
        return size;
    }

    uint64_t first = dst.value & ~(uint64_t)(FN_PAGE_SIZE - 1);
    uint64_t last = (dst.value + size - 1) & ~(uint64_t)(FN_PAGE_SIZE - 1);
    size_t page_bytes = (size_t)(last - first) + FN_PAGE_SIZE;
    int guarded = (permissions & GUEST_SHARED) && !shadow_watch_idle(&engine->watch) &&
                  shadow_watch_page_state(&engine->watch, first) == 1;
    if (permissions & GUEST_SHARED) {
        invalidate_copy_aliases(engine, memory, *region, first, page_bytes);
    } else {
        share_changed_locked(engine, first, page_bytes);
        invalidate_code_locked(engine, first, page_bytes);
    }
    drop_return_stacks(engine);

    if (guarded) {
        // Any byte in the reopened pages may be written by another guest thread during the copy.
        if (engine->host->protect(first, page_bytes, 1)) return 0;
    } else if (permissions & GUEST_EXEC) {
        // The watched pages the copy writes are writable again (their code went above): a write of
        // another thread that faulted on one meanwhile is retried.
        for (uint64_t page = first;; page += FN_PAGE_SIZE) {
            if (shadow_watch_page_state(&engine->watch, page) == 1 && shadow_watch_release(&engine->watch, page))
                return 0;
            if (page == last) break;
        }
    }
    guest_memory_write(memory, dst.value, src, size);
    if (guarded && engine->host->protect(first, page_bytes, 0)) abort();
    return size;
}

// A host write scope opens: every watched page is writable again, its code gone, and stays so
// while the scope is open (ShadowWatch.host_writers).
void aarch64_shadow_host_enter(AArch64ShadowSpace *engine) {
    ++host_scopes;
    shadow_watch_host_enter(&engine->watch);
    drop_return_stacks(engine);
}

void aarch64_shadow_host_leave(AArch64ShadowSpace *engine) {
    if (!engine->watch.host_writers || !host_scopes) abort();
    --host_scopes;
    shadow_watch_host_leave(&engine->watch);
}

int aarch64_shadow_host_has_scope(void) {
    return host_scopes != 0 || blocked_scopes != 0;
}

void aarch64_shadow_host_block(AArch64ShadowSpace *engine) {
    if (blocked_scopes) abort();
    blocked_scopes = host_scopes;
    engine->watch.host_writers -= host_scopes;
    host_scopes = 0;
}

void aarch64_shadow_host_unblock(AArch64ShadowSpace *engine) {
    host_scopes = blocked_scopes;
    engine->watch.host_writers += blocked_scopes;
    blocked_scopes = 0;
    if (!host_scopes) return;
    shadow_watch_release_all(&engine->watch);
    drop_return_stacks(engine);
}

int aarch64_shadow_write_fault(AArch64ShadowSpace *engine, uint64_t guest_addr, AArch64WriteFault *fault) {
    ArchStore store;
    int decoded = fault && engine->host->write_guest && !aarch64_store_decode(fault->insn, &fault->regs, &store);
    if (decoded) {
        // The store's address as the host has it, in guest memory.
        store.address = guest_addr - (fault->host_address - store.address);
    }
    ShadowWatchResult result = shadow_watch_fault(&engine->watch, guest_addr, decoded ? &store : NULL);
    drop_return_stacks(engine);
    if (result == SHADOW_WATCH_REPLAYED) {
        fault->writeback = store.writeback;
        fault->writeback_value = store.writeback_value;
        return AARCH64_WRITE_REPLAYED;
    }
    return result == SHADOW_WATCH_RETRY ? AARCH64_WRITE_RETRY : 0;
}

static int page_is_immutable(AArch64ShadowSpace *engine, const GuestMemory *memory, uint64_t guest_page,
                             int *literal_data) {
    *literal_data = 0;
    // Shared code can change through another mapping, which the engine watches for only with
    // protect_shared.
    unsigned shared = engine->host->protect_shared ? GUEST_SHARED : 0;
    uint64_t end = guest_page == UINT64_MAX ? guest_page : guest_page + 1;
    for (const GuestRegion *held = guest_region_overlapping(memory, guest_page, end, NULL); held;
         held = guest_region_overlapping(memory, guest_page, end, held)) {
        GuestRegion r = *held;
        uint64_t off = guest_page - r.start.value;
        if (FN_CODE_SIZE <= r.size - off) {
            // A code digest alone does not grant a data read. Reject
            // execute-only mappings, shared aliases and retained files.
            *literal_data = !r.file && (r.permissions & (GUEST_READ | GUEST_SHARED | GUEST_SYSV_SHARED)) == GUEST_READ;
            return (r.permissions & (GUEST_EXEC | GUEST_WRITE | shared)) == GUEST_EXEC;
        }
    }
    return 0;
}

// ---- Translating outside the lock ----------------------------------------------------------------
//
// A thread translates with the host's lock let go, so that threads that need new code at once
// translate it at once, and the other threads' system calls go on meanwhile (refactor/perf-shadow.md,
// step 15 and its AArch64 port). The host's lock is the engine's and keeps guest memory as it is
// (AArch64ShadowHost.lock): a translation takes it to start and to finish (translate_unit_locked),
// and reads no guest memory without it.
//
// - Start: the unit is not in the table, and no other thread translates it (one that does is waited
//   for: engine->translations, translation.h). The unit's page is watched, so that a write from now
//   on faults; a unit found again by its source is published as before; otherwise the unit's words
//   are copied, the thread's code space (below) is made one with room, and the translation is
//   listed.
// - Translate: from the copy, into memory of its own, for the code space's address. Nothing of the
//   engine's changes, and guest memory may: the copy is what the translation reads, as a snapshot
//   of a unit the guest can write always was (aarch64_page_same_source).
// - Finish: the code goes into the code space and the unit is published, unless the translation is
//   stale (something dropped code of the unit meanwhile: a write to its page, IC IVAU, a change of
//   guest memory or a new program, each of which drops code with shadow_translations_stale) or its
//   code space was taken back (its bank retired: code_space.h). Then it is made again, as it is,
//   in a code space with the most room, when its code did not fit.
//
// Each thread fills code spaces of its own (AArch64ThreadState.spaces), one in a bank for code the
// guest cannot change and one in a bank for code it can (code_space.h): SPACE_CODE of the current
// bank of that kind at a time, which it gives back when it has less than SPACE_MIN_CODE left. A
// unit is still versioned by its snapshot (or digest), whole units are dropped as before, and what
// a thread does without the lock keeps the engine's invariants: every way the host's lock is let go
// undoes what made the return stacks stale first (unlock_engine), and a direct branch or an inline
// target site is linked only under the lock, to a published unit of a live bank
// (link_found_locked, learn_locked).

// The bucket link of the unit's translation the engine keeps, which may not be published.
static AArch64ShadowPage **cached_unit(AArch64ShadowSpace *engine, uint64_t unit) {
    AArch64ShadowPage **link = &engine->page_buckets[page_bucket_index(unit)];
    while (*link && (*link)->guest_page != unit) link = &(*link)->next_in_bucket;
    return link;
}

// The page that translates guest pc `guest_pc`, as the table has it.
static AArch64ShadowPage *published_page(AArch64ShadowSpace *engine, uint64_t guest_pc) {
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    AArch64ShadowPage *page = atomic_load_explicit(&engine->table[table_index(guest_page)], memory_order_acquire);
    return page && page->guest_page == guest_page ? page : NULL;
}

static uintptr_t translation_of(const AArch64ShadowPage *page, uint64_t guest_pc) {
    size_t word = (size_t)((guest_pc - page->guest_page) >> 2);
    return page->shadow_base + aarch64_offset_bytes(&page->offsets, word);
}

// The thread's code space for code that is `immutable` or not (engine->own_spaces for no thread).
static ShadowCodeSpace *code_space_of(AArch64ShadowSpace *engine, AArch64ThreadState *state, int immutable) {
    return state ? &state->spaces[!immutable] : &engine->own_spaces[!immutable];
}

// Makes `space` a code space for code that is `immutable` or not with room for `need` bytes: the
// one it is when it has that room, else one of the current bank of that kind, or of a new bank
// that becomes the current one. 0, or -1 when there is no memory for a bank.
static int reserve_locked(AArch64ShadowSpace *engine, ShadowCodeSpace *space, int immutable, size_t need) {
    if (shadow_code_space_fits(&engine->spaces, space, need, 0)) return 0;
    shadow_code_space_give_back(&engine->spaces, space, SPACE_MIN_CODE, 0);
    CodeBank **current = immutable ? &engine->static_bank : &engine->jit_bank;
    if (*current && !shadow_code_space_take(&engine->spaces, space, (*current)->slot, need, 0)) return 0;
    size_t size = engine->threaded ? (immutable ? THREADED_BANK_BYTES : THREADED_JIT_BANK_BYTES)
                                   : (immutable ? STATIC_BANK_BYTES : JIT_BANK_BYTES);
    CodeBank *fresh = allocate_bank(engine, size);
    if (!fresh) return -1;
    CodeBank *full = *current;
    *current = fresh;
    if (full) consider_retiring(engine, full);
    return shadow_code_space_take(&engine->spaces, space, fresh->slot, need, 0) ? -1 : 0;
}

static void free_translation(AArch64TranslateResult *res) {
    free(res->code);
    aarch64_offset_map_free(res->offsets);
    free(res->stub_pcs);
}

// "Shared translations", below.
enum {
    // The most bytes of what a shared unit keeps after its code (aarch64_aot.h, AArch64UnitMeta),
    // and the code space a thread takes of the shared banks at a time.
    SHARE_META_MAX = AARCH64_UNIT_META_MAX,
    SHARED_SPACE_CODE = 128 << 10,
};
_Static_assert(RESERVE_PAGE_BYTES + SHARE_META_MAX <= SHARED_SPACE_CODE, "a shared code space fits any unit");
static int share_target_locked(AArch64ShadowSpace *engine, uint64_t unit, uint32_t *region);
static AArch64ShadowPage *share_adopt_locked(AArch64ShadowSpace *engine, uint64_t unit, uint32_t region,
                                             uint32_t *head);
static int share_reserve_locked(AArch64ShadowSpace *engine, ShadowCodeSpace *space, size_t need);
static int share_publish_locked(AArch64ShadowSpace *engine, ShadowCodeSpace *space, uint64_t unit, uint32_t region,
                                uint32_t head, AArch64TranslateResult *res, const unsigned char digest[32],
                                AArch64ShadowPage **out);
static void share_quit_locked(AArch64ShadowSpace *engine);

// One try at publishing the translation of `unit`, whose code is executable, for `state` (above):
// 0 with the page in *out; 1 to look again (the host's lock was let go: another thread may have
// published it, or what it read may be old; *need is the room the next try needs); -1 when it
// cannot be translated.
static int translate_unit_locked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t unit, size_t *need, AArch64ShadowPage **out) {
    // Mark the 1 MiB region before arming watches or releasing the lock to translate, so
    // lock-free aarch64_exec_invalidate cannot skip a range with watched or in-flight code.
    mark_code_region(engine, unit);
    const GuestMemory *memory = engine->host->memory;
    int literal_data;
    int immutable = page_is_immutable(engine, memory, unit, &literal_data);
    // An immutable unit already proved !(permissions & GUEST_WRITE) and (with protect_shared)
    // !(permissions & GUEST_SHARED) across the entire FN_CODE_SIZE range in page_is_immutable().
    if (!immutable) {
        int writable = guest_memory_piece_prefix(memory, (GuestAddress){unit}, FN_CODE_SIZE, GUEST_WRITE) == FN_CODE_SIZE;
        if (writable && engine->host->watch) shadow_watch_arm(&engine->watch, unit & ~(uint64_t)(FN_PAGE_SIZE - 1));
        if (engine->host->protect_shared && engine->host->watch &&
            guest_memory_piece_prefix(memory, (GuestAddress){unit}, 1, GUEST_SHARED) == 1 &&
            shadow_watch_arm_shared(&engine->watch, unit))
            return -1;
    }

    // The unit as it was translated before, found again by its source.
    const uint32_t *source = guest_memory_data(memory, unit);
    unsigned char digest[SHA256_DIGEST_BYTES] = {0};
    AArch64ShadowPage *cached = *cached_unit(engine, unit);
    int can_reuse = cached && !cached->no_digest;
    int digested = can_reuse && immutable;
    if (digested) sha256(source, FN_CODE_SIZE, digest);
    if (can_reuse && aarch64_page_same_source(cached, source, immutable, digest)) {
        atomic_store_explicit(&engine->table[table_index(unit)], cached, memory_order_release);
        *out = cached;
        return 0;
    }

    // A unit the instance's processes share: another may have translated it already.
    uint32_t region = 0, head = 0;
    int shared = immutable && !gdb_rsp_active() && share_target_locked(engine, unit, &region);
    if (shared && (*out = share_adopt_locked(engine, unit, region, &head))) return 0;

    // What the translation reads: a copy, as guest memory may change once the lock is let go.
    // Immutable/shared pages never keep a snapshot, so copy onto the stack instead of malloc/free.
    uint32_t stack_copy[FN_CODE_WORDS];
    uint32_t *heap_copy = immutable ? NULL : malloc(FN_CODE_SIZE);
    if (!immutable && !heap_copy) return -1;
    uint32_t *copy = heap_copy ? heap_copy : stack_copy;
    memcpy(copy, source, FN_CODE_SIZE);
    ShadowCodeSpace *space = shared ? (state ? &state->shared_space : &engine->own_shared_space)
                                    : code_space_of(engine, state, immutable);
    if (shared && share_reserve_locked(engine, space, *need + SHARE_META_MAX)) {
        // The shared banks are full: the engine translates for itself from now on.
        free(heap_copy);
        share_quit_locked(engine);
        return 1;
    }
    if (!shared && reserve_locked(engine, space, immutable, *need)) {
        free(heap_copy);
        return -1;
    }
    CodeBank *bank = engine->spaces.banks[space->bank].owner;
    AArch64TranslateRequest req = {
        .source = copy, .guest_page = unit,
        .bank_base = (uintptr_t)bank->base, .shadow_base = space->code,
        .fixed_bias = fixed_bias(engine), .redirect_low_window = redirect_low_window(engine),
        .fixed_window_bits = engine->host->fixed_window_bits ? *engine->host->fixed_window_bits : 0,
        .fixed_window_tail_bits = engine->host->fixed_window_bits && *engine->host->fixed_window_bits
            ? engine->host->fixed_window_tail_bits : 0,
        .darwin_syscalls = engine->host->darwin_syscalls && *engine->host->darwin_syscalls,
        .host_amx = engine->host->host_amx && !debug_option("amx-emu"),
        .immutable = immutable, .cpu = engine->host->cpu, .isa = engine->host->isa,
        .fold_literals = engine->threaded && immutable && literal_data,
        // A shared unit's code is followed by what the engine keeps of it (AArch64UnitMeta).
        .max_code_bytes = space->code_end - space->code - (shared ? SHARE_META_MAX : 0),
        .window = aarch64_shadow_window_mode(window_of(engine)),
        .window_shift = window_of(engine) ? window_of(engine)->shift : 0,
    };
    gdb_rsp_translate_params(unit, &req.breakpoints, &req.breakpoint_count,
                             &req.single_step, &req.single_step_pc);
    if (req.single_step) {
        req.immutable = 0;
        immutable = 0;
        if (!heap_copy) {
            heap_copy = malloc(FN_CODE_SIZE);
            if (!heap_copy) return -1;
            memcpy(heap_copy, stack_copy, FN_CODE_SIZE);
            copy = heap_copy;
            req.source = copy;
        }
    }
    ShadowTranslation self;
    shadow_translation_begin(&engine->translations, &self, unit, unit, unit + FN_CODE_SIZE);
    unlock_engine(engine);
    // Shared immutable units are keyed by region identity and dropped wholesale on any region
    // change (share_leave_locked), so per-page SHA-256 is only needed for private immutable units.
    if (immutable && !shared && !digested) sha256(copy, FN_CODE_SIZE, digest);
    AArch64TranslateResult res;
    int made = engine->threaded ? aarch64_threaded_translate_page(&req, &res) : aarch64_translate_page(&req, &res);
    lock_engine(engine);
    // The space is still the one translated for when it is good: only this thread fills it.
    if (shadow_translation_end(&engine->translations, &self, made <= 0 && shadow_code_space_good(&engine->spaces, space))) {
        if (!made) free_translation(&res);
        if (made > 0) *need = RESERVE_PAGE_BYTES;
        free(heap_copy);
        return 1;
    }
    if (shared) {
        free(heap_copy);
        if (made) return -1;
        return share_publish_locked(engine, space, unit, region, head, &res, digest, out);
    }
    AArch64ShadowPage *page = made ? NULL : shadow_slab_alloc(&engine->page_pool, sizeof(*page));
    if (!page) {
        if (!made) free_translation(&res);
        free(heap_copy);
        return -1;
    }

    if (req.fold_literals && !req.single_step && !req.breakpoint_count)
        aarch64_threaded_bind_reads(&res, unit, read_epoch, engine);

    // The code goes where it was translated for, the start of the code space, which had room.
    size_t shadow_bytes = (res.code_bytes + 15u) & ~(size_t)15u;
    uintptr_t shadow_base = shadow_code_space_fill(space, shadow_bytes, 0);
    write_unit(engine, (void *)shadow_base, res.code, res.code_bytes);
    free(res.code);
    bank->filled += shadow_bytes;
    if (immutable) {
        free(heap_copy);
        heap_copy = NULL;
    }

    uint64_t gen = atomic_fetch_add_explicit(&engine->next_gen, 1, memory_order_acq_rel) + 1;
    *page = (AArch64ShadowPage){
        .guest_page = unit, .shadow_base = shadow_base,
        .shadow_bytes = shadow_bytes, .main_code_bytes = res.main_code_bytes,
        .stub_pcs = res.stub_pcs, .stub_pc_count = res.stub_pc_count,
        .snapshot = heap_copy, .immutable = immutable, .bank = bank,
        .next_in_bank = atomic_load_explicit(&bank->pages, memory_order_relaxed),
    };
    memcpy(page->digest, digest, sizeof(page->digest));
    aarch64_page_take_offsets(page, res.offsets, gen);
    bank->live_bytes += shadow_bytes;
    atomic_store_explicit(&bank->pages, page, memory_order_release);
    // The unit's old translation, which the table may still hold, found again before the lock
    // was let go or not.
    AArch64ShadowPage **link = cached_unit(engine, unit);
    if (*link) {
        remove_cached_page(engine, link);
        engine->returns_stale = 1;
    }
    size_t bucket = page_bucket_index(unit);
    mark_code_region(engine, unit);
    page->next_in_bucket = engine->page_buckets[bucket];
    engine->page_buckets[bucket] = page;
    ++engine->stats.translated_pages;

    atomic_store_explicit(&engine->table[table_index(unit)], page, memory_order_release);
    *out = page;
    return 0;
}

static uint64_t recover_pc(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t pc) {
    if (!state || !engine->host->recover_pc) return pc;
    uint64_t recovered = engine->host->recover_pc(state, pc);
    if (recovered != pc) aarch64_return_stack_clear(state);
    return recovered;
}

static const char AARCH64_TARGET_XML[] =
    "<?xml version=\"1.0\"?>"
    "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
    "<target version=\"1.0\">"
    "<architecture>aarch64</architecture>"
    "<feature name=\"org.gnu.gdb.aarch64.core\">"
    "<reg name=\"x0\" bitsize=\"64\" regnum=\"0\"/>"
    "<reg name=\"x1\" bitsize=\"64\" regnum=\"1\"/>"
    "<reg name=\"x2\" bitsize=\"64\" regnum=\"2\"/>"
    "<reg name=\"x3\" bitsize=\"64\" regnum=\"3\"/>"
    "<reg name=\"x4\" bitsize=\"64\" regnum=\"4\"/>"
    "<reg name=\"x5\" bitsize=\"64\" regnum=\"5\"/>"
    "<reg name=\"x6\" bitsize=\"64\" regnum=\"6\"/>"
    "<reg name=\"x7\" bitsize=\"64\" regnum=\"7\"/>"
    "<reg name=\"x8\" bitsize=\"64\" regnum=\"8\"/>"
    "<reg name=\"x9\" bitsize=\"64\" regnum=\"9\"/>"
    "<reg name=\"x10\" bitsize=\"64\" regnum=\"10\"/>"
    "<reg name=\"x11\" bitsize=\"64\" regnum=\"11\"/>"
    "<reg name=\"x12\" bitsize=\"64\" regnum=\"12\"/>"
    "<reg name=\"x13\" bitsize=\"64\" regnum=\"13\"/>"
    "<reg name=\"x14\" bitsize=\"64\" regnum=\"14\"/>"
    "<reg name=\"x15\" bitsize=\"64\" regnum=\"15\"/>"
    "<reg name=\"x16\" bitsize=\"64\" regnum=\"16\"/>"
    "<reg name=\"x17\" bitsize=\"64\" regnum=\"17\"/>"
    "<reg name=\"x18\" bitsize=\"64\" regnum=\"18\"/>"
    "<reg name=\"x19\" bitsize=\"64\" regnum=\"19\"/>"
    "<reg name=\"x20\" bitsize=\"64\" regnum=\"20\"/>"
    "<reg name=\"x21\" bitsize=\"64\" regnum=\"21\"/>"
    "<reg name=\"x22\" bitsize=\"64\" regnum=\"22\"/>"
    "<reg name=\"x23\" bitsize=\"64\" regnum=\"23\"/>"
    "<reg name=\"x24\" bitsize=\"64\" regnum=\"24\"/>"
    "<reg name=\"x25\" bitsize=\"64\" regnum=\"25\"/>"
    "<reg name=\"x26\" bitsize=\"64\" regnum=\"26\"/>"
    "<reg name=\"x27\" bitsize=\"64\" regnum=\"27\"/>"
    "<reg name=\"x28\" bitsize=\"64\" regnum=\"28\"/>"
    "<reg name=\"x29\" bitsize=\"64\" regnum=\"29\" generic=\"fp\"/>"
    "<reg name=\"x30\" bitsize=\"64\" regnum=\"30\" generic=\"ra\"/>"
    "<reg name=\"sp\" bitsize=\"64\" regnum=\"31\" type=\"data_ptr\" generic=\"sp\"/>"
    "<reg name=\"pc\" bitsize=\"64\" regnum=\"32\" type=\"code_ptr\" generic=\"pc\"/>"
    "<reg name=\"cpsr\" bitsize=\"32\" regnum=\"33\" generic=\"flags\"/>"
    "</feature>"
    "</target>";

static void aarch64_gdb_invalidate(void *engine, uint64_t start, size_t size) {
    aarch64_shadow_invalidate(engine, start, size);
}

// A thread stops for the debugger holding the engine's lock (aarch64_shadow_gdb_stop_locked).
static void aarch64_gdb_unlock(void *engine) { ((AArch64ShadowSpace *)engine)->host->unlock(); }
static void aarch64_gdb_lock(void *engine) { lock_engine(engine); }

static void aarch64_gdb_process_info(char *out, size_t cap, int32_t tid) {
    snprintf(out, cap, "pid:%x;cputype:100000c;cpusubtype:0;ostype:linux;vendor:unknown;endian:little;ptrsize:8;",
             (unsigned)tid);
}

static void aarch64_gdb_reg_info(unsigned regno, char *out, size_t cap) {
    if (regno <= 30) {
        const char *extra = regno == 29 ? "alt-name:fp;generic:fp;" : regno == 30 ? "alt-name:lr;generic:ra;" : "";
        snprintf(out, cap,
                 "name:x%u;%sbitsize:64;offset:%u;encoding:uint;format:hex;set:General Purpose Registers;gcc:%u;dwarf:%u;",
                 regno, extra, regno * 8u, regno, regno);
    } else if (regno == 31) {
        snprintf(out, cap,
                 "name:sp;bitsize:64;offset:248;encoding:uint;format:hex;set:General Purpose Registers;gcc:31;dwarf:31;generic:sp;");
    } else if (regno == 32) {
        snprintf(out, cap,
                 "name:pc;bitsize:64;offset:256;encoding:uint;format:hex;set:General Purpose Registers;gcc:32;dwarf:32;generic:pc;");
    } else if (regno == 33) {
        snprintf(out, cap,
                 "name:cpsr;bitsize:32;offset:264;encoding:uint;format:hex;set:General Purpose Registers;gcc:33;dwarf:33;generic:flags;");
    } else {
        snprintf(out, cap, "E45");
    }
}

static size_t aarch64_gdb_read_all(void *ctx, char *out, size_t cap) {
    GuestContext *regs = ctx;
    if (cap < 33 * 16 + 9) return 0;
    char *p = out;
    for (int i = 0; i < 31; ++i) { gdb_rsp_encode_le64(p, regs->x[i]); p += 16; }
    gdb_rsp_encode_le64(p, regs->sp); p += 16;
    gdb_rsp_encode_le64(p, regs->pc); p += 16;
    gdb_rsp_encode_le32(p, (uint32_t)regs->pstate); p += 8;
    *p = '\0';
    return (size_t)(p - out);
}

static int aarch64_gdb_write_all(void *ctx, const char *hex) {
    GuestContext *regs = ctx;
    if (strlen(hex) < 33 * 16 + 8) return -1;
    const char *p = hex;
    for (int i = 0; i < 31; ++i) { if (gdb_rsp_decode_le64(p, &regs->x[i])) return -1; p += 16; }
    if (gdb_rsp_decode_le64(p, &regs->sp)) return -1;
    p += 16;
    if (gdb_rsp_decode_le64(p, &regs->pc)) return -1;
    p += 16;
    uint32_t cpsr = 0;
    if (gdb_rsp_decode_le32(p, &cpsr)) return -1;
    regs->pstate = cpsr;
    return 0;
}

static int aarch64_gdb_read_reg(void *ctx, unsigned regno, char *out, size_t cap) {
    GuestContext *regs = ctx;
    if (cap < 17) return -1;
    if (regno <= 30) { gdb_rsp_encode_le64(out, regs->x[regno]); return 0; }
    if (regno == 31) { gdb_rsp_encode_le64(out, regs->sp); return 0; }
    if (regno == 32) { gdb_rsp_encode_le64(out, regs->pc); return 0; }
    if (regno == 33) { gdb_rsp_encode_le32(out, (uint32_t)regs->pstate); return 0; }
    return -1;
}

static int aarch64_gdb_write_reg(void *ctx, unsigned regno, const char *hex) {
    GuestContext *regs = ctx;
    if (regno <= 30) return gdb_rsp_decode_le64(hex, &regs->x[regno]);
    if (regno == 31) return gdb_rsp_decode_le64(hex, &regs->sp);
    if (regno == 32) return gdb_rsp_decode_le64(hex, &regs->pc);
    if (regno == 33) {
        uint32_t cpsr = 0;
        if (gdb_rsp_decode_le32(hex, &cpsr)) return -1;
        regs->pstate = cpsr;
        return 0;
    }
    return -1;
}

static uint64_t aarch64_gdb_get_pc(void *ctx) { return ((GuestContext *)ctx)->pc; }

static const GdbRspArchOps aarch64_gdb_ops = {
    .target_xml = AARCH64_TARGET_XML,
    .host_info = "cputype:16777228;cpusubtype:0;ostype:linux;vendor:unknown;endian:little;ptrsize:8;",
    .format_process_info = aarch64_gdb_process_info,
    .format_register_info = aarch64_gdb_reg_info,
    .read_all_regs = aarch64_gdb_read_all,
    .write_all_regs = aarch64_gdb_write_all,
    .read_reg = aarch64_gdb_read_reg,
    .write_reg = aarch64_gdb_write_reg,
    .get_pc = aarch64_gdb_get_pc,
};

const GdbRspArchOps *aarch64_gdb_arch_ops(void) { return &aarch64_gdb_ops; }

int aarch64_shadow_gdb_init(AArch64ShadowSpace *engine, int port, int diagnostic_fd) {
    static const GdbRspEngineOps ops = {
        .invalidate_locked = aarch64_gdb_invalidate, .unlock = aarch64_gdb_unlock, .lock = aarch64_gdb_lock};
    return gdb_rsp_init(port, engine->host->memory, &aarch64_gdb_ops, &ops, engine, FN_CODE_SIZE, diagnostic_fd);
}

void aarch64_shadow_gdb_stop_locked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t *guest_pc,
                                    int signal_num, int is_swbreak, KernelTask *task) {
    gdb_rsp_set_engine(engine, task);
    GuestContext regs = {.v = state->saved_v};
    aarch64_shadow_save_context(&regs, state, *guest_pc);
    gdb_rsp_stop_context(&regs, guest_pc, signal_num, is_swbreak, task);
    *guest_pc = aarch64_shadow_load_context(state, &regs);
}

// The translation of guest pc `guest_pc` (in the threaded tier, its operation), made if need be, for
// `state`: aarch64_shadow_enter_locked.
static uintptr_t enter_unit_locked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc) {
retry:
    guest_pc = recover_pc(engine, state, guest_pc);
    if (gdb_rsp_active() && state) {
        gdb_rsp_set_engine(engine, engine->host->task(state));
        GuestContext regs = {.v = state->saved_v};
        aarch64_shadow_save_context(&regs, state, guest_pc);
        if (gdb_rsp_before_enter_context(&regs, &guest_pc, engine->host->task(state))) {
            guest_pc = aarch64_shadow_load_context(state, &regs);
        }
    }
    // A direct resolver can still be using its old patch site. Collect before moving its
    // pin, and before looking up the next entry, which might be in a sparse bank.
    collect_banks(engine);
    if (guest_pc & 3) return 0;
    uint64_t unit = guest_pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    size_t need = SPACE_MIN_CODE;
    // Fast path: any mapping removal or loss of GUEST_EXEC evicts the unit from engine->table
    // under engine->lock, so a published page here is guaranteed mapped and executable without
    // walking the VMA tree on every syscall return.
    AArch64ShadowPage *page = published_page(engine, unit);
    if (page) goto found;
    // Fast path for already-joined immutable shared regions (e.g. dyld_sim_shared_cache):
    // shadow_share_changed drops records on any munmap/mprotect/write-watch, so a live
    // record guarantees [unit, unit + FN_CODE_SIZE) is mapped, executable, and immutable —
    // adopt directly in O(1) without walking the VMA tree (guest_memory_piece_prefix).
    if (engine->share.count && !engine->share.out && !engine->threaded &&
        engine->private_unit != unit + 1 &&
        (window_of(engine) || engine->share.base == engine->share.banks->base)) {
        const ShadowShareRecord *rec = shadow_share_record_at(&engine->share, unit);
        if (rec && rec->region && unit + FN_CODE_SIZE <= rec->key.end) {
            page = share_adopt_locked(engine, unit, rec->region, NULL);
            if (page) {
                // Amortize engine->lock + FN_BANK_MISS over spatially adjacent hot units:
                // adopt up to 7 following already-translated units in the same shared record
                // without evicting any existing table slot.
                for (uint64_t step = 1; step <= 7; ++step) {
                    uint64_t next = unit + step * FN_CODE_SIZE;
                    if (next + FN_CODE_SIZE > rec->key.end) break;
                    if (atomic_load_explicit(&engine->table[table_index(next)], memory_order_relaxed)) continue;
                    if (*cached_unit(engine, next)) continue;
                    (void)share_adopt_locked(engine, next, rec->region, NULL);
                }
                goto found;
            }
        }
    }
    // Each time again: the lock may have been let go, and guest memory changed meanwhile.
    while (guest_memory_piece_prefix(engine->host->memory, (GuestAddress){unit}, FN_CODE_SIZE, GUEST_EXEC) == FN_CODE_SIZE) {
        page = published_page(engine, unit);
        if (page) goto found;
        if (shadow_translation_wait_for(&engine->translations, unit)) continue;
        int made = translate_unit_locked(engine, state, unit, &need, &page);
        if (made < 0) break;
        if (!made) goto found;
    }
    drop_return_stacks(engine);
    return 0;
found:
    if (gdb_rsp_active() && state) gdb_rsp_after_enter_locked(engine->host->task(state));
    if (state) {
        uint64_t recovered = recover_pc(engine, state, guest_pc);
        if (recovered != guest_pc) {
            guest_pc = recovered;
            goto retry;
        }
        pin_entry(engine, state);
        if (engine->threaded) state->threaded.cache.generation = page->generation;
        state->seen_gen = atomic_load_explicit(&engine->next_gen, memory_order_acquire);
    }
    drop_return_stacks(engine);
    return translation_of(page, guest_pc);
}

uintptr_t aarch64_shadow_enter_locked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc) {
    uintptr_t at = enter_unit_locked(engine, state, guest_pc);
    if (!at || !engine->threaded) return at;
    // The tier's entry, which goes on at the guest pc in the state.
    if (state) state->threaded.pc = guest_pc;
    return (uintptr_t)aarch64_threaded_entry;
}

void aarch64_shadow_thread_exit(AArch64ThreadState *state) {
    AArch64ShadowSpace *engine = state->engine;
    if (state->shadow_link) aarch64_shadow_leave_locked(state);
    for (int kind = 0; kind < 2; ++kind) shadow_code_space_give_back(&engine->spaces, &state->spaces[kind], SPACE_MIN_CODE, 0);
    // What the instance handed out stays used: the rest of the thread's shared space is lost.
    state->shared_space = (ShadowCodeSpace){0};
    free(state->amx);
    state->amx = NULL;
}

// The translation of `guest_pc` the table has, found without the host's lock, for a thread that
// runs translated code, as every thread that comes from it to the engine does (its entry is
// pinned: pin_entry), with nothing to tell the engine (no code it named with IC IVAU). Its page in
// *found; 0 when the table has none, for the way with the lock.
//
// The thread's pinned epoch keeps every bank retired since (collect_banks), and a bank retired
// before it was out of the table before it: what the table has now is of a bank kept. With
// `advance`, for a thread that leaves the code it came from for good, the thread says first that
// it may run code of the current epoch instead (shadow_epoch), then fences, then reads the table;
// collect_banks fences before it looks at the threads' epochs. So either this thread finds a page
// gone, or the collector sees an epoch that keeps the page's bank (one read before the bank's
// retirement advanced it). Without, the code it came from stays kept for what it does there next
// (linking a branch of it). The return stacks: whoever made them stale emptied the pinned threads'
// ones before letting go of the lock (drop_return_stacks), and this thread empties its own as it
// takes a newer epoch (advance_epoch), for what it pushed since in code of the banks that go.
static uintptr_t lookup_unlocked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc, int advance, AArch64ShadowPage **found) {
    if ((guest_pc & 3) || state->sync_hi || gdb_rsp_step_active()) return 0;
    if (advance) {
        advance_epoch(state, __atomic_load_n(&engine->epoch, __ATOMIC_ACQUIRE));
        atomic_thread_fence(memory_order_seq_cst);
    }
    AArch64ShadowPage *page = published_page(engine, guest_pc);
    if (!page) return 0;
    // Every translation published so far, this one's code included: the way back into translated
    // code synchronises with it (an `isb`).
    state->seen_gen = atomic_load_explicit(&engine->next_gen, memory_order_acquire);
    __atomic_add_fetch(&engine->stats.unlocked_hits, 1, __ATOMIC_RELAXED);
    *found = page;
    return translation_of(page, guest_pc);
}

uintptr_t aarch64_shadow_lookup_pinned(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc) {
    AArch64ShadowPage *page;
    return lookup_unlocked(engine, state, guest_pc, 1, &page);
}

int aarch64_shadow_syscall_can_stay_pinned(const AArch64ShadowSpace *engine, const AArch64ThreadState *state) {
#if AARCH64_SHADOW_COUNTERS
    (void)engine;
    (void)state;
    return 0;
#else
    if (!engine || !state || engine->threaded || !state->shadow_link) return 0;
    if (state->sync_hi || engine->host->on_leave || gdb_rsp_active()) return 0;
    if (__atomic_load_n(&engine->retired_count, __ATOMIC_RELAXED)) return 0;
    if (atomic_load_explicit(&state->shadow_reentry, memory_order_relaxed)) return 0;
    return 1;
#endif
}

uintptr_t aarch64_shadow_syscall_reenter_unlocked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc) {
    if (!engine || !state || engine->threaded || !state->shadow_link || gdb_rsp_active()) return 0;
    AArch64ShadowPage *page;
    return lookup_unlocked(engine, state, guest_pc, 1, &page);
}

// SIGSEGV, SIGILL and SIGTRAP, as the guest knows them.
enum { LINUX_SIGILL_ = 4, LINUX_SIGTRAP_ = 5, LINUX_SIGBUS_ = 7, LINUX_SIGSEGV_ = 11 };

// The threaded tier's lookup (arch/aarch64/threaded.h): resolve_indirect's, of an operation. The
// thread leaves the array it came from for good, so it says it runs code of the current epoch
// before it reads the table, as lookup_unlocked's `advance`.
const AArch64ThreadedOp *aarch64_shadow_threaded_lookup(AArch64ThreadState *state, uint64_t guest_pc) {
    AArch64ShadowSpace *engine = state->engine;
    if (!(guest_pc & 3) && !state->sync_hi) {
        __atomic_store_n(&state->shadow_epoch, __atomic_load_n(&engine->epoch, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
        atomic_thread_fence(memory_order_seq_cst);
        AArch64ShadowPage *page = published_page(engine, guest_pc);
        if (page) {
            state->threaded.cache.generation = page->generation;
            return (const AArch64ThreadedOp *)translation_of(page, guest_pc);
        }
    }
    lock_engine(engine);
    aarch64_shadow_leave_locked(state);
    uintptr_t at = enter_unit_locked(engine, state, guest_pc);
    engine->host->unlock();
    if (!at) engine->host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return (const AArch64ThreadedOp *)at;
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    AArch64ShadowSpace *engine = state->engine;
    __atomic_add_fetch(&engine->stats.indirect_misses, 1, __ATOMIC_RELAXED);
    AArch64ShadowPage *page;
    uintptr_t shadow = lookup_unlocked(engine, state, guest_pc, 1, &page);
    if (shadow) return shadow;
    lock_engine(engine);
    aarch64_shadow_leave_locked(state);
    shadow = aarch64_shadow_enter_locked(engine, state, guest_pc);
    engine->host->unlock();
    if (!shadow) engine->host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

// The bank that holds `code`, or NULL.
static CodeBank *bank_of(AArch64ShadowSpace *engine, uintptr_t code) {
    CodeBank *bank = atomic_load_explicit(&engine->banks, memory_order_relaxed);
    while (bank && code - (uintptr_t)bank->base >= bank->capacity)
        bank = atomic_load_explicit(&bank->next, memory_order_relaxed);
    return bank;
}

static uint32_t share_site_region(AArch64ShadowSpace *engine, uintptr_t site);

// Whether the B at `patch_site` can be linked to `shadow`, the translation of a guest pc in `target`:
// from a live bank, in reach; mutable targets are unpatched in O(in-degree) on eviction.
static int linkable(uintptr_t patch_site, CodeBank *source, uintptr_t shadow, const AArch64ShadowPage *target) {
    if (gdb_rsp_step_active()) return 0;
    int64_t delta = (int64_t)shadow - (int64_t)patch_site;
    return shadow && source && !source->retired_at && target && !(delta & 3) &&
           delta >= -(1LL << 27) && delta < (1LL << 27);
}

// Points the B at `patch_site` (linkable) to `shadow` in `target`, remembering how to undo it.
static void link_branch(AArch64ShadowSpace *engine, uintptr_t patch_site, CodeBank *source, uintptr_t shadow, AArch64ShadowPage *target) {
    uint32_t orig = __atomic_load_n((uint32_t *)patch_site, __ATOMIC_RELAXED);
    uint32_t patched = aarch64_encode_b(((int64_t)shadow - (int64_t)patch_site) / 4);
    if (orig == patched) return;
    // A link in shared code is every process's, to a unit no process drops: never undone.
    if (source->shared) {
        engine->host->patch_code((uint32_t *)patch_site, patched);
        ++engine->stats.direct_patches;
        return;
    }
    DirectPatch *p = shadow_slab_alloc(&engine->patch_pool, sizeof(*p));
    if (!p) return;
    *p = (DirectPatch){
        .patch_site = patch_site, .orig_insn = orig, .target_page = target->guest_page,
        .source = source, .target = target->bank,
        .s_prev = NULL, .s_next = source->out_patches,
        .target_obj = target, .t_prev = NULL, .t_next = target->in_patches,
    };
    if (source->out_patches) source->out_patches->s_prev = p;
    source->out_patches = p;
    if (target->in_patches) target->in_patches->t_prev = p;
    target->in_patches = p;
    engine->host->patch_code((uint32_t *)patch_site, patched);
    ++engine->stats.direct_patches;
}

// The direct branch at `patch_site`, of code the pinned thread came from, went to guest_pc, whose
// translation is `shadow`: linked to it, when the table still has it.
static void link_found_locked(AArch64ShadowSpace *engine, uintptr_t patch_site, uint64_t guest_pc, uintptr_t shadow) {
    AArch64ShadowPage *target = published_page(engine, guest_pc);
    if (!target || translation_of(target, guest_pc) != shadow) return;
    CodeBank *source = bank_of(engine, patch_site);
    // Shared code links only to a shared unit of its own region, and nothing writes the image made
    // ahead of time ("Shared translations").
    if (source && source->fixed) return;
    if (source && source->shared &&
        (!target->share_region || target->share_region != share_site_region(engine, patch_site)))
        return;
    if (linkable(patch_site, source, shadow, target)) link_branch(engine, patch_site, source, shadow, target);
}

// Takes the host's lock only when it is free: a thread that found its code without it goes on
// rather than wait for a link, which the branch asks for again the next time it is taken.
static int trylock_engine(AArch64ShadowSpace *engine) { return engine->host->trylock(); }

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc) {
    AArch64ShadowSpace *engine = state->engine;
    AArch64ShadowPage *target;
    uintptr_t shadow = lookup_unlocked(engine, state, guest_pc, 0, &target);
    if (shadow) {
        if (trylock_engine(engine)) {
            link_found_locked(engine, patch_site, guest_pc, shadow);
            unlock_engine(engine);
        }
        return shadow;
    }
    lock_engine(engine);
    shadow = aarch64_shadow_enter_locked(engine, state, guest_pc);
    if (shadow) link_found_locked(engine, patch_site, guest_pc, shadow);
    engine->host->unlock();
    if (!shadow) engine->host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

// The inline target site whose entry word is at `site`, of code the pinned thread came from, went
// to guest_pc, whose translation is `shadow`: the site learns its first target, whose translation
// its B is then linked to as a direct branch's (undone as one), or counts another
// (../../arch/inline_site.h).
static void learn_locked(AArch64ShadowSpace *engine, uintptr_t site, uint64_t guest_pc, uintptr_t shadow) {
    CodeBank *source = bank_of(engine, site);
    AArch64InlineSite words;
    if (!source || source->retired_at || source->fixed || !aarch64_inline_site(site, &words)) return;
    AArch64ShadowPage *target = published_page(engine, guest_pc);
    if (target && translation_of(target, guest_pc) != shadow) target = NULL;
    uintptr_t link = (uintptr_t)words.link;
    int can_link = linkable(link, source, shadow, target);
    if (source->shared) {
        // A site of shared code learns only a shared unit of its own region. One whose first target
        // is in another region (a call through the PLT) compares no more, for every process, as one
        // of many targets does; one whose first target is this process's own code of the region is
        // left alone, so that one process does not turn the site off for all.
        uint32_t region = share_site_region(engine, site);
        if (!target || !target->share_region) {
            const ShadowShareRecord *record = shadow_share_record_at(&engine->share, guest_pc);
            if (region && record && record->region == region) return;
            can_link = 0;
        } else if (target->share_region != region) {
            can_link = 0;
        }
    }
    switch (aarch64_inline_site_learn(&words, guest_pc, can_link, engine->host->patch_code)) {
    case AARCH64_SITE_LEARNED:
        ++engine->stats.inline_sites;
        link_branch(engine, link, source, shadow, target);
        break;
    case AARCH64_SITE_SKIPPED: ++engine->stats.inline_skips; break;
    case AARCH64_SITE_KEPT:
    case AARCH64_SITE_MISSED: break;
    }
}

// An inline target site's compare missed (arch/aarch64/shadow_emit.c, "Inline target sites").
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *state, uintptr_t site, uint64_t guest_pc) {
    AArch64ShadowSpace *engine = state->engine;
    __atomic_add_fetch(&engine->stats.inline_misses, 1, __ATOMIC_RELAXED);
    AArch64ShadowPage *target;
    uintptr_t shadow = lookup_unlocked(engine, state, guest_pc, 0, &target);
    if (shadow) {
        if (trylock_engine(engine)) {
            learn_locked(engine, site, guest_pc, shadow);
            unlock_engine(engine);
        }
        return shadow;
    }
    lock_engine(engine);
    shadow = aarch64_shadow_enter_locked(engine, state, guest_pc);
    if (shadow) learn_locked(engine, site, guest_pc, shadow);
    engine->host->unlock();
    if (!shadow) engine->host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid instruction fetch");
    return shadow;
}

// Entry point of the shared async-signal trampoline (arch/aarch64/shadow_entry.S), where a kick or
// a host signal steered the thread: its safe point (aarch64.h).
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *state, uint64_t guest_pc) {
    AArch64ShadowSpace *engine = state->engine;
    // A threaded fault names the faulting instruction. A cooperative kick names the
    // instruction to resume. In either case the tier still owns the guest registers.
    if (state->threaded.active) {
        aarch64_threaded_save(state);
        guest_pc = state->threaded.pc;
    }
    lock_engine(engine);
    aarch64_shadow_leave_locked(state);
    guest_pc = recover_pc(engine, state, guest_pc);
    // A fault the worker left here (aarch64_shadow_defer_fault), with the guest's registers in the
    // state now: its address the guest's, read from guest code under the host's lock.
    KernelGuestFault fault = {.signal = state->fault_signal};
    if (fault.signal) {
        state->fault_signal = 0;
        fault.code = state->fault_code;
        fault.esr = state->fault_esr;
        if (fault.signal == LINUX_SIGBUS_ && fault.esr == FN_ESR_SP_ALIGNMENT)
            fault.address = aarch64_guest_sp(state);
        else
            fault.address = aarch64_shadow_fault_address(engine, state, guest_pc, state->fault_address);
        fault.precise = 1;
    }
    int fault_sig = gdb_rsp_take_fault();
    if (fault_sig > 0 && gdb_rsp_active())
        aarch64_shadow_gdb_stop_locked(engine, state, &guest_pc, fault_sig, 0, engine->host->task(state));
    unlock_engine(engine);
    // Out of translated code, the thread is the kernel's.
    GuestContext regs;
    aarch64_shadow_save_context(&regs, state, guest_pc);
    engine->host->safe_point(state, &regs, fault.signal ? &fault : NULL);
    guest_pc = aarch64_shadow_load_context(state, &regs);
    lock_engine(engine);
    uintptr_t shadow = aarch64_shadow_enter_locked(engine, state, guest_pc);
    engine->host->unlock();
    if (!shadow) engine->host->fatal(guest_pc, guest_pc, LINUX_SIGSEGV_, "invalid async signal target PC");
    return shadow;
}

static int amx_mem_read(void *ctx, uint64_t addr, void *dst, size_t len) {
    const GuestMemory *mem = ctx;
    uint64_t a = aarch64_untag_address(addr);
    uint8_t *out = dst;
    while (len > 0) {
        size_t chunk = guest_memory_piece_prefix(mem, (GuestAddress){a}, len, GUEST_READ);
        if (chunk == 0) return -1;
        guest_memory_read(mem, a, out, chunk);
        a += chunk;
        out += chunk;
        len -= chunk;
    }
    return 0;
}

static int amx_mem_write(void *ctx, uint64_t addr, const void *src, size_t len) {
    const GuestMemory *mem = ctx;
    uint64_t a = aarch64_untag_address(addr);
    const uint8_t *in = src;
    while (len > 0) {
        size_t chunk = guest_memory_piece_prefix(mem, (GuestAddress){a}, len, GUEST_WRITE);
        if (chunk == 0) return -1;
        guest_memory_write(mem, a, in, chunk);
        a += chunk;
        in += chunk;
        len -= chunk;
    }
    return 0;
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    AArch64ShadowSpace *engine = state->engine;
    uint64_t pc = guest_pc + 4; // FN_TRAP_SYNC: leaving dropped what the thread named: on after the barrier
    lock_engine(engine);
    aarch64_shadow_leave_locked(state);
    int resumes = kind == FN_TRAP_SYNC;
    if (kind == FN_TRAP_DEBUG_BREAK || kind == FN_TRAP_DEBUG_STEP) {
        // A step's translation is the page's for every thread: only the thread that steps stops.
        if (kind == FN_TRAP_DEBUG_BREAK || gdb_rsp_stepping(engine->host->task(state)))
            aarch64_shadow_gdb_stop_locked(engine, state, &guest_pc, LINUX_SIGTRAP_, kind == FN_TRAP_DEBUG_BREAK,
                                           engine->host->task(state));
        pc = guest_pc;
        resumes = 1;
    } else if (kind == FN_TRAP_ILLEGAL || kind == FN_TRAP_SP_ALIGNMENT) {
        // Fast path: on ARMv8.0-A hosts running Darwin guests (isa->enforced == 0), host-missing
        // ARMv8.1+ AdvSIMD instructions (FP16/DotProd/SHA3) trap here at translation time.
        // Emulate directly in-engine without unlocking or entering safe_point / signal delivery.
        if (kind == FN_TRAP_ILLEGAL && engine->host->emulate_illegal && engine->host->isa &&
            !engine->host->isa->enforced && (guest_pc & 3u) == 0 &&
            guest_memory_piece_prefix(engine->host->memory, (GuestAddress){guest_pc}, sizeof(uint32_t), GUEST_READ) ==
                sizeof(uint32_t)) {
            uint32_t insn = 0;
            guest_memory_read(engine->host->memory, guest_pc, &insn, sizeof(insn));
            GuestContext regs;
            aarch64_shadow_save_context(&regs, state, guest_pc);
            if (engine->host->emulate_illegal(&regs, insn) == 0) {
                pc = aarch64_shadow_load_context(state, &regs);
                resumes = 1;
            }
        }
        if (!resumes) {
            // Enter the signal handler with the registers as they were at the instruction.
            enum { ILL_ILLOPN_ = 2, BUS_ADRALN_ = 1 };
            unlock_engine(engine);
            GuestContext regs;
            aarch64_shadow_save_context(&regs, state, guest_pc);
            KernelGuestFault fault = {.signal = LINUX_SIGILL_, .code = ILL_ILLOPN_, .address = guest_pc, .precise = 1};
            if (kind == FN_TRAP_SP_ALIGNMENT)
                fault = (KernelGuestFault){.signal = LINUX_SIGBUS_, .code = BUS_ADRALN_, .address = regs.sp,
                                           .esr = FN_ESR_SP_ALIGNMENT, .precise = 1};
            engine->host->safe_point(state, &regs, &fault);
            pc = aarch64_shadow_load_context(state, &regs);
            lock_engine(engine);
            resumes = 1;
        }
    } else if (kind == FN_TRAP_AMX) {
        const GuestMemory *memory = engine->host->memory;
        uint32_t insn = 0;
        if (guest_memory_piece_prefix(memory, (GuestAddress){guest_pc}, sizeof(insn), GUEST_READ) != sizeof(insn)) {
            unlock_engine(engine);
            GuestContext regs;
            aarch64_shadow_save_context(&regs, state, guest_pc);
            KernelGuestFault fault = {.signal = LINUX_SIGSEGV_, .code = 1, .address = guest_pc, .precise = 1};
            engine->host->safe_point(state, &regs, &fault);
            pc = aarch64_shadow_load_context(state, &regs);
            lock_engine(engine);
            resumes = 1;
        } else {
            guest_memory_read(memory, guest_pc, &insn, sizeof(insn));
            if (!state->amx) state->amx = calloc(1, sizeof(*state->amx));
            uint64_t gpr[31];
            memcpy(gpr, state->saved_x, sizeof(gpr));
            gpr[18] = state->virt_x[0];
            gpr[26] = state->virt_x[1];
            gpr[27] = state->virt_x[2];
            gpr[28] = state->virt_x[3];
            int rc = state->amx ? aarch64_amx_exec(state->amx, insn, gpr, amx_mem_read, amx_mem_write, (void *)memory) : -1;
            if (rc != 0) {
                unlock_engine(engine);
                GuestContext regs;
                aarch64_shadow_save_context(&regs, state, guest_pc);
                KernelGuestFault fault = {.signal = LINUX_SIGSEGV_, .code = 1, .address = guest_pc, .precise = 1};
                engine->host->safe_point(state, &regs, &fault);
                pc = aarch64_shadow_load_context(state, &regs);
                lock_engine(engine);
            } else {
                pc = guest_pc + 4;
            }
            resumes = 1;
        }
    } else if (kind != FN_TRAP_SYNC && gdb_rsp_active()) {
        // What would end the guest stops it for the debugger instead.
        int sig = kind == FN_TRAP_BRK ? LINUX_SIGTRAP_ : LINUX_SIGILL_;
        aarch64_shadow_gdb_stop_locked(engine, state, &guest_pc, sig, 0, engine->host->task(state));
        pc = guest_pc;
        resumes = 1;
    }
    uintptr_t shadow = resumes ? aarch64_shadow_enter_locked(engine, state, pc) : 0;
    engine->host->unlock();
    if (shadow) return shadow;
    if (kind == FN_TRAP_SYNC) engine->host->fatal(guest_pc + 4, guest_pc + 4, LINUX_SIGSEGV_, "invalid instruction fetch");
    if (kind == FN_TRAP_ILLEGAL || kind == FN_TRAP_SP_ALIGNMENT)
        engine->host->fatal(pc, pc, LINUX_SIGSEGV_, "invalid signal handler PC");
    if (kind == FN_TRAP_RAW_SVC) engine->host->fatal(guest_pc, 0, LINUX_SIGILL_, "expected Linux SVC");
    if (kind == FN_TRAP_BRK) engine->host->fatal(guest_pc, guest_pc, LINUX_SIGTRAP_, "guest BRK");
    engine->host->fatal(guest_pc, guest_pc, LINUX_SIGILL_, "unsupported instruction");
}

uint64_t aarch64_shadow_fault_address(AArch64ShadowSpace *engine, const AArch64ThreadState *state, uint64_t guest_pc,
                                      uint64_t host_address) {
    const GuestWindow *window = window_of(engine);
    if (!window) return host_address;
    int held = guest_window_holds(window, (uintptr_t)host_address);
    uint64_t at = held ? guest_window_guest(window, (uintptr_t)host_address) : host_address;
    // The byte that faulted, where the window holds the host's address: but a 4 GiB window's has
    // lost the high half of the guest's.
    if (held && aarch64_shadow_window_mode(window) != AARCH64_WINDOW_LINEAR_4G) return at;
    // Else the address the instruction names, from the guest's registers (x18 and x26 to x28 are
    // virtual; SP the host's).
    const GuestMemory *memory = engine->host->memory;
    uint32_t insn;
    if (guest_memory_piece_prefix(memory, (GuestAddress){guest_pc}, sizeof(insn), GUEST_EXEC) != sizeof(insn)) return at;
    guest_memory_read(memory, guest_pc, &insn, sizeof(insn));
    AArch64StoreRegs regs = {.sp = aarch64_guest_sp(state)};
    memcpy(regs.x, state->saved_x, sizeof(regs.x));
    regs.x[18] = state->virt_x[0];
    regs.x[26] = state->virt_x[1];
    regs.x[27] = state->virt_x[2];
    regs.x[28] = state->virt_x[3];
    uint64_t named;
    if (aarch64_access_address(insn, guest_pc, &regs, &named)) return at;
    // A 4 GiB window's: the faulting byte's low half, the guest's high half.
    return held ? (named & ~(uint64_t)UINT32_MAX) | (uint32_t)at : named;
}

static int share_find_pc(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc, int exact);

static int find_guest_pc(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc, int *in_bank, int exact) {
    // The threaded tier's faults are in its library's code (arch/aarch64/threaded.h), at the
    // instruction its state names; no instruction boundary is exact there yet (M2).
    if (engine->threaded) {
        AArch64ThreadState *state = aarch64_threaded_current();
        if (exact || !aarch64_threaded_holds(host_pc) || !state || state->engine != engine) return 0;
        *guest_pc = state->threaded.pc;
        return 1;
    }
    int found = 0, looked = 0, shared = 0;
    atomic_fetch_add(&engine->bank_readers, 1);
    for (CodeBank *bank = atomic_load(&engine->banks); bank && !looked; bank = atomic_load(&bank->next)) {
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
            looked = 1;
            break;
        }
        // A shared bank has records of it until the engine's next program or its leaving, which
        // keep the units it kept; another link may have led the thread into one it never kept.
        shared |= bank->shared;
        if (!bank->shared) looked = 1;
    }
    if (!looked && shared) found = share_find_pc(engine, host_pc, guest_pc, exact);
    atomic_fetch_sub(&engine->bank_readers, 1);
    return found;
}

int aarch64_shadow_find_exact(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc, int *in_bank) {
    return find_guest_pc(engine, host_pc, guest_pc, in_bank, 1);
}

int aarch64_shadow_find(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc) {
    return find_guest_pc(engine, host_pc, guest_pc, NULL, 0);
}

static void share_reset_locked(AArch64ShadowSpace *engine);

void aarch64_shadow_reset(AArch64ShadowSpace *engine) {
    while (engine->active) {
        AArch64ThreadState *t = engine->active;
        engine->active = t->shadow_next;
        t->shadow_link = NULL;
        t->shadow_next = NULL;
    }
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
        atomic_store_explicit(&engine->table[i], NULL, memory_order_release);
    memset(engine->page_buckets, 0, sizeof(engine->page_buckets));
    shadow_code_bloom_clear(&engine->code_bloom);
    shadow_watch_reset(&engine->watch);
    // What other threads translate meanwhile is of the old program (their banks go below).
    invalidate_reads(engine, 0, SIZE_MAX);
    shadow_translations_stale(&engine->translations, 0, UINT64_MAX);
    engine->static_bank = engine->jit_bank = NULL;
    for (CodeBank *bank = atomic_load(&engine->banks); bank; bank = atomic_load(&bank->next))
        retire_bank(engine, bank);
    collect_banks(engine);
    shadow_slab_destroy(&engine->patch_pool);
    if (!atomic_load(&engine->banks)) shadow_slab_destroy(&engine->page_pool);
    share_reset_locked(engine);
    drop_return_stacks(engine);
}

void aarch64_shadow_thread_fork(AArch64ThreadState *child, const AArch64ThreadState *parent,
                                AArch64ShadowSpace *engine, uint64_t sp) {
    if (!sp) sp = aarch64_guest_sp(parent); // through the parent's window
    memcpy(child->virt_x, parent->virt_x, sizeof(child->virt_x));
    memcpy(child->saved_x, parent->saved_x, sizeof(child->saved_x));
    memcpy(child->saved_v, parent->saved_v, sizeof(child->saved_v));
    child->saved_x[0] = 0;
    child->saved_nzcv = parent->saved_nzcv;
    child->saved_fpcr = parent->saved_fpcr;
    child->saved_fpsr = parent->saved_fpsr;
    child->tls = parent->tls;
    aarch64_shadow_thread_attach(engine, child);
    aarch64_set_guest_sp(child, sp); // in the child's window
}

void aarch64_shadow_close(AArch64ShadowSpace *engine) { aarch64_shadow_reset(engine); }

void aarch64_shadow_rebind(AArch64ShadowSpace *engine, const AArch64ShadowHost *host) {
    engine->host = host;
    engine->watch.memory = host->memory;
}

void aarch64_shadow_forked(AArch64ShadowSpace *engine, int host_writes) {
    (void)gdb_rsp_fork_child(); // a debugger's session stays with the parent (follow-fork child entry stop: x86-64 only)
    // Shared mappings stay what they were across the fork: their watches are undone. The child's
    // private memory has the guest's own protection.
    shadow_watch_forked(&engine->watch);
    engine->watch.host_writers = host_writes ? 1 : 0;
    host_scopes = host_writes ? 1 : 0;
    blocked_scopes = 0;
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
        atomic_store_explicit(&engine->table[i], NULL, memory_order_release);
    memset(engine->page_buckets, 0, sizeof(engine->page_buckets));
    shadow_code_bloom_clear(&engine->code_bloom);
    atomic_store(&engine->banks, NULL);
    atomic_store(&engine->bank_readers, 0);
    engine->static_bank = engine->jit_bank = engine->detached = NULL;
    engine->retired_count = 0;
    engine->sparse_pending = 0;
    engine->next_kick_ns = 0;
    while (engine->active) {
        AArch64ThreadState *t = engine->active;
        engine->active = t->shadow_next;
        t->shadow_link = NULL;
        t->shadow_next = NULL;
    }
    // The other threads, their translations and their code spaces are gone with the banks.
    shadow_translations_forked(&engine->translations);
    shadow_code_spaces_reset(&engine->spaces);
    shadow_slab_destroy(&engine->patch_pool);
    shadow_slab_destroy(&engine->page_pool);
    memset(engine->own_spaces, 0, sizeof(engine->own_spaces));
    // The banks went, shared ones' records with them: the child does not share.
    memset(engine->shared_banks, 0, sizeof(engine->shared_banks));
    engine->aot_bank = NULL;
    engine->own_shared_space = (ShadowCodeSpace){0};
    engine->share.count = 0;
    engine->share.out = 1;
    shadow_share_records_clear(&engine->share);
    // The forking thread's return stack holds the parent's banks: it starts over when the thread
    // enters translated code again.
    ++engine->return_gen;
    engine->returns_stale = 0;
}

void aarch64_shadow_share_reattach(AArch64ShadowSpace *engine) {
    if (!engine->host->shared) return;
    engine->share.out = 0;
    engine->share.fingerprint_number = 0;
    engine->share.fingerprint_refused = 0;
    share_start(engine);
}

const AArch64ShadowStats *aarch64_shadow_stats(const AArch64ShadowSpace *engine) { return &engine->stats; }

// The bytes of the shared banks the instance handed out (ShadowShareStats.shared_bytes).
static uint64_t share_bytes(const AArch64ShadowSpace *engine) {
    uint64_t bytes = 0;
    for (size_t i = 0; engine->share.area && i < engine->share.count; ++i)
        bytes += __atomic_load_n(&engine->share.area->banks[i].code, __ATOMIC_RELAXED);
    return bytes;
}

size_t aarch64_shadow_format_stats(AArch64ShadowSpace *engine, char *out, size_t size) {
    const AArch64ShadowStats *s = &engine->stats;
    const ShadowWatchStats *w = &engine->watch.stats;
    int used = snprintf(out, size,
                        "pages=%llu indirect_misses=%llu direct_patches=%llu inline_sites=%llu inline_misses=%llu "
                        "inline_skips=%llu reclaimed_banks=%llu rwx_write_faults=%llu watch_replays=%llu "
                        "watch_bursts=%llu watch_protections=%llu invalidated_pages=%llu shared_drops=%llu "
                        "object_drops=%llu watch_syncs=%llu watch_trusts=%llu watch_distrusts=%llu "
                        "unlocked_hits=%llu translation_waits=%llu translation_retries=%llu shared_adopted=%llu "
                        "shared_published=%llu shared_exits=%llu shared_bytes=%llu shared_located=%llu shared_full=%llu "
                        "aot_adopted=%llu",
                        (unsigned long long)s->translated_pages, (unsigned long long)s->indirect_misses,
                        (unsigned long long)s->direct_patches, (unsigned long long)s->inline_sites,
                        (unsigned long long)s->inline_misses, (unsigned long long)s->inline_skips,
                        (unsigned long long)s->reclaimed_banks, (unsigned long long)w->faults,
                        (unsigned long long)w->replays, (unsigned long long)w->bursts,
                        (unsigned long long)w->protections, (unsigned long long)s->invalidated_pages,
                        (unsigned long long)w->shared_drops, (unsigned long long)w->object_drops,
                        (unsigned long long)w->syncs, (unsigned long long)w->trusts,
                        (unsigned long long)w->distrusts, (unsigned long long)s->unlocked_hits,
                        (unsigned long long)engine->translations.stats.waits,
                        (unsigned long long)engine->translations.stats.retries,
                        (unsigned long long)s->share.shared_adopted, (unsigned long long)s->share.shared_published,
                        (unsigned long long)s->share.shared_exits, (unsigned long long)share_bytes(engine),
                        (unsigned long long)__atomic_load_n(&s->share.shared_located, __ATOMIC_RELAXED),
                        (unsigned long long)s->share.shared_full, (unsigned long long)s->share.aot_adopted);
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

// ---- Shared translations (aarch64.h; refactor/27-shared-translations.md, section 15) -------------
//
// The units of code that is the same in every process of the instance that maps it are translated
// once for all of them, into the instance's shared banks (share.h, ShadowSharedBanks), and the
// instance's index says where (share.h, ShadowShareArea; the key is the x86-64 engine's: the
// region, the unit's offset in it, the fingerprint). A process that misses such a unit looks there
// before it translates it, and adopts the unit when another process translated it already; one
// that translates it publishes it there.
//
// A shared bank is [the engine's header][code ...], at the same offset in every view: the header
// (the trampolines' stubs, which translated code reaches with a B) is the engine's own, written as
// it starts, and the code is one copy. The code of a unit is followed by what an engine needs to
// keep the unit (ShareMeta: its offsets, its stubs' guest pcs, its digest), so that adopting it is
// copying those, and a host pc in a unit this engine never kept is found all the same
// (share_find_pc: a link another process wrote may lead a thread there). The code names no host
// address: in a window it keeps guest addresses and relative branches only, and without one the
// guest's addresses are the host's (share_target_locked); a unit's code is the same bytes at the
// same offset of any bank (tests/arch/aarch64/test_position_independent.c).
//
// What is written into shared code after it is published: a direct branch or an inline target site
// linked to a shared unit of the same region, which is the same translation at the same address in
// every process that runs the branch (link_found_locked, learn_locked); an inline site whose first
// target is in another region compares no more, for every process, as one of many targets does.
// Such links are never undone (link_branch keeps no record of them). Everything else of an engine's
// (the table, its buckets, its return stacks, its links from its own code into shared units) is its
// own, as for its own translations.
//
// Leaving. A change of memory in a region the engine joined (share.h, shadow_share_changed) makes it
// leave sharing until its next program (share_leave_locked): its records of shared units leave the
// table and the buckets, its records of the shared banks retire as its own banks do (the links from
// its own code into them are undone, and the threads that may still run shared code keep the
// records alive until they come back to the engine, which the retirement's epoch asks of them), and
// it translates for itself from then on. Links other processes' shared code holds stay theirs.
//
// Made ahead of time. An image of translations made ahead of time (share_aot.h; refactor/32-no-jit.md,
// M5), which the host maps read-only (ShadowSharedBanks.aot), is looked in first (shadow_share_adopt):
// its units are adopted as the instance's are, into a bank record of their own (aot_bank, `fixed`),
// and nothing writes them: no link from them and no learning (link_found_locked, learn_locked; they
// have no inline target sites and their branches out look their targets up, or were linked within
// the image as it was built), and no link to them from shared code, which every view runs where the
// image may be elsewhere (their records' share_region is 0). The engine's own code links to them as
// to any unit. Leaving sharing, they go as the shared units do: the image's links within a region
// cannot be undone for a region that changed. The banks the JIT fills stay for every unit the image
// does not have.

_Static_assert(SHADOW_SHARED_BANK_BYTES <= 128 << 20, "a shared bank is within B's reach");
_Static_assert(FN_BANK_HEADER_SIZE <= SHADOW_SHARED_HEADER_BYTES, "a shared bank's header holds the engine's");

static const ShadowShareLayout share_layout = {
    .code_end = SHADOW_SHARED_BANK_BYTES, .cell_bytes = 0, .max_code_bytes = RESERVE_PAGE_BYTES,
};

// What the engine's code depends on but a unit's bytes and address, as it translates now: its window,
// the CPU model and instruction set it holds the guest to, the counting build (aarch64_aot.h). A
// change (a new program in another window, rebind) numbers it anew.
static void share_fingerprint_refresh(AArch64ShadowSpace *engine) {
    ShadowShareFingerprint f;
    const GuestWindow *window = window_of(engine);
    AArch64AotTarget target = {
        .window = aarch64_shadow_window_mode(window),
        .window_shift = window ? window->shift : 0,
        .cpu = engine->host->cpu,
        .isa = engine->host->isa,
        .darwin_syscalls = (engine->host->darwin_syscalls && *engine->host->darwin_syscalls) ? 1 : 0,
        .redirect_low_window = redirect_low_window(engine) ? 1 : 0,
        .fixed_window_bits = (uint8_t)(redirect_low_window(engine)
                                           ? (engine->host->fixed_window_bits && *engine->host->fixed_window_bits
                                                  ? *engine->host->fixed_window_bits
                                                  : 32)
                                           : 0),
        .fixed_window_tail_bits = (uint8_t)(redirect_low_window(engine) && engine->host->fixed_window_bits &&
                                            *engine->host->fixed_window_bits
                                                ? engine->host->fixed_window_tail_bits
                                                : 0),
    };
    aarch64_share_fingerprint(&target, 0, &f);
    if (!memcmp(&f, &engine->share.fingerprint, sizeof(f))) return;
    engine->share.fingerprint = f;
    engine->share.fingerprint_number = 0;
    engine->share.fingerprint_refused = 0;
}

// A record of the shared bank [base, base + size), which holds no room of the engine's (the spaces'
// record of it is full), NULL without memory.
static CodeBank *share_add_bank(AArch64ShadowSpace *engine, uintptr_t base, size_t size) {
    CodeBank *bank = calloc(1, sizeof(*bank));
    long slot = bank ? shadow_code_bank_add(&engine->spaces, base, size, size, bank) : -1;
    if (slot < 0) {
        free(bank);
        return NULL;
    }
    bank->base = (unsigned char *)base;
    bank->capacity = size;
    bank->slot = (size_t)slot;
    bank->filled = FN_BANK_HEADER_SIZE;
    bank->shared = 1;
    atomic_init(&bank->pages, NULL);
    atomic_init(&bank->next, atomic_load_explicit(&engine->banks, memory_order_relaxed));
    atomic_store(&engine->banks, bank);
    return bank;
}

// The engine's records of the shared banks, new: their room is the instance's to hand out, and they
// hold the units the engine keeps; and of the image made ahead of time's bank. Without memory for
// one, the engine does not share until its next program.
static void share_add_banks(AArch64ShadowSpace *engine) {
    for (size_t i = 0; i < engine->share.count; ++i) {
        engine->shared_banks[i] = share_add_bank(engine, engine->share.base + i * (size_t)SHADOW_SHARED_BANK_BYTES,
                                                 SHADOW_SHARED_BANK_BYTES);
        if (!engine->shared_banks[i]) engine->share.out = 1;
    }
    engine->aot_bank = NULL;
    if (engine->share.aot) {
        engine->aot_bank = share_add_bank(engine, engine->share.aot_bank, shadow_aot_bank_bytes(engine->share.aot));
        if (engine->aot_bank) engine->aot_bank->fixed = 1;
        else engine->share.out = 1;
    }
}

// The shared banks, at aarch64_shadow_init: the instance's index takes this engine's banks (in a
// view only for code of a window), and each bank's header is written for this engine.
static void share_start(AArch64ShadowSpace *engine) {
    const ShadowSharedBanks *banks = engine->host->shared;
    if (shadow_share_attach_banks(&engine->share, banks, window_of(engine) != NULL)) return;
    uint32_t header[FN_BANK_HEADER_SIZE / 4];
    if (aarch64_build_bank_header(header, sizeof(header))) return;
    for (size_t i = 0; i < banks->count; ++i)
        engine->host->write_code((void *)(engine->share.base + i * (size_t)SHADOW_SHARED_BANK_BYTES), header,
                                 sizeof(header));
    // The image made ahead of time, when this translator made it: its bank's header is the host
    // process's, the same for each of its engines, written once.
    if (banks->aot && banks->aot_bank && aarch64_aot_accepts(banks->aot)) {
        engine->share.aot = banks->aot;
        engine->share.aot_bank = banks->aot_bank;
        if (memcmp((const void *)banks->aot_bank, header, sizeof(header)))
            engine->host->write_code((void *)banks->aot_bank, header, sizeof(header));
    }
    engine->share.count = banks->count;
    share_add_banks(engine);
    engine->share.scan_images = 1;
    share_fingerprint_refresh(engine);
}

// A new program (aarch64_shadow_reset, its banks retired): the engine shares again, from its first
// unit on, with new records of the shared banks.
static void share_reset_locked(AArch64ShadowSpace *engine) {
    if (!engine->share.count) return;
    memset(engine->shared_banks, 0, sizeof(engine->shared_banks));
    engine->own_shared_space = (ShadowCodeSpace){0};
    engine->private_unit = 0;
    shadow_share_reset(&engine->share);
    engine->share.out = 0;
    share_add_banks(engine);
}

static AArch64ShadowPage *share_keep_locked(AArch64ShadowSpace *engine, uint64_t unit, uint32_t region,
                                            const ShadowShareHit *hit);

typedef struct {
    AArch64ShadowSpace *engine;
    uint64_t skip_unit;
} AArch64PrefillCtx;

static void share_prefill_entry_locked(void *context, uint32_t region, const ShadowShareHit *hit) {
    AArch64PrefillCtx *ctx = context;
    if (hit->entry->guest_bytes != FN_CODE_SIZE || hit->rip == ctx->skip_unit || *cached_unit(ctx->engine, hit->rip))
        return;
    if (share_keep_locked(ctx->engine, hit->rip, region, hit)) ++ctx->engine->stats.share.shared_adopted;
}

// Whether the unit at `unit`, which the guest cannot change, is one the engine shares, and its
// region (share.h, shadow_share_target): all of the unit in it.
static int share_target_locked(AArch64ShadowSpace *engine, uint64_t unit, uint32_t *region) {
    if (!engine->share.count || engine->share.out) return 0;
    if (engine->private_unit == unit + 1) {
        engine->private_unit = 0;
        return 0;
    }
    // Low-window redirection uses register x27 (no baked host bias), so unwindowed code is
    // shareable at the banks' primary base; a secondary view still requires a guest window.
    if (!window_of(engine) && engine->share.base != engine->share.banks->base) return 0;
    share_fingerprint_refresh(engine);
    uint64_t end;
    if (!shadow_share_target(&engine->share, engine->host->memory, 0, unit, region, &end) ||
        end - unit < FN_CODE_SIZE)
        return 0;
    AArch64PrefillCtx ctx = {.engine = engine, .skip_unit = unit};
    shadow_share_prefill_region(&engine->share, unit, share_prefill_entry_locked, &ctx);
    return 1;
}

// Keeps the shared unit at `unit` of `region` that `hit` found (share.h, ShadowShareHit): a record of
// it, from what follows its code, in the table. NULL without memory.
static AArch64ShadowPage *share_keep_locked(AArch64ShadowSpace *engine, uint64_t unit, uint32_t region,
                                            const ShadowShareHit *hit) {
    uintptr_t code = hit->code;
    CodeBank *bank = hit->fixed ? engine->aot_bank
                                : engine->shared_banks[(code - engine->share.base) / SHADOW_SHARED_BANK_BYTES];
    if (!bank) return NULL;
    const AArch64UnitMeta *meta = aarch64_unit_meta(code, hit->entry->code_bytes);
    const unsigned char *tables = (const unsigned char *)(meta + 1);
    size_t offset_bytes = aarch64_unit_offset_bytes(meta->offsets);
    AArch64LowStubPC *stubs = meta->stub_pc_count
                                  ? (AArch64LowStubPC *)(uintptr_t)(tables + offset_bytes)
                                  : NULL;
    AArch64ShadowPage *page = shadow_slab_alloc(&engine->page_pool, sizeof(*page));
    if (!page) return NULL;
    uint64_t gen = atomic_fetch_add_explicit(&engine->next_gen, 1, memory_order_acq_rel) + 1;
    // Skip zeroing the 288-byte `page->compact` prefix: aarch64_page_borrow_offsets overwrites it
    // immediately for compact maps (and leaves lookup_gen = FN_LOOKUP_GEN_NEVER otherwise).
    memset(&page->guest_page, 0, sizeof(*page) - offsetof(AArch64ShadowPage, guest_page));
    page->guest_page = unit;
    page->shadow_base = code;
    page->shadow_bytes = meta->total_bytes;
    page->main_code_bytes = meta->main_code_bytes;
    page->stub_pcs = stubs;
    page->stub_pc_count = meta->stub_pc_count;
    page->immutable = 1;
    page->bank = bank;
    page->next_in_bank = atomic_load_explicit(&bank->pages, memory_order_relaxed);
    page->share_region = hit->fixed ? 0 : region; // no link from shared code to the image ("Made ahead of time")
    page->borrowed_meta = 1;
    page->no_digest = hit->fixed ? 0 : 1;
    if (hit->fixed) memcpy(page->digest, meta->digest, sizeof(page->digest));
    aarch64_page_borrow_offsets(page, aarch64_unit_offsets(meta->offsets, (void *)(uintptr_t)tables), gen);
    bank->live_bytes += page->shadow_bytes;
    atomic_store_explicit(&bank->pages, page, memory_order_release);
    AArch64ShadowPage **link = cached_unit(engine, unit);
    if (*link) {
        remove_cached_page(engine, link);
        engine->returns_stale = 1;
    }
    size_t bucket = page_bucket_index(unit);
    mark_code_region(engine, unit);
    page->next_in_bucket = engine->page_buckets[bucket];
    engine->page_buckets[bucket] = page;
    atomic_store_explicit(&engine->table[table_index(unit)], page, memory_order_release);
    return page;
}

static AArch64ShadowPage *share_adopt_locked(AArch64ShadowSpace *engine, uint64_t unit, uint32_t region,
                                             uint32_t *head) {
    ShadowShareHit hit;
    if (!shadow_share_adopt(&engine->share, region, unit, head, &hit) || hit.entry->guest_bytes != FN_CODE_SIZE)
        return NULL;
    AArch64ShadowPage *page = share_keep_locked(engine, unit, region, &hit);
    if (page && hit.fixed) ++engine->stats.share.aot_adopted;
    else if (page) ++engine->stats.share.shared_adopted;
    return page;
}

// Makes `space` a code space of the shared banks with room for `need` bytes: the one it is, or one
// the instance hands out. 0, or -1 when the banks are full (and then marked so).
static int share_reserve_locked(AArch64ShadowSpace *engine, ShadowCodeSpace *space, size_t need) {
    if (shadow_code_space_fits(&engine->spaces, space, need, 0)) return 0;
    *space = (ShadowCodeSpace){0};
    ShadowShareArea *area = engine->share.area;
    engine->share.banks->lock();
    for (size_t i = 0; i < engine->share.count && !space->serial; ++i) {
        CodeBank *bank = engine->shared_banks[i];
        size_t code, cells;
        if (!bank || !shadow_share_room(area, (uint32_t)i, &share_layout, SHARED_SPACE_CODE, 0, &code, &cells))
            continue;
        shadow_share_hand_out(area, (uint32_t)i, code + SHARED_SPACE_CODE, cells);
        uintptr_t at = (uintptr_t)bank->base + code;
        *space = (ShadowCodeSpace){.code = at, .code_end = at + SHARED_SPACE_CODE,
                                   .serial = engine->spaces.banks[bank->slot].serial, .bank = bank->slot};
    }
    if (!space->serial) shadow_share_set_full(area);
    engine->share.banks->unlock();
    if (space->serial && engine->share.banks->prepare_code &&
        engine->share.banks->prepare_code(space->code, space->code_end - space->code)) {
        *space = (ShadowCodeSpace){0};
        shadow_share_set_full(area);
    }
    return space->serial ? 0 : -1;
}

// What share_publish_locked writes before the entry is published: the unit's bytes.
typedef struct {
    AArch64ShadowSpace *engine;
    uintptr_t at;
    const unsigned char *bytes;
    size_t size;
} SharePlace;

static void share_place(void *context) {
    const SharePlace *place = context;
    place->engine->host->write_code((void *)place->at, place->bytes, place->size);
}

// The unit the thread translated at `unit` of `region` into its shared code space (`res`, which this
// takes): its code and meta go into place, then into the index; or, when another process published
// the same unit meanwhile, the engine keeps that one. 0 with the page in *out; 1 to translate it
// again (for the engine itself: a unit too large for the index's entry, or the index full); -1
// without memory.
static int share_publish_locked(AArch64ShadowSpace *engine, ShadowCodeSpace *space, uint64_t unit, uint32_t region,
                                uint32_t head, AArch64TranslateResult *res, const unsigned char digest[32],
                                AArch64ShadowPage **out) {
    size_t code_bytes = res->code_bytes, total = 0;
    unsigned char stack_buf[16384];
    unsigned char *heap_buf = NULL;
    const unsigned char *bytes = NULL;
    if (code_bytes <= UINT16_MAX) {
        total = aarch64_unit_bytes_into(res, digest, stack_buf, sizeof(stack_buf));
        if (total) {
            bytes = stack_buf;
        } else {
            heap_buf = aarch64_unit_bytes(res, digest, &total);
            bytes = heap_buf;
        }
    }
    if (bytes && total > space->code_end - space->code) {
        free(heap_buf);
        heap_buf = NULL;
        bytes = NULL;
    }
    free_translation(res);
    if (!bytes) {
        engine->private_unit = unit + 1;
        return 1;
    }
    ShadowShareEntry entry = {
        .region = region & 0xffffff, .fingerprint = engine->share.fingerprint_number & 0xff,
        .code = (uint32_t)(space->code - engine->share.base), .code_bytes = (uint16_t)code_bytes,
        .guest_bytes = FN_CODE_SIZE,
    };
    SharePlace place = {.engine = engine, .at = space->code, .bytes = bytes, .size = total};
    const ShadowShareEntry *found = shadow_share_publish_entry(&engine->share, unit, &entry, head, share_place, &place);
    free(heap_buf);
    if (!found) {
        share_quit_locked(engine);
        return 1;
    }
    int own = found->code == entry.code;
    if (own) {
        shadow_code_space_fill(space, total, 0);
        ++engine->stats.translated_pages;
        ++engine->stats.share.shared_published;
    }
    ShadowShareHit hit = {.entry = found, .code = engine->share.base + found->code, .rip = unit};
    *out = share_keep_locked(engine, unit, region, &hit);
    if (!*out) return -1;
    if (!own) ++engine->stats.share.shared_adopted;
    return 0;
}

// The region of the shared unit whose code holds `site`, from the index (0: none).
static uint32_t share_site_region(AArch64ShadowSpace *engine, uintptr_t site) {
    ShadowShareHit hit;
    return shadow_share_locate(&engine->share, site, RESERVE_PAGE_BYTES, &hit) && !hit.fixed ? hit.entry->region : 0;
}

// The guest pc of `host_pc` in a shared unit, from the index and what follows the unit's code, for a
// unit the engine keeps no record of. Without the lock, as find_guest_pc.
static int share_find_pc(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc, int exact) {
    ShadowShareHit hit;
    if (!engine->share.area || !shadow_share_locate(&engine->share, host_pc, RESERVE_PAGE_BYTES, &hit)) return 0;
    const AArch64UnitMeta *meta = aarch64_unit_meta(hit.code, hit.entry->code_bytes);
    unsigned char *tables = (unsigned char *)(uintptr_t)(meta + 1);
    AArch64ShadowPage page;
    memset(&page, 0, sizeof(page));
    page.guest_page = hit.rip;
    page.shadow_base = hit.code;
    page.main_code_bytes = meta->main_code_bytes;
    page.offsets = aarch64_unit_offsets(meta->offsets, tables);
    page.stub_pcs = (AArch64LowStubPC *)(tables + aarch64_unit_offset_bytes(meta->offsets));
    page.stub_pc_count = meta->stub_pc_count;
    __atomic_add_fetch(&engine->stats.share.shared_located, 1, __ATOMIC_RELAXED);
    if (exact) return aarch64_shadow_guest_pc_exact(&page, host_pc, guest_pc);
    *guest_pc = aarch64_shadow_guest_pc(&page, host_pc);
    return 1;
}

static void share_leave_locked(AArch64ShadowSpace *engine) {
    if (engine->share.out) return;
    engine->share.out = 1;
    ++engine->stats.share.shared_exits;
    // The shared banks, then the image's (its links within a region are as final as theirs).
    for (size_t i = 0; i <= engine->share.count; ++i) {
        CodeBank *bank = i < engine->share.count ? engine->shared_banks[i] : engine->aot_bank;
        if (i == engine->share.count) engine->aot_bank = NULL;
        if (!bank) continue;
        for (AArch64ShadowPage *page = atomic_load_explicit(&bank->pages, memory_order_relaxed); page;
             page = page->next_in_bank) {
            AArch64ShadowPage **link = cached_unit(engine, page->guest_page);
            if (*link == page) *link = page->next_in_bucket;
            size_t idx = table_index(page->guest_page);
            if (atomic_load_explicit(&engine->table[idx], memory_order_relaxed) == page)
                atomic_store_explicit(&engine->table[idx], NULL, memory_order_release);
        }
        bank->live_bytes = 0;
        retire_bank(engine, bank);
        if (i < engine->share.count) engine->shared_banks[i] = NULL;
    }
    engine->own_shared_space = (ShadowCodeSpace){0};
    shadow_share_records_clear(&engine->share);
    engine->returns_stale = 1;
}

static void share_quit_locked(AArch64ShadowSpace *engine) {
    if (engine->share.out) return;
    shadow_share_set_full(engine->share.area);
    engine->stats.share.shared_full = 1;
    // A branch of shared code to code the engine can no longer share could not be linked: the
    // engine leaves, and so links all of its code again.
    share_leave_locked(engine);
}

static void share_changed_locked(AArch64ShadowSpace *engine, uint64_t start, uint64_t size) {
    if (engine->share.count && shadow_share_changed(&engine->share, start, size)) share_leave_locked(engine);
}

void aarch64_shadow_mapped_file(AArch64ShadowSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                                const ShadowFileIdentity *file) {
    shadow_code_bloom_mark_range(&engine->code_bloom, start, size);
    shadow_share_mapped_file(&engine->share, start, size, offset, file);
}

void aarch64_shadow_mapped_content(AArch64ShadowSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                                   const ShadowContentIdentity *content) {
    shadow_code_bloom_mark_range(&engine->code_bloom, start, size);
    shadow_share_mapped_content(&engine->share, start, size, offset, content);
}

void aarch64_shadow_mapped_images(AArch64ShadowSpace *engine, uint64_t start, uint64_t size) {
    shadow_code_bloom_mark_range(&engine->code_bloom, start, size);
    shadow_share_mapped_images(&engine->share, engine->host->memory, start, size);
}

size_t aarch64_shadow_profile(AArch64ShadowSpace *engine, ShadowAotProfileUnit *out, size_t max) {
    size_t count = 0;
    for (size_t i = 0; i < PAGE_BUCKETS; ++i)
        for (const AArch64ShadowPage *page = engine->page_buckets[i]; page; page = page->next_in_bucket) {
            const ShadowShareRecord *record = shadow_share_record_at(&engine->share, page->guest_page);
            if (!page->immutable || !record || record->key.kind != SHADOW_SHARE_CONTENT ||
                record->key.end - page->guest_page < FN_CODE_SIZE)
                continue;
            if (count < max) out[count] = (ShadowAotProfileUnit){.key = record->key, .offset = page->guest_page - record->key.start};
            ++count;
        }
    return count;
}

void aarch64_shadow_fork_space(AArch64ShadowSpace *child, AArch64ShadowSpace *parent) {
    if (child == parent || !child->share.count) return;
    share_fingerprint_refresh(child);
    share_fingerprint_refresh(parent);
    shadow_share_fork(&child->share, &parent->share);
    shadow_code_bloom_copy(&child->code_bloom, &parent->code_bloom);
}

static void aarch64_exec_no_op(void *backend) { (void)backend; }

static void aarch64_exec_invalidate(void *backend, uint64_t start, size_t size) {
    AArch64ShadowSpace *space = backend;
    if (!size) return;
    if (!space->threaded && !shadow_watch_has_shared(&space->watch) &&
        !shadow_code_bloom_may_contain(&space->code_bloom, start, size))
        return;
    space->host->lock();
    aarch64_shadow_invalidate(space, start, size);
    space->host->unlock();
}

static size_t aarch64_exec_copy_out(void *backend, const GuestMemory *memory, const GuestRegion *region,
                                    GuestAddress dst, const void *src, size_t size) {
    AArch64ShadowSpace *space = backend;
    space->host->lock();
    size_t copied = aarch64_shadow_copy_out(space, memory, region, dst, src, size);
    space->host->unlock();
    return copied;
}

const ExecHooks aarch64_shadow_exec_hooks = {
    .invalidate = aarch64_exec_invalidate,
    .host_block = aarch64_exec_no_op,
    .host_unblock = aarch64_exec_no_op,
    .copy_out = aarch64_exec_copy_out,
};

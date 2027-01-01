// Shared WebAssembly AOT runtime engine (wasm_aot_rt.h).

#include "wasm_aot_rt.h"
#include "../arch/ir/ir_guard.h"
#include "../arch/ir/ir_region.h"

#include "../core/event/kernel_lock.h"
#include "../core/snapshot/lazy.h"
#include "../core/task/task.h"
#include "../core/util/debug_options.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void live_lock(WasmAotGlobalCache *gc) {
#ifdef __wasm_atomics__
    if (gc) kernel_mutex_lock(&gc->live.lock);
#else
    (void)gc;
#endif
}

static void live_unlock(WasmAotGlobalCache *gc) {
#ifdef __wasm_atomics__
    if (gc) kernel_mutex_unlock(&gc->live.lock);
#else
    (void)gc;
#endif
}

// ---- A jump table's entries and who reads them (refactor/39-aot.md, section 10.14) ---------------

static void entries_clear(IrWasmJump *entries, uint32_t mask) {
    for (uint32_t i = 0; i < ir_wasm_jump_cells(mask); ++i) entries[i] = (IrWasmJump){.pc = ir_wasm_jump_empty(i)};
}

// An entries array of `mask`, empty, with one entry more in front that no reader sees: the link of the
// arrays retired while worker 0 may still read them (jumps_retire), which needs no memory then.
static IrWasmJump *entries_new(uint32_t mask) {
    IrWasmJump *block = malloc(((size_t)ir_wasm_jump_cells(mask) + 1u) * sizeof *block);
    if (!block) return NULL;
    entries_clear(block + 1, mask);
    return block + 1;
}

static void entries_free(IrWasmJump *entries) {
    if (entries) free(entries - 1);
}

// Takes the blocks out of `entries` (`which`: those with one of its bits in `reserved`; 0: all) while
// other workers' code may be reading them: who has read an entry's function finds the pc_delta that
// goes with it, which stays, and no other block goes into its cell (WASM_JUMP_CLEARED).
static void entries_forget(IrWasmJump *entries, uint32_t mask, uint32_t which) {
    for (uint32_t i = 0; i < ir_wasm_jump_cells(mask); ++i) {
        if (!entries[i].function || (which && !(entries[i].reserved & which))) continue;
        entries[i].pc = ir_wasm_jump_empty(i);
        entries[i].function = 0, entries[i].reserved = WASM_JUMP_CLEARED;
    }
}

#ifdef __wasm_atomics__
// Under the lock: every retired array goes.
static void retired_free(WasmAotLiveCode *live) {
    IrWasmJump *e = atomic_exchange_explicit(&live->retired, NULL, memory_order_acquire);
    while (e) {
        IrWasmJump *next;
        memcpy(&next, (const unsigned char *)(e - 1), sizeof next);
        entries_free(e);
        e = next;
    }
}
#endif

// Under the lock of `gc` (the table's owner), once the table no longer points at `old`: freed now,
// or, while worker 0 runs a slice that may have read the table before, once it leaves it
// (wasm_aot_live_leave). Worker 0 marks the slice and then reads the table; this stores the new
// array and then looks at the mark: one of the two sees the other's store (both fenced), so either
// worker 0 reads the new array or this keeps the old one for it.
static void jumps_retire(WasmAotGlobalCache *gc, IrWasmJump *old) {
    if (!old) return;
#ifdef __wasm_atomics__
    if (gc) {
        WasmAotLiveCode *live = &gc->live;
        IrWasmJump *head = atomic_load_explicit(&live->retired, memory_order_relaxed);
        memcpy((unsigned char *)(old - 1), &head, sizeof head);
        atomic_store_explicit(&live->retired, old, memory_order_seq_cst);
        atomic_thread_fence(memory_order_seq_cst);
        if (!atomic_load_explicit(&live->reading, memory_order_seq_cst)) retired_free(live);
        return;
    }
#else
    (void)gc;
#endif
    entries_free(old);
}

void wasm_aot_live_enter(WasmAotGlobalCache *gc) {
#ifdef __wasm_atomics__
    atomic_store_explicit(&gc->live.reading, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
#else
    (void)gc;
#endif
}

void wasm_aot_live_leave(WasmAotGlobalCache *gc) {
#ifdef __wasm_atomics__
    // After the slice's last read (release); then whatever was retired meanwhile, or the retiring
    // worker frees it itself, having seen this store (jumps_retire).
    atomic_store_explicit(&gc->live.reading, 0, memory_order_seq_cst);
    if (atomic_load_explicit(&gc->live.retired, memory_order_seq_cst)) {
        live_lock(gc);
        retired_free(&gc->live);
        live_unlock(gc);
    }
#else
    (void)gc;
#endif
}

static void jumps_clear(WasmAotJumps *j) {
    if (!j->entries) return;
    entries_clear(j->entries, j->mask);
#ifdef __wasm_atomics__
    if (j->mt_entries) {
        entries_forget(j->mt_entries, j->mt_mask, 0);
        j->mt_stale = 1;
    }
    j->fresh_count = 0;
#endif
    if (j->deps) j->deps->count = 0;
    j->count = 0;
    j->ahead = j->mt_ahead = 0;
    j->min_pc = UINT64_MAX;
    j->max_pc = 0;
    ++j->alloc_gen;
}

void wasm_aot_jumps_clear(WasmAotJumps *j) {
    live_lock(j->owner);
    jumps_clear(j);
    live_unlock(j->owner);
}

// Whether `entries` names a block that [lo, end) has.
static int entries_within(const WasmAotJumps *j, const IrWasmJump *entries, uint32_t mask, uint64_t lo, uint64_t end) {
    for (uint32_t i = 0; entries && i < ir_wasm_jump_cells(mask); ++i) {
        uint64_t pc = entries[i].pc & ~j->pc_tags;
        if (entries[i].function && pc >= lo && pc < end) return 1;
    }
    return 0;
}

// Called before what [start, start + size) maps changes, under the address space's lock held for
// writing (core/task/exec_hooks.h), which no module's making holds for reading then
// (wasm_aot_reading_begin): what it does not take out was made of the code as it is until then.
static void jumps_invalidate_range(WasmAotJumps *j, uint64_t start, uint64_t size) {
    if (!j->entries || !(j->count + j->mt_ahead) || !size) return;
    uint64_t end = start + size;
    if (end < start) end = UINT64_MAX;
    for (uint32_t i = 0; j->deps && i < j->deps->count; ++i) {
        if (start < j->deps->maps[i].end && end > j->deps->maps[i].start) {
            jumps_clear(j);
            return;
        }
    }
    uint64_t lo = start > 4096u ? start - 4096u : 0;
    if (j->max_pc < lo || j->min_pc >= end) return;
    int within = entries_within(j, j->entries, j->mask, lo, end);
#ifdef __wasm_atomics__
    within = within || (j->mt_ahead && entries_within(j, j->mt_entries, j->mt_mask, lo, end));
#endif
    if (within) jumps_clear(j);
}

void wasm_aot_jumps_invalidate_range(WasmAotJumps *j, uint64_t start, uint64_t size) {
    live_lock(j->owner);
    jumps_invalidate_range(j, start, size);
    live_unlock(j->owner);
}

static void jumps_clone(WasmAotJumps *dst, const WasmAotJumps *src) {
    if (!src->entries || !src->count) return;
    IrWasmJump *nj = entries_new(src->mask);
    if (!nj) return;
    WasmJitDeps *deps = NULL;
    if (src->deps && src->deps->count) {
        deps = malloc(sizeof *deps);
        if (!deps) {
            entries_free(nj);
            return;
        }
        *deps = *src->deps;
    }
    free(dst->deps);
    dst->deps = deps;
    memcpy(nj, src->entries, ir_wasm_jump_cells(src->mask) * sizeof *nj);
    IrWasmJump *old = dst->entries;
    dst->entries = nj;
    dst->mask = src->mask;
    dst->count = src->count;
    dst->ahead = src->ahead;
    dst->pc_tags = src->pc_tags;
    dst->min_pc = src->min_pc;
    dst->max_pc = src->max_pc;
    ++dst->alloc_gen;
#ifdef __wasm_atomics__
    dst->mt_stale = 1;
#endif
    jumps_retire(dst->owner, old);
}

void wasm_aot_jumps_clone(WasmAotJumps *dst, const WasmAotJumps *src) {
    if (!src || !src->entries || !src->count) return;
    live_lock(dst->owner);
    jumps_clone(dst, src);
    live_unlock(dst->owner);
}

void wasm_aot_jumps_destroy(WasmAotJumps *j) {
    WasmAotGlobalCache *gc = j->owner;
    live_lock(gc);
    if (gc) {
        if (j->owner_prev) j->owner_prev->owner_next = j->owner_next;
        else gc->live.tables = j->owner_next;
        if (j->owner_next) j->owner_next->owner_prev = j->owner_prev;
        j->owner = NULL;
        j->owner_prev = j->owner_next = NULL;
    }
    IrWasmJump *old = j->entries;
    j->entries = NULL;
    j->mask = 0;
#ifdef __wasm_atomics__
    IrWasmJump *old_mt = j->mt_entries;
    j->mt_entries = NULL;
    j->mt_mask = 0;
    free(j->fresh);
    j->fresh = NULL;
    j->fresh_count = j->fresh_size = 0;
    j->mt_stale = 0;
#endif
    free(j->deps);
    j->deps = NULL;
    j->count = 0;
    j->ahead = j->mt_ahead = 0;
    j->min_pc = UINT64_MAX;
    j->max_pc = 0;
    ++j->alloc_gen;
    jumps_retire(gc, old);
#ifdef __wasm_atomics__
    jumps_retire(gc, old_mt);
#endif
    live_unlock(gc);
}

static int jumps_ensure(WasmAotJumps *j) {
    if (j->entries) return 0;
    j->entries = entries_new(WASM_AOT_JUMP_INIT - 1u);
    if (!j->entries) return -1;
    j->mask = WASM_AOT_JUMP_INIT - 1u;
    j->count = 0;
    j->min_pc = UINT64_MAX;
    j->max_pc = 0;
    ++j->alloc_gen;
    return 0;
}

// Twice the slots, or as many times as it takes for every entry to have its cell. 0, or -1: it is as
// it was (no memory, or as large as a table gets).
static int jumps_grow(WasmAotJumps *j) {
    for (uint32_t mask = 2u * j->mask + 1u; mask < WASM_AOT_JUMP_MAX; mask = 2u * mask + 1u) {
        IrWasmJump *grown = entries_new(mask);
        if (!grown) return -1;
        int fits = 1;
        for (uint32_t i = 0; fits && i < ir_wasm_jump_cells(j->mask); ++i) {
            if (!j->entries[i].function) continue;
            IrWasmJump *cell = ir_wasm_jump_cell(grown, mask, j->entries[i].pc);
            if (cell) *cell = j->entries[i];
            else fits = 0;
        }
        if (!fits) {
            entries_free(grown);
            continue;
        }
        IrWasmJump *old = j->entries;
        j->entries = grown;
        j->mask = mask;
        ++j->alloc_gen;
        jumps_retire(j->owner, old);
        return 0;
    }
    return -1;
}

// Under the lock of the table's owner (live_lock(j->owner)): a helper worker's thread of the same
// process may be cloning (fork), clearing (munmap, execve) or adding to (execve) the table, and
// live_reclaim reads every attached table (refactor/39-aot.md, section 10.14).
static void jumps_put(WasmAotJumps *j, uint64_t pc, uint32_t fn, uint32_t kind, uint64_t pc_delta) {
    if (jumps_ensure(j) < 0) return;
    if (j->count * 2u >= j->mask) jumps_grow(j);
    IrWasmJump *cell = ir_wasm_jump_cell(j->entries, j->mask, pc);
    if (!cell && jumps_grow(j) == 0) cell = ir_wasm_jump_cell(j->entries, j->mask, pc);
    if (!cell) {
        // Full there, and as large as it gets: one goes, which is found or compiled again once it is
        // hot again (a new serial for the hotness of its blocks, wasm_aot_visit).
        cell = &j->entries[ir_wasm_jump_slot(pc, j->mask)];
        ++j->alloc_gen;
    }
    if (!cell->function) ++j->count;
    else j->ahead -= (cell->reserved & (uint32_t)WASM_JUMP_AHEAD) != 0;
    j->ahead += (kind & (uint32_t)WASM_JUMP_AHEAD) != 0;
    *cell = (IrWasmJump){.pc = pc, .function = fn, .reserved = kind, .pc_delta = pc_delta};
    uint64_t at = pc & ~j->pc_tags;
    if (at < j->min_pc) j->min_pc = at;
    if (at > j->max_pc) j->max_pc = at;
}

// ---- What a worker reads of the address space outside a system call (refactor/34-wasm.md) ------

// The address space this worker holds the read side of (wasm_memory_hold), outside a system call:
// a hold within it takes nothing more, so that a writer waiting meanwhile never finds a reader
// asking for the read side again while it holds it.
static _Thread_local KernelRwLock *held_memory;

void *wasm_memory_hold(struct KernelProcess *process) {
    if (!process) return NULL;
    // A system call or a burst of guest code (worker/wasm_burst.h) holds `mm` already, either way.
    const KernelTask *task = kernel_current;
    if (task && (task->locks_held & KERNEL_HELD_MEMORY)) return NULL;
    KernelRwLock *lock = &(process->shared_locks ? process->shared_locks : &process->locks)->mm;
    if (held_memory == lock) return NULL;
    kernel_rwlock_read_lock(lock);
    if (!held_memory) held_memory = lock;
    return lock;
}

void wasm_memory_release(void *held) {
    if (!held) return;
    if (held_memory == held) held_memory = NULL;
    kernel_rwlock_read_unlock((KernelRwLock *)held);
}

// ---- A fork that keeps the other threads out of guest code (refactor/34-wasm.md 4.0.1) ----------
//
// Dekker's handshake, sequentially consistent on both sides: a thread counts itself in `running`,
// then looks at `stopped`; a fork sets `stopped`, then looks at `running`. Either the thread sees the
// fork and leaves again, or the fork sees the thread and waits for it to leave.

void wasm_guest_enter(WasmQuiesce *q) {
#ifdef __wasm_atomics__
    for (;;) {
        atomic_fetch_add_explicit(&q->running, 1, memory_order_seq_cst);
        if (!atomic_load_explicit(&q->stopped, memory_order_seq_cst)) return;
        wasm_guest_leave(q);
        while (atomic_load_explicit(&q->stopped, memory_order_seq_cst))
            __builtin_wasm_memory_atomic_wait32((int *)&q->stopped, 1, -1);
    }
#else
    (void)q;
#endif
}

void wasm_guest_leave(WasmQuiesce *q) {
#ifdef __wasm_atomics__
    if (atomic_fetch_sub_explicit(&q->running, 1, memory_order_seq_cst) == 1 &&
        atomic_load_explicit(&q->stopped, memory_order_seq_cst))
        __builtin_wasm_memory_atomic_notify((int *)&q->running, 1);
#else
    (void)q;
#endif
}

void wasm_quiesce_begin(WasmQuiesce *q) {
#ifdef __wasm_atomics__
    for (uint32_t idle = 0; !atomic_compare_exchange_strong_explicit(&q->stopped, &idle, 1, memory_order_seq_cst,
                                                                     memory_order_seq_cst);
         idle = 0)
        __builtin_wasm_memory_atomic_wait32((int *)&q->stopped, 1, -1); // another fork's
    for (uint32_t in; (in = atomic_load_explicit(&q->running, memory_order_seq_cst)) != 0;)
        __builtin_wasm_memory_atomic_wait32((int *)&q->running, (int)in, -1);
#else
    (void)q;
#endif
}

void wasm_quiesce_end(WasmQuiesce *q) {
#ifdef __wasm_atomics__
    atomic_store_explicit(&q->stopped, 0, memory_order_seq_cst);
    __builtin_wasm_memory_atomic_notify((int *)&q->stopped, INT32_MAX);
#else
    (void)q;
#endif
}

// ---- Reading guest code for a module, and putting the module in (section 10.14) ------------------

int wasm_aot_reading_begin(WasmAotReading *r, WasmAotJumps *j, struct KernelProcess *process, WasmJitDeps *deps) {
    if (j->owner) wasm_aot_live_reclaim(j->owner);
    // Waited for, as every read of the address space outside a system call is (wasm_memory_hold):
    // a writer holds it only for its system call, and never while it waits for this worker.
    r->lock = wasm_memory_hold(process);
    if (!deps) return 0;
    int status = 0;
    live_lock(j->owner);
    if (!j->deps && !(j->deps = calloc(1, sizeof *j->deps))) status = -1;
    else *deps = *j->deps;
    live_unlock(j->owner);
    if (status) wasm_aot_reading_end(r);
    return status;
}

void wasm_aot_reading_end(WasmAotReading *r) {
    wasm_memory_release(r->lock);
    r->lock = NULL;
}

#ifdef __wasm_atomics__
// `pcs` are to go where the other workers look once they have the module (wasm_aot_live_sync_mt).
static void jumps_fresh(WasmAotJumps *j, const uint64_t *pcs, uint32_t count) {
    if (!j->owner || !j->mt_entries || j->mt_stale) return; // it is made of `entries` then
    if (count > j->fresh_size - j->fresh_count) {
        uint32_t size = 2u * (j->fresh_count + count);
        uint64_t *grown = realloc(j->fresh, size * sizeof *grown);
        if (!grown) {
            j->mt_stale = 1;
            return;
        }
        j->fresh = grown, j->fresh_size = size;
    }
    memcpy(j->fresh + j->fresh_count, pcs, count * sizeof *pcs);
    j->fresh_count += count;
}
#endif

int wasm_aot_jumps_install(WasmAotJumps *j, const uint64_t *pcs, uint32_t count, uint32_t base,
                           const WasmJitDeps *deps) {
    int installed = 0;
    live_lock(j->owner);
    if ((!deps || j->deps) && jumps_ensure(j) == 0) {
        uint32_t gen = 0;
#ifdef __wasm_atomics__
        if (j->owner) gen = atomic_load_explicit(&j->owner->live.mt_gen, memory_order_acquire);
#endif
        for (uint32_t i = 0; i < count; ++i) jumps_put(j, pcs[i], base + i, gen, 0);
        if (deps) *j->deps = *deps;
#ifdef __wasm_atomics__
        jumps_fresh(j, pcs, count);
#endif
        installed = 1;
    }
    live_unlock(j->owner);
    return installed;
}

#ifdef __wasm_atomics__
// `jump` into a cell of `entries` that never had another block. Whether it is there now.
static int entries_name(IrWasmJump *entries, uint32_t mask, IrWasmJump jump) {
    if (!entries || !jump.pc) return 0;
    IrWasmJump *cell = ir_wasm_jump_cell(entries, mask, jump.pc);
    if (!cell || cell->function || (cell->reserved & WASM_JUMP_CLEARED)) return 0;
    ir_wasm_jump_publish(cell, jump);
    return 1;
}
#endif

#ifdef __wasm_atomics__
// The cell of `entries` that has `pc`'s name, or had it when its block went (names_drop): only a block
// of the same address may go there while others read the table.
static IrWasmJump *entries_of(IrWasmJump *entries, uint32_t mask, uint64_t pc) {
    IrWasmJump *cell = &entries[ir_wasm_jump_slot(pc, mask)];
    for (unsigned i = 0; pc && i < IR_WASM_JUMP_REACH; ++i, ++cell)
        if (cell->pc == pc) return cell;
    return NULL;
}
#endif

// Under the lock: `entries` names function base + i at pcs[i] no more, while compiled code may read
// them: who has read the address finds no function, and goes to the dispatcher. How many went.
static uint32_t names_drop(IrWasmJump *entries, uint32_t mask, const WasmAotLiveMod *m) {
    uint32_t dropped = 0;
    for (uint32_t i = 0; entries && i < m->count; ++i) {
        IrWasmJump *cell = ir_wasm_jump_find(entries, mask, m->pcs[i]);
        if (!cell || (cell->reserved & (uint32_t)WASM_JUMP_AHEAD) || cell->function - m->base >= m->count) continue;
        cell->reserved = WASM_JUMP_CLEARED;
        __atomic_store_n(&cell->function, 0u, __ATOMIC_RELEASE);
        ++dropped;
    }
    return dropped;
}

static uint32_t changes_slot(uint64_t pc) {
    return (uint32_t)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> 32) % WASM_AOT_CHANGES_SLOTS;
}

void wasm_aot_code_changed(WasmAotJumps *j, uint64_t pc, uint64_t stamp) {
    WasmAotGlobalCache *gc = j->owner;
    if (!gc || !stamp) return;
    WasmAotLiveCode *live = &gc->live;
    live_lock(gc);
    const WasmAotLiveMod *m = NULL;
    for (uint32_t i = live->count; !m && i-- > 0;) // a new one mostly
        if (live->mods[i].stamp == stamp) m = &live->mods[i];
    if (m) {
        uint32_t dropped = names_drop(j->entries, j->mask, m);
        j->count -= dropped;
#ifdef __wasm_atomics__
        dropped += names_drop(j->mt_entries, j->mt_mask, m);
#endif
        // Not one that a thread was still in when the module went: its code has been counted.
        if (dropped) {
            _Atomic uint8_t *n = &live->changes[changes_slot(pc)];
            if (*n < UINT8_MAX) ++*n;
            if (++live->changed % WASM_AOT_CHANGES_SLOTS == 0)
                for (uint32_t i = 0; i < WASM_AOT_CHANGES_SLOTS; ++i) live->changes[i] = live->changes[i] / 2u;
        }
    }
    live_unlock(gc);
}

void wasm_aot_jumps_name_ahead(WasmAotJumps *j, uint64_t pc, uint32_t function, uint64_t pc_delta) {
    if (wasm_aot_jumps_lookup(j, pc)) return;
    live_lock(j->owner);
    jumps_put(j, pc, function, (uint32_t)WASM_JUMP_AHEAD, pc_delta);
#ifdef __wasm_atomics__
    const IrWasmJump jump = {.pc = pc, .function = function, .reserved = (uint32_t)WASM_JUMP_AHEAD, .pc_delta = pc_delta};
    if (!wasm_aot_jumps_lookup_mt(j, pc) && entries_name(j->mt_entries, j->mt_mask, jump)) ++j->mt_ahead;
#endif
    live_unlock(j->owner);
}

#ifdef __wasm_atomics__
void wasm_aot_jumps_name_ahead_mt(WasmAotJumps *j, uint64_t pc, uint32_t function, uint64_t pc_delta,
                                  const _Atomic uint32_t *generation, uint32_t as_of) {
    const IrWasmJump jump = {.pc = pc, .function = function, .reserved = (uint32_t)WASM_JUMP_AHEAD, .pc_delta = pc_delta};
    live_lock(j->owner);
    if (atomic_load_explicit(generation, memory_order_seq_cst) != as_of || wasm_aot_jumps_lookup_mt(j, pc)) {
        live_unlock(j->owner);
        return;
    }
    // Both, for the other is made again from the process's table (wasm_aot_live_sync_mt); but either
    // may have no cell for it when the other has.
    int named = 0;
    if (2u * (j->count + 1u) < j->mask && entries_name(j->entries, j->mask, jump)) ++j->count, ++j->ahead, named = 1;
    if (entries_name(j->mt_entries, j->mt_mask, jump)) ++j->mt_ahead, named = 1;
    uint64_t at = pc & ~j->pc_tags;
    if (named && at < j->min_pc) j->min_pc = at;
    if (named && at > j->max_pc) j->max_pc = at;
    live_unlock(j->owner);
}
#endif

void wasm_aot_jumps_forget_ahead(WasmAotJumps *j) {
    live_lock(j->owner);
    if (j->ahead) entries_forget(j->entries, j->mask, (uint32_t)WASM_JUMP_AHEAD);
#ifdef __wasm_atomics__
    if (j->mt_ahead) {
        entries_forget(j->mt_entries, j->mt_mask, (uint32_t)WASM_JUMP_AHEAD);
        j->mt_stale = 1;
    }
#endif
    j->count -= j->ahead;
    j->ahead = j->mt_ahead = 0;
    live_unlock(j->owner);
}

// ---- The live code's modules (refactor/39-aot.md, section 10.14) ----------------------------------

void wasm_aot_live_init(WasmAotGlobalCache *gc, uint64_t budget, void (*released)(uint32_t, uint32_t)) {
    gc->live.budget = budget ? budget : WASM_AOT_LIVE_BUDGET;
    gc->live.released = released;
#ifdef __wasm_atomics__
    kernel_mutex_init(&gc->live.lock);
#endif
}

int wasm_aot_live_start(WasmAotGlobalCache *gc, void (*released)(uint32_t, uint32_t), const char *who) {
    unsigned long long mib = 0;
    if (debug_option_decimal("jit-budget", 0, WASM_AOT_LIVE_BUDGET_MAX_MIB, &mib) < 0) {
        fprintf(stderr, "%s: --debug jit-budget=%s: not a whole number of MiB from 0 to %d\n", who,
                debug_option("jit-budget"), WASM_AOT_LIVE_BUDGET_MAX_MIB);
        return -1;
    }
    wasm_aot_live_init(gc, (uint64_t)mib << 20, released);
    return 0;
}

void wasm_aot_jumps_attach(WasmAotJumps *j, WasmAotGlobalCache *gc) {
    if (j->owner) return;
    live_lock(gc);
    j->owner = gc;
    j->owner_prev = NULL;
    j->owner_next = gc->live.tables;
    if (gc->live.tables) gc->live.tables->owner_prev = j;
    gc->live.tables = j;
    live_unlock(gc);
}

static int by_base(const void *x, const void *y) {
    uint32_t a = (*(WasmAotLiveMod *const *)x)->base, b = (*(WasmAotLiveMod *const *)y)->base;
    return (a > b) - (a < b);
}

// The module whose slots hold `function`, or NULL (a module made ahead of time, or none).
static WasmAotLiveMod *live_owner(WasmAotLiveMod *const *sorted, uint32_t n, uint32_t function) {
    uint32_t low = 0, high = n;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (sorted[middle]->base <= function) low = middle + 1;
        else high = middle;
    }
    if (!low) return NULL;
    WasmAotLiveMod *m = sorted[low - 1];
    return function - m->base < m->count ? m : NULL;
}

enum { LIVE_UNNAMED = 0, LIVE_NAMED = 1, LIVE_EVICTED = 2 };

// Every module that no jump table names goes; and while the rest and `need` more would not fit in
// three quarters of the budget, the oldest named ones too, out of every jump table first. A jump
// table is the only place a module's slot is read from to be called (arch/ir/wasm.c, lookup), and
// no live code is on the stack here, so a slot let go of is never called again until it holds the
// module the embedder puts there next.
static void live_reclaim(WasmAotGlobalCache *gc, uint64_t need) {
    WasmAotLiveCode *live = &gc->live;
    uint32_t n = live->count;
    if (!n) return;
    WasmAotLiveMod **sorted = malloc(n * sizeof *sorted);
    if (!sorted) return;
    for (uint32_t i = 0; i < n; ++i) {
        live->mods[i].mark = LIVE_UNNAMED;
        sorted[i] = &live->mods[i];
    }
    qsort(sorted, n, sizeof *sorted, by_base);
    for (WasmAotJumps *t = live->tables; t; t = t->owner_next) {
        for (uint32_t i = 0; t->entries && i < ir_wasm_jump_cells(t->mask); ++i) {
            WasmAotLiveMod *m = t->entries[i].function ? live_owner(sorted, n, t->entries[i].function) : NULL;
            if (m) m->mark = LIVE_NAMED;
        }
#ifdef __wasm_atomics__
        // What replaced a block here may not have gone where the other workers look yet.
        for (uint32_t i = 0; t->mt_entries && i < ir_wasm_jump_cells(t->mt_mask); ++i) {
            WasmAotLiveMod *m = t->mt_entries[i].function ? live_owner(sorted, n, t->mt_entries[i].function) : NULL;
            if (m) m->mark = LIVE_NAMED;
        }
#endif
    }
    uint64_t kept = 0, target = live->budget - live->budget / 4;
    for (uint32_t i = 0; i < n; ++i)
        if (live->mods[i].mark == LIVE_NAMED) kept += live->mods[i].bytes;
    uint32_t evicted = 0;
    for (uint32_t i = 0; i < n && kept + need > target; ++i) {
        if (live->mods[i].mark != LIVE_NAMED) continue;
        live->mods[i].mark = LIVE_EVICTED;
        kept -= live->mods[i].bytes;
        ++evicted;
    }
    if (evicted) {
        for (WasmAotJumps *t = live->tables; t; t = t->owner_next) {
            int changed = 0;
            for (uint32_t i = 0; t->entries && i < ir_wasm_jump_cells(t->mask); ++i) {
                IrWasmJump *e = &t->entries[i];
                WasmAotLiveMod *m = e->function ? live_owner(sorted, n, e->function) : NULL;
                if (!m || m->mark != LIVE_EVICTED) continue;
                *e = (IrWasmJump){.pc = ir_wasm_jump_empty(i)};
                --t->count;
                changed = 1;
            }
#ifdef __wasm_atomics__
            for (uint32_t i = 0; t->mt_entries && i < ir_wasm_jump_cells(t->mt_mask); ++i) {
                IrWasmJump *e = &t->mt_entries[i];
                WasmAotLiveMod *m = e->function ? live_owner(sorted, n, e->function) : NULL;
                if (!m || m->mark != LIVE_EVICTED) continue;
                *e = (IrWasmJump){.pc = ir_wasm_jump_empty(i)};
            }
#endif
            // A new serial for the hotness of its blocks (wasm_aot_visit): an evicted block is
            // compiled again once it is hot again.
            if (changed) ++t->alloc_gen;
        }
    }
    // The cache of modules to install in other processes forgets them too.
    uint32_t kept_mods = 0;
    for (uint32_t k = 0; k < gc->count; ++k) {
        WasmAotLiveMod *m = live_owner(sorted, n, gc->mods[k].base);
        if (m && m->mark != LIVE_NAMED) {
            free(gc->mods[k].pcs);
            continue;
        }
        gc->mods[kept_mods++] = gc->mods[k];
    }
    if (kept_mods != gc->count) {
        memset(&gc->mods[kept_mods], 0, (gc->count - kept_mods) * sizeof gc->mods[0]);
        gc->count = kept_mods;
        gc->next_slot = 0;
    }
    free(sorted);
    uint32_t left = 0;
    for (uint32_t i = 0; i < n; ++i) {
        WasmAotLiveMod m = live->mods[i];
        if (m.mark == LIVE_NAMED) {
            live->mods[left++] = m;
            continue;
        }
        live->bytes -= m.bytes;
        if (m.mark == LIVE_EVICTED) ++live->evicted;
        else ++live->collected;
        if (live->released) live->released(m.base, m.count);
        free(m.pcs);
        wasm_aot_jit_free_import(m.base, m.count);
    }
    live->count = left;
    ++live->reclaims;
}

#ifdef __wasm_atomics__
static uint32_t entry_gen(const IrWasmJump *e) {
    return e->reserved & (uint32_t)WASM_JUMP_AHEAD ? 0 : e->reserved; // an image's: every worker's table has it
}

// The other workers' table of `j` as a new array of `entries`, what `min_ack` allows of it.
static void mirror_make(WasmAotGlobalCache *gc, WasmAotJumps *j, uint32_t min_ack) {
    IrWasmJump *made = entries_new(j->mask);
    if (!made) return;
    uint32_t ahead = 0;
    for (uint32_t i = 0; i < ir_wasm_jump_cells(j->mask); ++i) {
        const IrWasmJump *e = &j->entries[i];
        if (!e->function || entry_gen(e) > min_ack) continue;
        made[i] = *e;
        ahead += (e->reserved & (uint32_t)WASM_JUMP_AHEAD) != 0;
    }
    IrWasmJump *old = j->mt_entries;
    j->mt_mask = j->mask;
    atomic_store_explicit(&j->mt_entries, made, memory_order_release);
    jumps_retire(gc, old);
    j->mt_ahead = ahead;
    j->mt_stale = 0;
    // What it could not have yet comes as it is acknowledged.
    j->fresh_count = 0;
    for (uint32_t i = 0; i < ir_wasm_jump_cells(j->mask); ++i)
        if (j->entries[i].function && entry_gen(&j->entries[i]) > min_ack) jumps_fresh(j, &j->entries[i].pc, 1);
}

// The blocks of `j->fresh` that `min_ack` allows, into the array as it is read.
static void mirror_follow(WasmAotJumps *j, uint32_t min_ack) {
    uint32_t left = 0;
    for (uint32_t i = 0; i < j->fresh_count && !j->mt_stale; ++i) {
        const uint64_t pc = j->fresh[i];
        const IrWasmJump *e = ir_wasm_jump_find(j->entries, j->mask, pc);
        if (!e) continue;
        if (entry_gen(e) > min_ack) {
            j->fresh[left++] = pc;
            continue;
        }
        IrWasmJump *there = entries_of(j->mt_entries, j->mt_mask, pc);
        // The same block in another module: only its function is another. An image's stays: its
        // pc_delta goes with it, and it runs as well.
        if (there && !(there->reserved & (uint32_t)WASM_JUMP_AHEAD) && !e->pc_delta) {
            there->reserved = e->reserved;
            __atomic_store_n(&there->function, e->function, __ATOMIC_RELEASE);
        } else if (!there && !entries_name(j->mt_entries, j->mt_mask, *e)) j->mt_stale = 1;
    }
    j->fresh_count = left;
}

void wasm_aot_live_sync_mt(WasmAotGlobalCache *gc, uint32_t min_ack) {
    if (!gc || !min_ack) return;
    int again = 0;
    live_lock(gc);
    for (WasmAotJumps *t = gc->live.tables; t; t = t->owner_next) {
        if (!t->entries || !t->count) continue;
        if (!t->mt_entries) mirror_make(gc, t, min_ack); // nobody reads what was not there
        else if (t->fresh_count && !t->mt_stale) mirror_follow(t, min_ack);
        again |= t->mt_entries && (t->mt_stale || t->mt_mask != t->mask);
    }
    live_unlock(gc);
    if (!again) return;
    // Lock order: mt_quiesce -> live_lock (helpers take mt_live_active -> mm_read, and
    // munmap/mprotect take mm_write -> live_lock, so quiescing before live_lock prevents cycles).
    if (gc->live.mt_quiesce_begin) gc->live.mt_quiesce_begin();
    live_lock(gc);
    for (WasmAotJumps *t = gc->live.tables; t; t = t->owner_next)
        if (t->entries && t->count && t->mt_entries && (t->mt_stale || t->mt_mask != t->mask)) mirror_make(gc, t, min_ack);
    live_unlock(gc);
    if (gc->live.mt_quiesce_end) gc->live.mt_quiesce_end();
}
#endif

int wasm_aot_live_room(WasmAotGlobalCache *gc, uint64_t bytes) {
    bytes += WASM_AOT_LIVE_MODULE;
    live_lock(gc);
    int room = !gc->live.budget || gc->live.bytes + bytes <= gc->live.budget;
    if (!room) gc->live.wanted = bytes;
    live_unlock(gc);
    return room;
}

void wasm_aot_live_reclaim(WasmAotGlobalCache *gc) {
    const uint64_t bytes = gc->live.wanted;
    if (!bytes) return;
    gc->live.wanted = 0;
#ifdef __wasm_atomics__
    if (gc->live.mt_quiesce_begin) gc->live.mt_quiesce_begin();
#endif
    live_lock(gc);
    if (gc->live.budget && gc->live.bytes + bytes > gc->live.budget) live_reclaim(gc, bytes);
    live_unlock(gc);
#ifdef __wasm_atomics__
    if (gc->live.mt_quiesce_end) gc->live.mt_quiesce_end();
#endif
}

void wasm_aot_live_add(WasmAotGlobalCache *gc, uint32_t base, uint32_t functions, uint64_t bytes, uint64_t stamp,
                       const uint64_t *pcs) {
    WasmAotLiveCode *live = &gc->live;
    bytes += WASM_AOT_LIVE_MODULE;
    live_lock(gc);
    if (live->count == live->capacity) {
        uint32_t capacity = live->capacity ? 2 * live->capacity : 256;
        WasmAotLiveMod *mods = realloc(live->mods, capacity * sizeof *mods);
        if (!mods) {
            // Not let go of before the instance ends, as before this record existed.
            live_unlock(gc);
            return;
        }
        live->mods = mods;
        live->capacity = capacity;
    }
    WasmAotLiveMod *m = &live->mods[live->count++];
    *m = (WasmAotLiveMod){.base = base, .count = functions, .bytes = (uint32_t)bytes};
    if (stamp && pcs && (m->pcs = malloc(functions * sizeof *pcs))) {
        memcpy(m->pcs, pcs, functions * sizeof *pcs);
        m->stamp = stamp;
    }
    live->bytes += bytes;
    if (live->bytes > live->peak) live->peak = live->bytes;
    ++live->made;
    live_unlock(gc);
}

void wasm_aot_ctx_prepare(IrWasmContext *ctx, const WasmSpace *space, uint32_t page_gen) {
    memset(ctx, 0, sizeof *ctx); // no run of pages is known
    ctx->window = (uint32_t)(uintptr_t)&space->paged.view;
    ctx->page_gen = page_gen;
    ctx->moves = (uint32_t)(uintptr_t)&space->paged.moves; // its low half
    ctx->moves_seen = (uint32_t)atomic_load_explicit(&space->paged.moves, memory_order_acquire);
}

uint32_t wasm_aot_access_common(IrWasmContext *wasm, const WasmSpace *space, uint64_t address, uint32_t size) {
    // The window's tables refuse a page still to come from a snapshot (GUEST_WINDOW_PAGE_LAZY), and a
    // run or an extent ends before one: only an access that they refuse has anything to wait for, and
    // what lies around it is asked for by the accesses that go there.
    if (size & IR_WASM_ACCESS_EXTENT) return ir_wasm_extent(wasm, address, size);
    uint32_t (*look)(IrWasmContext *, uint64_t, uint32_t) = size & IR_WASM_ACCESS_SPAN ? ir_wasm_span : ir_wasm_run;
    uint32_t host = look(wasm, address, size);
    if (!host && space && snapshot_lazy_active(space->memory.lazy)) {
        size_t bytes = size & (((uint32_t)1 << IR_WASM_ACCESS_SPAN_SHIFT) - 1);
        if (guest_memory_ready(&space->memory, address, bytes) < 0) return 0;
        host = look(wasm, address, size);
    }
    return host;
}

static int read_code_u64(void *ctx, const WasmAotLiftOps *ops, uint64_t pc, uint64_t *out) {
    unsigned char buf[8] = {0};
    size_t got = ops->fetch(ctx, pc, buf, sizeof buf);
    if (got < 4) return -1;
    uint64_t v = 0;
    memcpy(&v, buf, sizeof v);
    *out = v;
    return 0;
}

static uint64_t hash_mod_code(void *ctx, const WasmAotLiftOps *ops, const uint64_t *pcs, uint32_t nblocks,
                              uint64_t *first_bytes_out, int *all_ro_out) {
    uint64_t h = UINT64_C(14695981039346656037);
    *all_ro_out = 1;
    for (uint32_t i = 0; i < nblocks; ++i) {
        uint64_t pc = pcs[i];
        if (ops->writable(ctx, pc & ~ops->pc_tags, 4)) {
            *all_ro_out = 0;
            return 0;
        }
        uint64_t w = 0;
        if (read_code_u64(ctx, ops, pc, &w) != 0) {
            *all_ro_out = 0;
            return 0;
        }
        if (i == 0 && first_bytes_out) *first_bytes_out = w;
        h ^= pc;
        h *= UINT64_C(1099511628211);
        h ^= w;
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static int cached_mod_matches(const WasmAotCachedMod *m, void *ctx, const WasmAotLiftOps *ops) {
    if (!m->pcs || !m->nblocks || m->mode != ops->mode) return 0;
    if (ops->writable(ctx, m->first_pc, 4)) return 0;
    uint64_t first = 0;
    if (read_code_u64(ctx, ops, m->first_pc, &first) != 0 || first != m->first_bytes) return 0;
    int all_ro = 0;
    uint64_t h = hash_mod_code(ctx, ops, m->pcs, m->nblocks, NULL, &all_ro);
    return all_ro && h == m->full_hash;
}

// Under live_lock(jumps->owner), as jumps_put.
static void cached_mod_install(const WasmAotCachedMod *m, WasmAotJumps *jumps) {
    for (uint32_t i = 0; i < m->nblocks; ++i) jumps_put(jumps, m->pcs[i], m->base + i, m->mt_gen, 0);
}

// Within the reading the module's code was read in: the module, for other processes to install.
static void wasm_aot_global_record(WasmAotGlobalCache *gc, void *ctx, const WasmAotLiftOps *ops, const IrBlock *blocks,
                                   size_t nblocks, uint32_t base, uint8_t is_super) {
    if (!gc || !ops->fetch || nblocks == 0 || base == 0) return;
    uint64_t *pcs = malloc(nblocks * sizeof(*pcs));
    if (!pcs) return;
    for (size_t i = 0; i < nblocks; ++i) pcs[i] = blocks[i].pc;
    uint64_t first_bytes = 0;
    int all_ro = 0;
    uint64_t full_hash = hash_mod_code(ctx, ops, pcs, (uint32_t)nblocks, &first_bytes, &all_ro);
    if (!all_ro) {
        free(pcs);
        return;
    }
    live_lock(gc);
    uint32_t slot;
    if (gc->count < WASM_AOT_GLOBAL_MAX_MODS) {
        slot = gc->count++;
    } else {
        // Evict the oldest non-super module if possible, else ring-buffer next_slot.
        slot = gc->next_slot;
        for (uint32_t k = 0; k < WASM_AOT_GLOBAL_MAX_MODS; ++k) {
            uint32_t idx = (gc->next_slot + k) % WASM_AOT_GLOBAL_MAX_MODS;
            if (!gc->mods[idx].is_super) {
                slot = idx;
                break;
            }
        }
        gc->next_slot = (slot + 1u) % WASM_AOT_GLOBAL_MAX_MODS;
        free(gc->mods[slot].pcs);
    }
    uint32_t mod_gen = 0;
#ifdef __wasm_atomics__
    mod_gen = atomic_load_explicit(&gc->live.mt_gen, memory_order_acquire);
#endif
    gc->mods[slot] = (WasmAotCachedMod){
        .pcs = pcs,
        .base = base,
        .nblocks = (uint32_t)nblocks,
        .first_pc = pcs[0],
        .first_bytes = first_bytes,
        .full_hash = full_hash,
        .mt_gen = mod_gen,
        .mode = ops->mode,
        .is_super = is_super,
    };
    live_unlock(gc);
}

void wasm_aot_global_destroy(WasmAotGlobalCache *gc) {
    if (!gc) return;
    for (uint32_t i = 0; i < gc->count; ++i) free(gc->mods[i].pcs);
    for (uint32_t i = 0; i < gc->live.count; ++i) free(gc->live.mods[i].pcs);
    free(gc->live.mods);
#ifdef __wasm_atomics__
    retired_free(&gc->live);
    kernel_mutex_destroy(&gc->live.lock);
#endif
    memset(gc, 0, sizeof *gc);
}

void wasm_aot_global_preload(WasmAotGlobalCache *gc, WasmAotJumps *jumps, void *ctx, const WasmAotLiftOps *ops) {
    if (!gc || !ops->fetch || gc->count == 0) return;
    // An execve on another thread: no module goes while this installs its slots.
    live_lock(gc);
    // Install non-super modules first, then super-modules last so consolidated modules win.
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t i = 0; i < gc->count; ++i) {
            const WasmAotCachedMod *m = &gc->mods[i];
            if ((int)m->is_super != pass) continue;
            if (cached_mod_matches(m, ctx, ops)) cached_mod_install(m, jumps);
        }
    }
    live_unlock(gc);
}

// Within a reading (wasm_aot_reading_begin) of the process's code: a module another process made
// of the same code, put in at once.
static int wasm_aot_global_lookup_and_install(const WasmAotGlobalCache *gc, WasmAotJumps *jumps, void *ctx,
                                              const WasmAotLiftOps *ops, uint64_t seed_pc) {
    if (!gc || !ops->fetch || gc->count == 0) return 0;
    // Prefer super-modules first, then regular modules (newest to oldest).
    for (int pass = 1; pass >= 0; --pass) {
        for (uint32_t k = gc->count; k > 0; --k) {
            const WasmAotCachedMod *m = &gc->mods[k - 1u];
            if ((int)m->is_super != pass || !m->pcs || m->mode != ops->mode) continue;
            int has_seed = 0;
            for (uint32_t i = 0; i < m->nblocks; ++i) {
                if (m->pcs[i] == seed_pc) {
                    has_seed = 1;
                    break;
                }
            }
            if (!has_seed) continue;
            // Matched without the live code's lock, which helper workers take in system calls
            // (munmap, fork): gc->mods changes only on this worker (0, where the live code is made
            // and reclaimed), and hashing guest code is long. Within the reading no mmap, munmap
            // or mprotect comes between the match and the install.
            if (cached_mod_matches(m, ctx, ops))
                return wasm_aot_jumps_install(jumps, m->pcs, m->nblocks, m->base, NULL);
        }
    }
    return 0;
}

// Within the reading their code was read in: a module just made of `blocks` (block i at function
// base + i). 1 when put in.
static int install_blocks(WasmAotJumps *jumps, const IrBlock *blocks, size_t nblocks, uint32_t base) {
    uint64_t *pcs = malloc(nblocks * sizeof *pcs);
    if (!pcs) return 0;
    for (size_t i = 0; i < nblocks; ++i) pcs[i] = blocks[i].pc;
    int installed = wasm_aot_jumps_install(jumps, pcs, (uint32_t)nblocks, base, NULL);
    free(pcs);
    return installed;
}

// The code of a module that is being made: what each of its blocks was lifted from, and the stamp of
// those the guest may write the code of (WasmAotLiveMod.stamp; 0: there are to be none).
typedef struct ModuleCode {
    IrCodeCopy copy;
    const WasmAotLiveCode *live;
    uint64_t stamp;
} ModuleCode;

static int read_only(void *ctx, const WasmAotLiftOps *ops, const IrBlock *b) {
    for (uint32_t r = 0; r < b->nranges; ++r)
        if (ops->writable(ctx, b->ranges[r].pc, b->ranges[r].len)) return 0;
    return !b->full || read_only(ctx, ops, b->full);
}

static int copied_code(void *ctx, uint64_t pc, unsigned char *out, size_t len) {
    return ir_code_fetch(ctx, pc, out, len) == len ? 0 : -1;
}

// The block at `pc` for a module: 0, 1 when it is guarded, or -1: none is to be made of it.
static int lift_block(ModuleCode *code, void *ctx, const WasmAotLiftOps *ops, IrBlock *b, uint64_t pc, const IrCuts *cuts) {
    char why[128];
    ir_code_copy_start(&code->copy, ctx, ops->read_code, ops->writable);
    if (ops->lift(&code->copy, b, pc, cuts) < 0) return -1;
    int guarded = !read_only(ctx, ops, b);
    if (guarded) {
        if (!code->stamp || code->live->changes[changes_slot(pc)] >= WASM_AOT_CHANGES_MOST ||
            ir_guard_code(b, ops->pc_tags, copied_code, &code->copy, code->stamp))
            return -1;
    }
    return ir_check(b, why, sizeof why) ? -1 : guarded;
}

// Lifts a module's blocks again, cut where more than one of them ran through the same code
// (ir_region_cuts), and the blocks that start there with them. *blocks and *ptrs are replaced; as
// they were when any of it cannot be done.
static void cut_blocks(ModuleCode *code, void *ctx, const WasmAotLiftOps *ops, IrBlock **blocks, const IrBlock ***ptrs, size_t *nblocks) {
    IrCuts cuts;
    size_t made = 0;
    if (*nblocks < 2 || ir_region_cuts(&cuts, *ptrs, *nblocks)) return;
    IrBlock *cut = cuts.count <= IR_WASM_MODULE_BLOCKS ? calloc(cuts.count, sizeof *cut) : NULL;
    const IrBlock **cut_ptrs = malloc(cuts.count * sizeof *cut_ptrs);
    int ok = cut && cut_ptrs;
    for (size_t i = 0; ok && i < cuts.count; ++i) {
        IrBlock *b = &cut[made];
        ir_block_init(b, ops->guest);
        if (lift_block(code, ctx, ops, b, cuts.pc[i], &cuts) < 0) {
            ir_block_destroy(b);
            continue; // a jump there leaves the module, as to any address outside
        }
        cut_ptrs[made++] = b;
    }
    ir_region_cuts_destroy(&cuts);
    if (!ok || made < *nblocks) {
        for (size_t i = 0; i < made; ++i) ir_block_destroy(&cut[i]);
        free(cut), free(cut_ptrs);
        return;
    }
    for (size_t i = 0; i < *nblocks; ++i) ir_block_destroy(&(*blocks)[i]);
    free(*blocks), free(*ptrs);
    *blocks = cut, *ptrs = cut_ptrs, *nblocks = made;
}

// `stamp`: of a module with guarded blocks, else 0.
static uint32_t publish_live(WasmAotGlobalCache *gc, void *ctx, const IrBlock *blocks, uint32_t count,
                             const unsigned char *bytes, uint32_t size, uint64_t stamp) {
    if (gc && !wasm_aot_live_room(gc, size)) return 0; // asked for again when it has run more
    uint64_t *pcs = stamp ? malloc(count * sizeof *pcs) : NULL;
    for (uint32_t i = 0; pcs && i < count; ++i) pcs[i] = blocks[i].pc;
    if (gc && !stamp) { // no receipt is made of code that changes
        gc->emitter = ctx;
        gc->emitting = blocks;
        gc->emitting_count = count;
    }
    uint32_t base = wasm_aot_jit_import(bytes, size, count);
    if (gc) {
        gc->emitter = NULL;
        gc->emitting = NULL;
        gc->emitting_count = 0;
        if (base) wasm_aot_live_add(gc, base, count, size, stamp, pcs);
    }
    free(pcs);
    return base;
}

// Whether functions `a` and `b` are of two modules of the live JIT.
static int live_apart(WasmAotGlobalCache *gc, uint32_t a, uint32_t b) {
    const WasmAotLiveCode *live = &gc->live;
    uint32_t of_a = UINT32_MAX, of_b = UINT32_MAX;
    live_lock(gc);
    for (uint32_t i = live->count; i-- && (of_a == UINT32_MAX || of_b == UINT32_MAX);) {
        if (a - live->mods[i].base < live->mods[i].count) of_a = i;
        if (b - live->mods[i].base < live->mods[i].count) of_b = i;
    }
    live_unlock(gc);
    return of_a != of_b && of_a != UINT32_MAX && of_b != UINT32_MAX;
}

int wasm_aot_crossed(WasmAotLiveState *st, WasmAotGlobalCache *gcache, const WasmAotJumps *jumps,
                     uint32_t function, uint64_t pc, int32_t fuel) {
    const uint32_t next = wasm_aot_jumps_lookup(jumps, pc);
    if (gcache) ++gcache->live.bursts;
    if (!next || wasm_aot_jumps_live(jumps) > WASM_AOT_SUPER_MAX_BLOCKS) return 0;
    if (fuel > 0) return ++st->cross_exits >= (st->cross_stride ? st->cross_stride : WASM_AOT_CROSS_TRIGGER);
    // Nothing has been made since they were put together: they are together.
    if (st->modules == st->super_mods || !gcache || !live_apart(gcache, function, next)) return 0;
    ++gcache->live.apart;
    uint32_t doublings = st->supers < WASM_AOT_JOIN_DOUBLINGS ? st->supers : WASM_AOT_JOIN_DOUBLINGS;
    return ++st->apart >= (uint32_t)WASM_AOT_JOIN_BURSTS << doublings;
}

void wasm_aot_live_consolidate(WasmAotJumps *jumps, WasmAotLiveState *st, WasmAotGlobalCache *gcache, void *ctx,
                               const WasmAotLiftOps *ops, uint64_t *total_modules) {
    // Always advance backoff and reset counters even if consolidation is skipped or fails,
    // preventing repeated recompilation storms on large dynamic binaries.
    st->super_mods = st->modules;
    st->cross_exits = 0;
    st->apart = 0;
    ++st->supers;
    uint32_t next_s = st->super_stride ? st->super_stride * 2u : WASM_AOT_SUPER_TRIGGER * 2u;
    st->super_stride = next_s > 128u ? 128u : next_s;
    uint32_t next_c = st->cross_stride ? st->cross_stride * 2u : WASM_AOT_CROSS_TRIGGER * 2u;
    st->cross_stride = next_c > 8192u ? 8192u : next_c;
    if (!jumps->entries || wasm_aot_jumps_live(jumps) < 2 || wasm_aot_jumps_live(jumps) > WASM_AOT_SUPER_MAX_BLOCKS)
        return;
    size_t cap = wasm_aot_jumps_live(jumps);
    WasmAotReading reading;
    if (wasm_aot_reading_begin(&reading, jumps, ops->process ? ops->process(ctx) : NULL, NULL)) return;
    IrBlock *blocks = calloc(cap, sizeof(*blocks));
    const IrBlock **ptrs = calloc(cap, sizeof(*ptrs));
    // Of code that does not change only (no stamp): a module this large is not made again for each change.
    ModuleCode *code = calloc(1, sizeof *code);
    if (!blocks || !ptrs || !code) {
        free(code);
        free(blocks);
        free(ptrs);
        wasm_aot_reading_end(&reading);
        return;
    }
    size_t nblocks = 0;
    for (uint32_t i = 0; i <= jumps->mask && nblocks < cap; ++i) {
        if (!jumps->entries[i].function || (jumps->entries[i].reserved & (uint32_t)WASM_JUMP_AHEAD)) continue;
        uint64_t pc = jumps->entries[i].pc;
        if (ops->writable(ctx, pc & ~ops->pc_tags, 4)) continue;
        IrBlock *b = &blocks[nblocks];
        ir_block_init(b, ops->guest);
        if (lift_block(code, ctx, ops, b, pc, NULL) < 0) {
            ir_block_destroy(b);
            continue;
        }
        ptrs[nblocks++] = b;
    }
    cut_blocks(code, ctx, ops, &blocks, &ptrs, &nblocks);
    free(code);
    for (size_t i = 0; i < nblocks; ++i) ir_optimize(&blocks[i]);
    if (nblocks >= 2) {
        unsigned char *wasm_bytes = NULL;
        size_t wasm_size = 0;
        const char *why = NULL;
        if (ir_wasm_module_flags(ptrs, nblocks, gcache ? gcache->wasm_flags : 0, &wasm_bytes, &wasm_size, &why) == 0 &&
            wasm_bytes && wasm_size > 0) {
            uint32_t base = publish_live(gcache, ctx, blocks, (uint32_t)nblocks, wasm_bytes, (uint32_t)wasm_size, 0);
            free(wasm_bytes);
            if (base != 0 && install_blocks(jumps, blocks, nblocks, base)) {
                wasm_aot_global_record(gcache, ctx, ops, blocks, nblocks, base, 1);
                if (total_modules) ++(*total_modules);
            }
        } else {
            free(wasm_bytes);
        }
    }
    wasm_aot_reading_end(&reading);
    for (size_t i = 0; i < nblocks; ++i) ir_block_destroy(&blocks[i]);
    free(ptrs);
    free(blocks);
}

static void queue_successor(uint64_t *queue, size_t *tail, const WasmAotLiveState *st, const WasmAotHitTable *hits,
                            uint64_t serial, uint64_t seed, uint64_t pc, uint64_t target, int awaited) {
    if (*tail == WASM_AOT_BFS_MAX || !target || target - seed + (16u << 20) >= (32u << 20)) return;
    if (!wasm_aot_follow(st, hits, serial, pc, target, awaited)) return;
    queue[(*tail)++] = target;
}

void wasm_aot_live_compile_hot(WasmAotJumps *jumps, WasmAotLiveState *st, WasmAotGlobalCache *gcache, void *ctx,
                               const WasmAotLiftOps *ops, WasmAotHitTable *hits, uint64_t serial,
                               uint64_t seed_pc, int force, int awaited, uint64_t *total_modules,
                               uint64_t *total_compiled) {
    if ((seed_pc & ~ops->pc_tags & ops->align_mask) != 0) return;
    // Read, made and put in with what the address space maps held as it is (section 10.14).
    WasmAotReading reading;
    if (wasm_aot_reading_begin(&reading, jumps, ops->process ? ops->process(ctx) : NULL, NULL)) return;
    const uint32_t shift = (uint32_t)__builtin_popcount(ops->align_mask); // as wasm_aot_visit is given it
    if (wasm_aot_global_lookup_and_install(gcache, jumps, ctx, ops, seed_pc)) {
        wasm_aot_reading_end(&reading);
        wasm_aot_hit_done(hits, serial, seed_pc, shift);
        return;
    }
    uint64_t queue[WASM_AOT_BFS_MAX];
    uint32_t limit = wasm_aot_batch_limit(st);
    IrBlock *blocks = calloc(limit, sizeof(*blocks));
    const IrBlock **ptrs = calloc(limit, sizeof(*ptrs));
    ModuleCode *code = calloc(1, sizeof *code);
    if (!blocks || !ptrs || !code) {
        free(code);
        free(blocks);
        free(ptrs);
        wasm_aot_reading_end(&reading);
        return;
    }
    if (gcache) code->live = &gcache->live, code->stamp = ++gcache->live.stamps;
    int guarded = 0;
    size_t qhead = 0, qtail = 0, nblocks = 0;
    queue[qtail++] = seed_pc;
    // Seed the queue before adding speculative successors so the cap cannot drop a pending seed.
    int flushing_batch = force || (st->pending_count + 1u >= WASM_AOT_BATCH_SEEDS);
    if (flushing_batch) {
        for (uint32_t i = 0; i < st->pending_count && qtail < WASM_AOT_BFS_MAX; ++i) {
            if (st->pending_pcs[i] != seed_pc) queue[qtail++] = st->pending_pcs[i];
        }
    }

    while (qhead < qtail && nblocks < limit) {
        uint64_t pc = queue[qhead++];
        if ((pc & ~ops->pc_tags & ops->align_mask) != 0) continue;
        if (wasm_aot_jumps_lookup(jumps, pc) != 0) continue;
        int dup = 0;
        for (size_t i = 0; i < nblocks; ++i)
            if (blocks[i].pc == pc) {
                dup = 1;
                break;
            }
        if (dup) continue;

        IrBlock *b = &blocks[nblocks];
        ir_block_init(b, ops->guest);
        int made = lift_block(code, ctx, ops, b, pc, NULL);
        if (made < 0) {
            ir_block_destroy(b);
            continue;
        }
        guarded |= made;
        ptrs[nblocks++] = b;

        for (uint32_t oi = 0; oi < b->nops && qtail < WASM_AOT_BFS_MAX; ++oi) {
            if (b->ops[oi].op == IR_EXIT_IF && b->ops[oi].aux == IR_TRAP_NONE)
                queue_successor(queue, &qtail, st, hits, serial, seed_pc, pc, b->ops[oi].imm, awaited);
        }
        if (b->term.kind == IR_TERM_JUMP || b->term.kind == IR_TERM_BRANCH)
            queue_successor(queue, &qtail, st, hits, serial, seed_pc, pc, b->term.pc, awaited);
        if (b->term.kind == IR_TERM_BRANCH)
            queue_successor(queue, &qtail, st, hits, serial, seed_pc, pc, b->term.pc_false, awaited);
    }

    if (nblocks > 0 && !flushing_batch && nblocks < WASM_AOT_BATCH_MIN_BLOCKS) {
        // Defer tiny fragment: queue seed_pc and compile together once the batch fills (or the flush score is reached).
        int already = 0;
        for (uint32_t i = 0; i < st->pending_count; ++i)
            if (st->pending_pcs[i] == seed_pc) {
                already = 1;
                break;
            }
        if (!already && st->pending_count < WASM_AOT_BATCH_SEEDS) st->pending_pcs[st->pending_count++] = seed_pc;
        wasm_aot_reading_end(&reading);
        for (size_t i = 0; i < nblocks; ++i) ir_block_destroy(&blocks[i]);
        free(blocks);
        free(ptrs);
        free(code);
        return;
    }

    if (flushing_batch) st->pending_count = 0;

    int consolidate = 0;
    if (nblocks > 0) {
        // The lift already optimized the block for interpretation. Only
        // refine the copies that actually reach the Wasm encoder.
        if (limit != WASM_AOT_BFS_LARGE) cut_blocks(code, ctx, ops, &blocks, &ptrs, &nblocks);
        for (size_t i = 0; i < nblocks; ++i) ir_optimize(&blocks[i]);
        unsigned char *wasm_bytes = NULL;
        size_t wasm_size = 0;
        const char *why = NULL;
        // Late batches combine unrelated seeds. Most transfers use public
        // entries, so avoid a second function and private ABI per block.
        uint32_t flags = gcache ? gcache->wasm_flags : 0;
        if (limit == WASM_AOT_BFS_LARGE) flags |= IR_WASM_F_COMPACT;
        IrWasmPaths *paths = gcache && gcache->paths.edges ? &gcache->paths : NULL;
        if (ir_wasm_module_paths(ptrs, nblocks, flags, paths, &wasm_bytes, &wasm_size, &why) == 0 &&
            wasm_bytes && wasm_size > 0) {
            uint32_t base = publish_live(gcache, ctx, blocks, (uint32_t)nblocks, wasm_bytes, (uint32_t)wasm_size,
                                         guarded ? code->stamp : 0);
            free(wasm_bytes);
            if (base != 0 && install_blocks(jumps, blocks, nblocks, base)) {
                if (!guarded) wasm_aot_global_record(gcache, ctx, ops, blocks, nblocks, base, 0);
                for (size_t i = 0; i < nblocks; ++i) wasm_aot_hit_done(hits, serial, blocks[i].pc, shift);
                ++st->modules;
                st->compiled_blocks += nblocks;
                if (awaited) st->awaited_blocks += nblocks; // after compiled_blocks: never more than it
                if (total_modules) ++(*total_modules);
                if (total_compiled) *total_compiled += nblocks;
                consolidate = 1;
            }
        } else {
            free(wasm_bytes);
        }
    }
    wasm_aot_reading_end(&reading);

    free(code);
    for (size_t i = 0; i < nblocks; ++i) ir_block_destroy(&blocks[i]);
    free(blocks);
    free(ptrs);
    uint32_t stride = st->super_stride ? st->super_stride : WASM_AOT_SUPER_TRIGGER;
    if (consolidate && st->modules - st->super_mods >= stride && wasm_aot_jumps_live(jumps) <= WASM_AOT_SUPER_MAX_BLOCKS)
        wasm_aot_live_consolidate(jumps, st, gcache, ctx, ops, total_modules);
}

#ifndef ELF_RUNTIME_ENGINE_SHADOW_WATCH_H
#define ELF_RUNTIME_ENGINE_SHADOW_WATCH_H

// Write watches on guest code, the part both shadow engines share (refactor/05-engine.md, "x86 与
// aarch64 共用骨架"; refactor/perf-shadow.md, "JIT"). An engine translates code of a page the guest
// can write only while the page is read-only on the host (watched); a write to it faults, and this
// module decides what the write does to the translations:
//
// - Replay. The faulting store, decoded by the guest architecture (arch/guest_store.h), is done
//   through a second writable view of the same memory (ShadowWatchOps.write_through) and only the
//   translations of the bytes it wrote are dropped. The page stays read-only: no protection change,
//   no TLB shootdown on the other threads, and the next write is seen as well. Every write to the
//   page faults, though, so a page written in a burst (a JIT emitting a function) takes the other
//   way: more than SHADOW_WATCH_BURST faults on one page in a row, each within
//   SHADOW_WATCH_BURST_GAP_NS of the one before and with no translation from the page between
//   them, and the page goes the other way for SHADOW_WATCH_HOLD_NS.
// - Release. The page is made writable again (released) and the store runs again natively. What
//   was translated from the page is dropped, as later writes are no longer seen; the next
//   translation from it watches it again. An architecture whose guests say which code they changed
//   (ShadowWatchOps.verify: AArch64's IC IVAU, which the architecture requires before new code
//   runs) keeps the translations instead: its own signal drops what changed, and when the page is
//   watched again the engine checks what it kept against the bytes (verify), the backstop for a
//   guest that changed code without saying so.
//
// Every store a decoder does not take, a store across two pages, a host without a second view and a
// page in its hold take the release. Both are correct for any interleaving of threads: the replay
// happens under the engine's lock, as translation does, and a write that faulted on a page the
// engine released meanwhile is retried (the page's record stays, released, until the guest's
// mapping of it changes).
//
// Shared code (a dual-mapped JIT: one object mapped writable at one address and executable at
// another). Code translated from a shared mapping of an object (GuestRegion.object) is recorded by
// the object page it came from; the pages of the writable shared mappings of the same object page
// are watched as its aliases, and a write to one drops only the translations of that object page
// (by replay, only of the bytes written). A change of guest memory drops the shared code of the
// objects it touches, and all of it when it maps something new, whose object the change does not
// say. Memory whose mappings name no object falls back to watching every writable shared mapping
// and dropping all shared code on a write to any of them.
//
// Nothing here is called on the fast path: translation, faults and changes of guest memory only.
// The engine owns its ShadowWatch and calls every function with its own lock held.

#include "../../arch/guest_store.h"
#include "../../core/guest.h"

#include <stddef.h>
#include <stdint.h>

// The adaptive choice between replay and release (above). One page's writes count as a burst
// when more than SHADOW_WATCH_BURST of them fault in a row, each within SHADOW_WATCH_BURST_GAP_NS
// of the one before, with no translation from the page in between (which a patch of code about to
// run always has, and code being emitted has not).
enum {
    SHADOW_WATCH_BURST = 8,
    SHADOW_WATCH_BUCKETS = 1u << 12,
};
#define SHADOW_WATCH_BURST_GAP_NS ((int64_t)200 * 1000)
#define SHADOW_WATCH_HOLD_NS ((int64_t)100 * 1000 * 1000)

typedef struct {
    // Makes [address, address + size), whole watched pages of guest memory, read-only (writable 0)
    // or writable again. 0, or -1 when the host could not. `shared`: the pages are of a shared
    // mapping (some hosts protect those another way).
    int (*protect)(void *engine, uint64_t address, size_t size, int writable, int shared);
    // Writes `size` bytes at guest address `address`, within one watched page, through another
    // view of the same memory that is writable while the page is read-only, as one access when the
    // size is 1, 2, 4 or 8 and the address aligned to it. 0, or -1 when it could not (the write
    // then takes the release). Optional: without it, every write takes the release.
    int (*write_through)(void *engine, uint64_t address, const void *bytes, size_t size);
    // Drops the translations of the guest code in [start, start + size): the code only, not its
    // watches.
    void (*drop_code)(void *engine, uint64_t start, uint64_t size);
    // Optional (see above): the guest says which code it changed. The engine checks what it kept
    // of [start, start + size), a page watched again, against the guest's bytes, and drops what
    // differs.
    void (*verify)(void *engine, uint64_t start, uint64_t size);
    // The guest's monotonic clock, in nanoseconds.
    int64_t (*now_ns)(void);
} ShadowWatchOps;

typedef struct {
    uint64_t faults;        // writes that faulted on a watched page (both ways)
    uint64_t replays;       // of those, replayed
    uint64_t releases;      // of those, released (the page made writable again)
    uint64_t bursts;        // pages that a burst sent to the release for SHADOW_WATCH_HOLD_NS
    uint64_t protections;   // protection changes asked of the host
    uint64_t alias_faults;  // writes through a writable view of shared code
    uint64_t shared_drops;  // drops of all shared code (memory without objects, or a new mapping)
    uint64_t object_drops;  // drops of one object's shared code
} ShadowWatchStats;

typedef struct ShadowWatchPage ShadowWatchPage;
typedef struct ShadowSharedPage ShadowSharedPage;

typedef struct {
    const ShadowWatchOps *ops;
    void *engine;              // the first argument of every op
    const GuestMemory *memory; // read under the engine's lock, which the memory's changes hold
    uint64_t page_size;        // the host's protection granule
    // Pages the engine watches, protected or released.
    ShadowWatchPage *pages[SHADOW_WATCH_BUCKETS];
    size_t page_count;
    // Shared code by object page, and how many records there are.
    ShadowSharedPage *shared[SHADOW_WATCH_BUCKETS];
    size_t shared_count;
    // Shared code of memory whose mappings name no object: every writable shared mapping is
    // protected (a copy of the list as it was then, to retry writes that faulted meanwhile).
    GuestRegion *anonymous_shared;
    size_t anonymous_shared_count;
    int anonymous_armed;
    // Host threads in a host write scope (shadow_watch_host_enter): nothing is protected.
    size_t host_writers;
    // Whether there are records at all (shadow_watch_idle), set with the engine's lock held.
    int busy;
    ShadowWatchStats stats;
} ShadowWatch;

// What a write fault was (shadow_watch_fault).
typedef enum {
    SHADOW_WATCH_GUEST,    // not a watch's: the guest's own fault
    SHADOW_WATCH_RETRY,    // the page is writable again: run the store again
    SHADOW_WATCH_REPLAYED, // the store is done: go on after it (ArchStore.length, .writeback)
} ShadowWatchResult;

void shadow_watch_init(ShadowWatch *w, const ShadowWatchOps *ops, void *engine, const GuestMemory *memory,
                       uint64_t page_size);

// Before code is read from `page` (page-aligned) to be translated: watches it. 1 when it is
// watched now and was not, 0 when it was already, -1 when it cannot be (no memory, or the host
// could not protect it) and the translation must not be kept. Also ends a burst of the page's
// writes: its code is about to run.
int shadow_watch_arm(ShadowWatch *w, uint64_t page);
// The engine stops watching `page` (it read it for nothing): writable again, and a write that
// faulted on it meanwhile is retried. 0, or -1 when the host could not make it writable.
int shadow_watch_release(ShadowWatch *w, uint64_t page);
// Whether the engine watches `page` now: 1 protected, 2 released (a write that faults on it is
// retried), 0 neither.
int shadow_watch_page_state(const ShadowWatch *w, uint64_t page);
// Whether there is nothing to do for a change of guest memory (shadow_watch_changed): no page
// recorded and no shared code. Without the engine's lock, for a host that calls the engine on every
// change: records are only added under the engine's lock by translation, which the change excludes
// (it holds the guest memory's lock for writing, translation for reading), or by a fault on a page
// recorded already.
static inline int shadow_watch_idle(const ShadowWatch *w) { return !__atomic_load_n(&w->busy, __ATOMIC_ACQUIRE); }

// Code at `address`, in a shared mapping, is about to be translated: watches the writable views of
// the object page it comes from. 0, or -1 when they cannot be watched (the translation must not be
// kept).
int shadow_watch_arm_shared(ShadowWatch *w, uint64_t address);

// A write to guest address `address` faulted with the page read-only. `store` is the faulting store
// decoded, or NULL. See ShadowWatchResult.
ShadowWatchResult shadow_watch_fault(ShadowWatch *w, uint64_t address, const ArchStore *store);

// Guest memory [start, start + size) is about to change (ExecHooks.invalidate, with the region list
// as it is before the change): the watches there end (made writable again when `restore`, else the
// change sets the pages' protection), and shared code the change may make writable through another
// view is dropped. The engine drops its own translations of the range itself, before this: a page
// is never writable while code translated from it can still be found.
void shadow_watch_changed(ShadowWatch *w, uint64_t start, uint64_t size, int restore);
// Every watch ends without a protection change (a new program, or a fork child that starts over),
// and all shared code is forgotten. Frees what the watches hold.
void shadow_watch_reset(ShadowWatch *w);
// In a fork child whose private memory has the guest's own protection again: the pages of shared
// mappings, which the fork kept as they were, are made writable again, and every watch ends
// (shadow_watch_reset).
void shadow_watch_forked(ShadowWatch *w);
// Every protected page is made writable again (released), its code dropped: a host thread writes
// guest memory itself, as in a host write scope.
void shadow_watch_release_all(ShadowWatch *w);
// Host write scopes (core/task/exec_hooks.h): while one is open nothing is protected; entering one
// releases every page.
void shadow_watch_host_enter(ShadowWatch *w);
void shadow_watch_host_leave(ShadowWatch *w);

#endif

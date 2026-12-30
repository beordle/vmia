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
//   translation from it watches it again.
//
// Trust. An architecture whose guests must say which code they changed before it runs (AArch64:
// the engine reports CTR_EL0 with DIC and IDC clear, so that new code needs DC CVAU and IC IVAU,
// and a DSB to complete them) sets ShadowWatchOps.verify and tells the module what its guests said
// (shadow_watch_synced, once per batch of IC IVAU). The code they name is dropped wherever it is.
// A page is trusted once SHADOW_WATCH_TRUST times every write it took (each one seen, by its fault)
// was then named by the guest: the page is made writable for good, and its code dropped by the
// guest's word alone, with no fault. Each time the guest names code of a trusted page, at most
// every SHADOW_WATCH_AUDIT_NS, the engine checks the code it keeps from the page against its bytes
// (verify, the backstop): code changed without a word ends the trust, the page's code goes, it is
// watched again and never trusted again while its record lives. A guest that does not say what it
// changed is no worse off: its pages are never trusted, and stay watched.
//
// Checked pages (hot). A page of code and data mixed (a JIT's code next to the data it writes all
// the time: its counters, its literal pools, its patched call sites) keeps faulting, and each
// release costs two protection changes and all of the page's code. An architecture whose
// translations can check their own bytes (x86: each block compares the guest bytes it was made
// from before it runs, and leaves for the engine when they changed) sets ShadowWatchOps.check: a
// page released SHADOW_WATCH_HOT times is checked from then on, writable for good. Code translated
// from it later checks its bytes (shadow_watch_arm returns SHADOW_WATCH_CHECK), and its writes
// never fault again. The count is of releases, not of faults: the check costs every entry of the
// page's code, which pays only where the page would otherwise lose its code again and again (a
// JIT's pages fault often while it fills them, then rarely: HotSpot ran 30-80% slower in its
// steady state with pages checked after 10 faults). Not for pages of shared mappings or their
// views, whose code is watched by object page through every view (below), and not with
// ShadowWatchOps.verify: there trust (above) is the way out of the faults, on the guest's word.
// A checked page's code sees a write when it is entered next, so a store into the rest of the block
// it runs in would be missed: a guest seen doing that on a watched page (the x86 engine restarts the
// store there) has no checked pages from then on (shadow_watch_no_check), nor one whose user set
// --debug shadow-unchecked. A guest that does it first on a checked page is not seen.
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
// Trust (above): the times every write of a page must be named by the guest before the page is
// trusted, the size of what the guest names (an IC IVAU's line: the IminLine the engine reports),
// and how often at most the code kept from a trusted page is checked.
enum {
    SHADOW_WATCH_TRUST = 4,
    SHADOW_WATCH_LINE = 64,
};
#define SHADOW_WATCH_AUDIT_NS ((int64_t)10 * 1000 * 1000)
// Checked pages (above): the releases that make a page checked.
enum { SHADOW_WATCH_HOT = 10 };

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
    // watches. The guest's bytes there are still the ones it was translated from (a write is
    // replayed, a page released, only after its code went).
    void (*drop_code)(void *engine, uint64_t start, uint64_t size);
    // Optional (see above, "Trust"): the guest says which code it changed. The engine checks the
    // code it keeps (that can still run) of [start, start + size), a trusted page, against the
    // guest's bytes, and drops what differs: nonzero when something did.
    int (*verify)(void *engine, uint64_t start, uint64_t size);
    // The host's monotonic clock, in nanoseconds: the times of the watch's own holds and audits,
    // the engine's, which a restore's change of the guest's clock must not move (core/task/clock.h).
    // The engine passes its host's (X86ShadowHost.monotonic_ns, AArch64ShadowHost.monotonic_ns).
    int64_t (*now_ns)(void);
    // Nonzero when the engine's translations can check their own bytes (above, "Checked pages").
    int check;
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
    uint64_t syncs;         // batches of code the guest said it changed (shadow_watch_synced)
    uint64_t trusts;        // pages trusted
    uint64_t distrusts;     // trusted pages whose code changed without a word
    uint64_t checked;       // pages checked (hot)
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
    // Whether there are records at all (shadow_watch_idle), and whether any dual-mapped shared-code
    // watch is active (shadow_watch_has_shared), set with the engine's lock held.
    int busy;
    int shared_busy;
    // No page is checked (shadow_watch_no_check): code that writes the rest of the block it runs in
    // runs as the CPU runs it only on pages that are watched.
    int no_check;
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
// watched now and was not, 0 when it was already, SHADOW_WATCH_CHECK when it is checked (not
// watched: the translation checks the bytes it read from the page, above), -1 when it cannot be
// watched (no memory, or the host could not protect it) and the translation must not be kept. Also
// ends a burst of the page's writes: its code is about to run.
enum { SHADOW_WATCH_CHECK = 2 };
int shadow_watch_arm(ShadowWatch *w, uint64_t page);
// The engine stops watching `page` (it read it for nothing): writable again, and a write that
// faulted on it meanwhile is retried. 0, or -1 when the host could not make it writable.
int shadow_watch_release(ShadowWatch *w, uint64_t page);
// Whether the engine watches `page` now: 1 protected, 2 released (a write that faults on it is
// retried), 3 trusted (writable, its code dropped by the guest's word), 4 checked (writable, its
// code checks its bytes), 0 none of these.
int shadow_watch_page_state(const ShadowWatch *w, uint64_t page);
// Whether there is nothing to do for a change of guest memory (shadow_watch_changed): no page
// recorded and no shared code. Without the engine's lock, for a host that calls the engine on every
// change: records are only added under the engine's lock by translation, which the change excludes
// (it holds the guest memory's lock for writing, translation for reading), or by a fault on a page
// recorded already.
static inline int shadow_watch_idle(const ShadowWatch *w) { return !__atomic_load_n(&w->busy, __ATOMIC_ACQUIRE); }
static inline int shadow_watch_has_shared(const ShadowWatch *w) {
    return __atomic_load_n(&w->shared_busy, __ATOMIC_ACQUIRE) != 0;
}

// Code at `address`, in a shared mapping, is about to be translated: watches the writable views of
// the object page it comes from. 0, or -1 when they cannot be watched (the translation must not be
// kept).
int shadow_watch_arm_shared(ShadowWatch *w, uint64_t address);

// A write to guest address `address` faulted with the page read-only. `store` is the faulting store
// decoded, or NULL. See ShadowWatchResult.
ShadowWatchResult shadow_watch_fault(ShadowWatch *w, uint64_t address, const ArchStore *store);

// The guest said it changed the code in [start, start + size) (AArch64: the lines of the IC IVAU
// one thread ran before a DSB or ISB): that code is dropped, wherever it is, and the pages it is on
// count toward trust, or are audited when trusted (above). Only with ShadowWatchOps.verify.
void shadow_watch_synced(ShadowWatch *w, uint64_t start, uint64_t size);

// Guest memory [start, start + size) is about to change (ExecHooks.invalidate, with the region list
// as it is before the change): the watches there end (made writable again when `restore`, else the
// change sets the pages' protection), and shared code the change may make writable through another
// view is dropped. The engine drops its own translations of the range itself, before this: a page
// is never writable while code translated from it can still be found.
void shadow_watch_changed(ShadowWatch *w, uint64_t start, uint64_t size, int restore);
// Checked pages end, for good: their code goes, and their next translation watches them again; no
// page is checked from now on. For a guest whose store wrote the rest of the block it ran in (which
// a checked page's code would see only on its next entry), or one the user wants watched alone.
void shadow_watch_no_check(ShadowWatch *w);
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

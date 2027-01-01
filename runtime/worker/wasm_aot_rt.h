#ifndef ELF_RUNTIME_WORKER_WASM_AOT_RT_H
#define ELF_RUNTIME_WORKER_WASM_AOT_RT_H

// Shared WebAssembly AOT runtime engine for all guest architectures (x86-64, AArch64, ...):
//   - Direct-mapped jump cache (WasmAotJumps) with zero-overhead inline lookup
//   - IrWasmContext preparation + Contiguous RW Arena direct-map scanning
//   - Unified vmia_aot_access handler (lazy paging, COW split, runs of pages, 64 MiB high bands)
//   - Online dynamic Wasm JIT (BFS hot-block discovery, per-block optimization, Super-Module merging)
//
// All hot-path helpers are static inline; architecture-specific callbacks (WasmAotLiftOps) are
// invoked only on the cold compilation path.

#include "../arch/ir/ir.h"
#include "../arch/ir/ir_code.h"
#include "../arch/ir/wasm.h"
#include "../host/wasm/memory.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __wasm__
#define WASM_AOT_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
WASM_AOT_IMPORT("aot_call") uint32_t wasm_aot_call(uint32_t function, IrWasmContext *context, int32_t fuel);
WASM_AOT_IMPORT("aot_jit") uint32_t wasm_aot_jit_import(const unsigned char *bytes, uint32_t length, uint32_t functions);
WASM_AOT_IMPORT("aot_jit_free") void wasm_aot_jit_free_import(uint32_t base, uint32_t functions);
#else
static inline uint32_t wasm_aot_call(uint32_t function, IrWasmContext *context, int32_t fuel) {
    (void)function;
    (void)context;
    (void)fuel;
    return 0;
}
static inline uint32_t wasm_aot_jit_import(const unsigned char *bytes, uint32_t length, uint32_t functions) {
    (void)bytes;
    (void)length;
    (void)functions;
    return 0;
}
static inline void wasm_aot_jit_free_import(uint32_t base, uint32_t functions) {
    (void)base;
    (void)functions;
}
#endif
#ifdef __wasm_atomics__
#include "../core/host_sync.h"
#endif

enum {
    WASM_AOT_JUMP_INIT = 65536,
    WASM_AOT_JUMP_MAX = 262144,
    WASM_AOT_HITS_SLOTS = 8192,
    WASM_AOT_CHAIN = 16,
    WASM_AOT_EDGE_BITS = 13,
    WASM_AOT_EDGE_SLOTS = 1 << WASM_AOT_EDGE_BITS,
    WASM_AOT_JIT_INITIAL_BLOCKS = 512,
    WASM_AOT_JIT_WARM = 1 << 18,
    WASM_AOT_JIT_STEADY = 1 << 20,
    WASM_AOT_JIT_SCORE = 256,
    WASM_AOT_JIT_FLUSH_SCORE = 2 * WASM_AOT_JIT_SCORE,
    WASM_AOT_BFS_MAX = 256,
    WASM_AOT_BFS_LARGE = 24,
    WASM_AOT_BATCH_MIN_BLOCKS = 16,
    WASM_AOT_BATCH_SEEDS = 16,
    WASM_AOT_SUPER_TRIGGER = 8,
    WASM_AOT_SUPER_MAX_BLOCKS = 1024,
    WASM_AOT_CROSS_TRIGGER = 512,
    WASM_AOT_JOIN_BURSTS = 16, // bursts that end in another module than they began in (wasm_aot_crossed)
    WASM_AOT_JOIN_DOUBLINGS = 12,
    WASM_AOT_SLICE_BLOCKS = 65536,
    WASM_AOT_GLOBAL_MAX_MODS = 128,
};

// Only cache misses reach this estimator. Repeated lifts of the same PCs
// after eviction justify more space. A tag collision can only affect size,
// never which translation executes. The budget does not reserve memory.
// One for each worker's cache: the first worker's holds from WASM_CACHE_MIN to WASM_CACHE_MAX, a
// helper's from WASM_HELPER_CACHE_MIN to WASM_HELPER_CACHE_MAX, as there are several.
enum {
    WASM_CACHE_MIN = 16 << 20, WASM_CACHE_MAX = 96 << 20,
    WASM_HELPER_CACHE_MIN = 4 << 20, WASM_HELPER_CACHE_MAX = 48 << 20,
    WASM_CACHE_SAMPLE = 2048,
};
typedef struct WasmCachePressure {
    size_t least, most; // the budget's bounds
    uint32_t tags[8192];
    unsigned misses, repeats;
} WasmCachePressure;

static inline size_t wasm_cache_budget(WasmCachePressure *p, size_t budget, uint64_t owner, uint64_t pc,
                                       int low_memory) {
    if (low_memory) return p->least;
    if (budget >= p->most) return p->most;
    uint64_t hash = (pc ^ (owner * UINT64_C(0x85ebca6b))) * UINT64_C(0x9e3779b97f4a7c15);
    uint32_t tag = (uint32_t)(hash >> 32) | 1u;
    uint32_t *slot = &p->tags[tag >> 19];
    p->repeats += *slot == tag;
    *slot = tag;
    if (++p->misses == WASM_CACHE_SAMPLE) {
        if (p->repeats >= WASM_CACHE_SAMPLE / 16) budget *= 2;
        p->misses = p->repeats = 0;
    }
    return budget > p->most ? p->most : budget;
}

typedef struct WasmJitDeps {
    struct { uint64_t start, end; } maps[64];
    uint32_t count;
} WasmJitDeps;

struct WasmAotGlobalCache;

// Where a process's compiled code of one mode is, whoever made it: the live JIT's blocks
// (wasm_aot_jumps_install), and those of images made ahead of time as the dispatcher finds them
// (wasm_aot_jumps_name_ahead). Code of either kind looks its jumps up here (IrWasmContext.jumps) and
// so goes on in the other without its caller. IrWasmJump.reserved says which kind an entry is
// (WASM_JUMP_AHEAD) and, of a live one, the generation its module came with (mt_gen).
// WASM_JUMP_CLEARED: a cell without a block that had an image's while another worker's code may have
// read it. What a helper worker names does not go there (wasm_aot_jumps_name_ahead_mt): that code
// would call the new block for the old one's address.
enum { WASM_JUMP_AHEAD = INT32_MIN, WASM_JUMP_CLEARED = 1 << 30 };
typedef struct WasmAotJumps {
    WasmJitDeps *deps; // only allocated for cross-instance replay
    IrWasmJump *entries;
    uint32_t mask;
    uint32_t count;
    uint32_t ahead; // of those, images' (WASM_JUMP_AHEAD)
    uint32_t mt_ahead; // images' in `mt_entries`, some of which `entries` may have had no cell for
    _Atomic uint32_t alloc_gen; // read by every worker that counts what it interprets
    uint64_t pc_tags; // the bits of the guest's pcs that are not an address (CrossGuest.pc_tags)
    uint64_t min_pc;
    uint64_t max_pc;
    // The live code whose table slots it holds (wasm_aot_jumps_attach), and the other jump tables
    // that hold them: what the live JIT looks through before it lets go of a module.
    struct WasmAotGlobalCache *owner;
    struct WasmAotJumps *owner_prev, *owner_next;
#ifdef __wasm_atomics__
    // What the other workers' compiled code looks up: of `entries`, the images' blocks and the live
    // JIT's that every worker has the module of. It follows `entries` block by block (`fresh`: those
    // to go there once their module is everywhere, oldest first) while it is being read. It is made
    // again as a whole, with nobody in compiled code, only when it has another size or cells that
    // had a block another worker's code may still hold the address of (`mt_stale`).
    IrWasmJump *_Atomic mt_entries;
    uint32_t mt_mask;
    uint32_t fresh_count, fresh_size;
    uint64_t *fresh;
    int mt_stale;
#endif
} WasmAotJumps;

// What the interpreter runs over and over and the jumps it takes there: one table an instance. A guest
// thread goes from worker to worker, and what each alone saw of it would be a part. Every worker writes
// it, worker 0 alone makes code from it, and nobody waits: a count may be lost, an edge be put together
// of two. They are hints; what is compiled is read from the guest's memory. Serial includes the
// process, ISA and jump-table generation. A collision evicts a hint, never a compiled target.
typedef struct WasmAotEdge {
    _Atomic uint64_t serial, from, to;
} WasmAotEdge;

typedef struct WasmAotHitTable {
    WasmAotEdge edges[WASM_AOT_EDGE_SLOTS];
    _Atomic uint64_t pc[WASM_AOT_HITS_SLOTS];
    _Atomic uint32_t cnt[WASM_AOT_HITS_SLOTS];
} WasmAotHitTable;

typedef struct WasmAotLiveState {
    uint32_t modules;
    uint32_t super_mods;
    uint32_t super_stride;
    uint32_t cross_exits;
    uint32_t cross_stride;
    uint32_t supers; // how often its modules were put together
    uint32_t apart;  // since then: bursts that ended in another module than they began in
    _Atomic uint32_t interpreted; // only tracked until the steady-state compilation threshold
    uint32_t pending_count;
    uint64_t pending_pcs[WASM_AOT_BATCH_SEEDS];
    _Atomic uint64_t compiled_blocks;
    _Atomic uint64_t awaited_blocks; // of those, made of code an image has whose module is on its way
} WasmAotLiveState;

struct KernelProcess;
typedef struct WasmAotLiftOps {
    const IrGuest *guest;
    // The guest process whose code ctx reads, whose address space's lock (KernelLocks.mm) keeps
    // the code as it is while it is read (wasm_aot_reading_begin).
    struct KernelProcess *(*process)(void *ctx);
    // cuts: NULL, or where blocks end.
    int (*lift)(IrCodeCopy *code, IrBlock *b, uint64_t pc, const IrCuts *cuts);
    int (*writable)(void *ctx, uint64_t pc, size_t len);
    size_t (*read_code)(void *ctx, uint64_t pc, unsigned char *out, size_t max); // what `code` reads by
    // The same, where processes with the same code share its modules (WasmAotGlobalCache), or NULL.
    size_t (*fetch)(void *ctx, uint64_t pc, unsigned char *out, size_t max);
    uint32_t align_mask; // 3 for AArch64, 1 for ARM, 0 for x86-64
    uint64_t pc_tags;    // as WasmAotJumps.pc_tags
    uint8_t mode;        // the mode the guest runs the code in, where it has more than one (x86-64: 32-bit code is 1)
} WasmAotLiftOps;

typedef struct WasmAotCachedMod {
    uint64_t *pcs;
    uint32_t base;
    uint32_t nblocks;
    uint64_t first_pc;
    uint64_t first_bytes;
    uint64_t full_hash;
    uint32_t mt_gen;
    uint8_t mode; // WasmAotLiftOps.mode: the same bytes are other instructions in another
    uint8_t is_super;
} WasmAotCachedMod;

// A module of the live JIT in the embedder's table 0: its functions' slots and its encoding's size.
// One made of code that the guest may write (arch/ir/ir_guard.h) also has the stamp its blocks leave
// with once that code is another, and where its blocks start.
typedef struct WasmAotLiveMod {
    uint32_t base, count, bytes, mark;
    uint64_t stamp; // 0: none of its blocks is guarded
    uint64_t *pcs;  // `count` with a stamp, else NULL
} WasmAotLiveMod;

// What the live JIT's code may hold of the embedder (refactor/39-aot.md, section 10.14): every
// module made or bound into table 0, oldest first, until it is let go of (the import
// "aot_jit_free"), and every jump table that may name their slots. A module is let go of when no
// jump table names it, or, when the modules would pass `budget`, the oldest first (their entries
// taken out of every jump table) until they fill three quarters of it. A module counts its
// encoding's bytes and WASM_AOT_LIVE_MODULE more: what an engine keeps for any module however small
// (V8: about 4 KiB of native memory and 3 KiB of JavaScript heap, beside about five bytes of
// machine code for each byte of the encoding).
enum { WASM_AOT_LIVE_BUDGET = 64 << 20, WASM_AOT_LIVE_MODULE = 4096 };
enum { WASM_AOT_CHANGES_SLOTS = 4096, WASM_AOT_CHANGES_MOST = 8 };
typedef struct WasmAotLiveCode {
    WasmAotJumps *tables;
    WasmAotLiveMod *mods;
    uint32_t count, capacity;
    uint64_t bytes, peak, budget;
    uint64_t wanted; // what a module needed that had no room (wasm_aot_live_room), or 0: worker 0's
    uint64_t made, collected, evicted, reclaims; // modules made, let go of unnamed, evicted named
    uint64_t bursts, apart; // of its code on worker 0, and those that ended in another module than they began in
    void (*released)(uint32_t base, uint32_t functions); // the worker's records of those slots
    uint64_t stamps; // the last one given (WasmAotLiveMod.stamp)
    // How often the code of a guarded block was found changed, by its pc (a collision counts for
    // both), halved every WASM_AOT_CHANGES_SLOTS times: what changes over and over is not compiled.
    _Atomic uint8_t changes[WASM_AOT_CHANGES_SLOTS];
    uint32_t changed; // in all
#ifdef __wasm_atomics__
    KernelMutex lock; // jump tables of other threads' processes (fork, execve, munmap)
    // Worker 0 runs a slice (wasm_aot_live_enter), in which it reads the attached jump tables'
    // entries without the lock; and the entries arrays the tables let go of meanwhile, freed once
    // it is out of it (refactor/39-aot.md, section 10.14).
    _Atomic int reading;
    IrWasmJump *_Atomic retired;
    _Atomic uint32_t mt_gen;
    void (*mt_quiesce_begin)(void);
    void (*mt_quiesce_end)(void);
#endif
} WasmAotLiveCode;

typedef struct WasmAotGlobalCache {
    void *emitter;
    const IrBlock *emitting;
    uint32_t emitting_count;
    WasmAotCachedMod mods[WASM_AOT_GLOBAL_MAX_MODS];
    uint32_t count;
    uint32_t next_slot;
    IrWasmPaths paths;
    uint32_t wasm_flags; // IR_WASM_F_* flags (e.g. IR_WASM_F_CROSS_TAIL on non-WebKit hosts)
    WasmAotLiveCode live;
} WasmAotGlobalCache;

// The blocks of the live JIT among them.
static inline uint32_t wasm_aot_jumps_live(const WasmAotJumps *j) { return j->count - j->ahead; }

static inline uint32_t wasm_aot_jumps_lookup(const WasmAotJumps *j, uint64_t pc) {
    const IrWasmJump *e = j->entries ? ir_wasm_jump_find(j->entries, j->mask, pc) : NULL;
    return e ? e->function : 0;
}

#ifdef __wasm_atomics__
static inline uint32_t wasm_aot_jumps_lookup_mt(const WasmAotJumps *j, uint64_t pc) {
    IrWasmJump *entries = atomic_load_explicit(&j->mt_entries, memory_order_acquire);
    const IrWasmJump *e = entries ? ir_wasm_jump_find(entries, j->mt_mask, pc) : NULL;
    return e ? e->function : 0;
}
// Worker 0, between slices: every worker has the modules made up to generation `min_ack`, so what the
// jump tables name of them goes where the other workers look.
void wasm_aot_live_sync_mt(WasmAotGlobalCache *gc, uint32_t min_ack);
// wasm_aot_jumps_name_ahead by a helper worker, whose compiled code and other workers' may be reading
// the tables: into free cells of them as they are. A table that is full takes it later, when worker 0
// has made it larger; until then the block is looked for again. Nor when *generation is no longer
// `as_of`, what it was before the function was looked up: its image may have been retired since, and
// the tables cleared of its functions (wasm_aot_jumps_forget_ahead) by who saw the new generation.
void wasm_aot_jumps_name_ahead_mt(WasmAotJumps *j, uint64_t pc, uint32_t function, uint64_t pc_delta,
                                  const _Atomic uint32_t *generation, uint32_t as_of);
#endif

// A block of table `j`'s process at `pc` left because its code is no longer what module `stamp` was made
// of (IR_TRAP_CHANGED; the exit's info): the table names none of the module's blocks any more, and what
// is run of them again is counted, and made of the code as it is then, anew. The others of the module
// go too: they jump to that block without the table. On any worker, outside compiled code.
void wasm_aot_code_changed(WasmAotJumps *j, uint64_t pc, uint64_t stamp);

static inline uint32_t wasm_aot_edge_slot(uint64_t from, uint64_t to) {
    uint32_t key = (uint32_t)(from ^ (from >> 17)) * 0x9e3779b9u ^ (uint32_t)(to ^ (to >> 15));
    return (key * 0x85ebca6bu) >> (32 - WASM_AOT_EDGE_BITS);
}

// Written only where it says something else: most say what they did, and a store takes the line from the
// other workers.
static inline void wasm_aot_hint(_Atomic uint64_t *at, uint64_t value) {
    if (atomic_load_explicit(at, memory_order_relaxed) != value) atomic_store_explicit(at, value, memory_order_relaxed);
}

// Consecutive entries are taken edges. A fault, trap or syscall ends the path
// without an outgoing edge, even if its exit record also contains a PC.
static inline void wasm_aot_record_path(WasmAotHitTable *ht, uint64_t serial, const uint64_t *path,
                                        int ran, const IrExit *exit) {
    for (int i = 0; i < ran; ++i) {
        if (i + 1 == ran && exit->kind != IR_EXIT_JUMP) break;
        uint64_t from = path[i], to = i + 1 < ran ? path[i + 1] : exit->pc;
        WasmAotEdge *e = &ht->edges[wasm_aot_edge_slot(from, to)];
        wasm_aot_hint(&e->serial, serial);
        wasm_aot_hint(&e->from, from);
        wasm_aot_hint(&e->to, to);
    }
}

static inline int wasm_aot_taken(const WasmAotHitTable *ht, uint64_t serial, uint64_t from, uint64_t to) {
    const WasmAotEdge *e = &ht->edges[wasm_aot_edge_slot(from, to)];
    return atomic_load_explicit(&e->serial, memory_order_relaxed) == serial &&
           atomic_load_explicit(&e->from, memory_order_relaxed) == from &&
           atomic_load_explicit(&e->to, memory_order_relaxed) == to;
}

// Whether code is still made of a block that ran a few times: a program's first blocks are, up to a
// number. Blocks an image has, but whose module is not here yet (`awaited`), have a number of their
// own: what the program is made code of otherwise must not depend on how soon the modules came.
static inline int wasm_aot_starting(const WasmAotLiveState *st, int awaited) {
    uint64_t stood_in = atomic_load_explicit(&st->awaited_blocks, memory_order_relaxed);
    uint64_t made = atomic_load_explicit(&st->compiled_blocks, memory_order_relaxed);
    return (awaited ? stood_in : made - stood_in) < WASM_AOT_JIT_INITIAL_BLOCKS;
}

// Bootstrap small hot loops as a unit. Thereafter only follow a static
// successor taken by the interpreter. A new target can always become a seed.
static inline int wasm_aot_follow(const WasmAotLiveState *st, const WasmAotHitTable *ht, uint64_t serial,
                                  uint64_t from, uint64_t to, int awaited) {
    return wasm_aot_starting(st, awaited) || wasm_aot_taken(ht, serial, from, to);
}

// Once a program has enough code to fill a super-module, deep speculative
// successors are often cold. Keep all queued seeds ahead of any new successors.
static inline uint32_t wasm_aot_batch_limit(const WasmAotLiveState *st) {
    _Static_assert(WASM_AOT_BFS_LARGE >= WASM_AOT_BATCH_SEEDS &&
                   WASM_AOT_BFS_LARGE >= WASM_AOT_BATCH_MIN_BLOCKS &&
                   WASM_AOT_BFS_LARGE <= WASM_AOT_BFS_MAX, "batch must fit pending seeds");
    return st->compiled_blocks >= WASM_AOT_SUPER_MAX_BLOCKS ? WASM_AOT_BFS_LARGE : WASM_AOT_BFS_MAX;
}

static inline uint64_t wasm_aot_hit_key(uint64_t serial, uint64_t pc) {
    return pc ^ (serial * UINT64_C(0x9e3779b97f4a7c15));
}

// Where the block at `pc` is counted: its place, or the one of its four with the lowest count, which
// it takes over with that count ("space saving"). So however many blocks want the four, one that is
// run over and over gets its count: were each to begin at nothing, two that take turns would put one
// another out for ever, and be interpreted for ever.
static inline uint32_t wasm_aot_hit(const WasmAotHitTable *ht, uint64_t serial, uint64_t pc, uint32_t shift) {
    uint64_t key = wasm_aot_hit_key(serial, pc);
    uint32_t mask = WASM_AOT_HITS_SLOTS - 1u;
    uint32_t base = (uint32_t)((pc >> shift) ^ (pc >> (shift + 12u)) ^ (pc >> (shift + 23u)) ^ serial) & mask;
    uint32_t lowest = base;
    for (uint32_t k = 0; k < 4u; ++k) {
        uint32_t s = (base + k) & mask;
        if (atomic_load_explicit(&ht->pc[s], memory_order_relaxed) == key) return s;
        if (atomic_load_explicit(&ht->cnt[s], memory_order_relaxed) <
            atomic_load_explicit(&ht->cnt[lowest], memory_order_relaxed)) lowest = s;
    }
    return lowest;
}

// Let a tight loop start quickly. Once the process has paid for two full BFS batches,
// require stronger evidence of reuse until enough interpreted work has accumulated.
// Test crossings, not equality: a change of weight must never strand a pending fragment.
// A block that is still interpreted after that is asked for again each time its count has doubled: what
// it was asked for may not have been made then, or have been let go of since (its mapping changed).
enum { WASM_JIT_WAIT, WASM_JIT_COMPILE, WASM_JIT_FLUSH };
static inline int wasm_aot_visit(WasmAotLiveState *st, WasmAotHitTable *ht, uint64_t serial,
                                 uint64_t pc, uint32_t shift, int ran, int awaited) {
    uint32_t weight = 16;
    uint32_t interpreted = atomic_load_explicit(&st->interpreted, memory_order_relaxed);
    if (interpreted < WASM_AOT_JIT_STEADY) {
        interpreted += (uint32_t)(ran > 0 ? ran : 1);
        atomic_store_explicit(&st->interpreted, interpreted, memory_order_relaxed);
        if (!wasm_aot_starting(st, awaited) && interpreted < WASM_AOT_JIT_STEADY)
            weight = interpreted < WASM_AOT_JIT_WARM ? 1u : 4u;
    }
    uint32_t at = wasm_aot_hit(ht, serial, pc, shift);
    wasm_aot_hint(&ht->pc[at], wasm_aot_hit_key(serial, pc));
    uint32_t old = atomic_load_explicit(&ht->cnt[at], memory_order_relaxed);
    uint32_t score = old > UINT32_MAX - weight ? old : old + weight;
    atomic_store_explicit(&ht->cnt[at], score, memory_order_relaxed);
    _Static_assert(!(WASM_AOT_JIT_SCORE & (WASM_AOT_JIT_SCORE - 1)), "a doubling of the count");
    if (score < WASM_AOT_JIT_SCORE || __builtin_clz(score) == __builtin_clz(old | 1u)) return WASM_JIT_WAIT;
    return score < WASM_AOT_JIT_FLUSH_SCORE ? WASM_JIT_COMPILE : WASM_JIT_FLUSH;
}

// The block at `pc` is compiled: its place in the table is for one that is not.
static inline void wasm_aot_hit_done(WasmAotHitTable *ht, uint64_t serial, uint64_t pc, uint32_t shift) {
    uint32_t at = wasm_aot_hit(ht, serial, pc, shift);
    if (atomic_load_explicit(&ht->pc[at], memory_order_relaxed) != wasm_aot_hit_key(serial, pc)) return;
    atomic_store_explicit(&ht->pc[at], 0, memory_order_relaxed);
    atomic_store_explicit(&ht->cnt[at], 0, memory_order_relaxed);
}

// What wasm_aot_visit asked for could not be asked for: the block's next visit asks again, not the one
// at which its count has doubled.
static inline void wasm_aot_hit_unasked(WasmAotHitTable *ht, uint64_t serial, uint64_t pc, uint32_t shift) {
    uint32_t at = wasm_aot_hit(ht, serial, pc, shift);
    uint32_t score = atomic_load_explicit(&ht->cnt[at], memory_order_relaxed);
    if (score < WASM_AOT_JIT_SCORE || atomic_load_explicit(&ht->pc[at], memory_order_relaxed) != wasm_aot_hit_key(serial, pc))
        return;
    atomic_store_explicit(&ht->cnt[at], (UINT32_C(1) << (31 - __builtin_clz(score))) - 1u, memory_order_relaxed);
}

// Before any jump table: the live code's budget in bytes (0: WASM_AOT_LIVE_BUDGET), and what the
// worker forgets of a module's slots when it is let go of (or NULL).
void wasm_aot_live_init(WasmAotGlobalCache *gc, uint64_t budget, void (*released)(uint32_t, uint32_t));
// wasm_aot_live_init with the budget of --debug jit-budget=MIB: a whole decimal number of MiB up to
// WASM_AOT_LIVE_BUDGET_MAX_MIB (0, as not giving it: WASM_AOT_LIVE_BUDGET). 0, or -1 for any other
// value, having said so on stderr after `who` ("vmia"): a command line the instance does not
// understand, which it refuses with status 2.
enum { WASM_AOT_LIVE_BUDGET_MAX_MIB = 4096 };
int wasm_aot_live_start(WasmAotGlobalCache *gc, void (*released)(uint32_t, uint32_t), const char *who);
// A process's jump table, which may name the live code's slots from now on until it is destroyed.
void wasm_aot_jumps_attach(WasmAotJumps *j, WasmAotGlobalCache *gc);
// Whether a module whose encoding has `bytes` has room; once the embedder placed it, its slots
// (wasm_aot_live_add). Without room it is not made now, and wasm_aot_live_reclaim makes the room for
// the next: it lets go of others, which can take entries out of any attached jump table, and waits
// for the other workers to leave live code, who may be waiting for an address space's lock there. So
// the caller holds none (wasm_aot_reading_begin calls it before it takes one), and no live code is
// on its stack: the dispatcher, or a synchronous call of the embedder before a step.
int wasm_aot_live_room(WasmAotGlobalCache *gc, uint64_t bytes);
void wasm_aot_live_reclaim(WasmAotGlobalCache *gc);
// `pcs` (or NULL): where the `functions` blocks of a module with a stamp start (WasmAotLiveMod).
void wasm_aot_live_add(WasmAotGlobalCache *gc, uint32_t base, uint32_t functions, uint64_t bytes, uint64_t stamp,
                       const uint64_t *pcs);

// Worker 0 around each slice it runs: between the two it may read any attached jump table's
// entries without the lock (wasm_aot_jumps_lookup, the live code through IrWasmContext.jumps). An
// entries array a table lets go of while worker 0 is in a slice is freed when it leaves it; one let
// go of outside a slice at once (refactor/39-aot.md, section 10.14).
void wasm_aot_live_enter(WasmAotGlobalCache *gc);
void wasm_aot_live_leave(WasmAotGlobalCache *gc);

// A table's entries change under the lock of the live code it is attached to (refactor/39-aot.md,
// section 10.14), on any worker: from a helper worker of vmia-mt.wasm a fork clones it, an munmap
// or execve clears it, an execve adds to it, while worker 0 adds to it too.
void wasm_aot_jumps_clear(WasmAotJumps *j);
void wasm_aot_jumps_invalidate_range(WasmAotJumps *j, uint64_t start, uint64_t size);
void wasm_aot_jumps_clone(WasmAotJumps *dst, const WasmAotJumps *src);
void wasm_aot_jumps_destroy(WasmAotJumps *j);

// What a worker reads of the address space of `process` outside a system call (what it maps, its
// regions' permissions, the bytes of its code), held as it is: the read side of its lock
// (KernelLocks.mm), which every mmap, munmap, mprotect, mremap, madvise, brk, shmat, shmdt and
// execve holds for writing while it changes the regions (refactor/34-wasm.md, section 4.0.1). In
// vmia-mt.wasm another worker runs the process's other threads meanwhile. Waited for: a writer
// holds it only for its system call and never waits for another worker then. Takes nothing where
// a system call or a burst of guest code (worker/wasm_burst.h) of this worker's holds `mm` already,
// or a hold of this worker's holds this lock.
// What to give wasm_memory_release (NULL: nothing taken).
void *wasm_memory_hold(struct KernelProcess *process);
void wasm_memory_release(void *held);

// A process's threads in guest code, and a fork that keeps them out of it (refactor/34-wasm.md,
// section 4.0.1). A thread's translations of guest addresses (the interpreter's TLB, the AOT
// context's runs of pages) are checked against the process's generation only as it enters
// guest code: a fork that shares chunks copy-on-write makes them stale, so it waits until no other
// thread of the process runs guest code (wasm_quiesce_begin), keeps them out while it copies, and
// bumps the generation before it lets them in again (wasm_quiesce_end), which they read after they
// are in. Zeroed is ready. Under M:1 (no __wasm_atomics__) no other thread runs while a system call
// does: these do nothing.
typedef struct WasmQuiesce {
    _Atomic uint32_t running; // threads between wasm_guest_enter and wasm_guest_leave
    _Atomic uint32_t stopped; // 1 from wasm_quiesce_begin to wasm_quiesce_end
} WasmQuiesce;
// Before a thread runs guest code (and reads the process's generation for it): waits while a fork
// keeps the threads out. Holds no lock; a thread that holds a lock or waits for one of a system
// call's never calls it. Until wasm_guest_leave, before anything that may wait for a fork: a system
// call, a signal's delivery, the slice's end.
void wasm_guest_enter(WasmQuiesce *q);
void wasm_guest_leave(WasmQuiesce *q);
// From a system call, holding no lock (kernel_block_begin): one fork at a time; returns once no
// other thread is in guest code, and keeps them out until wasm_quiesce_end.
void wasm_quiesce_begin(WasmQuiesce *q);
void wasm_quiesce_end(WasmQuiesce *q);

// Guest code read, made into a module and put into a jump table, as one step with respect to what
// the address space maps (refactor/39-aot.md, section 10.14): the address space of `process` held
// as it is (wasm_memory_hold), the read side of its lock, which every mmap, munmap, mprotect and
// execve holds for writing around the invalidation of the table and the change. `deps` (or NULL)
// gets a copy of the table's replay dependencies (section 10.9). 0; or -1, holding nothing, when
// there is no memory for the dependencies. Until wasm_aot_reading_end.
typedef struct WasmAotReading {
    void *lock; // what wasm_memory_hold took, or NULL
} WasmAotReading;
int wasm_aot_reading_begin(WasmAotReading *r, WasmAotJumps *j, struct KernelProcess *process, WasmJitDeps *deps);
void wasm_aot_reading_end(WasmAotReading *r);
// Within a reading: pcs[i] to function base + i for i < count, and the replay dependencies to
// *deps (unless NULL), at once under the lock. 1 when put in (0: no memory).
int wasm_aot_jumps_install(WasmAotJumps *j, const uint64_t *pcs, uint32_t count, uint32_t base,
                           const WasmJitDeps *deps);
// The block of an image made ahead of time that has `pc` is `function`, `pc_delta` from where it was
// made for: put in unless the table has `pc`. Worker 0's; and what a change of the images or of the
// mappings they are known by takes out again, all of them, before code runs on (aot_function).
void wasm_aot_jumps_name_ahead(WasmAotJumps *j, uint64_t pc, uint32_t function, uint64_t pc_delta);
void wasm_aot_jumps_forget_ahead(WasmAotJumps *j);

void wasm_aot_global_destroy(WasmAotGlobalCache *gc);
void wasm_aot_global_preload(WasmAotGlobalCache *gc, WasmAotJumps *jumps, void *ctx, const WasmAotLiftOps *ops);

// The window and the runs of pages depend only on the address space.
// A jump table switch or resize does not invalidate them.
void wasm_aot_ctx_prepare(IrWasmContext *ctx, const WasmSpace *space, uint32_t page_gen);

// Shared slow-path access handler for vmia_aot_access: optional lazy snapshot paging,
// and what it finds goes into the context's runs of pages (ir_wasm_run). It never moves the
// guest's memory: a write that needs a chunk made the process's own first is left to the interpreter
// (0, as a fault), since the code that asks keeps addresses it read before in its locals and globals,
// which only its end drops.
uint32_t wasm_aot_access_common(IrWasmContext *wasm, const WasmSpace *space, uint64_t address, uint32_t size);

// The kernel wrote guest memory for code that goes on after it (a system call or a library function
// made without leaving the module): the context's page addresses may be of memory that has moved. What
// the code itself keeps across such a call is only of chunks it may write in place, which do not move.
static inline void wasm_aot_ctx_forget_pages(IrWasmContext *ctx) {
    ir_wasm_forget(ctx);
}

// Before a context prepared earlier is run with again: what the memory did not allow then, it may now
// (a chunk of the process's own at last does not change the generation).
static inline void wasm_aot_ctx_enter(IrWasmContext *ctx) { memset(ctx->refused, 0, sizeof ctx->refused); }

// Compiles hot seeds and their path-selected successors. Discovery still requires
// read-only code and the current guest bytes, independently of the branch history.
// When `force == 0` and fewer than WASM_AOT_BATCH_MIN_BLOCKS new blocks are found, queues `seed_pc`
// until WASM_AOT_BATCH_SEEDS accumulate (or `force != 0` on a hot tight loop) to avoid tiny module storms.
// `awaited`: an image has the seed's block, and its module is on its way (wasm_aot_starting).
void wasm_aot_live_compile_hot(WasmAotJumps *jumps, WasmAotLiveState *st, WasmAotGlobalCache *gcache, void *ctx,
                               const WasmAotLiftOps *ops, WasmAotHitTable *hits, uint64_t serial,
                               uint64_t seed_pc, int force, int awaited, uint64_t *total_modules,
                               uint64_t *total_compiled);

// Whether the modules of `jumps` are to be put together (wasm_aot_live_consolidate), as the program
// goes back and forth between them: for a burst that began in `function` and left with `fuel` to go
// on at `pc`. One with fuel left has left to go into another module (IR_WASM_F_CROSS_TAIL not set).
// With tail calls between modules nothing leaves for that, and nothing would say so: there a burst
// that ran out of fuel is a sample of where the program is, at its beginning and at its end. Each time
// they are put together twice as many samples are wanted the next time: a module of all its blocks takes
// far longer to make than a burst runs, and a program may keep making new code hot. Asked on worker 0,
// which makes the modules.
int wasm_aot_crossed(WasmAotLiveState *st, WasmAotGlobalCache *gcache, const WasmAotJumps *jumps,
                     uint32_t function, uint64_t pc, int32_t fuel);

// Consolidates all hot blocks in `jumps` into one single Super-Module for zero cross-module exits.
void wasm_aot_live_consolidate(WasmAotJumps *jumps, WasmAotLiveState *st, WasmAotGlobalCache *gcache, void *ctx,
                               const WasmAotLiftOps *ops, uint64_t *total_modules);

// Returns 1 if a 64-bit Linux x86-64 syscall is strictly non-blocking (never returns KERNEL_PARK,
// never alters VMA/page tables, never exits) and safe for in-module zero-exit dispatch (id=0x2000).
// `rootfs_fd` is nonzero when arg0 is known to refer to a synchronous GUEST_FILE_ROOTFS regular file.
static inline int wasm_aot_fast_syscall_ok_x86_64(uint64_t nr, uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                                  uint64_t arg3, int rootfs_fd) {
    switch (nr) {
    case 0:   // read (regular rootfs file only)
    case 1:   // write (regular rootfs file only)
    case 19:  // readv (regular rootfs file only)
    case 20:  // writev (regular rootfs file only)
        return rootfs_fd != 0;
    case 7:   // poll (timeout == 0 pure non-blocking check)
        return (int32_t)arg2 == 0;
    case 232: // epoll_wait (timeout == 0 pure non-blocking check)
    case 281: // epoll_pwait (timeout == 0 pure non-blocking check)
        return (int32_t)arg3 == 0;
    case 3:   // close
    case 4:   // stat
    case 5:   // fstat
    case 6:   // lstat
    case 8:   // lseek
    case 17:  // pread64
    case 18:  // pwrite64
    case 21:  // access
    case 22:  // pipe
    case 32:  // dup
    case 33:  // dup2
    case 36:  // getitimer
    case 39:  // getpid
    case 41:  // socket
    case 48:  // shutdown
    case 49:  // bind
    case 50:  // listen
    case 51:  // getsockname
    case 52:  // getpeername
    case 53:  // socketpair
    case 54:  // setsockopt
    case 55:  // getsockopt
    case 63:  // uname
    case 78:  // getdents
    case 79:  // getcwd
    case 89:  // readlink
    case 95:  // umask
    case 96:  // gettimeofday
    case 97:  // getrlimit
    case 98:  // getrusage
    case 99:  // sysinfo
    case 100: // times
    case 102: // getuid
    case 104: // getgid
    case 107: // geteuid
    case 108: // getegid
    case 110: // getppid
    case 111: // getpgrp
    case 115: // getgroups
    case 118: // getresuid
    case 120: // getresgid
    case 121: // getpgid
    case 124: // getsid
    case 125: // capget
    case 137: // statfs
    case 138: // fstatfs
    case 140: // getpriority
    case 143: // sched_getparam
    case 145: // sched_getscheduler
    case 146: // sched_get_priority_max
    case 147: // sched_get_priority_min
    case 186: // gettid
    case 201: // time
    case 204: // sched_getaffinity
    case 213: // epoll_create
    case 217: // getdents64
    case 221: // fadvise64
    case 224: // timer_gettime
    case 225: // timer_getoverrun
    case 228: // clock_gettime
    case 229: // clock_getres
    case 233: // epoll_ctl
    case 262: // newfstatat
    case 267: // readlinkat
    case 269: // faccessat
    case 274: // get_robust_list
    case 283: // timerfd_create
    case 284: // eventfd
    case 286: // timerfd_settime
    case 287: // timerfd_gettime
    case 290: // eventfd2
    case 291: // epoll_create1
    case 292: // dup3
    case 293: // pipe2
    case 302: // prlimit64
    case 309: // getcpu
    case 318: // getrandom
    case 332: // statx
    case 334: // rseq
    case 439: // faccessat2
        return 1;
    case 72:  // fcntl (all non-blocking cmds: exclude F_SETLKW=7 and F_OFD_SETLKW=38)
        return arg1 != 7u && arg1 != 38u;
    case 158: // arch_prctl (ARCH_SET_GS, ARCH_SET_FS: registers of the thread, reloaded after the call)
        return arg0 == 0x1001u || arg0 == 0x1002u;
    case 202: // futex (FUTEX_WAKE / FUTEX_WAKE_PRIVATE only)
        return (arg1 & 0x7fu) == 1u;
    default:
        return 0;
    }
}

// Same strictly non-blocking zero-exit syscall classifier for Linux AArch64 (asm-generic/unistd.h).
static inline int wasm_aot_fast_syscall_ok_aarch64(uint64_t nr, uint64_t arg1, uint64_t arg3, int rootfs_fd) {
    switch (nr) {
    case 63:  // read (regular rootfs file only)
    case 64:  // write (regular rootfs file only)
    case 65:  // readv (regular rootfs file only)
    case 66:  // writev (regular rootfs file only)
        return rootfs_fd != 0;
    case 22:  // epoll_pwait (timeout == 0 pure non-blocking check)
        return (int32_t)arg3 == 0;
    case 17:  // getcwd
    case 19:  // eventfd2
    case 20:  // epoll_create1
    case 21:  // epoll_ctl
    case 23:  // dup
    case 24:  // dup3
    case 43:  // statfs
    case 44:  // fstatfs
    case 48:  // faccessat
    case 57:  // close
    case 59:  // pipe2
    case 61:  // getdents64
    case 62:  // lseek
    case 67:  // pread64
    case 68:  // pwrite64
    case 78:  // readlinkat
    case 79:  // newfstatat
    case 80:  // fstat
    case 85:  // timerfd_create
    case 86:  // timerfd_settime
    case 87:  // timerfd_gettime
    case 90:  // capget
    case 100: // get_robust_list
    case 102: // getitimer
    case 108: // timer_gettime
    case 109: // timer_getoverrun
    case 113: // clock_gettime
    case 114: // clock_getres
    case 120: // sched_getscheduler
    case 121: // sched_getparam
    case 123: // sched_getaffinity
    case 125: // sched_get_priority_max
    case 126: // sched_get_priority_min
    case 141: // getpriority
    case 148: // getresuid
    case 150: // getresgid
    case 153: // times
    case 155: // getpgid
    case 156: // getsid
    case 158: // getgroups
    case 160: // uname
    case 163: // getrlimit
    case 165: // getrusage
    case 166: // umask
    case 168: // getcpu
    case 169: // gettimeofday
    case 172: // getpid
    case 173: // getppid
    case 174: // getuid
    case 175: // geteuid
    case 176: // getgid
    case 177: // getegid
    case 178: // gettid
    case 179: // sysinfo
    case 198: // socket
    case 199: // socketpair
    case 200: // bind
    case 201: // listen
    case 204: // getsockname
    case 205: // getpeername
    case 208: // setsockopt
    case 209: // getsockopt
    case 210: // shutdown
    case 223: // fadvise64
    case 261: // prlimit64
    case 278: // getrandom
    case 291: // statx
    case 293: // rseq
    case 439: // faccessat2
        return 1;
    case 25:  // fcntl (all non-blocking cmds: exclude F_SETLKW=7 and F_OFD_SETLKW=38)
        return arg1 != 7u && arg1 != 38u;
    case 98:  // futex (FUTEX_WAKE / FUTEX_WAKE_PRIVATE only)
        return (arg1 & 0x7fu) == 1u;
    default:
        return 0;
    }
}

#endif

#ifndef ELF_RUNTIME_ARCH_IR_IR_JIT_SHARE_H
#define ELF_RUNTIME_ARCH_IR_IR_JIT_SHARE_H

// Lock-free reader / bounded-lock writer shared native code cache for read-only
// file-backed guest mappings (main ELF, PT_INTERP ld.so, and dynamically loaded .so).
//
// All index buckets, self-contained IrBlock metadata (insn_pc[], ops[]), original
// guest bytes (orig_code[]), and compiled native machine code live in two flat
// append-only slabs (`meta_buf` and `code_buf`). Entries are never freed or mutated
// in place once published:
//   - On macOS Apple Silicon (`inprocess`), one MAP_JIT code slab + one meta slab
//     is shared across every fork/vfork/execve child process and pthread.
//   - On Linux x86-64, MAP_SHARED slabs allocated before the first fork() are
//     inherited at identical virtual addresses by every fork+execve child process.
//
// Knows no host OS headers (`tools/check_layout.sh`).

#include "ir.h"
#include "ir_cache.h"
#include "ir_jit_fast.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*IrJitShareBlockFn)(void *state, const IrMemory *mem, IrExit *exit,
                                  uint64_t *values, IrJitFastCtx *fast);
typedef int (*IrJitShareEmitRelocFn)(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                                     IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs);

// Sequential stream callbacks used by `ir_jit_share_load` / `ir_jit_share_save` (0 = ok, -1 = error).
typedef int (*IrJitShareReadFn)(void *io_ctx, void *dst, size_t len);
typedef int (*IrJitShareWriteFn)(void *io_ctx, const void *src, size_t len);

#define IR_JIT_SHARE_DISK_MAGIC UINT64_C(0x31434a4961696d76) // "vmiaIJC1"
#define IR_JIT_SHARE_DISK_VERSION 17u // 17: a 16-byte store from the state copied as two 8-byte halves (refactor/56-host-emit.md section 7)

// Exact identity of the worker binary that produced a persistent cache file (e.g. dev, ino,
// size, mtime_ns, ctime_ns). Any rebuild or binary change automatically invalidates stale caches.
typedef struct IrJitShareBuildId {
    uint64_t words[5];
} IrJitShareBuildId;

typedef struct IrJitShareExecOps {
    void *ctx;
    void (*begin_write)(void *ptr, size_t len, void *ctx);
    void (*end_write)(void *ptr, size_t used, void *ctx);
    // Optional: the savers' lock, a word of the cache that every process sharing it sees (a
    // publish takes none). A host whose sharing processes can end while one holds it (killed)
    // gives a lock that takes over a word its holder left (the Linux worker:
    // kernel_ptable_lock_word); without one, a saver spins a while and then saves nothing, and a
    // holder that ended stops every save.
    void (*lock)(void *ctx, _Atomic uint32_t *word);
    void (*unlock)(void *ctx, _Atomic uint32_t *word);
} IrJitShareExecOps;

typedef struct IrJitShareKey {
    uint64_t dev;
    uint64_t ino;
    uint64_t file_size;
    uint64_t mtime_ns;
    uint64_t ctime_ns;
    uint64_t file_offset;
    uint64_t pc;
    uint64_t flavor;
} IrJitShareKey;

// Resolves the file identity of `[pc, pc + len)` (with `len == 0` probing 1 byte at `pc`
// before lifting, and `len > 0` verifying the full range lies in one read-only file VMA).
// Returns 1 if eligible for cross-process sharing, 0 otherwise.
typedef int (*IrJitShareKeyFn)(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out_key);

typedef struct IrJitSharedEntry {
    IrJitShareKey key;
    IrJitShareBlockFn fn;
    uint32_t code_off;
    uint32_t code_bytes;
    uint32_t orig_len;
    uint32_t nrelocs;
    uint32_t relocs_off;
    uint32_t record_bytes;
    const uint8_t *orig_code;
    IrBlock block;
} IrJitSharedEntry;

typedef struct IrJitShare {
    uint8_t *meta_buf;
    size_t meta_cap;
    uint8_t *code_buf;
    size_t code_cap;
    IrJitShareExecOps exec_ops;
    IrJitShareEmitRelocFn emit_reloc;
    // emit_reloc makes code that runs a relocatable block (IrBlock.relocatable) wherever it is
    // entered, and the guest's front end makes its blocks so: an entry is then keyed by the file and
    // offset alone (IrJitShareKey.pc 0) and serves every process that maps the file, at any address
    // a multiple of 4 KiB away (refactor/30-persistent-translations.md, section 13).
    uint8_t movable;
} IrJitShare;

// Initializes a fresh shared cache over `meta_buf[0..meta_cap)` and `code_buf[0..code_cap)`
// (both must be 16-byte aligned and at least 512 KiB / 64 KiB respectively).
// Returns 0 on success, -1 on invalid arguments.
int ir_jit_share_init(IrJitShare *share,
                      uint8_t *meta_buf, size_t meta_cap,
                      uint8_t *code_buf, size_t code_cap,
                      const IrJitShareExecOps *exec_ops);

// Attaches a relocation-recording emitter (`ir_a64_emit_jit_reloc` or `ir_x64_emit_jit_reloc`)
// so published entries record host-pointer relocations for disk persistence across ASLR runs.
// `movable`: IrJitShare.movable.
void ir_jit_share_set_reloc_emitter(IrJitShare *share, IrJitShareEmitRelocFn emit_reloc, int movable);

// Wait-free lookup of `probe_key` (with guest byte verification against `host` across
// all ranges of the cached block). Returns the immutable shared entry on hit, else NULL.
// `pc` is where the block is wanted: an entry keyed without one (IrJitShare.movable) is checked
// against the guest code there.
const IrJitSharedEntry *ir_jit_share_lookup(const IrJitShare *share,
                                            const IrCacheHost *host,
                                            const IrJitShareKey *probe_key, uint64_t pc);

// Memory of one publisher's (an IrJit's, so one guest thread's) in which a block's record is laid
// out and its code generated before the writers' lock is taken (ir_jit_share_publish); it grows to
// the largest block it has held. Zero is an empty one.
typedef struct IrJitShareStage {
    uint8_t *buf;
    size_t cap;
} IrJitShareStage;
void ir_jit_share_stage_destroy(IrJitShareStage *stage);

// Validates that every range of `src_block` belongs to the same read-only file mapping
// as `key0`, packs a self-contained copy of `src_block` + `orig_code` into `meta_buf`,
// emits native code into `code_buf` using `&entry->block`, and atomically publishes it.
// The code is generated in `stage` with the relocation emitter (ir_jit_share_set_reloc_emitter:
// without one nothing is published) and copied into the slab without a lock. Returns the published
// entry on success, or NULL if ineligible / full.
const IrJitSharedEntry *ir_jit_share_publish(IrJitShare *share,
                                             IrJitShareStage *stage,
                                             const IrCacheHost *host,
                                             IrJitShareKeyFn key_fn, void *key_ctx,
                                             const IrJitShareKey *key0,
                                             const IrBlock *src_block,
                                             const uint8_t *orig_code, size_t orig_len);

// Serializes all entries in `share` (must have been emitted with a relocation emitter) with
// `build` identity and FNV-1a integrity checksum. Returns 0 on success, -1 if empty/ineligible/I/O error.
int ir_jit_share_save(IrJitShare *share,
                      const IrJitShareBuildId *build,
                      IrJitShareWriteFn write_fn, void *io_ctx);

// Restores a persisted cache into an initialized `share`, validating `expected_build`, structural
// bounds, FNV-1a checksum, and each block's guest (one of `guests`: a pool may hold the blocks of
// several, as an AArch64 instance's holds its AArch32 programs') with its helper table, relocating
// all ASLR pointers in `meta_buf` and `code_buf`, and performing a single batch icache flush. On
// any failure resets `share` to an empty valid cache and returns -1.
int ir_jit_share_load(IrJitShare *share,
                      const IrGuest *const *guests, size_t nguests,
                      const IrJitShareBuildId *expected_build,
                      IrJitShareReadFn read_fn, void *io_ctx);

// Takes `count` link slots for a block about to be published (IrBlock.link_base, ir_jit_fast.h):
// the first of them. The pool's blocks so use different slots of each thread's table, as far as
// the table goes.
uint32_t ir_jit_share_take_links(IrJitShare *share, uint32_t count);

// Number of blocks pre-loaded from disk by `ir_jit_share_load` (0 on a cold cache).
uint64_t ir_jit_share_loaded_count(const IrJitShare *share);

// Snapshot counters from the shared header for diagnostics and tests.
void ir_jit_share_stats(const IrJitShare *share,
                        uint64_t *out_published, uint64_t *out_hits,
                        size_t *out_meta_used, size_t *out_code_used);

#endif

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
#include "ir_jit_share_file.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef void (IR_JIT_ABI *IrJitShareBlockFn)(void *state, const IrMemory *mem, IrExit *exit,
                                  uint64_t *values, IrJitFastCtx *fast);
typedef int (*IrJitShareEmitRelocFn)(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                                     IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs);

// Sequential stream callback used by `ir_jit_share_save` (0 = ok, -1 = error).
typedef int (*IrJitShareWriteFn)(void *io_ctx, const void *src, size_t len);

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
    uint32_t next;            // the entry after it in its chain of the directory (its offset; 0: none)
    _Atomic uint32_t uses;    // how often a lookup found it: what a save over its budget keeps by
    uint32_t from_file;       // taken from the instance's file: the number of its table entry plus one
    uint32_t reserved;
    const uint8_t *orig_code;
    IrBlock block;
} IrJitSharedEntry;

enum { IR_JIT_SHARE_GUESTS = 4 };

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
    // The file of an earlier instance's translations (ir_jit_share_attach), and the guests its
    // blocks may be of: a lookup that finds no entry takes the block from it.
    IrJitShareFile file;
    const IrGuest *guests[IR_JIT_SHARE_GUESTS];
    uint32_t nguests;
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
// all ranges of the cached block). Returns the immutable shared entry on hit, else NULL. A key the
// pool has no entry of is looked up in the attached file (ir_jit_share_attach), and its block
// taken into the pool.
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

// What a save wrote.
typedef struct IrJitShareSaved {
    uint64_t bytes;   // the file
    uint32_t blocks;  // in it
    uint32_t used;    // of them, the ones this instance used (the pool's): they come first
    uint32_t kept;    // and the ones of the attached file it did not use, kept for a later instance
    uint32_t over;    // left out for the limit: the pool's least used, the file's longest unused
    uint32_t old;     // left out for not having been used for too many saves
} IrJitShareSaved;

// A block of the attached file that no instance used goes after this many saves, if an instance
// other than its maker ever took it; one that only its maker used, after IR_JIT_SHARE_KEEP_NEW. A
// block made where its file is mapped at another address each run (it is keyed by its address when
// its translation cannot move) is of the second kind in every run: a third of an Android boot's
// blocks (refactor/30-persistent-translations.md, section 14).
enum { IR_JIT_SHARE_KEEP_SAVES = 3, IR_JIT_SHARE_KEEP_NEW = 1 };

// Writes the file of `share` for `build` (ir_jit_share_file.h): the pool's blocks, in the order
// they came into it (so a later instance finds them in the order it will want them), then the
// blocks of the attached file that this instance did not take, the most recently used first. The
// file takes no more than `limit` bytes (0: any): over it, the attached file's blocks that this
// instance did not take stay out first, then the pool's own that were found least often, and the
// ones it took from the file last. Returns 0 on success, -1 if there is nothing
// to write or `write_fn` failed.
int ir_jit_share_save(IrJitShare *share,
                      const IrJitShareBuildId *build, uint64_t limit,
                      IrJitShareWriteFn write_fn, void *io_ctx, IrJitShareSaved *saved);

// Attaches `image`, the `bytes` of a file ir_jit_share_save wrote (mapped, or read whole; 8-aligned;
// it stays as it is for as long as `share` is used), for lookups to take blocks from: each when it
// is first wanted, copied into the pool as a publish copies one, its pointers made this process's
// (ir_jit_share_lookup). Only the file's head and tail are read here. A block is checked when it
// is taken (its sizes, its checksum, its guest, one of `guests`, and that guest's helpers); one that
// fails is not taken and is translated again. Before the pool is shared: every process that uses
// the pool has the same file or none. Returns 0, or -1 when the file is not one of `expected_build`
// and this format: `share` then has none.
int ir_jit_share_attach(IrJitShare *share,
                        const IrGuest *const *guests, size_t nguests,
                        const IrJitShareBuildId *expected_build,
                        const void *image, size_t bytes);

// Takes every block of the attached file at once (a test's or a tool's way to read a whole file):
// how many it took.
uint64_t ir_jit_share_take_all(IrJitShare *share);

// Takes `count` link slots for a block about to be published (IrBlock.link_base, ir_jit_fast.h):
// the first of them. The pool's blocks so use different slots of each thread's table, as far as
// the table goes.
uint32_t ir_jit_share_take_links(IrJitShare *share, uint32_t count);

// Number of blocks taken from the attached file so far (0 without one).
uint64_t ir_jit_share_loaded_count(const IrJitShare *share);
// Number of blocks the attached file holds (0 without one).
uint64_t ir_jit_share_file_blocks(const IrJitShare *share);

// Snapshot counters from the shared header for diagnostics and tests.
void ir_jit_share_stats(const IrJitShare *share,
                        uint64_t *out_published, uint64_t *out_hits,
                        size_t *out_meta_used, size_t *out_code_used);

#endif

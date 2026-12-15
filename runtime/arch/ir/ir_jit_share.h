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

#include <stddef.h>
#include <stdint.h>

typedef void (*IrJitShareBlockFn)(void *state, const IrMemory *mem, IrExit *exit,
                                  uint64_t *values, IrJitFastCtx *fast);
typedef int (*IrJitShareEmitFn)(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);

typedef struct IrJitShareExecOps {
    void *ctx;
    void (*begin_write)(void *ptr, size_t len, void *ctx);
    void (*end_write)(void *ptr, size_t used, void *ctx);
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
    uint32_t code_bytes;
    uint32_t orig_len;
    const uint8_t *orig_code;
    IrBlock block;
} IrJitSharedEntry;

typedef struct IrJitShare {
    uint8_t *meta_buf;
    size_t meta_cap;
    uint8_t *code_buf;
    size_t code_cap;
    IrJitShareExecOps exec_ops;
} IrJitShare;

// Initializes a fresh shared cache over `meta_buf[0..meta_cap)` and `code_buf[0..code_cap)`
// (both must be 16-byte aligned and at least 512 KiB / 64 KiB respectively).
// Returns 0 on success, -1 on invalid arguments.
int ir_jit_share_init(IrJitShare *share,
                      uint8_t *meta_buf, size_t meta_cap,
                      uint8_t *code_buf, size_t code_cap,
                      const IrJitShareExecOps *exec_ops);

// Wait-free lookup of `probe_key` (with guest byte verification against `host` across
// all ranges of the cached block). Returns the immutable shared entry on hit, else NULL.
const IrJitSharedEntry *ir_jit_share_lookup(const IrJitShare *share,
                                            const IrCacheHost *host,
                                            const IrJitShareKey *probe_key);

// Validates that every range of `src_block` belongs to the same read-only file mapping
// as `key0`, packs a self-contained copy of `src_block` + `orig_code` into `meta_buf`,
// emits native code into `code_buf` using `&entry->block`, and atomically publishes it.
// Returns the published entry on success, or NULL if ineligible / contended / full.
const IrJitSharedEntry *ir_jit_share_publish(IrJitShare *share,
                                             const IrCacheHost *host,
                                             IrJitShareKeyFn key_fn, void *key_ctx,
                                             const IrJitShareKey *key0,
                                             const IrBlock *src_block,
                                             const uint8_t *orig_code, size_t orig_len,
                                             IrJitShareEmitFn emit_fn);

// Snapshot counters from the shared header for diagnostics and tests.
void ir_jit_share_stats(const IrJitShare *share,
                        uint64_t *out_published, uint64_t *out_hits,
                        size_t *out_meta_used, size_t *out_code_used);

#endif

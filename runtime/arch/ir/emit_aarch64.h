#ifndef ELF_RUNTIME_ARCH_IR_EMIT_AARCH64_H
#define ELF_RUNTIME_ARCH_IR_EMIT_AARCH64_H

// Native AArch64 JIT backend for IrBlock (refactor/56-host-emit.md, M2).
//
// Compiles a well-formed straight-line SSA IrBlock into position-independent AArch64 machine code
// using arch/emit/aarch64_asm.h. Knows no guest architecture and no host OS: memory accesses use
// the same IrMemory contract (linear fast path + paged/callback fallback) and produce the same
// IrExit as ir_interp_exec.

#include "ir.h"
#include "ir_interp.h"
#include "ir_jit_fast.h"

#include <stddef.h>
#include <stdint.h>

// Entry signature of a compiled AArch64 block:
//   state  : guest state buffer (layout block->guest)
//   mem    : guest memory descriptor (linear direct path or paged/callbacks)
//   exit   : filled with how the block left (same contract as ir_interp_exec)
//   values : caller-provided scratch array of at least (2 * block->nops) uint64_t elements
//            (16 bytes per SSA value to accommodate both scalars and V128).
typedef void (*IrA64Fn)(void *state, const IrMemory *mem, IrExit *exit, uint64_t *values);

// Compiles `block` into `out[0..cap_words)`. On success writes the emitted 32-bit word count to
// `*out_words` and returns 0. Returns -1 on buffer overflow, encoding error, or out-of-memory.
// Note: the compiled code embeds pointers to `block` (for slow-path C helpers) and `IrHelper.fn`,
// so `block` must stay alive while the compiled code is executed.
int ir_a64_emit(const IrBlock *block, uint32_t *out, size_t cap_words, size_t *out_words);

// Fast 5-argument IrJit backend entry (compatible with IrJitEmitFn: bytes in/out):
// activates the inline 256-entry 4 KiB page TLB and 1024-entry direct block-chaining jump table
// via the 5th argument `IrJitFastCtx *fast` (with inner chaining entry at offset IR_JIT_BODY_OFFSET).
int ir_a64_emit_jit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);

// Same as `ir_a64_emit_jit`, additionally recording fixed-width `MOVZ+3xMOVK` relocations for all
// embedded host pointers (`block` metadata and C helper functions) so the emitted machine code can
// be persisted to disk and relocated across ASLR processes (`ir_jit_share_save` / `ir_jit_share_load`).
int ir_a64_emit_jit_reloc(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                          IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs);

#endif

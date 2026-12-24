#ifndef ELF_RUNTIME_ARCH_IR_EMIT_X86_64_H
#define ELF_RUNTIME_ARCH_IR_EMIT_X86_64_H

// Native x86-64 (System V AMD64 ABI) JIT backend for IrBlock (refactor/56-host-emit.md, M4).
//
// Compiles a well-formed straight-line SSA IrBlock into x86-64 machine code using
// arch/emit/x86_64_asm.h. Same IrMemory and IrExit contract as ir_interp_exec and ir_a64_emit.

#include "ir.h"
#include "ir_interp.h"
#include "ir_jit_fast.h"

#include <stddef.h>
#include <stdint.h>

typedef void (*IrX64Fn)(void *state, const IrMemory *mem, IrExit *exit, uint64_t *values);

// Compiles `block` into `out[0..cap_bytes)`. On success writes the emitted byte count to
// `*out_bytes` and returns 0. Returns -1 on buffer overflow, encoding error, or OOM.
int ir_x64_emit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);

// Fast 5-argument IrJit backend entry (compatible with IrJitEmitFn):
// activates the inline 256-entry 4 KiB page TLB and 1024-entry direct block-chaining jump table
// via the 5th argument `IrJitFastCtx *fast` (with inner chaining entry at offset IR_JIT_BODY_OFFSET).
int ir_x64_emit_jit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);

// Same as `ir_x64_emit_jit`, additionally emitting unconditional 10-byte `movabs reg, imm64` for
// all embedded host pointers (`block` metadata and C helper functions) and recording their byte
// offsets for ASLR-safe cross-process cache persistence (`ir_jit_share_save` / `ir_jit_share_load`).
int ir_x64_emit_jit_reloc(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                          IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs);

// Direct-MMU variants for 1:1 identity-mapped 39-bit guest address spaces (e.g. Darwin arm64e on
// Linux x86-64, space.high <= 512 GiB): bypasses the software TLB and emits 39-bit masked direct
// hardware loads/stores (`shl 25; shr 25; mov/movdqu`), relying on the host MMU + SIGSEGV handler
// for page protection and fault delivery. Unlocks caller-saved GPRs across loads and stores.
int ir_x64_emit_jit_direct(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);
int ir_x64_emit_jit_direct_reloc(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes,
                                 IrJitReloc *relocs, size_t max_relocs, size_t *out_nrelocs);

#endif

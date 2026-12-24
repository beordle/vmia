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

typedef void (IR_JIT_ABI *IrX64Fn)(void *state, const IrMemory *mem, IrExit *exit, uint64_t *values);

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

// The code made here of a block whose guest memory is the host's (IrBlock.direct) loads and stores
// at the guest's addresses, and the host's page tables are what checks them. When the host faults at
// `pc`, in the code [code, code + bytes): where the thread goes on, with its registers as they are,
// or 0 when `pc` is no such access. It is the access's own slow path, which does the access again
// through IrMemory and, if the guest may not make it either, leaves the block with the state of
// the instruction, exact. `fast` is what the thread's R15 held (its IrJitFastCtx); `bus`, that the
// fault was a SIGBUS.
uintptr_t ir_x64_direct_fault(uintptr_t pc, uintptr_t code, size_t bytes, uint64_t fast, int bus);

#endif

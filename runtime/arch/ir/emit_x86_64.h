#ifndef ELF_RUNTIME_ARCH_IR_EMIT_X86_64_H
#define ELF_RUNTIME_ARCH_IR_EMIT_X86_64_H

// Native x86-64 (System V AMD64 ABI) JIT backend for IrBlock (refactor/56-host-emit.md, M4).
//
// Compiles a well-formed straight-line SSA IrBlock into x86-64 machine code using
// arch/emit/x86_64_asm.h. Same IrMemory and IrExit contract as ir_interp_exec and ir_a64_emit.

#include "ir.h"
#include "ir_interp.h"

#include <stddef.h>
#include <stdint.h>

typedef void (*IrX64Fn)(void *state, const IrMemory *mem, IrExit *exit, uint64_t *values);

// Compiles `block` into `out[0..cap_bytes)`. On success writes the emitted byte count to
// `*out_bytes` and returns 0. Returns -1 on buffer overflow, encoding error, or OOM.
int ir_x64_emit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes);

#endif

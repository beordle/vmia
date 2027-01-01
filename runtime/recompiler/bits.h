#ifndef ELF_RUNTIME_RECOMPILER_BITS_H
#define ELF_RUNTIME_RECOMPILER_BITS_H

// Which bits of each value of a function somebody uses.
//
// A value has uses that want only some of its bits: `sete r8b` writes the low byte of r8 and so
// "reads" the other 56 bits of what r8 held, but when all that is read of the result is its low
// byte nobody ever wanted those 56. Without this every such instruction makes the register look
// like one the function was handed.
//
// Of a vector it is the bytes that are counted, bit n for byte n (all ones: all of it): a double lies
// in the low 8 of a register's 16, and an instruction that makes one there leaves the others.
//
// The caller says who wants what at the function's edges (what a callee takes, what the function
// gives): it sets those values' bits before the call. Here the operations with an effect are added
// (an address, a stored value's bytes, a condition), and the wants are carried back through the
// operations to a fixed point: through AND with a constant only the constant's bits, through a
// truncation or an extension the narrow type's, through a shift by a constant the bits shifted,
// through an addition every bit up to the highest wanted, through a GET to its writer, through a
// PHI to each of its writers; through anything else all of the operand as soon as any of the
// result.

#include "ssa.h"

// bits[v] of each value v of s (operations, then definitions): on entry the wants of the edges, on
// return every want.
// `aside` (or NULL): by operation, the stores that want nothing of the value stored here: whoever
// knows who reads it there says what of it is wanted.
void rc_bits_run(const RcSsa *s, uint64_t *bits, const uint8_t *aside);

// What the operation k of block b wants of its operand n (0, 1, 2: a, b, c) when `wanted` of its
// own value are wanted. `slots` tells a PUT of a register from one of other bytes of the state.
uint64_t rc_bits_wants(const RcSlots *slots, const IrBlock *b, const IrOp *op, int n, uint64_t wanted);

#endif

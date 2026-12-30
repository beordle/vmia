#ifndef ELF_RUNTIME_ARCH_IR_IR_GUARD_H
#define ELF_RUNTIME_ARCH_IR_IR_GUARD_H

#include "ir.h"

#include <stddef.h>
#include <stdint.h>

// A block of guest code that the guest may write without a system call, for a back end that runs what
// it makes more than once (refactor/39-aot.md, section 11): before anything else the block compares
// the code it was made of with what is there now, and leaves with IR_TRAP_CHANGED (info: `stamp`), the
// state as it was, when it is another. `code` gives the bytes the block was made of, [pc, pc + len)
// at once within one of its runs (IrBlock.ranges); 0, or -1 when it does not have them. The guest
// addresses are read with the bits of `pc_tags` clear. The block's full version (IrBlock.full) is
// guarded alike. What stands for the block as a whole (IrBlock.bulk, native_fn) goes: it is the
// block's operations that are guarded.
//
// 0, or -1: the block is not to be used (no memory, `code` failed, or its code is not all there to read).
int ir_guard_code(IrBlock *b, uint64_t pc_tags, int (*code)(void *ctx, uint64_t pc, unsigned char *out, size_t len),
                  void *ctx, uint64_t stamp);

#endif

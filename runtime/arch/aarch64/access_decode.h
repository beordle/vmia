#ifndef ELF_RUNTIME_ARCH_AARCH64_ACCESS_DECODE_H
#define ELF_RUNTIME_ARCH_AARCH64_ACCESS_DECODE_H

// The guest address a guest instruction that accesses memory names, as the guest computes it from
// its own registers: what an engine reports a fault of translated code at when the host's address
// is not the guest's (a chunked guest window's access of a chunk without a slot, whose host address
// is none of the guest's; arch/window.h). Loads and stores of one register or a pair (every
// addressing mode, register offsets with their extend), LDR literal, exclusives, acquire and
// release, LSE atomics and CAS, LDAPUR and STLUR, SIMD structures (LD1..LD4, ST1..ST4, LDnR) and
// DC ZVA. Everything else (memory tags, SVE, pointer authentication's LDRAA) is not decoded.

#include "store_decode.h"

#include <stdint.h>

// The address the access of `insn`, the guest instruction at guest pc `pc`, starts at, with the
// guest's registers `regs` (SP the guest's; `regs->v` is not read): 0 with *address, or -1 when
// `insn` is no access this decodes. A post-indexed form accesses at its base, a pre-indexed one at
// the base plus its offset; DC ZVA at its register.
int aarch64_access_address(uint32_t insn, uint64_t pc, const AArch64StoreRegs *regs, uint64_t *address);

#endif

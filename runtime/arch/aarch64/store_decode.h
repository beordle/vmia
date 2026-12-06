#ifndef ELF_RUNTIME_ARCH_AARCH64_STORE_DECODE_H
#define ELF_RUNTIME_ARCH_AARCH64_STORE_DECODE_H

// The AArch64 stores a write watch can replay (arch/guest_store.h): the plain stores a JIT writes
// and patches its code with. STR, STRB, STRH, STUR, STTR of general and SIMD&FP registers with an
// unsigned, unscaled, pre- or post-indexed immediate or a register offset, and STP and STNP of
// both. Everything else is refused, and the engine lets the instruction run again on a writable
// page (the way without replay): exclusives, release stores and atomics (their ordering and
// their result register), STGP and the other tag stores, DC ZVA, and SIMD structure stores.

#include "../guest_store.h"

#include <stdint.h>

// The registers the instruction ran with.
typedef struct {
    uint64_t x[31];
    uint64_t sp;
    // v0 to v31, or NULL where the host does not give them: SIMD&FP stores are then refused.
    const unsigned char (*v)[16];
} AArch64StoreRegs;

// Decodes `insn`. 0 with *out filled (length 4; writeback the base register of a pre- or
// post-indexed form, else -1), or -1 when it is not a store this decodes.
int aarch64_store_decode(uint32_t insn, const AArch64StoreRegs *regs, ArchStore *out);

#endif

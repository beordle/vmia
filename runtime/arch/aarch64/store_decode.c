// AArch64 stores for the write watch's replay (store_decode.h).
#include "store_decode.h"

#include <string.h>

static uint64_t base_register(const AArch64StoreRegs *regs, unsigned n) { return n == 31 ? regs->sp : regs->x[n]; }

// The bytes of register `t` a store of `size` bytes writes: a general register (31 is XZR) or a
// SIMD&FP one. -1 without the SIMD&FP registers.
static int register_bytes(const AArch64StoreRegs *regs, int vector, unsigned t, unsigned size, unsigned char *to) {
    if (vector) {
        if (!regs->v) return -1;
        memcpy(to, regs->v[t], size);
        return 0;
    }
    uint64_t value = t == 31 ? 0 : regs->x[t];
    for (unsigned i = 0; i < size; ++i) to[i] = (unsigned char)(value >> (8 * i));
    return 0;
}

static int64_t sign_extend(uint64_t value, unsigned bits) {
    unsigned shift = 64 - bits;
    return (int64_t)(value << shift) >> shift;
}

// Register-offset forms: Rm extended by `option`, then shifted.
static uint64_t extended(uint64_t value, unsigned option) {
    switch (option) {
    case 2: return (uint32_t)value;                    // UXTW
    case 6: return (uint64_t)(int64_t)(int32_t)value;  // SXTW
    default: return value;                             // LSL (UXTX), SXTX
    }
}

int aarch64_store_decode(uint32_t insn, const AArch64StoreRegs *regs, ArchStore *out) {
    unsigned t = insn & 31, n = insn >> 5 & 31, vector = insn >> 26 & 1;
    *out = (ArchStore){.length = 4, .writeback = -1};
    if ((insn & 0x3a000000u) == 0x28000000u) {
        // Load/store pair: opc 101 V 0 idx L imm7 Rt2 Rn Rt.
        unsigned opc = insn >> 30, index = insn >> 23 & 3, t2 = insn >> 10 & 31;
        if (insn >> 22 & 1) return -1; // a load
        unsigned scale;
        if (vector) {
            if (opc == 3) return -1;
            scale = 2 + opc;
        } else {
            if (opc & 1) return -1; // STGP, or LDPSW's encoding
            scale = 2 + (opc >> 1);
        }
        unsigned size = 1u << scale;
        int64_t offset = sign_extend(insn >> 15 & 0x7f, 7) * (int64_t)size;
        uint64_t base = base_register(regs, n);
        uint64_t address = index == 1 ? base : base + (uint64_t)offset; // post-index stores at the base
        if (register_bytes(regs, (int)vector, t, size, out->bytes) ||
            register_bytes(regs, (int)vector, t2, size, out->bytes + size))
            return -1;
        out->address = address;
        out->size = 2 * size;
        if (index == 1 || index == 3) {
            out->writeback = (int)n;
            out->writeback_value = base + (uint64_t)offset;
        }
        return 0;
    }
    if ((insn & 0x3b000000u) != 0x38000000u && (insn & 0x3b000000u) != 0x39000000u) return -1;
    // Load/store register: size 111 V 0x opc ...
    unsigned size_field = insn >> 30, opc = insn >> 22 & 3, size;
    if (vector) {
        if (opc == 0) size = 1u << size_field;
        else if (opc == 2 && size_field == 0) size = 16; // STR Qt
        else return -1;
    } else {
        if (opc != 0) return -1; // loads, PRFM
        size = 1u << size_field;
    }
    uint64_t base = base_register(regs, n), address;
    if (insn >> 24 & 1) {
        // Unsigned immediate, scaled by the size.
        address = base + (uint64_t)(insn >> 10 & 0xfff) * size;
    } else if (insn >> 21 & 1) {
        // Register offset: Rm option S 10.
        if ((insn >> 10 & 3) != 2) return -1;
        unsigned option = insn >> 13 & 7;
        if (!(option & 2)) return -1; // UXTB, UXTH and the like are reserved here
        unsigned m = insn >> 16 & 31;
        uint64_t offset = extended(m == 31 ? 0 : regs->x[m], option); // Rm 31 is XZR here
        if (insn >> 12 & 1) offset <<= __builtin_ctz(size);
        address = base + offset;
    } else {
        // imm9: STUR (00), post-index (01), STTR (10), pre-index (11).
        int64_t offset = sign_extend(insn >> 12 & 0x1ff, 9);
        unsigned form = insn >> 10 & 3;
        if (form == 2 && vector) return -1; // no unprivileged SIMD&FP stores
        address = form == 1 ? base : base + (uint64_t)offset;
        if (form == 1 || form == 3) {
            out->writeback = (int)n;
            out->writeback_value = base + (uint64_t)offset;
        }
    }
    if (register_bytes(regs, (int)vector, t, size, out->bytes)) return -1;
    out->address = address;
    out->size = size;
    return 0;
}

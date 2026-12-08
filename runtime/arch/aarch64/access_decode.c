// The address a guest memory access names (access_decode.h).
#include "access_decode.h"

static uint64_t base_of(const AArch64StoreRegs *regs, unsigned n) { return n == 31 ? regs->sp : regs->x[n]; }

static int64_t sign_extend(uint64_t value, unsigned bits) {
    unsigned shift = 64 - bits;
    return (int64_t)(value << shift) >> shift;
}

int aarch64_access_address(uint32_t insn, uint64_t pc, const AArch64StoreRegs *regs, uint64_t *address) {
    unsigned n = insn >> 5 & 31, vector = insn >> 26 & 1;
    uint64_t base = base_of(regs, n);
    if ((insn & 0xffffffe0u) == 0xd50b7420u) { // DC ZVA, Xt
        unsigned t = insn & 31;
        *address = t == 31 ? 0 : regs->x[t];
        return 0;
    }
    if ((insn & 0x3a000000u) == 0x28000000u) {
        // Load/store pair: opc 101 V 0 idx L imm7 Rt2 Rn Rt; post-indexed (idx 01) at the base.
        unsigned opc = insn >> 30, index = insn >> 23 & 3, load = insn >> 22 & 1;
        unsigned scale = vector ? 2 + opc : !load && opc == 1 ? 4 : 2 + (opc >> 1); // STGP: granules
        int64_t offset = sign_extend(insn >> 15 & 0x7f, 7) * (INT64_C(1) << scale);
        *address = index == 1 ? base : base + (uint64_t)offset;
        return 0;
    }
    if ((insn & 0x3a000000u) == 0x38000000u) {
        // Load/store register: size 111 V 0x opc ...
        unsigned size = insn >> 30, opc = insn >> 22 & 3;
        unsigned scale = vector && (opc & 2) ? 4 : size;
        if (insn >> 24 & 1) { // unsigned immediate, scaled
            *address = base + ((uint64_t)(insn >> 10 & 0xfff) << scale);
            return 0;
        }
        unsigned op4 = insn >> 10 & 3;
        if (!(insn >> 21 & 1)) { // unscaled, post-indexed, unprivileged, pre-indexed
            *address = op4 == 1 ? base : base + (uint64_t)sign_extend(insn >> 12 & 0x1ff, 9);
            return 0;
        }
        if (op4 == 0) { // LSE atomics, SWP, LDAPR: [Xn]
            *address = base;
            return 0;
        }
        if (op4 != 2) return -1; // LDRAA, LDRAB
        // Register offset: Rm (31: XZR) extended by option, shifted by the size when S.
        unsigned m = insn >> 16 & 31, option = insn >> 13 & 7, shift = insn >> 12 & 1 ? scale : 0;
        uint64_t index_value = m == 31 ? 0 : regs->x[m];
        if (option == 2) index_value = (uint32_t)index_value;                           // UXTW
        else if (option == 6) index_value = (uint64_t)(int64_t)(int32_t)index_value;    // SXTW
        else if (option != 3 && option != 7) return -1;                                 // not LSL, SXTX
        *address = base + (index_value << shift);
        return 0;
    }
    if ((insn & 0x3b000000u) == 0x18000000u) { // LDR literal
        *address = pc + (uint64_t)(sign_extend(insn >> 5 & 0x7ffff, 19) * 4);
        return 0;
    }
    if ((insn & 0x3f000000u) == 0x08000000u || // exclusives, acquire and release, CAS, CASP
        (insn & 0xbe000000u) == 0x0c000000u) { // SIMD structures, post-indexed ones at the base
        *address = base;
        return 0;
    }
    if ((insn & 0x3f200c00u) == 0x19000000u) { // LDAPUR, STLUR
        *address = base + (uint64_t)sign_extend(insn >> 12 & 0x1ff, 9);
        return 0;
    }
    return -1;
}

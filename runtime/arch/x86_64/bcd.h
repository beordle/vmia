#ifndef ELF_RUNTIME_ARCH_X86_64_BCD_H
#define ELF_RUNTIME_ARCH_X86_64_BCD_H

// DAA (27), DAS (2F), AAA (37), AAS (3F), AAM imm8 (D4) and AAD imm8 (D5): 32-bit code's decimal
// adjustments, which 64-bit mode does not have, so the engine carries them out
// (engine/shadow/x86_64_system.c). What the SDM defines is its pseudocode. The flags it leaves
// undefined are each vendor's, measured over every input (tests/linux/compat.c, case bcd, and
// tests/linux/bcd_flags.py; refactor/37-ir.md, 11.6):
//
//   - Intel's (a Xeon): DAA and DAS clear OF; AAA and AAS clear OF and set SF, ZF and PF by the AL
//     they leave; AAM clears CF, AF and OF; AAD sets them as its addition AL + AH * imm8 does.
//   - AMD's (Zen 4c): DAA and DAS set OF as the addition or subtraction of their whole adjustment
//     (6, 0x60 or 0x66) to AL does; AAA and AAS set SF, ZF, PF and OF as the 16-bit AX + 0x106 or
//     AX - 0x106 does (AX itself when they do not adjust: OF 0), before AL's high half is cleared;
//     AAM and AAD as Intel's.

#include <stdint.h>

enum {
    X86_BCD_CF = 0x1, X86_BCD_PF = 0x4, X86_BCD_AF = 0x10, X86_BCD_ZF = 0x40, X86_BCD_SF = 0x80, X86_BCD_OF = 0x800,
    X86_BCD_FLAGS = 0x8d5,
};

static inline uint32_t x86_bcd_parity(uint32_t value) { return __builtin_popcount(value & 0xffu) & 1 ? 0 : X86_BCD_PF; }

// SF, ZF and PF of an 8-bit (bits 8) or 16-bit (bits 16) result.
static inline uint32_t x86_bcd_result_flags(uint32_t value, unsigned bits) {
    uint32_t mask = bits == 16 ? 0xffffu : 0xffu;
    return (value >> (bits - 1) & 1 ? X86_BCD_SF : 0) | ((value & mask) == 0 ? X86_BCD_ZF : 0) | x86_bcd_parity(value);
}

// Carries out `op` with `imm` (AAM's and AAD's base) on AX and the arithmetic flags of `*flags`,
// as a CPU of AMD's (`amd`) or Intel's does. Returns -1 for AAM with base 0 (#DE: nothing
// changes), else 0.
static inline int x86_bcd(uint8_t op, uint8_t imm, int amd, uint16_t *ax, uint32_t *flags) {
    uint32_t in = *flags, out = 0;
    uint8_t al = (uint8_t)*ax, ah = (uint8_t)(*ax >> 8);
    int cf = (in & X86_BCD_CF) != 0, af = (in & X86_BCD_AF) != 0;
    switch (op) {
    case 0x27: case 0x2f: { // DAA, DAS
        int sub = op == 0x2f;
        uint8_t old = al, delta = 0;
        int new_cf = 0;
        if ((al & 0x0fu) > 9 || af) {
            al = (uint8_t)(sub ? al - 6 : al + 6);
            new_cf = cf || (sub ? old < 6 : old > 0xf9);
            delta = 6;
            out |= X86_BCD_AF;
        }
        if (old > 0x99 || cf) {
            al = (uint8_t)(sub ? al - 0x60 : al + 0x60);
            new_cf = 1;
            delta = (uint8_t)(delta + 0x60);
        }
        out |= (new_cf ? X86_BCD_CF : 0) | x86_bcd_result_flags(al, 8);
        if (amd && ((sub ? (old ^ delta) : ~(old ^ delta)) & (old ^ al) & 0x80u)) out |= X86_BCD_OF;
        *ax = (uint16_t)((*ax & 0xff00u) | al);
        break;
    }
    case 0x37: case 0x3f: { // AAA, AAS: AX + 0x106 or AX - 0x106 when the low digit is over 9 or AF
        int sub = op == 0x3f, adjust = (al & 0x0fu) > 9 || af;
        uint16_t old = *ax, delta = adjust ? 0x106u : 0;
        uint16_t sum = (uint16_t)(sub ? old - delta : old + delta);
        if (adjust) out |= X86_BCD_AF | X86_BCD_CF;
        if (amd) {
            out |= x86_bcd_result_flags(sum, 16);
            if ((sub ? (old ^ delta) : ~(old ^ delta)) & (old ^ sum) & 0x8000u) out |= X86_BCD_OF;
        } else {
            out |= x86_bcd_result_flags(sum & 0x0fu, 8);
        }
        *ax = (uint16_t)(sum & 0xff0fu);
        break;
    }
    case 0xd4: // AAM
        if (!imm) return -1;
        *ax = (uint16_t)((al / imm) << 8 | (al % imm));
        out |= x86_bcd_result_flags(al % imm, 8);
        break;
    default: { // AAD (D5): CF, AF and OF are those of the addition AL + AH * imm8
        uint8_t product = (uint8_t)(ah * imm), sum = (uint8_t)(al + product);
        out |= x86_bcd_result_flags(sum, 8);
        if (al + product > 0xff) out |= X86_BCD_CF;
        if ((al ^ product ^ sum) & 0x10u) out |= X86_BCD_AF;
        if (~(al ^ product) & (al ^ sum) & 0x80u) out |= X86_BCD_OF;
        *ax = sum;
        break;
    }
    }
    *flags = (in & ~(uint32_t)X86_BCD_FLAGS) | out;
    return 0;
}

#endif

// 32-bit code lowered to 64-bit code (compat.h).

#include "compat.h"

#include <string.h>

static unsigned modrm_reg_field(const X86Decoded *d) { return (d->modrm >> 3) & 7u; }
static int has_memory_operand(const X86Decoded *d) { return d->has_modrm && (d->modrm >> 6) != 3; }

X86CompatKind x86_compat_kind(const X86Decoded *d) {
    if (d->has_vex) return d->has_vex != 4 && d->map == 1 && d->opcode == 0x77u ? X86_COMPAT_VZERO : X86_COMPAT_PLAIN;
    uint8_t op = d->opcode;
    if (d->map == 1) {
        unsigned group = modrm_reg_field(d);
        // FXSAVE, FXRSTOR, XSAVE, XSAVEOPT (0F AE /0 /1 /4 /6), XSAVEC (0F C7 /4); XRSTOR is a
        // system instruction (x86_insn_system), which the engine makes 32-bit code's there.
        if (has_memory_operand(d) && !d->has_66 && d->pp != X86_PP_F3 && d->pp != X86_PP_F2 &&
            ((op == 0xaeu && (group <= 1 || group == 4 || group == 6)) || (op == 0xc7u && group == 4)))
            return X86_COMPAT_EMULATED;
        if (op == 0xa0u || op == 0xa8u) return X86_COMPAT_EMULATED; // PUSH FS, PUSH GS
        if (op >= 0x80u && op <= 0x8fu) return d->has_66 ? X86_COMPAT_INVALID : X86_COMPAT_JCC;
        if (op == 0x05u || op == 0x07u) return X86_COMPAT_INVALID; // SYSCALL, SYSRET: #UD outside 64-bit mode
        if (op == 0xb2u) return X86_COMPAT_EMULATED;              // LSS
        if (op == 0xa1u || op == 0xa9u) return X86_COMPAT_SYSTEM; // POP FS, POP GS
        if ((op == 0xb4u || op == 0xb5u) && has_memory_operand(d)) return X86_COMPAT_SYSTEM; // LFS, LGS
        return X86_COMPAT_PLAIN;
    }
    if (d->map != 0) return X86_COMPAT_PLAIN;
    // A 16-bit stack operation or branch (66 prefix): not one the translator runs.
    int sixteen = d->has_66;
    switch (op) {
    case 0x06: case 0x0e: case 0x16: case 0x1e: case 0x07: case 0x17: case 0x1f: // PUSH and POP ES CS SS DS
        return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_EMULATED;
    case 0x27: case 0x2f: case 0x37: case 0x3f: case 0xd4: case 0xd5: case 0xd6: case 0xce:
    case 0x62: case 0x63: case 0xc4: case 0xc5:
        return X86_COMPAT_EMULATED; // DAA DAS AAA AAS AAM AAD SALC INTO BOUND ARPL LES LDS
    case 0x8c: case 0x8e: case 0x9a: case 0xca: case 0xcb: case 0xcf: case 0xea:
        return X86_COMPAT_SYSTEM; // MOV of a segment register, CALL and JMP ptr16:32, RETF, IRET
    case 0x60: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_PUSHA;
    case 0x61: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_POPA;
    case 0x68: case 0x6a: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_PUSH_IMM;
    // The register forms of POP r/m (8F /0) and PUSH r/m (FF /6) are POP and PUSH of the register
    // (JITs such as V8's emit them): the emitter takes the register from ModRM.
    case 0x8f:
        if (modrm_reg_field(d) != 0 || sixteen) return X86_COMPAT_INVALID;
        return has_memory_operand(d) ? X86_COMPAT_POP_MEM : X86_COMPAT_POP_REG;
    case 0x9c: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_PUSHF;
    case 0x9d: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_POPF;
    case 0xc8: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_ENTER; // the emitter emulates a nesting level
    case 0xc9: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_LEAVE;
    case 0xc2: case 0xc3: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_RET;
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: return X86_COMPAT_LOOP;
    case 0xe8: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_CALL_REL;
    case 0xe9: case 0xeb: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_JMP_REL;
    case 0xff:
        switch (modrm_reg_field(d)) {
        case 2: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_CALL_RM;
        case 3: case 5: return has_memory_operand(d) ? X86_COMPAT_SYSTEM : X86_COMPAT_PLAIN;
        case 4: return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_JMP_RM;
        case 6:
            if (sixteen) return X86_COMPAT_INVALID;
            return has_memory_operand(d) ? X86_COMPAT_PUSH_MEM : X86_COMPAT_PUSH_REG;
        default: return X86_COMPAT_PLAIN; // INC, DEC; /3 and /5 (far) are system instructions
        }
    default:
        if (op >= 0x50u && op <= 0x57u) return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_PUSH_REG;
        if (op >= 0x58u && op <= 0x5fu) return sixteen ? X86_COMPAT_INVALID : X86_COMPAT_POP_REG;
        if (op >= 0x70u && op <= 0x7fu) return X86_COMPAT_JCC;
        return X86_COMPAT_PLAIN;
    }
}

// Whether the instruction addresses memory other than through ModRM: the string instructions,
// XLAT, MASKMOVQ and MASKMOVDQU (through EDI). Those take the address-size prefix too.
static int implicit_memory(const X86Decoded *d) {
    if (d->has_vex) return d->map == 1 && d->opcode == 0xf7u; // VMASKMOVDQU
    if (d->map == 1) return d->opcode == 0xf7u;
    uint8_t op = d->opcode;
    return d->map == 0 && ((op >= 0xa4u && op <= 0xa7u) || (op >= 0xaau && op <= 0xafu) || op == 0xd7u ||
                           (op >= 0x6cu && op <= 0x6fu));
}

// Whether the W bit of a VEX or EVEX instruction makes a general register operand 64-bit: its W1 form
// is 64-bit mode's alone, and 32-bit code ignores W there (the operation is the W0 one). Elsewhere
// W chooses what 32-bit code has too (PS or PD, D or Q elements).
static int w_widens_gpr(const X86Decoded *d) {
    int evex = d->has_vex == 4, f2_f3 = d->pp == X86_PP_F2 || d->pp == X86_PP_F3;
    switch (d->map) {
    case 1:
        switch (d->opcode) {
        case 0x6e: case 0x7e: return d->pp == X86_PP_66;          // VMOVD xmm, r/m32 and r/m32, xmm
        case 0x2a: case 0x2c: case 0x2d: return f2_f3;            // VCVTSI2SS/SD, VCVT(T)SS/SD2SI
        case 0x78: case 0x79: case 0x7b: return evex && f2_f3;    // VCVT(T)SS/SD2USI, VCVTUSI2SS/SD
        default: return 0;
        }
    case 2: // ANDN, BLSR/BLSMSK/BLSI, BZHI/PEXT/PDEP, MULX, BEXTR/SHLX/SARX/SHRX
        return !evex && d->opcode >= 0xf2 && d->opcode <= 0xf7 && d->opcode != 0xf4;
    case 3:
        if (d->opcode == 0xf0) return !evex;                      // RORX
        return (d->opcode == 0x16 || d->opcode == 0x22) && d->pp == X86_PP_66; // VPEXTRD, VPINSRD
    default:
        return 0;
    }
}

int x86_compat_invalid_on_amd(const X86Decoded *d) {
    return d->has_vex == 3 && d->map == 3 && (d->ext & 8u) && d->pp == X86_PP_66 &&
           (d->opcode == 0x16u || d->opcode == 0x22u);
}

int x86_compat_lower(const unsigned char *raw, const X86Decoded *d, unsigned char out[16], X86Decoded *lowered) {
    if (x86_compat_kind(d) != X86_COMPAT_PLAIN) return -1;
    unsigned char bytes[20];
    size_t n = 0;
    // Legacy prefixes; of the segment overrides only the effective fs or gs, which the translator
    // rewrites (the others have base 0 here as there).
    for (size_t i = 0; i < d->prefix_end; ++i) {
        uint8_t b = raw[i];
        int segment = b == 0x26u || b == 0x2eu || b == 0x36u || b == 0x3eu || b == 0x64u || b == 0x65u;
        if (segment && !(b == 0x64u && d->has_fs) && !(b == 0x65u && d->has_gs)) continue;
        bytes[n++] = b;
    }
    int moffs = !d->has_vex && d->map == 0 && d->opcode >= 0xa0u && d->opcode <= 0xa3u;
    if (has_memory_operand(d) || implicit_memory(d) || moffs) bytes[n++] = 0x67u;

    const unsigned char *lead = raw + d->prefix_end;
    if (moffs) {
        // A0 mov al, [moffs] / A1 mov eax / A2 mov [moffs], al / A3 mov [moffs], eax:
        // 8A / 8B / 88 / 89 with ModRM 00 000 100 and SIB 25: no base, no index, disp32.
        static const uint8_t forms[4] = {0x8au, 0x8bu, 0x88u, 0x89u};
        bytes[n++] = forms[d->opcode - 0xa0u];
        bytes[n++] = 0x04u;
        bytes[n++] = 0x25u;
        memcpy(bytes + n, raw + d->imm_pos, 4);
        n += 4;
    } else if (!d->has_vex && d->map == 0 && d->opcode >= 0x40u && d->opcode <= 0x4fu) {
        bytes[n++] = 0xffu; // INC r32 (FF /0), DEC r32 (FF /1)
        bytes[n++] = (uint8_t)(0xc0u | (d->opcode & 8u) | (d->opcode & 7u));
    } else {
        size_t opcode_start = d->opcode_pos;
        if (d->has_vex == 2) {
            bytes[n++] = lead[0];
            bytes[n++] = lead[1] | 0x40u; // vvvv < 8: 32-bit code ignores its top bit
        } else if (d->has_vex == 3) {
            bytes[n++] = lead[0];
            bytes[n++] = lead[1] | 0xe0u; // R, X, B clear (inverted)
            bytes[n++] = (lead[2] | 0x40u) & (w_widens_gpr(d) ? 0x7fu : 0xffu);
        } else if (d->has_vex == 4) {
            bytes[n++] = lead[0];
            bytes[n++] = lead[1] | 0xf0u; // R, X, B, R' clear
            bytes[n++] = (lead[2] | 0x40u) & (w_widens_gpr(d) ? 0x7fu : 0xffu);
            bytes[n++] = lead[3] | 0x08u; // V' clear
        }
        // The opcode bytes, with 82 as 80 (its 64-bit mode is #UD).
        size_t opcode_end = d->has_modrm ? d->modrm_pos : d->imm_pos;
        for (size_t i = opcode_start; i < opcode_end; ++i)
            bytes[n++] = (i == d->opcode_pos && !d->has_vex && d->map == 0 && raw[i] == 0x82u) ? 0x80u : raw[i];
        if (d->has_modrm) {
            uint8_t mod = d->modrm >> 6, rm = d->modrm & 7u;
            if (mod == 0 && rm == 5 && !d->has_sib) {
                bytes[n++] = (uint8_t)((d->modrm & 0x38u) | 4u); // [disp32] through a SIB
                bytes[n++] = 0x25u;
            } else {
                bytes[n++] = d->modrm;
                if (d->has_sib) bytes[n++] = d->sib;
            }
            memcpy(bytes + n, raw + d->disp_pos, d->disp_size);
            n += d->disp_size;
        }
        memcpy(bytes + n, raw + d->imm_pos, d->imm_size);
        n += d->imm_size;
    }
    if (n > 15) return -1;
    memcpy(out, bytes, n);
    if (x86_decode_like(out, n, lowered, d) || lowered->len != n) return -1;
    return 0;
}

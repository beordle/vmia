// The decoder (decode.h). It knows each opcode's operands from the two tables below and the
// prefixes; for VEX, XOP and EVEX the map decides.

#include "decode.h"

#include <string.h>

// Operand descriptor flags for 1-byte and 0F 2-byte opcode tables.
enum {
    F_NONE = 0,
    F_MODRM = 1 << 0,
    F_IMM8 = 1 << 1,
    F_IMM16 = 1 << 2,
    F_IMM32 = 1 << 3,   // imm32 (or imm16 if 66 without REX.W)
    F_IMM64 = 1 << 4,   // imm64 if REX.W, imm16 if 66, else imm32 (MOV r, imm)
    F_MOFFS = 1 << 5,   // 64-bit moffs (32-bit if 67)
    F_GRP3 = 1 << 6,    // F6/F7: /0 and /1 take imm8 or imm32/16
    F_ENTER = 1 << 7,   // C8: imm16 + imm8
};

static const uint8_t op1_flags[256] = {
    // 00..0F
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    // 10..1F
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    // 20..2F
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    // 30..3F
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM32, F_NONE, F_NONE,
    // 40..4F (REX)
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    // 50..5F (PUSH/POP reg)
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    // 60..6F
    F_NONE, F_NONE, F_MODRM, F_MODRM, F_NONE, F_NONE, F_NONE, F_NONE,
    F_IMM32, F_MODRM | F_IMM32, F_IMM8, F_MODRM | F_IMM8, F_NONE, F_NONE, F_NONE, F_NONE,
    // 70..7F (Jcc rel8)
    F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8,
    F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8,
    // 80..8F
    F_MODRM | F_IMM8, F_MODRM | F_IMM32, F_MODRM | F_IMM8, F_MODRM | F_IMM8,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 90..9F
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    // A0..AF
    F_MOFFS, F_MOFFS, F_MOFFS, F_MOFFS, F_NONE, F_NONE, F_NONE, F_NONE,
    F_IMM8, F_IMM32, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    // B0..BF
    F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8,
    F_IMM64, F_IMM64, F_IMM64, F_IMM64, F_IMM64, F_IMM64, F_IMM64, F_IMM64,
    // C0..CF
    F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_IMM16, F_NONE,
    F_NONE, F_NONE, F_MODRM | F_IMM8, F_MODRM | F_IMM32,
    F_ENTER, F_NONE, F_IMM16, F_NONE, F_NONE, F_IMM8, F_NONE, F_NONE,
    // D0..DF
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_IMM8, F_IMM8, F_NONE, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // E0..EF
    F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8, F_IMM8,
    F_IMM32, F_IMM32, F_NONE, F_IMM8, F_NONE, F_NONE, F_NONE, F_NONE,
    // F0..FF
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_MODRM | F_GRP3, F_MODRM | F_GRP3,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_MODRM, F_MODRM,
};

static const uint8_t op2_flags[256] = {
    // 0F 00..0F
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_NONE, F_NONE, F_NONE, F_NONE,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_MODRM, F_NONE, F_MODRM | F_IMM8,
    // 0F 10..1F (SSE/AVX mov, nop)
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F 20..2F
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_NONE, F_NONE, F_NONE, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F 30..3F (38/3A handled explicitly)
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    // 0F 40..4F (CMOVcc)
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F 50..5F (SSE FP)
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F 60..6F (SSE/MMX)
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F 70..7F (7A and 7B only exist in EVEX: VCVTUDQ2PD, VCVTUSI2SD and their kin)
    F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_MODRM | F_IMM8,
    F_MODRM, F_MODRM, F_MODRM, F_NONE,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F 80..8F (Jcc rel32)
    F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32,
    F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32, F_IMM32,
    // 0F 90..9F (SETcc)
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F A0..AF
    F_NONE, F_NONE, F_NONE, F_MODRM, F_MODRM | F_IMM8, F_MODRM, F_NONE, F_NONE,
    F_NONE, F_NONE, F_NONE, F_MODRM, F_MODRM | F_IMM8, F_MODRM, F_MODRM, F_MODRM,
    // 0F B0..BF (CMPXCHG, MOVZX, MOVSX, BSF/BSR, BT*)
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM | F_IMM8, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F C0..CF (XADD, CMPPS/PD, PEXTRW, SHUFPS/PD, BSWAP)
    F_MODRM, F_MODRM, F_MODRM | F_IMM8, F_MODRM,
    F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_MODRM,
    F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_NONE,
    // 0F D0..DF
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F E0..EF
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    // 0F F0..FF
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
    F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
};


int x86_is_legacy_prefix(uint8_t b) {
    return b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 ||
           b == 0x64 || b == 0x65 || b == 0x66 || b == 0x67;
}

// Whether the bytes at `buf` start an XOP prefix rather than POP r/m (8F /0), on an AMD CPU
// (X86_DECODE_AS_AMD): XOP's map field, where POP has the low bits of its ModRM, is 8, 9 or 10. With
// another map an AMD CPU raises #UD; the length is then POP's. An Intel CPU has no XOP: all of 8F
// is POP r/m there, and with any reg but 0 (which XOP's maps all have) #UD at POP's length. The
// byte after 8F decides, whatever follows it: bytes that end before an XOP instruction does make it
// cut short (decode), never POP, so that the bytes up to the end of a page or a 15-byte window
// decode as the whole block's do (the shadow engine decodes an instruction both ways:
// X86_SYSTEM_FETCH).
static int is_xop(const unsigned char *buf, size_t max_len, unsigned mode) {
    return (mode & X86_DECODE_AS_AMD) && max_len > 1 && buf[0] == 0x8fu && (buf[1] & 0x1fu) >= 8 &&
           (buf[1] & 0x1fu) <= 10;
}

// Takes the register fields of a three-byte VEX, XOP or EVEX prefix: `rxb` is the byte with the
// inverted R, X and B in bits 7 to 5, `wvvvv` the one with W in bit 7 and the inverted vvvv in
// bits 6 to 3.
static void decode_vex_fields(X86Decoded *d, uint8_t rxb, uint8_t wvvvv) {
    d->ext = (uint8_t)((((unsigned)~rxb >> 5) & 7u) | ((wvvvv >> 4) & 8u));
    d->vvvv = (uint8_t)(((unsigned)~wvvvv >> 3) & 15u);
    d->pp = wvvvv & 3u;
    d->vl = (wvvvv >> 2) & 1u; // VEX's and XOP's L; EVEX keeps its vector length elsewhere
}

// Whether the instruction addresses memory other than through ModRM, with a segment override
// that applies to that operand: MOV with moffs, the string instructions, XLAT, MASKMOVQ and
// (V)MASKMOVDQU, MONITOR, MONITORX and CLZERO. The fs: rewrite (emit_segment_rewritten) only
// handles a ModRM memory operand: 64-bit code's MOV moffs, string instructions and XLAT with an FS
// or GS prefix go to the engine (X86_SYSTEM_SEGMENT_STRING), the rest are not translated with one.
static int has_implicit_memory_operand(const X86Decoded *d) {
    if (d->has_vex == 4 || d->map > 1) return 0;
    if (d->map == 1)
        return d->opcode == 0xf7u ||
               (d->opcode == 0x01u && (d->modrm == 0xc8u || d->modrm == 0xfau || d->modrm == 0xfcu));
    if (d->has_vex) return 0;
    uint8_t op = d->opcode;
    return (op >= 0xa0u && op <= 0xa7u) || (op >= 0xaau && op <= 0xafu) || (op >= 0x6cu && op <= 0x6fu) ||
           op == 0xd7u;
}

// The length of an instruction is the CPU's first decision, before whether it is valid: one
// longer than 15 bytes is #GP(0) whatever its opcode, and one cut short by memory the CPU cannot
// fetch is a page fault there, also where the bytes it has are no instruction. So decode() goes on
// through an instruction it knows to be invalid (`invalid`) to its end, as the CPU's length decoder
// does, and says so last. Where that length is not the SDM's, it is what an Intel CPU's is (Xeon,
// measured with prefixes before each until #UD became #GP; refactor/37-ir.md, section 3.2):
//   - a VEX or EVEX prefix whose map field has its low two bits 0 (maps 0, 4, 8, ...): 2 bytes, the
//     prefix's first two; with 1 or 2 there a ModRM follows the opcode, with 3 a ModRM and an imm8;
//   - an EVEX prefix with a bit that must be 0 set (APX's, in P0) or one that must be 1 clear (P1):
//     its length as if it had not;
//   - a REX before VEX or EVEX: the REX, then the VEX instruction's length;
//   - 8F with an XOP map after it (8 to 10): POP r/m's, #UD as its reg is not 0. An Intel CPU has no
//     XOP; an AMD one's is a prefix (is_xop), which the decoder takes only for a guest of AMD's
//     (X86_DECODE_AS_AMD), and not after a REX, where it keeps POP's (not measured on AMD);
//   - AAM and AAD (D4, D5) in 64-bit mode: with their imm8; VIA's PadLock (0F A6, 0F A7): a ModRM;
//     0F 39 and 0F 3B: 4 and 5 bytes, as 0F 38 and 0F 3A with a ModRM that has no displacement.

// decode's result when `max_len` bytes end before the instruction does.
enum { CUT = X86_DECODE_CUT };

static int decode(const unsigned char *buf, size_t max_len, X86Decoded *d, unsigned mode) {
    memset(d, 0, sizeof(*d));
    int compat = (mode & X86_DECODE_AS_COMPAT) != 0;
    d->compat = (uint8_t)compat;
    d->amd = (mode & X86_DECODE_AS_AMD) != 0;
    size_t pos = 0;
    uint8_t last_rep = X86_PP_NONE;
    int invalid = 0; // #UD, once the length is known
    // 1. Legacy prefixes. A REX byte followed by one of them or by another REX is not right before
    // the opcode, and the CPU ignores it.
    while (pos < max_len) {
        uint8_t b = buf[pos];
        if (x86_is_legacy_prefix(b)) {
            if (b == 0x64 || b == 0x65) {
                d->has_fs = b == 0x64;
                d->has_gs = b == 0x65;
            } else if (compat && (b == 0x26 || b == 0x2e || b == 0x36 || b == 0x3e)) {
                // In 32-bit compatibility mode CS/DS/ES/SS override a preceding FS/GS prefix;
                // in 64-bit mode they are null prefixes and leave FS/GS active (Intel SDM Vol. 2A 2.1.1).
                d->has_fs = 0;
                d->has_gs = 0;
            }
            if (b == 0x66) d->has_66 = 1;
            if (b == 0x67) d->has_67 = 1;
            if (b == 0xf3) last_rep = X86_PP_F3;
            if (b == 0xf2) last_rep = X86_PP_F2;
            ++pos;
        } else if (!compat && (b & 0xf0u) == 0x40u && pos + 1 < max_len &&
                   (x86_is_legacy_prefix(buf[pos + 1]) || (buf[pos + 1] & 0xf0u) == 0x40u)) {
            ++pos;
        } else {
            break;
        }
    }
    d->prefix_end = pos;
    // 15 bytes of prefixes, and an opcode after them, whatever it is.
    if (pos >= 15) return X86_DECODE_TOO_LONG;
    if (pos >= max_len) return CUT;
    if (compat && d->has_67) return -1; // 16-bit addressing
    // The REX prefix, right before the opcode or a VEX, XOP or EVEX prefix (which it makes #UD).
    if (!compat && (buf[pos] & 0xf0u) == 0x40u) {
        d->has_rex = 1;
        d->rex = buf[pos++];
        d->ext = d->rex & 15u;
        if (pos >= max_len) return CUT;
    }
    // In 32-bit code C4, C5 and 62 are VEX or EVEX only when the next byte's top bits are 11 (what
    // would be LES's, LDS's and BOUND's register operand, which they do not have).
    uint8_t lead = buf[pos];
    int vex_lead = lead == 0xc4u || lead == 0xc5u || lead == 0x62u;
    if (vex_lead && compat && (pos + 1 >= max_len || (buf[pos + 1] & 0xc0u) != 0xc0u)) vex_lead = 0;
    if (compat && vex_lead == 0 && (lead == 0xc4u || lead == 0xc5u || lead == 0x62u) && pos + 1 >= max_len)
        return CUT; // VEX, or LES, LDS or BOUND: the next byte says
    if (vex_lead) {
        invalid |= d->has_rex;
        if (pos + 1 >= max_len) return CUT;
    }

    uint8_t flags = F_NONE;
    // 2. VEX / XOP / EVEX / Opcode
    if (vex_lead && lead == 0xc5u) {
        // 2-byte VEX (map = 0F): inverted R and vvvv; X and B are 0.
        if (pos + 2 >= max_len) return CUT;
        uint8_t b1 = buf[pos + 1];
        d->has_vex = 2;
        d->ext = (uint8_t)(((unsigned)~b1 >> 5) & 4u);
        d->vvvv = (uint8_t)(((unsigned)~b1 >> 3) & 15u);
        d->pp = b1 & 3u;
        d->vl = (b1 >> 2) & 1u;
        d->map = 1;
        pos += 2;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        flags = op2_flags[d->opcode];
    } else if (vex_lead && (buf[pos + 1] & 3u) == 0) {
        pos += 2; // a VEX or EVEX map with nothing in it: #UD after two bytes
        invalid = 1;
    } else if (vex_lead && lead == 0xc4u) {
        // 3-byte VEX
        if (pos + 3 >= max_len) return CUT;
        d->has_vex = 3;
        decode_vex_fields(d, buf[pos + 1], buf[pos + 2]);
        d->map = buf[pos + 1] & 0x1fu;
        pos += 3;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 1) flags = op2_flags[d->opcode];
        else if (d->map == 2) flags = F_MODRM;
        else if (d->map == 3) flags = F_MODRM | F_IMM8;
        else flags = (d->map & 3u) == 3u ? F_MODRM | F_IMM8 : F_MODRM, invalid = 1;
    } else if (vex_lead) {
        // EVEX (AVX-512): 62 is never BOUND in 64-bit mode. P0 is R X B R' 0 m m m, with the
        // register bits inverted as in VEX; P1 holds W, vvvv and pp, P2 masking and vector
        // length. A disp8 is scaled by the operand size, but it is still one byte.
        if (pos + 4 >= max_len) return CUT;
        uint8_t p0 = buf[pos + 1], p1 = buf[pos + 2];
        if ((p0 & 0x08u) || !(p1 & 0x04u)) invalid = 1; // APX's extended EVEX, or not EVEX
        d->has_vex = 4;
        decode_vex_fields(d, p0, p1);
        d->vl = (buf[pos + 3] >> 5) & 3u;
        d->evex_b = (buf[pos + 3] >> 4) & 1u;
        d->map = p0 & 7u;
        pos += 4;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 1) flags = op2_flags[d->opcode];
        else if (d->map == 2 || d->map == 5 || d->map == 6) flags = F_MODRM; // 0F38, and the FP16 maps
        else if (d->map == 3) flags = F_MODRM | F_IMM8;
        else flags = F_MODRM | F_IMM8, invalid = 1; // map 7
    } else if (!d->has_rex && is_xop(buf + pos, max_len - pos, mode)) {
        // XOP (AMD): map 8 takes an imm8, map 9 none, map 10 an imm32 (BEXTR, LWPINS, LWPVAL).
        if (pos + 3 >= max_len) return CUT;
        d->has_vex = 3;
        decode_vex_fields(d, buf[pos + 1], buf[pos + 2]);
        d->map = buf[pos + 1] & 0x1fu;
        pos += 3;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 8) flags = F_MODRM | F_IMM8;
        else if (d->map == 9) flags = F_MODRM;
        else flags = F_MODRM | F_IMM32; // map 10
    } else {
        d->opcode_pos = pos;
        d->pp = last_rep != X86_PP_NONE ? last_rep : d->has_66 ? X86_PP_66 : X86_PP_NONE;
        uint8_t op = buf[pos++];
        if (op == 0x0fu) {
            if (pos >= max_len) return CUT;
            uint8_t op2 = buf[pos++];
            if (op2 == 0x38u || op2 == 0x39u) {
                if (pos >= max_len) return CUT;
                d->map = 2;
                d->opcode = buf[pos++];
                flags = op2 == 0x38u ? F_MODRM : F_IMM8; // 0F 39: reserved
                invalid |= op2 == 0x39u;
            } else if (op2 == 0x3au || op2 == 0x3bu) {
                if (pos >= max_len) return CUT;
                d->map = 3;
                d->opcode = buf[pos++];
                flags = op2 == 0x3au ? F_MODRM | F_IMM8 : F_IMM16; // 0F 3B: reserved
                invalid |= op2 == 0x3bu;
            } else {
                d->map = 1;
                d->opcode = op2;
                flags = op2_flags[op2];
                // VIA's PadLock instructions; other CPUs raise #UD.
                if (op2 == 0xa6u || op2 == 0xa7u) flags = F_MODRM, invalid = 1;
            }
        } else {
            d->map = 0;
            d->opcode = op;
            flags = op1_flags[op];
            if (compat) {
                if (op == 0xd4u || op == 0xd5u) flags = F_IMM8;              // AAM, AAD
                if (op == 0xc4u || op == 0xc5u || op == 0x62u) flags = F_MODRM; // LES, LDS, BOUND
            }
            // AAM and AAD are #UD in 64-bit mode, and D5 is APX's REX2 prefix where it is not.
            if (!compat && (op == 0xd4u || op == 0xd5u)) flags = F_IMM8, invalid = 1;
            // POP r/m is /0: the rest of 8F is XOP's on AMD's CPUs (is_xop), or nothing.
            if (op == 0x8fu && pos < max_len && (buf[pos] & 0x38u)) invalid = 1;
            if (op == 0x9au || op == 0xeau) flags = F_IMM32 | F_IMM16;       // ptr16:32 (#UD in 64-bit mode)
        }
    }

    // 3. ModRM + SIB + Displacement
    if (flags & F_MODRM) {
        if (pos >= max_len) return CUT;
        d->has_modrm = 1;
        d->modrm_pos = pos;
        uint8_t modrm = buf[pos++];
        d->modrm = modrm;
        uint8_t mod = modrm >> 6;
        uint8_t rm = modrm & 7u;
        // MOV to or from a control or debug register takes registers whatever mod says.
        if (d->map == 1 && !d->has_vex && d->opcode >= 0x20u && d->opcode <= 0x23u) mod = 3;
        if (mod != 3) {
            if (rm == 4) {
                if (pos >= max_len) return CUT;
                d->has_sib = 1;
                d->sib = buf[pos++];
                uint8_t base = d->sib & 7u;
                if (mod == 0 && base == 5) d->disp_size = 4;
                else if (mod == 1) d->disp_size = 1;
                else if (mod == 2) d->disp_size = 4;
            } else if (mod == 0 && rm == 5) {
                d->disp_size = 4;
                d->is_rip_rel = !compat; // 32-bit code: an absolute address
            } else if (mod == 1) {
                d->disp_size = 1;
            } else if (mod == 2) {
                d->disp_size = 4;
            }
            if (d->disp_size) {
                d->disp_pos = pos;
                if (pos + d->disp_size > max_len) return CUT;
                pos += d->disp_size;
            }
        }
        if (flags & F_GRP3) {
            uint8_t reg = (modrm >> 3) & 7u;
            if (reg == 0 || reg == 1)
                flags |= (d->opcode == 0xf6u) ? F_IMM8 : F_IMM32;
        }
    }

    // 4. Immediate
    d->imm_pos = pos;
    // ptr16:16 with 66, ptr16:32 without, or with REX.W, which overrides 66 here as it does elsewhere
    // (66 48 9A is 9 bytes on an Intel CPU).
    if ((flags & (F_IMM32 | F_IMM16)) == (F_IMM32 | F_IMM16))
        d->imm_size = d->has_66 && !(d->has_rex && (d->rex & 8u)) ? 4 : 6;
    else if (flags & F_IMM8) d->imm_size = 1;
    else if (flags & F_IMM16) d->imm_size = 2;
    else if (flags & F_IMM32)
        d->imm_size = (d->has_66 && !(d->ext & 8u) &&
                       ((d->map == 0 && ((d->opcode != 0xe8 && d->opcode != 0xe9) || compat)) ||
                        (compat && d->map == 1 && d->opcode >= 0x80u && d->opcode <= 0x8fu)))
                          ? 2 : 4; // a 66 branch is rel16 only in 32-bit code
    else if (flags & F_IMM64) d->imm_size = (d->ext & 8u) ? 8 : (d->has_66 ? 2 : 4);
    else if (flags & F_MOFFS) d->imm_size = d->has_67 || compat ? 4 : 8;
    else if (flags & F_ENTER) d->imm_size = 3;
    // AMD's EXTRQ (66 0F 78 /0 ib ib) and INSERTQ (F2 0F 78 /r ib ib); without either prefix,
    // 0F 78 is VMREAD, which takes none.
    if (d->map == 1 && !d->has_vex && d->opcode == 0x78u && (d->pp == X86_PP_66 || d->pp == X86_PP_F2))
        d->imm_size = 2;

    if (pos + d->imm_size > max_len) return CUT;
    pos += d->imm_size;
    if (pos > 15) return X86_DECODE_TOO_LONG;
    if (invalid) return -1;
    // 32-bit code reads its TEB with MOV and an fs: moffs (64 A1 18 00 00 00): the lowering
    // (compat.c) gives it a ModRM operand, which the segment rewrite handles. 64-bit code's MOV
    // moffs, string instructions, XLAT, INS and OUTS are the engine's (x86_insn_system).
    int moffs = !d->has_vex && d->map == 0 && d->opcode >= 0xa0u && d->opcode <= 0xa3u;
    if ((d->has_fs || d->has_gs) && has_implicit_memory_operand(d) && !(compat && moffs) && !(!compat && d->map == 0))
        return -1;
    d->len = pos;
    return 0;
}

// Bytes that end before the instruction does: with 15 of them or more it is longer than 15 bytes.
static int decoded(int status, size_t max_len) {
    if (status == CUT && max_len >= 15) return X86_DECODE_TOO_LONG;
    return status;
}

int x86_decode_as(const unsigned char *buf, size_t max_len, X86Decoded *d, unsigned mode) {
    return decoded(decode(buf, max_len, d, mode), max_len);
}

unsigned x86_decode_mode(const X86Decoded *d) {
    return (d->compat ? X86_DECODE_AS_COMPAT : 0u) | (d->amd ? X86_DECODE_AS_AMD : 0u);
}

int x86_decode_like(const unsigned char *buf, size_t max_len, X86Decoded *d, const X86Decoded *like) {
    return x86_decode_as(buf, max_len, d, x86_decode_mode(like) & X86_DECODE_AS_AMD);
}

int x86_decode(const unsigned char *buf, size_t max_len, X86Decoded *d) {
    return x86_decode_as(buf, max_len, d, 0);
}

int x86_decode_compat(const unsigned char *buf, size_t max_len, X86Decoded *d) {
    return x86_decode_as(buf, max_len, d, X86_DECODE_AS_COMPAT);
}

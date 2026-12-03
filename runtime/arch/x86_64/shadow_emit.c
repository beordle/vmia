#include "shadow_emit.h"
#include "insn_policy.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    // Room kept for the block's exit stubs: up to X86_MAX_BLOCK_EXITS, each with an inline table
    // probe when the block is mutable.
    X86_BLOCK_TAIL_BYTES = 1024,
    X86_MAX_BLOCK_LITERALS = 4,
};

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

typedef struct {
    size_t len;
    size_t prefix_end;   // index right after legacy prefixes
    size_t opcode_pos;   // index of first opcode byte (after REX/VEX)
    size_t modrm_pos;    // index of ModRM byte (if has_modrm)
    size_t disp_pos;     // index of disp (if disp_size > 0)
    size_t imm_pos;      // index of imm (if imm_size > 0)
    uint8_t rex;         // the REX byte itself, when has_rex
    uint8_t has_rex;
    // 2 or 3: a VEX prefix of that many bytes (C5, C4), or with 3 also AMD's XOP (8F), which has
    // the layout of the three-byte VEX; 4: EVEX (62 P0 P1 P2).
    uint8_t has_vex;
    // The W, R, X and B bits as REX has them (8, 4, 2, 1), whichever prefix carries them: REX, or
    // the (inverted) fields of a VEX, XOP or EVEX prefix. Everything that needs a register number
    // takes the extension bits from here.
    uint8_t ext;
    uint8_t vvvv;        // VEX, XOP or EVEX: the register vvvv names (without EVEX's V')
    uint8_t has_66;
    uint8_t has_67;
    uint8_t has_fs;
    uint8_t map;         // 0=1-byte, 1=0F, 2=0F38, 3=0F3A, 5 and 6 EVEX's FP16 maps, 8 to 10 XOP's
    uint8_t opcode;
    uint8_t has_modrm;
    uint8_t modrm;
    uint8_t has_sib;
    uint8_t sib;
    uint8_t disp_size;
    uint8_t imm_size;
    uint8_t is_rip_rel;
} X86Decoded;

static int is_legacy_prefix(uint8_t b) {
    return b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x26 ||
           b == 0x64 || b == 0x65 || b == 0x66 || b == 0x67;
}

// Whether the bytes at `buf` start an XOP prefix rather than POP r/m (8F /0): XOP's map field,
// where POP has the low bits of its ModRM, is 8 or more.
static int is_xop(const unsigned char *buf, size_t max_len) {
    return max_len > 3 && buf[0] == 0x8fu && (buf[1] & 0x1fu) >= 8;
}

// Takes the register fields of a three-byte VEX, XOP or EVEX prefix: `rxb` is the byte with the
// inverted R, X and B in bits 7 to 5, `wvvvv` the one with W in bit 7 and the inverted vvvv in
// bits 6 to 3.
static void decode_vex_fields(X86Decoded *d, uint8_t rxb, uint8_t wvvvv) {
    d->ext = (uint8_t)((((unsigned)~rxb >> 5) & 7u) | ((wvvvv >> 4) & 8u));
    d->vvvv = (uint8_t)(((unsigned)~wvvvv >> 3) & 15u);
}

// Whether the instruction addresses memory other than through ModRM, with a segment override
// that applies to that operand: MOV with moffs, the string instructions, XLAT, MASKMOVQ and
// (V)MASKMOVDQU, MONITOR, MONITORX and CLZERO. The fs: rewrite (emit_fs_rewritten) only handles a
// ModRM memory operand, so these are not translated with an fs prefix.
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

static int decode_x86(const unsigned char *buf, size_t max_len, X86Decoded *d) {
    memset(d, 0, sizeof(*d));
    size_t pos = 0;
    // 1. Legacy prefixes. A REX byte followed by one of them is not right before the opcode, and
    // the CPU ignores it.
    while (pos < max_len) {
        uint8_t b = buf[pos];
        if (is_legacy_prefix(b)) {
            if (b == 0x64) d->has_fs = 1;
            if (b == 0x66) d->has_66 = 1;
            if (b == 0x67) d->has_67 = 1;
            ++pos;
        } else if ((b & 0xf0u) == 0x40u && pos + 1 < max_len && is_legacy_prefix(buf[pos + 1])) {
            ++pos;
        } else {
            break;
        }
    }
    d->prefix_end = pos;
    if (pos >= max_len) return -1;

    uint8_t flags = F_NONE;
    // 2. VEX / XOP / EVEX / REX / Opcode
    if (buf[pos] == 0xc5 && pos + 2 < max_len) {
        // 2-byte VEX (map = 0F): inverted R and vvvv; X and B are 0.
        uint8_t b1 = buf[pos + 1];
        d->has_vex = 2;
        d->ext = (uint8_t)(((unsigned)~b1 >> 5) & 4u);
        d->vvvv = (uint8_t)(((unsigned)~b1 >> 3) & 15u);
        d->map = 1;
        pos += 2;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        flags = op2_flags[d->opcode];
    } else if (buf[pos] == 0xc4 && pos + 3 < max_len) {
        // 3-byte VEX
        d->has_vex = 3;
        decode_vex_fields(d, buf[pos + 1], buf[pos + 2]);
        d->map = buf[pos + 1] & 0x1fu;
        pos += 3;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 1) flags = op2_flags[d->opcode];
        else if (d->map == 2) flags = F_MODRM;
        else if (d->map == 3) flags = F_MODRM | F_IMM8;
        else return -1;
    } else if (is_xop(buf + pos, max_len - pos)) {
        // XOP (AMD): map 8 takes an imm8, map 9 none, map 10 an imm32 (BEXTR, LWPINS, LWPVAL).
        d->has_vex = 3;
        decode_vex_fields(d, buf[pos + 1], buf[pos + 2]);
        d->map = buf[pos + 1] & 0x1fu;
        pos += 3;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 8) flags = F_MODRM | F_IMM8;
        else if (d->map == 9) flags = F_MODRM;
        else if (d->map == 10) flags = F_MODRM | F_IMM32;
        else return -1;
    } else if (buf[pos] == 0x62 && pos + 4 < max_len) {
        // EVEX (AVX-512): 62 is never BOUND in 64-bit mode. P0 is R X B R' 0 m m m, with the
        // register bits inverted as in VEX; P1 holds W, vvvv and pp, P2 masking and vector
        // length. A disp8 is scaled by the operand size, but it is still one byte.
        uint8_t p0 = buf[pos + 1], p1 = buf[pos + 2];
        if ((p0 & 0x08u) || !(p1 & 0x04u)) return -1; // APX's extended EVEX, or not EVEX
        d->has_vex = 4;
        decode_vex_fields(d, p0, p1);
        d->map = p0 & 7u;
        pos += 4;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 1) flags = op2_flags[d->opcode];
        else if (d->map == 2 || d->map == 5 || d->map == 6) flags = F_MODRM; // 0F38, and the FP16 maps
        else if (d->map == 3) flags = F_MODRM | F_IMM8;
        else return -1;
    } else {
        if ((buf[pos] & 0xf0u) == 0x40u) {
            d->has_rex = 1;
            d->rex = buf[pos++];
            d->ext = d->rex & 15u;
            if (pos >= max_len) return -1;
            // A REX prefix before VEX, XOP or EVEX makes the instruction invalid (#UD).
            if (buf[pos] == 0xc4u || buf[pos] == 0xc5u || buf[pos] == 0x62u || is_xop(buf + pos, max_len - pos))
                return -1;
        }
        d->opcode_pos = pos;
        uint8_t op = buf[pos++];
        if (op == 0x0fu) {
            if (pos >= max_len) return -1;
            uint8_t op2 = buf[pos++];
            if (op2 == 0x38u) {
                if (pos >= max_len) return -1;
                d->map = 2;
                d->opcode = buf[pos++];
                flags = F_MODRM;
            } else if (op2 == 0x3au) {
                if (pos >= max_len) return -1;
                d->map = 3;
                d->opcode = buf[pos++];
                flags = F_MODRM | F_IMM8;
            } else {
                d->map = 1;
                d->opcode = op2;
                flags = op2_flags[op2];
            }
        } else {
            d->map = 0;
            d->opcode = op;
            flags = op1_flags[op];
        }
    }

    // 3. ModRM + SIB + Displacement
    if (flags & F_MODRM) {
        if (pos >= max_len) return -1;
        d->has_modrm = 1;
        d->modrm_pos = pos;
        uint8_t modrm = buf[pos++];
        d->modrm = modrm;
        uint8_t mod = modrm >> 6;
        uint8_t rm = modrm & 7u;
        if (mod != 3) {
            if (rm == 4) {
                if (pos >= max_len) return -1;
                d->has_sib = 1;
                d->sib = buf[pos++];
                uint8_t base = d->sib & 7u;
                if (mod == 0 && base == 5) d->disp_size = 4;
                else if (mod == 1) d->disp_size = 1;
                else if (mod == 2) d->disp_size = 4;
            } else if (mod == 0 && rm == 5) {
                d->disp_size = 4;
                d->is_rip_rel = 1;
            } else if (mod == 1) {
                d->disp_size = 1;
            } else if (mod == 2) {
                d->disp_size = 4;
            }
            if (d->disp_size) {
                d->disp_pos = pos;
                if (pos + d->disp_size > max_len) return -1;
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
    if (flags & F_IMM8) d->imm_size = 1;
    else if (flags & F_IMM16) d->imm_size = 2;
    else if (flags & F_IMM32) d->imm_size = (d->has_66 && !(d->ext & 8u) && d->map == 0 && d->opcode != 0xe8 && d->opcode != 0xe9) ? 2 : 4;
    else if (flags & F_IMM64) d->imm_size = (d->ext & 8u) ? 8 : (d->has_66 ? 2 : 4);
    else if (flags & F_MOFFS) d->imm_size = d->has_67 ? 4 : 8;
    else if (flags & F_ENTER) d->imm_size = 3;

    if (pos + d->imm_size > max_len) return -1;
    pos += d->imm_size;
    if (pos > 15) return -1;
    if (d->has_fs && has_implicit_memory_operand(d)) return -1;
    d->len = pos;
    return 0;
}

typedef struct {
    unsigned char *buf;
    size_t len;
    size_t cap;
    uintptr_t shadow_base;
    uintptr_t indirect_tramp;
    uintptr_t direct_tramp;
    uintptr_t syscall_tramp;
    uintptr_t trap_tramp;
    uintptr_t table_slot;
    uintptr_t cell_top;
    size_t cell_count;
    int immutable;
    int overflow;
    int guest_relative; // see X86TranslateResult
    // 8-byte constants the block reads RIP-relative, placed after its code: where each disp32 is
    // and the value it addresses.
    struct { size_t disp_pos; uint64_t value; } literals[X86_MAX_BLOCK_LITERALS];
    size_t literal_count;
} X86Emit;

static inline void eb(X86Emit *e, uint8_t b) {
    if (e->len < e->cap) e->buf[e->len++] = b;
    else e->overflow = 1;
}

static inline void ebytes(X86Emit *e, const void *src, size_t n) {
    if (e->len + n <= e->cap) {
        memcpy(e->buf + e->len, src, n);
        e->len += n;
    } else {
        e->overflow = 1;
    }
}

static inline void eu32(X86Emit *e, uint32_t v) { ebytes(e, &v, 4); }
static inline void eu64(X86Emit *e, uint64_t v) { ebytes(e, &v, 8); }

// Emit: mov [rsp - 136], reg (or reg <- [rsp - 136]), zero RFLAGS, outside 128B Red Zone!
static void emit_save_reg_redzone(X86Emit *e, unsigned reg, int32_t disp) {
    eb(e, 0x48u | ((reg >> 3) << 2)); // REX.W | REX.R
    eb(e, 0x89u);                     // mov r/m64, r64
    eb(e, 0x84u | ((reg & 7u) << 3)); // mod=10 (disp32), rm=4 (SIB)
    eb(e, 0x24u);                     // SIB: base=rsp, index=none
    eu32(e, (uint32_t)disp);
}

static void emit_load_reg_redzone(X86Emit *e, unsigned reg, int32_t disp) {
    eb(e, 0x48u | ((reg >> 3) << 2));
    eb(e, 0x8bu);                     // mov r64, r/m64
    eb(e, 0x84u | ((reg & 7u) << 3));
    eb(e, 0x24u);
    eu32(e, (uint32_t)disp);
}

// Emit: mov reg, [base + disp8] (base must not be 4/12/5/13 when disp8==0, use disp8 always!)
static void emit_load_mem_disp8(X86Emit *e, unsigned dst, unsigned base, int8_t disp8) {
    eb(e, 0x48u | ((dst >> 3) << 2) | (base >> 3));
    eb(e, 0x8bu);
    if ((base & 7u) == 4) {
        eb(e, 0x44u | ((dst & 7u) << 3));
        eb(e, 0x24u);
    } else {
        eb(e, 0x40u | ((dst & 7u) << 3) | (base & 7u));
    }
    eb(e, (uint8_t)disp8);
}

// Emit: mov reg, gs:[X86_THREAD_BLOCK_SELF]; mov reg, [reg + X86_THREAD_BLOCK_STATE]
// Going through the self pointer also works under CrossOver/Wine on macOS, where gs:[0x30] holds
// the TEB in dynamically allocated JIT pages while a direct gs:[0x28] is only patched in PE .text.
static void emit_load_teb_state(X86Emit *e, unsigned reg) {
    // mov reg, gs:[X86_THREAD_BLOCK_SELF]
    eb(e, 0x65u);                     // GS prefix
    eb(e, 0x48u | ((reg >> 3) << 2)); // REX.W | REX.R
    eb(e, 0x8bu);
    eb(e, 0x04u | ((reg & 7u) << 3)); // mod=00, rm=4 (SIB)
    eb(e, 0x25u);                     // SIB disp32
    eu32(e, X86_THREAD_BLOCK_SELF);
    emit_load_mem_disp8(e, reg, reg, X86_THREAD_BLOCK_STATE);
}

static void emit_store_mem_disp8(X86Emit *e, unsigned base, int8_t disp8, unsigned src) {
    eb(e, 0x48u | ((src >> 3) << 2) | (base >> 3));
    eb(e, 0x89u);
    if ((base & 7u) == 4) {
        eb(e, 0x44u | ((src & 7u) << 3));
        eb(e, 0x24u);
    } else {
        eb(e, 0x40u | ((src & 7u) << 3) | (base & 7u));
    }
    eb(e, (uint8_t)disp8);
}

static void emit_movabs(X86Emit *e, unsigned reg, uint64_t val) {
    eb(e, 0x48u | (reg >> 3));
    eb(e, 0xb8u | (reg & 7u));
    eu64(e, val);
}

static void emit_jmp_abs_via_disp_tramp(X86Emit *e, uintptr_t target) {
    int64_t cur_next = (int64_t)(e->shadow_base + e->len + 5);
    int64_t delta = (int64_t)target - cur_next;
    if (delta >= INT32_MIN && delta <= INT32_MAX) {
        eb(e, 0xe9u);
        eu32(e, (uint32_t)(int32_t)delta);
    } else {
        // jmp qword ptr [rip + 0]; .quad target (14 bytes, zero regs clobbered!)
        eb(e, 0xffu); eb(e, 0x25u); eu32(e, 0);
        eu64(e, target);
    }
}

// Pushes the guest return address of a call, without touching RFLAGS or any register: one 8-byte
// store, so the callee's `ret`, which reads it back with one 8-byte load, gets it by store
// forwarding (two 4-byte stores would make that load wait for them to reach the cache).
static void emit_push_guest_ret(X86Emit *e, uint64_t ret_rip) {
    if ((uint64_t)(int64_t)(int32_t)ret_rip == ret_rip) {
        eb(e, 0x68u); eu32(e, (uint32_t)ret_rip); // push imm32 (sign-extended)
        return;
    }
    if (e->literal_count == X86_MAX_BLOCK_LITERALS) {
        e->overflow = 1;
        return;
    }
    eb(e, 0xffu); eb(e, 0x35u); // push qword ptr [rip + disp32], placed by emit_literals
    e->literals[e->literal_count].disp_pos = e->len;
    e->literals[e->literal_count++].value = ret_rip;
    eu32(e, 0);
}

static void emit_literals(X86Emit *e) {
    while ((e->shadow_base + e->len) % 8) eb(e, 0xccu);
    for (size_t i = 0; i < e->literal_count; ++i) {
        size_t at = e->literals[i].disp_pos;
        int32_t disp = (int32_t)(e->len - (at + 4));
        eu64(e, e->literals[i].value);
        if (!e->overflow) memcpy(e->buf + at, &disp, 4);
    }
}

// Where an indirect branch keeps guest registers while it looks up its target: below the guest's
// red zone, relative to the guest's RSP after the branch (as after a `call` or `ret`).
enum { STAGE_RAX = -136, STAGE_RCX = -144, STAGE_RDX = -152, STAGE_TARGET = -160 };

// Emit: <op> reg, [rip + target] (opcode 0x8b loads, 0x89 stores; 64-bit).
static void emit_rip_mem(X86Emit *e, uint8_t opcode, unsigned reg, uintptr_t target) {
    int64_t disp = (int64_t)target - (int64_t)(e->shadow_base + e->len + 7);
    if (disp < INT32_MIN || disp > INT32_MAX) e->overflow = 1;
    eb(e, 0x48u | ((reg >> 3) << 2));
    eb(e, opcode);
    eb(e, 0x05u | ((reg & 7u) << 3));
    eu32(e, (uint32_t)(int32_t)disp);
}

// Emit: jrcxz <label placed later>; returns where its rel8 goes, for patch_rel8.
static size_t emit_jrcxz(X86Emit *e) {
    eb(e, 0xe3u);
    eb(e, 0);
    return e->len - 1;
}

static void patch_rel8(X86Emit *e, size_t at) {
    size_t distance = e->len - (at + 1);
    if (distance > 127) e->overflow = 1;
    else if (!e->overflow) e->buf[at] = (uint8_t)distance;
}

// Jumps to the translation of the guest RIP in rax. Entry contract, which the code before it sets
// up: rax = guest target RIP, guest rax at [rsp + STAGE_RAX]; every other register, RSP and RFLAGS
// are the guest's.
//
// Two lookups, inline and with instructions that leave RFLAGS alone (keys compare with `lea` and
// `jrcxz`, shadow_abi.h): first the site's cell, the header of the block the site last went to;
// then the lookup table, whose address the bank holds, and a hit there becomes the cell's new
// block. Neither touches the thread state or the host stack. A miss in both goes to the
// dispatcher (x86_64_shadow_dispatch_indirect), which translates the target and publishes it in
// the table.
static void emit_indirect_jump(X86Emit *e) {
    if (e->cell_count == X86_MAX_BLOCK_CELLS) {
        e->overflow = 1;
        return;
    }
    uintptr_t cell = e->cell_top - 8 * ++e->cell_count;
    emit_save_reg_redzone(e, 1, STAGE_RCX);
    emit_save_reg_redzone(e, 2, STAGE_RDX);
    emit_rip_mem(e, 0x8bu, 2, cell);                   // rdx = the cell's block header
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x0au);          // mov rcx, [rdx]: its key
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u); // lea rcx, [rcx + rax]: 0 on a match
    size_t cell_hit = emit_jrcxz(e);

    emit_rip_mem(e, 0x8bu, 2, e->table_slot);          // rdx = table
    eb(e, 0x89u); eb(e, 0xc1u);                        // mov ecx, eax
    eb(e, 0x0fu); eb(e, 0xc9u);                        // bswap ecx
    eb(e, 0x0fu); eb(e, 0xb7u); eb(e, 0xc9u);          // movzx ecx, cx
    eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u);          // lea ecx, [rcx + rax]
    eb(e, 0x0fu); eb(e, 0xb7u); eb(e, 0xc9u);          // movzx ecx, cx: x86_table_index
    eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x09u);          // lea ecx, [rcx + rcx]
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x14u); eb(e, 0xcau); // lea rdx, [rdx + rcx * 8]: the entry
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x0au);          // mov rcx, [rdx + X86_ENTRY_KEY]
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u); // lea rcx, [rcx + rax]
    size_t table_hit = emit_jrcxz(e);

    // Miss: the dispatcher's entry contract (rdx = state, scratch0/1 = guest rax/rdx).
    emit_load_teb_state(e, 2);
    emit_load_reg_redzone(e, 1, STAGE_RAX);
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 1);
    emit_load_reg_redzone(e, 1, STAGE_RDX);
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 1);
    emit_load_reg_redzone(e, 1, STAGE_RCX);
    emit_jmp_abs_via_disp_tramp(e, e->indirect_tramp);

    // Table hit: the cell takes the entry's block (one 8-byte store, so other threads see the old
    // header or the new one).
    patch_rel8(e, table_hit);
    emit_load_mem_disp8(e, 2, 2, X86_ENTRY_SHADOW);    // rdx = the block's entry
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x52u); eb(e, (uint8_t)-X86_BLOCK_HEADER_BYTES); // lea rdx, [rdx - 16]
    emit_rip_mem(e, 0x89u, 2, cell);

    // Hit: rdx = the block's header. Restore the guest's rax, rcx and rdx and jump to the entry
    // through a slot on the stack.
    patch_rel8(e, cell_hit);
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x52u); eb(e, X86_BLOCK_HEADER_BYTES); // lea rdx, [rdx + 16]
    emit_save_reg_redzone(e, 2, STAGE_TARGET);
    emit_load_reg_redzone(e, 0, STAGE_RAX);
    emit_load_reg_redzone(e, 1, STAGE_RCX);
    emit_load_reg_redzone(e, 2, STAGE_RDX);
    eb(e, 0xffu); eb(e, 0xa4u); eb(e, 0x24u); eu32(e, (uint32_t)STAGE_TARGET); // jmp [rsp + STAGE_TARGET]
}

// Emit direct branch to `target_guest_rip`:
// For immutable blocks, emits a 5-byte `jmp rel32` (initially jumping to an inline/trailing cold stub
// that calls `direct_tramp` to patch the 5-byte `jmp` in place!).
// For mutable blocks, routes directly through `indirect_tramp`!
typedef struct {
    size_t jmp_pos;
    uint64_t target_rip;
} DirectExit;

static void emit_indirect_exit_const(X86Emit *e, uint64_t target_rip) {
    emit_save_reg_redzone(e, 0, STAGE_RAX);
    emit_movabs(e, 0, target_rip);
    emit_indirect_jump(e);
}

static void emit_direct_exit_stub(X86Emit *e, DirectExit ex) {
    // Patch the hot 5-byte `jmp rel32` at ex.jmp_pos to jump here:
    int32_t rel = (int32_t)((int64_t)e->len - (int64_t)(ex.jmp_pos + 5));
    memcpy(e->buf + ex.jmp_pos + 1, &rel, 4);

    if (!e->immutable) {
        emit_indirect_exit_const(e, ex.target_rip);
        return;
    }
    uintptr_t patch_site = e->shadow_base + ex.jmp_pos;
    emit_save_reg_redzone(e, 2, -136);
    emit_load_teb_state(e, 2);
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 0);
    emit_load_reg_redzone(e, 0, -136);
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 0);
    emit_movabs(e, 0, patch_site);
    emit_store_mem_disp8(e, 2, X86_SCRATCH3, 0);
    emit_movabs(e, 0, ex.target_rip);
    emit_jmp_abs_via_disp_tramp(e, e->direct_tramp);
}

// Leaves the block for x86_64_shadow_handle_trap at a policed instruction, with every guest
// register intact: the same hand-over as a direct exit, with the trap's info in place of the
// patch site.
static void emit_trap_exit(X86Emit *e, uint64_t guest_rip, uint64_t info) {
    emit_save_reg_redzone(e, 2, -136);
    emit_load_teb_state(e, 2);
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 0);
    emit_load_reg_redzone(e, 0, -136);
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 0);
    emit_movabs(e, 0, info);
    emit_store_mem_disp8(e, 2, X86_SCRATCH3, 0);
    emit_movabs(e, 0, guest_rip);
    emit_jmp_abs_via_disp_tramp(e, e->trap_tramp);
}

// The general register in ModRM's reg field (or the extension of its opcode, for some).
static unsigned modrm_reg(const X86Decoded *d) { return ((d->modrm >> 3) & 7u) | ((d->ext & 4u) << 1); }

// The base register of a memory operand, or -1 when it has none (RIP-relative, or a SIB without
// a base).
static int mem_base(const X86Decoded *d) {
    if (d->is_rip_rel) return -1;
    if (!d->has_sib) return (int)((d->modrm & 7u) | ((d->ext & 1u) << 3));
    if ((d->modrm >> 6) == 0 && (d->sib & 7u) == 5) return -1;
    return (int)((d->sib & 7u) | ((d->ext & 1u) << 3));
}

// The registers a scratch register must not be: RSP, and every general register the instruction
// names, so that the instruction still sees and sets their guest values. That is the one in
// ModRM's reg field, the one vvvv names in a VEX or XOP instruction (BMI and TBM have them), and a
// memory operand's base and index. These may name vector registers instead, which costs nothing
// but a candidate; registers an instruction uses implicitly are left to pick_free_tmp's order.
static uint32_t named_gprs(const X86Decoded *d) {
    uint32_t mask = 1u << 4 | 1u << modrm_reg(d);
    if (d->has_vex) mask |= 1u << d->vvvv;
    int base = mem_base(d);
    if (base >= 0) mask |= 1u << (unsigned)base;
    if (d->has_sib) mask |= 1u << (((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2));
    return mask;
}

// A scratch register for addressing a memory operand: the first candidate not in `avoid`. A
// register from r8 to r15 needs the B bit, which an instruction without REX, or with a two-byte
// VEX, has no room for (and adding a REX would turn ah, ch, dh and bh into spl, bpl, sil and dil),
// so those only take rax to rdi. Of those, rsi, rdi and rbp come first: no instruction with a
// ModRM memory operand uses them implicitly, while CMPXCHG, MUL, DIV, shifts by cl, CMPXCHG8B and
// MULX use rax, rbx, rcx or rdx. RSP and r12 are never picked, so the register can be a base
// without a SIB. named_gprs avoids at most five registers, which always leaves a candidate.
static unsigned pick_free_tmp(uint32_t avoid, int allow_r8_r15) {
    static const unsigned candidates[] = {11, 10, 9, 8, 6, 7, 5, 3, 2, 1, 0};
    size_t i = allow_r8_r15 ? 0 : 4;
    while (avoid & (1u << candidates[i])) ++i;
    return candidates[i];
}

static int can_use_r8_r15(const X86Decoded *d) { return d->has_rex || d->has_vex >= 3; }

// How far a PUSH or POP with a memory operand moves RSP: a scratch register saved below RSP before
// the instruction is found that much further from RSP after it.
static int32_t rsp_change(const X86Decoded *d) {
    if (d->has_vex || d->map != 0 || !d->has_modrm) return 0;
    if (d->opcode == 0xffu && ((d->modrm >> 3) & 7u) == 6u) return -8;
    if (d->opcode == 0x8fu && ((d->modrm >> 3) & 7u) == 0u) return 8;
    return 0;
}

// Emit: lea dst, [reg + dst], which adds reg to dst without touching RFLAGS (dst is never RSP).
static void emit_lea_add(X86Emit *e, unsigned dst, unsigned reg) {
    unsigned mod = (reg & 7u) == 5 ? 1u : 0u; // rbp and r13 as a base need a displacement
    eb(e, (uint8_t)(0x48u | ((dst >> 3) << 2) | ((dst >> 3) << 1) | (reg >> 3)));
    eb(e, 0x8du);
    eb(e, (uint8_t)(mod << 6 | (dst & 7u) << 3 | 4u));
    eb(e, (uint8_t)((dst & 7u) << 3 | (reg & 7u)));
    if (mod) eb(e, 0);
}

// Re-emits an instruction that has a memory operand with `base` as the operand's base register in
// place of the one it had (none, or RIP, included), and without an fs prefix. Only the B bit
// changes in its REX, VEX, XOP or EVEX prefix, which all keep it in the same place; the index
// register with its X bit (and EVEX's V' for a vector index), the scale, and the displacement as
// encoded, which EVEX scales by the size of the operand, all stay. A RIP-relative operand becomes
// [base]: its whole address is in the register. `base` comes from pick_free_tmp, so it is r8 to
// r15 only when can_use_r8_r15. A REX byte the CPU ignored among the legacy prefixes is left out:
// right before the opcode it would count.
static void emit_insn_with_base(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned base) {
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] != 0x64u && is_legacy_prefix(raw[i])) eb(e, raw[i]);
    const unsigned char *lead = raw + d->prefix_end;
    if (d->has_vex == 2) {
        ebytes(e, lead, 2);
    } else if (d->has_vex) {
        eb(e, lead[0]);
        eb(e, (uint8_t)((lead[1] & ~0x20u) | ((~base >> 3) & 1u) << 5));
        ebytes(e, lead + 2, d->has_vex == 4 ? 2 : 1);
    } else if (d->has_rex) {
        eb(e, (uint8_t)((d->rex & ~1u) | base >> 3));
    }
    ebytes(e, raw + d->opcode_pos, d->modrm_pos - d->opcode_pos);

    unsigned mod = d->modrm >> 6;
    size_t disp_size = d->disp_size;
    if (d->is_rip_rel) {
        mod = 0;
        disp_size = 0;
    } else if (mem_base(d) < 0) {
        mod = 2; // a SIB without a base: its disp32 stays, now with a base
    }
    int zero_disp8 = mod == 0 && (base & 7u) == 5;
    if (zero_disp8) mod = 1;
    if (d->has_sib) {
        eb(e, (uint8_t)(mod << 6 | (d->modrm & 0x38u) | 4u));
        eb(e, (uint8_t)((d->sib & ~7u) | (base & 7u)));
    } else {
        eb(e, (uint8_t)(mod << 6 | (d->modrm & 0x38u) | (base & 7u)));
    }
    if (zero_disp8) eb(e, 0);
    else ebytes(e, raw + d->disp_pos, disp_size);
    if (d->imm_size) ebytes(e, raw + d->imm_pos, d->imm_size);
}

// Rewrites an instruction whose memory operand has an fs prefix to address the guest's fs base,
// which the thread state holds (gs:[X86_THREAD_BLOCK_SELF]), without touching RFLAGS or the
// guest's red zone: a scratch register, saved below the red zone, takes fs base + base (or + the
// RIP-relative address), and the instruction runs with it as its base. This works the same for
// every encoding, EVEX's compressed displacement and VSIB's vector index included, since only the
// base changes.
static void emit_fs_rewritten(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    // Fast path: mov r64, fs:[disp32]  (64 48/4C 8B [mod=0,rm=4] 25 [disp32])
    if (d->map == 0 && d->opcode == 0x8bu && d->has_rex && (d->ext & 8u) &&
        d->has_modrm && (d->modrm >> 6) == 0 && (d->modrm & 7u) == 4 &&
        d->has_sib && d->sib == 0x25u && d->disp_size == 4) {
        unsigned dst = modrm_reg(d);
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        emit_load_teb_state(e, dst);
        emit_load_mem_disp8(e, dst, dst, X86_FS_BASE);
        // mov dst, [dst + disp32]
        eb(e, 0x48u | ((dst >> 3) << 2) | (dst >> 3));
        eb(e, 0x8bu);
        if ((dst & 7u) == 4) {
            eb(e, 0x84u | ((dst & 7u) << 3));
            eb(e, 0x24u);
        } else {
            eb(e, 0x80u | ((dst & 7u) << 3) | (dst & 7u));
        }
        eu32(e, (uint32_t)disp32);
        return;
    }

    uint32_t avoid = named_gprs(d);
    unsigned tmp = pick_free_tmp(avoid, can_use_r8_r15(d));
    emit_save_reg_redzone(e, tmp, -144);
    emit_load_teb_state(e, tmp);
    emit_load_mem_disp8(e, tmp, tmp, X86_FS_BASE);
    int base = mem_base(d);
    if (d->is_rip_rel) {
        // fs:[rip + disp32]: add the guest address it names through a second scratch register.
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        unsigned tmp2 = pick_free_tmp(avoid | 1u << tmp, 1);
        emit_save_reg_redzone(e, tmp2, -152);
        emit_movabs(e, tmp2, guest_next_rip + (uint64_t)(int64_t)disp32);
        emit_lea_add(e, tmp, tmp2);
        emit_load_reg_redzone(e, tmp2, -152);
    } else if (base >= 0) {
        emit_lea_add(e, tmp, (unsigned)base);
    }
    emit_insn_with_base(e, raw, d, tmp);
    emit_load_reg_redzone(e, tmp, -144 - rsp_change(d));
}

// Rewrite a RIP-relative instruction when target is outside +-2 GiB of shadow_base!
static void emit_far_rip_rel(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t target) {
    // Fast path for `lea r64, [rip + disp32]` -> `movabs r64, target`!
    if (d->map == 0 && d->opcode == 0x8du && d->has_rex && (d->ext & 8u) && !d->has_vex) {
        emit_movabs(e, modrm_reg(d), target);
        return;
    }
    unsigned tmp = pick_free_tmp(named_gprs(d), can_use_r8_r15(d));
    emit_save_reg_redzone(e, tmp, -144);
    emit_movabs(e, tmp, target);
    emit_insn_with_base(e, raw, d, tmp);
    emit_load_reg_redzone(e, tmp, -144 - rsp_change(d));
}

// `call r/m64` (FF /2) or `jmp r/m64` (FF /4): loads the target into rax with the instruction's own
// operand, while every guest register and RSP still hold the values it addresses with (a `call`
// pushes the guest return address only afterwards), then jumps there. Touches no RFLAGS and
// nothing in the red zone.
static void emit_indirect_rm(X86Emit *e, const unsigned char *raw, const X86Decoded *d,
                             uint64_t guest_next_rip, int is_call) {
    // Guest rax goes where emit_indirect_jump expects it, relative to RSP after a call's push.
    emit_save_reg_redzone(e, 0, STAGE_RAX - (is_call ? 8 : 0));
    uint8_t mod = d->modrm >> 6;
    uint8_t rm = d->modrm & 7u;
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        uint64_t slot_addr = guest_next_rip + (uint64_t)(int64_t)disp32;
        emit_movabs(e, 0, slot_addr);
        eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x00u); // mov rax, [rax]
    } else if (mod == 3) {
        unsigned src = rm | ((d->ext & 1u) << 3);
        if (src != 0) {
            eb(e, 0x48u | ((src >> 3) << 2));
            eb(e, 0x89u);
            eb(e, 0xc0u | ((src & 7u) << 3)); // mov rax, src
        }
    } else {
        // Memory operand [mem]: emit `mov rax, [mem]` (preserve prefixes if fs:? handle fs: via rare case)
        uint8_t new_rex = 0x48u | (d->ext & 3u); // REX.W=1, R=0 (rax), keep X & B
        eb(e, new_rex);
        eb(e, 0x8bu);
        eb(e, (d->modrm & 0xc7u)); // reg=0 (rax), keep mod & rm
        size_t tail_start = d->modrm_pos + 1;
        ebytes(e, raw + tail_start, d->len - tail_start);
    }

    if (is_call) emit_push_guest_ret(e, guest_next_rip);
    emit_indirect_jump(e);
}

int x86_64_translate_block(const X86TranslateRequest *req, X86TranslateResult *out) {
    unsigned char *buf = malloc(X86_MAX_BLOCK_BYTES);
    if (!buf) return -1;

    X86Emit e = {
        .buf = buf, .len = 0, .cap = X86_MAX_BLOCK_BYTES,
        .shadow_base = req->shadow_base,
        .indirect_tramp = req->indirect_tramp,
        .direct_tramp = req->direct_tramp,
        .syscall_tramp = req->syscall_tramp,
        .trap_tramp = req->trap_tramp,
        .table_slot = req->table_slot,
        .cell_top = req->cell_top,
        .immutable = req->immutable,
        .overflow = 0,
    };

    // The block's header (shadow_abi.h): its key, then the address of its entry.
    _Static_assert(X86_BLOCK_HEADER_BYTES == 16, "block header");
    eu64(&e, x86_table_key(req->guest_rip));
    eu64(&e, req->shadow_base + X86_BLOCK_HEADER_BYTES);
    size_t boundary_count = 0;

    DirectExit exits[X86_MAX_BLOCK_EXITS];
    size_t exit_count = 0;
    uint64_t return_rip = 0;

    size_t pos = 0;
    size_t insn_count = 0;
    int terminated = 0;

    while (pos < req->max_bytes && insn_count < X86_MAX_BLOCK_INSNS && e.len < X86_MAX_BLOCK_BYTES - X86_BLOCK_TAIL_BYTES) {
        X86Decoded d;
        if (decode_x86(req->bytes + pos, req->max_bytes - pos, &d)) {
            // Unrecognized or truncated at buffer edge: stop block here (if we emitted anything), else emit ud2.
            if (insn_count == 0) {
                // SIGILL at the guest instruction, as the CPU would raise it.
                if (req->boundaries) req->boundaries[boundary_count++] = (X86InsnBoundary){0, (uint16_t)e.len};
                eb(&e, 0x0fu); eb(&e, 0x0bu);
                pos += 1;
                terminated = 1;
            }
            break;
        }
        if (req->boundaries)
            req->boundaries[boundary_count++] = (X86InsnBoundary){(uint16_t)pos, (uint16_t)e.len};
        const unsigned char *raw = req->bytes + pos;
        uint64_t g_rip = req->guest_rip + pos;
        uint64_t g_next = g_rip + d.len;
        pos += d.len;
        ++insn_count;

        // 1. SYSCALL (0F 05) -> ZERO VEH, ZERO Red-Zone touch!
        if (d.map == 1 && d.opcode == 0x05u && !d.has_vex) {
            emit_movabs(&e, 1, g_next);              // rcx = guest RIP + 2
            emit_movabs(&e, 11, e.syscall_tramp);    // r11 = trampoline
            eb(&e, 0x41u); eb(&e, 0xffu); eb(&e, 0xe3u); // jmp r11
            terminated = 1;
            break;
        }

        // 1b. An instruction the policy emulates or forbids: the engine takes over.
        int policed = x86_insn_classify(d.map, d.opcode, d.has_modrm, d.modrm);
        if (policed >= 0 && !d.has_vex && req->insn_actions && req->insn_actions[policed] != X86_INSN_RUN) {
            unsigned width = d.ext & 8u ? X86_TRAP_WIDTH_64 : d.has_66 ? X86_TRAP_WIDTH_16 : X86_TRAP_WIDTH_32;
            unsigned reg = (d.modrm & 7u) | (d.ext & 1u) << 3;
            emit_trap_exit(&e, g_rip, x86_trap_info((unsigned)policed, (unsigned)d.len, reg, width));
            terminated = 1;
            break;
        }

        // 2. Unconditional direct JMP rel8 (EB) / rel32 (E9)
        if (d.map == 0 && (d.opcode == 0xebu || d.opcode == 0xe9u) && !d.has_vex) {
            int64_t rel = d.opcode == 0xebu ? (int8_t)raw[d.imm_pos]
                                            : (int32_t)(raw[d.imm_pos] | ((uint32_t)raw[d.imm_pos + 1] << 8) |
                                                        ((uint32_t)raw[d.imm_pos + 2] << 16) | ((uint32_t)raw[d.imm_pos + 3] << 24));
            uint64_t target = g_next + (uint64_t)rel;
            exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = target};
            eb(&e, 0xe9u); eu32(&e, 0);
            terminated = 1;
            break;
        }

        // 3. Direct CALL rel32 (E8)
        if (d.map == 0 && d.opcode == 0xe8u && !d.has_vex) {
            int32_t rel32;
            memcpy(&rel32, raw + d.imm_pos, 4);
            uint64_t target = g_next + (uint64_t)(int64_t)rel32;
            emit_push_guest_ret(&e, g_next);
            return_rip = g_next;
            exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = target};
            eb(&e, 0xe9u); eu32(&e, 0);
            terminated = 1;
            break;
        }

        // 4. Conditional branch Jcc rel8 (70..7F) / Jcc rel32 (0F 80..8F)
        if (!d.has_vex && ((d.map == 0 && d.opcode >= 0x70u && d.opcode <= 0x7fu) ||
                           (d.map == 1 && d.opcode >= 0x80u && d.opcode <= 0x8fu))) {
            uint8_t cc = d.opcode & 0x0fu;
            int64_t rel;
            if (d.map == 0) rel = (int8_t)raw[d.imm_pos];
            else { int32_t r32; memcpy(&r32, raw + d.imm_pos, 4); rel = r32; }
            uint64_t taken = g_next + (uint64_t)rel;
            // Invert Jcc to skip 5-byte taken `jmp rel32` (+5 bytes):
            eb(&e, (uint8_t)(0x70u | (cc ^ 1u)));
            eb(&e, 5u);
            exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = taken};
            eb(&e, 0xe9u); eu32(&e, 0);
            // Fallthrough exit:
            exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = g_next};
            eb(&e, 0xe9u); eu32(&e, 0);
            terminated = 1;
            break;
        }

        // 5. LOOP / LOOPE / LOOPNE / JRCXZ (E0..E3)
        if (!d.has_vex && d.map == 0 && d.opcode >= 0xe0u && d.opcode <= 0xe3u) {
            int64_t rel = (int8_t)raw[d.imm_pos];
            uint64_t taken = g_next + (uint64_t)rel;
            // Emit original opcode with rel8 = +5 (skip fallthrough 5-byte jmp):
            if (d.has_67) eb(&e, 0x67u);
            eb(&e, d.opcode);
            eb(&e, 5u);
            exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = g_next};
            eb(&e, 0xe9u); eu32(&e, 0);
            exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = taken};
            eb(&e, 0xe9u); eu32(&e, 0);
            terminated = 1;
            break;
        }

        // 6. RET (C3) / RET imm16 (C2)
        if (!d.has_vex && d.map == 0 && (d.opcode == 0xc3u || d.opcode == 0xc2u)) {
            uint16_t pop_extra = 0;
            if (d.opcode == 0xc2u) memcpy(&pop_extra, raw + d.imm_pos, 2);
            uint32_t total_pop = 8u + pop_extra;
            emit_save_reg_redzone(&e, 0, (int32_t)total_pop + STAGE_RAX); // relative to RSP after the ret
            // mov rax, [rsp]
            eb(&e, 0x48u); eb(&e, 0x8bu); eb(&e, 0x04u); eb(&e, 0x24u);
            // lea rsp, [rsp + total_pop]  (preserves RFLAGS!)
            eb(&e, 0x48u); eb(&e, 0x8du); eb(&e, 0xa4u); eb(&e, 0x24u); eu32(&e, total_pop);
            emit_indirect_jump(&e);
            terminated = 1;
            break;
        }

        // 7. Indirect CALL r/m64 (FF /2) / JMP r/m64 (FF /4)
        if (!d.has_vex && d.map == 0 && d.opcode == 0xffu && d.has_modrm) {
            uint8_t ext = (d.modrm >> 3) & 7u;
            if (ext == 2u || ext == 4u) {
                if (ext == 2u) return_rip = g_next;
                emit_indirect_rm(&e, raw, &d, g_next, ext == 2u);
                terminated = 1;
                break;
            }
        }

        // 8. An fs: memory operand -> inline rewrite. On an instruction without one, the prefix
        //    does nothing (has_implicit_memory_operand rejects the ones it would apply to).
        if (d.has_fs && d.has_modrm && (d.modrm >> 6) != 3) {
            emit_fs_rewritten(&e, raw, &d, g_next);
            continue;
        }

        // 9. RIP-relative memory operand -> adjust disp32 (or far-RIP fallback)
        if (d.is_rip_rel) {
            int32_t disp32;
            memcpy(&disp32, raw + d.disp_pos, 4);
            uint64_t target = g_next + (uint64_t)(int64_t)disp32;
            int64_t shadow_next = (int64_t)(e.shadow_base + e.len + d.len);
            int64_t new_disp = (int64_t)target - shadow_next;
            if (new_disp >= INT32_MIN && new_disp <= INT32_MAX) {
                size_t start = e.len;
                ebytes(&e, raw, d.len);
                e.guest_relative = 1;
                int32_t nd = (int32_t)new_disp;
                if (!e.overflow) memcpy(e.buf + start + d.disp_pos, &nd, 4);
            } else {
                emit_far_rip_rel(&e, raw, &d, target);
            }
            continue;
        }

        // 10. Ordinary x86-64 instruction (ALU, FP, SSE/AVX, normal loads/stores, push/pop):
        //     VERBATIM 1:1 COPY! ZERO OVERHEAD!
        ebytes(&e, raw, d.len);
    }

    if (req->boundaries) req->boundaries[boundary_count++] = (X86InsnBoundary){(uint16_t)pos, (uint16_t)e.len};
    if (!terminated) {
        exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = req->guest_rip + pos};
        eb(&e, 0xe9u); eu32(&e, 0);
    }

    for (size_t i = 0; i < exit_count; ++i)
        emit_direct_exit_stub(&e, exits[i]);
    emit_literals(&e);

    if (e.overflow) {
        free(buf);
        return -1;
    }

    *out = (X86TranslateResult){
        .code = buf,
        .code_bytes = e.len,
        .guest_bytes = pos,
        .exit_count = exit_count,
        .return_rip = return_rip,
        .cell_count = e.cell_count,
        .boundary_count = boundary_count,
        .guest_relative = e.guest_relative,
    };
    for (size_t i = 0; i < exit_count; ++i)
        out->exits[i] = (X86BlockExit){.target_rip = exits[i].target_rip,
                                       .patch_offset = exits[i].jmp_pos - X86_BLOCK_HEADER_BYTES,
                                       .patchable = req->immutable};
    return 0;
}

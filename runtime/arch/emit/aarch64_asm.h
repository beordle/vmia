#ifndef ELF_RUNTIME_ARCH_EMIT_AARCH64_ASM_H
#define ELF_RUNTIME_ARCH_EMIT_AARCH64_ASM_H

// Pure-C AArch64 instruction encoder and label patcher (refactor/56-host-emit.md).
//
// Layer 0 of the native host code generation stack: standard-only, zero host OS headers,
// zero guest/IR/WASM semantics. Shared by the cross-architecture IR JIT backend
// (arch/ir/emit_aarch64.c) and the native WASM baseline JIT (engine/wasm_jit/).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    A64_EQ = 0,  // equal (Z == 1)
    A64_NE = 1,  // not equal (Z == 0)
    A64_CS = 2,  // unsigned >= (C == 1); alias HS
    A64_CC = 3,  // unsigned <  (C == 0); alias LO
    A64_MI = 4,  // negative (N == 1)
    A64_PL = 5,  // non-negative (N == 0)
    A64_VS = 6,  // overflow (V == 1)
    A64_VC = 7,  // no overflow (V == 0)
    A64_HI = 8,  // unsigned >
    A64_LS = 9,  // unsigned <=
    A64_GE = 10, // signed >=
    A64_LT = 11, // signed <
    A64_GT = 12, // signed >
    A64_LE = 13, // signed <=
    A64_AL = 14, // always
} A64Cond;

#define A64_HS A64_CS
#define A64_LO A64_CC

enum {
    A64_FP = 29,
    A64_LR = 30,
    A64_ZR = 31,
    A64_SP = 31,
};

typedef enum {
    A64_SHIFT_LSL = 0,
    A64_SHIFT_LSR = 1,
    A64_SHIFT_ASR = 2,
    A64_SHIFT_ROR = 3,
} A64Shift;

typedef struct {
    uint32_t *out;
    size_t len;      // emitted 32-bit instruction words
    size_t cap;      // capacity in 32-bit instruction words
    int overflow;    // 1 if len reached cap
    int error;       // 1 if an out-of-range immediate or branch fixup failed
} A64Buf;

typedef enum {
    A64_FIXUP_B = 0,      // B / BL (±128 MiB, imm26)
    A64_FIXUP_B_COND = 1, // B.cond / CBZ / CBNZ (±1 MiB, imm19 << 5)
    A64_FIXUP_TBZ = 2,    // TBZ / TBNZ (±32 KiB, imm14 << 5)
} A64FixupKind;

typedef struct {
    size_t word_idx;
    A64FixupKind kind;
} A64Fixup;

static inline void a64_buf_init(A64Buf *b, uint32_t *out, size_t cap_words) {
    b->out = out;
    b->len = 0;
    b->cap = cap_words;
    b->overflow = 0;
    b->error = 0;
}

static inline size_t a64_pos(const A64Buf *b) { return b->len; }
static inline size_t a64_bytes(const A64Buf *b) { return b->len * 4; }
static inline int a64_ok(const A64Buf *b) { return !b->overflow && !b->error; }

static inline void a64_emit(A64Buf *b, uint32_t insn) {
    if (b->len < b->cap) b->out[b->len++] = insn;
    else b->overflow = 1;
}

static inline A64Cond a64_cond_invert(A64Cond c) { return (A64Cond)((unsigned)c ^ 1u); }

// ---- System & Barriers ----------------------------------------------------------------------

static inline void a64_nop(A64Buf *b) { a64_emit(b, 0xd503201fu); }
static inline void a64_dmb_ish(A64Buf *b) { a64_emit(b, 0xd5033bbfu); }
static inline void a64_brk(A64Buf *b, uint16_t imm16) {
    a64_emit(b, 0xd4200000u | ((uint32_t)imm16 << 5));
}

// ---- Branches & Label Patching --------------------------------------------------------------

static inline int a64_patch_fixup(A64Buf *b, A64Fixup fx, size_t target_word) {
    if (b->overflow || fx.word_idx >= b->len) {
        b->error = 1;
        return -1;
    }
    int64_t delta = (int64_t)target_word - (int64_t)fx.word_idx;
    uint32_t insn = b->out[fx.word_idx];
    switch (fx.kind) {
    case A64_FIXUP_B:
        if (delta < -(INT64_C(1) << 25) || delta >= (INT64_C(1) << 25)) {
            b->error = 1;
            return -1;
        }
        b->out[fx.word_idx] = (insn & 0xfc000000u) | ((uint32_t)delta & 0x03ffffffu);
        return 0;
    case A64_FIXUP_B_COND:
        if (delta < -(INT64_C(1) << 18) || delta >= (INT64_C(1) << 18)) {
            b->error = 1;
            return -1;
        }
        b->out[fx.word_idx] = (insn & 0xff00001fu) | (((uint32_t)delta & 0x7ffffu) << 5);
        return 0;
    case A64_FIXUP_TBZ:
        if (delta < -(INT64_C(1) << 13) || delta >= (INT64_C(1) << 13)) {
            b->error = 1;
            return -1;
        }
        b->out[fx.word_idx] = (insn & 0xfff8001fu) | (((uint32_t)delta & 0x3fffu) << 5);
        return 0;
    }
    b->error = 1;
    return -1;
}

static inline A64Fixup a64_b_placeholder(A64Buf *b) {
    A64Fixup fx = {b->len, A64_FIXUP_B};
    a64_emit(b, 0x14000000u);
    return fx;
}

static inline A64Fixup a64_bl_placeholder(A64Buf *b) {
    A64Fixup fx = {b->len, A64_FIXUP_B};
    a64_emit(b, 0x94000000u);
    return fx;
}

static inline A64Fixup a64_b_cond_placeholder(A64Buf *b, A64Cond cond) {
    A64Fixup fx = {b->len, A64_FIXUP_B_COND};
    a64_emit(b, 0x54000000u | ((uint32_t)cond & 0xfu));
    return fx;
}

static inline A64Fixup a64_cbz_placeholder(A64Buf *b, int is64, unsigned rt) {
    A64Fixup fx = {b->len, A64_FIXUP_B_COND};
    a64_emit(b, ((uint32_t)(is64 != 0) << 31) | 0x34000000u | (rt & 31u));
    return fx;
}

static inline A64Fixup a64_cbnz_placeholder(A64Buf *b, int is64, unsigned rt) {
    A64Fixup fx = {b->len, A64_FIXUP_B_COND};
    a64_emit(b, ((uint32_t)(is64 != 0) << 31) | 0x35000000u | (rt & 31u));
    return fx;
}

static inline A64Fixup a64_tbz_placeholder(A64Buf *b, unsigned rt, unsigned bit) {
    A64Fixup fx = {b->len, A64_FIXUP_TBZ};
    a64_emit(b, (((bit >> 5) & 1u) << 31) | 0x36000000u | ((bit & 31u) << 19) | (rt & 31u));
    return fx;
}

static inline A64Fixup a64_tbnz_placeholder(A64Buf *b, unsigned rt, unsigned bit) {
    A64Fixup fx = {b->len, A64_FIXUP_TBZ};
    a64_emit(b, (((bit >> 5) & 1u) << 31) | 0x37000000u | ((bit & 31u) << 19) | (rt & 31u));
    return fx;
}

static inline void a64_b_to(A64Buf *b, size_t target_word) {
    A64Fixup fx = a64_b_placeholder(b);
    a64_patch_fixup(b, fx, target_word);
}

static inline void a64_bl_to(A64Buf *b, size_t target_word) {
    A64Fixup fx = a64_bl_placeholder(b);
    a64_patch_fixup(b, fx, target_word);
}

static inline void a64_b_cond_to(A64Buf *b, A64Cond cond, size_t target_word) {
    A64Fixup fx = a64_b_cond_placeholder(b, cond);
    a64_patch_fixup(b, fx, target_word);
}

static inline void a64_cbz_to(A64Buf *b, int is64, unsigned rt, size_t target_word) {
    A64Fixup fx = a64_cbz_placeholder(b, is64, rt);
    a64_patch_fixup(b, fx, target_word);
}

static inline void a64_cbnz_to(A64Buf *b, int is64, unsigned rt, size_t target_word) {
    A64Fixup fx = a64_cbnz_placeholder(b, is64, rt);
    a64_patch_fixup(b, fx, target_word);
}

static inline void a64_br(A64Buf *b, unsigned rn) {
    a64_emit(b, 0xd61f0000u | ((rn & 31u) << 5));
}

static inline void a64_blr(A64Buf *b, unsigned rn) {
    a64_emit(b, 0xd63f0000u | ((rn & 31u) << 5));
}

static inline void a64_ret(A64Buf *b) { a64_emit(b, 0xd65f03c0u); }

static inline void a64_ret_reg(A64Buf *b, unsigned rn) {
    a64_emit(b, 0xd65f0000u | ((rn & 31u) << 5));
}

// ---- Move Wide & Immediate Materialization --------------------------------------------------

static inline void a64_movz(A64Buf *b, int is64, unsigned rd, uint16_t imm16, unsigned shift) {
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t hw = (shift >> 4) & 3u;
    a64_emit(b, (sf << 31) | 0x52800000u | (hw << 21) | ((uint32_t)imm16 << 5) | (rd & 31u));
}

static inline void a64_movn(A64Buf *b, int is64, unsigned rd, uint16_t imm16, unsigned shift) {
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t hw = (shift >> 4) & 3u;
    a64_emit(b, (sf << 31) | 0x12800000u | (hw << 21) | ((uint32_t)imm16 << 5) | (rd & 31u));
}

static inline void a64_movk(A64Buf *b, int is64, unsigned rd, uint16_t imm16, unsigned shift) {
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t hw = (shift >> 4) & 3u;
    a64_emit(b, (sf << 31) | 0x72800000u | (hw << 21) | ((uint32_t)imm16 << 5) | (rd & 31u));
}

static inline void a64_mov_imm64(A64Buf *b, unsigned rd, uint64_t val) {
    if (val == 0) {
        a64_movz(b, 1, rd, 0, 0);
        return;
    }
    if (~val <= 0xffffu) {
        a64_movn(b, 1, rd, (uint16_t)(~val), 0);
        return;
    }
    int emitted = 0;
    for (unsigned s = 0; s < 64; s += 16) {
        uint16_t chunk = (uint16_t)(val >> s);
        if (chunk == 0) continue;
        if (!emitted) {
            a64_movz(b, 1, rd, chunk, s);
            emitted = 1;
        } else {
            a64_movk(b, 1, rd, chunk, s);
        }
    }
}

static inline void a64_mov_imm32(A64Buf *b, unsigned rd, uint32_t val) {
    uint16_t lo = (uint16_t)(val & 0xffffu);
    uint16_t hi = (uint16_t)(val >> 16);
    if (hi == 0) {
        a64_movz(b, 0, rd, lo, 0);
    } else if (lo == 0) {
        a64_movz(b, 0, rd, hi, 16);
    } else if (~val <= 0xffffu) {
        a64_movn(b, 0, rd, (uint16_t)(~val), 0);
    } else {
        a64_movz(b, 0, rd, lo, 0);
        a64_movk(b, 0, rd, hi, 16);
    }
}

// ---- Data Processing: Immediate -------------------------------------------------------------

static inline void a64_add_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, uint32_t imm12, int shift12) {
    if (imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t sh = (uint32_t)(shift12 != 0);
    a64_emit(b, (sf << 31) | 0x11000000u | (sh << 22) | (imm12 << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_adds_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, uint32_t imm12, int shift12) {
    if (imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t sh = (uint32_t)(shift12 != 0);
    a64_emit(b, (sf << 31) | 0x31000000u | (sh << 22) | (imm12 << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_sub_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, uint32_t imm12, int shift12) {
    if (imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t sh = (uint32_t)(shift12 != 0);
    a64_emit(b, (sf << 31) | 0x51000000u | (sh << 22) | (imm12 << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_subs_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, uint32_t imm12, int shift12) {
    if (imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    uint32_t sf = (uint32_t)(is64 != 0);
    uint32_t sh = (uint32_t)(shift12 != 0);
    a64_emit(b, (sf << 31) | 0x71000000u | (sh << 22) | (imm12 << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_cmp_imm(A64Buf *b, int is64, unsigned rn, uint32_t imm12) {
    a64_subs_imm(b, is64, A64_ZR, rn, imm12, 0);
}

static inline void a64_mov_sp(A64Buf *b, unsigned rd, unsigned rn) {
    a64_add_imm(b, 1, rd, rn, 0, 0);
}

// ---- Data Processing: Register (ALU, Bitwise, Shifts, Multiply/Divide) ----------------------

static inline void a64_add_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x0b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_adds_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x2b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_sub_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x4b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_subs_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x6b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_cmp_reg(A64Buf *b, int is64, unsigned rn, unsigned rm) {
    a64_subs_reg(b, is64, A64_ZR, rn, rm);
}

static inline void a64_neg(A64Buf *b, int is64, unsigned rd, unsigned rm) {
    a64_sub_reg(b, is64, rd, A64_ZR, rm);
}

static inline void a64_and_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x0a000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_bic_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x0a200000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_orr_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x2a000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_orn_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x2a200000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_eor_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x4a000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_ands_reg(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x6a000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_tst_reg(A64Buf *b, int is64, unsigned rn, unsigned rm) {
    a64_ands_reg(b, is64, A64_ZR, rn, rm);
}

static inline void a64_mov_reg(A64Buf *b, int is64, unsigned rd, unsigned rm) {
    a64_orr_reg(b, is64, rd, A64_ZR, rm);
}

static inline void a64_mvn_reg(A64Buf *b, int is64, unsigned rd, unsigned rm) {
    a64_orn_reg(b, is64, rd, A64_ZR, rm);
}

static inline void a64_madd(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1b000000u | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_msub(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1b008000u | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_mul(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    a64_madd(b, is64, rd, rn, rm, A64_ZR);
}

static inline void a64_smulh(A64Buf *b, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(b, 0x9b407c00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_umulh(A64Buf *b, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(b, 0x9bc07c00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_udiv(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1ac00800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_sdiv(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1ac00c00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_lslv(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1ac02000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_lsrv(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1ac02400u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_asrv(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1ac02800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_rorv(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1ac02c00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

// ---- Bitfield, Extensions, Bit Manipulation -------------------------------------------------

static inline void a64_ubfm(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x53000000u | (sf << 22) | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
                    ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_bfm(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x33000000u | (sf << 22) | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
                    ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_bfi(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
    unsigned reg_bits = is64 ? 64u : 32u;
    unsigned immr = (reg_bits - (lsb & (reg_bits - 1u))) & (reg_bits - 1u);
    a64_bfm(b, is64, rd, rn, immr, width - 1u);
}

static inline void a64_sbfm(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x13000000u | (sf << 22) | ((immr & 63u) << 16) | ((imms & 63u) << 10) |
                    ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_lsl_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned shift) {
    unsigned width = is64 ? 64u : 32u;
    shift &= width - 1u;
    if (shift == 0) {
        a64_mov_reg(b, is64, rd, rn);
        return;
    }
    a64_ubfm(b, is64, rd, rn, width - shift, width - 1u - shift);
}

static inline void a64_lsr_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned shift) {
    unsigned width = is64 ? 64u : 32u;
    shift &= width - 1u;
    a64_ubfm(b, is64, rd, rn, shift, width - 1u);
}

static inline void a64_asr_imm(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned shift) {
    unsigned width = is64 ? 64u : 32u;
    shift &= width - 1u;
    a64_sbfm(b, is64, rd, rn, shift, width - 1u);
}

static inline void a64_uxtb(A64Buf *b, unsigned rd, unsigned rn) { a64_ubfm(b, 0, rd, rn, 0, 7); }
static inline void a64_uxth(A64Buf *b, unsigned rd, unsigned rn) { a64_ubfm(b, 0, rd, rn, 0, 15); }
static inline void a64_uxtw(A64Buf *b, unsigned rd, unsigned rn) { a64_mov_reg(b, 0, rd, rn); }
static inline void a64_sxtb(A64Buf *b, int is64, unsigned rd, unsigned rn) { a64_sbfm(b, is64, rd, rn, 0, 7); }
static inline void a64_sxth(A64Buf *b, int is64, unsigned rd, unsigned rn) { a64_sbfm(b, is64, rd, rn, 0, 15); }
static inline void a64_sxtw(A64Buf *b, unsigned rd, unsigned rn) { a64_sbfm(b, 1, rd, rn, 0, 31); }

static inline void a64_rbit(A64Buf *b, int is64, unsigned rd, unsigned rn) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x5ac00000u | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_rev16(A64Buf *b, int is64, unsigned rd, unsigned rn) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x5ac00400u | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_rev(A64Buf *b, int is64, unsigned rd, unsigned rn) {
    uint32_t insn = is64 ? 0xdac00c00u : 0x5ac00800u;
    a64_emit(b, insn | ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_clz(A64Buf *b, int is64, unsigned rd, unsigned rn) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x5ac01000u | ((rn & 31u) << 5) | (rd & 31u));
}

// ---- Conditional Select ---------------------------------------------------------------------

static inline void a64_csel(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm, A64Cond cond) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1a800000u | ((rm & 31u) << 16) | (((uint32_t)cond & 0xfu) << 12) |
                    ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_csinc(A64Buf *b, int is64, unsigned rd, unsigned rn, unsigned rm, A64Cond cond) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1a800400u | ((rm & 31u) << 16) | (((uint32_t)cond & 0xfu) << 12) |
                    ((rn & 31u) << 5) | (rd & 31u));
}

static inline void a64_cset(A64Buf *b, int is64, unsigned rd, A64Cond cond) {
    a64_csinc(b, is64, rd, A64_ZR, A64_ZR, a64_cond_invert(cond));
}

// ---- Loads & Stores (GPR) -------------------------------------------------------------------

// size_log2: 0=8-bit, 1=16-bit, 2=32-bit, 3=64-bit. byte_offset must be aligned to (1 << size_log2).
static inline void a64_ldr_uimm(A64Buf *b, unsigned size_log2, unsigned rt, unsigned rn, uint32_t byte_offset) {
    uint32_t scale = 1u << size_log2;
    uint32_t imm12 = byte_offset >> size_log2;
    if ((byte_offset & (scale - 1u)) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, (size_log2 << 30) | 0x39400000u | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_str_uimm(A64Buf *b, unsigned size_log2, unsigned rt, unsigned rn, uint32_t byte_offset) {
    uint32_t scale = 1u << size_log2;
    uint32_t imm12 = byte_offset >> size_log2;
    if ((byte_offset & (scale - 1u)) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, (size_log2 << 30) | 0x39000000u | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_ldrsb_uimm(A64Buf *b, int is64, unsigned rt, unsigned rn, uint32_t byte_offset) {
    if (byte_offset > 0xfffu) {
        b->error = 1;
        return;
    }
    uint32_t opc = is64 ? 2u : 3u;
    a64_emit(b, 0x39000000u | (opc << 22) | (byte_offset << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_ldrsh_uimm(A64Buf *b, int is64, unsigned rt, unsigned rn, uint32_t byte_offset) {
    uint32_t imm12 = byte_offset >> 1;
    if ((byte_offset & 1u) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    uint32_t opc = is64 ? 2u : 3u;
    a64_emit(b, (1u << 30) | 0x39000000u | (opc << 22) | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_ldrsw_uimm(A64Buf *b, unsigned rt, unsigned rn, uint32_t byte_offset) {
    uint32_t imm12 = byte_offset >> 2;
    if ((byte_offset & 3u) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, (2u << 30) | 0x39800000u | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

// Register-offset [rn, rm] (unscaled, 64-bit rm index).
static inline void a64_ldr_reg(A64Buf *b, unsigned size_log2, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(b, (size_log2 << 30) | 0x38606800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_str_reg(A64Buf *b, unsigned size_log2, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(b, (size_log2 << 30) | 0x38206800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u));
}

// Unscaled signed 9-bit byte-offset [-256, 255] load/store (scalar 1/2/4/8B and 128-bit Q).
static inline void a64_ldur(A64Buf *b, unsigned size_log2, unsigned rt, unsigned rn, int32_t simm9) {
    if (simm9 < -256 || simm9 > 255) {
        b->error = 1;
        return;
    }
    a64_emit(b, (size_log2 << 30) | 0x38400000u | (((uint32_t)simm9 & 0x1ffu) << 12) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_stur(A64Buf *b, unsigned size_log2, unsigned rt, unsigned rn, int32_t simm9) {
    if (simm9 < -256 || simm9 > 255) {
        b->error = 1;
        return;
    }
    a64_emit(b, (size_log2 << 30) | 0x38000000u | (((uint32_t)simm9 & 0x1ffu) << 12) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_ldur_q(A64Buf *b, unsigned vt, unsigned rn, int32_t simm9) {
    if (simm9 < -256 || simm9 > 255) {
        b->error = 1;
        return;
    }
    a64_emit(b, 0x3cc00000u | (((uint32_t)simm9 & 0x1ffu) << 12) | ((rn & 31u) << 5) | (vt & 31u));
}

static inline void a64_stur_q(A64Buf *b, unsigned vt, unsigned rn, int32_t simm9) {
    if (simm9 < -256 || simm9 > 255) {
        b->error = 1;
        return;
    }
    a64_emit(b, 0x3c800000u | (((uint32_t)simm9 & 0x1ffu) << 12) | ((rn & 31u) << 5) | (vt & 31u));
}

// 64-bit register pair load/store (byte_offset must be multiple of 8 in [-512, 504]).
static inline void a64_pair64(A64Buf *b, uint32_t base_op, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_offset) {
    int32_t imm7 = byte_offset >> 3;
    if ((byte_offset & 7) != 0 || imm7 < -64 || imm7 > 63) {
        b->error = 1;
        return;
    }
    a64_emit(b, base_op | (((uint32_t)imm7 & 0x7fu) << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_stp(A64Buf *b, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_offset) {
    a64_pair64(b, 0xa9000000u, rt, rt2, rn, byte_offset);
}

static inline void a64_ldp(A64Buf *b, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_offset) {
    a64_pair64(b, 0xa9400000u, rt, rt2, rn, byte_offset);
}

static inline void a64_stp_pre(A64Buf *b, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_offset) {
    a64_pair64(b, 0xa9800000u, rt, rt2, rn, byte_offset);
}

static inline void a64_ldp_post(A64Buf *b, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_offset) {
    a64_pair64(b, 0xa8c00000u, rt, rt2, rn, byte_offset);
}

// 64-bit SIMD/FP D-register pair load/store (AAPCS64 d8..d15 callee-saved save/restore).
static inline void a64_stp_d(A64Buf *b, unsigned vt, unsigned vt2, unsigned rn, int32_t byte_offset) {
    a64_pair64(b, 0x6d000000u, vt, vt2, rn, byte_offset);
}

static inline void a64_ldp_d(A64Buf *b, unsigned vt, unsigned vt2, unsigned rn, int32_t byte_offset) {
    a64_pair64(b, 0x6d400000u, vt, vt2, rn, byte_offset);
}

// ---- Scalar Floating-Point (IEEE-754: is64=0 -> f32/S, is64=1 -> f64/D) ---------------------

static inline void a64_ldr_fp_uimm(A64Buf *b, int is64, unsigned rt, unsigned rn, uint32_t byte_offset) {
    unsigned size_log2 = is64 ? 3u : 2u;
    uint32_t scale = 1u << size_log2;
    uint32_t imm12 = byte_offset >> size_log2;
    if ((byte_offset & (scale - 1u)) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, (size_log2 << 30) | 0x3d400000u | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_str_fp_uimm(A64Buf *b, int is64, unsigned rt, unsigned rn, uint32_t byte_offset) {
    unsigned size_log2 = is64 ? 3u : 2u;
    uint32_t scale = 1u << size_log2;
    uint32_t imm12 = byte_offset >> size_log2;
    if ((byte_offset & (scale - 1u)) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, (size_log2 << 30) | 0x3d000000u | (imm12 << 10) | ((rn & 31u) << 5) | (rt & 31u));
}

static inline void a64_fmov_to_fp(A64Buf *b, int is64, unsigned fd, unsigned rn) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1e270000u | (sf << 22) | ((rn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fmov_to_gpr(A64Buf *b, int is64, unsigned rd, unsigned fn) {
    uint32_t sf = (uint32_t)(is64 != 0);
    a64_emit(b, (sf << 31) | 0x1e260000u | (sf << 22) | ((fn & 31u) << 5) | (rd & 31u));
}

static inline void a64_fadd(A64Buf *b, int is64, unsigned fd, unsigned fn, unsigned fm) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e202800u | (ft << 22) | ((fm & 31u) << 16) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fsub(A64Buf *b, int is64, unsigned fd, unsigned fn, unsigned fm) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e203800u | (ft << 22) | ((fm & 31u) << 16) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fmul(A64Buf *b, int is64, unsigned fd, unsigned fn, unsigned fm) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e200800u | (ft << 22) | ((fm & 31u) << 16) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fdiv(A64Buf *b, int is64, unsigned fd, unsigned fn, unsigned fm) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e201800u | (ft << 22) | ((fm & 31u) << 16) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fsqrt(A64Buf *b, int is64, unsigned fd, unsigned fn) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e21c000u | (ft << 22) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fabs(A64Buf *b, int is64, unsigned fd, unsigned fn) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e20c000u | (ft << 22) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fneg(A64Buf *b, int is64, unsigned fd, unsigned fn) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e214000u | (ft << 22) | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fcmp(A64Buf *b, int is64, unsigned fn, unsigned fm) {
    uint32_t ft = (uint32_t)(is64 != 0);
    a64_emit(b, 0x1e202000u | (ft << 22) | ((fm & 31u) << 16) | ((fn & 31u) << 5));
}

static inline void a64_fcvt_s_to_d(A64Buf *b, unsigned fd, unsigned fn) {
    a64_emit(b, 0x1e22c000u | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fcvt_d_to_s(A64Buf *b, unsigned fd, unsigned fn) {
    a64_emit(b, 0x1e624000u | ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_scvtf(A64Buf *b, int int64, int fp64, unsigned fd, unsigned rn) {
    uint32_t sf = (uint32_t)(int64 != 0);
    uint32_t ft = (uint32_t)(fp64 != 0);
    a64_emit(b, (sf << 31) | 0x1e220000u | (ft << 22) | ((rn & 31u) << 5) | (fd & 31u));
}

static inline void a64_ucvtf(A64Buf *b, int int64, int fp64, unsigned fd, unsigned rn) {
    uint32_t sf = (uint32_t)(int64 != 0);
    uint32_t ft = (uint32_t)(fp64 != 0);
    a64_emit(b, (sf << 31) | 0x1e230000u | (ft << 22) | ((rn & 31u) << 5) | (fd & 31u));
}

static inline void a64_fcvtzs(A64Buf *b, int int64, int fp64, unsigned rd, unsigned fn) {
    uint32_t sf = (uint32_t)(int64 != 0);
    uint32_t ft = (uint32_t)(fp64 != 0);
    a64_emit(b, (sf << 31) | 0x1e380000u | (ft << 22) | ((fn & 31u) << 5) | (rd & 31u));
}

static inline void a64_fcvtzu(A64Buf *b, int int64, int fp64, unsigned rd, unsigned fn) {
    uint32_t sf = (uint32_t)(int64 != 0);
    uint32_t ft = (uint32_t)(fp64 != 0);
    a64_emit(b, (sf << 31) | 0x1e390000u | (ft << 22) | ((fn & 31u) << 5) | (rd & 31u));
}

// ---- AdvSIMD 128-bit Vector (Q / Vn.16B..2D, lane_log2: 0=8B*2/16B, 1=8H, 2=4S, 3=2D) -------

static inline void a64_ldr_q_uimm(A64Buf *b, unsigned vt, unsigned rn, uint32_t byte_offset) {
    uint32_t imm12 = byte_offset >> 4;
    if ((byte_offset & 15u) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, 0x3dc00000u | (imm12 << 10) | ((rn & 31u) << 5) | (vt & 31u));
}

static inline void a64_str_q_uimm(A64Buf *b, unsigned vt, unsigned rn, uint32_t byte_offset) {
    uint32_t imm12 = byte_offset >> 4;
    if ((byte_offset & 15u) != 0 || imm12 > 0xfffu) {
        b->error = 1;
        return;
    }
    a64_emit(b, 0x3d800000u | (imm12 << 10) | ((rn & 31u) << 5) | (vt & 31u));
}

static inline void a64_ldr_q_reg(A64Buf *b, unsigned vt, unsigned rn, unsigned rm) {
    a64_emit(b, 0x3ce06800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (vt & 31u));
}

static inline void a64_str_q_reg(A64Buf *b, unsigned vt, unsigned rn, unsigned rm) {
    a64_emit(b, 0x3ca06800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (vt & 31u));
}

static inline void a64_vadd(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e208400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsub(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e208400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vmul(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e209c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vcmeq(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e208c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vumin(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e206c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vumax(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e206400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vzip1(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e003800u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vzip2(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e007800u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vtbl1(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e000000u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vdup_16b(A64Buf *b, unsigned vd, unsigned rn) {
    a64_emit(b, 0x4e010c00u | ((rn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vushl(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e204400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsshl(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e204400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_cnt_8b(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x0e205800u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_addv_8b(A64Buf *b, unsigned fd, unsigned vn) {
    a64_emit(b, 0x0e31b800u | ((vn & 31u) << 5) | (fd & 31u));
}

static inline void a64_vand(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e201c00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vbic(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e601c00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vorr(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4ea01c00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vcmgt(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e203400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vcmge(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e203c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vcmeq_zero(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e209800u | ((lane_log2 & 3u) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vdup_gpr(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned rn) {
    a64_emit(b, 0x4e000c00u | ((1u << (lane_log2 & 3u)) << 16) | ((rn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vumov_d1(A64Buf *b, unsigned rd, unsigned vn) {
    a64_emit(b, 0x4e183c00u | ((vn & 31u) << 5) | (rd & 31u));
}

static inline void a64_vtbl2(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e002000u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfadd(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e20d400u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfsub(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4ea0d400u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfmul(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e20dc00u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfdiv(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e20fc00u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfsqrt(A64Buf *b, int is64, unsigned vd, unsigned vn) {
    a64_emit(b, 0x6ea1f800u | ((uint32_t)(is64 != 0) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vnot(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x6e205800u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_veor(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e201c00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vbsl(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e601c00u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vcmlt_zero(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e20a800u | ((lane_log2 & 3u) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsqadd(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e200c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vuqadd(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e200c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsqsub(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e202c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vuqsub(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e202c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsmin(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e206c00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsmax(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e206400u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vextmul(A64Buf *b, unsigned aux, unsigned vd, unsigned vn, unsigned vm) {
    uint32_t q = (aux >> 3) & 1u;
    uint32_t u = (aux >> 2) & 1u;
    uint32_t sz = aux & 3u;
    a64_emit(b, 0x0e20c000u | (q << 30) | (u << 29) | (sz << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsxtl_2s(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x0f20a400u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vscvtf(A64Buf *b, int is64, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e21d800u | ((uint32_t)(is64 != 0) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfcmeq(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e20e400u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfcmge(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e20e400u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfcmgt(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6ea0e400u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_csetm_ne(A64Buf *b, unsigned rd) {
    a64_emit(b, 0xda9f03e0u | (rd & 31u));
}

static inline void a64_vext(A64Buf *b, unsigned vd, unsigned vn, unsigned vm, unsigned imm4) {
    a64_emit(b, 0x6e000000u | ((vm & 31u) << 16) | ((imm4 & 15u) << 11) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vdup_lane_s(A64Buf *b, unsigned vd, unsigned vn, unsigned lane) {
    a64_emit(b, 0x4e040400u | ((lane & 3u) << 19) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vins_d1_gpr(A64Buf *b, unsigned vd, unsigned rn) {
    a64_emit(b, 0x4e181c00u | ((rn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vins_lane0(A64Buf *b, int is64, unsigned vd, unsigned vn) {
    a64_emit(b, (is64 ? 0x6e080400u : 0x6e040400u) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsqxtn(A64Buf *b, unsigned src_log2, int high, unsigned vd, unsigned vn) {
    uint32_t sz = (src_log2 - 1u) & 3u;
    a64_emit(b, 0x0e214800u | ((uint32_t)(high != 0) << 30) | (sz << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vsqxtun(A64Buf *b, unsigned src_log2, int high, unsigned vd, unsigned vn) {
    uint32_t sz = (src_log2 - 1u) & 3u;
    a64_emit(b, 0x2e212800u | ((uint32_t)(high != 0) << 30) | (sz << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vaddp(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e20bc00u | ((lane_log2 & 3u) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vuabd_16b(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x6e207400u | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vuaddlp(A64Buf *b, unsigned src_log2, unsigned vd, unsigned vn) {
    a64_emit(b, 0x6e202800u | ((src_log2 & 3u) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vshr_imm(A64Buf *b, int is_unsigned, unsigned lane_log2, unsigned vd, unsigned vn, unsigned shift) {
    uint32_t immhb = (16u << (lane_log2 & 3u)) - shift;
    uint32_t u = (uint32_t)(is_unsigned != 0);
    a64_emit(b, 0x4f000400u | (u << 29) | ((immhb & 0x7fu) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vneg(A64Buf *b, unsigned lane_log2, unsigned vd, unsigned vn) {
    a64_emit(b, 0x6e20b800u | ((lane_log2 & 3u) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfmla(A64Buf *b, int is64, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x4e20cc00u | ((uint32_t)(is64 != 0) << 22) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfabs(A64Buf *b, int is64, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4ea0f800u | ((uint32_t)(is64 != 0) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vfneg(A64Buf *b, int is64, unsigned vd, unsigned vn) {
    a64_emit(b, 0x6ea0f800u | ((uint32_t)(is64 != 0) << 22) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_fmadd(A64Buf *b, int is64, unsigned fd, unsigned fn, unsigned fm, unsigned fa) {
    a64_emit(b, 0x1f000000u | ((uint32_t)(is64 != 0) << 22) | ((fm & 31u) << 16) | ((fa & 31u) << 10) |
                    ((fn & 31u) << 5) | (fd & 31u));
}

static inline void a64_vaese(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e284800u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vaesd(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e285800u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vaesmc(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e286800u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vaesimc(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x4e287800u | ((vn & 31u) << 5) | (vd & 31u));
}

// SHA256H Qd, Qn, Vm.4S; SHA256H2 Qd, Qn, Vm.4S; SHA256SU1 Vd.4S, Vn.4S, Vm.4S (FEAT_SHA256).
static inline void a64_vsha256_3(A64Buf *b, unsigned opcode, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x5e000000u | ((vm & 31u) << 16) | ((opcode & 7u) << 12) | ((vn & 31u) << 5) | (vd & 31u));
}
static inline void a64_vsha256h(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) { a64_vsha256_3(b, 4u, vd, vn, vm); }
static inline void a64_vsha256h2(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) { a64_vsha256_3(b, 5u, vd, vn, vm); }
static inline void a64_vsha256su1(A64Buf *b, unsigned vd, unsigned vn, unsigned vm) { a64_vsha256_3(b, 6u, vd, vn, vm); }
// SHA256SU0 Vd.4S, Vn.4S.
static inline void a64_vsha256su0(A64Buf *b, unsigned vd, unsigned vn) {
    a64_emit(b, 0x5e282800u | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_vpmull(A64Buf *b, int high, unsigned vd, unsigned vn, unsigned vm) {
    a64_emit(b, 0x0ee0e000u | ((uint32_t)(high != 0) << 30) | ((vm & 31u) << 16) | ((vn & 31u) << 5) | (vd & 31u));
}

static inline void a64_crc32c(A64Buf *b, unsigned size_log2, unsigned rd, unsigned rn, unsigned rm) {
    uint32_t sf = (size_log2 == 3u) ? 1u : 0u;
    a64_emit(b, (sf << 31) | 0x1ac05000u | ((size_log2 & 3u) << 10) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u));
}

#endif

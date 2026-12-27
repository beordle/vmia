#ifndef ELF_RUNTIME_ARCH_EMIT_X86_64_ASM_H
#define ELF_RUNTIME_ARCH_EMIT_X86_64_ASM_H

// Pure-C x86-64 instruction encoder and rel32 label patcher (refactor/56-host-emit.md, M4).
//
// Layer 0 of the native host code generation stack: standard-only, zero host OS headers,
// zero guest/IR/WASM semantics. Shared by the cross-architecture IR JIT backend
// (arch/ir/emit_x86_64.c) and the native WASM baseline JIT (engine/wasm_jit/emit_x86_64.c).

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    X64_RAX = 0,
    X64_RCX = 1,
    X64_RDX = 2,
    X64_RBX = 3,
    X64_RSP = 4,
    X64_RBP = 5,
    X64_RSI = 6,
    X64_RDI = 7,
    X64_R8 = 8,
    X64_R9 = 9,
    X64_R10 = 10,
    X64_R11 = 11,
    X64_R12 = 12,
    X64_R13 = 13,
    X64_R14 = 14,
    X64_R15 = 15,
};

typedef enum {
    X64_O = 0,
    X64_NO = 1,
    X64_B = 2,   // unsigned <  (CF == 1)
    X64_AE = 3,  // unsigned >= (CF == 0)
    X64_E = 4,   // equal       (ZF == 1)
    X64_NE = 5,  // not equal   (ZF == 0)
    X64_BE = 6,  // unsigned <= (CF == 1 || ZF == 1)
    X64_A = 7,   // unsigned >  (CF == 0 && ZF == 0)
    X64_S = 8,
    X64_NS = 9,
    X64_P = 10,  // parity / unordered (PF == 1)
    X64_NP = 11, // ordered            (PF == 0)
    X64_L = 12,  // signed <
    X64_GE = 13, // signed >=
    X64_LE = 14, // signed <=
    X64_G = 15,  // signed >
} X64Cond;

typedef struct {
    uint8_t *out;
    size_t len;
    size_t cap;
    int overflow;
    int error;
} X64Buf;

typedef struct {
    size_t disp_off; // byte offset of rel32 displacement field
} X64Fixup;

static inline void x64_buf_init(X64Buf *b, uint8_t *out, size_t cap) {
    b->out = out;
    b->len = 0;
    b->cap = cap;
    b->overflow = 0;
    b->error = 0;
}

static inline size_t x64_pos(const X64Buf *b) { return b->len; }
static inline int x64_ok(const X64Buf *b) { return !b->overflow && !b->error; }

static inline void x64_u8(X64Buf *b, uint8_t v) {
    if (b->len < b->cap) b->out[b->len++] = v;
    else b->overflow = 1;
}

static inline void x64_u32(X64Buf *b, uint32_t v) {
    if (b->len + 4 <= b->cap) {
        memcpy(b->out + b->len, &v, 4);
        b->len += 4;
    } else {
        b->overflow = 1;
    }
}

static inline void x64_u64(X64Buf *b, uint64_t v) {
    if (b->len + 8 <= b->cap) {
        memcpy(b->out + b->len, &v, 8);
        b->len += 8;
    } else {
        b->overflow = 1;
    }
}

static inline void x64_rex(X64Buf *b, int w, unsigned reg, unsigned idx, unsigned rm, int force) {
    uint8_t rex = (uint8_t)(0x40u | ((w != 0) << 3) | (((reg >> 3) & 1u) << 2) |
                            (((idx >> 3) & 1u) << 1) | ((rm >> 3) & 1u));
    if (rex != 0x40u || force) x64_u8(b, rex);
}

static inline void x64_modrm_reg(X64Buf *b, unsigned reg, unsigned rm) {
    x64_u8(b, (uint8_t)(0xc0u | ((reg & 7u) << 3) | (rm & 7u)));
}

static inline void x64_modrm_disp(X64Buf *b, unsigned reg, unsigned base, int32_t disp) {
    unsigned b7 = base & 7u;
    unsigned r7 = reg & 7u;
    if (disp == 0 && b7 != 5u) {
        x64_u8(b, (uint8_t)((r7 << 3) | b7));
        if (b7 == 4u) x64_u8(b, 0x24u);
    } else if (disp >= -128 && disp <= 127) {
        x64_u8(b, (uint8_t)(0x40u | (r7 << 3) | b7));
        if (b7 == 4u) x64_u8(b, 0x24u);
        x64_u8(b, (uint8_t)(int8_t)disp);
    } else {
        x64_u8(b, (uint8_t)(0x80u | (r7 << 3) | b7));
        if (b7 == 4u) x64_u8(b, 0x24u);
        x64_u32(b, (uint32_t)disp);
    }
}

// [base + idx] (idx must not be RSP).
static inline void x64_modrm_sib(X64Buf *b, unsigned reg, unsigned base, unsigned idx) {
    if (idx == X64_RSP) {
        b->error = 1;
        return;
    }
    unsigned b7 = base & 7u;
    unsigned r7 = reg & 7u;
    unsigned i7 = idx & 7u;
    uint8_t sib = (uint8_t)((i7 << 3) | b7);
    if (b7 == 5u) {
        x64_u8(b, (uint8_t)(0x44u | (r7 << 3)));
        x64_u8(b, sib);
        x64_u8(b, 0);
    } else {
        x64_u8(b, (uint8_t)(0x04u | (r7 << 3)));
        x64_u8(b, sib);
    }
}

// [base + idx + disp] (idx must not be RSP).
static inline void x64_modrm_sib_disp(X64Buf *b, unsigned reg, unsigned base, unsigned idx, int32_t disp) {
    if (idx == X64_RSP) {
        b->error = 1;
        return;
    }
    unsigned b7 = base & 7u;
    unsigned r7 = reg & 7u;
    uint8_t sib = (uint8_t)(((idx & 7u) << 3) | b7);
    if (disp == 0 && b7 != 5u) {
        x64_u8(b, (uint8_t)(0x04u | (r7 << 3)));
        x64_u8(b, sib);
    } else if (disp >= -128 && disp <= 127) {
        x64_u8(b, (uint8_t)(0x44u | (r7 << 3)));
        x64_u8(b, sib);
        x64_u8(b, (uint8_t)(int8_t)disp);
    } else {
        x64_u8(b, (uint8_t)(0x84u | (r7 << 3)));
        x64_u8(b, sib);
        x64_u32(b, (uint32_t)disp);
    }
}

// ---- System, Stack, Control Flow ------------------------------------------------------------

static inline void x64_nop(X64Buf *b) { x64_u8(b, 0x90u); }
static inline void x64_ret(X64Buf *b) { x64_u8(b, 0xc3u); }
static inline void x64_mfence(X64Buf *b) { x64_u8(b, 0x0fu); x64_u8(b, 0xaeu); x64_u8(b, 0xf0u); }

static inline void x64_push(X64Buf *b, unsigned reg) {
    if (reg >= 8) x64_u8(b, 0x41u);
    x64_u8(b, (uint8_t)(0x50u | (reg & 7u)));
}

static inline void x64_pop(X64Buf *b, unsigned reg) {
    if (reg >= 8) x64_u8(b, 0x41u);
    x64_u8(b, (uint8_t)(0x58u | (reg & 7u)));
}

static inline int x64_patch_fixup(X64Buf *b, X64Fixup fx, size_t target_off) {
    if (b->overflow || fx.disp_off + 4 > b->len) {
        b->error = 1;
        return -1;
    }
    int64_t delta = (int64_t)target_off - (int64_t)(fx.disp_off + 4);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        b->error = 1;
        return -1;
    }
    int32_t d32 = (int32_t)delta;
    memcpy(b->out + fx.disp_off, &d32, 4);
    return 0;
}

static inline X64Fixup x64_jmp_placeholder(X64Buf *b) {
    x64_u8(b, 0xe9u);
    X64Fixup fx = {b->len};
    x64_u32(b, 0);
    return fx;
}

static inline X64Fixup x64_jcc_placeholder(X64Buf *b, X64Cond cc) {
    x64_u8(b, 0x0fu);
    x64_u8(b, (uint8_t)(0x80u | ((unsigned)cc & 0xfu)));
    X64Fixup fx = {b->len};
    x64_u32(b, 0);
    return fx;
}

static inline void x64_jmp_to(X64Buf *b, size_t target_off) {
    X64Fixup fx = x64_jmp_placeholder(b);
    x64_patch_fixup(b, fx, target_off);
}

static inline void x64_jcc_to(X64Buf *b, X64Cond cc, size_t target_off) {
    X64Fixup fx = x64_jcc_placeholder(b, cc);
    x64_patch_fixup(b, fx, target_off);
}

static inline void x64_call_reg(X64Buf *b, unsigned reg) {
    x64_rex(b, 0, 0, 0, reg, 0);
    x64_u8(b, 0xffu);
    x64_modrm_reg(b, 2, reg);
}

static inline void x64_jmp_reg(X64Buf *b, unsigned reg) {
    x64_rex(b, 0, 0, 0, reg, 0);
    x64_u8(b, 0xffu);
    x64_modrm_reg(b, 4, reg);
}

// jmp [base + disp]
static inline void x64_jmp_mem(X64Buf *b, unsigned base, int32_t disp) {
    x64_rex(b, 0, 0, 0, base, 0);
    x64_u8(b, 0xffu);
    x64_modrm_disp(b, 4, base, disp);
}

// ---- Moves, Loads, Stores, Extensions -------------------------------------------------------

static inline void x64_mov_rr(X64Buf *b, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, src, 0, dst, 0);
    x64_u8(b, 0x89u);
    x64_modrm_reg(b, src, dst);
}

static inline void x64_mov_ri32(X64Buf *b, unsigned dst, uint32_t imm) {
    if (imm == 0) {
        x64_rex(b, 0, dst, 0, dst, 0);
        x64_u8(b, 0x31u);
        x64_modrm_reg(b, dst, dst);
        return;
    }
    if (dst >= 8) x64_u8(b, 0x41u);
    x64_u8(b, (uint8_t)(0xb8u | (dst & 7u)));
    x64_u32(b, imm);
}

static inline void x64_mov_ri64(X64Buf *b, unsigned dst, uint64_t imm) {
    if (imm <= UINT32_MAX) {
        x64_mov_ri32(b, dst, (uint32_t)imm);
        return;
    }
    x64_rex(b, 1, 0, 0, dst, 0);
    x64_u8(b, (uint8_t)(0xb8u | (dst & 7u)));
    x64_u64(b, imm);
}

static inline void x64_lea_disp(X64Buf *b, unsigned dst, unsigned base, int32_t disp) {
    x64_rex(b, 1, dst, 0, base, 0);
    x64_u8(b, 0x8du);
    x64_modrm_disp(b, dst, base, disp);
}

// mov dst, imm that leaves the flags alone (x64_mov_ri32 makes XOR of a zero).
static inline void x64_mov_ri64_keep_flags(X64Buf *b, unsigned dst, uint64_t imm) {
    if (imm <= UINT32_MAX) {
        if (dst >= 8) x64_u8(b, 0x41u);
        x64_u8(b, (uint8_t)(0xb8u | (dst & 7u)));
        x64_u32(b, (uint32_t)imm);
        return;
    }
    x64_rex(b, 1, 0, 0, dst, 0);
    x64_u8(b, (uint8_t)(0xb8u | (dst & 7u)));
    x64_u64(b, imm);
}

// lea dst, [base + disp]; is64 = 0 keeps the low 32 bits of the sum, zero-extended.
static inline void x64_lea(X64Buf *b, int is64, unsigned dst, unsigned base, int32_t disp) {
    x64_rex(b, is64, dst, 0, base, 0);
    x64_u8(b, 0x8du);
    x64_modrm_disp(b, dst, base, disp);
}

// lea dst, [base + idx + disp] (idx must not be RSP).
static inline void x64_lea_sib(X64Buf *b, int is64, unsigned dst, unsigned base, unsigned idx, int32_t disp) {
    x64_rex(b, is64, dst, idx, base, 0);
    x64_u8(b, 0x8du);
    x64_modrm_sib_disp(b, dst, base, idx, disp);
}

// mov [base + disp], imm of 1 << size_log2 bytes (the 64-bit form sign-extends imm).
static inline void x64_mov_mi(X64Buf *b, unsigned size_log2, unsigned base, int32_t disp, uint32_t imm) {
    if (size_log2 == 1) x64_u8(b, 0x66u);
    x64_rex(b, size_log2 == 3, 0, 0, base, 0);
    x64_u8(b, size_log2 == 0 ? 0xc6u : 0xc7u);
    x64_modrm_disp(b, 0, base, disp);
    if (size_log2 == 0) x64_u8(b, (uint8_t)imm);
    else if (size_log2 == 1) { x64_u8(b, (uint8_t)imm); x64_u8(b, (uint8_t)(imm >> 8)); }
    else x64_u32(b, imm);
}

// mov [base + idx], imm (idx must not be RSP).
static inline void x64_mov_mi_sib(X64Buf *b, unsigned size_log2, unsigned base, unsigned idx, uint32_t imm) {
    if (size_log2 == 1) x64_u8(b, 0x66u);
    x64_rex(b, size_log2 == 3, 0, idx, base, 0);
    x64_u8(b, size_log2 == 0 ? 0xc6u : 0xc7u);
    x64_modrm_sib(b, 0, base, idx);
    if (size_log2 == 0) x64_u8(b, (uint8_t)imm);
    else if (size_log2 == 1) { x64_u8(b, (uint8_t)imm); x64_u8(b, (uint8_t)(imm >> 8)); }
    else x64_u32(b, imm);
}

// size_log2: 0=u8->u32, 1=u16->u32, 2=u32, 3=u64 (all zero-extend to 64-bit).
static inline void x64_load_disp(X64Buf *b, unsigned size_log2, unsigned dst, unsigned base, int32_t disp) {
    if (size_log2 == 0) {
        x64_rex(b, 0, dst, 0, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb6u);
        x64_modrm_disp(b, dst, base, disp);
    } else if (size_log2 == 1) {
        x64_rex(b, 0, dst, 0, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb7u);
        x64_modrm_disp(b, dst, base, disp);
    } else {
        x64_rex(b, size_log2 == 3, dst, 0, base, 0);
        x64_u8(b, 0x8bu);
        x64_modrm_disp(b, dst, base, disp);
    }
}

static inline void x64_store_disp(X64Buf *b, unsigned size_log2, unsigned base, int32_t disp, unsigned src) {
    if (size_log2 == 0) {
        x64_rex(b, 0, src, 0, base, src >= 4);
        x64_u8(b, 0x88u);
        x64_modrm_disp(b, src, base, disp);
    } else if (size_log2 == 1) {
        x64_u8(b, 0x66u);
        x64_rex(b, 0, src, 0, base, 0);
        x64_u8(b, 0x89u);
        x64_modrm_disp(b, src, base, disp);
    } else {
        x64_rex(b, size_log2 == 3, src, 0, base, 0);
        x64_u8(b, 0x89u);
        x64_modrm_disp(b, src, base, disp);
    }
}

// LOCK CMPXCHG [base + disp], src (compares/updates AL/AX/EAX/RAX)
static inline void x64_lock_cmpxchg_disp(X64Buf *b, unsigned size_log2, unsigned base, int32_t disp, unsigned src) {
    x64_u8(b, 0xf0u);
    if (size_log2 == 0) {
        x64_rex(b, 0, src, 0, base, src >= 4);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb0u);
        x64_modrm_disp(b, src, base, disp);
    } else if (size_log2 == 1) {
        x64_u8(b, 0x66u);
        x64_rex(b, 0, src, 0, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb1u);
        x64_modrm_disp(b, src, base, disp);
    } else {
        x64_rex(b, size_log2 == 3, src, 0, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb1u);
        x64_modrm_disp(b, src, base, disp);
    }
}

// LOCK XADD [base + disp], src (atomically adds src to mem and returns old mem in src)
static inline void x64_lock_xadd_disp(X64Buf *b, unsigned size_log2, unsigned base, int32_t disp, unsigned src) {
    x64_u8(b, 0xf0u);
    if (size_log2 == 0) {
        x64_rex(b, 0, src, 0, base, src >= 4);
        x64_u8(b, 0x0fu); x64_u8(b, 0xc0u);
        x64_modrm_disp(b, src, base, disp);
    } else if (size_log2 == 1) {
        x64_u8(b, 0x66u);
        x64_rex(b, 0, src, 0, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xc1u);
        x64_modrm_disp(b, src, base, disp);
    } else {
        x64_rex(b, size_log2 == 3, src, 0, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xc1u);
        x64_modrm_disp(b, src, base, disp);
    }
}

// XCHG [base + disp], src (implicitly locked on x86-64)
static inline void x64_xchg_disp(X64Buf *b, unsigned size_log2, unsigned base, int32_t disp, unsigned src) {
    if (size_log2 == 0) {
        x64_rex(b, 0, src, 0, base, src >= 4);
        x64_u8(b, 0x86u);
        x64_modrm_disp(b, src, base, disp);
    } else if (size_log2 == 1) {
        x64_u8(b, 0x66u);
        x64_rex(b, 0, src, 0, base, 0);
        x64_u8(b, 0x87u);
        x64_modrm_disp(b, src, base, disp);
    } else {
        x64_rex(b, size_log2 == 3, src, 0, base, 0);
        x64_u8(b, 0x87u);
        x64_modrm_disp(b, src, base, disp);
    }
}

static inline void x64_load_sib(X64Buf *b, unsigned size_log2, unsigned dst, unsigned base, unsigned idx) {
    if (size_log2 == 0) {
        x64_rex(b, 0, dst, idx, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb6u);
        x64_modrm_sib(b, dst, base, idx);
    } else if (size_log2 == 1) {
        x64_rex(b, 0, dst, idx, base, 0);
        x64_u8(b, 0x0fu); x64_u8(b, 0xb7u);
        x64_modrm_sib(b, dst, base, idx);
    } else {
        x64_rex(b, size_log2 == 3, dst, idx, base, 0);
        x64_u8(b, 0x8bu);
        x64_modrm_sib(b, dst, base, idx);
    }
}

static inline void x64_store_sib(X64Buf *b, unsigned size_log2, unsigned base, unsigned idx, unsigned src) {
    if (size_log2 == 0) {
        x64_rex(b, 0, src, idx, base, src >= 4);
        x64_u8(b, 0x88u);
        x64_modrm_sib(b, src, base, idx);
    } else if (size_log2 == 1) {
        x64_u8(b, 0x66u);
        x64_rex(b, 0, src, idx, base, 0);
        x64_u8(b, 0x89u);
        x64_modrm_sib(b, src, base, idx);
    } else {
        x64_rex(b, size_log2 == 3, src, idx, base, 0);
        x64_u8(b, 0x89u);
        x64_modrm_sib(b, src, base, idx);
    }
}

static inline void x64_movzx8(X64Buf *b, unsigned dst, unsigned src) {
    x64_rex(b, 0, dst, 0, src, src >= 4);
    x64_u8(b, 0x0fu); x64_u8(b, 0xb6u);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_movzx16(X64Buf *b, unsigned dst, unsigned src) {
    x64_rex(b, 0, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xb7u);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_movsx8(X64Buf *b, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, dst, 0, src, src >= 4);
    x64_u8(b, 0x0fu); x64_u8(b, 0xbeu);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_movsx16(X64Buf *b, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xbfu);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_movsxd(X64Buf *b, unsigned dst, unsigned src) {
    x64_rex(b, 1, dst, 0, src, 0);
    x64_u8(b, 0x63u);
    x64_modrm_reg(b, dst, src);
}

// ---- Integer ALU, Shifts, Multiply/Divide, Bit Ops, Cond Ops --------------------------------

static inline void x64_alu_rr(X64Buf *b, uint8_t op, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, src, 0, dst, 0);
    x64_u8(b, op);
    x64_modrm_reg(b, src, dst);
}

static inline void x64_add_rr(X64Buf *b, int is64, unsigned d, unsigned s) { x64_alu_rr(b, 0x01u, is64, d, s); }
static inline void x64_or_rr(X64Buf *b, int is64, unsigned d, unsigned s)  { x64_alu_rr(b, 0x09u, is64, d, s); }
static inline void x64_and_rr(X64Buf *b, int is64, unsigned d, unsigned s) { x64_alu_rr(b, 0x21u, is64, d, s); }
static inline void x64_sub_rr(X64Buf *b, int is64, unsigned d, unsigned s) { x64_alu_rr(b, 0x29u, is64, d, s); }
static inline void x64_xor_rr(X64Buf *b, int is64, unsigned d, unsigned s) { x64_alu_rr(b, 0x31u, is64, d, s); }
static inline void x64_cmp_rr(X64Buf *b, int is64, unsigned a, unsigned c) { x64_alu_rr(b, 0x39u, is64, a, c); }
static inline void x64_test_rr(X64Buf *b, int is64, unsigned a, unsigned c){ x64_alu_rr(b, 0x85u, is64, a, c); }

static inline void x64_alu_ri(X64Buf *b, unsigned subop, int is64, unsigned dst, int32_t imm) {
    x64_rex(b, is64, 0, 0, dst, 0);
    if (imm >= -128 && imm <= 127) {
        x64_u8(b, 0x83u);
        x64_modrm_reg(b, subop, dst);
        x64_u8(b, (uint8_t)(int8_t)imm);
    } else {
        x64_u8(b, 0x81u);
        x64_modrm_reg(b, subop, dst);
        x64_u32(b, (uint32_t)imm);
    }
}

static inline void x64_add_ri(X64Buf *b, int is64, unsigned d, int32_t imm) { x64_alu_ri(b, 0, is64, d, imm); }
static inline void x64_or_ri(X64Buf *b, int is64, unsigned d, int32_t imm)  { x64_alu_ri(b, 1, is64, d, imm); }
static inline void x64_and_ri(X64Buf *b, int is64, unsigned d, int32_t imm) { x64_alu_ri(b, 4, is64, d, imm); }
static inline void x64_sub_ri(X64Buf *b, int is64, unsigned d, int32_t imm) { x64_alu_ri(b, 5, is64, d, imm); }
static inline void x64_cmp_ri(X64Buf *b, int is64, unsigned d, int32_t imm) { x64_alu_ri(b, 7, is64, d, imm); }

// op reg, [base + disp]: 0x03 add, 0x0b or, 0x23 and, 0x2b sub, 0x33 xor, 0x3b cmp.
static inline void x64_alu_rm(X64Buf *b, uint8_t op, int is64, unsigned reg, unsigned base, int32_t disp) {
    x64_rex(b, is64, reg, 0, base, 0);
    x64_u8(b, op);
    x64_modrm_disp(b, reg, base, disp);
}

// op [base + disp], imm8 (sign-extended): subop 0 add, 5 sub, 7 cmp.
static inline void x64_alu_mi8(X64Buf *b, unsigned subop, int is64, unsigned base, int32_t disp, int8_t imm) {
    x64_rex(b, is64, 0, 0, base, 0);
    x64_u8(b, 0x83u);
    x64_modrm_disp(b, subop, base, disp);
    x64_u8(b, (uint8_t)imm);
}

static inline void x64_test_ri(X64Buf *b, int is64, unsigned r, int32_t imm) {
    x64_rex(b, is64, 0, 0, r, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 0, r);
    x64_u32(b, (uint32_t)imm);
}

// imul dst, src, imm
static inline void x64_imul_rri(X64Buf *b, int is64, unsigned dst, unsigned src, int32_t imm) {
    x64_rex(b, is64, dst, 0, src, 0);
    if (imm >= -128 && imm <= 127) {
        x64_u8(b, 0x6bu);
        x64_modrm_reg(b, dst, src);
        x64_u8(b, (uint8_t)(int8_t)imm);
    } else {
        x64_u8(b, 0x69u);
        x64_modrm_reg(b, dst, src);
        x64_u32(b, (uint32_t)imm);
    }
}

static inline void x64_not_r(X64Buf *b, int is64, unsigned dst) {
    x64_rex(b, is64, 0, 0, dst, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 2, dst);
}

static inline void x64_neg_r(X64Buf *b, int is64, unsigned dst) {
    x64_rex(b, is64, 0, 0, dst, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 3, dst);
}

static inline void x64_imul_rr(X64Buf *b, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xafu);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_mul_r(X64Buf *b, int is64, unsigned src) {
    x64_rex(b, is64, 0, 0, src, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 4, src);
}

static inline void x64_imul_r(X64Buf *b, int is64, unsigned src) {
    x64_rex(b, is64, 0, 0, src, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 5, src);
}

static inline void x64_div_r(X64Buf *b, int is64, unsigned src) {
    x64_rex(b, is64, 0, 0, src, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 6, src);
}

static inline void x64_idiv_r(X64Buf *b, int is64, unsigned src) {
    x64_rex(b, is64, 0, 0, src, 0);
    x64_u8(b, 0xf7u);
    x64_modrm_reg(b, 7, src);
}

static inline void x64_cdq(X64Buf *b) { x64_u8(b, 0x99u); }
static inline void x64_cqo(X64Buf *b) { x64_u8(b, 0x48u); x64_u8(b, 0x99u); }

static inline void x64_shift_cl(X64Buf *b, unsigned subop, int is64, unsigned dst) {
    x64_rex(b, is64, 0, 0, dst, 0);
    x64_u8(b, 0xd3u);
    x64_modrm_reg(b, subop, dst);
}

static inline void x64_shift_imm(X64Buf *b, unsigned subop, int is64, unsigned dst, uint8_t imm) {
    x64_rex(b, is64, 0, 0, dst, 0);
    x64_u8(b, 0xc1u);
    x64_modrm_reg(b, subop, dst);
    x64_u8(b, imm);
}

static inline void x64_rol_cl(X64Buf *b, int is64, unsigned d) { x64_shift_cl(b, 0, is64, d); }
static inline void x64_ror_cl(X64Buf *b, int is64, unsigned d) { x64_shift_cl(b, 1, is64, d); }
static inline void x64_shl_cl(X64Buf *b, int is64, unsigned d) { x64_shift_cl(b, 4, is64, d); }
static inline void x64_shr_cl(X64Buf *b, int is64, unsigned d) { x64_shift_cl(b, 5, is64, d); }
static inline void x64_sar_cl(X64Buf *b, int is64, unsigned d) { x64_shift_cl(b, 7, is64, d); }
static inline void x64_shl_imm(X64Buf *b, int is64, unsigned d, uint8_t n) { x64_shift_imm(b, 4, is64, d, n); }
static inline void x64_shr_imm(X64Buf *b, int is64, unsigned d, uint8_t n) { x64_shift_imm(b, 5, is64, d, n); }
static inline void x64_sar_imm(X64Buf *b, int is64, unsigned d, uint8_t n) { x64_shift_imm(b, 7, is64, d, n); }

static inline void x64_bsf(X64Buf *b, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xbcu);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_bsr(X64Buf *b, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xbdu);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_bswap(X64Buf *b, int is64, unsigned dst) {
    x64_rex(b, is64, 0, 0, dst, 0);
    x64_u8(b, 0x0fu);
    x64_u8(b, (uint8_t)(0xc8u | (dst & 7u)));
}

static inline void x64_setcc(X64Buf *b, X64Cond cc, unsigned dst) {
    x64_rex(b, 0, 0, 0, dst, dst >= 4);
    x64_u8(b, 0x0fu);
    x64_u8(b, (uint8_t)(0x90u | ((unsigned)cc & 0xfu)));
    x64_modrm_reg(b, 0, dst);
}

// setcc byte [base + disp]
static inline void x64_setcc_disp(X64Buf *b, X64Cond cc, unsigned base, int32_t disp) {
    x64_rex(b, 0, 0, 0, base, 0);
    x64_u8(b, 0x0fu);
    x64_u8(b, (uint8_t)(0x90u | ((unsigned)cc & 0xfu)));
    x64_modrm_disp(b, 0, base, disp);
}

static inline void x64_cmovcc(X64Buf *b, X64Cond cc, int is64, unsigned dst, unsigned src) {
    x64_rex(b, is64, dst, 0, src, 0);
    x64_u8(b, 0x0fu);
    x64_u8(b, (uint8_t)(0x40u | ((unsigned)cc & 0xfu)));
    x64_modrm_reg(b, dst, src);
}

// ---- Scalar SSE2 Floating-Point (is64=0 -> f32/SS, is64=1 -> f64/SD) ------------------------

static inline void x64_mov_to_xmm(X64Buf *b, int is64, unsigned xmm, unsigned gpr) {
    x64_u8(b, 0x66u);
    x64_rex(b, is64, xmm, 0, gpr, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x6eu);
    x64_modrm_reg(b, xmm, gpr);
}

static inline void x64_mov_from_xmm(X64Buf *b, int is64, unsigned gpr, unsigned xmm) {
    x64_u8(b, 0x66u);
    x64_rex(b, is64, xmm, 0, gpr, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x7eu);
    x64_modrm_reg(b, xmm, gpr);
}

static inline void x64_sse_bin(X64Buf *b, int is64, uint8_t op, unsigned dst, unsigned src) {
    x64_u8(b, is64 ? 0xf2u : 0xf3u);
    x64_rex(b, 0, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, op);
    x64_modrm_reg(b, dst, src);
}

static inline void x64_fadd(X64Buf *b, int is64, unsigned d, unsigned s)  { x64_sse_bin(b, is64, 0x58u, d, s); }
static inline void x64_fmul(X64Buf *b, int is64, unsigned d, unsigned s)  { x64_sse_bin(b, is64, 0x59u, d, s); }
static inline void x64_fsub(X64Buf *b, int is64, unsigned d, unsigned s)  { x64_sse_bin(b, is64, 0x5cu, d, s); }
static inline void x64_fdiv(X64Buf *b, int is64, unsigned d, unsigned s)  { x64_sse_bin(b, is64, 0x5eu, d, s); }
static inline void x64_fsqrt(X64Buf *b, int is64, unsigned d, unsigned s) { x64_sse_bin(b, is64, 0x51u, d, s); }

static inline void x64_ucomi(X64Buf *b, int is64, unsigned a, unsigned c) {
    if (is64) x64_u8(b, 0x66u);
    x64_rex(b, 0, a, 0, c, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x2eu);
    x64_modrm_reg(b, a, c);
}

static inline void x64_cvtss2sd(X64Buf *b, unsigned d, unsigned s) { x64_sse_bin(b, 0, 0x5au, d, s); }
static inline void x64_cvtsd2ss(X64Buf *b, unsigned d, unsigned s) { x64_sse_bin(b, 1, 0x5au, d, s); }

static inline void x64_cvtsi2fp(X64Buf *b, int int64, int fp64, unsigned xmm, unsigned gpr) {
    x64_u8(b, fp64 ? 0xf2u : 0xf3u);
    x64_rex(b, int64, xmm, 0, gpr, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x2au);
    x64_modrm_reg(b, xmm, gpr);
}

static inline void x64_cvttfp2si(X64Buf *b, int int64, int fp64, unsigned gpr, unsigned xmm) {
    x64_u8(b, fp64 ? 0xf2u : 0xf3u);
    x64_rex(b, int64, gpr, 0, xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x2cu);
    x64_modrm_reg(b, gpr, xmm);
}

// ---- 128-bit SSE2 Vector Operations ---------------------------------------------------------

static inline void x64_movdqu_load_disp(X64Buf *b, unsigned xmm, unsigned base, int32_t disp) {
    x64_u8(b, 0xf3u);
    x64_rex(b, 0, xmm, 0, base, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x6fu);
    x64_modrm_disp(b, xmm, base, disp);
}

static inline void x64_movdqu_store_disp(X64Buf *b, unsigned base, int32_t disp, unsigned xmm) {
    x64_u8(b, 0xf3u);
    x64_rex(b, 0, xmm, 0, base, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x7fu);
    x64_modrm_disp(b, xmm, base, disp);
}

static inline void x64_sse_pbin(X64Buf *b, uint8_t op, unsigned dst_xmm, unsigned src_xmm) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, op);
    x64_modrm_reg(b, dst_xmm, src_xmm);
}

static inline void x64_pshufd(X64Buf *b, unsigned dst_xmm, unsigned src_xmm, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x70u);
    x64_modrm_reg(b, dst_xmm, src_xmm);
    x64_u8(b, imm8);
}

static inline void x64_pmovmskb(X64Buf *b, unsigned dst_gpr, unsigned src_xmm) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_gpr, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xd7u);
    x64_modrm_reg(b, dst_gpr, src_xmm);
}

static inline void x64_movdqa_rr(X64Buf *b, unsigned dst_xmm, unsigned src_xmm) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x6fu);
    x64_modrm_reg(b, dst_xmm, src_xmm);
}

static inline void x64_sse_0f38(X64Buf *b, uint8_t op, unsigned dst_xmm, unsigned src_xmm) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x38u); x64_u8(b, op);
    x64_modrm_reg(b, dst_xmm, src_xmm);
}

static inline void x64_pshufb(X64Buf *b, unsigned dst_xmm, unsigned src_xmm) {
    x64_sse_0f38(b, 0x00u, dst_xmm, src_xmm);
}

static inline void x64_pslldq(X64Buf *b, unsigned xmm, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, 0, 0, xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x73u);
    x64_modrm_reg(b, 7, xmm);
    x64_u8(b, imm8);
}

static inline void x64_psrldq(X64Buf *b, unsigned xmm, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, 0, 0, xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x73u);
    x64_modrm_reg(b, 3, xmm);
    x64_u8(b, imm8);
}

static inline void x64_pclmulqdq(X64Buf *b, unsigned dst_xmm, unsigned src_xmm, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x3au); x64_u8(b, 0x44u);
    x64_modrm_reg(b, dst_xmm, src_xmm);
    x64_u8(b, imm8);
}

// PALIGNR (SSSE3): dst = bytes imm8.. of the 32-byte dst:src (src in the low half).
static inline void x64_palignr(X64Buf *b, unsigned dst_xmm, unsigned src_xmm, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x3au); x64_u8(b, 0x0fu);
    x64_modrm_reg(b, dst_xmm, src_xmm);
    x64_u8(b, imm8);
}

// SHUFPS: dst = {dst[imm 1:0], dst[imm 3:2], src[imm 5:4], src[imm 7:6]} (32-bit lanes, low first).
static inline void x64_shufps(X64Buf *b, unsigned dst_xmm, unsigned src_xmm, uint8_t imm8) {
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xc6u);
    x64_modrm_reg(b, dst_xmm, src_xmm);
    x64_u8(b, imm8);
}

// PADDD: four 32-bit lane sums.
static inline void x64_paddd(X64Buf *b, unsigned dst_xmm, unsigned src_xmm) { x64_sse_pbin(b, 0xfeu, dst_xmm, src_xmm); }

// SHA extensions (no prefix, 0F 38 op): SHA256RNDS2 0xCB (XMM0 the implicit third operand),
// SHA256MSG1 0xCC, SHA256MSG2 0xCD.
static inline void x64_sha_0f38(X64Buf *b, uint8_t op, unsigned dst_xmm, unsigned src_xmm) {
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x38u); x64_u8(b, op);
    x64_modrm_reg(b, dst_xmm, src_xmm);
}

// ---- Packed SSE2 floating point (pd 0: four binary32, pd 1: two binary64) --------------------

static inline void x64_sse_packed(X64Buf *b, int pd, uint8_t op, unsigned dst_xmm, unsigned src_xmm) {
    if (pd) x64_u8(b, 0x66u);
    x64_rex(b, 0, dst_xmm, 0, src_xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, op);
    x64_modrm_reg(b, dst_xmm, src_xmm);
}
// ADDPx 58, MULPx 59, SUBPx 5C, DIVPx 5E
static inline void x64_addp(X64Buf *b, int pd, unsigned d, unsigned s) { x64_sse_packed(b, pd, 0x58u, d, s); }
static inline void x64_mulp(X64Buf *b, int pd, unsigned d, unsigned s) { x64_sse_packed(b, pd, 0x59u, d, s); }
static inline void x64_subp(X64Buf *b, int pd, unsigned d, unsigned s) { x64_sse_packed(b, pd, 0x5cu, d, s); }
static inline void x64_divp(X64Buf *b, int pd, unsigned d, unsigned s) { x64_sse_packed(b, pd, 0x5eu, d, s); }
// MINPx 5D, MAXPx 5F: d = d < s ? d : s (d > s ? d : s); s when they are equal or either is a NaN.
static inline void x64_minp(X64Buf *b, int pd, unsigned d, unsigned s) { x64_sse_packed(b, pd, 0x5du, d, s); }
static inline void x64_maxp(X64Buf *b, int pd, unsigned d, unsigned s) { x64_sse_packed(b, pd, 0x5fu, d, s); }
// CMPPx: each lane of d = d <pred> s (0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD) as a mask.
static inline void x64_cmpp(X64Buf *b, int pd, unsigned d, unsigned s, uint8_t pred) {
    x64_sse_packed(b, pd, 0xc2u, d, s);
    x64_u8(b, pred);
}
// MOVMSKPx: the lanes' sign bits into a general register.
static inline void x64_movmskp(X64Buf *b, int pd, unsigned dst_gpr, unsigned src_xmm) {
    x64_sse_packed(b, pd, 0x50u, dst_gpr, src_xmm);
}
// CVTDQ2PS (four i32 to binary32, MXCSR rounding) and CVTTPS2DQ (toward zero).
static inline void x64_cvtdq2ps(X64Buf *b, unsigned d, unsigned s) { x64_sse_packed(b, 0, 0x5bu, d, s); }
static inline void x64_cvttps2dq(X64Buf *b, unsigned d, unsigned s) {
    x64_u8(b, 0xf3u);
    x64_rex(b, 0, d, 0, s, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x5bu);
    x64_modrm_reg(b, d, s);
}
// MOVSD xmm, xmm (sd) or MOVSS xmm, xmm: d's low 8 (4) bytes become s's, the rest of d stays.
static inline void x64_movs_rr(X64Buf *b, int sd, unsigned d, unsigned s) {
    x64_u8(b, sd ? 0xf2u : 0xf3u);
    x64_rex(b, 0, d, 0, s, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x10u);
    x64_modrm_reg(b, d, s);
}
// MOVQ xmm, xmm: the low 8 bytes, the high 8 zeroed.
static inline void x64_movq_rr(X64Buf *b, unsigned d, unsigned s) {
    x64_u8(b, 0xf3u);
    x64_rex(b, 0, d, 0, s, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x7eu);
    x64_modrm_reg(b, d, s);
}
// PSLLD/PSRLD (q 0) or PSLLQ/PSRLQ (q 1) by an immediate: left (ext 6) or logical right (ext 2).
static inline void x64_pshift_imm(X64Buf *b, int q, unsigned ext, unsigned xmm, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, 0, 0, xmm, 0);
    x64_u8(b, 0x0fu); x64_u8(b, q ? 0x73u : 0x72u);
    x64_modrm_reg(b, ext, xmm);
    x64_u8(b, imm8);
}

static inline void x64_vex128_0f38(X64Buf *b, int w, uint8_t op, unsigned dst_xmm, unsigned src1_xmm, unsigned src2_xmm) {
    uint8_t r_inv = (uint8_t)((~(dst_xmm >> 3)) & 1u);
    uint8_t b_inv = (uint8_t)((~(src2_xmm >> 3)) & 1u);
    uint8_t v_inv = (uint8_t)((~src1_xmm) & 15u);
    x64_u8(b, 0xc4u);
    x64_u8(b, (uint8_t)((r_inv << 7) | (1u << 6) | (b_inv << 5) | 0x02u));
    x64_u8(b, (uint8_t)(((w != 0) << 7) | (v_inv << 3) | 0x01u));
    x64_u8(b, op);
    x64_modrm_reg(b, dst_xmm, src2_xmm);
}

// VFMADD231Px (kind 0: d = a * b + d), VFMSUB231Px (1: a * b - d), VFNMADD231Px (2: -(a * b) + d),
// VFNMSUB231Px (3: -(a * b) - d), rounded once; VEX.128 (FMA), pd: binary64 lanes.
static inline void x64_vfma231p(X64Buf *b, int pd, unsigned kind, unsigned d, unsigned a, unsigned s) {
    x64_vex128_0f38(b, pd, (uint8_t)(0xb8u + 2u * (kind & 3u)), d, a, s);
}

// The same of lane 0 alone (VFMADD231Sx and the rest; the other lanes of d are kept), is64: binary64.
static inline void x64_vfma231s(X64Buf *b, int is64, unsigned kind, unsigned d, unsigned a, unsigned s) {
    x64_vex128_0f38(b, is64, (uint8_t)(0xb9u + 2u * (kind & 3u)), d, a, s);
}

// MOVSS/MOVSD xmm, [base + disp]: lane 0 loaded, the other lanes zeroed.
static inline void x64_movs_load_disp(X64Buf *b, int is64, unsigned xmm, unsigned base, int32_t disp) {
    x64_u8(b, is64 ? 0xf2u : 0xf3u);
    x64_rex(b, 0, xmm, 0, base, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x10u);
    x64_modrm_disp(b, xmm, base, disp);
}

// LDMXCSR (store 0) and STMXCSR (store 1) [base + disp].
static inline void x64_mxcsr_disp(X64Buf *b, int store, unsigned base, int32_t disp) {
    x64_rex(b, 0, 0, 0, base, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0xaeu);
    x64_modrm_disp(b, store ? 3u : 2u, base, disp);
}

// ROUNDSS/ROUNDSD (SSE4.1): lane 0 of d = lane 0 of s rounded to an integral value, the other lanes
// of d kept. imm8: 0 to nearest (ties to even), 1 down, 2 up, 3 toward zero; + 8 raises no inexact
// in MXCSR.
static inline void x64_rounds(X64Buf *b, int is64, unsigned d, unsigned s, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, d, 0, s, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x3au); x64_u8(b, is64 ? 0x0bu : 0x0au);
    x64_modrm_reg(b, d, s);
    x64_u8(b, imm8);
}

// ROUNDPS/ROUNDPD (SSE4.1): packed lanes of d = lanes of s rounded to integral values.
static inline void x64_roundp(X64Buf *b, int is64, unsigned d, unsigned s, uint8_t imm8) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, d, 0, s, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x3au); x64_u8(b, is64 ? 0x09u : 0x08u);
    x64_modrm_reg(b, d, s);
    x64_u8(b, imm8);
}

// VCVTPH2PS (F16C): convert 4 half-precision floats in low 64 bits of s to 4 single-precision floats in d.
static inline void x64_vcvtph2ps(X64Buf *b, unsigned d, unsigned s) {
    x64_u8(b, 0xc4u);
    x64_u8(b, (uint8_t)(((d < 8u) << 7) | 0x40u | ((s < 8u) << 5) | 0x02u));
    x64_u8(b, 0x79u);
    x64_u8(b, 0x13u);
    x64_modrm_reg(b, d, s);
}

// VCVTPS2PH (F16C): convert 4 single-precision floats in s to 4 half-precision floats in low 64 bits of d (high 64 zeroed).
static inline void x64_vcvtps2ph(X64Buf *b, unsigned d, unsigned s, uint8_t imm8) {
    x64_u8(b, 0xc4u);
    x64_u8(b, (uint8_t)(((s < 8u) << 7) | 0x40u | ((d < 8u) << 5) | 0x03u));
    x64_u8(b, 0x79u);
    x64_u8(b, 0x1du);
    x64_modrm_reg(b, s, d);
    x64_u8(b, imm8);
}

static inline void x64_crc32(X64Buf *b, unsigned size_log2, unsigned dst_gpr, unsigned src_gpr) {
    if (size_log2 == 1u) x64_u8(b, 0x66u);
    x64_u8(b, 0xf2u);
    x64_rex(b, size_log2 == 3u, dst_gpr, 0, src_gpr, size_log2 == 0u && src_gpr >= 4u);
    x64_u8(b, 0x0fu); x64_u8(b, 0x38u);
    x64_u8(b, size_log2 == 0u ? 0xf0u : 0xf1u);
    x64_modrm_reg(b, dst_gpr, src_gpr);
}

#endif

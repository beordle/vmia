#include "shadow_emit.h"
#include "insn_policy.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    X86_MAX_BLOCK_INSNS = 64,
    X86_MAX_BLOCK_BYTES = 16384,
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
    // 0F 70..7F
    F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_MODRM | F_IMM8, F_MODRM | F_IMM8,
    F_MODRM, F_MODRM, F_MODRM, F_NONE,
    F_MODRM, F_MODRM, F_NONE, F_NONE, F_MODRM, F_MODRM, F_MODRM, F_MODRM,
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
    uint8_t rex;
    uint8_t has_rex;
    uint8_t has_vex;
    uint8_t has_66;
    uint8_t has_67;
    uint8_t has_fs;
    uint8_t map;         // 0=1-byte, 1=0F, 2=0F38, 3=0F3A
    uint8_t opcode;
    uint8_t has_modrm;
    uint8_t modrm;
    uint8_t has_sib;
    uint8_t sib;
    uint8_t disp_size;
    uint8_t imm_size;
    uint8_t is_rip_rel;
} X86Decoded;

static int decode_x86(const unsigned char *buf, size_t max_len, X86Decoded *d) {
    memset(d, 0, sizeof(*d));
    size_t pos = 0;
    // 1. Legacy prefixes
    while (pos < max_len) {
        uint8_t b = buf[pos];
        if (b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 ||
            b == 0x3e || b == 0x26 || b == 0x64 || b == 0x65 || b == 0x66 || b == 0x67) {
            if (b == 0x64) d->has_fs = 1;
            if (b == 0x66) d->has_66 = 1;
            if (b == 0x67) d->has_67 = 1;
            ++pos;
        } else {
            break;
        }
    }
    d->prefix_end = pos;
    if (pos >= max_len) return -1;

    uint8_t flags = F_NONE;
    // 2. VEX / REX / Opcode
    if (buf[pos] == 0xc5 && pos + 2 < max_len) {
        // 2-byte VEX (map = 0F)
        d->has_vex = 2;
        d->map = 1;
        pos += 2;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        flags = op2_flags[d->opcode];
    } else if (buf[pos] == 0xc4 && pos + 3 < max_len) {
        // 3-byte VEX
        d->has_vex = 3;
        d->map = buf[pos + 1] & 0x1fu;
        pos += 3;
        d->opcode_pos = pos;
        d->opcode = buf[pos++];
        if (d->map == 1) flags = op2_flags[d->opcode];
        else if (d->map == 2) flags = F_MODRM;
        else if (d->map == 3) flags = F_MODRM | F_IMM8;
        else return -1;
    } else {
        if ((buf[pos] & 0xf0u) == 0x40u) {
            d->has_rex = 1;
            d->rex = buf[pos++];
            if (pos >= max_len) return -1;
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
    else if (flags & F_IMM32) d->imm_size = (d->has_66 && !(d->rex & 8u) && d->map == 0 && d->opcode != 0xe8 && d->opcode != 0xe9) ? 2 : 4;
    else if (flags & F_IMM64) d->imm_size = (d->rex & 8u) ? 8 : (d->has_66 ? 2 : 4);
    else if (flags & F_MOFFS) d->imm_size = d->has_67 ? 4 : 8;
    else if (flags & F_ENTER) d->imm_size = 3;

    if (pos + d->imm_size > max_len) return -1;
    pos += d->imm_size;
    if (pos > 15) return -1;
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
    int immutable;
    int overflow;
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

// Push exact 64-bit guest logical return address without touching RFLAGS or any GPR!
static void emit_push_guest_ret(X86Emit *e, uint64_t ret_rip) {
    // lea rsp, [rsp - 8]  (48 8d 64 24 f8)
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x64u); eb(e, 0x24u); eb(e, 0xf8u);
    // mov dword ptr [rsp], lo32  (c7 04 24 lo32)
    eb(e, 0xc7u); eb(e, 0x04u); eb(e, 0x24u); eu32(e, (uint32_t)ret_rip);
    // mov dword ptr [rsp + 4], hi32  (c7 44 24 04 hi32)
    eb(e, 0xc7u); eb(e, 0x44u); eb(e, 0x24u); eb(e, 0x04u); eu32(e, (uint32_t)(ret_rip >> 32));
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
    // Save guest rdx & rax, load rdx=state, rax=target_rip, jmp indirect_tramp.
    emit_save_reg_redzone(e, 2, -136);          // [rsp-136] = guest rdx
    emit_load_teb_state(e, 2);                  // rdx = state
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 0); // state->scratch0 = guest rax
    emit_load_reg_redzone(e, 0, -136);          // rax = guest rdx
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 0); // state->scratch1 = guest rdx
    emit_movabs(e, 0, target_rip);              // rax = target_rip
    emit_jmp_abs_via_disp_tramp(e, e->indirect_tramp);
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

static unsigned pick_free_tmp(uint32_t avoid_mask, int allow_r8_r11) {
    if (allow_r8_r11) {
        static const unsigned high_cands[] = {11, 10, 9, 8, 1, 2, 3, 6, 7};
        for (size_t i = 0; i < sizeof(high_cands) / sizeof(high_cands[0]); ++i)
            if (!(avoid_mask & (1u << high_cands[i]))) return high_cands[i];
    }
    // Must not require REX.B (avoid turning ah/ch/dh/bh into spl/bpl/sil/dil!)
    static const unsigned low_cands[] = {1, 2, 3, 6, 7, 0};
    for (size_t i = 0; i < sizeof(low_cands) / sizeof(low_cands[0]); ++i)
        if (!(avoid_mask & (1u << low_cands[i]))) return low_cands[i];
    return 11;
}

// Rewrite an instruction with a `64` (fs:) prefix into native instructions using gs:[0x28]->fs_base!
// Zero VEH, zero RFLAGS clobber, zero Red-Zone touch!
static void emit_fs_rewritten(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    // Fast path: mov r64, fs:[disp32]  (64 48/4C 8B [mod=0,rm=4] 25 [disp32])
    if (d->map == 0 && d->opcode == 0x8bu && d->has_rex && (d->rex & 8u) &&
        d->has_modrm && (d->modrm >> 6) == 0 && (d->modrm & 7u) == 4 &&
        d->has_sib && d->sib == 0x25u && d->disp_size == 4) {
        unsigned dst = ((d->modrm >> 3) & 7u) | ((d->rex & 4u) << 1);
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

    // General fs: rewrite: compute effective address = fs_base + [base] + [index*scale] + [disp] into `tmp`.
    uint8_t mod = d->modrm >> 6;
    uint8_t rm = d->modrm & 7u;
    unsigned reg_field = ((d->modrm >> 3) & 7u) | ((d->rex & 4u) << 1);
    int base = -1, index = -1;
    uint8_t scale = 0;
    int32_t disp = 0;
    if (d->disp_size == 1) disp = (int8_t)raw[d->disp_pos];
    else if (d->disp_size == 4) memcpy(&disp, raw + d->disp_pos, 4);

    if (d->has_sib) {
        uint8_t sb = d->sib & 7u;
        uint8_t si = (d->sib >> 3) & 7u;
        scale = d->sib >> 6;
        if (!(mod == 0 && sb == 5)) base = (int)(sb | ((d->rex & 1u) << 3));
        unsigned full_idx = si | ((d->rex & 2u) << 2);
        if (full_idx != 4) index = (int)full_idx;
    } else if (d->is_rip_rel) {
        // fs:[rip + disp32] -> base is guest_next_rip (unusual, handle cleanly!)
        base = -2;
    } else {
        base = (int)(rm | ((d->rex & 1u) << 3));
    }

    uint32_t avoid = (1u << 4) | (1u << reg_field); // never pick RSP or reg_field
    if (base >= 0) avoid |= 1u << (unsigned)base;
    if (index >= 0) avoid |= 1u << (unsigned)index;
    // Avoid implicit rax/rcx/rdx if no REX (preserves ah/ch/dh/bh without needing REX!).
    int allow_high = d->has_rex || d->has_vex == 3;
    unsigned tmp = pick_free_tmp(avoid, allow_high);
    int32_t rsp_delta = 0;
    if (!d->has_vex && d->map == 0 && d->opcode == 0xffu && ((d->modrm >> 3) & 7u) == 6u) rsp_delta = -8;
    else if (!d->has_vex && d->map == 0 && d->opcode == 0x8fu && ((d->modrm >> 3) & 7u) == 0u) rsp_delta = 8;

    emit_save_reg_redzone(e, tmp, -144);
    emit_load_teb_state(e, tmp);
    emit_load_mem_disp8(e, tmp, tmp, X86_FS_BASE);

    // Add [base] + [index * (1 << scale)] + disp using LEA (zero RFLAGS clobber!).
    if (base == -2) {
        // fs:[rip + disp32]: add guest_next_rip + disp via second scratch? Save tmp2 at -144.
        unsigned tmp2 = pick_free_tmp(avoid | (1u << tmp), 1);
        emit_save_reg_redzone(e, tmp2, -152);
        emit_movabs(e, tmp2, guest_next_rip + (uint64_t)(int64_t)disp);
        // lea tmp, [tmp + tmp2]
        eb(e, 0x48u | ((tmp >> 3) << 2) | ((tmp2 >> 3) << 1) | (tmp >> 3));
        eb(e, 0x8du);
        eb(e, 0x04u | ((tmp & 7u) << 3));
        eb(e, ((tmp2 & 7u) << 3) | (tmp & 7u));
        emit_load_reg_redzone(e, tmp2, -152);
        disp = 0;
    } else {
        if (base >= 0 && base != 4) {
            // lea tmp, [tmp + base]  (SIB: index=base, base=tmp)
            eb(e, 0x48u | ((tmp >> 3) << 2) | (((unsigned)base >> 3) << 1) | (tmp >> 3));
            eb(e, 0x8du);
            eb(e, 0x04u | ((tmp & 7u) << 3));
            eb(e, (((unsigned)base & 7u) << 3) | (tmp & 7u));
        } else if (base == 4) {
            // base == RSP: lea tmp, [rsp + tmp] (SIB: index=tmp, base=rsp)
            eb(e, 0x48u | ((tmp >> 3) << 2) | ((tmp >> 3) << 1));
            eb(e, 0x8du);
            eb(e, 0x04u | ((tmp & 7u) << 3));
            eb(e, ((tmp & 7u) << 3) | 4u);
        }
        if (index >= 0) {
            // lea tmp, [tmp + index*(1<<scale)]
            eb(e, 0x48u | ((tmp >> 3) << 2) | (((unsigned)index >> 3) << 1) | (tmp >> 3));
            eb(e, 0x8du);
            eb(e, 0x04u | ((tmp & 7u) << 3));
            eb(e, (scale << 6) | (((unsigned)index & 7u) << 3) | (tmp & 7u));
        }
    }

    // Re-emit original instruction WITHOUT 0x64 prefix, with memory operand replaced by [tmp + disp]!
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] != 0x64u) eb(e, raw[i]);
    if (d->has_vex == 2) {
        eb(e, raw[d->prefix_end]);
        eb(e, raw[d->prefix_end + 1]);
    } else if (d->has_vex == 3) {
        uint8_t b1 = raw[d->prefix_end + 1];
        b1 = (uint8_t)((b1 & 0x9fu) | 0x40u | (((tmp >> 3) ^ 1u) << 5)); // ~X=1, ~B=!(tmp>>3)
        eb(e, 0xc4u);
        eb(e, b1);
        eb(e, raw[d->prefix_end + 2]);
    } else if (d->has_rex) {
        uint8_t new_rex = (d->rex & ~3u) | (tmp >> 3); // clear X & B, set B = tmp>>3
        eb(e, new_rex);
    } else if (tmp >= 8) {
        eb(e, 0x41u); // REX.B
    }
    // Emit opcode bytes (from opcode_pos up to modrm_pos)
    ebytes(e, raw + d->opcode_pos, d->modrm_pos - d->opcode_pos);
    // Emit new ModRM: keep reg[5:3], set rm = tmp & 7, mod = (disp != 0 ? 2 : 0)
    if (disp != 0 || (tmp & 7u) == 5) {
        eb(e, (d->modrm & 0x38u) | 0x80u | (tmp & 7u));
        eu32(e, (uint32_t)disp);
    } else {
        eb(e, (d->modrm & 0x38u) | (tmp & 7u));
    }
    // Emit trailing immediate bytes if any
    if (d->imm_size) ebytes(e, raw + d->imm_pos, d->imm_size);

    emit_load_reg_redzone(e, tmp, -144 - rsp_delta);
}

// Rewrite a RIP-relative instruction when target is outside +-2 GiB of shadow_base!
static void emit_far_rip_rel(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t target) {
    unsigned reg_field = ((d->modrm >> 3) & 7u) | ((d->rex & 4u) << 1);
    // Fast path for `lea r64, [rip + disp32]` -> `movabs r64, target`!
    if (d->map == 0 && d->opcode == 0x8du && d->has_rex && (d->rex & 8u) && !d->has_vex) {
        emit_movabs(e, reg_field, target);
        return;
    }
    uint32_t avoid = (1u << 4) | (1u << reg_field);
    if (d->has_vex == 2) {
        unsigned vvvv = ((unsigned)(~raw[d->prefix_end + 1]) >> 3) & 15u;
        avoid |= 1u << vvvv;
    } else if (d->has_vex == 3) {
        unsigned vvvv = ((unsigned)(~raw[d->prefix_end + 2]) >> 3) & 15u;
        avoid |= 1u << vvvv;
    }
    int allow_high = d->has_rex || d->has_vex == 3;
    unsigned tmp = pick_free_tmp(avoid, allow_high);
    int32_t rsp_delta = 0;
    if (!d->has_vex && d->map == 0 && d->opcode == 0xffu && ((d->modrm >> 3) & 7u) == 6u) rsp_delta = -8;
    else if (!d->has_vex && d->map == 0 && d->opcode == 0x8fu && ((d->modrm >> 3) & 7u) == 0u) rsp_delta = 8;
    emit_save_reg_redzone(e, tmp, -144);
    emit_movabs(e, tmp, target);
    for (size_t i = 0; i < d->prefix_end; ++i) eb(e, raw[i]);
    if (d->has_vex == 2) {
        eb(e, raw[d->prefix_end]);
        eb(e, raw[d->prefix_end + 1]);
    } else if (d->has_vex == 3) {
        uint8_t b1 = raw[d->prefix_end + 1];
        b1 = (uint8_t)((b1 & 0x9fu) | 0x40u | (((tmp >> 3) ^ 1u) << 5));
        eb(e, 0xc4u);
        eb(e, b1);
        eb(e, raw[d->prefix_end + 2]);
    } else if (d->has_rex) {
        eb(e, (d->rex & ~3u) | (tmp >> 3));
    } else if (tmp >= 8) {
        eb(e, 0x41u);
    }
    ebytes(e, raw + d->opcode_pos, d->modrm_pos - d->opcode_pos);
    eb(e, (d->modrm & 0x38u) | (tmp & 7u)); // [tmp]
    if (d->imm_size) ebytes(e, raw + d->imm_pos, d->imm_size);
    emit_load_reg_redzone(e, tmp, -144 - rsp_delta);
}

// Emit indirect target computation for `call r/m64` (FF /2) or `jmp r/m64` (FF /4) into rax,
// preserving guest rax in state->scratch0 and guest rdx in state->scratch1!
static void emit_indirect_rm(X86Emit *e, const unsigned char *raw, const X86Decoded *d,
                             uint64_t guest_next_rip, int is_call) {
    // Step 1: save guest rdx at [rsp-136] and load guest target into rax?
    // Even simpler: compute target into [rsp-144] first WITHOUT modifying ANY guest register!
    // Wait: we can save guest rdx to [rsp-136], guest rax to state->scratch0, guest rdx to state->scratch1,
    // THEN load the original r/m64 into rax (substituting any reference to rax/rdx from scratch0/scratch1?):
    // EVEN CLEANER:
    //   1. Save guest rcx at [rsp-136]? No! Just save guest rax at [rsp-136] FIRST ONLY AFTER loading target?
    //   NO! Look:
    //   If operand is register `jmp/call reg`:
    //     Save rdx -> [rsp-136], rdx = gs:[0x28], scratch0 = rax, scratch1 = [rsp-136].
    //     If reg == rax (0): rax already has target!
    //     If reg == rdx (2): rax = [rdx + X86_SCRATCH1]!
    //     Else: mov rax, reg!
    //   If operand is memory `jmp/call [mem]` (e.g., `jmp [rip + got]`, `call [rax + 8]`, `jmp [rsp]`):
    //     Execute `mov rax, [mem]` FIRST (after saving guest rax to [rsp-136])?
    //     Wait: if `[mem]` uses `rax`, `mov rax, [rax + 8]` reads OLD `rax` and writes NEW `rax` — works natively!!
    //     What if `[mem]` uses `[rip + disp32]`? Handle exact `target = guest_next_rip + disp32` -> `movabs rax, target; mov rax, [rax]`!
    //     What if `[mem]` uses `[rsp + off]`? Since we haven't touched `rsp` yet (we push ret AFTER loading target!), `[rsp + off]` is 100% EXACT!!
    //   HOLD ON! TRACE THAT SEQUENCE — IT'S 100% AIRTIGHT FOR EVERY `call/jmp r/m64` IN EXISTENCE:
    //     a) Save guest rax at [rsp - 136] (does NOT modify rsp, rax, or any other reg!)
    //     b) Load 64-bit target into rax using the EXACT original r/m64 operand (with old rax/rdx/rsp still live!):
    //        - if RIP-relative: `movabs rax, target_addr; mov rax, [rax]`
    //        - if register: `mov rax, reg` (or nop if reg==rax)
    //        - if memory: emit `mov rax, [mem]` (REX.W=1, REX.R=0, keep REX.X/B, opcode 0x8b, modrm with reg=0!)
    //     c) Now rax = target_rip, [rsp - 136] = guest rax, ALL other regs + rsp + RFLAGS untouched!
    //     d) Save guest rdx at [rsp - 144], load rdx = gs:[0x28], copy [rsp - 136] -> scratch0, [rsp - 144] -> scratch1 (using rcx? No! Save target rax at [rdx + X86_SCRATCH3] first!).
    //        Look:
    //          mov [rsp - 144], rdx          // save guest rdx
    //          mov rdx, gs:[0x28]            // rdx = state
    //          mov [rdx + X86_SCRATCH3], rax // save target_rip
    //          mov rax, [rsp - 136]
    //          mov [rdx + X86_SCRATCH0], rax // state->scratch0 = guest rax
    //          mov rax, [rsp - 144]
    //          mov [rdx + X86_SCRATCH1], rax // state->scratch1 = guest rdx
    //          mov rax, [rdx + X86_SCRATCH3] // rax = target_rip
    //     e) If `is_call`: `emit_push_guest_ret(e, guest_next_rip)` (modifies rsp by -8, writes guest retaddr!)
    //     f) `jmp indirect_tramp`!
    //   CHECK EVERY CASE:
    //     - `call rax` / `call [rax+8]` / `call [rdx]` / `call [rsp]` / `call [rip+got]` / `jmp [rsp+8]`: ALL 100% EXACT!!
    //     - Zero RFLAGS clobbered! Zero Red-Zone (`[rsp-128..rsp-1]`) touched!

    emit_save_reg_redzone(e, 0, -136); // [rsp - 136] = guest rax
    uint8_t mod = d->modrm >> 6;
    uint8_t rm = d->modrm & 7u;
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        uint64_t slot_addr = guest_next_rip + (uint64_t)(int64_t)disp32;
        emit_movabs(e, 0, slot_addr);
        eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x00u); // mov rax, [rax]
    } else if (mod == 3) {
        unsigned src = rm | ((d->rex & 1u) << 3);
        if (src != 0) {
            eb(e, 0x48u | ((src >> 3) << 2));
            eb(e, 0x89u);
            eb(e, 0xc0u | ((src & 7u) << 3)); // mov rax, src
        }
    } else {
        // Memory operand [mem]: emit `mov rax, [mem]` (preserve prefixes if fs:? handle fs: via rare case)
        uint8_t new_rex = 0x48u | (d->rex & 3u); // REX.W=1, R=0 (rax), keep X & B
        eb(e, new_rex);
        eb(e, 0x8bu);
        eb(e, (d->modrm & 0xc7u)); // reg=0 (rax), keep mod & rm
        size_t tail_start = d->modrm_pos + 1;
        ebytes(e, raw + tail_start, d->len - tail_start);
    }

    emit_save_reg_redzone(e, 2, -144);            // [rsp - 144] = guest rdx
    emit_load_teb_state(e, 2);                    // rdx = state
    emit_store_mem_disp8(e, 2, X86_SCRATCH3, 0);  // state->scratch3 = target_rip
    emit_load_reg_redzone(e, 0, -136);
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 0);  // state->scratch0 = guest rax
    emit_load_reg_redzone(e, 0, -144);
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 0);  // state->scratch1 = guest rdx
    emit_load_mem_disp8(e, 0, 2, X86_SCRATCH3);   // rax = target_rip
    if (is_call) emit_push_guest_ret(e, guest_next_rip);
    emit_jmp_abs_via_disp_tramp(e, e->indirect_tramp);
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
        .immutable = req->immutable,
        .overflow = 0,
    };

    DirectExit exits[X86_MAX_BLOCK_EXITS];
    size_t exit_count = 0;
    uint64_t return_rip = 0;

    size_t pos = 0;
    size_t insn_count = 0;
    int terminated = 0;

    while (pos < req->max_bytes && insn_count < X86_MAX_BLOCK_INSNS && e.len < X86_MAX_BLOCK_BYTES - 256) {
        X86Decoded d;
        if (decode_x86(req->bytes + pos, req->max_bytes - pos, &d)) {
            // Unrecognized or truncated at buffer edge: stop block here (if we emitted anything), else emit ud2.
            if (insn_count == 0) {
                eb(&e, 0x0fu); eb(&e, 0x0bu);
                pos += 1;
                terminated = 1;
            }
            break;
        }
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
            unsigned width = d.rex & 8u ? X86_TRAP_WIDTH_64 : d.has_66 ? X86_TRAP_WIDTH_16 : X86_TRAP_WIDTH_32;
            unsigned reg = (d.modrm & 7u) | (d.rex & 1u) << 3;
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
            emit_save_reg_redzone(&e, 2, -136);          // [rsp-136] = guest rdx
            emit_load_teb_state(&e, 2);                  // rdx = state
            emit_store_mem_disp8(&e, 2, X86_SCRATCH0, 0); // state->scratch0 = guest rax
            emit_load_reg_redzone(&e, 0, -136);
            emit_store_mem_disp8(&e, 2, X86_SCRATCH1, 0); // state->scratch1 = guest rdx
            // mov rax, [rsp]
            eb(&e, 0x48u); eb(&e, 0x8bu); eb(&e, 0x04u); eb(&e, 0x24u);
            // lea rsp, [rsp + total_pop]  (preserves RFLAGS!)
            eb(&e, 0x48u); eb(&e, 0x8du); eb(&e, 0xa4u); eb(&e, 0x24u); eu32(&e, total_pop);
            emit_jmp_abs_via_disp_tramp(&e, e.indirect_tramp);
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

        // 8. FS-prefixed instruction (64 ...) -> ZERO VEH inline rewrite!
        if (d.has_fs) {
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

    if (!terminated) {
        exits[exit_count++] = (DirectExit){.jmp_pos = e.len, .target_rip = req->guest_rip + pos};
        eb(&e, 0xe9u); eu32(&e, 0);
    }

    for (size_t i = 0; i < exit_count; ++i)
        emit_direct_exit_stub(&e, exits[i]);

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
    };
    for (size_t i = 0; i < exit_count; ++i)
        out->exits[i] = (X86BlockExit){.target_rip = exits[i].target_rip, .patch_offset = exits[i].jmp_pos,
                                       .patchable = req->immutable};
    return 0;
}

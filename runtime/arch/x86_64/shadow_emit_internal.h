#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_INTERNAL_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_INTERNAL_H

// Shared by the parts of the x86-64 translator: shadow_emit.c, which translates a block, and the
// modes of translation in files of their own, which emit some of its instructions their way: the
// state of a block's translation as it is emitted, and how bytes go into it.

#include "decode.h"
#include "shadow_emit.h"

#include <stdint.h>
#include <string.h>

enum { X86_MAX_BLOCK_LITERALS = 4 };

typedef struct {
    unsigned char *buf;
    size_t len;
    size_t cap;
    uintptr_t shadow_base;
    uintptr_t indirect_tramp;
    uintptr_t direct_tramp;
    uintptr_t syscall_tramp;
    uintptr_t trap_tramp;
    uintptr_t learn_tramp;
    uintptr_t exit_tramp;
    uintptr_t trap_exit_tramp;
    uintptr_t table_slot;
    uintptr_t shared_cells_slot;
    uintptr_t cell_top;
    size_t cell_count;
    int immutable;
    int ahead_of_time; // X86TranslateRequest.ahead_of_time
    int window;        // X86TranslateRequest.window
    unsigned window_shift; // X86TranslateRequest.window_shift
    int position_independent; // X86TranslateRequest.position_independent
    int32_t window_slot;   // X86TranslateRequest.window_slot (the window's words, shadow_abi.h)
    int frames_on_stack; // X86TranslateRequest.frames_on_stack
    int vendor_amd;      // X86TranslateRequest.vendor_amd
    int overflow;
    // 8-byte constants the block reads RIP-relative, placed after its code: where each disp32 is
    // and the value it addresses, or the earlier literal it addresses too (same_as, else -1).
    struct { size_t disp_pos; uint64_t value; int same_as; } literals[X86_MAX_BLOCK_LITERALS];
    size_t literal_count;
    size_t lookup_offset; // X86TranslateResult.lookup_offset
    // The block's inline target site (emit_inline_compare), whose stub goes with the exits'.
    // narrow: its compare's D is a disp32 (emit_inline_compare), else an 8-byte literal.
    struct { size_t learn_jump, link_jump, hit_stub; int32_t target_disp; int target_literal; int narrow; } inline_site;
    int has_inline_site;
    // X86TranslateRequest.fixups (NULL: none wanted), how many it holds, and the guest offset of
    // the instruction being translated, which emit_fixup records.
    X86FaultFixup *fixups;
    size_t fixup_count;
    uint16_t guest_offset;
    // 32-bit code (X86TranslateRequest.guest_rip has X86_COMPAT_KEY_BIT): guest registers wait in
    // r8 to r11 rather than below RSP (stage_store), which 32-bit code never names.
    int compat;
    // Added to each fixup's rsp_adjust (emit_fixup): where the translation of a 32-bit instruction
    // has moved RSP already when it emits a rewritten access.
    int32_t fixup_rsp_bias;
    // Guest registers enclosing rewrites of the instruction (window.c, x86_window_emit_r15) have set
    // aside while they emit one that addresses memory itself (x86_emit_chunked_operand): each fixup
    // emit_fixup records restores them too, first, from [RSP + disp] as the instruction's
    // translation started (X86_RESTORE_STACK) or from a window word (X86_RESTORE_HOLD).
    struct { uint8_t reg; uint8_t kind; int32_t disp; } held[2];
    int held_count;
} X86Emit;

// Pushes and pops a register an enclosing rewrite holds (X86Emit.held).
static inline void emit_hold(X86Emit *e, unsigned reg, X86RestoreKind kind, int32_t disp) {
    if (e->held_count < 2) {
        e->held[e->held_count].reg = (uint8_t)reg, e->held[e->held_count].kind = (uint8_t)kind;
        e->held[e->held_count].disp = disp;
    }
    ++e->held_count;
}
static inline void emit_unhold(X86Emit *e) { --e->held_count; }

// Records that the host instruction emitted next may fault for the guest instruction being
// translated, with guest RSP at host RSP + rsp_adjust (X86FaultFixup), and returns the record for
// the caller's restores (a scratch one when none are wanted, or no room is left).
static inline X86FaultFixup *emit_fixup(X86Emit *e, int32_t rsp_adjust) {
    static X86FaultFixup ignored;
    if (!e->fixups || e->fixup_count == X86_MAX_BLOCK_FIXUPS) return &ignored;
    X86FaultFixup *f = &e->fixups[e->fixup_count++];
    *f = (X86FaultFixup){.guest_offset = e->guest_offset, .shadow_offset = (uint16_t)e->len,
                         .rsp_adjust = rsp_adjust + e->fixup_rsp_bias};
    for (int i = 0; i < e->held_count && i < 2; ++i)
        f->restore[f->restore_count++] =
            (X86FixupRestore){.reg = e->held[i].reg, .kind = e->held[i].kind,
                              .disp = e->held[i].disp + (e->held[i].kind == X86_RESTORE_STACK ? rsp_adjust : 0)};
    return f;
}

static inline void fixup_restore(X86FaultFixup *f, unsigned reg, X86RestoreKind kind, int32_t disp) {
    if (f->restore_count == X86_FIXUP_RESTORES) return;
    f->restore[f->restore_count++] = (X86FixupRestore){.reg = (uint8_t)reg, .kind = (uint8_t)kind, .disp = disp};
}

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

// mov reg, imm64: touches no flags.
static inline void emit_movabs(X86Emit *e, unsigned reg, uint64_t val) {
    eb(e, (uint8_t)(0x48u | (reg >> 3)));
    eb(e, (uint8_t)(0xb8u | (reg & 7u)));
    eu64(e, val);
}

// ---- What an instruction names --------------------------------------------------------------

// The general register in ModRM's reg field (or the extension of its opcode, for some).
static inline unsigned modrm_reg(const X86Decoded *d) { return ((d->modrm >> 3) & 7u) | ((d->ext & 4u) << 1); }

// The base register of a memory operand, or -1 when it has none (RIP-relative, or a SIB without
// a base).
static inline int mem_base(const X86Decoded *d) {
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
static inline uint32_t named_gprs(const X86Decoded *d) {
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
static inline unsigned pick_free_tmp(uint32_t avoid, int allow_r8_r15) {
    static const unsigned candidates[] = {11, 10, 9, 8, 6, 7, 5, 3, 2, 1, 0};
    size_t i = allow_r8_r15 ? 0 : 4;
    while (avoid & (1u << candidates[i])) ++i;
    return candidates[i];
}

static inline int can_use_r8_r15(const X86Decoded *d) { return d->has_rex || d->has_vex >= 3; }

#endif

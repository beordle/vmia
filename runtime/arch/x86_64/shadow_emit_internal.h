#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_INTERNAL_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_INTERNAL_H

// Shared by the parts of the x86-64 translator: shadow_emit.c, which translates a block, and the
// modes of translation in files of their own, which emit some of its instructions their way: the
// state of a block's translation as it is emitted, and how bytes go into it.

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
    uintptr_t table_slot;
    uintptr_t shared_cells_slot;
    uintptr_t cell_top;
    size_t cell_count;
    int immutable;
    int ahead_of_time; // X86TranslateRequest.ahead_of_time
    int frames_on_stack; // X86TranslateRequest.frames_on_stack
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
} X86Emit;

// Records that the host instruction emitted next may fault for the guest instruction being
// translated, with guest RSP at host RSP + rsp_adjust (X86FaultFixup), and returns the record for
// the caller's restores (a scratch one when none are wanted, or no room is left).
static inline X86FaultFixup *emit_fixup(X86Emit *e, int32_t rsp_adjust) {
    static X86FaultFixup ignored;
    if (!e->fixups || e->fixup_count == X86_MAX_BLOCK_FIXUPS) return &ignored;
    X86FaultFixup *f = &e->fixups[e->fixup_count++];
    *f = (X86FaultFixup){.guest_offset = e->guest_offset, .shadow_offset = (uint16_t)e->len,
                         .rsp_adjust = rsp_adjust + e->fixup_rsp_bias};
    return f;
}

static inline void fixup_restore(X86FaultFixup *f, unsigned reg, int in_stage, int32_t disp) {
    if (f->restore_count == X86_FIXUP_RESTORES) return;
    f->restore[f->restore_count++] = (X86FixupRestore){.reg = (uint8_t)reg, .in_stage = (uint8_t)in_stage, .disp = disp};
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

#endif

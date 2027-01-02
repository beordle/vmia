#include "shadow_emit.h"
#include "decode.h"
#include "insn_isa.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    FN_MAX_STUBS = FN_CODE_WORDS + 1,
    FN_NOP = 0xd503201fu,
    FN_BR_X26 = 0xd61f0340u,
    FN_RET_X26 = 0xd65f0340u,
};

// Every branch within a translation is a B, a BL, or a CBZ, CBNZ, B.cond (±1 MiB) or TBZ, TBNZ
// (±32 KiB) whose target is a few instructions away, but a guest's TBZ or TBNZ to its own page,
// which falls back to an inverted TBZ over a B where its target is further (patch_intra_branches);
// branches to the bank header are B (±128 MiB) from code in the same bank. No branch needs a veneer.
//
// Conditional branches do not end a translation (the x86-64 translator's superblocks): a page is
// translated whole, a conditional branch within it is one in line to its target's translation, and
// one out of it the inverted condition over a B that the engine links to the target's translation
// (emit_cross_stubs), so that either way the guest goes costs one branch in line.
_Static_assert(FN_MAX_TRANSLATION_WORDS * 4 < (1 << 20), "a translation is within CBZ's reach");

typedef struct {
    uint32_t branch_word_idx;
    uint32_t target_guest_word;
    uint32_t orig_insn;
    int kind; // 0=B, 1=B.cond, 2=CBZ/CBNZ, 3=TBZ/TBNZ (two words)
} IntraFixup;

typedef struct {
    uint32_t hot_branch_idx;
    uint64_t target_guest_pc;
} CrossStub;

typedef struct {
    uint32_t cbz_word_idx;
    uint32_t resume_word_idx;
    uint32_t guest_word;
    uint32_t low_insn;
    uint8_t rn;
    uint8_t writeback;
} LowMemStub;

// Where an indirect branch's target is while its lookup runs: a register of the guest's (x16 and
// x17 are in FN_SCRATCH0 and FN_SCRATCH1 once the lookup spilled them) or a slot of the thread
// state (a virtual register, or FN_BRANCH_TARGET).
typedef struct {
    unsigned reg; // when slot is negative; 31: the zero register
    int slot;     // byte offset in AArch64ThreadState (a virtual register's slot), or -1
} TargetSrc;

// What goes out of line, after the page's code, for one guest instruction (emit_site_stubs).
enum { SITE_BL, SITE_BLR, SITE_BR, SITE_RET, SITE_SVC, SITE_TRAP };

typedef struct {
    uint32_t hot_idx;    // the instruction in line that branches to the stub
    uint32_t guest_word;
    uint8_t kind;
    TargetSrc target;    // BLR, BR, RET
    uint64_t pc;
    uint64_t target_pc;  // BL; for a trap, its FN_TRAP_* kind
} SiteStub;

typedef struct {
    uint32_t *out;
    size_t len;
    size_t cap;
    uint32_t word_offsets[FN_CODE_WORDS];
    SiteStub *sites;
    size_t site_count;
    // CBZ and CBNZ of the lookups to the page's one branch to FN_BANK_MISS.
    uint32_t *misses;
    size_t miss_count;
    IntraFixup *intra;
    size_t intra_count;
    CrossStub *cross;
    size_t cross_count;
    LowMemStub *low_mem;
    size_t low_mem_count;
    AArch64LowStubPC *stub_pcs;
    size_t stub_pc_count;
    uint32_t current_guest_word;
    uint64_t guest_page;
    uintptr_t bank_base;
    uintptr_t shadow_base;
    int darwin_syscalls;
    int host_amx;
    unsigned fixed_window_bits, fixed_window_tail_bits;
    int immutable;
    int ahead_of_time; // AArch64TranslateRequest.ahead_of_time
    int window;        // AArch64TranslateRequest.window
    unsigned window_shift;
    int overflow;
    int full; // the code did not fit in `cap` words (part of overflow)
    const GuestCpuModel *cpu;
    const GuestIsaPolicy *isa;
    const uint64_t *breakpoints;
    size_t breakpoint_count;
    int single_step;
    uint64_t single_step_pc;
} EmitCtx;

uint32_t aarch64_encode_b(int64_t delta_words) {
    return 0x14000000u | ((uint32_t)delta_words & 0x03ffffffu);
}

int aarch64_link_direct_exit(uint32_t *branch, uintptr_t at, uintptr_t target) {
    int64_t delta = ((int64_t)target - (int64_t)at) / 4;
    if ((target - at) % 4 || delta < -(INT64_C(1) << 25) || delta >= INT64_C(1) << 25) return -1;
    *branch = aarch64_encode_b(delta);
    return 0;
}

static void emit_bank_stub(uint32_t *out, unsigned save_reg, unsigned scratch_off, uintptr_t target) {
    out[0] = 0xf9000000u | ((scratch_off / 8) << 10) | (28u << 5) | save_reg;
    out[1] = 0x58000060u | save_reg; // ldr x<save_reg>, [pc, #12]
    out[2] = 0xd61f0000u | (save_reg << 5);
    out[3] = FN_NOP;
    memcpy(out + 4, &target, sizeof(target));
}

int aarch64_build_bank_header(void *header_buf, size_t header_bytes) {
    if (header_bytes < FN_BANK_HEADER_SIZE) return -1;
    memset(header_buf, 0, header_bytes);
    uint32_t *words = header_buf;
    emit_bank_stub(words + FN_BANK_SYSCALL / 4, 16, FN_SCRATCH0, (uintptr_t)aarch64_shadow_syscall_trampoline);
    emit_bank_stub(words + FN_BANK_TRAP / 4, 16, FN_SCRATCH0, (uintptr_t)aarch64_shadow_trap_trampoline);
    // x16 holds the site's entry word: the stub branches through x17, guest x17 saved.
    emit_bank_stub(words + FN_BANK_LEARN / 4, 17, FN_SCRATCH1, (uintptr_t)aarch64_shadow_learn_trampoline);
    size_t dispatch_bytes = (size_t)(aarch64_shadow_bank_indirect_end - aarch64_shadow_bank_indirect);
    const uintptr_t miss_targets[] = {
        (uintptr_t)aarch64_shadow_dispatch_indirect,
        (uintptr_t)aarch64_shadow_direct_trampoline,
    };
    // The entries into the copied code, and the branch to each from its fixed place.
    const struct {
        const unsigned char *code;
        size_t at;
    } entries[] = {
        {aarch64_shadow_bank_direct, FN_BANK_DIRECT},
        {aarch64_shadow_bank_hit, FN_BANK_HIT},
        {aarch64_shadow_bank_miss, FN_BANK_MISS},
        {aarch64_shadow_bank_fast_ret, FN_BANK_FAST_RET},
    };
    if (dispatch_bytes > header_bytes - FN_BANK_INDIRECT || dispatch_bytes < sizeof(miss_targets)) return -1;
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        size_t offset = (size_t)(entries[i].code - aarch64_shadow_bank_indirect);
        if (offset >= dispatch_bytes - sizeof(miss_targets) || (offset & 3)) return -1;
        words[entries[i].at / 4] = aarch64_encode_b((int64_t)(FN_BANK_INDIRECT + offset - entries[i].at) / 4);
    }
    unsigned char *dispatch = (unsigned char *)header_buf + FN_BANK_INDIRECT;
    memcpy(dispatch, aarch64_shadow_bank_indirect, dispatch_bytes);
    memcpy(dispatch + dispatch_bytes - sizeof(miss_targets), miss_targets, sizeof(miss_targets));
    return 0;
}

static inline void emit(EmitCtx *c, uint32_t insn) {
    if (c->len < c->cap) c->out[c->len++] = insn;
    else c->overflow = c->full = 1;
}

static inline int vreg_slot(unsigned reg) {
    switch (reg) {
    case 18: return 0;
    case 26: return 1;
    case 27: return 2;
    case 28: return 3;
    default: return -1;
    }
}

// A B to the bank header, which a bank keeps within B's ±128 MiB of all its code; a translation
// placed out of reach fails (overflow) rather than branch elsewhere.
static void emit_branch_to_bank(EmitCtx *c, size_t bank_offset) {
    uintptr_t cur = c->shadow_base + c->len * 4;
    uintptr_t dst = c->bank_base + bank_offset;
    int64_t delta = ((int64_t)dst - (int64_t)cur) / 4;
    if (delta < -(INT64_C(1) << 25) || delta >= INT64_C(1) << 25) c->overflow = 1;
    emit(c, aarch64_encode_b(delta));
}

static void emit_mov_imm64(EmitCtx *c, unsigned reg, uint64_t val) {
    uint32_t first = (uint32_t)(val & 0xffffu);
    emit(c, 0xd2800000u | (first << 5) | reg);
    for (unsigned shift = 1; shift < 4; ++shift) {
        uint32_t part = (uint32_t)((val >> (shift * 16)) & 0xffffu);
        if (part) emit(c, 0xf2800000u | (shift << 21) | (part << 5) | reg);
    }
}

static inline uint32_t ldr_x28(unsigned reg, unsigned byte_off) {
    return 0xf9400000u | ((byte_off / 8) << 10) | (28u << 5) | reg;
}

static inline uint32_t str_x28(unsigned reg, unsigned byte_off) {
    return 0xf9000000u | ((byte_off / 8) << 10) | (28u << 5) | reg;
}

static inline uint32_t mov_reg64(unsigned dst, unsigned src) {
    return 0xaa0003e0u | (src << 16) | dst;
}
static inline uint32_t add_reg64(unsigned dst, unsigned rn, unsigned rm) {
    return 0x8b000000u | (rm << 16) | (rn << 5) | dst;
}

// The counting build (shadow_emit.h, AARCH64_SHADOW_COUNTERS): adds one to the thread's count of
// `kind` through `reg`, which the code around does not need. Flag-free. Nothing otherwise.
enum { COUNT_WORDS = AARCH64_SHADOW_COUNTERS ? 3 : 0 };

static void emit_count(EmitCtx *c, unsigned reg, AArch64CountKind kind) {
    if (!AARCH64_SHADOW_COUNTERS) return;
    emit(c, ldr_x28(reg, FN_COUNTS + 8 * kind));
    emit(c, 0x91000400u | reg << 5 | reg); // add reg, reg, #1
    emit(c, str_x28(reg, FN_COUNTS + 8 * kind));
}

// ADR x16, word `at` of the translation.
static uint32_t adr_x16(const EmitCtx *c, size_t at) {
    uint32_t imm = (uint32_t)(((int64_t)at - (int64_t)c->len) * 4) & 0x1fffffu;
    return 0x10000000u | (imm & 3u) << 29 | (imm >> 2) << 5 | 16u;
}

static int64_t sign_ext(uint64_t val, unsigned bits) { return aarch64_sign_extend(val, bits); }

typedef struct {
    unsigned vreg;
    unsigned slot;
    unsigned temp;
    unsigned access;
    uint8_t no_spill;
} VregMap;

typedef struct {
    VregMap maps[4];
    unsigned count;
    uint32_t used_mask;
} VregWrap;

static int prepare_vreg_wrap_with(const RegPlan *plan, VregWrap *wrap, uint32_t free_scratch_mask) {
    enum { VREG_MASK = (1u << 18) | (1u << 26) | (1u << 27) | (1u << 28) };
    wrap->count = 0;
    wrap->used_mask = 0;
    for (unsigned i = 0; i < plan->count; ++i)
        wrap->used_mask |= 1u << plan->fields[i].reg;
    if (!(wrap->used_mask & VREG_MASK)) return 0;
    uint32_t scratch_used = 0;
    for (unsigned i = 0; i < plan->count; ++i) {
        int slot = vreg_slot(plan->fields[i].reg);
        if (slot < 0) continue;
        unsigned j;
        for (j = 0; j < wrap->count; ++j) {
            if (wrap->maps[j].vreg == plan->fields[i].reg) {
                wrap->maps[j].access |= plan->fields[i].access;
                break;
            }
        }
        if (j == wrap->count) {
            unsigned temp = 0;
            uint8_t no_spill = 0;
            // Prefer dedicated host scratch registers (x26, and x27 when unwindowed) to avoid
            // spilling and restoring guest x9..x15 to [x28, #FN_SCRATCH0..].
            for (unsigned k = 0; k < 2; ++k) {
                unsigned cand = 26u + k;
                if ((free_scratch_mask & (1u << cand)) && !(scratch_used & (1u << cand))) {
                    temp = cand;
                    scratch_used |= 1u << cand;
                    no_spill = 1;
                    break;
                }
            }
            if (!temp) {
                for (unsigned cand = 9; cand <= 15; ++cand) {
                    if (!(wrap->used_mask & (1u << cand))) {
                        temp = cand;
                        wrap->used_mask |= 1u << cand;
                        break;
                    }
                }
            }
            if (!temp) return -1;
            wrap->maps[wrap->count++] = (VregMap){
                .vreg = plan->fields[i].reg, .slot = (unsigned)slot,
                .temp = temp, .access = plan->fields[i].access,
                .no_spill = no_spill,
            };
        }
    }
    return (int)wrap->count;
}

static int prepare_vreg_wrap(const RegPlan *plan, VregWrap *wrap) {
    return prepare_vreg_wrap_with(plan, wrap, 0);
}

static uint32_t rewrite_vregs(uint32_t insn, const RegPlan *plan, const VregWrap *wrap) {
    for (unsigned i = 0; i < plan->count; ++i) {
        for (unsigned j = 0; j < wrap->count; ++j) {
            if (plan->fields[i].reg == wrap->maps[j].vreg) {
                insn = (insn & ~(31u << plan->fields[i].shift)) | (wrap->maps[j].temp << plan->fields[i].shift);
                break;
            }
        }
    }
    return insn;
}

static void emit_vreg_prologue(EmitCtx *c, const VregWrap *wrap) {
    for (unsigned i = 0; i < wrap->count; ++i) {
        if (!wrap->maps[i].no_spill)
            emit(c, str_x28(wrap->maps[i].temp, FN_SCRATCH0 + i * 8));
        if (wrap->maps[i].access & RU_READ)
            emit(c, ldr_x28(wrap->maps[i].temp, wrap->maps[i].slot * 8));
    }
}

static void emit_vreg_epilogue(EmitCtx *c, const VregWrap *wrap) {
    for (unsigned i = 0; i < wrap->count; ++i) {
        if (wrap->maps[i].access & RU_WRITE)
            emit(c, str_x28(wrap->maps[i].temp, wrap->maps[i].slot * 8));
        if (!wrap->maps[i].no_spill)
            emit(c, ldr_x28(wrap->maps[i].temp, FN_SCRATCH0 + i * 8));
    }
}

static void emit_wrapped_plain(EmitCtx *c, uint32_t insn, const RegPlan *plan) {
    VregWrap wrap;
    uint32_t free_scratch = (1u << 26) | ((!c->window && !c->fixed_window_bits) ? (1u << 27) : 0u);
    int n = prepare_vreg_wrap_with(plan, &wrap, free_scratch);
    if (n <= 0) {
        emit(c, insn);
        return;
    }
    emit_vreg_prologue(c, &wrap);
    emit(c, rewrite_vregs(insn, plan, &wrap));
    emit_vreg_epilogue(c, &wrap);
}

// Produce zero if address is in the redirected window, without changing NZCV.
// Ignore the AArch64 TBI top byte [63:56] via UBFX (imms=55) so tagged pointers
// into the low window (e.g. Objective-C/xzone_malloc pointers with bit 63 set)
// still take the fixed_bias redirect.
static void emit_window_test(EmitCtx *c, unsigned result, unsigned address) {
    unsigned shift = c->fixed_window_bits;
    unsigned tail = c->fixed_window_tail_bits;
    if (tail) {
        emit(c, 0xd340dc00u | (tail << 16) | (address << 5) | result); // ubfx bits [55:tail]
        emit(c, 0x91000400u | (result << 5) | result); // add #1 to exclude the top chunk
        address = result;
        shift -= tail;
    }
    emit(c, 0xd340dc00u | (shift << 16) | (address << 5) | result); // ubfx bits [55:shift]
}

static int64_t emit_window_base(EmitCtx *c, unsigned base, int64_t disp);

#ifdef __APPLE__
static void emit_amx_mem(EmitCtx *c, uint32_t insn, const RegPlan *plan) {
    VregWrap wrap;
    int n = prepare_vreg_wrap(plan, &wrap);
    uint32_t rw = n > 0 ? rewrite_vregs(insn, plan, &wrap) : insn;
    unsigned eff_rt = rw & 31u;
    if (n > 0) emit_vreg_prologue(c, &wrap);
    if (c->window != AARCH64_WINDOW_NONE) {
        // Apple AMX LDX/LDY/STX/STY/LDZ/STZ/LDZI/STZI carry control flags in bits [63:56]
        // and the guest virtual address in bits [55:0]. emit_window_base() translates bits
        // [55:0] via TBI-aware chunk/linear delta addition, preserving bits [63:56].
        emit_window_base(c, eff_rt, 0);
        emit(c, (rw & ~31u) | 26u);
    } else if (c->fixed_window_bits) {
        uint32_t low_insn = (rw & ~31u) | 26u;
        emit_window_test(c, 26, eff_rt);
        uint32_t cbz_idx = (uint32_t)c->len;
        emit(c, FN_NOP); // Patched to `cbz x26, Llow_stub`
        emit(c, rw);     // High-address fast path
        uint32_t resume_idx = (uint32_t)c->len;
        c->low_mem[c->low_mem_count++] = (LowMemStub){
            .cbz_word_idx = cbz_idx, .resume_word_idx = resume_idx,
            .guest_word = c->current_guest_word, .low_insn = low_insn,
            .rn = (uint8_t)eff_rt, .writeback = 0,
        };
    } else {
        emit(c, rw);
    }
    if (n > 0) emit_vreg_epilogue(c, &wrap);
}
#endif

static void emit_mem_redirect(EmitCtx *c, uint32_t insn, unsigned rn, int writeback) {
    if (!c->fixed_window_bits) {
        emit(c, insn);
        return;
    }
    uint32_t low_insn = (insn & ~(31u << 5)) | (26u << 5);
    // The memory base value 31 denotes SP. LSR's register 31 denotes ZR.
    if (rn == 31) emit(c, 0x910003fau); // mov x26, sp
    emit_window_test(c, 26, rn == 31 ? 26u : rn);
    uint32_t cbz_idx = (uint32_t)c->len;
    emit(c, FN_NOP); // Patched to `cbz x26, Llow_stub`
    emit(c, insn);   // High-address fast path (straight-line)
    uint32_t resume_idx = (uint32_t)c->len;
    c->low_mem[c->low_mem_count++] = (LowMemStub){
        .cbz_word_idx = cbz_idx, .resume_word_idx = resume_idx,
        .guest_word = c->current_guest_word, .low_insn = low_insn,
        .rn = (uint8_t)rn, .writeback = (uint8_t)writeback,
    };
}

static void emit_wrapped_mem(EmitCtx *c, uint32_t insn, const RegPlan *plan, unsigned orig_rn, int writeback) {
    VregWrap wrap;
    uint32_t free_scratch = (!c->window && !c->fixed_window_bits) ? ((1u << 26) | (1u << 27)) : 0u;
    int n = prepare_vreg_wrap_with(plan, &wrap, free_scratch);
    if (n <= 0) {
        emit_mem_redirect(c, insn, orig_rn, writeback);
        return;
    }
    uint32_t rw = rewrite_vregs(insn, plan, &wrap);
    unsigned eff_rn = orig_rn;
    for (unsigned i = 0; i < wrap.count; ++i)
        if (wrap.maps[i].vreg == orig_rn) eff_rn = wrap.maps[i].temp;
    emit_vreg_prologue(c, &wrap);
    emit_mem_redirect(c, rw, eff_rn, writeback);
    emit_vreg_epilogue(c, &wrap);
}

// Translate the effective guest address in x26 into a host address in x26,
// unified across chunked/linear GuestWindow and legacy fixed_window_bits modes.
static void emit_effective_address_redirect(EmitCtx *c, uint32_t avoid) {
    unsigned tmp = 9;
    while ((avoid & (1u << tmp)) || tmp == 26 || tmp == 27 || tmp == 28) ++tmp;
    emit(c, str_x28(tmp, FN_SCRATCH3));
    if (c->window != AARCH64_WINDOW_NONE) {
        emit(c, mov_reg64(tmp, 26));
        (void)emit_window_base(c, tmp, 0);
    } else {
        emit_window_test(c, tmp, 26);
        emit(c, 0xb5000040u | tmp); // cbnz past the bias
        emit(c, 0x8b1b035au);      // add x26, x26, x27
    }
    emit(c, ldr_x28(tmp, FN_SCRATCH3));
}

static void emit_reg_offset_mem(EmitCtx *c, uint32_t insn, const RegPlan *plan) {
    if (!c->fixed_window_bits) {
        emit_wrapped_plain(c, insn, plan);
        return;
    }
    VregWrap wrap;
    int n = prepare_vreg_wrap(plan, &wrap);
    uint32_t rw = n > 0 ? rewrite_vregs(insn, plan, &wrap) : insn;
    unsigned rn = (rw >> 5) & 31u;
    unsigned rm = (rw >> 16) & 31u;
    unsigned rt = rw & 31u;
    unsigned size = rw >> 30;
    unsigned vec = (rw >> 26) & 1u;
    unsigned opc = (rw >> 22) & 3u;
    unsigned option = (rw >> 13) & 7u;
    unsigned s_bit = (rw >> 12) & 1u;
    unsigned scale = vec && (opc & 2u) ? 4u : size;
    unsigned shift = s_bit ? scale : 0u;

    uint32_t avoid = (n > 0 ? wrap.used_mask : 0u) | (1u << rn) | (1u << rm) | (vec ? 0u : (1u << rt));
    if (n > 0) emit_vreg_prologue(c, &wrap);
    emit(c, 0x8b200000u | (rm << 16) | (option << 13) | (shift << 10) | (rn << 5) | 26u);
    emit_effective_address_redirect(c, avoid);
    uint32_t uimm0 = (rw & 0xc4c0001fu) | 0x39000000u | (26u << 5);
    emit(c, uimm0);
    if (n > 0) emit_vreg_epilogue(c, &wrap);
}

static void plan_add(RegPlan *p, unsigned shift, unsigned reg, unsigned access) {
    if (reg == 31 || !access) return;
    p->fields[p->count++] = (RegField){shift, reg, access};
}

static _Atomic int g_host_has_pauth = 1;

void aarch64_shadow_set_host_pauth(int supported) {
    atomic_store_explicit(&g_host_has_pauth, supported ? 1 : 0, memory_order_relaxed);
}

static inline int host_has_pauth(void) {
    return atomic_load_explicit(&g_host_has_pauth, memory_order_relaxed);
}

// Portable ARMv8.0 software PAC strip (for CPUs without FEAT_PAuth, e.g. Raspberry Pi / Graviton2):
// - Instruction pointers (AUTIA/AUTIB/XPACI/RETAA/BLRAA): UBFX Xr, Xr, #0, #48 clears bits [63:48].
// - Data pointers (AUTDA/AUTDB/XPACD/LDRAA/LDRAB): AND Xr, Xr, #0xff00ffffffffffff strips bits
//   [55:48] while preserving the ARM64 TBI top byte [63:56] used by libobjc/Swift/libmalloc tags.
static inline uint32_t strip_pac_insn(unsigned reg) {
    return 0xd340bc00u | ((reg & 31u) << 5) | (reg & 31u);
}

// Whether this translation signs and authenticates with the CPU's keys. Away from Apple's hosts a
// Darwin guest never does: its shared cache is rebased with unsigned pointers there, which the
// hardware would refuse.
static int hardware_pauth(const EmitCtx *c) {
#if !defined(__APPLE__)
    if (c->darwin_syscalls) return 0;
#else
    (void)c;
#endif
    return host_has_pauth();
}

static inline uint32_t strip_pac_data(unsigned reg) {
    return 0x9248dc00u | ((reg & 31u) << 5) | (reg & 31u);
}

static void emit_authenticated_load(EmitCtx *c, uint32_t insn, unsigned rn, unsigned rt) {
    // When writeback overlaps the destination, ARM permits suppressing writeback.
    int writeback = (insn & 0x800u) && rn != rt;
    int hw_pauth = hardware_pauth(c);
    RegPlan plan = {0};
    plan_add(&plan, 5, rn, writeback ? RU_RW : RU_READ);
    plan_add(&plan, 0, rt, RU_WRITE);
    if (hw_pauth && ((!c->fixed_window_bits && c->window == AARCH64_WINDOW_NONE) || rn == 31)) {
        emit_wrapped_plain(c, insn, &plan);
        return;
    }
    VregWrap wrap;
    prepare_vreg_wrap(&plan, &wrap);
    uint32_t rewritten = rewrite_vregs(insn, &plan, &wrap);
    rn = (rewritten >> 5) & 31u;
    rt = rewritten & 31u;
    // Authentication and writeback use the guest address. Only the memory access uses host translation.
    emit_vreg_prologue(c, &wrap);
    if (hw_pauth) {
        if (rn == 31) emit(c, 0x910003fau); // mov x26, sp
        else emit(c, mov_reg64(26, rn));
        emit(c, 0xdac13bfau | ((insn >> 13) & 0x400u)); // AUTDZA/AUTDZB x26
    } else if (rn == 31) {
        emit(c, 0x910003fau); // mov x26, sp
        emit(c, strip_pac_data(26));
    } else {
        emit(c, 0x9248dc00u | ((rn & 31u) << 5) | 26u); // and x26, x<rn>, #0xff00ffffffffffff
    }
    unsigned immediate = ((insn >> 13) & 0x200u) | ((insn >> 12) & 0x1ffu);
    int64_t offset = sign_ext(immediate, 10) * 8;
    int fold_offset = !writeback && !c->fixed_window_bits && c->window == AARCH64_WINDOW_NONE &&
                      offset > 0 && offset <= 32760 && (offset & 7) == 0;
    if (!fold_offset) {
        if (offset == -4096) emit(c, 0xd140075au); // sub x26, x26, #1, lsl #12
        else if (offset < 0) emit(c, 0xd100035au | ((uint32_t)-offset << 10));
        else if (offset) emit(c, 0x9100035au | ((uint32_t)offset << 10));
    }
    if (writeback) emit(c, str_x28(26, FN_SCRATCH2));
    if (c->fixed_window_bits || c->window != AARCH64_WINDOW_NONE) {
        emit_effective_address_redirect(c, wrap.used_mask | (1u << rn) | (1u << rt));
    }
    emit(c, 0xf9400340u | (fold_offset ? ((uint32_t)(offset / 8) << 10) : 0u) | rt); // ldr Xt, [x26, #off]
    if (writeback) {
        if (rn == 31) {
            emit(c, ldr_x28(26, FN_SCRATCH2));
            emit(c, 0x9100035fu); // mov sp, x26
        } else {
            emit(c, ldr_x28(rn, FN_SCRATCH2));
        }
    }
    emit_vreg_epilogue(c, &wrap);
}

static void patch(EmitCtx *c, size_t at, uint32_t insn) {
    if (at < c->len) c->out[at] = insn;
}

static void emit_cross_branch_stub_ref(EmitCtx *c, uint64_t target_guest_pc) {
    c->cross[c->cross_count++] = (CrossStub){
        .hot_branch_idx = (uint32_t)c->len,
        .target_guest_pc = target_guest_pc,
    };
    emit(c, FN_NOP);
}

// ---- Indirect branches, calls and returns ------------------------------------------------------
//
// Everything but a branch in line goes out of line, after the page's code, in a stub of the guest
// instruction's own (emit_site_stubs): calls, returns and indirect branches, and the ways out to
// the engine, a system call (SVC #0: the next pc in x26, to FN_BANK_SYSCALL) and a trap (its kind
// in FN_TRAP_ARG, its pc in x26, to FN_BANK_TRAP); so that the page's hot code holds no exit's
// sequence.
//
// (shadow_abi.h has the registers.) A guest BL is a host `bl` to a stub of its own, after the page's
// code, which sets x30 to the guest's return address and branches to the target; a BLR the same,
// the stub then looking the target up and ending in a `br` of its own. The host return address
// that `bl` leaves in the predictor's return stack is the instruction after it, the start of the
// translation of the guest instruction after the call, where every way back to the guest's return
// address lands: the lookup of a guest RET ends in a host `ret` to it. A BR's stub ends in a `br`.
// Each branch so has its own entry in the host's branch predictor, and returns go through its
// return stack.
//
// The lookup (emit_lookup), with the target in x26 and x16 and x17 kept in FN_SCRATCH0 and
// FN_SCRATCH1:
//
//      stp  x16, x17, [x28, #FN_SCRATCH0]
//      ldr  x16, [x28, #FN_TABLE_BASE]
//      ubfx x17, x26, #FN_CODE_SHIFT, #FN_TABLE_BITS
//      ldr  x16, [x16, x17, lsl #3]        // the region's page, or NULL
//      cbz  x16, miss
//      ldr  x17, [x16, #FN_PAGE_GUEST]
//      eor  x17, x17, x26
//      and  x17, x17, #~(FN_CODE_SIZE - 4) // another region, or a misaligned target
//      cbnz x17, miss
//      ldr  x17, [x16, #FN_PAGE_LOOKUP_GEN]
//      ldr  x26, [x28, #FN_SEEN_GEN]
//      sub  x26, x26, x17
//      tbnz x26, #63, rare                 // a page newer than the thread has seen, or not compact
//      mov  x26, <target>
//      ubfx x17, x26, #6, #4               // the target's group of 16 words in the compact map
//      ldrh w17, [x16, x17, lsl #1]
//      ubfx x26, x26, #2, #8               // and its word
//      add  x26, x16, x26
//      ldrb w26, [x26, #FN_OFFSET_DELTA_START]
//      add  w17, w17, w26
//      ldr  x16, [x16, #FN_PAGE_SHADOW]
//      add  x26, x16, x17, lsl #2
//      ldp  x16, x17, [x28, #FN_SCRATCH0]
//      br   x26                            // ret x26 for a RET
//  rare:
//      mov  x26, <target>
//      b    FN_BANK_HIT
//
// The page is read through the address the table holds: its fields are ordered after that load by
// the address dependency, so that a page published with a release store is seen whole, as the
// engine's own ldar reads it. The thread's code must be ordered as well: seen_gen is the newest
// page the thread has synchronised with (an `isb`), which FN_BANK_HIT does for a newer one. The
// table is only a cache of the engine's pages: `miss` (one per page) goes to FN_BANK_MISS, the
// engine's lookup.

static uint32_t ubfx64(unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
    return 0xd3400000u | lsb << 16 | (lsb + width - 1) << 10 | rn << 5 | rd;
}

// The N, immr and imms fields of a 64-bit logical immediate: the `ones` bits from bit `start` up,
// rotating past bit 63.
static uint32_t logical_imm64(unsigned start, unsigned ones) {
    return 1u << 22 | ((64 - start) & 63) << 16 | (ones - 1) << 10;
}

static void emit_target(EmitCtx *c, TargetSrc target, int spilled) {
    if (target.slot >= 0) emit(c, ldr_x28(26, (unsigned)target.slot));
    else if (spilled && (target.reg == 16 || target.reg == 17)) emit(c, ldr_x28(26, FN_SCRATCH0 + (target.reg - 16) * 8));
    else emit(c, mov_reg64(26, target.reg));
}

static void emit_lookup_miss(EmitCtx *c, uint32_t insn) {
    c->misses[c->miss_count++] = (uint32_t)c->len;
    emit(c, insn);
}

// The target is in x26, and in `target` too. `found`: the count of a hit in line, the one of the
// rare case next to it.
static void emit_lookup(EmitCtx *c, TargetSrc target, uint32_t final, AArch64CountKind found) {
#if !AARCH64_SHADOW_COUNTERS
    // For RET misses (cold path after the 256-deep return stack), route to the bank header's
    // shared FN_BANK_FAST_RET to save ~100 bytes per RET stub without causing BTB aliasing on
    // hot polymorphic BR/BLR sites (which keep their own inline `br x26`).
    if (final == FN_RET_X26) {
        (void)target;
        (void)found;
        emit_branch_to_bank(c, FN_BANK_FAST_RET);
        return;
    }
#endif
    const unsigned s0 = FN_SCRATCH0 / 8;
    emit(c, 0xa9000000u | s0 << 15 | 17u << 10 | 28u << 5 | 16u);           // stp x16, x17, [x28, #S0]
    emit(c, ldr_x28(16, FN_TABLE_BASE));
    emit(c, ubfx64(17, 26, FN_CODE_SHIFT, FN_TABLE_BITS));
    emit(c, 0xf8607800u | 17u << 16 | 16u << 5 | 16u);                       // ldr x16, [x16, x17, lsl #3]
    emit_lookup_miss(c, 0xb4000000u | 16u);                                  // cbz x16
    emit(c, 0xf9400000u | (FN_PAGE_GUEST / 8) << 10 | 16u << 5 | 17u);       // ldr x17, [x16, #GUEST]
    emit(c, 0xca000000u | 26u << 16 | 17u << 5 | 17u);                       // eor x17, x17, x26
    // Mask to bits [63:FN_CODE_SHIFT] and [1:0]: misalignment misses with a tag mismatch.
    emit(c, 0x92000000u | logical_imm64(FN_CODE_SHIFT, 66 - FN_CODE_SHIFT) | 17u << 5 | 17u);
    emit_lookup_miss(c, 0xb5000000u | 17u);                                  // cbnz x17
    emit(c, 0xf9400000u | (FN_PAGE_LOOKUP_GEN / 8) << 10 | 16u << 5 | 17u);  // ldr x17, [x16, #LOOKUP_GEN]
    int keep_x26 = (!c->window && !c->fixed_window_bits);
    unsigned gen_reg = keep_x26 ? 27u : 26u;
    emit(c, ldr_x28(gen_reg, FN_SEEN_GEN));
    emit(c, 0xcb000000u | 17u << 16 | gen_reg << 5 | gen_reg);               // sub gen_reg, gen_reg, x17
    size_t rare = c->len;
    emit(c, FN_NOP);
    if (!keep_x26) emit_target(c, target, 1);
    emit(c, ubfx64(17, 26, 2 + FN_OFFSET_GROUP_SHIFT, FN_CODE_SHIFT - 2 - FN_OFFSET_GROUP_SHIFT));
    emit(c, 0x78607800u | 17u << 16 | 16u << 5 | 17u);                       // ldrh w17, [x16, x17, lsl #1]
    emit(c, ubfx64(26, 26, 2, FN_CODE_SHIFT - 2));
    emit(c, 0x8b000000u | 26u << 16 | 16u << 5 | 26u);                       // add x26, x16, x26
    emit(c, 0x39400000u | FN_OFFSET_DELTA_START << 10 | 26u << 5 | 26u);     // ldrb w26, [x26, #DELTA]
    emit(c, 0x0b000000u | 26u << 16 | 17u << 5 | 17u);                       // add w17, w17, w26
    emit(c, 0xf9400000u | (FN_PAGE_SHADOW / 8) << 10 | 16u << 5 | 16u);      // ldr x16, [x16, #SHADOW]
    emit(c, 0x8b000000u | 17u << 16 | 2u << 10 | 16u << 5 | 26u);            // add x26, x16, x17, lsl #2
    emit_count(c, 17, found);
    emit(c, 0xa9400000u | s0 << 15 | 17u << 10 | 28u << 5 | 16u);           // ldp x16, x17, [x28, #S0]
    emit(c, final);
    // tbnz gen_reg, #63, here
    patch(c, rare, 0xb7f80000u | (((uint32_t)(c->len - rare) & 0x3fffu) << 5) | gen_reg);
    emit_count(c, 17, (AArch64CountKind)(found + 1)); // FN_BANK_HIT reads x16 and x26, not x17
    if (!keep_x26) emit_target(c, target, 1);
    emit_branch_to_bank(c, FN_BANK_HIT);
}

// ---- The return stack ---------------------------------------------------------------------------
//
// (shadow_abi.h, FN_RET_STACK.) A call's stub, x30 the host's return address from its `bl`, pushes
// the pair and sets x30 to the guest's return address:
//
//      ldr  x26, [x28, #FN_RET_TOP]
//      add  x26, x26, #16
//      and  x26, x26, #FN_RET_MASK          // a ring: the oldest entry goes
//      str  x26, [x28, #FN_RET_TOP]
//      add  x26, x28, x26
//      str  x30, [x26, #FN_RET_STACK + 8]
//      mov  x30, <guest return address>
//      str  x30, [x26, #FN_RET_STACK]
//
// A RET xN's stub, before its lookup, returns through the newest entry when it is for xN, which it
// pops; otherwise it marks it dead, so that every older entry is out of reach too (no return pops a
// dead entry), and looks xN up:
//
//      ldr  x26, [x28, #FN_RET_TOP]
//      add  x26, x28, x26
//      ldr  x26, [x26, #FN_RET_STACK]
//      eor  x26, x26, xN
//      orr  x26, x26, xN, lsl #63           // an odd xN, like a dead entry, matches nothing
//      cbnz x26, miss
//      ldr  x26, [x28, #FN_RET_TOP]
//      sub  x26, x26, #16
//      and  x26, x26, #FN_RET_MASK
//      str  x26, [x28, #FN_RET_TOP]
//      add  x26, x26, #16
//      and  x26, x26, #FN_RET_MASK
//      add  x26, x28, x26
//      ldr  x26, [x26, #FN_RET_STACK + 8]
//      ret  x26
//  miss:
//      ldr  x26, [x28, #FN_RET_TOP]
//      add  x26, x28, x26
//      add  x26, x26, #FN_RET_STACK
//      add  x26, x26, #1
//      stur x26, [x26, #-1]                 // odd: dead
//      <the lookup of xN>
//
// Every entry is a guest address and the host address of its translation, which stays right until
// the engine drops that translation, and with it every thread's entries (drop_return_stacks in
// engine/shadow/aarch64.c); so whatever the guest does with its stack and x30 a return either
// finds its own translation or looks it up. A RET through a virtual register (x18, x26..x28) or
// xzr only looks up.

static uint32_t ret_ring_and(void) {
    return 0x92000000u | logical_imm64(4, __builtin_ctz(FN_RET_SLOTS)) | 26u << 5 | 26u; // and x26, x26, #FN_RET_MASK
}

static uint32_t x26_from_x26(uint32_t op, unsigned offset) {
    return op | (offset / 8) << 10 | 26u << 5 | 26u;
}

static void emit_ret_push(EmitCtx *c, uint64_t guest_return) {
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0x91000000u | 16u << 10 | 26u << 5 | 26u); // add x26, x26, #16
    emit(c, ret_ring_and());
    emit(c, str_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u); // add x26, x28, x26
    emit(c, (x26_from_x26(0xf9000000u, FN_RET_STACK + 8) & ~31u) | 30u); // str x30, [x26, #STACK + 8]
    emit_mov_imm64(c, 30, guest_return);
    emit(c, (x26_from_x26(0xf9000000u, FN_RET_STACK) & ~31u) | 30u); // str x30, [x26, #STACK]
}

static void emit_ret_pop(EmitCtx *c, unsigned reg) {
    if (!c->window && !c->fixed_window_bits) {
        // Unwindowed hosts do not use x27 as fixed_bias: hold the return-stack entry pointer in
        // x27 so host_ret loads in parallel with the match check, avoiding the redundant reload
        // and add/and/add sequence on every RET.
        _Static_assert(FN_RET_STACK + 1 <= 4095, "FN_RET_STACK + 1 must fit in ADD imm12");
        emit(c, ldr_x28(27, FN_RET_TOP));
        emit(c, 0x8b000000u | 27u << 16 | 28u << 5 | 27u);                       // add  x27, x28, x27
        emit(c, 0xf9400000u | (FN_RET_STACK / 8) << 10 | 27u << 5 | 26u);        // ldr  x26, [x27, #STACK]
        emit(c, 0xca000000u | reg << 16 | 26u << 5 | 26u);                       // eor  x26, x26, xN
        emit(c, 0xaa000000u | reg << 16 | 63u << 10 | 26u << 5 | 26u);           // orr  x26, x26, xN, lsl #63
        size_t check = c->len;
        emit(c, FN_NOP);
        emit_count(c, 26, AARCH64_COUNT_RET_STACK);
        emit(c, 0xf9400000u | ((FN_RET_STACK + 8) / 8) << 10 | 27u << 5 | 26u);  // ldr  x26, [x27, #STACK + 8]
        emit(c, 0xcb000000u | 28u << 16 | 27u << 5 | 27u);                       // sub  x27, x27, x28
        emit(c, 0xd1000000u | 16u << 10 | 27u << 5 | 27u);                       // sub  x27, x27, #16
        emit(c, 0x92000000u | logical_imm64(4, __builtin_ctz(FN_RET_SLOTS)) | 27u << 5 | 27u); // and x27, x27, #MASK
        emit(c, str_x28(27, FN_RET_TOP));
        emit(c, FN_RET_X26);
        patch(c, check, 0xb5000000u | ((uint32_t)(c->len - check) & 0x7ffffu) << 5 | 26u); // cbnz x26, miss
        emit(c, 0x91000000u | (FN_RET_STACK + 1) << 10 | 27u << 5 | 27u);        // add  x27, x27, #STACK + 1
        emit(c, 0xf81ff000u | 27u << 5 | 27u);                                   // stur x27, [x27, #-1]
        return;
    }
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u);                 // add x26, x28, x26
    emit(c, x26_from_x26(0xf9400000u, FN_RET_STACK));                 // ldr x26, [x26, #STACK]
    emit(c, 0xca000000u | reg << 16 | 26u << 5 | 26u);                 // eor x26, x26, xN
    emit(c, 0xaa000000u | reg << 16 | 63u << 10 | 26u << 5 | 26u);     // orr x26, x26, xN, lsl #63
    size_t check = c->len;
    emit(c, FN_NOP);
    emit_count(c, 26, AARCH64_COUNT_RET_STACK);
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0xd1000000u | 16u << 10 | 26u << 5 | 26u);                 // sub x26, x26, #16
    emit(c, ret_ring_and());
    emit(c, str_x28(26, FN_RET_TOP));
    emit(c, 0x91000000u | 16u << 10 | 26u << 5 | 26u);                 // add x26, x26, #16
    emit(c, ret_ring_and());
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u);                 // add x26, x28, x26
    emit(c, x26_from_x26(0xf9400000u, FN_RET_STACK + 8));             // ldr x26, [x26, #STACK + 8]
    emit(c, FN_RET_X26);
    patch(c, check, 0xb5000000u | ((uint32_t)(c->len - check) & 0x7ffffu) << 5 | 26u); // cbnz x26, miss
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u);                 // add x26, x28, x26
    emit(c, 0x91000000u | FN_RET_STACK << 10 | 26u << 5 | 26u);        // add x26, x26, #STACK
    emit(c, 0x91000400u | 26u << 5 | 26u);                             // add x26, x26, #1
    emit(c, 0xf81ff000u | 26u << 5 | 26u);                             // stur x26, [x26, #-1]
}

// Return stack pop when the guest return address is held in [x28, #slot] (e.g. FN_BRANCH_TARGET
// after authenticating RETAA/RETAB on arm64e). Preserves guest x16, x30, and NZCV.
static void emit_ret_pop_slot(EmitCtx *c, unsigned slot) {
    emit(c, str_x28(16, FN_SCRATCH0));
    emit(c, ldr_x28(16, slot));
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u);                 // add x26, x28, x26
    emit(c, x26_from_x26(0xf9400000u, FN_RET_STACK));                  // ldr x26, [x26, #STACK]
    emit(c, 0xca000000u | 16u << 16 | 26u << 5 | 26u);                 // eor x26, x26, x16
    emit(c, 0xaa000000u | 16u << 16 | 63u << 10 | 26u << 5 | 26u);     // orr x26, x26, x16, lsl #63
    size_t check = c->len;
    emit(c, FN_NOP);
    emit_count(c, 26, AARCH64_COUNT_RET_STACK);
    emit(c, ldr_x28(16, FN_RET_TOP));
    emit(c, 0xd1000000u | 16u << 10 | 16u << 5 | 26u);                 // sub x26, x16, #16
    emit(c, ret_ring_and());
    emit(c, str_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 16u << 16 | 28u << 5 | 26u);                 // add x26, x28, x16
    emit(c, x26_from_x26(0xf9400000u, FN_RET_STACK + 8));              // ldr x26, [x26, #STACK + 8]
    emit(c, ldr_x28(16, FN_SCRATCH0));
    emit(c, FN_RET_X26);
    patch(c, check, 0xb5000000u | ((uint32_t)(c->len - check) & 0x7ffffu) << 5 | 26u); // cbnz x26, miss
    emit(c, ldr_x28(16, FN_SCRATCH0));
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u);                 // add x26, x28, x26
    emit(c, 0x91000000u | FN_RET_STACK << 10 | 26u << 5 | 26u);        // add x26, x26, #STACK
    emit(c, 0x91000400u | 26u << 5 | 26u);                             // add x26, x26, #1
    emit(c, 0xf81ff000u | 26u << 5 | 26u);                             // stur x26, [x26, #-1]
}

// ---- Inline target sites ------------------------------------------------------------------------
//
// (../inline_site.h has the policy, refactor/perf-shadow.md steps 9 and 14 the measurements behind it.) A
// BR or BLR xN of a page the guest cannot write, xN one of the guest's own registers, compares its
// target with the first one it took before its lookup: where it matches, a direct B, which the
// engine links to that target's translation as it links a direct branch out of the page, takes the
// thread there without the lookup's chain of dependent loads. One target compared with a literal
// of the site's own (an 8-byte PC-relative load, an EOR and a CBNZ, flag-free) is MAMBO's adaptive
// inline (AIBI) on ARM; a chain of compares mispredicts more. The site's stub, after a BLR's push
// on the return stack:
//
//  entry:  b    compare                 // a NOP once the compare is skipped
//          mov  x26, xN
//          <the lookup of xN>           // emit_lookup, its own `br x26`
//  compare:
//          ldr  x26, first
//          eor  x26, x26, xN
//          cbnz x26, learn
//  link:   b    hit                     // linked: b <the first target's translation>
//  hit:    mov  x26, xN                 // FN_BANK_DIRECT links `link`, as a direct branch's
//          str  x16, [x28, #FN_SCRATCH0]
//          adr  x16, link
//          b    FN_BANK_DIRECT
//  learn:  mov  x26, xN                 // FN_BANK_LEARN: aarch64_inline_site_learn
//          str  x16, [x28, #FN_SCRATCH0]
//          adr  x16, entry
//          b    FN_BANK_LEARN
//  first:  .quad AARCH64_INLINE_UNLEARNED  // 8-byte aligned
//  misses: .word 0
//
// The engine writes `first` once, with two 4-byte stores, and only then links `link`. A thread
// may see any mix of them, and of the halves of `first` (an instruction fetch is not ordered with
// the load): every value `first` can show but the learned target is odd or above the user address
// space, an address no BR runs at. Undoing the link (the target's translation goes) points `link`
// back to `hit`, from where the engine links it again; `first` stays. Skipping makes `entry` a NOP,
// so that the lookup follows it straight: a skipped site costs a NOP more than a lookup alone. A
// thread past `entry` meanwhile compares still and goes to `learn`, where the engine finds the site
// skipped. Every word the engine rewrites is a B or a NOP while the code may run, or data.
//
// Only BR and BLR: a RET has the return stack. Not through a virtual register (x18, x26..x28) or
// BLR x30's FN_BRANCH_TARGET, which the compare would need a second register for, nor in a page
// the guest can write, whose branches the engine does not link.

static int inline_site_wanted(const EmitCtx *c, const SiteStub *site) {
    if (!c->immutable || c->ahead_of_time || (site->kind != SITE_BR && site->kind != SITE_BLR)) return 0;
    if (site->target.slot < 0) return site->target.reg != 31;
    return c->darwin_syscalls && site->target.slot == FN_BRANCH_TARGET;
}

// The way out of the site to the bank header at `bank_offset`, with x26 = xN and x16 = the word `at`.
static void emit_site_exit(EmitCtx *c, unsigned reg, size_t at, size_t bank_offset) {
    emit(c, mov_reg64(26, reg));
    emit(c, str_x28(16, FN_SCRATCH0));
    emit(c, adr_x16(c, at));
    emit_branch_to_bank(c, bank_offset);
}

enum {
    SITE_LDR_FIRST = 0x58000000u | 26u, // ldr x26, <literal>
    SITE_EOR = 0xca000000u | 26u << 5 | 26u,
    SITE_CBNZ = 0xb5000000u | 26u,
    // From `compare`: the LDR, the EOR, the CBNZ, the counting build's count, then `link`.
    SITE_LINK_WORD = 3 + COUNT_WORDS,
    // Slot-based compare: str x16, ldr x16, ldr x26, eor, cbnz, [count], ldr x16, then `link`.
    SITE_SLOT_LINK_WORD = 6 + COUNT_WORDS,
};

static void emit_inline_site(EmitCtx *c, unsigned reg) {
    TargetSrc target = {.reg = reg, .slot = -1};
    size_t entry = c->len;
    emit(c, FN_NOP); // b compare
    emit(c, mov_reg64(26, reg));
    emit_lookup(c, target, FN_BR_X26, AARCH64_COUNT_JUMP_LOOKUP);
    size_t compare = c->len;
    patch(c, entry, aarch64_encode_b((int64_t)(compare - entry)));
    emit(c, FN_NOP); // ldr x26, first
    emit(c, SITE_EOR | reg << 16);
    emit(c, FN_NOP); // cbnz x26, learn
    emit_count(c, 26, AARCH64_COUNT_JUMP_INLINE);
    size_t link = c->len;
    emit(c, aarch64_encode_b(1));
    emit_site_exit(c, reg, link, FN_BANK_DIRECT);
    patch(c, compare + 2, SITE_CBNZ | ((uint32_t)(c->len - (compare + 2)) & 0x7ffffu) << 5);
    emit_site_exit(c, reg, entry, FN_BANK_LEARN);
    if ((c->shadow_base + c->len * 4) & 7) emit(c, FN_NOP);
    patch(c, compare, SITE_LDR_FIRST | ((uint32_t)(c->len - compare) & 0x7ffffu) << 5);
    emit(c, (uint32_t)AARCH64_INLINE_UNLEARNED);
    emit(c, (uint32_t)(AARCH64_INLINE_UNLEARNED >> 32));
    emit(c, 0); // misses
}

// Inline target site for an indirect branch whose target lives in [x28, #slot] (arm64e BRAA/BLRAA).
static void emit_inline_site_slot(EmitCtx *c, unsigned slot) {
    TargetSrc target = {.reg = 31, .slot = (int)slot};
    size_t entry = c->len;
    emit(c, FN_NOP); // b compare
    emit(c, ldr_x28(26, slot));
    emit_lookup(c, target, FN_BR_X26, AARCH64_COUNT_JUMP_LOOKUP);
    size_t compare = c->len;
    patch(c, entry, aarch64_encode_b((int64_t)(compare - entry)));
    emit(c, str_x28(16, FN_SCRATCH0));
    emit(c, ldr_x28(16, slot));
    emit(c, FN_NOP); // ldr x26, first
    emit(c, SITE_EOR | 16u << 16);
    emit(c, FN_NOP); // cbnz x26, learn
    emit_count(c, 26, AARCH64_COUNT_JUMP_INLINE);
    emit(c, ldr_x28(16, FN_SCRATCH0));
    size_t link = c->len;
    emit(c, aarch64_encode_b(1));
    emit(c, ldr_x28(26, slot));
    emit(c, str_x28(16, FN_SCRATCH0));
    emit(c, adr_x16(c, link));
    emit_branch_to_bank(c, FN_BANK_DIRECT);
    patch(c, compare + 4, SITE_CBNZ | ((uint32_t)(c->len - (compare + 4)) & 0x7ffffu) << 5);
    emit(c, mov_reg64(26, 16)); // x16 holds target; guest x16 already saved in FN_SCRATCH0
    emit(c, adr_x16(c, entry));
    emit_branch_to_bank(c, FN_BANK_LEARN);
    if ((c->shadow_base + c->len * 4) & 7) emit(c, FN_NOP);
    patch(c, compare + 2, SITE_LDR_FIRST | ((uint32_t)(c->len - (compare + 2)) & 0x7ffffu) << 5);
    emit(c, (uint32_t)AARCH64_INLINE_UNLEARNED);
    emit(c, (uint32_t)(AARCH64_INLINE_UNLEARNED >> 32));
    emit(c, 0); // misses
}

int aarch64_inline_site(uintptr_t site, AArch64InlineSite *out) {
    uint32_t *entry = (uint32_t *)site;
    uint32_t b = __atomic_load_n(entry, __ATOMIC_RELAXED);
    if ((b & 0xfc000000u) != 0x14000000u) return 0; // skipped: a NOP
    uint32_t *compare = entry + sign_ext(b & 0x03ffffffu, 26);
    if ((compare[0] & 0xff00001fu) == SITE_LDR_FIRST && (compare[1] & ~(31u << 16)) == SITE_EOR &&
        (compare[2] & 0xff00001fu) == SITE_CBNZ) {
        uint32_t *first = compare + sign_ext((compare[0] >> 5) & 0x7ffffu, 19);
        *out = (AArch64InlineSite){.entry = entry, .first = first, .misses = first + 2, .link = compare + SITE_LINK_WORD};
        return 1;
    }
    if (compare[0] == str_x28(16, FN_SCRATCH0) &&
        (compare[2] & 0xff00001fu) == SITE_LDR_FIRST && compare[3] == (SITE_EOR | 16u << 16) &&
        (compare[4] & 0xff00001fu) == SITE_CBNZ) {
        uint32_t *first = (compare + 2) + sign_ext((compare[2] >> 5) & 0x7ffffu, 19);
        *out = (AArch64InlineSite){.entry = entry, .first = first, .misses = first + 2,
                                   .link = compare + SITE_SLOT_LINK_WORD};
        return 1;
    }
    return 0;
}

AArch64SiteLearn aarch64_inline_site_learn(const AArch64InlineSite *site, uint64_t target, int linkable,
                                           void (*patch_word)(uint32_t *word, uint32_t value)) {
    uint64_t first = (uint64_t)__atomic_load_n(&site->first[1], __ATOMIC_RELAXED) << 32 |
                     __atomic_load_n(&site->first[0], __ATOMIC_RELAXED);
    if (first == AARCH64_INLINE_UNLEARNED && linkable) {
        patch_word(&site->first[0], (uint32_t)target);
        patch_word(&site->first[1], (uint32_t)(target >> 32));
        return AARCH64_SITE_LEARNED;
    }
    if (first == target) return AARCH64_SITE_KEPT;
    uint32_t misses = __atomic_load_n(site->misses, __ATOMIC_RELAXED) + 1;
    if (first != AARCH64_INLINE_UNLEARNED && misses < SHADOW_INLINE_MISSES) {
        patch_word(site->misses, misses);
        return AARCH64_SITE_MISSED;
    }
    patch_word(site->entry, FN_NOP);
    return AARCH64_SITE_SKIPPED;
}

static void add_site(EmitCtx *c, int kind, uint64_t pc, TargetSrc target, uint64_t target_pc) {
    c->sites[c->site_count++] = (SiteStub){
        .hot_idx = (uint32_t)c->len, .guest_word = c->current_guest_word, .kind = (uint8_t)kind,
        .target = target, .pc = pc, .target_pc = target_pc,
    };
    emit(c, FN_NOP); // a branch to the stub (emit_site_stubs)
}

// Apple arm64e uses authenticated branches to guest addresses. Authenticate with the host CPU,
// then give the resulting guest PC to the usual shadow lookup. The signed guest register is
// untouched, including LR on RETAA/RETAB.
static int emit_authenticated_branch(EmitCtx *c, uint32_t insn, uint64_t pc) {
    int ret = (insn & ~0x400u) == 0xd65f0bffu;
    int zero = (insn & 0xffdff81fu) == 0xd61f081fu;
    int reg = (insn & 0xffdff800u) == 0xd71f0800u;
    if (!ret && !zero && !reg) return 0;
    unsigned target = ret ? 30u : (insn >> 5) & 31u;
    unsigned modifier = ret ? 31u : insn & 31u;
    uint32_t key = insn & 0x400u;
    if (target == 31) return 0;
    int target_slot = vreg_slot(target);
    if (hardware_pauth(c)) {
        if (target_slot >= 0) emit(c, ldr_x28(26, (unsigned)target_slot * 8));
        else emit(c, mov_reg64(26, target));
        if (zero) {
            emit(c, 0xdac133fau | key); // AUTIZA/AUTIZB x26
        } else {
            int modifier_slot = vreg_slot(modifier);
            if (modifier_slot >= 0) {
                emit(c, str_x28(16, FN_SCRATCH2));
                emit(c, ldr_x28(16, (unsigned)modifier_slot * 8));
                modifier = 16;
            }
            emit(c, 0xdac1101au | key | (modifier << 5)); // AUTIA/AUTIB x26, Xn|SP
            if (modifier_slot >= 0) emit(c, ldr_x28(16, FN_SCRATCH2));
        }
    } else if (target_slot >= 0) {
        emit(c, ldr_x28(26, (unsigned)target_slot * 8));
        emit(c, strip_pac_insn(26));
    } else {
        emit(c, ubfx64(26, target, 0, 48));
    }
    emit(c, str_x28(26, FN_BRANCH_TARGET));
    int kind = ret ? SITE_RET : ((insn & 0x200000u) ? SITE_BLR : SITE_BR);
    add_site(c, kind, pc, (TargetSrc){.slot = FN_BRANCH_TARGET}, 0);
    return 1;
}

static void emit_trap_insn(EmitCtx *c, uint64_t guest_pc, uint64_t kind) {
    add_site(c, SITE_TRAP, guest_pc, (TargetSrc){.slot = -1}, kind);
}

static void emit_site_stubs(EmitCtx *c) {
    for (size_t i = 0; i < c->site_count; ++i) {
        SiteStub site = c->sites[i];
        size_t at = c->len;
        c->stub_pcs[c->stub_pc_count++] = (AArch64LowStubPC){.start_off = (uint32_t)(at * 4), .guest_word = site.guest_word};
        int call = site.kind == SITE_BL || site.kind == SITE_BLR;
        patch(c, site.hot_idx, (call ? 0x94000000u : 0x14000000u) | (((uint32_t)(at - site.hot_idx)) & 0x03ffffffu));
        if (site.kind == SITE_SVC) {
            emit_mov_imm64(c, 26, site.pc + 4);
            emit_branch_to_bank(c, FN_BANK_SYSCALL);
            continue;
        }
        if (site.kind == SITE_TRAP) {
            emit_mov_imm64(c, 26, site.target_pc);
            emit(c, str_x28(26, FN_TRAP_ARG));
            emit_mov_imm64(c, 26, site.pc);
            emit_branch_to_bank(c, FN_BANK_TRAP);
            continue;
        }
        if (call) emit_ret_push(c, site.pc + 4);
        else if (site.kind == SITE_RET && site.target.slot < 0 && site.target.reg != 31) emit_ret_pop(c, site.target.reg);
        else if (site.kind == SITE_RET && c->darwin_syscalls && site.target.slot == FN_BRANCH_TARGET)
            emit_ret_pop_slot(c, (unsigned)site.target.slot);
        if (site.kind == SITE_BL) {
            // As a B: a direct branch within the page (of a page the guest cannot write), or out.
            if (site.target_pc - c->guest_page < FN_CODE_SIZE && c->immutable) {
                c->intra[c->intra_count++] = (IntraFixup){
                    .branch_word_idx = (uint32_t)c->len,
                    .target_guest_word = (uint32_t)((site.target_pc - c->guest_page) / 4),
                    .orig_insn = 0x14000000u, .kind = 0,
                };
                emit(c, FN_NOP);
            } else {
                emit_cross_branch_stub_ref(c, site.target_pc);
            }
            continue;
        }
        if (inline_site_wanted(c, &site)) {
            if (site.target.slot >= 0) emit_inline_site_slot(c, (unsigned)site.target.slot);
            else emit_inline_site(c, site.target.reg);
            continue;
        }
        emit_target(c, site.target, 0);
        if (site.kind == SITE_RET) emit_lookup(c, site.target, FN_RET_X26, AARCH64_COUNT_RET_LOOKUP);
        else emit_lookup(c, site.target, FN_BR_X26, AARCH64_COUNT_JUMP_LOOKUP);
    }
    if (!c->miss_count) return;
    size_t miss = c->len;
    emit_branch_to_bank(c, FN_BANK_MISS);
    for (size_t i = 0; i < c->miss_count; ++i) {
        size_t at = c->misses[i];
        if (at < c->len) c->out[at] |= ((uint32_t)(miss - at) & 0x7ffffu) << 5;
    }
}

// ---- Cache maintenance ----------------------------------------------------------------------------
//
// The guest is shown a CTR_EL0 with DIC and IDC clear (FN_CTR_EL0), so code it writes is only
// guaranteed to run once it has cleaned the lines to the point of unification (DC CVAU),
// invalidated them in the instruction cache (IC IVAU) and completed both with a DSB. DC CVAU is a
// NOP here (the host's caches are the host's). An IC IVAU only widens, in line and without a flag,
// the range of code the thread has named (FN_SYNC_FLO, FN_SYNC_HI); a DSB or ISB with something
// named goes to the engine (FN_TRAP_SYNC), which drops that code and counts it toward trusting its
// pages (engine/shadow/watch.h, "Trust"), once for a whole loop of IC IVAU. So does the thread's
// next way out of translated code.
//
//      (x26 = Xt)
//      stp  x16, x17, [x28, #FN_SCRATCH0]
//      str  x15, [x28, #FN_SCRATCH2]
//      and  x26, x26, #~(FN_ICACHE_LINE - 1)
//      ldr  x17, [x28, #FN_SYNC_HI]        // hi = max(hi, line + FN_ICACHE_LINE)
//      add  x15, x26, #FN_ICACHE_LINE
//      (max x17, x15)
//      str  x17, [x28, #FN_SYNC_HI]
//      ldr  x17, [x28, #FN_SYNC_FLO]       // flo = max(flo, FN_SYNC_EMPTY - line)
//      orr  x15, xzr, #FN_SYNC_EMPTY
//      sub  x15, x15, x26
//      (max x17, x15)
//      str  x17, [x28, #FN_SYNC_FLO]
//      ldp  x16, x17, [x28, #FN_SCRATCH0]
//      ldr  x15, [x28, #FN_SCRATCH2]
//
// The maximum of two values below 2^63 (guest addresses, and FN_SYNC_EMPTY minus one) without
// flags: m = (x17 - x15) >> 63, arithmetic, is all ones when x17 < x15; x17 ^= (x17 ^ x15) & m.

_Static_assert(FN_ICACHE_LINE == 64, "the AND below clears the low 6 bits");

static void emit_max_x17_x15(EmitCtx *c) {
    emit(c, 0xcb0f0230u); // sub x16, x17, x15
    emit(c, 0x937ffe10u); // asr x16, x16, #63
    emit(c, 0xca1101efu); // eor x15, x15, x17
    emit(c, 0x8a1001efu); // and x15, x15, x16
    emit(c, 0xca0f0231u); // eor x17, x17, x15
}

static void emit_amx(EmitCtx *c, uint32_t insn, uint64_t pc) {
    if (!c->host_amx) {
        emit_trap_insn(c, pc, FN_TRAP_AMX);
        return;
    }
    unsigned op = (insn >> 5) & 31u;
    unsigned rt = insn & 31u;
    // op 17 is AMX_SET (rt=0) / AMX_CLR (rt=1): rt is an immediate, not a GPR.
    if (op == 17) {
        emit(c, insn);
        return;
    }
    // op 0..7 are memory ops (LDX/LDY/STX/STY/LDZ/STZ/LDZI/STZI): bits [55:0] of X[rt] hold
    // the guest address and bits [63:56] hold the AMX register index / load-pair flags.
    if (op <= 7 && (c->window != AARCH64_WINDOW_NONE || c->fixed_window_bits)) {
        if (rt == 31) {
            emit(c, mov_reg64(26, 31));
        } else {
            int slot = vreg_slot(rt);
            if (slot >= 0) emit(c, ldr_x28(26, (unsigned)slot * 8));
            else emit(c, mov_reg64(26, rt));
        }
        emit(c, str_x28(9, FN_SCRATCH2));
        emit(c, 0x92000000u | logical_imm64(56, 8) | (26u << 5) | 9u);   // and x9, x26, #0xff00000000000000
        emit(c, 0x92000000u | logical_imm64(0, 56) | (26u << 5) | 26u);  // and x26, x26, #0x00ffffffffffffff
        emit_effective_address_redirect(c, 1u << 9);
        emit(c, 0x92000000u | logical_imm64(0, 56) | (26u << 5) | 26u);  // and x26, x26, #0x00ffffffffffffff
        emit(c, 0xaa09035au);                                            // orr x26, x26, x9
        emit(c, ldr_x28(9, FN_SCRATCH2));
        emit(c, (insn & ~31u) | 26u);
        return;
    }
    if (rt != 31) {
        int slot = vreg_slot(rt);
        if (slot >= 0) {
            emit(c, ldr_x28(26, (unsigned)slot * 8));
            emit(c, (insn & ~31u) | 26u);
            return;
        }
    }
    emit(c, insn);
}

static void emit_ic_ivau(EmitCtx *c, unsigned rt) {
    int slot = vreg_slot(rt);
    if (slot >= 0) emit(c, ldr_x28(26, (unsigned)slot * 8));
    else if (rt == 31) emit(c, mov_reg64(26, 31));
    else emit(c, mov_reg64(26, rt));
    emit(c, 0xa9000000u | (FN_SCRATCH0 / 8) << 15 | 17u << 10 | 28u << 5 | 16u); // stp x16, x17, [x28, #S0]
    emit(c, str_x28(15, FN_SCRATCH2));
    emit(c, 0x92000000u | logical_imm64(6, 58) | 26u << 5 | 26u); // and x26, x26, #~63
    emit(c, ldr_x28(17, FN_SYNC_HI));
    emit(c, 0x91000000u | (uint32_t)FN_ICACHE_LINE << 10 | 26u << 5 | 15u); // add x15, x26, #line
    emit_max_x17_x15(c);
    emit(c, str_x28(17, FN_SYNC_HI));
    emit(c, ldr_x28(17, FN_SYNC_FLO));
    emit(c, 0xb2000000u | logical_imm64(0, 63) | 31u << 5 | 15u); // orr x15, xzr, #FN_SYNC_EMPTY
    emit(c, 0xcb1a01efu); // sub x15, x15, x26
    emit_max_x17_x15(c);
    emit(c, str_x28(17, FN_SYNC_FLO));
    emit(c, 0xa9400000u | (FN_SCRATCH0 / 8) << 15 | 17u << 10 | 28u << 5 | 16u); // ldp x16, x17, [x28, #S0]
    emit(c, ldr_x28(15, FN_SCRATCH2));
}

// A DSB or ISB: to the engine first when the thread has named code. After an
// ISB, fetch the next guest instruction through the translation table. A writer
// on another thread can evict this unit while the reader is still executing it
// and publish completion without setting the reader's own FN_SYNC_HI.
static void emit_barrier(EmitCtx *c, uint32_t insn, uint64_t pc, int is_isb) {
    emit(c, ldr_x28(26, FN_SYNC_HI));
    emit(c, 0xb4000000u | 2u << 5 | 26u); // cbz x26, the barrier
    emit_trap_insn(c, pc, FN_TRAP_SYNC);
    emit(c, insn);
    if (is_isb) {
        emit_mov_imm64(c, 26, pc + 4);
        emit_branch_to_bank(c, FN_BANK_INDIRECT);
    }
}

// ---- Guest windows (arch/window.h; AArch64TranslateRequest.window) -------------------------------
//
// x27 holds the window's base (FN_FIXED_BIAS, which the trampolines load), 4 GiB aligned. Every
// access of guest memory adds it to the guest address: AARCH64_WINDOW_LINEAR to all 64 bits, as
// the x86-64 translator's window does, AARCH64_WINDOW_LINEAR_4G to the low 32 (`[x27, wN, uxtw]`),
// so that a window of 4 GiB holds every access, whatever the guest's address. With x1 the base:
//
//      ldr  x0, [x1]               ldr  x0, [x27, x1]              ([x27, w1, uxtw])
//      ldr  x0, [x1, #8]           add  x26, x1, #8
//                                  ldr  x0, [x27, x26]
//      ldr  x0, [x1, x2, lsl #3]   add  x26, x1, x2, lsl #3
//                                  ldr  x0, [x27, x26]
//      ldr  x0, [x1, #8]!          add  x26, x1, #8
//                                  ldr  x0, [x27, x26]
//                                  mov  x1, x26
//      ldr  x0, [x1], #8           ldr  x0, [x27, x1]
//                                  add  x1, x1, #8
//      ldp  x0, x2, [x1, #16]      add  x26, x27, x1               (add x26, x1, #16;
//                                  ldp  x0, x2, [x26, #16]          add x26, x27, w26, uxtw;
//                                                                   ldp x0, x2, [x26])
//
// and so on: the other accesses without a register offset form (pairs, exclusives, acquire and
// release, atomics and their LL/SC loops, LDAPUR, SIMD structures, DC ZVA) take their host address
// in x26. A writeback comes after the access, so that an access that faults leaves its base
// register as it was. An LDR literal loads through x27 from its literal's guest address.
//
// SP holds the host address of the guest's stack pointer (arch/window.h): an access based on SP
// goes as it is, and so does arithmetic on SP itself (sub sp, sp, #16). Where the guest reads SP as
// a value (mov x29, sp; cmp sp, x0) it gets SP less x27; where it sets SP from one (mov sp, x0;
// and sp, x0, #~15), SP gets the value plus x27 in one instruction, so that it never holds a guest
// address. A 32-bit read of WSP is the guest's as it is (the base has no low bits); a 32-bit write
// of it, which compilers do not emit, traps (FN_TRAP_UNSUPPORTED), as do the instructions of
// memory tags, SVE and SME, which access memory the translator does not rewrite.
//
// AARCH64_WINDOW_CHUNKED: x27 holds the delta table (arch/window.h), and an access adds the delta
// of its address's chunk. The table index takes up to 32 bits starting at window_shift,
// excluding the top-byte tag. The reverse table below it gives SP's guest address. The guest
// address is computed in x26 only to find the chunk, and the access keeps its own offset
// (examples below use a shift at most 24):
//
//      ldr  x0, [x1]               ubfx x26, x1, #shift, #32
//                                  ldr  x26, [x27, x26, lsl #3]
//                                  ldr  x0, [x1, x26]
//      ldr  x0, [x1, #8]           add  x26, x1, #8
//      ldp  x0, x2, [x1, #16]      ubfx x26, x26, #shift, #32
//                                  ldr  x26, [x27, x26, lsl #3]
//                                  add  x26, x26, x1
//                                  ldr  x0, [x26, #8]
//      mov  x29, sp                mov  x26, sp
//                                  lsr  x26, x26, #shift
//                                  orr  x26, x26, #-2^(47 - shift)  // the reverse table's entry
//                                  ldr  x26, [x27, x26, lsl #3]
//                                  add  x26, sp, x26
//                                  mov  x29, x26
//
// Setting SP from a value, an LDR literal and DC ZVA borrow a register as well (FN_SCRATCH3), the
// LL/SC loop of an atomic one of its own. A 32-bit read of WSP is the guest's through x26 too.
// Whatever looks an address up faults where no chunk holds it, as an access there would: so does
// setting SP to one, or a store-exclusive at one, which would fail without an access otherwise.

static int window_chunked(const EmitCtx *c) { return c->window == AARCH64_WINDOW_CHUNKED; }

// The extend of a window access's register offset: UXTX (LSL) for the whole address, UXTW for the
// low half.
static uint32_t window_extend(const EmitCtx *c) { return c->window == AARCH64_WINDOW_LINEAR_4G ? 2u : 3u; }

// add x26, x27, x<reg> (w<reg>, uxtw): the host address of guest address x<reg>, in a linear
// window. (The shifted register form where it can, which some cores run faster than an extend.)
static uint32_t window_host_x26(const EmitCtx *c, unsigned reg) {
    if (c->window == AARCH64_WINDOW_LINEAR) return 0x8b000000u | reg << 16 | 27u << 5 | 26u;
    return 0x8b204000u | reg << 16 | 27u << 5 | 26u;
}

// The register offset form of a load or store of one register, [x<rn>, x<index>] (`extend` 3) or
// [x<rn>, w<index>, uxtw] (2), of the size, kind and register `insn` has.
static uint32_t reg_offset_form(uint32_t insn, unsigned rn, unsigned index, unsigned extend) {
    return (insn & 0xc4c0001fu) | 0x38200800u | index << 16 | extend << 13 | rn << 5;
}

// The same through a linear window: [x27, x<index>] ([x27, w<index>, uxtw]).
static uint32_t window_reg_offset(const EmitCtx *c, uint32_t insn, unsigned index) {
    return reg_offset_form(insn, 27, index, window_extend(c));
}

// x<dst> = the delta of the chunk of guest address x<reg>, from the table at x27 (chunked).
static void emit_chunk_delta(EmitCtx *c, unsigned dst, unsigned reg) {
    unsigned shift = c->window_shift, width = AARCH64_TBI_ADDRESS_BITS - shift;
    emit(c, ubfx64(dst, reg, shift, width < 32 ? width : 32));
    emit(c, 0xf8607800u | dst << 16 | 27u << 5 | dst); // ldr x<dst>, [x27, x<dst>, lsl #3]
}

// x26 = the guest address of SP, a host address, from the reverse table right below the delta
// table at x27 (chunked).
static void emit_chunk_guest_sp(EmitCtx *c) {
    unsigned entries = GUEST_WINDOW_HOST_BITS - c->window_shift; // log2 of the reverse table's
    emit(c, 0x910003fau);                                         // mov x26, sp
    emit(c, ubfx64(26, 26, c->window_shift, 64 - c->window_shift)); // lsr x26, x26, #shift
    // orr x26, x26, #-2^entries: the entry's index from the delta table, below it
    emit(c, 0xb2000000u | logical_imm64(entries, 64 - entries) | 26u << 5 | 26u);
    emit(c, 0xf8607800u | 26u << 16 | 27u << 5 | 26u);            // ldr x26, [x27, x26, lsl #3]
    emit(c, 0x8b206000u | 26u << 16 | 31u << 5 | 26u);            // add x26, sp, x26
}

// x26 = x<reg> + x<from> (shifted register: x26 is never SP).
static uint32_t add_x26(unsigned reg, unsigned from) { return 0x8b000000u | from << 16 | reg << 5 | 26u; }

// x<rd> = x<rn> + value, |value| < 2^24, flag-free; nothing for rd == rn and 0. Neither is SP.
static void emit_add_imm(EmitCtx *c, unsigned rd, unsigned rn, int64_t value) {
    uint32_t op = value < 0 ? 0xd1000000u : 0x91000000u;
    uint64_t magnitude = value < 0 ? (uint64_t)-value : (uint64_t)value;
    if (magnitude >> 12) {
        emit(c, op | 1u << 22 | (uint32_t)(magnitude >> 12) << 10 | rn << 5 | rd);
        rn = rd;
    }
    if (magnitude & 0xfff || rn != rd) emit(c, op | (uint32_t)(magnitude & 0xfff) << 10 | rn << 5 | rd);
}

// x26 = the host address of an access at guest address x<base> + disp. Returns how much of disp
// the access itself still has to add: all of it in a 64-bit or a chunked window, whose sum is the
// same either way; none in a 4 GiB one, which truncates the whole address.
static int64_t emit_window_base(EmitCtx *c, unsigned base, int64_t disp) {
    if (window_chunked(c)) {
        if (disp) emit_add_imm(c, 26, base, disp);
        emit_chunk_delta(c, 26, disp ? 26 : base);
        emit(c, add_x26(26, base));
        return disp;
    }
    if (c->window == AARCH64_WINDOW_LINEAR || !disp) {
        emit(c, window_host_x26(c, base));
        return disp;
    }
    emit_add_imm(c, 26, base, disp);
    emit(c, window_host_x26(c, 26));
    return 0;
}

// A load or store of one register, `insn` its form with an unsigned or unscaled offset (or one
// whose writeback x26 takes), at guest address x<base> + disp, disp its offset.
static void emit_window_single(EmitCtx *c, uint32_t insn, unsigned base, int64_t disp) {
    if (!disp) {
        if (window_chunked(c)) {
            emit_chunk_delta(c, 26, base);
            emit(c, reg_offset_form(insn, base, 26, 3));
        } else {
            emit(c, window_reg_offset(c, insn, base));
        }
        return;
    }
    if (window_chunked(c)) {
        emit_window_base(c, base, disp);
        emit(c, (insn & ~(31u << 5)) | 26u << 5);
        return;
    }
    emit_add_imm(c, 26, base, disp);
    emit(c, window_reg_offset(c, insn, 26));
}

static unsigned struct_bytes(uint32_t insn) { return aarch64_struct_bytes(insn); }

// A guest instruction that accesses guest memory at [Xn], in a window.
static void emit_window_mem(EmitCtx *c, uint32_t insn, const RegPlan *plan, WindowForm form, uint64_t pc) {
    if (((insn >> 5) & 31u) == 31) { // SP holds the host address already
        emit_wrapped_plain(c, insn, plan);
        return;
    }
    unsigned size = insn >> 30, vec = (insn >> 26) & 1u, opc = (insn >> 22) & 3u;
    unsigned scale = vec && (opc & 2u) ? 4u : size;
    // Encodings that do not exist (in the forms the rewrite uses, the same), which fault as they are.
    if ((form == WINDOW_IMM9 && (insn & 0xc00u) && !vec && size == 3 && opc == 2) || // PRFM, but indexed
        (form == WINDOW_IMM9 && (insn & 0xc00u) == 0x800u && vec) ||                // LDTR of SIMD&FP
        (form == WINDOW_REGISTER && !(insn & 1u << 14)) || (form == WINDOW_PAIR && size == 3) ||
        (form == WINDOW_STRUCT && !struct_bytes(insn))) {
        emit(c, insn);
        return;
    }
    if (form == WINDOW_PAIR && !vec && size == 1 && !(insn & 1u << 22)) { // STGP: memory tags
        emit_trap_insn(c, pc, FN_TRAP_UNSUPPORTED);
        return;
    }
    VregWrap wrap;
    int n = prepare_vreg_wrap(plan, &wrap);
    uint32_t rw = n > 0 ? rewrite_vregs(insn, plan, &wrap) : insn;
    unsigned base = (rw >> 5) & 31u;
    uint32_t at_x26 = (rw & ~(31u << 5)) | 26u << 5;
    if (n > 0) emit_vreg_prologue(c, &wrap);
    switch (form) {
    case WINDOW_UNSIGNED:
        emit_window_single(c, rw, base, (int64_t)((rw >> 10) & 0xfffu) << scale);
        break;
    case WINDOW_IMM9: {
        int64_t imm = sign_ext((rw >> 12) & 0x1ffu, 9);
        unsigned mode = (rw >> 10) & 3u;
        if (mode == 1) { // post-index
            emit_window_single(c, rw, base, 0);
            emit_add_imm(c, base, base, imm);
        } else if (mode == 3 && imm && window_chunked(c)) { // pre-index: LDUR, then the writeback
            emit_window_single(c, rw & ~(3u << 10), base, imm);
            emit_add_imm(c, base, base, imm);
        } else if (mode == 3 && imm) { // pre-index
            emit_add_imm(c, 26, base, imm);
            emit(c, window_reg_offset(c, rw, 26));
            emit(c, mov_reg64(base, 26));
        } else { // LDUR, LDTR (the same at EL0), a pre-index of 0
            emit_window_single(c, rw, base, imm);
        }
        break;
    }
    case WINDOW_REGISTER: {
        unsigned shift = (rw >> 12) & 1u ? scale : 0;
        // add x26, x<base>, <Rm>, <extend> #shift: the load's own extend, an ADD's as well
        emit(c, 0x8b200000u | (rw & 0x001fe000u) | shift << 10 | base << 5 | 26u);
        if (window_chunked(c)) { // x26 = x<base> + the delta, and the access adds <Rm> itself
            emit_chunk_delta(c, 26, 26);
            emit(c, add_x26(26, base));
            emit(c, at_x26);
        } else {
            emit(c, window_reg_offset(c, rw, 26));
        }
        break;
    }
    case WINDOW_PAIR: {
        unsigned mode = (rw >> 23) & 3u, pair_scale = vec ? 2 + size : 2 + (size >> 1);
        int64_t imm = sign_ext((rw >> 15) & 0x7fu, 7) * (INT64_C(1) << pair_scale);
        // The access is the form with an offset (mode 2), or the non-temporal one (0).
        uint32_t access = (at_x26 & ~(0x7fu << 15 | 3u << 23)) | (mode ? 2u : 0u) << 23;
        if (emit_window_base(c, base, mode == 1 ? 0 : imm)) access |= rw & 0x7fu << 15;
        emit(c, access);
        if (mode == 1 || mode == 3) emit_add_imm(c, base, base, imm);
        break;
    }
    case WINDOW_RCPC: {
        uint32_t access = at_x26 & ~(0x1ffu << 12);
        if (emit_window_base(c, base, sign_ext((rw >> 12) & 0x1ffu, 9))) access |= rw & 0x1ffu << 12;
        emit(c, access);
        break;
    }
    case WINDOW_STRUCT: {
        emit_window_base(c, base, 0);
        emit(c, at_x26 & ~(1u << 23 | 31u << 16)); // the form without an offset
        if (rw & 1u << 23) {
            unsigned rm = (rw >> 16) & 31u;
            if (rm == 31) emit_add_imm(c, base, base, struct_bytes(rw));
            else emit(c, 0x8b000000u | rm << 16 | base << 5 | base); // add x<base>, x<base>, x<rm>
        }
        break;
    }
    case WINDOW_PLAIN:
        emit_window_base(c, base, 0);
        emit(c, at_x26);
        break;
    }
    if (n > 0) emit_vreg_epilogue(c, &wrap);
}

// An ADD or SUB (immediate or extended register) or a logical immediate (`logical`) that reads SP
// as a value or sets it from one, in a window. 0: it does neither, and goes as it would.
static int emit_window_sp(EmitCtx *c, uint32_t insn, const RegPlan *plan, int logical, uint64_t pc) {
    unsigned rd = insn & 31u, rn = (insn >> 5) & 31u, flags = (insn >> 29) & 1u;
    int reads = !logical && rn == 31;
    int sets = rd == 31 && (logical ? (insn >> 29 & 3u) != 3 : !flags);
    if (reads == sets) return 0; // neither, or arithmetic on SP itself, which holds the host's
    if (!(insn >> 31)) {         // 32 bits: WSP's value is the guest's (a linear window's)
        if (sets) {
            emit_trap_insn(c, pc, FN_TRAP_UNSUPPORTED);
            return 1;
        }
        if (!window_chunked(c)) return 0;
    }
    VregWrap wrap;
    int n = prepare_vreg_wrap(plan, &wrap);
    uint32_t rw = n > 0 ? rewrite_vregs(insn, plan, &wrap) : insn;
    if (window_chunked(c) && sets) {
        // The value in a register borrowed for it, x26 its chunk's delta, then SP at once.
        unsigned value = 9;
        while (wrap.used_mask >> value & 1) ++value;
        emit(c, str_x28(value, FN_SCRATCH3));
        if (n > 0) emit_vreg_prologue(c, &wrap);
        emit(c, (rw & ~31u) | value);
        if (n > 0) emit_vreg_epilogue(c, &wrap);
        emit_chunk_delta(c, 26, value);
        emit(c, 0x8b206000u | 26u << 16 | value << 5 | 31u); // add sp, x<value>, x26
        emit(c, ldr_x28(value, FN_SCRATCH3));
        return 1;
    }
    if (n > 0) emit_vreg_prologue(c, &wrap);
    if (window_chunked(c)) {
        emit_chunk_guest_sp(c);
        emit(c, (rw & ~(31u << 5)) | 26u << 5);
    } else if (sets) {
        emit(c, (rw & ~31u) | 26u);
        emit(c, 0x8b3b635fu); // add sp, x26, x27
    } else if (!flags) {
        emit(c, rw);
        emit(c, 0xcb1b0000u | (rw & 31u) << 5 | (rw & 31u)); // sub xd, xd, x27
    } else {
        emit(c, 0x910003fau); // mov x26, sp
        emit(c, 0xcb1b035au); // sub x26, x26, x27
        emit(c, (rw & ~(31u << 5)) | 26u << 5);
    }
    if (n > 0) emit_vreg_epilogue(c, &wrap);
    return 1;
}

// A memory access of the guest's at [Xn] (Xn = orig_rn, with writeback when `writeback`), in a
// window when the page is for one.
static void emit_mem(EmitCtx *c, uint32_t insn, const RegPlan *plan, unsigned orig_rn, int writeback,
                     WindowForm form, uint64_t pc) {
    if (c->window) emit_window_mem(c, insn, plan, form, pc);
    else emit_wrapped_mem(c, insn, plan, orig_rn, writeback);
}

// ---- LSE atomics as LL/SC loops (insn_isa.h, AARCH64_ISA_OP_LSE) ----------------------------------
//
// The loop holds its values in registers the instruction does not name, each kept meanwhile in its
// own saved_x slot of the thread state, which is dead while translated code runs (the trampolines
// fill it on their way out). The address is in x26, the engine's scratch register. Between the
// load-exclusive and the store-exclusive there are only register operations, so the exclusive
// monitor holds; NZCV, which only the min/max operations need, is saved around the loop.

typedef struct {
    uint32_t busy;    // registers the instruction names, and temps taken
    uint32_t spilled; // temps taken, to put back
} LseTemps;

static unsigned lse_temp(EmitCtx *c, LseTemps *t) {
    for (unsigned reg = 0; reg < 31; ++reg) {
        if (vreg_slot(reg) >= 0 || (t->busy >> reg & 1)) continue;
        t->busy |= 1u << reg;
        t->spilled |= 1u << reg;
        emit(c, str_x28(reg, FN_SAVED_X + reg * 8));
        return reg;
    }
    return 31; // not reached: an instruction names at most five registers
}

static void lse_temps_restore(EmitCtx *c, const LseTemps *t) {
    for (unsigned reg = 0; reg < 31; ++reg)
        if (t->spilled >> reg & 1) emit(c, ldr_x28(reg, FN_SAVED_X + reg * 8));
}

// The register that holds guest register `reg` (31: the zero register).
static unsigned lse_operand(EmitCtx *c, LseTemps *t, unsigned reg) {
    int slot = vreg_slot(reg);
    if (slot < 0) return reg;
    unsigned temp = lse_temp(c, t);
    emit(c, ldr_x28(temp, (unsigned)slot * 8));
    return temp;
}

// Guest register `reg` = `value`, zero-extended from 32 bits unless `wide` (the loads and the
// 32-bit operations already cleared the upper half of `value`).
static void lse_result(EmitCtx *c, unsigned reg, unsigned value, int wide) {
    if (reg == 31) return;
    int slot = vreg_slot(reg);
    if (slot >= 0) emit(c, str_x28(value, (unsigned)slot * 8));
    else emit(c, (wide ? 0xaa0003e0u : 0x2a0003e0u) | (value << 16) | reg);
}

// CBNZ at word `at` to word `target`.
static uint32_t cbnz(size_t at, size_t target, unsigned reg, int wide) {
    return (wide ? 0xb5000000u : 0x35000000u) | (((uint32_t)((int64_t)target - (int64_t)at) & 0x7ffffu) << 5) | reg;
}

static void emit_lse(EmitCtx *c, uint32_t insn) {
    unsigned rt = insn & 31u, rn = (insn >> 5) & 31u, rs = (insn >> 16) & 31u;
    int cas = (insn & 0x3f000000u) == 0x08000000u, pair = cas && !(insn & 0x00800000u);
    unsigned size = pair ? 2u + ((insn >> 30) & 1u) : insn >> 30; // of each element
    int wide = size == 3;
    // CAS: L (bit 22) acquires, o0 (bit 15) releases; the others: A (bit 23) and R (bit 22).
    uint32_t acquire = cas ? (insn >> 22) & 1u : (insn >> 23) & 1u;
    uint32_t release = cas ? (insn >> 15) & 1u : (insn >> 22) & 1u;
    unsigned o3 = (insn >> 15) & 1u, opc = (insn >> 12) & 7u;

    LseTemps t = {.busy = 1u << rt | 1u << rn | 1u << rs};
    if (pair) t.busy |= 1u << ((rt + 1) & 31) | 1u << ((rs + 1) & 31);
    unsigned old = lse_temp(c, &t), status = lse_temp(c, &t);
    unsigned old2 = pair ? lse_temp(c, &t) : 31, value = 31, flags = 31;
    unsigned s1 = lse_operand(c, &t, rs), s2 = pair ? lse_operand(c, &t, (rs + 1) & 31) : 31;
    unsigned t1 = cas ? lse_operand(c, &t, rt) : 31, t2 = pair ? lse_operand(c, &t, (rt + 1) & 31) : 31;
    int minmax = !cas && !o3 && opc >= 4;
    if (!cas && !(o3 && opc == 0)) value = lse_temp(c, &t);
    if (minmax) {
        flags = lse_temp(c, &t);
        emit(c, 0xd53b4200u | flags); // mrs flags, nzcv
    }

    // x26 = the address, redirected as every other access in the fixed window.
    int slot = vreg_slot(rn);
    if (rn == 31) emit(c, 0x910003fau); // mov x26, sp
    else if (slot >= 0) emit(c, ldr_x28(26, (unsigned)slot * 8));
    else emit(c, mov_reg64(26, rn));
    if (c->fixed_window_bits && rn != 31) {
        emit_window_test(c, status, 26);
        emit(c, 0xb5000040u | status); // cbnz status, 1f
        emit(c, 0x8b1b035au);          // add x26, x26, x27
    }
    if (window_chunked(c) && rn != 31) {
        emit_chunk_delta(c, status, 26);
        emit(c, add_x26(26, status));
    } else if (c->window && rn != 31) {
        emit(c, window_host_x26(c, 26));
    }

    uint32_t sf = wide ? 0x80000000u : 0;
    size_t loop = c->len;
    if (pair) emit(c, 0x887f0000u | (size & 1u) << 30 | acquire << 15 | old2 << 10 | 26u << 5 | old); // ld(a)xp
    else emit(c, 0x085f7c00u | size << 30 | acquire << 15 | 26u << 5 | old);                       // ld(a)xr
    if (cas) {
        size_t fail[2], fails = 0, done;
        unsigned compare[2] = {s1, s2}, loaded[2] = {old, old2};
        for (int i = 0; i <= pair; ++i) {
            emit(c, 0x4a000000u | sf | compare[i] << 16 | loaded[i] << 5 | status); // eor status, old, rs
            if (size < 2) emit(c, (size ? 0x12003c00u : 0x12001c00u) | status << 5 | status); // and #0xff(ff)
            fail[fails++] = c->len;
            emit(c, 0);
        }
        if (pair) emit(c, 0x88200000u | (size & 1u) << 30 | status << 16 | release << 15 | t2 << 10 | 26u << 5 | t1);
        else emit(c, 0x08007c00u | size << 30 | status << 16 | release << 15 | 26u << 5 | t1); // st(l)xr
        emit(c, cbnz(c->len, loop, status, 0));
        size_t skip = c->len;
        emit(c, 0);
        size_t mismatch = c->len;
        if (pair) { // the pair must have been read at once: store it back unchanged
            emit(c, 0x88200000u | (size & 1u) << 30 | status << 16 | old2 << 10 | 26u << 5 | old);
            emit(c, cbnz(c->len, loop, status, 0));
        } else {
            emit(c, 0xd5033f5fu); // clrex
        }
        done = c->len;
        for (size_t i = 0; i < fails; ++i) patch(c, fail[i], cbnz(fail[i], mismatch, status, wide));
        patch(c, skip, aarch64_encode_b((int64_t)done - (int64_t)skip));
        lse_result(c, rs, old, wide);
        if (pair) lse_result(c, (rs + 1) & 31, old2, wide);
    } else {
        unsigned stored = value;
        if (o3) {
            stored = s1; // SWP
        } else if (!minmax) {
            static const uint32_t ops[4] = {0x0b000000u, 0x0a200000u, 0x4a000000u, 0x2a000000u}; // add bic eor orr
            emit(c, ops[opc] | sf | s1 << 16 | old << 5 | value);
        } else {
            // cmp old, rs, with bytes and halfwords extended as the operation reads them.
            int is_signed = opc < 6;
            if (size < 2) {
                unsigned extend = (is_signed ? 4u : 0u) | size; // sxtb sxth uxtb uxth
                unsigned left = old;
                if (is_signed) {
                    emit(c, (size ? 0x13003c00u : 0x13001c00u) | old << 5 | value); // sxtb/sxth value, old
                    left = value;
                }
                emit(c, 0x6b20001fu | s1 << 16 | extend << 13 | left << 5);
            } else {
                emit(c, 0x6b00001fu | sf | s1 << 16 | old << 5);
            }
            static const unsigned keep_old[4] = {0xc, 0xb, 0x8, 0x3}; // gt lt hi lo
            emit(c, 0x1a800000u | sf | s1 << 16 | keep_old[opc - 4] << 12 | old << 5 | value); // csel
        }
        emit(c, 0x08007c00u | size << 30 | status << 16 | release << 15 | 26u << 5 | stored); // st(l)xr
        emit(c, cbnz(c->len, loop, status, 0));
        if (minmax) emit(c, 0xd51b4200u | flags); // msr nzcv, flags
        lse_result(c, rt, old, wide);
    }
    lse_temps_restore(c, &t);
}

// A direct branch, conditional or not, to an instruction of the page (patch_intra_branches).
static void emit_intra(EmitCtx *c, uint64_t target, uint32_t orig_insn, int kind) {
    c->intra[c->intra_count++] = (IntraFixup){
        .branch_word_idx = (uint32_t)c->len,
        .target_guest_word = (uint32_t)((target - c->guest_page) / 4),
        .orig_insn = orig_insn, .kind = kind,
    };
    emit(c, FN_NOP);
}

// Guest register x<rd> = `value` (not the zero register).
static void emit_value_to(EmitCtx *c, unsigned rd, uint64_t value) {
    int slot = vreg_slot(rd);
    if (slot >= 0) {
        emit_mov_imm64(c, 26, value);
        emit(c, str_x28(26, (unsigned)slot * 8));
    } else {
        emit_mov_imm64(c, rd, value);
    }
}

// An LDR literal (not PRFM) from guest address d->address.
static void emit_literal(EmitCtx *c, const AArch64Decoded *d) {
    uint32_t insn = d->insn;
    unsigned rd = d->rd;
    unsigned vec = (insn >> 26) & 1u;
    unsigned opc = insn >> 30;
    uint64_t gaddr = d->address;
    uint64_t window = c->fixed_window_bits ? UINT64_C(1) << c->fixed_window_bits : 0;
    if (c->fixed_window_tail_bits) window -= UINT64_C(1) << c->fixed_window_tail_bits;
    int redirect_lit = c->fixed_window_bits && gaddr < window;
    static const uint32_t lit_ldr[2][4] = {
        {0xb9400000u, 0xf9400000u, 0xb9800000u, 0},
        {0xbd400000u, 0xfd400000u, 0x3dc00000u, 0},
    };
    uint32_t ldr_op = lit_ldr[vec][opc];
    if (window_chunked(c)) { // x26 = its host address, with x9 borrowed for the guest's
        emit(c, str_x28(9, FN_SCRATCH3));
        emit_mov_imm64(c, 9, gaddr);
        emit_chunk_delta(c, 26, 9);
        emit(c, add_x26(26, 9));
        emit(c, ldr_x28(9, FN_SCRATCH3));
        ldr_op |= 26u << 5;
    } else if (c->window) { // through x27, from the literal's guest address
        emit_mov_imm64(c, 26, gaddr);
        ldr_op = window_reg_offset(c, ldr_op, 26);
    }
    if (c->window) {
        int slot = vec ? -1 : vreg_slot(rd);
        if (slot >= 0) {
            emit(c, ldr_op | 26u);
            emit(c, str_x28(26, (unsigned)slot * 8));
        } else {
            emit(c, ldr_op | rd);
        }
        return;
    }
    emit_mov_imm64(c, 26, gaddr);
    if (redirect_lit) emit(c, add_x26(26, 27));
    if (!vec) {
        int slot = vreg_slot(rd);
        if (slot >= 0) {
            emit(c, ldr_op | (26u << 5) | 26u);
            emit(c, str_x28(26, (unsigned)slot * 8));
            return;
        }
    }
    emit(c, ldr_op | (26u << 5) | rd);
}

static void emit_dc_zva(EmitCtx *c, unsigned rd) {
    int slot = vreg_slot(rd);
    if (slot >= 0) emit(c, ldr_x28(26, (unsigned)slot * 8));
    else if (rd == 31) emit_mov_imm64(c, 26, 0);
    else emit(c, mov_reg64(26, rd));
    if (c->fixed_window_bits) {
        emit(c, str_x28(9, FN_SCRATCH3));
        emit_window_test(c, 9, 26);
        emit(c, 0xb5000049u);
        emit(c, 0x8b1b035au);
        emit(c, ldr_x28(9, FN_SCRATCH3));
    }
    if (window_chunked(c)) {
        emit(c, str_x28(9, FN_SCRATCH3));
        emit_chunk_delta(c, 9, 26);
        emit(c, add_x26(26, 9));
        emit(c, ldr_x28(9, FN_SCRATCH3));
    } else if (c->window) {
        emit(c, window_host_x26(c, 26));
    }
    emit(c, 0xd50b743au); // dc zva, x26
}

// The translation of one guest instruction, as the front end (decode.h) classified it.
static void translate_insn(EmitCtx *c, uint32_t insn, uint64_t pc) {
    if (c->single_step) {
        if (pc == c->single_step_pc + 4) {
            emit_trap_insn(c, pc, FN_TRAP_DEBUG_STEP);
            return;
        }
        if (pc != c->single_step_pc) {
            emit(c, FN_NOP);
            return;
        }
    } else if (c->breakpoint_count) {
        for (size_t i = 0; i < c->breakpoint_count; ++i) {
            if (c->breakpoints[i] == pc) {
                emit_trap_insn(c, pc, FN_TRAP_DEBUG_BREAK);
                return;
            }
        }
    }
    {
        unsigned raw_rd = insn & 31u, raw_rn = (insn >> 5) & 31u;
        if (c->darwin_syscalls && emit_authenticated_branch(c, insn, pc)) return;
        if ((insn & 0xff200400u) == 0xf8200400u) {
            emit_authenticated_load(c, insn, raw_rn, raw_rd);
            return;
        }
        if (!hardware_pauth(c) && (insn & 0xffe0fc00u) == 0x9ac03000u) {
            // PACGA Xd, Xn, Xm|SP: zero Xd on ARMv8.0 fallback (passthrough on FEAT_PAuth hosts).
            if (raw_rd != 31) {
                int slot = vreg_slot(raw_rd);
                if (slot >= 0) {
                    emit(c, 0xd280001au); // movz x26, #0
                    emit(c, str_x28(26, (unsigned)slot * 8));
                } else {
                    emit(c, 0xd2800000u | (raw_rd & 31u)); // movz Xd, #0
                }
            }
            return;
        }
        if (!hardware_pauth(c) && (insn & 0xfffffc1fu) == 0xd503201fu) {
            // HINT-space PAuth instructions: prevent hardware signing when running in soft PAuth mode.
            switch (insn) {
            case 0xd503231fu: // PACIAZ
            case 0xd503233fu: // PACIASP
            case 0xd503235fu: // PACIBZ
            case 0xd503237fu: // PACIBSP
            case 0xd503211fu: // PACIA1716
            case 0xd503215fu: // PACIB1716
                return; // NOP
            case 0xd503239fu: // AUTIAZ
            case 0xd50323bfu: // AUTIASP
            case 0xd50323dfu: // AUTIBZ
            case 0xd50323ffu: // AUTIBSP
            case 0xd50320ffu: // XPACLRI
            {
                int slot = vreg_slot(30);
                if (slot >= 0) {
                    emit(c, ldr_x28(26, (unsigned)slot * 8));
                    emit(c, strip_pac_insn(26));
                    emit(c, str_x28(26, (unsigned)slot * 8));
                } else {
                    emit(c, strip_pac_insn(30));
                }
                return;
            }
            case 0xd503219fu: // AUTIA1716
            case 0xd50321dfu: // AUTIB1716
            {
                int slot = vreg_slot(17);
                if (slot >= 0) {
                    emit(c, ldr_x28(26, (unsigned)slot * 8));
                    emit(c, strip_pac_insn(26));
                    emit(c, str_x28(26, (unsigned)slot * 8));
                } else {
                    emit(c, strip_pac_insn(17));
                }
                return;
            }
            default:
                break;
            }
        }
        if ((insn & 0xffff8000u) == 0xdac10000u) {
            // PAC, AUT and XPAC modify their destination's existing pointer.
            if (hardware_pauth(c)) {
                RegPlan plan = {0};
                plan_add(&plan, 0, raw_rd, RU_RW);
                plan_add(&plan, 5, raw_rn, RU_READ);
                emit_wrapped_plain(c, insn, &plan);
            } else {
                // Portable ARMv8.0 software PAuth:
                // - bit14=0, op2<=3: PACIA/PACIB/PACDA/PACDB/PACIZA/PACIZB/PACDZA/PACDZB -> NOP.
                // - bit14=0, op2 in {4,5} (AUTIA/AUTIB/AUTIZA/AUTIZB) or bit14=1, op2=0 (XPACI) -> strip insn PAC.
                // - bit14=0, op2 in {6,7} (AUTDA/AUTDB/AUTDZA/AUTDZB) or bit14=1, op2=1 (XPACD) -> strip data PAC (preserve TBI).
                unsigned op2 = (insn >> 10) & 0x7u;
                int is_xpac = (insn & 0x4000u) != 0;
                int is_pac = !is_xpac && op2 <= 3u;
                int is_data = is_xpac ? (op2 == 1u) : (op2 >= 6u);
                if (!is_pac && raw_rd != 31) {
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) {
                        emit(c, ldr_x28(26, (unsigned)slot * 8));
                        emit(c, is_data ? strip_pac_data(26) : strip_pac_insn(26));
                        emit(c, str_x28(26, (unsigned)slot * 8));
                    } else {
                        emit(c, is_data ? strip_pac_data(raw_rd) : strip_pac_insn(raw_rd));
                    }
                }
            }
            return;
        }
        if (c->darwin_syscalls && (insn & 0xffe0001fu) == 0xd4000001u) {
            if (insn == 0xd4001001u) add_site(c, SITE_SVC, pc, (TargetSrc){.slot = -1}, 0);
            else emit_trap_insn(c, pc, FN_TRAP_RAW_SVC);
            return;
        }
        if (c->darwin_syscalls && (insn & 0xffc00000u) == 0xd5000000u) {
            uint32_t sysop = insn & ~31u;
            if (sysop == 0xd53bd040u) { // MRS Xt, TPIDR_EL0 -> CPU/cluster 0
                if (raw_rd != 31) {
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) emit(c, str_x28(31, (unsigned)slot * 8));
                    else emit(c, mov_reg64(raw_rd, 31));
                }
                return;
            }
            if (sysop == 0xd51bd040u) return; // MSR TPIDR_EL0, Xt -> NOP
            if (sysop == 0xd53bd060u) { // MRS Xt, TPIDRRO_EL0 -> FN_TLS
                if (raw_rd != 31) {
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) {
                        emit(c, ldr_x28(26, FN_TLS));
                        emit(c, str_x28(26, (unsigned)slot * 8));
                    } else {
                        emit(c, ldr_x28(raw_rd, FN_TLS));
                    }
                }
                return;
            }
            // Apple Silicon EL0 system registers used by Darwin dyld/libSystem:
            // S3_4_C15_C10_6 (monotonic timebase) and S3_6_C15_C1_5 (APRR/TPRO).
            if (sysop == 0xd53cfac0u) {
                if (raw_rd != 31) {
#ifdef __APPLE__
                    uint32_t mrs_base = 0xd53cfac0u;
#else
                    uint32_t mrs_base = 0xd53be040u; // CNTVCT_EL0
#endif
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) {
                        emit(c, str_x28(16, FN_SCRATCH0));
                        emit(c, mrs_base | 26u);
                        emit(c, ldr_x28(16, FN_CNTVCT_OFFSET));
                        emit(c, add_reg64(26, 26, 16));
                        emit(c, str_x28(26, (unsigned)slot * 8));
                        emit(c, ldr_x28(16, FN_SCRATCH0));
                    } else {
                        emit(c, mrs_base | raw_rd);
                        emit(c, ldr_x28(26, FN_CNTVCT_OFFSET));
                        emit(c, add_reg64(raw_rd, raw_rd, 26));
                    }
                }
                return;
            }
            if (sysop == 0xd53ef1a0u) {
                // Virtualized MRS Xt, S3_6_C15_C1_5 (APRR_EL0): return per-thread guest_aprr.
                // Only fall back to host APRR_EL0 on Apple Silicon macOS (non-Apple/Linux EL0 traps).
                if (raw_rd != 31) {
                    emit(c, ldr_x28(26, FN_GUEST_APRR));
#ifdef __APPLE__
                    emit(c, 0xb5000040u | 26u);        // cbnz x26, +8
                    emit(c, 0xd53ef1a0u | 26u);        // mrs x26, S3_6_c15_c1_5
#endif
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) emit(c, str_x28(26, (unsigned)slot * 8));
                    else emit(c, mov_reg64(raw_rd, 26));
                }
                return;
            }
            if (sysop == 0xd51ef1a0u) {
                // Virtualized MSR S3_6_C15_C1_5, Xt (APRR_EL0): record in per-thread guest_aprr
                // without toggling host MAP_JIT execute permission (which backs Shadow's JIT cache).
                if (raw_rd == 31) {
                    emit(c, str_x28(31, FN_GUEST_APRR));
                } else {
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) {
                        emit(c, ldr_x28(26, (unsigned)slot * 8));
                        emit(c, str_x28(26, FN_GUEST_APRR));
                    } else {
                        emit(c, str_x28(raw_rd, FN_GUEST_APRR));
                    }
                }
                return;
            }
        }
        if ((insn & 0xffc00000u) == 0xd5000000u) {
            uint32_t sysop = insn & ~31u;
            if (sysop == 0xd53be040u /* CNTVCT_EL0 */ || sysop == 0xd53be0c0u /* CNTVCTSS_EL0 */) {
                if (raw_rd != 31) {
                    // Use architectural CNTVCT_EL0 (works on ARMv8.0-A+) plus per-thread tick offset.
                    uint32_t mrs_base = 0xd53be040u;
                    int slot = vreg_slot(raw_rd);
                    if (slot >= 0) {
                        emit(c, str_x28(16, FN_SCRATCH0));
                        emit(c, mrs_base | 26u);
                        emit(c, ldr_x28(16, FN_CNTVCT_OFFSET));
                        emit(c, add_reg64(26, 26, 16));
                        emit(c, str_x28(26, (unsigned)slot * 8));
                        emit(c, ldr_x28(16, FN_SCRATCH0));
                    } else {
                        emit(c, mrs_base | raw_rd);
                        emit(c, ldr_x28(26, FN_CNTVCT_OFFSET));
                        emit(c, add_reg64(raw_rd, raw_rd, 26));
                    }
                }
                return;
            }
        }
    }
    if ((insn & 0xfffffc00u) == 0x00201000u) {
        emit_amx(c, insn, pc);
        return;
    }
    AArch64Decoded d;
    aarch64_decode(insn, pc, c->isa, c->cpu, &d);
    insn = d.insn;
    unsigned rd = d.rd, rn = d.rn;
    switch (d.kind) {
    case AARCH64_DECODED_ILLEGAL: emit_trap_insn(c, pc, FN_TRAP_ILLEGAL); return;
    case AARCH64_DECODED_LEGACY: emit(c, FN_NOP); return; // a hint the guest's CPU does not have
    case AARCH64_DECODED_LSE_EMULATE: emit_lse(c, insn); return;
    case AARCH64_DECODED_NOTHING: return;
    case AARCH64_DECODED_NOP: emit(c, FN_NOP); return;
    case AARCH64_DECODED_COPY: emit(c, insn); return;
    case AARCH64_DECODED_PLAIN:
#ifdef __APPLE__
        if ((insn & 0xfffff000u) == 0x00201000u) {
            unsigned amx_op = (insn >> 5) & 0x1fu;
            if (amx_op <= 7u) {
                emit_amx_mem(c, insn, &d.plan);
                return;
            }
        }
#endif
        emit_wrapped_plain(c, insn, &d.plan);
        return;
    case AARCH64_DECODED_DATA_SP:
        if (c->window && emit_window_sp(c, insn, &d.plan, d.logical, pc)) return;
        emit_wrapped_plain(c, insn, &d.plan);
        return;
    case AARCH64_DECODED_ADR: emit_value_to(c, rd, d.address); return;
    case AARCH64_DECODED_BL: add_site(c, SITE_BL, pc, (TargetSrc){.slot = -1}, d.target); return;
    case AARCH64_DECODED_B:
        if (!c->single_step && d.target - c->guest_page < FN_CODE_SIZE) emit_intra(c, d.target, insn, 0);
        else emit_cross_branch_stub_ref(c, d.target);
        return;
    case AARCH64_DECODED_BCOND:
        if (!c->single_step && d.target - c->guest_page < FN_CODE_SIZE) {
            emit_intra(c, d.target, insn, 1);
        } else {
            // AL and NV are both always true in A64. Only a predicate with a real inverse can
            // skip the cross-block jump.
            if ((insn & 0x0eu) != 0x0eu) {
                uint32_t inv = (insn & 0xff00001fu) ^ 1u;
                emit(c, inv | (2u << 5));
            }
            emit_cross_branch_stub_ref(c, d.target);
        }
        return;
    case AARCH64_DECODED_CBZ:
    case AARCH64_DECODED_TBZ: {
        int tbz = d.kind == AARCH64_DECODED_TBZ;
        uint32_t test_insn = insn;
        int slot = vreg_slot(rd);
        if (slot >= 0) {
            emit(c, ldr_x28(26, (unsigned)slot * 8));
            test_insn = (insn & ~31u) | 26u;
        }
        if (!c->single_step && d.target - c->guest_page < FN_CODE_SIZE) {
            // A TBZ or TBNZ takes two words: itself and a NOP where it reaches its target, as it
            // nearly always does, else the inverted TBZ over a B (patch_intra_branches).
            emit_intra(c, d.target, test_insn, tbz ? 3 : 2);
            if (tbz) emit(c, FN_NOP);
        } else {
            if (tbz) emit(c, ((test_insn & 0xfff8001fu) ^ (1u << 24)) | (2u << 5));
            else emit(c, ((test_insn & 0xff00001fu) ^ (1u << 24)) | (2u << 5));
            emit_cross_branch_stub_ref(c, d.target);
        }
        return;
    }
    case AARCH64_DECODED_BR:
    case AARCH64_DECODED_BLR:
    case AARCH64_DECODED_RET: {
        int slot = vreg_slot(rn);
        TargetSrc target = {.reg = rn, .slot = slot >= 0 ? slot * 8 : -1};
        int kind = d.kind == AARCH64_DECODED_BR ? SITE_BR : d.kind == AARCH64_DECODED_BLR ? SITE_BLR : SITE_RET;
        if (kind == SITE_BLR && rn == 30) { // the `bl` takes x30
            emit(c, str_x28(30, FN_BRANCH_TARGET));
            target.slot = FN_BRANCH_TARGET;
        }
        add_site(c, kind, pc, target, 0);
        return;
    }
    case AARCH64_DECODED_SVC: add_site(c, SITE_SVC, pc, (TargetSrc){.slot = -1}, 0); return;
    case AARCH64_DECODED_TRAP: emit_trap_insn(c, pc, d.trap); return;
    case AARCH64_DECODED_BARRIER: emit_barrier(c, insn, pc, d.isb); return;
    case AARCH64_DECODED_READ_TLS: {
        int slot = vreg_slot(rd);
        if (c->darwin_syscalls) {
            // Darwin puts the CPU and cluster numbers in TPIDR_EL0. Both are zero for this guest.
            if (slot >= 0) emit(c, str_x28(31, (unsigned)slot * 8));
            else emit(c, mov_reg64(rd, 31));
        } else if (slot >= 0) {
            emit(c, ldr_x28(26, FN_TLS));
            emit(c, str_x28(26, (unsigned)slot * 8));
        } else {
            emit(c, ldr_x28(rd, FN_TLS));
        }
        return;
    }
    case AARCH64_DECODED_WRITE_TLS: {
        if (c->darwin_syscalls) return; // guest CPU and cluster remain selected by VMIA
        if (rd == 31) {
            emit(c, str_x28(31, FN_TLS));
            return;
        }
        int slot = vreg_slot(rd);
        if (slot >= 0) {
            emit(c, ldr_x28(26, (unsigned)slot * 8));
            emit(c, str_x28(26, FN_TLS));
        } else {
            emit(c, str_x28(rd, FN_TLS));
        }
        return;
    }
    case AARCH64_DECODED_READ_VALUE: emit_value_to(c, rd, d.value); return;
    case AARCH64_DECODED_IC_IVAU: emit_ic_ivau(c, rd); return;
    case AARCH64_DECODED_DC_ZVA: emit_dc_zva(c, rd); return;
    case AARCH64_DECODED_LITERAL: emit_literal(c, &d); return;
    case AARCH64_DECODED_MEM:
        if (d.form == WINDOW_REGISTER) {
            if (c->window) emit_window_mem(c, insn, &d.plan, WINDOW_REGISTER, pc);
            else emit_reg_offset_mem(c, insn, &d.plan);
            return;
        }
        emit_mem(c, insn, &d.plan, rn, d.writeback, d.form, pc);
        return;
    case AARCH64_DECODED_SVE_SME:
        if (c->window) emit_trap_insn(c, pc, FN_TRAP_UNSUPPORTED);
        else emit(c, insn);
        return;
    }
}

static void emit_low_mem_stubs(EmitCtx *c) {
    for (size_t i = 0; i < c->low_mem_count; ++i) {
        LowMemStub s = c->low_mem[i];
        size_t stub_idx = c->len;
        c->stub_pcs[c->stub_pc_count++] = (AArch64LowStubPC){
            .start_off = (uint32_t)(stub_idx * 4),
            .guest_word = s.guest_word,
        };
        int64_t delta = (int64_t)stub_idx - (int64_t)s.cbz_word_idx;
        c->out[s.cbz_word_idx] = 0xb4000000u | (((uint32_t)delta & 0x7ffffu) << 5) | 26u;
        // Extended ADD/SUB encode SP for register 31, unlike their shifted forms.
        if (s.rn == 31) emit(c, 0x8b3b63fau); // add x26, sp, x27
        else emit(c, 0x8b1b0000u | ((uint32_t)s.rn << 5) | 26u);
        emit(c, s.low_insn);
        if (s.writeback) {
            if (s.rn == 31) emit(c, 0xcb3b635fu); // sub sp, x26, x27
            else emit(c, 0xcb1b0340u | (uint32_t)s.rn);
        }
        emit(c, aarch64_encode_b((int64_t)s.resume_word_idx - (int64_t)c->len));
    }
}

static void emit_cross_stubs(EmitCtx *c) {
    for (size_t i = 0; i < c->cross_count; ++i) {
        CrossStub stub = c->cross[i];
        size_t stub_idx = c->len;
        c->out[stub.hot_branch_idx] = aarch64_encode_b((int64_t)stub_idx - (int64_t)stub.hot_branch_idx);
        // A page translated ahead of time: its branch is linked as it is laid out, or looks its
        // target up here, as a writable page's (AArch64TranslateRequest.ahead_of_time).
        if (c->immutable && !c->ahead_of_time) {
            emit(c, str_x28(16, FN_SCRATCH0));
            emit(c, adr_x16(c, stub.hot_branch_idx));
            emit_mov_imm64(c, 26, stub.target_guest_pc);
            emit_branch_to_bank(c, FN_BANK_DIRECT);
        } else {
            emit_mov_imm64(c, 26, stub.target_guest_pc);
            emit_branch_to_bank(c, FN_BANK_INDIRECT);
        }
    }
}

static void patch_intra_branches(EmitCtx *c) {
    for (size_t i = 0; i < c->intra_count; ++i) {
        IntraFixup f = c->intra[i];
        size_t target_word = c->word_offsets[f.target_guest_word];
        int64_t delta = (int64_t)target_word - (int64_t)f.branch_word_idx;
        if (f.kind == 0) {
            c->out[f.branch_word_idx] = aarch64_encode_b(delta);
        } else if (f.kind == 1 || f.kind == 2) {
            uint32_t imm19 = (uint32_t)delta & 0x7ffffu;
            c->out[f.branch_word_idx] = (f.orig_insn & 0xff00001fu) | (imm19 << 5);
        } else if (delta >= -(1 << 13) && delta < 1 << 13) { // TBZ, TBNZ: ±32 KiB
            c->out[f.branch_word_idx] = (f.orig_insn & 0xfff8001fu) | ((uint32_t)delta & 0x3fffu) << 5;
            c->out[f.branch_word_idx + 1] = FN_NOP;
        } else {
            c->out[f.branch_word_idx] = ((f.orig_insn & 0xfff8001fu) ^ (1u << 24)) | (2u << 5);
            c->out[f.branch_word_idx + 1] = aarch64_encode_b(delta - 1);
        }
    }
}

void aarch64_offset_map_free(AArch64OffsetMap map) {
    free(map.compact);
    free(map.words16);
    free(map.words32);
}

void aarch64_page_take_offsets(AArch64ShadowPage *page, AArch64OffsetMap offsets, uint64_t generation) {
    page->generation = generation;
    page->lookup_gen = FN_LOOKUP_GEN_NEVER;
    if (offsets.compact) {
        page->compact = *offsets.compact;
        free(offsets.compact);
        offsets.compact = &page->compact;
        page->lookup_gen = generation;
    }
    page->offsets = offsets;
}

void aarch64_page_borrow_offsets(AArch64ShadowPage *page, AArch64OffsetMap offsets, uint64_t generation) {
    page->generation = generation;
    page->lookup_gen = FN_LOOKUP_GEN_NEVER;
    if (offsets.compact) {
        page->compact = *offsets.compact;
        offsets.compact = &page->compact;
        page->lookup_gen = generation;
    }
    page->offsets = offsets;
}

void aarch64_page_free_offsets(AArch64ShadowPage *page) {
    free(page->offsets.words16);
    free(page->offsets.words32);
    page->offsets = (AArch64OffsetMap){0};
}

static AArch64CompactOffsets *compact_word_offsets(const uint32_t words[FN_CODE_WORDS]) {
    for (size_t first = 0; first < FN_CODE_WORDS; first += FN_OFFSET_GROUP_WORDS)
        if (words[first + FN_OFFSET_GROUP_WORDS - 1] - words[first] > UINT8_MAX) return NULL;

    AArch64CompactOffsets *map = malloc(sizeof(*map));
    if (!map) return NULL;
    for (size_t i = 0; i < FN_OFFSET_GROUP_COUNT; ++i) {
        size_t first = i * FN_OFFSET_GROUP_WORDS;
        map->base[i] = (uint16_t)words[first];
        for (size_t w = first; w < first + FN_OFFSET_GROUP_WORDS; ++w)
            map->delta[w] = (uint8_t)(words[w] - words[first]);
    }
    return map;
}

static AArch64OffsetMap save_word_offsets(const uint32_t words[FN_CODE_WORDS]) {
    AArch64OffsetMap map = {0};
    if (words[FN_CODE_WORDS - 1] <= UINT16_MAX) {
        map.compact = compact_word_offsets(words);
        if (map.compact) return map;
        map.words16 = malloc(FN_CODE_WORDS * sizeof(*map.words16));
        if (map.words16)
            for (size_t i = 0; i < FN_CODE_WORDS; ++i) map.words16[i] = (uint16_t)words[i];
    } else {
        size_t size = FN_CODE_WORDS * sizeof(*map.words32);
        map.words32 = malloc(size);
        if (map.words32) memcpy(map.words32, words, size);
    }
    return map;
}

int aarch64_translate_page(const AArch64TranslateRequest *req, AArch64TranslateResult *out) {
    if (req->window < AARCH64_WINDOW_NONE || req->window > AARCH64_WINDOW_CHUNKED ||
        (req->window && req->redirect_low_window) ||
        (req->window == AARCH64_WINDOW_CHUNKED && (req->window_shift < 12 || req->window_shift > 40)))
        return -1;
    size_t cap = FN_MAX_TRANSLATION_WORDS;
    if (req->max_code_bytes && req->max_code_bytes / 4 < cap) cap = req->max_code_bytes / 4;
    uint32_t *buf = malloc(cap * sizeof(uint32_t));
    if (!buf) return -1;
    // Temporary per-page translation buffers (~29 KiB) on the stack: zero heap churn per page.
    struct {
        IntraFixup intra[FN_CODE_WORDS];
        CrossStub cross[FN_MAX_STUBS];
        LowMemStub low_mem[FN_CODE_WORDS];
        AArch64LowStubPC stub_pcs_tmp[2 * FN_CODE_WORDS];
        SiteStub sites[FN_CODE_WORDS];
        uint32_t misses[2 * FN_CODE_WORDS];
    } scratch;

    EmitCtx ctx = {
        .out = buf, .len = 0, .cap = cap,
        .sites = scratch.sites, .misses = scratch.misses,
        .intra = scratch.intra, .intra_count = 0,
        .cross = scratch.cross, .cross_count = 0,
        .low_mem = scratch.low_mem, .low_mem_count = 0,
        .stub_pcs = scratch.stub_pcs_tmp, .stub_pc_count = 0,
        .guest_page = req->guest_page, .bank_base = req->bank_base,
        .shadow_base = req->shadow_base,
        .fixed_window_bits = req->redirect_low_window ? (req->fixed_window_bits ? req->fixed_window_bits : 32) : 0,
        .fixed_window_tail_bits = req->fixed_window_tail_bits, .immutable = req->immutable,
        .darwin_syscalls = req->darwin_syscalls,
        .host_amx = req->host_amx,
        .ahead_of_time = req->ahead_of_time, .window = req->window, .window_shift = req->window_shift,
        .overflow = 0, .cpu = req->cpu, .isa = req->isa,
        .breakpoints = req->breakpoints, .breakpoint_count = req->breakpoint_count,
        .single_step = req->single_step, .single_step_pc = req->single_step_pc,
    };

    for (size_t w = 0; w < FN_CODE_WORDS; ++w) {
        ctx.current_guest_word = (uint32_t)w;
        ctx.word_offsets[w] = (uint32_t)ctx.len;
        translate_insn(&ctx, req->source[w], req->guest_page + w * 4);
    }
    emit_cross_branch_stub_ref(&ctx, req->guest_page + FN_CODE_SIZE);
    size_t main_code_bytes = ctx.len * 4;
    emit_site_stubs(&ctx);
    patch_intra_branches(&ctx);
    emit_cross_stubs(&ctx);
    emit_low_mem_stubs(&ctx);

    AArch64DirectExit *exits = NULL;
    if (req->ahead_of_time && !ctx.overflow && ctx.cross_count) {
        exits = malloc(ctx.cross_count * sizeof(*exits));
        if (!exits) ctx.overflow = 1;
        for (size_t i = 0; exits && i < ctx.cross_count; ++i)
            exits[i] = (AArch64DirectExit){.branch_offset = ctx.cross[i].hot_branch_idx * 4,
                                           .target_pc = ctx.cross[i].target_guest_pc};
    }
    if (ctx.overflow) {
        free(buf); free(exits);
        return ctx.full && cap < FN_MAX_TRANSLATION_WORDS ? 1 : -1;
    }

    AArch64OffsetMap offsets = save_word_offsets(ctx.word_offsets);
    AArch64LowStubPC *stub_pcs = ctx.stub_pc_count ? malloc(ctx.stub_pc_count * sizeof(AArch64LowStubPC)) : NULL;
    if ((!offsets.compact && !offsets.words16 && !offsets.words32) || (ctx.stub_pc_count && !stub_pcs)) {
        aarch64_offset_map_free(offsets); free(stub_pcs); free(buf); free(exits);
        return -1;
    }
    if (ctx.stub_pc_count) memcpy(stub_pcs, scratch.stub_pcs_tmp, ctx.stub_pc_count * sizeof(AArch64LowStubPC));

    *out = (AArch64TranslateResult){
        .code = buf, .code_bytes = ctx.len * 4, .main_code_bytes = main_code_bytes,
        .offsets = offsets, .stub_pcs = stub_pcs, .stub_pc_count = ctx.stub_pc_count,
        .exits = exits, .exit_count = exits ? ctx.cross_count : 0,
    };
    return 0;
}

int aarch64_page_same_source(const AArch64ShadowPage *page, const uint32_t *source, int immutable,
                             const unsigned char digest[32]) {
    if (page->immutable != immutable) return 0;
    return immutable ? !memcmp(page->digest, digest, sizeof(page->digest))
                     : !memcmp(page->snapshot, source, FN_CODE_SIZE);
}

// Mirror: engine/shadow/x86_64.c:x86_shadow_steer
int aarch64_shadow_guest_pc_exact(const AArch64ShadowPage *page, uintptr_t host_pc, uint64_t *guest_pc) {
    if (host_pc < page->shadow_base || host_pc >= page->shadow_base + page->main_code_bytes) return 0;
    uint32_t off = (uint32_t)(host_pc - page->shadow_base);
    size_t lo = 0, hi = FN_CODE_WORDS;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint32_t at = aarch64_offset_bytes(&page->offsets, mid);
        if (at == off) {
            *guest_pc = page->guest_page + mid * 4u;
            return 1;
        }
        if (at < off) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

uint64_t aarch64_shadow_guest_pc(const AArch64ShadowPage *page, uintptr_t host_pc) {
    uint32_t off = (uint32_t)(host_pc - page->shadow_base);
    if (off >= page->main_code_bytes && page->stub_pc_count) {
        size_t lo = 0, hi = page->stub_pc_count;
        while (lo + 1 < hi) {
            size_t mid = (lo + hi) / 2;
            if (page->stub_pcs[mid].start_off <= off) lo = mid;
            else hi = mid;
        }
        return page->guest_page + (uint64_t)page->stub_pcs[lo].guest_word * 4;
    }
    size_t lo = 0, hi = FN_CODE_WORDS;
    while (lo + 1 < hi) {
        size_t mid = (lo + hi) / 2;
        if (aarch64_offset_bytes(&page->offsets, mid) <= off) lo = mid;
        else hi = mid;
    }
    return page->guest_page + lo * 4;
}

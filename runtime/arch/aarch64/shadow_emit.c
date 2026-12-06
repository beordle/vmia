#include "shadow_emit.h"
#include "insn_isa.h"

#include <stdlib.h>
#include <string.h>

enum {
    FN_LOW_WINDOW = UINT64_C(1) << 32,
    FN_MAX_STUBS = FN_CODE_WORDS + 1,
    FN_NOP = 0xd503201fu,
    FN_LINUX_SVC = 0xd4000001u,
    FN_BR_X26 = 0xd61f0340u,
    FN_RET_X26 = 0xd65f0340u,
};

// Every branch within a translation is a B, a BL, or a CBZ, CBNZ, B.cond (±1 MiB) or TBZ, TBNZ
// (±32 KiB) whose target is a few instructions away; branches to the bank header are B (±128 MiB)
// from code in the same bank. No branch needs a veneer.
_Static_assert(FN_MAX_TRANSLATION_WORDS * 4 < (1 << 20), "a translation is within CBZ's reach");

typedef struct {
    uint32_t branch_word_idx;
    uint32_t target_guest_word;
    uint32_t orig_insn;
    int kind; // 0=B, 1=B.cond, 2=CBZ/CBNZ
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
    uintptr_t fixed_bias;
    int redirect_low_window;
    int immutable;
    int overflow;
    const GuestCpuModel *cpu;
    const GuestIsaPolicy *isa;
} EmitCtx;

uint32_t aarch64_encode_b(int64_t delta_words) {
    return 0x14000000u | ((uint32_t)delta_words & 0x03ffffffu);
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
    else c->overflow = 1;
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

static int64_t sign_ext(uint64_t val, unsigned bits) {
    uint64_t sign = UINT64_C(1) << (bits - 1);
    return (int64_t)((val ^ sign) - sign);
}

enum { RU_NONE = 0, RU_READ = 1, RU_WRITE = 2, RU_RW = 3 };

typedef struct {
    unsigned shift;
    unsigned reg;
    unsigned access;
} RegField;

typedef struct {
    RegField fields[4];
    unsigned count;
} RegPlan;

static void plan_add(RegPlan *p, unsigned shift, unsigned reg, unsigned access) {
    if (reg == 31 || !access) return;
    p->fields[p->count++] = (RegField){shift, reg, access};
}

typedef struct {
    unsigned vreg;
    unsigned slot;
    unsigned temp;
    unsigned access;
} VregMap;

typedef struct {
    VregMap maps[4];
    unsigned count;
    uint32_t used_mask;
} VregWrap;

static int prepare_vreg_wrap(const RegPlan *plan, VregWrap *wrap) {
    wrap->count = 0;
    wrap->used_mask = 0;
    for (unsigned i = 0; i < plan->count; ++i)
        wrap->used_mask |= 1u << plan->fields[i].reg;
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
            for (unsigned cand = 9; cand <= 15; ++cand) {
                if (!(wrap->used_mask & (1u << cand))) {
                    temp = cand;
                    wrap->used_mask |= 1u << cand;
                    break;
                }
            }
            if (!temp) return -1;
            wrap->maps[wrap->count++] = (VregMap){
                .vreg = plan->fields[i].reg, .slot = (unsigned)slot,
                .temp = temp, .access = plan->fields[i].access,
            };
        }
    }
    return (int)wrap->count;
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
        emit(c, str_x28(wrap->maps[i].temp, FN_SCRATCH0 + i * 8));
        if (wrap->maps[i].access & RU_READ)
            emit(c, ldr_x28(wrap->maps[i].temp, wrap->maps[i].slot * 8));
    }
}

static void emit_vreg_epilogue(EmitCtx *c, const VregWrap *wrap) {
    for (unsigned i = 0; i < wrap->count; ++i) {
        if (wrap->maps[i].access & RU_WRITE)
            emit(c, str_x28(wrap->maps[i].temp, wrap->maps[i].slot * 8));
        emit(c, ldr_x28(wrap->maps[i].temp, FN_SCRATCH0 + i * 8));
    }
}

static void emit_wrapped_plain(EmitCtx *c, uint32_t insn, const RegPlan *plan) {
    VregWrap wrap;
    int n = prepare_vreg_wrap(plan, &wrap);
    if (n <= 0) {
        emit(c, insn);
        return;
    }
    emit_vreg_prologue(c, &wrap);
    emit(c, rewrite_vregs(insn, plan, &wrap));
    emit_vreg_epilogue(c, &wrap);
}

static void emit_mem_redirect(EmitCtx *c, uint32_t insn, unsigned rn, int writeback) {
    if (!c->redirect_low_window || rn == 31) {
        emit(c, insn);
        return;
    }
    uint32_t low_insn = (insn & ~(31u << 5)) | (26u << 5);
    emit(c, 0xd360fc00u | (rn << 5) | 26u); // lsr x26, x<rn>, #32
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
    int n = prepare_vreg_wrap(plan, &wrap);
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

static void emit_reg_offset_mem(EmitCtx *c, uint32_t insn, const RegPlan *plan) {
    if (!c->redirect_low_window) {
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
    unsigned tmp = 9;
    for (unsigned cand = 9; cand <= 15; ++cand) {
        if (!(avoid & (1u << cand))) { tmp = cand; break; }
    }

    if (n > 0) emit_vreg_prologue(c, &wrap);
    emit(c, 0x8b200000u | (rm << 16) | (option << 13) | (shift << 10) | (rn << 5) | 26u);
    emit(c, str_x28(tmp, FN_SCRATCH3));
    emit(c, 0xd360ff40u | tmp);
    emit(c, 0xb5000040u | tmp);
    emit(c, 0x8b1b035au);
    emit(c, ldr_x28(tmp, FN_SCRATCH3));
    uint32_t uimm0 = (rw & 0xc4c0001fu) | 0x39000000u | (26u << 5);
    emit(c, uimm0);
    if (n > 0) emit_vreg_epilogue(c, &wrap);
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

// The target is in x26, and in `target` too.
static void emit_lookup(EmitCtx *c, TargetSrc target, uint32_t final) {
    const unsigned s0 = FN_SCRATCH0 / 8;
    emit(c, 0xa9000000u | s0 << 15 | 17u << 10 | 28u << 5 | 16u);           // stp x16, x17, [x28, #S0]
    emit(c, ldr_x28(16, FN_TABLE_BASE));
    emit(c, ubfx64(17, 26, FN_CODE_SHIFT, FN_TABLE_BITS));
    emit(c, 0xf8607800u | 17u << 16 | 16u << 5 | 16u);                       // ldr x16, [x16, x17, lsl #3]
    emit_lookup_miss(c, 0xb4000000u | 16u);                                  // cbz x16
    emit(c, 0xf9400000u | (FN_PAGE_GUEST / 8) << 10 | 16u << 5 | 17u);       // ldr x17, [x16, #GUEST]
    emit(c, 0xca000000u | 26u << 16 | 17u << 5 | 17u);                       // eor x17, x17, x26
    emit(c, 0x92000000u | logical_imm64(FN_CODE_SHIFT, 66 - FN_CODE_SHIFT) | 17u << 5 | 17u);
    emit_lookup_miss(c, 0xb5000000u | 17u);                                  // cbnz x17
    emit(c, 0xf9400000u | (FN_PAGE_LOOKUP_GEN / 8) << 10 | 16u << 5 | 17u);  // ldr x17, [x16, #LOOKUP_GEN]
    emit(c, ldr_x28(26, FN_SEEN_GEN));
    emit(c, 0xcb000000u | 17u << 16 | 26u << 5 | 26u);                       // sub x26, x26, x17
    size_t rare = c->len;
    emit(c, FN_NOP);
    emit_target(c, target, 1);
    emit(c, ubfx64(17, 26, 2 + FN_OFFSET_GROUP_SHIFT, FN_CODE_SHIFT - 2 - FN_OFFSET_GROUP_SHIFT));
    emit(c, 0x78607800u | 17u << 16 | 16u << 5 | 17u);                       // ldrh w17, [x16, x17, lsl #1]
    emit(c, ubfx64(26, 26, 2, FN_CODE_SHIFT - 2));
    emit(c, 0x8b000000u | 26u << 16 | 16u << 5 | 26u);                       // add x26, x16, x26
    emit(c, 0x39400000u | FN_OFFSET_DELTA_START << 10 | 26u << 5 | 26u);     // ldrb w26, [x26, #DELTA]
    emit(c, 0x0b000000u | 26u << 16 | 17u << 5 | 17u);                       // add w17, w17, w26
    emit(c, 0xf9400000u | (FN_PAGE_SHADOW / 8) << 10 | 16u << 5 | 16u);      // ldr x16, [x16, #SHADOW]
    emit(c, 0x8b000000u | 17u << 16 | 2u << 10 | 16u << 5 | 26u);            // add x26, x16, x17, lsl #2
    emit(c, 0xa9400000u | s0 << 15 | 17u << 10 | 28u << 5 | 16u);           // ldp x16, x17, [x28, #S0]
    emit(c, final);
    // tbnz x26, #63, here
    patch(c, rare, 0xb7f80000u | (((uint32_t)(c->len - rare) & 0x3fffu) << 5) | 26u);
    emit_target(c, target, 1);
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
    emit(c, ldr_x28(26, FN_RET_TOP));
    emit(c, 0x8b000000u | 26u << 16 | 28u << 5 | 26u);                 // add x26, x28, x26
    emit(c, x26_from_x26(0xf9400000u, FN_RET_STACK));                 // ldr x26, [x26, #STACK]
    emit(c, 0xca000000u | reg << 16 | 26u << 5 | 26u);                 // eor x26, x26, xN
    emit(c, 0xaa000000u | reg << 16 | 63u << 10 | 26u << 5 | 26u);     // orr x26, x26, xN, lsl #63
    size_t check = c->len;
    emit(c, FN_NOP);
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

static void add_site(EmitCtx *c, int kind, uint64_t pc, TargetSrc target, uint64_t target_pc) {
    c->sites[c->site_count++] = (SiteStub){
        .hot_idx = (uint32_t)c->len, .guest_word = c->current_guest_word, .kind = (uint8_t)kind,
        .target = target, .pc = pc, .target_pc = target_pc,
    };
    emit(c, FN_NOP); // a branch to the stub (emit_site_stubs)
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
        emit_target(c, site.target, 0);
        emit_lookup(c, site.target, site.kind == SITE_RET ? FN_RET_X26 : FN_BR_X26);
    }
    if (!c->miss_count) return;
    size_t miss = c->len;
    emit_branch_to_bank(c, FN_BANK_MISS);
    for (size_t i = 0; i < c->miss_count; ++i) {
        size_t at = c->misses[i];
        if (at < c->len) c->out[at] |= ((uint32_t)(miss - at) & 0x7ffffu) << 5;
    }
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

    // x26 = the address, redirected as every other access below 4 GiB.
    int slot = vreg_slot(rn);
    if (rn == 31) emit(c, 0x910003fau); // mov x26, sp
    else if (slot >= 0) emit(c, ldr_x28(26, (unsigned)slot * 8));
    else emit(c, mov_reg64(26, rn));
    if (c->redirect_low_window && rn != 31) {
        emit(c, 0xd360ff40u | status); // lsr status, x26, #32
        emit(c, 0xb5000040u | status); // cbnz status, 1f
        emit(c, 0x8b1b035au);          // add x26, x26, x27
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

static void translate_insn(EmitCtx *c, uint32_t insn, uint64_t pc) {
    // The guest's instruction set (insn_isa.h): only for a named baseline.
    if (c->isa && c->isa->enforced) {
        GuestIsaRequirement requirement = aarch64_isa_requirement(insn);
        switch (guest_isa_action(c->isa, &requirement)) {
        case GUEST_ISA_FORBID: emit_trap_insn(c, pc, FN_TRAP_ILLEGAL); return;
        case GUEST_ISA_LEGACY: emit(c, FN_NOP); return; // a hint the guest's CPU does not have
        case GUEST_ISA_EMULATE: emit_lse(c, insn); return;
        case GUEST_ISA_RUN: break;
        }
    }
    unsigned op0 = (insn >> 25) & 0xfu;
    unsigned rd = insn & 31u;
    unsigned rn = (insn >> 5) & 31u;
    unsigned ra = (insn >> 10) & 31u;
    unsigned rm = (insn >> 16) & 31u;
    RegPlan plan = {.count = 0};

    // Group A: Data Processing -- Immediate (op0 = 100x)
    if ((op0 & 0xeu) == 0x8u) {
        if ((insn & 0x1f000000u) == 0x10000000u) {
            if (rd == 31) return;
            uint32_t imm = (((insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3u);
            int64_t off = sign_ext(imm, 21);
            uint64_t addr = (insn & 0x80000000u) ? ((pc & ~(uint64_t)4095u) + (uint64_t)(off * 4096))
                                                 : (pc + (uint64_t)off);
            int slot = vreg_slot(rd);
            if (slot >= 0) {
                emit_mov_imm64(c, 26, addr);
                emit(c, str_x28(26, (unsigned)slot * 8));
            } else {
                emit_mov_imm64(c, rd, addr);
            }
            return;
        }
        if ((insn & 0x1f000000u) == 0x11000000u || (insn & 0x1f800000u) == 0x12000000u) {
            plan_add(&plan, 0, rd, RU_WRITE);
            plan_add(&plan, 5, rn, RU_READ);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        if ((insn & 0x1f800000u) == 0x12800000u) {
            unsigned opc = (insn >> 29) & 3u;
            plan_add(&plan, 0, rd, opc == 3u ? RU_RW : RU_WRITE);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        if ((insn & 0x1f800000u) == 0x13000000u) {
            unsigned opc = (insn >> 29) & 3u;
            plan_add(&plan, 0, rd, opc == 1u ? RU_RW : RU_WRITE);
            plan_add(&plan, 5, rn, RU_READ);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        if ((insn & 0x1f800000u) == 0x13800000u) {
            plan_add(&plan, 0, rd, RU_WRITE);
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 16, rm, RU_READ);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        emit(c, insn);
        return;
    }

    // Group B: Branches, Exception Generating, System (op0 = 101x)
    if ((op0 & 0xeu) == 0xau) {
        if ((insn & 0x7c000000u) == 0x14000000u) {
            uint64_t target = pc + (uint64_t)(sign_ext(insn & 0x03ffffffu, 26) * 4);
            if (insn & 0x80000000u) { // BL
                add_site(c, SITE_BL, pc, (TargetSrc){.slot = -1}, target);
                return;
            }
            if (target - c->guest_page < FN_CODE_SIZE) {
                c->intra[c->intra_count++] = (IntraFixup){
                    .branch_word_idx = (uint32_t)c->len,
                    .target_guest_word = (uint32_t)((target - c->guest_page) / 4),
                    .orig_insn = insn, .kind = 0,
                };
                emit(c, FN_NOP);
            } else {
                emit_cross_branch_stub_ref(c, target);
            }
            return;
        }
        if ((insn & 0xff000000u) == 0x54000000u) { // B.cond, BC.cond
            uint64_t target = pc + (uint64_t)(sign_ext((insn >> 5) & 0x7ffffu, 19) * 4);
            if (target - c->guest_page < FN_CODE_SIZE) {
                c->intra[c->intra_count++] = (IntraFixup){
                    .branch_word_idx = (uint32_t)c->len,
                    .target_guest_word = (uint32_t)((target - c->guest_page) / 4),
                    .orig_insn = insn, .kind = 1,
                };
                emit(c, FN_NOP);
            } else {
                uint32_t inv = (insn & 0xff00001fu) ^ 1u;
                emit(c, inv | (2u << 5));
                emit_cross_branch_stub_ref(c, target);
            }
            return;
        }
        if ((insn & 0x7e000000u) == 0x34000000u) {
            uint64_t target = pc + (uint64_t)(sign_ext((insn >> 5) & 0x7ffffu, 19) * 4);
            uint32_t test_insn = insn;
            int slot = vreg_slot(rd);
            if (slot >= 0) {
                emit(c, ldr_x28(26, (unsigned)slot * 8));
                test_insn = (insn & ~31u) | 26u;
            }
            if (target - c->guest_page < FN_CODE_SIZE) {
                c->intra[c->intra_count++] = (IntraFixup){
                    .branch_word_idx = (uint32_t)c->len,
                    .target_guest_word = (uint32_t)((target - c->guest_page) / 4),
                    .orig_insn = test_insn, .kind = 2,
                };
                emit(c, FN_NOP);
            } else {
                uint32_t inv = (test_insn & 0xff00001fu) ^ (1u << 24);
                emit(c, inv | (2u << 5));
                emit_cross_branch_stub_ref(c, target);
            }
            return;
        }
        if ((insn & 0x7e000000u) == 0x36000000u) {
            uint64_t target = pc + (uint64_t)(sign_ext((insn >> 5) & 0x3fffu, 14) * 4);
            uint32_t test_insn = insn;
            int slot = vreg_slot(rd);
            if (slot >= 0) {
                emit(c, ldr_x28(26, (unsigned)slot * 8));
                test_insn = (insn & ~31u) | 26u;
            }
            uint32_t inv = (test_insn & 0xfff8001fu) ^ (1u << 24);
            emit(c, inv | (2u << 5));
            if (target - c->guest_page < FN_CODE_SIZE) {
                c->intra[c->intra_count++] = (IntraFixup){
                    .branch_word_idx = (uint32_t)c->len,
                    .target_guest_word = (uint32_t)((target - c->guest_page) / 4),
                    .orig_insn = 0x14000000u, .kind = 0,
                };
                emit(c, FN_NOP);
            } else {
                emit_cross_branch_stub_ref(c, target);
            }
            return;
        }
        uint32_t ind = insn & 0xfffffc1fu;
        if (ind == 0xd61f0000u || ind == 0xd63f0000u || ind == 0xd65f0000u) { // BR, BLR, RET
            int slot = vreg_slot(rn);
            TargetSrc target = {.reg = rn, .slot = slot >= 0 ? slot * 8 : -1};
            int kind = ind == 0xd61f0000u ? SITE_BR : ind == 0xd63f0000u ? SITE_BLR : SITE_RET;
            if (kind == SITE_BLR && rn == 30) { // the `bl` takes x30
                emit(c, str_x28(30, FN_BRANCH_TARGET));
                target.slot = FN_BRANCH_TARGET;
            }
            add_site(c, kind, pc, target, 0);
            return;
        }
        if ((insn & 0xffe0001fu) == 0xd4000001u) {
            if (insn == FN_LINUX_SVC) {
                add_site(c, SITE_SVC, pc, (TargetSrc){.slot = -1}, 0);
            } else {
                emit_trap_insn(c, pc, FN_TRAP_RAW_SVC);
            }
            return;
        }
        if ((insn & 0xffe0001fu) == 0xd4200000u || (insn & 0xffe0001fu) == 0xd4400000u) {
            emit_trap_insn(c, pc, FN_TRAP_BRK);
            return;
        }
        if ((insn & 0xffc00000u) == 0xd5000000u) {
            uint32_t sysop = insn & ~31u;
            if (sysop == 0xd53bd040u) {
                if (rd == 31) return;
                int slot = vreg_slot(rd);
                if (slot >= 0) {
                    emit(c, ldr_x28(26, FN_TLS));
                    emit(c, str_x28(26, (unsigned)slot * 8));
                } else {
                    emit(c, ldr_x28(rd, FN_TLS));
                }
                return;
            }
            if (sysop == 0xd51bd040u) {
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
            if (sysop == 0xd53b0020u) {
                if (rd == 31) return;
                int slot = vreg_slot(rd);
                if (slot >= 0) {
                    emit_mov_imm64(c, 26, 0x8004c004u);
                    emit(c, str_x28(26, (unsigned)slot * 8));
                } else {
                    emit_mov_imm64(c, rd, 0x8004c004u);
                }
                return;
            }
            // The CPU ID registers Linux lets user code read (S3_0_C0_C{0..7}_{0..7}), which
            // would trap with SIGILL in user mode on Darwin / Windows ARM64: they read what the
            // guest's CPU model says (abi/cpu_model.h), as AT_HWCAP does.
            uint64_t id_val;
            if (!guest_cpu_aarch64_id_register(c->cpu, sysop, &id_val)) {
                if (rd == 31) return;
                int slot = vreg_slot(rd);
                if (slot >= 0) {
                    emit_mov_imm64(c, 26, id_val);
                    emit(c, str_x28(26, (unsigned)slot * 8));
                } else {
                    emit_mov_imm64(c, rd, id_val);
                }
                return;
            }
            if (sysop == 0xd50b7520u || sysop == 0xd50b7b20u || sysop == 0xd50b7e20u ||
                sysop == 0xd50b7a20u || sysop == 0xd50b7c20u || sysop == 0xd50b7d20u) {
                emit(c, FN_NOP);
                return;
            }
            if (sysop == 0xd50b7420u) {
                int slot = vreg_slot(rd);
                if (slot >= 0) emit(c, ldr_x28(26, (unsigned)slot * 8));
                else if (rd == 31) emit_mov_imm64(c, 26, 0);
                else emit(c, mov_reg64(26, rd));
                if (c->redirect_low_window) {
                    emit(c, str_x28(9, FN_SCRATCH3));
                    emit(c, 0xd360ff49u);
                    emit(c, 0xb5000049u);
                    emit(c, 0x8b1b035au);
                    emit(c, ldr_x28(9, FN_SCRATCH3));
                }
                emit(c, 0xd50b743au); // dc zva, x26
                return;
            }
            if ((insn & 0xfff00000u) == 0xd5300000u) {
                plan_add(&plan, 0, rd, RU_WRITE);
                emit_wrapped_plain(c, insn, &plan);
                return;
            }
            if ((insn & 0xfff00000u) == 0xd5100000u) {
                plan_add(&plan, 0, rd, RU_READ);
                emit_wrapped_plain(c, insn, &plan);
                return;
            }
            emit(c, insn);
            return;
        }
        emit(c, insn);
        return;
    }

    // Group C: Data Processing -- Register (op0 = x101)
    if ((op0 & 0x7u) == 0x5u) {
        if ((insn & 0x1fe00c10u) == 0x1a400000u) {
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 16, rm, RU_READ);
        } else if ((insn & 0x1fe00c10u) == 0x1a400800u) {
            plan_add(&plan, 5, rn, RU_READ);
        } else if ((insn & 0x5fe00000u) == 0x5ac00000u) {
            plan_add(&plan, 0, rd, RU_WRITE);
            plan_add(&plan, 5, rn, RU_READ);
        } else if ((insn & 0x1f000000u) == 0x1b000000u) {
            plan_add(&plan, 0, rd, RU_WRITE);
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 10, ra, RU_READ);
            plan_add(&plan, 16, rm, RU_READ);
        } else {
            plan_add(&plan, 0, rd, RU_WRITE);
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 16, rm, RU_READ);
        }
        emit_wrapped_plain(c, insn, &plan);
        return;
    }

    // Group D: Data Processing -- Scalar FP & AdvSIMD (op0 = x111)
    if ((op0 & 0x7u) == 0x7u) {
        if ((insn & 0x5f20fc00u) == 0x1e200000u) {
            unsigned opc = (insn >> 16) & 7u;
            if (opc == 2u || opc == 3u || opc == 7u) plan_add(&plan, 5, rn, RU_READ);
            else plan_add(&plan, 0, rd, RU_WRITE);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        if ((insn & 0x5f200000u) == 0x1e000000u) {
            unsigned opc = (insn >> 16) & 7u;
            if (opc == 2u || opc == 3u) plan_add(&plan, 5, rn, RU_READ);
            else plan_add(&plan, 0, rd, RU_WRITE);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        if ((insn & 0x9fe0fc00u) == 0x0e000c00u || (insn & 0x9fe0fc00u) == 0x0e001c00u) {
            plan_add(&plan, 5, rn, RU_READ);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        if ((insn & 0x9fe0fc00u) == 0x0e002c00u || (insn & 0x9fe0fc00u) == 0x0e003c00u) {
            plan_add(&plan, 0, rd, RU_WRITE);
            emit_wrapped_plain(c, insn, &plan);
            return;
        }
        emit(c, insn);
        return;
    }

    // Group E: Loads and Stores (op0 = x1x0)
    if ((op0 & 0x5u) == 0x4u) {
        if ((insn & 0x3b000000u) == 0x18000000u) {
            unsigned vec = (insn >> 26) & 1u;
            unsigned opc = insn >> 30;
            if (!vec && opc == 3u) { emit(c, FN_NOP); return; }
            uint64_t gaddr = pc + (uint64_t)(sign_ext((insn >> 5) & 0x7ffffu, 19) * 4);
            uint64_t haddr = (c->redirect_low_window && gaddr < FN_LOW_WINDOW) ? (gaddr + c->fixed_bias) : gaddr;
            static const uint32_t lit_ldr[2][4] = {
                {0xb9400000u, 0xf9400000u, 0xb9800000u, 0},
                {0xbd400000u, 0xfd400000u, 0x3dc00000u, 0},
            };
            uint32_t ldr_op = lit_ldr[vec][opc];
            if (!ldr_op) { emit(c, insn); return; }
            emit_mov_imm64(c, 26, haddr);
            if (!vec) {
                int slot = vreg_slot(rd);
                if (slot >= 0) {
                    emit(c, ldr_op | (26u << 5) | 26u);
                    emit(c, str_x28(26, (unsigned)slot * 8));
                    return;
                }
            }
            emit(c, ldr_op | (26u << 5) | rd);
            return;
        }
        if ((insn & 0x3b000000u) == 0x39000000u) {
            unsigned vec = (insn >> 26) & 1u;
            unsigned size = insn >> 30;
            unsigned opc = (insn >> 22) & 3u;
            if (!vec && size == 3u && opc == 2u) { emit(c, FN_NOP); return; }
            plan_add(&plan, 5, rn, RU_READ);
            if (!vec) plan_add(&plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
            emit_wrapped_mem(c, insn, &plan, rn, 0);
            return;
        }
        if ((insn & 0x3b200000u) == 0x38000000u) {
            unsigned vec = (insn >> 26) & 1u;
            unsigned size = insn >> 30;
            unsigned opc = (insn >> 22) & 3u;
            unsigned mode = (insn >> 10) & 3u;
            if (!vec && size == 3u && opc == 2u && mode == 0u) { emit(c, FN_NOP); return; }
            int wb = (mode == 1u || mode == 3u);
            plan_add(&plan, 5, rn, wb ? RU_RW : RU_READ);
            if (!vec) plan_add(&plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
            emit_wrapped_mem(c, insn, &plan, rn, wb);
            return;
        }
        if ((insn & 0x3b200c00u) == 0x38200800u) {
            unsigned vec = (insn >> 26) & 1u;
            unsigned size = insn >> 30;
            unsigned opc = (insn >> 22) & 3u;
            if (!vec && size == 3u && opc == 2u) { emit(c, FN_NOP); return; }
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 16, rm, RU_READ);
            if (!vec) plan_add(&plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
            emit_reg_offset_mem(c, insn, &plan);
            return;
        }
        if ((insn & 0x3a000000u) == 0x28000000u) {
            unsigned vec = (insn >> 26) & 1u;
            unsigned mode = (insn >> 23) & 3u;
            unsigned is_load = (insn >> 22) & 1u;
            int wb = (mode == 1u || mode == 3u);
            plan_add(&plan, 5, rn, wb ? RU_RW : RU_READ);
            if (!vec) {
                plan_add(&plan, 0, rd, is_load ? RU_WRITE : RU_READ);
                plan_add(&plan, 10, ra, is_load ? RU_WRITE : RU_READ);
            }
            emit_wrapped_mem(c, insn, &plan, rn, wb);
            return;
        }
        if ((insn & 0x3f000000u) == 0x08000000u) {
            if ((insn & 0x3fa07c00u) == 0x08a07c00u) {
                plan_add(&plan, 16, rm, RU_RW);
                plan_add(&plan, 5, rn, RU_READ);
                plan_add(&plan, 0, rd, RU_READ);
                emit_wrapped_mem(c, insn, &plan, rn, 0);
                return;
            }
            if ((insn & 0xbfa07c00u) == 0x08207c00u) {
                // A CASP of the engine's registers cannot be rewritten in place: its LL/SC loop
                // can (the emulation, which works on any host).
                if (vreg_slot(rm) >= 0 || vreg_slot(rm + 1) >= 0 ||
                    vreg_slot(rd) >= 0 || vreg_slot(rd + 1) >= 0) {
                    emit_lse(c, insn);
                    return;
                }
                plan_add(&plan, 5, rn, RU_READ);
                emit_wrapped_mem(c, insn, &plan, rn, 0);
                return;
            }
            unsigned o2 = (insn >> 23) & 1u;
            unsigned is_load = (insn >> 22) & 1u;
            unsigned o1 = (insn >> 21) & 1u;
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 0, rd, is_load ? RU_WRITE : RU_READ);
            if (o1) plan_add(&plan, 10, ra, is_load ? RU_WRITE : RU_READ);
            if (!is_load && !o2) plan_add(&plan, 16, rm, RU_WRITE);
            emit_wrapped_mem(c, insn, &plan, rn, 0);
            return;
        }
        if ((insn & 0x3f200c00u) == 0x38200000u) {
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 0, rd, RU_WRITE);
            if ((insn & 0x3ffffc00u) != 0x38bfc000u) plan_add(&plan, 16, rm, RU_READ);
            emit_wrapped_mem(c, insn, &plan, rn, 0);
            return;
        }
        if ((insn & 0x3f200c00u) == 0x19000000u) {
            unsigned opc = (insn >> 22) & 3u;
            plan_add(&plan, 5, rn, RU_READ);
            plan_add(&plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
            emit_wrapped_mem(c, insn, &plan, rn, 0);
            return;
        }
        if ((insn & 0xbe000000u) == 0x0c000000u) {
            int post = (insn & 0x00800000u) != 0;
            plan_add(&plan, 5, rn, post ? RU_RW : RU_READ);
            if (post && rm != 31u) plan_add(&plan, 16, rm, RU_READ);
            emit_wrapped_mem(c, insn, &plan, rn, post);
            return;
        }
        emit_trap_insn(c, pc, FN_TRAP_UNSUPPORTED);
        return;
    }

    emit(c, insn);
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
        emit(c, 0x8b1b0000u | ((uint32_t)s.rn << 5) | 26u);
        emit(c, s.low_insn);
        if (s.writeback) emit(c, 0xcb1b0340u | (uint32_t)s.rn);
        emit(c, aarch64_encode_b((int64_t)s.resume_word_idx - (int64_t)c->len));
    }
}

static void emit_cross_stubs(EmitCtx *c) {
    for (size_t i = 0; i < c->cross_count; ++i) {
        CrossStub stub = c->cross[i];
        size_t stub_idx = c->len;
        c->out[stub.hot_branch_idx] = aarch64_encode_b((int64_t)stub_idx - (int64_t)stub.hot_branch_idx);
        if (c->immutable) {
            emit(c, str_x28(16, FN_SCRATCH0));
            int64_t adr_delta = ((int64_t)stub.hot_branch_idx - (int64_t)c->len) * 4;
            uint32_t imm = (uint32_t)adr_delta & 0x1fffffu;
            emit(c, 0x10000000u | ((imm & 3u) << 29) | ((imm >> 2) << 5) | 16u);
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
    uint32_t *buf = malloc(FN_MAX_TRANSLATION_WORDS * sizeof(uint32_t));
    IntraFixup *intra = malloc(FN_CODE_WORDS * sizeof(IntraFixup));
    CrossStub *cross = malloc(FN_MAX_STUBS * sizeof(CrossStub));
    LowMemStub *low_mem = malloc(FN_CODE_WORDS * sizeof(LowMemStub));
    // Each guest instruction has at most a low memory stub and a stub of its own (emit_site_stubs).
    AArch64LowStubPC *stub_pcs_tmp = malloc(2 * FN_CODE_WORDS * sizeof(AArch64LowStubPC));
    SiteStub *sites = malloc(FN_CODE_WORDS * sizeof(SiteStub));
    uint32_t *misses = malloc(2 * FN_CODE_WORDS * sizeof(uint32_t));
    if (!buf || !intra || !cross || !low_mem || !stub_pcs_tmp || !sites || !misses) {
        free(buf); free(intra); free(cross); free(low_mem); free(stub_pcs_tmp); free(sites); free(misses);
        return -1;
    }

    EmitCtx ctx = {
        .out = buf, .len = 0, .cap = FN_MAX_TRANSLATION_WORDS,
        .sites = sites, .misses = misses,
        .intra = intra, .intra_count = 0,
        .cross = cross, .cross_count = 0,
        .low_mem = low_mem, .low_mem_count = 0,
        .stub_pcs = stub_pcs_tmp, .stub_pc_count = 0,
        .guest_page = req->guest_page, .bank_base = req->bank_base,
        .shadow_base = req->shadow_base, .fixed_bias = req->fixed_bias,
        .redirect_low_window = req->redirect_low_window, .immutable = req->immutable,
        .overflow = 0, .cpu = req->cpu, .isa = req->isa,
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

    free(intra);
    free(cross);
    free(low_mem);
    free(sites);
    free(misses);
    if (ctx.overflow) {
        free(buf); free(stub_pcs_tmp);
        return -1;
    }

    AArch64OffsetMap offsets = save_word_offsets(ctx.word_offsets);
    AArch64LowStubPC *stub_pcs = ctx.stub_pc_count ? malloc(ctx.stub_pc_count * sizeof(AArch64LowStubPC)) : NULL;
    if ((!offsets.compact && !offsets.words16 && !offsets.words32) || (ctx.stub_pc_count && !stub_pcs)) {
        aarch64_offset_map_free(offsets); free(stub_pcs); free(buf); free(stub_pcs_tmp);
        return -1;
    }
    if (ctx.stub_pc_count) memcpy(stub_pcs, stub_pcs_tmp, ctx.stub_pc_count * sizeof(AArch64LowStubPC));
    free(stub_pcs_tmp);

    *out = (AArch64TranslateResult){
        .code = buf, .code_bytes = ctx.len * 4, .main_code_bytes = main_code_bytes,
        .offsets = offsets, .stub_pcs = stub_pcs, .stub_pc_count = ctx.stub_pc_count,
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

// The x86-64 guest's state for the IR tiers (cpu_state.h).

#include "../../abi/x86_64/user_desc.h"
#include "cpu_state.h"
#include "x87.h"
#include "sse.h"

#include <stdlib.h>
#include <string.h>

static const char *slot_name(uint32_t offset) {
    static const char *const gpr[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    static const char *const xmm[16] = {"xmm0", "xmm1", "xmm2",  "xmm3",  "xmm4",  "xmm5",  "xmm6",  "xmm7",
                                        "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"};
    if (offset - X86_SLOT_GPR(0) < X86_SLOT_GPR(16) - X86_SLOT_GPR(0) && (offset - X86_SLOT_GPR(0)) % 8 == 0)
        return gpr[(offset - X86_SLOT_GPR(0)) / 8];
    if (offset >= X86_SLOT_XMM(0) && offset < X86_SLOT_XMM(16) && (offset - X86_SLOT_XMM(0)) % 16 == 0)
        return xmm[(offset - X86_SLOT_XMM(0)) / 16];
    switch (offset) {
    case X86_SLOT_RIP: return "rip";
    case X86_SLOT_FLAG_Z: return "flag_z";
    case X86_SLOT_FLAG_R: return "flag_r";
    case X86_SLOT_FLAG_A: return "flag_a";
    case X86_SLOT_FLAG_B: return "flag_b";
    case X86_SLOT_CF: return "cf";
    case X86_SLOT_DF: return "df";
    case X86_SLOT_RFLAGS_REST: return "rflags_rest";
    case X86_SLOT_FS_BASE: return "fs_base";
    case X86_SLOT_GS_BASE: return "gs_base";
    case X86_SLOT_MXCSR: return "mxcsr";
    case X86_SLOT_FCW: return "fcw";
    case X86_SLOT_FSW: return "fsw";
    case X86_SLOT_FIP: return "fip";
    case X86_SLOT_XTMP: return "xtmp";
    case X86_SLOT_SCRATCH: return "scratch";
    default: return NULL;
    }
}

// Decode byte i of a fixed permutation once at translation time. Indices
// 0..15 select the old destination, 16..31 the source, and 32 means zero.
static unsigned shuffle_byte(unsigned op, unsigned imm, int memory, unsigned i) {
    unsigned lane = i / 4;
    switch (op) {
    case X86_SSE_SHUFPS: return (i >= 8 ? 16 : 0) + 4 * ((imm >> (2 * lane)) & 3) + i % 4;
    case X86_SSE_SHUFPD: return (i >= 8 ? 16 : 0) + 8 * ((imm >> (i / 8)) & 1) + i % 8;
    case X86_SSE_MOVDDUP: return 16 + i % 8;
    case X86_SSE_MOVSLDUP: case X86_SSE_MOVSHDUP:
        return 16 + (i & 8) + (op == X86_SSE_MOVSHDUP ? 4 : 0) + i % 4;
    case X86_SSE_PSHUFLW: case X86_SSE_PSHUFHW: {
        unsigned base = op == X86_SSE_PSHUFHW ? 8 : 0;
        if ((i & 8) != base) return 16 + i;
        return 16 + base + 2 * ((imm >> (i & 6)) & 3) + i % 2;
    }
    case X86_SSE_PALIGNR: // concatenation is src || dst
        return imm + i >= 32 ? 32 : ((imm + i) ^ 16);
    case X86_SSE_INSERTPS: {
        unsigned from = memory ? 0 : (imm >> 6) & 3;
        if ((imm >> lane) & 1) return 32;
        return lane == ((imm >> 4) & 3) ? 16 + 4 * from + i % 4 : i;
    }
    case X86_SSE_PINSRB: case X86_SSE_PINSRW: case X86_SSE_PINSRD: case X86_SSE_PINSRQ: {
        unsigned size = op == X86_SSE_PINSRB ? 1 : op == X86_SSE_PINSRW ? 2 : op == X86_SSE_PINSRD ? 4 : 8;
        return i / size == imm % (16 / size) ? 16 + i % size : i;
    }
    case X86_SSE_PBLENDW: case X86_SSE_BLENDPS: case X86_SSE_BLENDPD: {
        unsigned size = op == X86_SSE_PBLENDW ? 2 : op == X86_SSE_BLENDPS ? 4 : 8;
        return ((imm >> (i / size)) & 1) ? 16 + i : i;
    }
    default: return 32;
    }
}

// Only regular XMM operations. The lift has already performed any memory
// access (including alignment/fault checks) and staged its value in xtmp.
static int simd_call(uint16_t id, uint64_t desc, uint64_t src, uint64_t imm, IrSimdCall *out) {
    if (id != X86_HELPER_SSE || (desc & X86_SSE_MMX)) return 0;
    // The source and the destination are 16-byte slots: XMM registers, the upper halves of the YMM
    // registers, or the scratch's first ones (where a VEX form stages its operands: lift_avx.c).
    unsigned dst = (unsigned)(desc >> X86_SSE_DST_SHIFT) & X86_SSE_DST_MASK;
    if (dst >= X86_SSE_REG_SCRATCH + 4 || (dst >= 16 && dst < X86_SSE_REG_YMMH)) return 0;
    if (src < X86_SLOT_XMM(0) || src >= X86_SLOT_XMM(X86_SSE_REG_SCRATCH + 4) || (src - X86_SLOT_XMM(0)) % 16 ||
        (src >= X86_SLOT_XMM(16) && src < X86_SLOT_XMM(X86_SSE_REG_YMMH)))
        return 0;
    // VEX's comparison predicates 8..31 are not the inline comparison's
    if ((desc & X86_SSE_VEX) && (imm & 0xff) > 7 && (unsigned)(desc & 0xffff) >= X86_SSE_CMPPS &&
        (unsigned)(desc & 0xffff) <= X86_SSE_CMPSD)
        return 0;
    static const struct {
        IrSimdOp op;
        uint8_t scalar, lane64;
    } ops[X86_SSE_OP_COUNT] = {
#define FLOAT_OP(name)                                   \
        [X86_SSE_##name##PS] = {IR_SIMD_##name, 0, 0},    \
        [X86_SSE_##name##SS] = {IR_SIMD_##name, 1, 0},    \
        [X86_SSE_##name##PD] = {IR_SIMD_##name, 0, 1},    \
        [X86_SSE_##name##SD] = {IR_SIMD_##name, 1, 1}
        FLOAT_OP(ADD), FLOAT_OP(SUB), FLOAT_OP(MUL), FLOAT_OP(DIV),
        FLOAT_OP(MIN), FLOAT_OP(MAX), FLOAT_OP(CMP), FLOAT_OP(SQRT),
#undef FLOAT_OP
        [X86_SSE_DPPS] = {IR_SIMD_DOT, 0, 0}, [X86_SSE_DPPD] = {IR_SIMD_DOT, 0, 1},
        [X86_SSE_CVTSI2SS] = {IR_SIMD_FROM_INT, 1, 0}, [X86_SSE_CVTSI2SD] = {IR_SIMD_FROM_INT, 1, 1},
        [X86_SSE_CVTDQ2PS] = {IR_SIMD_FROM_INT, 0, 0}, [X86_SSE_CVTDQ2PD] = {IR_SIMD_FROM_INT, 0, 1},
        [X86_SSE_CVTSS2SD] = {IR_SIMD_RESIZE, 1, 1}, [X86_SSE_CVTSD2SS] = {IR_SIMD_RESIZE, 1, 0},
        [X86_SSE_CVTPS2PD] = {IR_SIMD_RESIZE, 0, 1}, [X86_SSE_CVTPD2PS] = {IR_SIMD_RESIZE, 0, 0},
        [X86_SSE_CVTSS2SI] = {IR_SIMD_TO_INT, 1, 0}, [X86_SSE_CVTSD2SI] = {IR_SIMD_TO_INT, 1, 1},
        [X86_SSE_CVTTSS2SI] = {IR_SIMD_TO_INT, 1, 0}, [X86_SSE_CVTTSD2SI] = {IR_SIMD_TO_INT, 1, 1},
        [X86_SSE_CVTPS2DQ] = {IR_SIMD_TO_INT, 0, 0}, [X86_SSE_CVTPD2DQ] = {IR_SIMD_TO_INT, 0, 1},
        [X86_SSE_CVTTPS2DQ] = {IR_SIMD_TO_INT, 0, 0}, [X86_SSE_CVTTPD2DQ] = {IR_SIMD_TO_INT, 0, 1},
        [X86_SSE_COMISS] = {IR_SIMD_FLAGS, 1, 0}, [X86_SSE_UCOMISS] = {IR_SIMD_FLAGS, 1, 0},
        [X86_SSE_COMISD] = {IR_SIMD_FLAGS, 1, 1}, [X86_SSE_UCOMISD] = {IR_SIMD_FLAGS, 1, 1},
        [X86_SSE_MOVMSKPS] = {IR_SIMD_MOVEMASK, 0, 0}, [X86_SSE_MOVMSKPD] = {IR_SIMD_MOVEMASK, 0, 1},
#define SHUFFLE(name) [X86_SSE_##name] = {.op = IR_SIMD_SHUFFLE}
        SHUFFLE(SHUFPS), SHUFFLE(SHUFPD), SHUFFLE(INSERTPS),
        SHUFFLE(MOVDDUP), SHUFFLE(MOVSLDUP), SHUFFLE(MOVSHDUP),
        SHUFFLE(PSHUFLW), SHUFFLE(PSHUFHW), SHUFFLE(PALIGNR),
        SHUFFLE(PINSRB), SHUFFLE(PINSRW), SHUFFLE(PINSRD), SHUFFLE(PINSRQ),
        SHUFFLE(PBLENDW), SHUFFLE(BLENDPS), SHUFFLE(BLENDPD),
#undef SHUFFLE
        [X86_SSE_PSHUFB] = {.op = IR_SIMD_SWIZZLE},
        [X86_SSE_BLENDVPS] = {.op = IR_SIMD_BLEND}, [X86_SSE_BLENDVPD] = {.op = IR_SIMD_BLEND},
        [X86_SSE_PBLENDVB] = {.op = IR_SIMD_BLEND},
        [X86_SSE_FMA] = {.op = IR_SIMD_FMA},
        [X86_SSE_AESENC] = {.op = IR_SIMD_AES}, [X86_SSE_AESENCLAST] = {.op = IR_SIMD_AES},
        [X86_SSE_AESDEC] = {.op = IR_SIMD_AES}, [X86_SSE_AESDECLAST] = {.op = IR_SIMD_AES},
        [X86_SSE_AESIMC] = {.op = IR_SIMD_AES},
        [X86_SSE_PCLMULQDQ] = {.op = IR_SIMD_CLMUL},
        [X86_SSE_CRC32] = {.op = IR_SIMD_CRC32},
    };
    unsigned op = (unsigned)(desc & 0xffff);
    if (op >= X86_SSE_OP_COUNT || ops[op].op == IR_SIMD_NONE) return 0;
    if (op == X86_SSE_FMA && !(desc & X86_SSE_VEX)) return 0;
    if (op == X86_SSE_CRC32 && imm != 1 && imm != 2 && imm != 4 && imm != 8) return 0;
    // Arithmetic requires masked exceptions, nearest rounding and sticky PE.
    // Comparisons of ordinary operands need no particular rounding mode.
    *out = (IrSimdCall){
        .op = ops[op].op, .dst = X86_SLOT_XMM(dst), .src = (uint32_t)src,
        .control = X86_SLOT_MXCSR, .mask = 0x7fa0, .expected = 0x1fa0,
        .scalar = ops[op].scalar, .lane64 = ops[op].lane64,
        .int64 = ops[op].scalar && (desc & X86_SSE_W),
        .truncate = op == X86_SSE_CVTTSS2SI || op == X86_SSE_CVTTSD2SI ||
                    op == X86_SSE_CVTTPS2DQ || op == X86_SSE_CVTTPD2DQ,
        .products = (imm >> 4) & 15, .outputs = imm & 15,
        .predicate = imm & 7, .less = 1, .equal = 0x40, .lhs = X86_SLOT_XMM(dst),
    };
    if (out->op == IR_SIMD_FMA) {
        out->scalar = (imm & X86_FMA_SCALAR) != 0;
        out->lane64 = (imm & X86_FMA_DOUBLE) != 0;
        out->mask_reg = X86_SLOT_VEX_THIRD + (desc & X86_SSE_HIGH ? 16u : 0u);
        out->fma_order = (uint8_t)(imm & X86_FMA_ORDER);
        out->fma_kind = (uint8_t)((imm & X86_FMA_KIND) >> 2);
        if (out->fma_order > 2u || out->fma_kind > 5u) return 0;
    } else if (out->op == IR_SIMD_AES) {
        out->aes_kind = (uint8_t)(op - X86_SSE_AESENC);
    } else if (out->op == IR_SIMD_CLMUL) {
        out->clmul_imm = (uint8_t)(imm & 0xffu);
    } else if (out->op == IR_SIMD_CRC32) {
        out->blend_shift = imm == 1 ? 0 : imm == 2 ? 1 : imm == 4 ? 2 : 3;
    }
    if (out->op == IR_SIMD_BLEND) {
        out->mask_reg = desc & X86_SSE_VEX ? X86_SLOT_VEX_THIRD + (desc & X86_SSE_HIGH ? 16u : 0u) : X86_SLOT_XMM(0);
        out->blend_shift = op == X86_SSE_PBLENDVB ? 0 : op == X86_SSE_BLENDVPS ? 2 : 3;
    }
    // PSHUFB ignores bits 4..6. Bit 7 makes the swizzle index out of range.
    if (out->op == IR_SIMD_SWIZZLE) out->index_mask = 0x8f;
    if (out->op == IR_SIMD_SHUFFLE) {
        for (unsigned i = 0; i < 16; ++i) {
            unsigned byte = shuffle_byte(op, (uint8_t)imm, (desc & X86_SSE_MEMORY) != 0, i);
            if (byte == 32) out->clear |= 1u << i;
            else out->lanes[i] = (uint8_t)byte;
        }
    }
    return 1;
}

const IrGuest x86_ir_guest = {
    .name = "x86-64",
    .state_size = sizeof(X86CpuState),
    .pc_offset = X86_SLOT_RIP,
    .slot_name = slot_name,
    .scratch_offset = X86_SLOT_XTMP,
    .scratch_size = sizeof(((X86CpuState *)0)->xtmp) + sizeof(((X86CpuState *)0)->scratch),
    .flags_offset = X86_SLOT_FLAG_Z,
    .flags_size = X86_SLOT_CF + sizeof(uint32_t) - X86_SLOT_FLAG_Z,
    .helpers = x86_ir_helpers,
    .helper_count = X86_HELPER_COUNT,
    .simd_call = simd_call,
    .pinned_offsets = {X86_SLOT_GPR(X86_RSP), X86_SLOT_GPR(X86_RAX), X86_SLOT_GPR(X86_RCX), X86_SLOT_GPR(X86_RDI)},
    .pinned_count = 4,
    .vpinned_offsets = {X86_SLOT_XMM(0),  X86_SLOT_XMM(1),  X86_SLOT_XMM(2),  X86_SLOT_XMM(3),
                        X86_SLOT_YMMH(0), X86_SLOT_YMMH(1), X86_SLOT_YMMH(2), X86_SLOT_YMMH(3)},
    .vpinned_count = 8,
    .stack_offsets = {X86_SLOT_GPR(X86_RSP), X86_SLOT_GPR(X86_RBP)},
    .stack_offset_count = 2,
};
_Static_assert(offsetof(X86CpuState, scratch) == offsetof(X86CpuState, xtmp) + 16, "the scratch is one span");
_Static_assert(X86_SLOT_XMM(X86_SSE_REG_YMMH) == X86_SLOT_YMMH(0) && X86_SLOT_XMM(X86_SSE_REG_XTMP) == X86_SLOT_XTMP &&
                   X86_SLOT_XMM(X86_SSE_REG_SCRATCH) == X86_SLOT_SCRATCH,
               "the 16-byte slots the SSE helper counts as registers");
_Static_assert(X86_SLOT_CF == X86_SLOT_FLAG_Z + 4u * sizeof(uint64_t), "x86 arithmetic flag slots are one contiguous span");

void x86_cpu_state_init(X86CpuState *s, const X86CpuEnv *env) {
    memset(s, 0, sizeof *s);
    s->rflags_rest = X86_FLAGS_FIXED;
    s->selectors[2] = X86_USER_DS;
    uint32_t mxcsr = 0x1f80, mxcsr_mask = 0xffff;
    x86_x87_init(s->fx);
    memcpy(s->fx + X86_FX_MXCSR, &mxcsr, sizeof mxcsr);
    memcpy(s->fx + X86_FX_MXCSR + 4, &mxcsr_mask, sizeof mxcsr_mask);
    x86_cpu_state_set_env(s, env);
}

void x86_cpu_state_set_env(X86CpuState *s, const X86CpuEnv *env) {
    s->env = env;
    s->x87_operands = x86_cpu_vendor(s) == GUEST_CPU_VENDOR_AMD;
}

uint64_t x86_cpu_xsave_features(const GuestCpuModel *cpu, size_t size) {
    uint64_t features = 3; // x87, SSE
    if (cpu && cpu->machine == GUEST_X86_64 && (cpu->words[GUEST_CPU_X86_XCR0] & 4) && size >= X86_CPU_XSAVE_BYTES)
        features |= 4;
    return features;
}

int x86_cpu_state_restore(X86CpuState *s, GuestContext *ctx, unsigned char *xsave, size_t xsave_size,
                          const X86CpuEnv *env, const GuestAbi *abi, const unsigned char *encoded,
                          size_t encoded_size, uint64_t fs_base, uint64_t gs_base) {
    enum { ENOTSUP_ = 95, XSTATE_HDR_OFF = 4 + 18 * 8 };
    x86_cpu_state_init(s, env);
    memset(xsave, 0, xsave_size);
    *ctx = (GuestContext){.xsave = xsave, .xsave_size = xsave_size,
                          .xsave_features = x86_cpu_xsave_features(env ? env->cpu : NULL, xsave_size),
                          .cs = X86_USER_CS, .ss = X86_USER_DS};
    int err = abi->context_decode(ctx, encoded, encoded_size);
    if (err == -ENOTSUP_ && encoded_size >= XSTATE_HDR_OFF + 8 + 512) {
        // Host-side components in XSTATE_BV that the guest's model lacks: keep x87 and SSE alone.
        unsigned char *trimmed = malloc(encoded_size);
        if (trimmed) {
            memcpy(trimmed, encoded, encoded_size);
            memset(trimmed + XSTATE_HDR_OFF, 0, 8);
            err = abi->context_decode(ctx, trimmed, encoded_size);
            free(trimmed);
        }
    }
    if (err) return err;
    // The record has no DS and ES; 32-bit code runs with the user data segment in them.
    if (ctx->cs == X86_USER32_CS) ctx->ds = ctx->es = X86_USER_DS;
    x86_cpu_state_load(s, ctx);
    s->fs_base = fs_base;
    s->gs_base = gs_base;
    return 0;
}

void x86_cpu_set_base(X86CpuState *s, unsigned index, uint64_t base) {
    s->selectors[index] = 0;
    if (index == 4) s->fs_base = base;
    else s->gs_base = base;
}

void x86_cpu_thread_tls(X86CpuState *s, uint64_t tls) {
    if (s->fs_base != tls) x86_cpu_set_base(s, 4, tls);
}

uint64_t x86_cpu_segment(X86CpuState *s, unsigned index, uint16_t selector) {
    uint64_t base = 0;
    int refused = index == 1   ? selector != X86_USER_CS && selector != X86_USER32_CS
                  : index == 2 ? selector != X86_USER_DS
                               : x86_user_desc_base((const uint32_t(*)[3])s->compat_tls, selector, &base) != 0;
    if (!refused) return base;
    uint32_t error = selector & 0xfffcu;
    memcpy(s->scratch, &error, sizeof error);
    return X86_SEGMENT_REFUSED;
}

uint64_t x86_cpu_state_rflags(const X86CpuState *s) {
    uint64_t r = s->flag_r, a = s->flag_a, b = s->flag_b;
    return s->rflags_rest | (s->cf ? X86_FLAG_CF : 0) | (__builtin_parity((unsigned)(r & 0xff)) ? 0 : X86_FLAG_PF) |
           ((a ^ b ^ r) & X86_FLAG_AF) | (s->flag_z ? 0 : X86_FLAG_ZF) | (r >> 63 ? X86_FLAG_SF : 0) |
           (((a ^ r) & (a ^ b)) >> 63 ? X86_FLAG_OF : 0) | (s->df ? X86_FLAG_DF : 0);
}

void x86_cpu_state_set_rflags(X86CpuState *s, uint64_t rflags) {
    s->cf = (rflags & X86_FLAG_CF) != 0;
    // The forms lift_set_flags_bits writes.
    s->flag_z = ~rflags & X86_FLAG_ZF;
    s->flag_r = (rflags & X86_FLAG_SF) << 56 | (~rflags & X86_FLAG_PF);
    s->flag_a = s->flag_r ^ (rflags & X86_FLAG_OF) << 52;
    s->flag_b = (s->flag_r & UINT64_C(1) << 63) | (rflags & X86_FLAG_AF);
    s->df = (rflags & X86_FLAG_DF) != 0;
    s->rflags_rest = (rflags & X86_FLAGS_KEPT) | X86_FLAGS_FIXED;
}

// GuestContext names its registers; the state numbers them.
#define CONTEXT_GPRS(X)                                                                            \
    X(0, rax) X(1, rcx) X(2, rdx) X(3, rbx) X(4, rsp) X(5, rbp) X(6, rsi) X(7, rdi) X(8, r8) X(9, r9) \
    X(10, r10) X(11, r11) X(12, r12) X(13, r13) X(14, r14) X(15, r15)

// x87 and SSE: XSTATE_BV bits 0 and 1; AVX (bit 2): the upper halves of the YMM registers at 576
// in the standard layout.
enum { XSAVE_HEADER = 512, XSAVE_LEGACY_COMPONENTS = 3, XSAVE_AVX = 4, XSAVE_AVX_OFFSET = 576 };

static int has_avx_area(const GuestContext *ctx) {
    return ctx->xsave_size >= XSAVE_AVX_OFFSET + 256 && (ctx->xsave_features & XSAVE_AVX);
}

void x86_cpu_state_save(const X86CpuState *s, GuestContext *ctx) {
#define SAVE_GPR(n, name) ctx->name = s->gpr[n];
    CONTEXT_GPRS(SAVE_GPR)
#undef SAVE_GPR
    ctx->rip = s->rip;
    ctx->rflags = x86_cpu_state_rflags(s);
    ctx->compat_mode = 1;
    ctx->cs = s->compat ? X86_USER32_CS : X86_USER_CS;
    ctx->es = (uint16_t)s->selectors[0], ctx->ss = (uint16_t)s->selectors[2], ctx->ds = (uint16_t)s->selectors[3];
    ctx->fs = (uint16_t)s->selectors[4], ctx->gs = (uint16_t)s->selectors[5];
    memcpy(ctx->compat_tls, s->compat_tls, sizeof s->compat_tls);
    if (ctx->xsave && ctx->xsave_size >= sizeof s->fx) {
        memcpy(ctx->xsave, s->fx, sizeof s->fx);
        x86_x87_export(ctx->xsave);
        if (ctx->xsave_size >= XSAVE_HEADER + 8) {
            uint64_t bv;
            memcpy(&bv, ctx->xsave + XSAVE_HEADER, sizeof bv);
            bv |= XSAVE_LEGACY_COMPONENTS;
            if (has_avx_area(ctx)) {
                // XSAVE's XINUSE: the component is in its initial state when every upper half is zero
                static const unsigned char zero[sizeof s->ymmh] = {0};
                memcpy(ctx->xsave + XSAVE_AVX_OFFSET, s->ymmh, sizeof s->ymmh);
                if (memcmp(s->ymmh, zero, sizeof zero)) bv |= XSAVE_AVX;
                else bv &= ~(uint64_t)XSAVE_AVX;
            }
            memcpy(ctx->xsave + XSAVE_HEADER, &bv, sizeof bv);
        }
    }
}

void x86_cpu_state_load(X86CpuState *s, const GuestContext *ctx) {
#define LOAD_GPR(n, name) s->gpr[n] = ctx->name;
    CONTEXT_GPRS(LOAD_GPR)
#undef LOAD_GPR
    s->compat = ctx->cs == X86_USER32_CS;
    s->rip = s->compat ? (uint32_t)ctx->rip : ctx->rip;
    if (s->compat) s->gpr[X86_RSP] = (uint32_t)s->gpr[X86_RSP];
    s->selectors[0] = ctx->es, s->selectors[2] = X86_USER_DS, s->selectors[3] = ctx->ds;
    s->selectors[4] = ctx->fs, s->selectors[5] = ctx->gs;
    memcpy(s->compat_tls, ctx->compat_tls, sizeof s->compat_tls);
    x86_cpu_state_set_rflags(s, ctx->rflags);
    if (ctx->xsave && ctx->xsave_size >= sizeof s->fx) {
        memcpy(s->fx, ctx->xsave, sizeof s->fx);
        if (ctx->xsave_size >= XSAVE_HEADER + 8) {
            uint64_t bv;
            memcpy(&bv, ctx->xsave + XSAVE_HEADER, sizeof bv);
            if (!(bv & 1)) x86_x87_init(s->fx);
            if (!(bv & 2)) memset(s->fx + X86_FX_XMM, 0, 256);
            if (has_avx_area(ctx) && (bv & XSAVE_AVX)) memcpy(s->ymmh, ctx->xsave + XSAVE_AVX_OFFSET, sizeof s->ymmh);
            else memset(s->ymmh, 0, sizeof s->ymmh);
        }
        x86_x87_normalize(s->fx);
    }
}

// Linux's signals and codes on x86-64, and the exceptions behind them (sigcontext's trapno).
enum {
    SIGILL_ = 4, SIGTRAP_ = 5, SIGBUS_ = 7, SIGFPE_ = 8, SIGSEGV_ = 11,
    ILL_ILLOPN_ = 2, FPE_INTDIV_ = 1, SEGV_MAPERR_ = 1, SEGV_ACCERR_ = 2, BUS_ADRERR_ = 2, TRAP_BRKPT_ = 1,
    SI_KERNEL_ = 0x80,
    FPE_FLTDIV_ = 3, FPE_FLTOVF_ = 4, FPE_FLTUND_ = 5, FPE_FLTRES_ = 6, FPE_FLTINV_ = 7,
    TRAP_DE = 0, TRAP_DB = 1, TRAP_BP = 3, TRAP_OF = 4, TRAP_BR = 5, TRAP_UD = 6, TRAP_SS = 12, TRAP_GP = 13, TRAP_PF = 14,
    TRAP_MF = 16,
    PF_PROT = 1, PF_WRITE = 2, PF_USER = 4, PF_INSTR = 16,
};

// Linux's si_code of #MF (fpu__exception_code): the first of the unmasked exceptions pending, in
// its order.
static uint64_t x87_error_code(const X86CpuState *s) {
    unsigned fcw = (unsigned)(s->fx[0] | s->fx[1] << 8), fsw = (unsigned)(s->fx[2] | s->fx[3] << 8);
    unsigned e = fsw & ~fcw;
    if (e & 0x01) return FPE_FLTINV_;
    if (e & 0x04) return FPE_FLTDIV_;
    if (e & 0x08) return FPE_FLTOVF_;
    if (e & 0x12) return FPE_FLTUND_;
    if (e & 0x20) return FPE_FLTRES_;
    return 0;
}

static void trap(X86CpuState *s, uint64_t signal, uint64_t code, uint64_t addr, uint64_t trapno, uint64_t error) {
    s->exit_kind = X86_EXIT_TRAP;
    s->exit_info[0] = signal;
    s->exit_info[1] = code;
    s->exit_info[2] = addr;
    s->exit_info[3] = trapno | error << 32;
}

void x86_cpu_trap_context(const X86CpuState *s, GuestContext *ctx) {
    enum { RFLAGS_RF = 0x10000 };
    ctx->trapno = s->exit_info[3] & 0xffffffffu;
    ctx->error = s->exit_info[3] >> 32;
    ctx->cr2 = s->exit_info[0] == SIGSEGV_ || s->exit_info[0] == SIGBUS_ ? s->exit_info[2] : 0;
    // The CPU sets RF in the EFLAGS it saves for a fault, not for a trap (past the instruction).
    if (ctx->trapno != TRAP_DB && ctx->trapno != TRAP_BP && ctx->trapno != TRAP_OF) ctx->rflags |= RFLAGS_RF;
}

int x86_cpu_fetch_faulted(const X86CpuState *s) {
    return s->exit_kind == X86_EXIT_TRAP && (uint32_t)s->exit_info[3] == TRAP_PF && (s->exit_info[3] >> 32) & PF_INSTR;
}

// Linux's si_code: SEGV_ACCERR where a mapping covers the address, whatever it allows. The error
// code's P bit is the page table's: set for a mapping the guest may access somehow, not for
// PROT_NONE's, whose pages Linux keeps not present (on an Intel CPU, a mapping that may be read
// but was never touched has it set too: tests/linux/insn_fetch.c).
void x86_cpu_fetch_fault(X86CpuState *s, int access) {
    if (!x86_cpu_fetch_faulted(s)) return;
    s->exit_info[1] = access < 0 ? SEGV_MAPERR_ : SEGV_ACCERR_;
    s->exit_info[3] = TRAP_PF | (uint64_t)(PF_USER | PF_INSTR | (access > 0 ? PF_PROT : 0)) << 32;
}

int x86_cpu_run_block(X86CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem) {
    IrExit exit;
    if (ir_interp_run(in, b, s, mem, &exit)) return -1;
    return x86_cpu_exit(s, &exit);
}

void x86_cpu_misfit(X86CpuState *s, X86Misfits *m, uint64_t blocks) {
    enum { SOON = 48, FIRST = 64, LONGEST = 1 << 16 };
    uint64_t since = blocks - m->last;
    m->last = blocks;
    if (since > (uint64_t)m->held + SOON) m->held = 0;
    else if (m->held < LONGEST) m->held = m->held ? 2 * m->held : FIRST;
    s->x87_hold = m->held;
}

int x86_cpu_exit(X86CpuState *s, const IrExit *e) {
    IrExit exit = *e;
    memset(s->exit_info, 0, sizeof s->exit_info);
    switch ((IrExitKind)exit.kind) {
    case IR_EXIT_JUMP: s->exit_kind = X86_EXIT_MISS; break;
    case IR_EXIT_SYSCALL: s->exit_kind = X86_EXIT_SYSCALL; break;
    case IR_EXIT_FAULT:
        // A non-canonical address is the CPU's #GP before any page is looked at, #SS in the
        // stack's segment (Linux: SIGBUS).
        if (exit.fault != IR_FAULT_GENERAL && exit.stack && (uint64_t)((int64_t)(exit.info << 16) >> 16) != exit.info) {
            trap(s, SIGBUS_, SI_KERNEL_, 0, TRAP_SS, 0);
        } else if (exit.fault == IR_FAULT_BUS) {
            trap(s, SIGBUS_, BUS_ADRERR_, exit.info, TRAP_PF, PF_USER | (exit.write ? PF_WRITE : 0));
        } else if (exit.fault == IR_FAULT_GENERAL || (uint64_t)((int64_t)(exit.info << 16) >> 16) != exit.info) {
            trap(s, SIGSEGV_, SI_KERNEL_, 0, TRAP_GP, 0);
        } else {
            int prot = exit.fault == IR_FAULT_ACCERR;
            trap(s, SIGSEGV_, prot ? SEGV_ACCERR_ : SEGV_MAPERR_, exit.info, TRAP_PF,
                 (prot ? PF_PROT : 0) | (exit.write ? PF_WRITE : 0) | PF_USER);
        }
        break;
    case IR_EXIT_TRAP:
        switch ((IrTrapKind)exit.trap) {
        case IR_TRAP_DIVIDE: trap(s, SIGFPE_, FPE_INTDIV_, exit.pc, TRAP_DE, 0); break;
        case IR_TRAP_BREAKPOINT: // INT3, INT 3, INT 4 and ICEBP, as Linux reports each for a 64-bit process
            if (exit.info == TRAP_OF || exit.info == TRAP_BR) trap(s, SIGSEGV_, SI_KERNEL_, 0, exit.info, 0); // do_error_trap
            else if (exit.info == TRAP_DB) trap(s, SIGTRAP_, TRAP_BRKPT_, exit.pc, TRAP_DB, 0); // exc_debug_user
            else trap(s, SIGTRAP_, SI_KERNEL_, 0, TRAP_BP, 0);
            break;
        // #GP; of INT n, its error code names the IDT entry
        case IR_TRAP_GENERAL: {
            uint32_t selector;
            memcpy(&selector, s->scratch, sizeof selector); // x86_cpu_segment's
            trap(s, SIGSEGV_, SI_KERNEL_, 0, TRAP_GP, exit.info == X86_TRAP_SELECTOR ? selector : exit.info);
            break;
        }
        case IR_TRAP_FETCH:
            // The 16th byte of an instruction whose first 15 do not end it (lift.c): fetched before
            // the length's #GP(0) only by some CPUs, the guest's model's rule, as the block runs.
            if (exit.info - exit.pc == 15 && !guest_cpu_x86_fetches_16th_byte(s->env ? s->env->cpu : NULL))
                trap(s, SIGSEGV_, SI_KERNEL_, 0, TRAP_GP, 0);
            else trap(s, SIGSEGV_, SEGV_MAPERR_, exit.info, TRAP_PF, PF_USER | PF_INSTR);
            break;
        case IR_TRAP_RETRY: case IR_TRAP_ASSUMED: case IR_TRAP_CHANGED: s->exit_kind = X86_EXIT_RETRY; break;
        case IR_TRAP_FLOAT: trap(s, SIGFPE_, x87_error_code(s), exit.pc, TRAP_MF, 0); break;
        default: trap(s, SIGILL_, ILL_ILLOPN_, exit.pc, TRAP_UD, 0); break; // illegal, unimplemented
        }
        break;
    }
    return (int)s->exit_kind;
}

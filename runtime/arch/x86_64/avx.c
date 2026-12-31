// What avx.h says: the permutations across the lanes of a YMM register, the XSAVE family and
// XGETBV, and masked stores, for the front end of lift_avx.c.

#include "avx.h"
#include "cpu_state.h"
#include "sse_internal.h"
#include "x87.h"

#include <string.h>

static uint64_t ld64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
static uint32_t ld32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint8_t *at(X86CpuState *s, uint32_t offset) { return (uint8_t *)s + offset; }

// YMM register r as 32 bytes, and back.
static void ymm_get(X86CpuState *s, unsigned r, uint8_t out[32]) {
    memcpy(out, at(s, X86_SLOT_XMM(r)), 16);
    memcpy(out + 16, s->ymmh[r], 16);
}
static void ymm_set(X86CpuState *s, unsigned r, const uint8_t in[32]) {
    memcpy(at(s, X86_SLOT_XMM(r)), in, 16);
    memcpy(s->ymmh[r], in + 16, 16);
}

// The guest's XCR0 of what the IR has: x87, SSE and AVX where its CPU has them.
static uint64_t xcr0(const X86CpuState *s) {
    const GuestCpuModel *model = s->env ? s->env->cpu : NULL;
    uint64_t v = 7;
    if (model && guest_cpu_x86_xgetbv(model, 0, 7, &v)) return UINT64_MAX;
    return v & 7;
}

// ---- XSAVE, XSAVEOPT, XRSTOR ----------------------------------------------------------------------
// The standard form only (XSAVEC and XSAVES are not x86-64-v3's). XINUSE, which says which
// components are not in their initial configuration, is the IR's: x87 and SSE always in use, AVX
// while an upper half of a YMM register is not zero (what x86_cpu_state_save writes too).

static int avx_in_use(const X86CpuState *s) {
    static const uint8_t zero[sizeof s->ymmh] = {0};
    return memcmp(s->ymmh, zero, sizeof zero) != 0;
}

static uint64_t xsave(X86CpuState *s, unsigned flags, uint64_t rfbm) {
    int rex_w = flags & 1, opt = flags >> 1 & 1;
    uint8_t area[X86_XSAVE_AREA], image[512];
    memcpy(area, s->scratch, sizeof area);
    rfbm &= xcr0(s);
    // FXSAVE's image (x87.c), which the x87 store helper writes to the scratch.
    x86_x87_store_helper.fn(s, X86_X87_FXSAVE | (rex_w ? X86_X87_REX_W : 0), 0, 0);
    memcpy(image, s->scratch, 464);
    uint64_t in_use = 3 | (avx_in_use(s) ? 4 : 0), bv = ld64(area + 512);
    uint64_t write = opt ? rfbm & in_use : rfbm; // XSAVEOPT: not what is in its initial configuration
    if (write & 1) {
        memcpy(area, image, 24);              // FCW .. FDP
        memcpy(area + 32, image + 32, 128); // ST0 .. ST7
    }
    if (rfbm & 6) memcpy(area + 24, image + 24, 8); // MXCSR, MXCSR_MASK
    if (write & 2) memcpy(area + X86_FX_XMM, s->fx + X86_FX_XMM, 256);
    if (write & 4) memcpy(area + X86_XSAVE_AVX, s->ymmh, sizeof s->ymmh);
    bv = (bv & ~rfbm) | (in_use & rfbm);
    memcpy(area + 512, &bv, 8);
    memcpy(s->scratch, area, sizeof area);
    return 1;
}

static void xrstor(X86CpuState *s, unsigned flags, uint64_t rfbm) {
    int rex_w = flags & 1;
    uint8_t area[X86_XSAVE_AREA], xmm[256], mxcsr[4];
    memcpy(area, s->scratch, sizeof area);
    memcpy(xmm, s->fx + X86_FX_XMM, sizeof xmm);
    memcpy(mxcsr, s->fx + X86_FX_MXCSR, 4);
    rfbm &= xcr0(s);
    uint64_t bv = ld64(area + 512);
    if (rfbm & 1) {
        if (bv & 1) x86_x87_helper.fn(s, X86_X87_FXSAVE | 1u << 3 | (rex_w ? X86_X87_REX_W : 0), 0, 0); // FXRSTOR's
        else x86_x87_init(s->fx);
    }
    // FXRSTOR's took the XMM registers and MXCSR too: they are this instruction's own
    memcpy(s->fx + X86_FX_XMM, xmm, sizeof xmm);
    memcpy(s->fx + X86_FX_MXCSR, mxcsr, 4);
    if (rfbm & 2) {
        if (bv & 2) memcpy(s->fx + X86_FX_XMM, area + X86_FX_XMM, 256);
        else memset(s->fx + X86_FX_XMM, 0, 256);
    }
    if (rfbm & 6) memcpy(s->fx + X86_FX_MXCSR, area + X86_FX_MXCSR, 4); // whatever XSTATE_BV says
    if (rfbm & 4) {
        if (bv & 4) memcpy(s->ymmh, area + X86_XSAVE_AVX, sizeof s->ymmh);
        else memset(s->ymmh, 0, sizeof s->ymmh);
    }
}

// ---- Masked stores --------------------------------------------------------------------------------

// The bytes of the 32 at the store's address that it writes (bit i: byte i).
static uint32_t mask_bytes(X86CpuState *s, uint64_t desc) {
    unsigned reg = (unsigned)(desc >> 12) & 15, n = (unsigned)(desc >> 16) & 15, wide = (unsigned)(desc >> 20) & 1;
    uint8_t m[32];
    ymm_get(s, reg, m);
    uint32_t bytes = 0;
    for (unsigned i = 0; i < (wide ? 32u : 16u); i += n)
        if (m[i + n - 1] & 0x80) bytes |= ((1u << n) - 1) << i;
    return bytes;
}

// A window of 32 bytes over the selected bytes [first, last] of the store at addr, each of its
// pages one the store touches: the store's own when it touches its pages (the selected bytes reach
// both, or its 32 bytes are in one), else the end or the start of the one page the selected bytes
// are in.
static uint64_t mask_window(X86CpuState *s, uint64_t desc, uint64_t addr, uint64_t safe) {
    enum { PAGE = 4096 };
    uint32_t bytes = mask_bytes(s, desc);
    if (!bytes) return safe;
    uint64_t first = addr + (unsigned)__builtin_ctz(bytes), last = addr + 31 - (unsigned)__builtin_clz(bytes);
    uint64_t page = first & ~(uint64_t)(PAGE - 1);
    if ((last & ~(uint64_t)(PAGE - 1)) != page) return addr;  // both pages
    if (addr < page) return page;                             // the span starts in the page before
    if (addr + 32 > page + PAGE) return page + PAGE - 32;     // it ends in the page after
    return addr;
}

static uint64_t mask_merge(X86CpuState *s, uint64_t desc, uint64_t addr, uint64_t window) {
    uint32_t bytes = mask_bytes(s, desc);
    uint8_t data[32];
    ymm_get(s, (unsigned)(desc >> 8) & 15, data);
    uint8_t *w = at(s, X86_AVX_SLOT_WINDOW);
    for (unsigned i = 0; i < 32; ++i) {
        uint64_t j = window + i - addr;
        if (j < 32 && (bytes >> j & 1)) w[i] = data[j];
    }
    return bytes != 0;
}

// ---- BMI2, F16C ---------------------------------------------------------------------------------

static uint64_t pdep(uint64_t x, uint64_t mask) {
    uint64_t r = 0;
    for (uint64_t bit = 1; mask; bit <<= 1, mask &= mask - 1)
        if (x & bit) r |= mask & -mask;
    return r;
}
static uint64_t pext(uint64_t x, uint64_t mask) {
    uint64_t r = 0;
    for (uint64_t bit = 1; mask; bit <<= 1, mask &= mask - 1)
        if (x & mask & -mask) r |= bit;
    return r;
}

static void cvtps2ph(X86CpuState *s, uint64_t desc) {
    unsigned src = (unsigned)(desc >> 8) & 15, imm = (unsigned)(desc >> 16) & 0xff, wide = (unsigned)(desc >> 24) & 1;
    uint8_t x[32], *out = at(s, X86_AVX_SLOT_WINDOW);
    ymm_get(s, src, x);
    X86SseFp fp = {ld32(s->fx + X86_FX_MXCSR), 0, 0};
    unsigned rc = imm & 4 ? (fp.mx >> 13) & 3 : imm & 3;
    for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) {
        uint16_t h = x86_sse_single_to_half(&fp, ld32(x + 4 * i), rc);
        memcpy(out + 2 * i, &h, 2);
    }
}

// ---- The helpers ----------------------------------------------------------------------------------

static uint64_t avx(void *state, uint64_t desc, uint64_t x, uint64_t y) {
    (void)y;
    X86CpuState *s = state;
    unsigned dst = (unsigned)(desc >> 8) & 15, imm = (unsigned)(desc >> 16) & 0xff;
    const uint8_t *a = at(s, X86_AVX_SLOT_A), *b = at(s, X86_AVX_SLOT_B);
    uint8_t r[32];
    switch (desc & 0xff) {
    case X86_AVX_PERMD:
        for (unsigned i = 0; i < 8; ++i) memcpy(r + 4 * i, b + 4 * (ld32(a + 4 * i) & 7), 4);
        ymm_set(s, dst, r);
        return 0;
    case X86_AVX_PERMQ:
        for (unsigned i = 0; i < 4; ++i) memcpy(r + 8 * i, b + 8 * (imm >> 2 * i & 3), 8);
        ymm_set(s, dst, r);
        return 0;
    case X86_AVX_XRSTOR: xrstor(s, (unsigned)(desc >> 8), x); return 0;
    default: return 0;
    }
}

static uint64_t avx_scratch(void *state, uint64_t desc, uint64_t x, uint64_t y) {
    X86CpuState *s = state;
    switch (desc & 0xff) {
    case X86_AVX_XSAVE: return xsave(s, (unsigned)(desc >> 8), x);
    case X86_AVX_XGETBV: return x == 0 ? xcr0(s) : UINT64_MAX;
    case X86_AVX_MASK_WINDOW: return mask_window(s, desc, x, y);
    case X86_AVX_MASK_MERGE: return mask_merge(s, desc, x, y);
    case X86_AVX_PDEP: return pdep(x, y);
    case X86_AVX_PEXT: return pext(x, y);
    case X86_AVX_CVTPS2PH: cvtps2ph(s, desc); return 0;
    default: return 0;
    }
}

static const uint64_t x86_helper_fp[] = {X86_HELPER_FP_SPAN, 0};

// What one call touches (IrHelper.touch): the staged operands and the register the descriptor
// names. The XSAVE family, XGETBV and the masked stores do not say: the lists.
static int touch(uint64_t desc, uint64_t x, uint64_t y, IrHelperTouch *t) {
    (void)x, (void)y;
    unsigned dst = (unsigned)(desc >> 8) & 15, nr = 0, nw = 0;
    switch (desc & 0xff) {
    case X86_AVX_PERMD: case X86_AVX_PERMQ:
        if ((desc & 0xff) == X86_AVX_PERMD) t->reads[nr++] = IR_STATE_SPAN(X86_AVX_SLOT_A, 32);
        t->reads[nr++] = IR_STATE_SPAN(X86_AVX_SLOT_B, 32);
        t->writes[nw++] = IR_STATE_SPAN(X86_SLOT_XMM(dst), 16);
        t->writes[nw++] = IR_STATE_SPAN(X86_SLOT_YMMH(dst), 16);
        break;
    default: return 0;
    }
    t->reads[nr] = t->writes[nw] = 0;
    return 1;
}
static int scratch_touch(uint64_t desc, uint64_t x, uint64_t y, IrHelperTouch *t) {
    (void)x, (void)y;
    unsigned src = (unsigned)(desc >> 8) & 15, nr = 0, nw = 0;
    switch (desc & 0xff) {
    case X86_AVX_PDEP: case X86_AVX_PEXT: break; // of their arguments alone
    case X86_AVX_CVTPS2PH:
        t->reads[nr++] = IR_STATE_SPAN(X86_SLOT_XMM(src), 16);
        t->reads[nr++] = IR_STATE_SPAN(X86_SLOT_YMMH(src), 16);
        t->reads[nr++] = IR_STATE_SPAN(offsetof(X86CpuState, fx) + X86_FX_MXCSR, 4);
        t->writes[nw++] = IR_STATE_SPAN(X86_AVX_SLOT_WINDOW, 16);
        break;
    default: return 0;
    }
    t->reads[nr] = t->writes[nw] = 0;
    return 1;
}
const IrHelper x86_avx_helper = {"avx", avx, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, X86_HELPER_AVX, 1, x86_helper_fp, x86_helper_fp,
                                 touch, 1};
const IrHelper x86_avx_scratch_helper = {"avx_scratch", avx_scratch, IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH,
                                         X86_HELPER_AVX_SCRATCH, 1, x86_helper_fp, x86_helper_fp, scratch_touch, 1};

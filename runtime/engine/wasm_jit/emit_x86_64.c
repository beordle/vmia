#include "wasm_jit.h"
#include "atomic_helpers.h"

#include "arch/emit/x86_64_asm.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Fixed callee-saved registers inside every JIT-compiled x86-64 WASM function (System V AMD64):
//   RBX : WasmJitInstance *inst
//   R12 : uint8_t *mem
//   R13 : uint64_t mem_size
//   R14 : uint64_t *locals
//   R15 : uint64_t *vsp
//   RBP : uint64_t *args_res
enum {
    WX_INST = X64_RBX,
    WX_MEM = X64_R12,
    WX_MSZ = X64_R13,
    WX_LOC = X64_R14,
    WX_VSP = X64_R15,
    WX_ARGS = X64_RBP,
};

#ifdef _WIN32
#define X64_ARG0 X64_RCX
#define X64_ARG1 X64_RDX
#define X64_ARG2 X64_R8
#define X64_ARG3 X64_R9
#else
#define X64_ARG0 X64_RDI
#define X64_ARG1 X64_RSI
#define X64_ARG2 X64_RDX
#define X64_ARG3 X64_RCX
#endif

// ---- Runtime C helpers ----------------------------------------------------------------------

static int x64_helper_call_func(WasmJitInstance *inst, uint32_t func_idx, uint64_t *args_res) {
    return wasm_jit_call(inst, func_idx, args_res);
}

static int x64_helper_call_indirect(WasmJitInstance *inst, uint32_t type_idx, uint32_t elem_idx, uint64_t *args_res) {
    if (inst->ext_call_indirect) return inst->ext_call_indirect(inst, type_idx, elem_idx, args_res, inst->import_ctx);
    if (elem_idx >= inst->table_len) {
        inst->last_trap = WASM_TRAP_CALL_INDIRECT_OOB;
        return WASM_TRAP_CALL_INDIRECT_OOB;
    }
    uint32_t fidx = inst->table[elem_idx];
    if (fidx == UINT32_MAX || fidx >= inst->total_funcs) {
        inst->last_trap = WASM_TRAP_CALL_INDIRECT_NULL;
        return WASM_TRAP_CALL_INDIRECT_NULL;
    }
    const WasmFuncType *want = &inst->module->types[type_idx];
    const WasmFuncType *got = &inst->module->types[inst->fn_type_indices[fidx]];
    if (want->param_count != got->param_count || want->result_count != got->result_count ||
        (want->param_count && memcmp(want->params, got->params, want->param_count) != 0) ||
        (want->result_count && memcmp(want->results, got->results, want->result_count) != 0)) {
        inst->last_trap = WASM_TRAP_CALL_INDIRECT_TYPE;
        return WASM_TRAP_CALL_INDIRECT_TYPE;
    }
    return wasm_jit_call(inst, fidx, args_res);
}

static uint64_t x64_helper_clz32(uint64_t v) { uint32_t x = (uint32_t)v; return x ? (uint64_t)__builtin_clz(x) : 32u; }
static uint64_t x64_helper_ctz32(uint64_t v) { uint32_t x = (uint32_t)v; return x ? (uint64_t)__builtin_ctz(x) : 32u; }
static uint64_t x64_helper_pop32(uint64_t v) { return (uint64_t)__builtin_popcount((uint32_t)v); }
static uint64_t x64_helper_clz64(uint64_t v) { return v ? (uint64_t)__builtin_clzll(v) : 64u; }
static uint64_t x64_helper_ctz64(uint64_t v) { return v ? (uint64_t)__builtin_ctzll(v) : 64u; }
static uint64_t x64_helper_pop64(uint64_t v) { return (uint64_t)__builtin_popcountll(v); }

static uint64_t x64_helper_mem_grow(WasmJitInstance *inst, uint32_t delta) {
    return (uint64_t)wasm_jit_memory_grow(inst, delta);
}

static int x64_helper_mem_copy(WasmJitInstance *inst, uint32_t dst, uint32_t src, uint32_t len) {
    if ((uint64_t)dst + (uint64_t)len > inst->mem_size || (uint64_t)src + (uint64_t)len > inst->mem_size) {
        inst->last_trap = WASM_TRAP_MEM_OOB;
        return WASM_TRAP_MEM_OOB;
    }
    if (len > 0) memmove(inst->mem + dst, inst->mem + src, len);
    return 0;
}

static int x64_helper_mem_fill(WasmJitInstance *inst, uint32_t dst, uint32_t val, uint32_t len) {
    if ((uint64_t)dst + (uint64_t)len > inst->mem_size) {
        inst->last_trap = WASM_TRAP_MEM_OOB;
        return WASM_TRAP_MEM_OOB;
    }
    if (len > 0) memset(inst->mem + dst, (int)(val & 0xffu), len);
    return 0;
}

static void x64_helper_atomic_op(WasmJitInstance *inst, uint32_t sub, uint64_t ea, uint64_t *vals) {
    if (sub == 0x03u) {
        wasm_atomic_fence_impl();
    } else if (sub == 0x00u) {
        vals[0] = inst->ext_atomic_notify
            ? (uint64_t)inst->ext_atomic_notify(inst, (uint32_t)ea, (uint32_t)vals[0], inst->import_ctx)
            : 0u;
    } else if (sub == 0x01u || sub == 0x02u) {
        vals[0] = inst->ext_atomic_wait
            ? (uint64_t)(uint32_t)inst->ext_atomic_wait(inst, (uint32_t)ea, vals[0], (int64_t)vals[1],
                                                        sub == 0x02u, inst->import_ctx)
            : 1u;
    } else if (sub >= 0x10u && sub <= 0x16u) {
        vals[0] = wasm_atomic_load_impl(inst->mem, ea, sub);
    } else if (sub >= 0x17u && sub <= 0x1du) {
        wasm_atomic_store_impl(inst->mem, ea, sub, vals[0]);
    } else if (sub >= 0x1eu && sub <= 0x47u) {
        vals[0] = wasm_atomic_rmw_impl(inst->mem, ea, sub, vals[0]);
    } else if (sub >= 0x48u && sub <= 0x4eu) {
        vals[0] = wasm_atomic_cmpxchg_impl(inst->mem, ea, sub, vals[0], vals[1]);
    }
}

static uint64_t x64_helper_fp_unop(uint32_t op, uint64_t a) {
    if (op >= 0x8b && op <= 0x90) {
        uint32_t w = (uint32_t)a;
        if (op == 0x8b) return w & 0x7fffffffu;
        if (op == 0x8c) return w ^ 0x80000000u;
        float f;
        memcpy(&f, &w, 4);
        if (op == 0x8d) f = ceilf(f);
        else if (op == 0x8e) f = floorf(f);
        else if (op == 0x8f) f = truncf(f);
        else f = nearbyintf(f);
        memcpy(&w, &f, 4);
        return w;
    }
    if (op == 0x99) return a & UINT64_C(0x7fffffffffffffff);
    if (op == 0x9a) return a ^ UINT64_C(0x8000000000000000);
    double d;
    memcpy(&d, &a, 8);
    if (op == 0x9b) d = ceil(d);
    else if (op == 0x9c) d = floor(d);
    else if (op == 0x9d) d = trunc(d);
    else d = nearbyint(d);
    uint64_t r;
    memcpy(&r, &d, 8);
    return r;
}

static uint64_t x64_helper_fp_binop(uint32_t op, uint64_t a, uint64_t b) {
    if (op == 0x96 || op == 0x97 || op == 0x98) {
        uint32_t wa = (uint32_t)a, wb = (uint32_t)b, wr;
        float fa, fb, fr;
        memcpy(&fa, &wa, 4);
        memcpy(&fb, &wb, 4);
        if (op == 0x98) fr = copysignf(fa, fb);
        else if (isnan(fa) || isnan(fb)) fr = NAN;
        else if (op == 0x96) fr = (fa == 0.0f && fb == 0.0f) ? (signbit(fa) ? fa : fb) : (fa < fb ? fa : fb);
        else fr = (fa == 0.0f && fb == 0.0f) ? (signbit(fa) ? fb : fa) : (fa > fb ? fa : fb);
        memcpy(&wr, &fr, 4);
        return wr;
    }
    double da, db, dr;
    memcpy(&da, &a, 8);
    memcpy(&db, &b, 8);
    if (op == 0xa6) dr = copysign(da, db);
    else if (isnan(da) || isnan(db)) dr = (double)NAN;
    else if (op == 0xa4) dr = (da == 0.0 && db == 0.0) ? (signbit(da) ? da : db) : (da < db ? da : db);
    else dr = (da == 0.0 && db == 0.0) ? (signbit(da) ? db : da) : (da > db ? da : db);
    uint64_t r;
    memcpy(&r, &dr, 8);
    return r;
}

static uint64_t x64_helper_u2fp(uint32_t op, uint64_t v) {
    if (op == 0xb3) { float f = (float)(uint32_t)v; uint32_t w; memcpy(&w, &f, 4); return w; }
    if (op == 0xb5) { float f = (float)v; uint32_t w; memcpy(&w, &f, 4); return w; }
    if (op == 0xb8) { double d = (double)(uint32_t)v; uint64_t w; memcpy(&w, &d, 8); return w; }
    double d = (double)v; uint64_t w; memcpy(&w, &d, 8); return w;
}

static int x64_helper_trunc_trap(uint32_t op, uint64_t bits, uint64_t *out) {
    int fp64 = (op == 0xaa || op == 0xab || op == 0xb0 || op == 0xb1);
    double d;
    if (!fp64) {
        uint32_t w = (uint32_t)bits;
        float f;
        memcpy(&f, &w, 4);
        d = (double)f;
    } else {
        memcpy(&d, &bits, 8);
    }
    if (isnan(d) || isinf(d)) return WASM_TRAP_INT_OVERFLOW;
    double td = trunc(d);
    switch (op) {
    case 0xa8: case 0xaa:
        if (td < -2147483648.0 || td >= 2147483648.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint32_t)(int32_t)td;
        return 0;
    case 0xa9: case 0xab:
        if (td < 0.0 || td >= 4294967296.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint32_t)td;
        return 0;
    case 0xae: case 0xb0:
        if (td < -9223372036854775808.0 || td >= 9223372036854775808.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint64_t)(int64_t)td;
        return 0;
    default:
        if (td < 0.0 || td >= 18446744073709551616.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint64_t)td;
        return 0;
    }
}

static uint64_t x64_helper_trunc_sat(uint32_t subop, uint64_t bits) {
    double d;
    if (subop == 0 || subop == 1 || subop == 4 || subop == 5) {
        uint32_t w = (uint32_t)bits;
        float f;
        memcpy(&f, &w, 4);
        d = (double)f;
    } else {
        memcpy(&d, &bits, 8);
    }
    if (isnan(d)) return 0;
    switch (subop) {
    case 0: case 2:
        if (d >= 2147483648.0) return 0x7fffffffu;
        if (d <= -2147483648.0) return 0x80000000u;
        return (uint32_t)(int32_t)d;
    case 1: case 3:
        if (d >= 4294967296.0) return 0xffffffffu;
        if (d <= 0.0) return 0;
        return (uint32_t)d;
    case 4: case 6:
        if (d >= 9223372036854775808.0) return (uint64_t)INT64_MAX;
        if (d <= -9223372036854775808.0) return UINT64_C(1) << 63;
        return (uint64_t)(int64_t)d;
    default:
        if (d >= 18446744073709551616.0) return UINT64_MAX;
        if (d <= 0.0) return 0;
        return (uint64_t)d;
    }
}

// ---- Bytecode reader & control stack --------------------------------------------------------

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} XBc;

static int xbc_u8(XBc *r, uint8_t *out) { if (r->p >= r->end) return -1; *out = *r->p++; return 0; }
static int xbc_u32(XBc *r, uint32_t *out) {
    uint32_t v = 0; unsigned s = 0;
    for (int i = 0; i < 5; ++i) {
        uint8_t b; if (xbc_u8(r, &b) != 0) return -1;
        v |= (uint32_t)(b & 0x7fu) << s;
        if (!(b & 0x80u)) { *out = v; return 0; }
        s += 7;
    }
    return -1;
}
static int xbc_i32(XBc *r, int32_t *out) {
    uint32_t v = 0; unsigned s = 0; uint8_t b = 0;
    for (int i = 0; i < 5; ++i) {
        if (xbc_u8(r, &b) != 0) return -1;
        v |= (uint32_t)(b & 0x7fu) << s; s += 7;
        if (!(b & 0x80u)) { if (s < 32 && (b & 0x40u)) v |= (~0u << s); *out = (int32_t)v; return 0; }
    }
    return -1;
}
static int xbc_i64(XBc *r, int64_t *out) {
    uint64_t v = 0; unsigned s = 0; uint8_t b = 0;
    for (int i = 0; i < 10; ++i) {
        if (xbc_u8(r, &b) != 0) return -1;
        v |= (uint64_t)(b & 0x7fu) << s; s += 7;
        if (!(b & 0x80u)) { if (s < 64 && (b & 0x40u)) v |= (~UINT64_C(0) << s); *out = (int64_t)v; return 0; }
    }
    return -1;
}

typedef enum { XCTRL_FUNC = 0, XCTRL_BLOCK, XCTRL_LOOP, XCTRL_IF } XCtrlKind;

typedef struct {
    XCtrlKind kind;
    uint32_t param_arity, result_arity, base_depth;
    size_t start_pos;
    X64Fixup else_fx;
    int has_else, unreachable;
    X64Fixup *end_fxs;
    size_t end_len, end_cap;
} XCtrlFrame;

typedef enum { XVS_REG = 0, XVS_CONST, XVS_LOCAL } XVSlotKind;
typedef struct {
    XVSlotKind kind;
    uint8_t reg;
    uint32_t local_idx;
    uint64_t imm;
} XVSlot;

#define XVSTK_MAX 32
static const uint8_t k_xvregs[4] = {X64_R8, X64_R9, X64_RDI, X64_RSI};

enum {
    XHLP_CALL_FUNC = 0,
    XHLP_CALL_INDIRECT = 1,
    XHLP_MEM_GROW = 2,
    XHLP_MEM_COPY = 3,
    XHLP_MEM_FILL = 4,
    XHLP_ATOMIC_OP = 5,
    XHLP_FP_UNOP = 6,
    XHLP_FP_BINOP = 7,
    XHLP_U2FP = 8,
    XHLP_TRUNC_TRAP = 9,
    XHLP_TRUNC_SAT = 10,
    XHLP_CLZ32 = 11,
    XHLP_CTZ32 = 12,
    XHLP_POP32 = 13,
    XHLP_CLZ64 = 14,
    XHLP_CTZ64 = 15,
    XHLP_POP64 = 16,
    XHLP_COUNT = 17,
};

const uintptr_t *wasm_jit_x64_helpers(void) {
    static const uintptr_t tbl[XHLP_COUNT] = {
        [XHLP_CALL_FUNC] = (uintptr_t)&x64_helper_call_func,
        [XHLP_CALL_INDIRECT] = (uintptr_t)&x64_helper_call_indirect,
        [XHLP_MEM_GROW] = (uintptr_t)&x64_helper_mem_grow,
        [XHLP_MEM_COPY] = (uintptr_t)&x64_helper_mem_copy,
        [XHLP_MEM_FILL] = (uintptr_t)&x64_helper_mem_fill,
        [XHLP_ATOMIC_OP] = (uintptr_t)&x64_helper_atomic_op,
        [XHLP_FP_UNOP] = (uintptr_t)&x64_helper_fp_unop,
        [XHLP_FP_BINOP] = (uintptr_t)&x64_helper_fp_binop,
        [XHLP_U2FP] = (uintptr_t)&x64_helper_u2fp,
        [XHLP_TRUNC_TRAP] = (uintptr_t)&x64_helper_trunc_trap,
        [XHLP_TRUNC_SAT] = (uintptr_t)&x64_helper_trunc_sat,
        [XHLP_CLZ32] = (uintptr_t)&x64_helper_clz32,
        [XHLP_CTZ32] = (uintptr_t)&x64_helper_ctz32,
        [XHLP_POP32] = (uintptr_t)&x64_helper_pop32,
        [XHLP_CLZ64] = (uintptr_t)&x64_helper_clz64,
        [XHLP_CTZ64] = (uintptr_t)&x64_helper_ctz64,
        [XHLP_POP64] = (uintptr_t)&x64_helper_pop64,
    };
    return tbl;
}

typedef struct {
    size_t call_pos; // byte offset of 0xE8 (call rel32)
    uint32_t target_def_idx;
} XAotCallSite;

typedef struct {
    XAotCallSite *sites;
    size_t len, cap;
} XAotCallList;

static void xaot_call_push(XAotCallList *cl, size_t call_pos, uint32_t target_def_idx, int *err) {
    if (*err || !cl) return;
    if (cl->len == cl->cap) {
        size_t nc = cl->cap ? cl->cap * 2 : 64;
        XAotCallSite *p = (XAotCallSite *)realloc(cl->sites, nc * sizeof(*p));
        if (!p) { *err = 1; return; }
        cl->sites = p; cl->cap = nc;
    }
    cl->sites[cl->len++] = (XAotCallSite){call_pos, target_def_idx};
}

typedef struct {
    const WasmJitModule *mod;
    X64Buf *b;
    XAotCallList *aot_calls;
    uint32_t nlocals, result_count, depth;
    XVSlot vstk[XVSTK_MAX];
    uint32_t vlen;
    uint32_t vreg_used;
    XCtrlFrame *ctrl; size_t ctrl_len, ctrl_cap;
    X64Fixup *ret_fxs; size_t ret_len, ret_cap;
    X64Fixup *trap_fxs; size_t trap_len, trap_cap;
    int err;
} XFnComp;

static void xfx_push(X64Fixup **arr, size_t *len, size_t *cap, X64Fixup fx, int *err) {
    if (*err) return;
    if (*len == *cap) {
        size_t nc = *cap ? *cap * 2 : 16;
        X64Fixup *p = (X64Fixup *)realloc(*arr, nc * sizeof(*p));
        if (!p) { *err = 1; return; }
        *arr = p; *cap = nc;
    }
    (*arr)[(*len)++] = fx;
}

static XCtrlFrame *xctrl_push(XFnComp *fc, XCtrlKind kind, uint32_t pa, uint32_t ra) {
    if (fc->ctrl_len == fc->ctrl_cap) {
        size_t nc = fc->ctrl_cap ? fc->ctrl_cap * 2 : 32;
        XCtrlFrame *p = (XCtrlFrame *)realloc(fc->ctrl, nc * sizeof(*p));
        if (!p) { fc->err = 1; return NULL; }
        fc->ctrl = p; fc->ctrl_cap = nc;
    }
    XCtrlFrame *f = &fc->ctrl[fc->ctrl_len++];
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->param_arity = pa;
    f->result_arity = ra;
    f->base_depth = fc->depth >= pa ? fc->depth - pa : 0;
    f->start_pos = x64_pos(fc->b);
    return f;
}

static int xvreg_idx(unsigned reg) {
    for (int i = 0; i < 4; ++i) if (k_xvregs[i] == reg) return i;
    return -1;
}

static void xvfree_reg(XFnComp *fc, unsigned reg) {
    int idx = xvreg_idx(reg);
    if (idx >= 0) fc->vreg_used &= ~(1u << idx);
}

static void xvemit_slot_to_reg(XFnComp *fc, XVSlot s, unsigned dst) {
    if (s.kind == XVS_REG) {
        if (s.reg != dst) x64_mov_rr(fc->b, 1, dst, s.reg);
    } else if (s.kind == XVS_CONST) {
        if (s.imm <= 0xffffffffull) x64_mov_ri32(fc->b, dst, (uint32_t)s.imm);
        else x64_mov_ri64(fc->b, dst, s.imm);
    } else {
        x64_load_disp(fc->b, 3, dst, WX_LOC, (int32_t)(s.local_idx * 8u));
    }
}

static void xvspill_bottom(XFnComp *fc) {
    if (fc->vlen == 0) return;
    XVSlot s = fc->vstk[0];
    if (s.kind == XVS_REG) {
        x64_store_disp(fc->b, 3, WX_VSP, 0, s.reg);
        xvfree_reg(fc, s.reg);
    } else {
        xvemit_slot_to_reg(fc, s, X64_R10);
        x64_store_disp(fc->b, 3, WX_VSP, 0, X64_R10);
    }
    x64_add_ri(fc->b, 1, WX_VSP, 8);
    for (uint32_t i = 1; i < fc->vlen; ++i) fc->vstk[i - 1] = fc->vstk[i];
    fc->vlen--;
}

static unsigned xvalloc_reg(XFnComp *fc) {
    for (int i = 0; i < 4; ++i) {
        if (!(fc->vreg_used & (1u << i))) {
            fc->vreg_used |= (1u << i);
            return k_xvregs[i];
        }
    }
    while (fc->vlen > 0) {
        int was_reg = (fc->vstk[0].kind == XVS_REG);
        xvspill_bottom(fc);
        if (was_reg) {
            for (int i = 0; i < 4; ++i) {
                if (!(fc->vreg_used & (1u << i))) {
                    fc->vreg_used |= (1u << i);
                    return k_xvregs[i];
                }
            }
        }
    }
    return k_xvregs[0];
}

static void xvflush_all(XFnComp *fc) {
    if (fc->vlen == 0) return;
    for (uint32_t i = 0; i < fc->vlen; ++i) {
        XVSlot s = fc->vstk[i];
        if (s.kind == XVS_REG) {
            x64_store_disp(fc->b, 3, WX_VSP, (int32_t)(i * 8u), s.reg);
        } else {
            xvemit_slot_to_reg(fc, s, X64_R10);
            x64_store_disp(fc->b, 3, WX_VSP, (int32_t)(i * 8u), X64_R10);
        }
    }
    x64_add_ri(fc->b, 1, WX_VSP, (int32_t)(fc->vlen * 8u));
    fc->vlen = 0;
    fc->vreg_used = 0;
}

static void xvpush_slot(XFnComp *fc, XVSlot s) {
    if (fc->vlen >= XVSTK_MAX) xvspill_bottom(fc);
    fc->vstk[fc->vlen++] = s;
    fc->depth++;
}

static void xvpush_const(XFnComp *fc, uint64_t imm) {
    xvpush_slot(fc, (XVSlot){.kind = XVS_CONST, .imm = imm});
}

static void xvpush_local(XFnComp *fc, uint32_t idx) {
    xvpush_slot(fc, (XVSlot){.kind = XVS_LOCAL, .local_idx = idx});
}

static void xvmaterialize_local(XFnComp *fc, uint32_t idx) {
    for (uint32_t i = 0; i < fc->vlen; ++i) {
        if (fc->vstk[i].kind == XVS_LOCAL && fc->vstk[i].local_idx == idx) {
            unsigned r = xvalloc_reg(fc);
            x64_load_disp(fc->b, 3, r, WX_LOC, (int32_t)(idx * 8u));
            fc->vstk[i] = (XVSlot){.kind = XVS_REG, .reg = (uint8_t)r};
        }
    }
}

static void xemit_push(XFnComp *fc, unsigned reg) {
    unsigned dst = xvalloc_reg(fc);
    if (dst != reg) x64_mov_rr(fc->b, 1, dst, reg);
    xvpush_slot(fc, (XVSlot){.kind = XVS_REG, .reg = (uint8_t)dst});
}

static void xemit_pop(XFnComp *fc, unsigned reg) {
    if (fc->depth > 0) fc->depth--;
    if (fc->vlen > 0) {
        XVSlot s = fc->vstk[--fc->vlen];
        if (s.kind == XVS_REG) {
            if (s.reg != reg) x64_mov_rr(fc->b, 1, reg, s.reg);
            xvfree_reg(fc, s.reg);
        } else {
            xvemit_slot_to_reg(fc, s, reg);
        }
        return;
    }
    x64_sub_ri(fc->b, 1, WX_VSP, 8);
    x64_load_disp(fc->b, 3, reg, WX_VSP, 0);
}

static unsigned xvpop_any(XFnComp *fc, unsigned fallback) {
    if (fc->depth > 0) fc->depth--;
    if (fc->vlen > 0) {
        XVSlot s = fc->vstk[--fc->vlen];
        if (s.kind == XVS_REG) {
            xvfree_reg(fc, s.reg);
            return s.reg;
        }
        xvemit_slot_to_reg(fc, s, fallback);
        return fallback;
    }
    x64_sub_ri(fc->b, 1, WX_VSP, 8);
    x64_load_disp(fc->b, 3, fallback, WX_VSP, 0);
    return fallback;
}

static void xvdrop(XFnComp *fc) {
    if (fc->depth > 0) fc->depth--;
    if (fc->vlen > 0) {
        XVSlot s = fc->vstk[--fc->vlen];
        if (s.kind == XVS_REG) xvfree_reg(fc, s.reg);
        return;
    }
    x64_sub_ri(fc->b, 1, WX_VSP, 8);
}

static void xemit_set_vsp(XFnComp *fc, uint32_t depth) {
    fc->vlen = 0;
    fc->vreg_used = 0;
    x64_lea_disp(fc->b, WX_VSP, WX_LOC, (int32_t)((fc->nlocals + depth) * 8u));
}

static void xemit_reload_mem(XFnComp *fc) {
    x64_load_disp(fc->b, 3, WX_MEM, WX_INST, (int32_t)offsetof(WasmJitInstance, mem));
    x64_load_disp(fc->b, 3, WX_MSZ, WX_INST, (int32_t)offsetof(WasmJitInstance, mem_size));
}

static void xemit_trap(XFnComp *fc, WasmTrap trap) {
    x64_mov_ri32(fc->b, X64_RAX, (uint32_t)trap);
    x64_store_disp(fc->b, 2, WX_INST, (int32_t)offsetof(WasmJitInstance, last_trap), X64_RAX);
    xfx_push(&fc->trap_fxs, &fc->trap_len, &fc->trap_cap, x64_jmp_placeholder(fc->b), &fc->err);
}

static void xemit_branch_to(XFnComp *fc, uint32_t rel_depth) {
    if (rel_depth >= fc->ctrl_len) { fc->err = 1; return; }
    XCtrlFrame *t = &fc->ctrl[fc->ctrl_len - 1 - rel_depth];
    uint32_t arity = (t->kind == XCTRL_LOOP) ? t->param_arity : t->result_arity;
    if (arity == 1) {
        x64_sub_ri(fc->b, 1, WX_VSP, 8);
        x64_load_disp(fc->b, 3, X64_RAX, WX_VSP, 0);
        xemit_set_vsp(fc, t->base_depth);
        x64_store_disp(fc->b, 3, WX_VSP, 0, X64_RAX);
        x64_add_ri(fc->b, 1, WX_VSP, 8);
    } else if (arity == 0) {
        xemit_set_vsp(fc, t->base_depth);
    } else {
        x64_lea_disp(fc->b, X64_RDX, WX_VSP, -(int32_t)(arity * 8u));
        xemit_set_vsp(fc, t->base_depth);
        for (uint32_t k = 0; k < arity; ++k) {
            x64_load_disp(fc->b, 3, X64_RAX, X64_RDX, (int32_t)(k * 8u));
            x64_store_disp(fc->b, 3, WX_VSP, 0, X64_RAX);
            x64_add_ri(fc->b, 1, WX_VSP, 8);
        }
    }
    if (t->kind == XCTRL_LOOP) x64_jmp_to(fc->b, t->start_pos);
    else if (t->kind == XCTRL_FUNC) xfx_push(&fc->ret_fxs, &fc->ret_len, &fc->ret_cap, x64_jmp_placeholder(fc->b), &fc->err);
    else xfx_push(&t->end_fxs, &t->end_len, &t->end_cap, x64_jmp_placeholder(fc->b), &fc->err);
}

static void xemit_mem_ea(XFnComp *fc, uint32_t offset, uint32_t width) {
    // Pops i32 addr -> 64-bit ea in RAX; traps WASM_TRAP_MEM_OOB if ea + width > WX_MSZ.
    unsigned ra = xvpop_any(fc, X64_RAX);
    x64_mov_rr(fc->b, 0, X64_RAX, ra); // zero-extend to 64-bit
    if (offset > 0) {
        if (offset <= 0x7fffffffu) {
            x64_lea_disp(fc->b, X64_RAX, X64_RAX, (int32_t)offset);
        } else {
            x64_mov_ri64(fc->b, X64_RCX, offset);
            x64_add_rr(fc->b, 1, X64_RAX, X64_RCX);
        }
    }
    if (fc->mod->use_guard_pages) return;
    x64_lea_disp(fc->b, X64_RCX, X64_RAX, (int32_t)width);
    x64_cmp_rr(fc->b, 1, X64_RCX, WX_MSZ);
    X64Fixup ok = x64_jcc_placeholder(fc->b, X64_BE);
    xemit_trap(fc, WASM_TRAP_MEM_OOB);
    x64_patch_fixup(fc->b, ok, x64_pos(fc->b));
}

static void x64_movdqu_load_sib(X64Buf *b, unsigned xmm, unsigned base, unsigned idx) {
    x64_u8(b, 0xf3u);
    x64_rex(b, 0, xmm, idx, base, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x6fu);
    x64_modrm_sib(b, xmm, base, idx);
}
static void x64_movdqu_store_sib(X64Buf *b, unsigned base, unsigned idx, unsigned xmm) {
    x64_u8(b, 0xf3u);
    x64_rex(b, 0, xmm, idx, base, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x7fu);
    x64_modrm_sib(b, xmm, base, idx);
}
static void x64_sse_rr(X64Buf *b, uint8_t pfx, uint8_t op, unsigned dst, unsigned src) {
    if (pfx) x64_u8(b, pfx);
    x64_rex(b, 0, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, op);
    x64_modrm_reg(b, dst, src);
}
static void x64_sse38_rr(X64Buf *b, uint8_t op, unsigned dst, unsigned src) {
    x64_u8(b, 0x66u);
    x64_rex(b, 0, dst, 0, src, 0);
    x64_u8(b, 0x0fu); x64_u8(b, 0x38u); x64_u8(b, op);
    x64_modrm_reg(b, dst, src);
}
static void xemit_v128_push(XFnComp *fc, unsigned xmm) {
    xvflush_all(fc);
    x64_movdqu_store_disp(fc->b, WX_VSP, 0, xmm);
    x64_add_ri(fc->b, 1, WX_VSP, 16);
    fc->depth += 2;
}
static void xemit_v128_pop(XFnComp *fc, unsigned xmm) {
    xvflush_all(fc);
    x64_sub_ri(fc->b, 1, WX_VSP, 16);
    x64_movdqu_load_disp(fc->b, xmm, WX_VSP, 0);
    if (fc->depth >= 2) fc->depth -= 2; else fc->depth = 0;
}

static int xparse_block_type(const WasmJitModule *mod, XBc *r, uint32_t *pa, uint32_t *ra) {
    if (r->p >= r->end) return -1;
    uint8_t b = *r->p;
    if (b == 0x40) { r->p++; *pa = 0; *ra = 0; return 0; }
    if (b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) { r->p++; *pa = 0; *ra = 1; return 0; }
    if (b == 0x7b) { r->p++; *pa = 0; *ra = 2; return 0; }
    int32_t tidx;
    if (xbc_i32(r, &tidx) != 0 || tidx < 0 || (uint32_t)tidx >= mod->type_count) return -1;
    uint32_t ps = 0, rs = 0;
    for (uint32_t i = 0; i < mod->types[tidx].param_count; ++i)
        ps += (mod->types[tidx].params[i] == 0x7bu) ? 2u : 1u;
    for (uint32_t i = 0; i < mod->types[tidx].result_count; ++i)
        rs += (mod->types[tidx].results[i] == 0x7bu) ? 2u : 1u;
    *pa = ps;
    *ra = rs;
    return 0;
}

static uint32_t x64_type_param_slots(const WasmFuncType *t) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < t->param_count; ++i) s += (t->params[i] == 0x7bu) ? 2u : 1u;
    return s;
}

static uint32_t x64_type_result_slots(const WasmFuncType *t) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < t->result_count; ++i) s += (t->results[i] == 0x7bu) ? 2u : 1u;
    return s;
}

static void xemit_call_helper(XFnComp *fc, uint32_t slot, uintptr_t fn_ptr) {
    if (fc->mod->aot_pic) {
        x64_load_disp(fc->b, 3, X64_RAX, WX_INST, (int32_t)offsetof(WasmJitInstance, helpers));
        x64_load_disp(fc->b, 3, X64_RAX, X64_RAX, (int32_t)(slot * 8u));
        x64_call_reg(fc->b, X64_RAX);
    } else {
        x64_mov_ri64(fc->b, X64_RAX, (uint64_t)fn_ptr);
        x64_call_reg(fc->b, X64_RAX);
    }
}

static int xcompile_function(const WasmJitModule *mod, uint32_t def_idx, X64Buf *b, XAotCallList *aot_calls) {
    const WasmFuncDef *fdef = &mod->funcs[def_idx];
    const WasmFuncType *ftype = &mod->types[fdef->type_idx];
    XBc r = {fdef->body, fdef->body + fdef->body_len};

    uint32_t decl_groups;
    if (xbc_u32(&r, &decl_groups) != 0) return -1;
    XBc r_scan = r;
    uint32_t extra = 0;
    for (uint32_t g = 0; g < decl_groups; ++g) {
        uint32_t cnt; uint8_t vt;
        if (xbc_u32(&r_scan, &cnt) != 0 || xbc_u8(&r_scan, &vt) != 0) return -1;
        if (cnt > 65536 || extra > 65536 - cnt) return -1;
        extra += cnt;
    }
    if (ftype->param_count > 65536) return -1; // with extra's bound, nlocals cannot wrap
    uint32_t nlocals = ftype->param_count + extra;
    uint8_t *local_types = (uint8_t *)calloc((size_t)nlocals + 1u, 1); // one more: never a zero-size allocation
    uint32_t *local_slots = (uint32_t *)calloc((size_t)nlocals + 1u, sizeof(uint32_t));
    if (!local_types || !local_slots) { free(local_types); free(local_slots); return -1; }
    for (uint32_t p = 0; p < ftype->param_count; ++p) local_types[p] = ftype->params[p];
    uint32_t li = ftype->param_count;
    for (uint32_t g = 0; g < decl_groups; ++g) {
        uint32_t cnt = 0; uint8_t vt = 0;
        // The same declarations the scan above read and bounded: checked again so that this pass
        // never writes past the locals it counted, whatever it is given.
        if (xbc_u32(&r, &cnt) != 0 || xbc_u8(&r, &vt) != 0 || cnt > nlocals - li) {
            free(local_types); free(local_slots); return -1;
        }
        for (uint32_t k = 0; k < cnt; ++k) local_types[li++] = vt;
    }
    uint32_t total_local_slots = 0;
    for (uint32_t i = 0; i < nlocals; ++i) {
        local_slots[i] = total_local_slots;
        total_local_slots += (local_types[i] == 0x7bu) ? 2u : 1u;
    }
    uint32_t res_slots = x64_type_result_slots(ftype);

    XFnComp fc;
    memset(&fc, 0, sizeof(fc));
    fc.mod = mod; fc.b = b; fc.aot_calls = aot_calls; fc.nlocals = total_local_slots; fc.result_count = res_slots;

    // Prologue: 16-byte aligned RSP before calls (+ 32B shadow space & RDI/RSI save on Win64)
    x64_push(b, X64_RBP);
    x64_push(b, X64_RBX);
    x64_push(b, X64_R12);
    x64_push(b, X64_R13);
    x64_push(b, X64_R14);
    x64_push(b, X64_R15);
#ifdef _WIN32
    x64_push(b, X64_RDI);
    x64_push(b, X64_RSI);
    x64_sub_ri(b, 1, X64_RSP, 40);
#else
    x64_sub_ri(b, 1, X64_RSP, 8);
#endif

    x64_mov_rr(b, 1, WX_INST, X64_ARG0);
    x64_mov_rr(b, 1, WX_ARGS, X64_ARG1);
    xemit_reload_mem(&fc);

    x64_load_disp(b, 3, WX_LOC, WX_INST, (int32_t)offsetof(WasmJitInstance, sp));
    xemit_set_vsp(&fc, 0);
    x64_load_disp(b, 3, X64_RAX, WX_INST, (int32_t)offsetof(WasmJitInstance, stack_end));
    x64_lea_disp(b, X64_RCX, WX_VSP, 512 * 8);
    x64_cmp_rr(b, 1, X64_RCX, X64_RAX);
    X64Fixup stk_ok = x64_jcc_placeholder(b, X64_BE);
    xemit_trap(&fc, WASM_TRAP_STACK_OVERFLOW);
    x64_patch_fixup(b, stk_ok, x64_pos(b));

    uint32_t arg_slot = 0;
    for (uint32_t p = 0; p < ftype->param_count; ++p) {
        uint32_t wslots = (local_types[p] == 0x7bu) ? 2u : 1u;
        for (uint32_t s = 0; s < wslots; ++s) {
            x64_load_disp(b, 3, X64_RAX, WX_ARGS, (int32_t)((arg_slot + s) * 8u));
            x64_store_disp(b, 3, WX_LOC, (int32_t)((local_slots[p] + s) * 8u), X64_RAX);
        }
        arg_slot += wslots;
    }
    if (extra > 0) {
        x64_mov_ri32(b, X64_RAX, 0);
        for (uint32_t l = ftype->param_count; l < nlocals; ++l) {
            uint32_t sl = local_slots[l];
            x64_store_disp(b, 3, WX_LOC, (int32_t)(sl * 8u), X64_RAX);
            if (local_types[l] == 0x7bu) x64_store_disp(b, 3, WX_LOC, (int32_t)((sl + 1u) * 8u), X64_RAX);
        }
    }

    if (!xctrl_push(&fc, XCTRL_FUNC, 0, res_slots)) goto fail;

    while (r.p < r.end && !fc.err && x64_ok(b)) {
        uint8_t op;
        if (xbc_u8(&r, &op) != 0) { fc.err = 1; break; }
        XCtrlFrame *top = &fc.ctrl[fc.ctrl_len - 1];

        if (top->unreachable) {
            if (op == 0x02 || op == 0x03 || op == 0x04) {
                uint32_t pa, ra;
                if (xparse_block_type(mod, &r, &pa, &ra) != 0) { fc.err = 1; break; }
                XCtrlFrame *nf = xctrl_push(&fc, op == 0x03 ? XCTRL_LOOP : op == 0x04 ? XCTRL_IF : XCTRL_BLOCK, pa, ra);
                if (!nf) break;
                nf->unreachable = 1;
                continue;
            }
            if (op == 0x05) {
                if (top->kind != XCTRL_IF) { fc.err = 1; break; }
                if (fc.ctrl_len >= 2 && !fc.ctrl[fc.ctrl_len - 2].unreachable) {
                    top->unreachable = 0;
                    top->has_else = 1;
                    xfx_push(&top->end_fxs, &top->end_len, &top->end_cap, x64_jmp_placeholder(b), &fc.err);
                    x64_patch_fixup(b, top->else_fx, x64_pos(b));
                    fc.depth = top->base_depth + top->param_arity;
                    xemit_set_vsp(&fc, fc.depth);
                } else {
                    top->has_else = 1;
                }
                continue;
            }
            if (op == 0x0b) {
                int punr = (fc.ctrl_len >= 2 && fc.ctrl[fc.ctrl_len - 2].unreachable);
                if (!punr) {
                    if (top->kind == XCTRL_IF && !top->has_else) x64_patch_fixup(b, top->else_fx, x64_pos(b));
                    size_t ep = x64_pos(b);
                    for (size_t k = 0; k < top->end_len; ++k) x64_patch_fixup(b, top->end_fxs[k], ep);
                    fc.depth = top->base_depth + top->result_arity;
                    xemit_set_vsp(&fc, fc.depth);
                }
                free(top->end_fxs);
                fc.ctrl_len--;
                if (fc.ctrl_len == 0) break;
                continue;
            }
            uint32_t u32, u32_b; int32_t i32; int64_t i64; uint8_t u8, u8_b;
            if (op == 0x0c || op == 0x0d || op == 0x10 || (op >= 0x20 && op <= 0x24)) { if (xbc_u32(&r, &u32) != 0) fc.err = 1; }
            else if (op == 0x0e) { uint32_t n; if (xbc_u32(&r, &n) != 0) fc.err = 1; else for (uint32_t k = 0; k <= n; ++k) if (xbc_u32(&r, &u32) != 0) fc.err = 1; }
            else if (op == 0x11 || (op >= 0x28 && op <= 0x3e)) { if (xbc_u32(&r, &u32) != 0 || xbc_u32(&r, &u32_b) != 0) fc.err = 1; }
            else if (op == 0x3f || op == 0x40) { if (xbc_u8(&r, &u8) != 0) fc.err = 1; }
            else if (op == 0x41) { if (xbc_i32(&r, &i32) != 0) fc.err = 1; }
            else if (op == 0x42) { if (xbc_i64(&r, &i64) != 0) fc.err = 1; }
            else if (op == 0x43) { if ((size_t)(r.end - r.p) < 4) fc.err = 1; else r.p += 4; }
            else if (op == 0x44) { if ((size_t)(r.end - r.p) < 8) fc.err = 1; else r.p += 8; }
            else if (op == 0xfc) { uint32_t sub; if (xbc_u32(&r, &sub) != 0) fc.err = 1; else if (sub == 10) { if (xbc_u8(&r, &u8) != 0 || xbc_u8(&r, &u8_b) != 0) fc.err = 1; } else if (sub == 11) { if (xbc_u8(&r, &u8) != 0) fc.err = 1; } }
            else if (op == 0xfd) {
                uint32_t sub;
                if (xbc_u32(&r, &sub) != 0) fc.err = 1;
                else if (sub <= 0x0bu || (sub >= 0x54u && sub <= 0x5du)) { if (xbc_u32(&r, &u32) != 0 || xbc_u32(&r, &u32_b) != 0) fc.err = 1; if (sub >= 0x54u && sub <= 0x5bu && xbc_u8(&r, &u8) != 0) fc.err = 1; }
                else if (sub == 0x0cu || sub == 0x0du) { if ((size_t)(r.end - r.p) < 16) fc.err = 1; else r.p += 16; }
                else if (sub >= 0x15u && sub <= 0x22u) { if (xbc_u8(&r, &u8) != 0) fc.err = 1; }
            }
            else if (op == 0xfe) { uint32_t sub; if (xbc_u32(&r, &sub) != 0) fc.err = 1; else if (sub == 0x03u) { if (xbc_u8(&r, &u8) != 0) fc.err = 1; } else if (xbc_u32(&r, &u32) != 0 || xbc_u32(&r, &u32_b) != 0) fc.err = 1; }
            continue;
        }

        switch (op) {
        case 0x00: xvflush_all(&fc); xemit_trap(&fc, WASM_TRAP_UNREACHABLE); top->unreachable = 1; break;
        case 0x01: break;
        case 0x02: case 0x03: case 0x04: {
            uint32_t pa, ra;
            if (xparse_block_type(mod, &r, &pa, &ra) != 0) { fc.err = 1; break; }
            X64Fixup efx = {0};
            if (op == 0x04) {
                xemit_pop(&fc, X64_RAX);
                xvflush_all(&fc);
                x64_test_rr(b, 0, X64_RAX, X64_RAX);
                efx = x64_jcc_placeholder(b, X64_E);
            } else {
                xvflush_all(&fc);
            }
            XCtrlFrame *nf = xctrl_push(&fc, op == 0x03 ? XCTRL_LOOP : op == 0x04 ? XCTRL_IF : XCTRL_BLOCK, pa, ra);
            if (!nf) break;
            nf->else_fx = efx;
            break;
        }
        case 0x05:
            if (top->kind != XCTRL_IF) { fc.err = 1; break; }
            xvflush_all(&fc);
            top->has_else = 1;
            xfx_push(&top->end_fxs, &top->end_len, &top->end_cap, x64_jmp_placeholder(b), &fc.err);
            x64_patch_fixup(b, top->else_fx, x64_pos(b));
            fc.depth = top->base_depth + top->param_arity;
            xemit_set_vsp(&fc, fc.depth);
            break;
        case 0x0b: {
            xvflush_all(&fc);
            if (top->kind == XCTRL_IF && !top->has_else) x64_patch_fixup(b, top->else_fx, x64_pos(b));
            size_t ep = x64_pos(b);
            for (size_t k = 0; k < top->end_len; ++k) x64_patch_fixup(b, top->end_fxs[k], ep);
            fc.depth = top->base_depth + top->result_arity;
            free(top->end_fxs);
            fc.ctrl_len--;
            if (fc.ctrl_len == 0) goto done_body;
            break;
        }
        case 0x0c: {
            uint32_t rel;
            if (xbc_u32(&r, &rel) != 0) { fc.err = 1; break; }
            xvflush_all(&fc);
            xemit_branch_to(&fc, rel);
            top->unreachable = 1;
            break;
        }
        case 0x0d: {
            uint32_t rel;
            if (xbc_u32(&r, &rel) != 0) { fc.err = 1; break; }
            xemit_pop(&fc, X64_RAX);
            xvflush_all(&fc);
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
            if (rel < fc.ctrl_len) {
                XCtrlFrame *t = &fc.ctrl[fc.ctrl_len - 1 - rel];
                if (t->kind == XCTRL_LOOP && t->param_arity == 0 && fc.depth == t->base_depth) {
                    x64_jcc_to(b, X64_NE, t->start_pos);
                    break;
                }
                if (t->kind != XCTRL_LOOP && t->kind != XCTRL_FUNC &&
                    t->result_arity == 0 && fc.depth == t->base_depth) {
                    xfx_push(&t->end_fxs, &t->end_len, &t->end_cap,
                             x64_jcc_placeholder(b, X64_NE), &fc.err);
                    break;
                }
            }
            X64Fixup skip = x64_jcc_placeholder(b, X64_E);
            xemit_branch_to(&fc, rel);
            x64_patch_fixup(b, skip, x64_pos(b));
            break;
        }
        case 0x0e: {
            uint32_t n;
            if (xbc_u32(&r, &n) != 0 || n > 65536) { fc.err = 1; break; }
            uint32_t *tg = (uint32_t *)malloc((size_t)(n + 1) * sizeof(uint32_t));
            if (!tg) { fc.err = 1; break; }
            for (uint32_t k = 0; k <= n; ++k) if (xbc_u32(&r, &tg[k]) != 0) { free(tg); fc.err = 1; goto fail; }
            xemit_pop(&fc, X64_RAX);
            xvflush_all(&fc);
            x64_mov_rr(b, 1, X64_R8, X64_RAX);
            for (uint32_t k = 0; k < n; ++k) {
                x64_cmp_ri(b, 0, X64_R8, (int32_t)k);
                X64Fixup next = x64_jcc_placeholder(b, X64_NE);
                xemit_branch_to(&fc, tg[k]);
                x64_patch_fixup(b, next, x64_pos(b));
            }
            xemit_branch_to(&fc, tg[n]);
            free(tg);
            top->unreachable = 1;
            break;
        }
        case 0x0f:
            xvflush_all(&fc);
            xemit_branch_to(&fc, (uint32_t)(fc.ctrl_len - 1));
            top->unreachable = 1;
            break;
        case 0x10: { // call
            uint32_t fidx;
            if (xbc_u32(&r, &fidx) != 0) { fc.err = 1; break; }
            xvflush_all(&fc);
            uint32_t tidx = UINT32_MAX;
            if (fidx < mod->import_func_count) {
                uint32_t seen = 0;
                for (uint32_t k = 0; k < mod->import_count; ++k) {
                    if (mod->imports[k].kind == 0) {
                        if (seen == fidx) { tidx = mod->imports[k].type_idx; break; }
                        ++seen;
                    }
                }
            } else if (fidx - mod->import_func_count < mod->func_count) {
                tidx = mod->func_type_indices[fidx - mod->import_func_count];
            }
            if (tidx == UINT32_MAX) { fc.err = 1; break; }
            const WasmFuncType *ct = &mod->types[tidx];
            uint32_t np = x64_type_param_slots(ct), nr = x64_type_result_slots(ct), slots = np > nr ? np : nr;
            x64_lea_disp(b, X64_RAX, WX_VSP, (int32_t)((slots - np) * 8u));
            x64_store_disp(b, 3, WX_INST, (int32_t)offsetof(WasmJitInstance, sp), X64_RAX);
            if (fidx >= mod->import_func_count && mod->aot_pic && fc.aot_calls) {
                // Offline AOT: direct RIP-relative CALL rel32 (patched in pass 2; trampoline if uncompiled)
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_lea_disp(b, X64_ARG1, WX_VSP, -(int32_t)(np * 8u));
                size_t call_pos = x64_pos(b);
                x64_u8(b, 0xe8u);
                x64_u32(b, 0u);
                xaot_call_push(fc.aot_calls, call_pos, fidx - mod->import_func_count, &fc.err);
            } else if (fidx >= mod->import_func_count) {
                // Direct intra-module JIT -> JIT fast path via inst->fn_ptrs[fidx]
                x64_load_disp(b, 3, X64_RAX, WX_INST, (int32_t)offsetof(WasmJitInstance, fn_ptrs));
                x64_test_rr(b, 1, X64_RAX, X64_RAX);
                X64Fixup no_tbl = x64_jcc_placeholder(b, X64_E);
                x64_load_disp(b, 3, X64_RAX, X64_RAX, (int32_t)(fidx * 8u));
                x64_test_rr(b, 1, X64_RAX, X64_RAX);
                X64Fixup no_fn = x64_jcc_placeholder(b, X64_E);
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_lea_disp(b, X64_ARG1, WX_VSP, -(int32_t)(np * 8u));
                x64_call_reg(b, X64_RAX);
                X64Fixup done_fast = x64_jmp_placeholder(b);
                size_t slow_pos = x64_pos(b);
                x64_patch_fixup(b, no_tbl, slow_pos);
                x64_patch_fixup(b, no_fn, slow_pos);
                x64_lea_disp(b, X64_ARG2, WX_VSP, -(int32_t)(np * 8u));
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_mov_ri32(b, X64_ARG1, fidx);
                xemit_call_helper(&fc, XHLP_CALL_FUNC, (uintptr_t)&x64_helper_call_func);
                x64_patch_fixup(b, done_fast, x64_pos(b));
            } else {
                x64_lea_disp(b, X64_ARG2, WX_VSP, -(int32_t)(np * 8u));
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_mov_ri32(b, X64_ARG1, fidx);
                xemit_call_helper(&fc, XHLP_CALL_FUNC, (uintptr_t)&x64_helper_call_func);
            }
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
            xfx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, x64_jcc_placeholder(b, X64_NE), &fc.err);
            int32_t ds = (int32_t)nr - (int32_t)np;
            if (ds != 0) x64_lea_disp(b, WX_VSP, WX_VSP, ds * 8);
            fc.depth = (uint32_t)((int32_t)fc.depth + ds);
            xemit_reload_mem(&fc);
            break;
        }
        case 0x11: { // call_indirect
            uint32_t tidx, tbl;
            if (xbc_u32(&r, &tidx) != 0 || xbc_u32(&r, &tbl) != 0 || tidx >= mod->type_count) { fc.err = 1; break; }
            xvflush_all(&fc);
            const WasmFuncType *ct = &mod->types[tidx];
            uint32_t np = x64_type_param_slots(ct), nr = x64_type_result_slots(ct), slots = np > nr ? np : nr;
            xemit_pop(&fc, X64_ARG2); // elem_idx
            x64_lea_disp(b, X64_RAX, WX_VSP, (int32_t)((slots - np) * 8u));
            x64_store_disp(b, 3, WX_INST, (int32_t)offsetof(WasmJitInstance, sp), X64_RAX);
            x64_lea_disp(b, X64_ARG3, WX_VSP, -(int32_t)(np * 8u));
            x64_mov_rr(b, 1, X64_ARG0, WX_INST);
            x64_mov_ri32(b, X64_ARG1, tidx);
            xemit_call_helper(&fc, XHLP_CALL_INDIRECT, (uintptr_t)&x64_helper_call_indirect);
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
            xfx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, x64_jcc_placeholder(b, X64_NE), &fc.err);
            int32_t ds = (int32_t)nr - (int32_t)np;
            if (ds != 0) x64_lea_disp(b, WX_VSP, WX_VSP, ds * 8);
            fc.depth = (uint32_t)((int32_t)fc.depth + ds);
            xemit_reload_mem(&fc);
            break;
        }
        case 0x1a: xvdrop(&fc); break;
        case 0x1b:
            xemit_pop(&fc, X64_RDX);
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            x64_test_rr(b, 0, X64_RDX, X64_RDX);
            x64_cmovcc(b, X64_E, 1, X64_RAX, X64_RCX);
            xemit_push(&fc, X64_RAX);
            break;
        case 0x20: case 0x21: case 0x22: {
            uint32_t idx;
            if (xbc_u32(&r, &idx) != 0 || idx >= nlocals) { fc.err = 1; break; }
            uint32_t sl = local_slots[idx];
            if (local_types[idx] == 0x7bu) {
                if (op == 0x20) {
                    x64_movdqu_load_disp(b, 0, WX_LOC, (int32_t)(sl * 8u));
                    xemit_v128_push(&fc, 0);
                } else {
                    xemit_v128_pop(&fc, 0);
                    x64_movdqu_store_disp(b, WX_LOC, (int32_t)(sl * 8u), 0);
                    if (op == 0x22) xemit_v128_push(&fc, 0);
                }
            } else if (op == 0x20) {
                xvpush_local(&fc, sl);
            } else {
                unsigned rv = xvpop_any(&fc, X64_RAX);
                xvmaterialize_local(&fc, sl);
                x64_store_disp(b, 3, WX_LOC, (int32_t)(sl * 8u), rv);
                if (op == 0x22) xvpush_local(&fc, sl);
            }
            break;
        }
        case 0x23: case 0x24: {
            uint32_t idx;
            if (xbc_u32(&r, &idx) != 0 || idx >= mod->global_count) { fc.err = 1; break; }
            if (mod->use_global_ptrs) {
                x64_load_disp(b, 3, X64_RCX, WX_INST, (int32_t)offsetof(WasmJitInstance, global_ptrs));
                x64_load_disp(b, 3, X64_RCX, X64_RCX, (int32_t)(idx * 8u));
                if (op == 0x23) {
                    x64_load_disp(b, 3, X64_RAX, X64_RCX, 0);
                    xemit_push(&fc, X64_RAX);
                } else {
                    xemit_pop(&fc, X64_RAX);
                    x64_store_disp(b, 3, X64_RCX, 0, X64_RAX);
                }
            } else {
                x64_load_disp(b, 3, X64_RCX, WX_INST, (int32_t)offsetof(WasmJitInstance, globals));
                if (op == 0x23) {
                    x64_load_disp(b, 3, X64_RAX, X64_RCX, (int32_t)(idx * 8u));
                    xemit_push(&fc, X64_RAX);
                } else {
                    xemit_pop(&fc, X64_RAX);
                    x64_store_disp(b, 3, X64_RCX, (int32_t)(idx * 8u), X64_RAX);
                }
            }
            break;
        }
        case 0x28: case 0x29: case 0x2a: case 0x2b:
        case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35: {
            uint32_t align, offset;
            if (xbc_u32(&r, &align) != 0 || xbc_u32(&r, &offset) != 0) { fc.err = 1; break; }
            unsigned sz = 2; int sx = 0, sx64 = 0;
            if (op == 0x28 || op == 0x2a) sz = 2;
            else if (op == 0x29 || op == 0x2b) sz = 3;
            else if (op == 0x2c) sz = 0, sx = 1;
            else if (op == 0x2d) sz = 0;
            else if (op == 0x2e) sz = 1, sx = 1;
            else if (op == 0x2f) sz = 1;
            else if (op == 0x30) sz = 0, sx = 1, sx64 = 1;
            else if (op == 0x31) sz = 0;
            else if (op == 0x32) sz = 1, sx = 1, sx64 = 1;
            else if (op == 0x33) sz = 1;
            else if (op == 0x34) sz = 2, sx = 1, sx64 = 1;
            else sz = 2;
            xemit_mem_ea(&fc, offset, 1u << sz);
            x64_load_sib(b, sz, X64_RAX, WX_MEM, X64_RAX);
            if (sx) {
                if (sz == 0) x64_movsx8(b, sx64, X64_RAX, X64_RAX);
                else if (sz == 1) x64_movsx16(b, sx64, X64_RAX, X64_RAX);
                else x64_movsxd(b, X64_RAX, X64_RAX);
            }
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x36: case 0x37: case 0x38: case 0x39:
        case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e: {
            uint32_t align, offset;
            if (xbc_u32(&r, &align) != 0 || xbc_u32(&r, &offset) != 0) { fc.err = 1; break; }
            unsigned sz = (op == 0x37 || op == 0x39) ? 3u : (op == 0x36 || op == 0x38 || op == 0x3e) ? 2u : (op == 0x3a || op == 0x3c) ? 0u : 1u;
            xemit_pop(&fc, X64_RDX);
            xemit_mem_ea(&fc, offset, 1u << sz);
            x64_store_sib(b, sz, WX_MEM, X64_RAX, X64_RDX);
            break;
        }
        case 0x3f: {
            uint8_t m; if (xbc_u8(&r, &m) != 0) { fc.err = 1; break; }
            x64_mov_rr(b, 1, X64_RAX, WX_MSZ);
            x64_shr_imm(b, 1, X64_RAX, 16);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x40: {
            uint8_t m; if (xbc_u8(&r, &m) != 0) { fc.err = 1; break; }
            xvflush_all(&fc);
            xemit_pop(&fc, X64_ARG1);
            x64_mov_rr(b, 1, X64_ARG0, WX_INST);
            xemit_call_helper(&fc, XHLP_MEM_GROW, (uintptr_t)&x64_helper_mem_grow);
            xemit_reload_mem(&fc);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x41: { int32_t v; if (xbc_i32(&r, &v) != 0) { fc.err = 1; break; } xvpush_const(&fc, (uint64_t)(uint32_t)v); break; }
        case 0x42: { int64_t v; if (xbc_i64(&r, &v) != 0) { fc.err = 1; break; } xvpush_const(&fc, (uint64_t)v); break; }
        case 0x43: { if ((size_t)(r.end - r.p) < 4) { fc.err = 1; break; } uint32_t w; memcpy(&w, r.p, 4); r.p += 4; xvpush_const(&fc, (uint64_t)w); break; }
        case 0x44: { if ((size_t)(r.end - r.p) < 8) { fc.err = 1; break; } uint64_t w; memcpy(&w, r.p, 8); r.p += 8; xvpush_const(&fc, w); break; }
        case 0x45: case 0x50:
        case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a:
        case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
        case 0x51: case 0x52: case 0x53: case 0x54: case 0x55:
        case 0x56: case 0x57: case 0x58: case 0x59: case 0x5a: {
            int is_eqz = (op == 0x45 || op == 0x50);
            int is64 = is_eqz ? (op == 0x50) : (op >= 0x51);
            X64Cond cc;
            if (is_eqz) {
                cc = X64_E;
            } else {
                static const X64Cond tbl[10] = {X64_E, X64_NE, X64_L, X64_B, X64_G,
                                                X64_A, X64_LE, X64_BE, X64_GE, X64_AE};
                unsigned idx = is64 ? (op - 0x51u) : (op - 0x46u);
                cc = tbl[idx];
            }
            uint8_t next_op = (r.p < r.end) ? *r.p : 0;
            if (next_op == 0x0du || next_op == 0x04u) {
                int use_imm = 0;
                int32_t imm32 = 0;
                if (is_eqz) {
                    xemit_pop(&fc, X64_RAX);
                    use_imm = 2; // test rax, rax
                } else if (fc.vlen > 0 && fc.vstk[fc.vlen - 1].kind == XVS_CONST) {
                    int64_t cv = is64 ? (int64_t)fc.vstk[fc.vlen - 1].imm : (int64_t)(int32_t)fc.vstk[fc.vlen - 1].imm;
                    if (cv >= INT32_MIN && cv <= INT32_MAX) {
                        fc.vlen--; if (fc.depth > 0) fc.depth--;
                        xemit_pop(&fc, X64_RAX);
                        use_imm = 1;
                        imm32 = (int32_t)cv;
                    } else {
                        xemit_pop(&fc, X64_RCX);
                        xemit_pop(&fc, X64_RAX);
                    }
                } else {
                    xemit_pop(&fc, X64_RCX);
                    xemit_pop(&fc, X64_RAX);
                }
                xvflush_all(&fc); // MUST run before CMP/TEST because ADD WX_VSP clobbers EFLAGS!
                if (use_imm == 2) x64_test_rr(b, is64, X64_RAX, X64_RAX);
                else if (use_imm == 1) x64_cmp_ri(b, is64, X64_RAX, imm32);
                else x64_cmp_rr(b, is64, X64_RAX, X64_RCX);
                r.p++; // consume 0x0d or 0x04
                if (next_op == 0x0du) {
                    uint32_t rel;
                    if (xbc_u32(&r, &rel) != 0 || rel >= fc.ctrl_len) { fc.err = 1; break; }
                    XCtrlFrame *t = &fc.ctrl[fc.ctrl_len - 1 - rel];
                    if (t->kind == XCTRL_LOOP && t->param_arity == 0 && fc.depth == t->base_depth) {
                        x64_jcc_to(b, cc, t->start_pos);
                    } else if (t->kind != XCTRL_LOOP && t->kind != XCTRL_FUNC &&
                               t->result_arity == 0 && fc.depth == t->base_depth) {
                        xfx_push(&t->end_fxs, &t->end_len, &t->end_cap,
                                 x64_jcc_placeholder(b, cc), &fc.err);
                    } else {
                        X64Fixup skip = x64_jcc_placeholder(b, (X64Cond)(cc ^ 1u));
                        xemit_branch_to(&fc, rel);
                        x64_patch_fixup(b, skip, x64_pos(b));
                    }
                } else {
                    uint32_t pa, ra;
                    if (xparse_block_type(mod, &r, &pa, &ra) != 0) { fc.err = 1; break; }
                    X64Fixup efx = x64_jcc_placeholder(b, (X64Cond)(cc ^ 1u));
                    XCtrlFrame *nf = xctrl_push(&fc, XCTRL_IF, pa, ra);
                    if (!nf) break;
                    nf->else_fx = efx;
                }
                break;
            }
            if (is_eqz) {
                xemit_pop(&fc, X64_RAX);
                x64_test_rr(b, is64, X64_RAX, X64_RAX);
                x64_setcc(b, X64_E, X64_RAX);
                x64_movzx8(b, X64_RAX, X64_RAX);
                xemit_push(&fc, X64_RAX);
                break;
            }
            if (fc.vlen > 0 && fc.vstk[fc.vlen - 1].kind == XVS_CONST) {
                int64_t cv = is64 ? (int64_t)fc.vstk[fc.vlen - 1].imm : (int64_t)(int32_t)fc.vstk[fc.vlen - 1].imm;
                if (cv >= INT32_MIN && cv <= INT32_MAX) {
                    fc.vlen--; if (fc.depth > 0) fc.depth--;
                    xemit_pop(&fc, X64_RAX);
                    x64_cmp_ri(b, is64, X64_RAX, (int32_t)cv);
                    x64_setcc(b, cc, X64_RAX);
                    x64_movzx8(b, X64_RAX, X64_RAX);
                    xemit_push(&fc, X64_RAX);
                    break;
                }
            }
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            x64_cmp_rr(b, is64, X64_RAX, X64_RCX);
            x64_setcc(b, cc, X64_RAX);
            x64_movzx8(b, X64_RAX, X64_RAX);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0x60:
        case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: {
            int is64 = (op >= 0x61);
            unsigned idx = is64 ? (op - 0x61u) : (op - 0x5bu);
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            x64_mov_to_xmm(b, is64, 0, X64_RAX);
            x64_mov_to_xmm(b, is64, 1, X64_RCX);
            if (idx == 0) { // eq: ZF==1 && PF==0
                x64_ucomi(b, is64, 0, 1);
                x64_setcc(b, X64_E, X64_RAX);
                x64_setcc(b, X64_NP, X64_RCX);
                x64_and_rr(b, 0, X64_RAX, X64_RCX);
                x64_movzx8(b, X64_RAX, X64_RAX);
            } else if (idx == 1) { // ne: ZF==0 || PF==1
                x64_ucomi(b, is64, 0, 1);
                x64_setcc(b, X64_NE, X64_RAX);
                x64_setcc(b, X64_P, X64_RCX);
                x64_or_rr(b, 0, X64_RAX, X64_RCX);
                x64_movzx8(b, X64_RAX, X64_RAX);
            } else if (idx == 2) { // lt: b > a
                x64_ucomi(b, is64, 1, 0);
                x64_setcc(b, X64_A, X64_RAX);
                x64_movzx8(b, X64_RAX, X64_RAX);
            } else if (idx == 3) { // gt: a > b
                x64_ucomi(b, is64, 0, 1);
                x64_setcc(b, X64_A, X64_RAX);
                x64_movzx8(b, X64_RAX, X64_RAX);
            } else if (idx == 4) { // le: b >= a
                x64_ucomi(b, is64, 1, 0);
                x64_setcc(b, X64_AE, X64_RAX);
                x64_movzx8(b, X64_RAX, X64_RAX);
            } else { // ge: a >= b
                x64_ucomi(b, is64, 0, 1);
                x64_setcc(b, X64_AE, X64_RAX);
                x64_movzx8(b, X64_RAX, X64_RAX);
            }
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x67: case 0x68: case 0x69: case 0x79: case 0x7a: case 0x7b: {
            uint32_t hslot =
                op == 0x67 ? XHLP_CLZ32 : op == 0x68 ? XHLP_CTZ32 : op == 0x69 ? XHLP_POP32 :
                op == 0x79 ? XHLP_CLZ64 : op == 0x7a ? XHLP_CTZ64 : XHLP_POP64;
            uint64_t (*fn)(uint64_t) =
                op == 0x67 ? x64_helper_clz32 : op == 0x68 ? x64_helper_ctz32 : op == 0x69 ? x64_helper_pop32 :
                op == 0x79 ? x64_helper_clz64 : op == 0x7a ? x64_helper_ctz64 : x64_helper_pop64;
            xvflush_all(&fc);
            xemit_pop(&fc, X64_ARG0);
            xemit_call_helper(&fc, hslot, (uintptr_t)fn);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x6a: case 0x6b: case 0x6c: case 0x71: case 0x72: case 0x73:
        case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
        case 0x7c: case 0x7d: case 0x7e: case 0x83: case 0x84: case 0x85:
        case 0x86: case 0x87: case 0x88: case 0x89: case 0x8a: {
            int is64 = (op >= 0x7c);
            uint8_t base = is64 ? (uint8_t)(op - 0x7c + 0x6a) : op;
            if ((base == 0x6a || base == 0x6b || base == 0x71 || base == 0x72 || base == 0x73) &&
                fc.vlen > 0 && fc.vstk[fc.vlen - 1].kind == XVS_CONST) {
                int64_t cv = is64 ? (int64_t)fc.vstk[fc.vlen - 1].imm : (int64_t)(int32_t)fc.vstk[fc.vlen - 1].imm;
                if (cv >= INT32_MIN && cv <= INT32_MAX) {
                    fc.vlen--; if (fc.depth > 0) fc.depth--;
                    xemit_pop(&fc, X64_RAX);
                    unsigned subop = base == 0x6a ? 0u : base == 0x6b ? 5u : base == 0x71 ? 4u : base == 0x72 ? 1u : 6u;
                    x64_alu_ri(b, subop, is64, X64_RAX, (int32_t)cv);
                    xemit_push(&fc, X64_RAX);
                    break;
                }
            }
            if ((base == 0x74 || base == 0x75 || base == 0x76) &&
                fc.vlen > 0 && fc.vstk[fc.vlen - 1].kind == XVS_CONST) {
                uint8_t sh = (uint8_t)(fc.vstk[fc.vlen - 1].imm & (is64 ? 63u : 31u));
                fc.vlen--; if (fc.depth > 0) fc.depth--;
                xemit_pop(&fc, X64_RAX);
                if (sh != 0) {
                    if (base == 0x74) x64_shl_imm(b, is64, X64_RAX, sh);
                    else if (base == 0x75) x64_sar_imm(b, is64, X64_RAX, sh);
                    else x64_shr_imm(b, is64, X64_RAX, sh);
                } else if (!is64) {
                    x64_mov_rr(b, 0, X64_RAX, X64_RAX);
                }
                xemit_push(&fc, X64_RAX);
                break;
            }
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            if (base == 0x6a) x64_add_rr(b, is64, X64_RAX, X64_RCX);
            else if (base == 0x6b) x64_sub_rr(b, is64, X64_RAX, X64_RCX);
            else if (base == 0x6c) x64_imul_rr(b, is64, X64_RAX, X64_RCX);
            else if (base == 0x71) x64_and_rr(b, is64, X64_RAX, X64_RCX);
            else if (base == 0x72) x64_or_rr(b, is64, X64_RAX, X64_RCX);
            else if (base == 0x73) x64_xor_rr(b, is64, X64_RAX, X64_RCX);
            else if (base == 0x74) x64_shl_cl(b, is64, X64_RAX);
            else if (base == 0x75) x64_sar_cl(b, is64, X64_RAX);
            else if (base == 0x76) x64_shr_cl(b, is64, X64_RAX);
            else if (base == 0x77) x64_rol_cl(b, is64, X64_RAX);
            else x64_ror_cl(b, is64, X64_RAX);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x6d: case 0x6e: case 0x6f: case 0x70:
        case 0x7f: case 0x80: case 0x81: case 0x82: {
            int is64 = (op >= 0x7f);
            uint8_t base = is64 ? (uint8_t)(op - 0x7f + 0x6d) : op;
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            x64_test_rr(b, is64, X64_RCX, X64_RCX);
            X64Fixup nz = x64_jcc_placeholder(b, X64_NE);
            xemit_trap(&fc, WASM_TRAP_DIV_BY_ZERO);
            x64_patch_fixup(b, nz, x64_pos(b));
            if (base == 0x6d || base == 0x6f) { // signed div / rem
                if (is64) x64_mov_ri64(b, X64_R10, UINT64_C(0x8000000000000000));
                else x64_mov_ri32(b, X64_R10, 0x80000000u);
                x64_cmp_rr(b, is64, X64_RAX, X64_R10);
                X64Fixup ok1 = x64_jcc_placeholder(b, X64_NE);
                x64_cmp_ri(b, is64, X64_RCX, -1);
                X64Fixup ok2 = x64_jcc_placeholder(b, X64_NE);
                if (base == 0x6d) {
                    xemit_trap(&fc, WASM_TRAP_INT_OVERFLOW);
                } else {
                    x64_mov_ri32(b, X64_RAX, 0);
                }
                X64Fixup rem_done = x64_jmp_placeholder(b);
                size_t do_div = x64_pos(b);
                x64_patch_fixup(b, ok1, do_div);
                x64_patch_fixup(b, ok2, do_div);
                if (is64) x64_cqo(b); else x64_cdq(b);
                x64_idiv_r(b, is64, X64_RCX);
                if (base == 0x6f) x64_mov_rr(b, is64, X64_RAX, X64_RDX);
                x64_patch_fixup(b, rem_done, x64_pos(b));
            } else {
                x64_mov_ri32(b, X64_RDX, 0);
                x64_div_r(b, is64, X64_RCX);
                if (base == 0x70) x64_mov_rr(b, is64, X64_RAX, X64_RDX);
            }
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x91: case 0x9f: { // sqrt
            int is64 = (op == 0x9f);
            xemit_pop(&fc, X64_RAX);
            x64_mov_to_xmm(b, is64, 0, X64_RAX);
            x64_fsqrt(b, is64, 0, 0);
            x64_mov_from_xmm(b, is64, X64_RAX, 0);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x8b: case 0x8c: case 0x8d: case 0x8e: case 0x8f: case 0x90:
        case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e:
            xvflush_all(&fc);
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            xemit_call_helper(&fc, XHLP_FP_UNOP, (uintptr_t)&x64_helper_fp_unop);
            xemit_push(&fc, X64_RAX);
            break;
        case 0x92: case 0x93: case 0x94: case 0x95:
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
            int is64 = (op >= 0xa0);
            uint8_t base = is64 ? (uint8_t)(op - 0xa0 + 0x92) : op;
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            x64_mov_to_xmm(b, is64, 0, X64_RAX);
            x64_mov_to_xmm(b, is64, 1, X64_RCX);
            if (base == 0x92) x64_fadd(b, is64, 0, 1);
            else if (base == 0x93) x64_fsub(b, is64, 0, 1);
            else if (base == 0x94) x64_fmul(b, is64, 0, 1);
            else x64_fdiv(b, is64, 0, 1);
            x64_mov_from_xmm(b, is64, X64_RAX, 0);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x96: case 0x97: case 0x98: case 0xa4: case 0xa5: case 0xa6:
            xvflush_all(&fc);
            xemit_pop(&fc, X64_ARG2);
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            xemit_call_helper(&fc, XHLP_FP_BINOP, (uintptr_t)&x64_helper_fp_binop);
            xemit_push(&fc, X64_RAX);
            break;
        case 0xa7: case 0xad:
            xemit_pop(&fc, X64_RAX);
            x64_mov_rr(b, 0, X64_RAX, X64_RAX);
            xemit_push(&fc, X64_RAX);
            break;
        case 0xac: case 0xc4:
            xemit_pop(&fc, X64_RAX);
            x64_movsxd(b, X64_RAX, X64_RAX);
            xemit_push(&fc, X64_RAX);
            break;
        case 0xa8: case 0xa9: case 0xaa: case 0xab:
        case 0xae: case 0xaf: case 0xb0: case 0xb1: {
            xvflush_all(&fc);
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            x64_mov_rr(b, 1, X64_ARG2, WX_VSP);
            xemit_call_helper(&fc, XHLP_TRUNC_TRAP, (uintptr_t)&x64_helper_trunc_trap);
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
            X64Fixup ok = x64_jcc_placeholder(b, X64_E);
            x64_store_disp(b, 2, WX_INST, (int32_t)offsetof(WasmJitInstance, last_trap), X64_RAX);
            xfx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, x64_jmp_placeholder(b), &fc.err);
            x64_patch_fixup(b, ok, x64_pos(b));
            x64_add_ri(b, 1, WX_VSP, 8);
            fc.depth++;
            break;
        }
        case 0xb2: case 0xb4: case 0xb7: case 0xb9: {
            int fp64 = (op >= 0xb7), int64 = (op == 0xb4 || op == 0xb9);
            xemit_pop(&fc, X64_RAX);
            x64_cvtsi2fp(b, int64, fp64, 0, X64_RAX);
            x64_mov_from_xmm(b, fp64, X64_RAX, 0);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0xb3: case 0xb5: case 0xb8: case 0xba:
            xvflush_all(&fc);
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            xemit_call_helper(&fc, XHLP_U2FP, (uintptr_t)&x64_helper_u2fp);
            xemit_push(&fc, X64_RAX);
            break;
        case 0xb6:
            xemit_pop(&fc, X64_RAX);
            x64_mov_to_xmm(b, 1, 0, X64_RAX);
            x64_cvtsd2ss(b, 0, 0);
            x64_mov_from_xmm(b, 0, X64_RAX, 0);
            xemit_push(&fc, X64_RAX);
            break;
        case 0xbb:
            xemit_pop(&fc, X64_RAX);
            x64_mov_to_xmm(b, 0, 0, X64_RAX);
            x64_cvtss2sd(b, 0, 0);
            x64_mov_from_xmm(b, 1, X64_RAX, 0);
            xemit_push(&fc, X64_RAX);
            break;
        case 0xbc: case 0xbd: case 0xbe: case 0xbf: break;
        case 0xc0: xemit_pop(&fc, X64_RAX); x64_movsx8(b, 0, X64_RAX, X64_RAX); xemit_push(&fc, X64_RAX); break;
        case 0xc1: xemit_pop(&fc, X64_RAX); x64_movsx16(b, 0, X64_RAX, X64_RAX); xemit_push(&fc, X64_RAX); break;
        case 0xc2: xemit_pop(&fc, X64_RAX); x64_movsx8(b, 1, X64_RAX, X64_RAX); xemit_push(&fc, X64_RAX); break;
        case 0xc3: xemit_pop(&fc, X64_RAX); x64_movsx16(b, 1, X64_RAX, X64_RAX); xemit_push(&fc, X64_RAX); break;
        case 0xfc: {
            uint32_t sub;
            if (xbc_u32(&r, &sub) != 0) { fc.err = 1; break; }
            xvflush_all(&fc);
            if (sub <= 7) {
                xemit_pop(&fc, X64_ARG1);
                x64_mov_ri32(b, X64_ARG0, sub);
                xemit_call_helper(&fc, XHLP_TRUNC_SAT, (uintptr_t)&x64_helper_trunc_sat);
                xemit_push(&fc, X64_RAX);
            } else if (sub == 10 || sub == 11) {
                uint8_t m1, m2;
                if (xbc_u8(&r, &m1) != 0 || (sub == 10 && xbc_u8(&r, &m2) != 0)) { fc.err = 1; break; }
                xemit_pop(&fc, X64_ARG3);
                xemit_pop(&fc, X64_ARG2);
                xemit_pop(&fc, X64_ARG1);
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                xemit_call_helper(&fc, sub == 10 ? XHLP_MEM_COPY : XHLP_MEM_FILL,
                                  (uintptr_t)(sub == 10 ? &x64_helper_mem_copy : &x64_helper_mem_fill));
                x64_test_rr(b, 0, X64_RAX, X64_RAX);
                xfx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, x64_jcc_placeholder(b, X64_NE), &fc.err);
            } else {
                fc.err = 1;
            }
            break;
        }
        case 0xfd: { // WebAssembly SIMD128 -> x86-64 SSE2/SSE4.1 XMM
            uint32_t sub;
            if (xbc_u32(&r, &sub) != 0) { fc.err = 1; break; }
            if (sub == 0x00u) { // v128.load
                uint32_t align, offset;
                if (xbc_u32(&r, &align) != 0 || xbc_u32(&r, &offset) != 0) { fc.err = 1; break; }
                xemit_mem_ea(&fc, offset, 16);
                x64_movdqu_load_sib(b, 0, WX_MEM, X64_RAX);
                xemit_v128_push(&fc, 0);
            } else if (sub == 0x0bu) { // v128.store
                uint32_t align, offset;
                if (xbc_u32(&r, &align) != 0 || xbc_u32(&r, &offset) != 0) { fc.err = 1; break; }
                xemit_v128_pop(&fc, 0);
                xemit_mem_ea(&fc, offset, 16);
                x64_movdqu_store_sib(b, WX_MEM, X64_RAX, 0);
            } else if (sub == 0x0cu) { // v128.const
                if ((size_t)(r.end - r.p) < 16) { fc.err = 1; break; }
                uint64_t lo, hi;
                memcpy(&lo, r.p, 8); memcpy(&hi, r.p + 8, 8);
                r.p += 16;
                xvflush_all(&fc);
                x64_mov_ri64(b, X64_RAX, lo);
                x64_mov_ri64(b, X64_RCX, hi);
                x64_store_disp(b, 3, WX_VSP, 0, X64_RAX);
                x64_store_disp(b, 3, WX_VSP, 8, X64_RCX);
                x64_add_ri(b, 1, WX_VSP, 16);
                fc.depth += 2;
            } else if (sub >= 0x0fu && sub <= 0x14u) { // splat (i8x16/i16x8/i32x4/i64x2/f32x4/f64x2)
                xemit_pop(&fc, X64_RAX);
                if (sub == 0x12u || sub == 0x14u) { // 64-bit splat
                    x64_mov_to_xmm(b, 1, 0, X64_RAX);
                    x64_sse_rr(b, 0x66u, 0x6cu, 0, 0); // PUNPCKLQDQ xmm0, xmm0
                } else {
                    x64_mov_to_xmm(b, 0, 0, X64_RAX);
                    if (sub == 0x0fu) x64_sse_rr(b, 0x66u, 0x60u, 0, 0); // PUNPCKLBW xmm0, xmm0
                    if (sub == 0x0fu || sub == 0x10u) {
                        x64_sse_rr(b, 0xf2u, 0x70u, 0, 0); x64_u8(b, 0x00u); // PSHUFLW xmm0, xmm0, 0
                    }
                    x64_sse_rr(b, 0x66u, 0x70u, 0, 0); x64_u8(b, 0x00u); // PSHUFD xmm0, xmm0, 0
                }
                xemit_v128_push(&fc, 0);
            } else if (sub >= 0x15u && sub <= 0x22u) { // extract_lane / replace_lane
                uint8_t lane;
                if (xbc_u8(&r, &lane) != 0) { fc.err = 1; break; }
                int is_rep = (sub == 0x17u || sub == 0x1au || sub == 0x1cu || sub == 0x1eu || sub == 0x20u || sub == 0x22u);
                if (!is_rep) {
                    xvflush_all(&fc);
                    x64_sub_ri(b, 1, WX_VSP, 16);
                    if (fc.depth >= 2) fc.depth -= 2; else fc.depth = 0;
                    if (sub == 0x15u && lane < 16) { x64_load_disp(b, 0, X64_RAX, WX_VSP, lane); x64_movsx8(b, 0, X64_RAX, X64_RAX); }
                    else if (sub == 0x16u && lane < 16) x64_load_disp(b, 0, X64_RAX, WX_VSP, lane);
                    else if (sub == 0x18u && lane < 8) { x64_load_disp(b, 1, X64_RAX, WX_VSP, lane * 2); x64_movsx16(b, 0, X64_RAX, X64_RAX); }
                    else if (sub == 0x19u && lane < 8) x64_load_disp(b, 1, X64_RAX, WX_VSP, lane * 2);
                    else if ((sub == 0x1bu || sub == 0x1fu) && lane < 4) x64_load_disp(b, 2, X64_RAX, WX_VSP, lane * 4);
                    else if ((sub == 0x1du || sub == 0x21u) && lane < 2) x64_load_disp(b, 3, X64_RAX, WX_VSP, lane * 8);
                    else { fc.err = 1; break; }
                    xemit_push(&fc, X64_RAX);
                } else {
                    xemit_pop(&fc, X64_RAX);
                    xvflush_all(&fc);
                    if (sub == 0x17u && lane < 16) x64_store_disp(b, 0, WX_VSP, -16 + lane, X64_RAX);
                    else if (sub == 0x1au && lane < 8) x64_store_disp(b, 1, WX_VSP, -16 + lane * 2, X64_RAX);
                    else if ((sub == 0x1cu || sub == 0x20u) && lane < 4) x64_store_disp(b, 2, WX_VSP, -16 + lane * 4, X64_RAX);
                    else if ((sub == 0x1eu || sub == 0x22u) && lane < 2) x64_store_disp(b, 3, WX_VSP, -16 + lane * 8, X64_RAX);
                    else { fc.err = 1; break; }
                }
            } else if (sub == 0x4du) { // v128.not
                xemit_v128_pop(&fc, 0);
                x64_sse_rr(b, 0x66u, 0x76u, 1, 1); // PCMPEQD xmm1, xmm1 (-1)
                x64_sse_rr(b, 0x66u, 0xefu, 0, 1); // PXOR xmm0, xmm1
                xemit_v128_push(&fc, 0);
            } else if (sub >= 0x4eu && sub <= 0x51u) { // v128.and / andnot / or / xor
                if (sub == 0x4fu) {
                    xemit_v128_pop(&fc, 0); // v2 -> xmm0
                    xemit_v128_pop(&fc, 1); // v1 -> xmm1
                    x64_sse_rr(b, 0x66u, 0xdfu, 0, 1); // PANDN xmm0, xmm1 = (~v2) & v1
                } else {
                    xemit_v128_pop(&fc, 1);
                    xemit_v128_pop(&fc, 0);
                    x64_sse_rr(b, 0x66u, sub == 0x4eu ? 0xdbu : sub == 0x50u ? 0xebu : 0xefu, 0, 1);
                }
                xemit_v128_push(&fc, 0);
            } else if (sub == 0x52u) { // v128.bitselect(v1, v2, c)
                xemit_v128_pop(&fc, 2); // c
                xemit_v128_pop(&fc, 1); // v2
                xemit_v128_pop(&fc, 0); // v1
                x64_sse_rr(b, 0x66u, 0xdbu, 0, 2); // PAND xmm0, xmm2 (v1 & c)
                x64_sse_rr(b, 0x66u, 0xdfu, 2, 1); // PANDN xmm2, xmm1 (~c & v2)
                x64_sse_rr(b, 0x66u, 0xebu, 0, 2); // POR xmm0, xmm2
                xemit_v128_push(&fc, 0);
            } else if (sub == 0x6eu || sub == 0x8eu || sub == 0xaeu || sub == 0xceu ||
                       sub == 0x71u || sub == 0x91u || sub == 0xb1u || sub == 0xd1u ||
                       sub == 0x95u || sub == 0xb5u) {
                xemit_v128_pop(&fc, 1);
                xemit_v128_pop(&fc, 0);
                if (sub == 0x6eu) x64_sse_rr(b, 0x66u, 0xfcu, 0, 1);      // PADDB
                else if (sub == 0x8eu) x64_sse_rr(b, 0x66u, 0xfdu, 0, 1); // PADDW
                else if (sub == 0xaeu) x64_sse_rr(b, 0x66u, 0xfeu, 0, 1); // PADDD
                else if (sub == 0xceu) x64_sse_rr(b, 0x66u, 0xd4u, 0, 1); // PADDQ
                else if (sub == 0x71u) x64_sse_rr(b, 0x66u, 0xf8u, 0, 1); // PSUBB
                else if (sub == 0x91u) x64_sse_rr(b, 0x66u, 0xf9u, 0, 1); // PSUBW
                else if (sub == 0xb1u) x64_sse_rr(b, 0x66u, 0xfau, 0, 1); // PSUBD
                else if (sub == 0xd1u) x64_sse_rr(b, 0x66u, 0xfbu, 0, 1); // PSUBQ
                else if (sub == 0x95u) x64_sse_rr(b, 0x66u, 0xd5u, 0, 1); // PMULLW
                else x64_sse38_rr(b, 0x40u, 0, 1);                        // PMULLD (SSE4.1)
                xemit_v128_push(&fc, 0);
            } else if (sub == 0x61u || sub == 0x81u || sub == 0xa1u || sub == 0xc1u) {
                xemit_v128_pop(&fc, 0);
                x64_sse_rr(b, 0x66u, 0xefu, 1, 1); // PXOR xmm1, xmm1 (0)
                x64_sse_rr(b, 0x66u, sub == 0x61u ? 0xf8u : sub == 0x81u ? 0xf9u : sub == 0xa1u ? 0xfau : 0xfbu, 1, 0);
                xemit_v128_push(&fc, 1);
            } else if (sub == 0x6fu || sub == 0x70u || sub == 0x72u || sub == 0x73u ||
                       sub == 0x8fu || sub == 0x90u || sub == 0x92u || sub == 0x93u ||
                       sub == 0x76u || sub == 0x77u || sub == 0x78u || sub == 0x79u ||
                       sub == 0x96u || sub == 0x97u || sub == 0x98u || sub == 0x99u ||
                       sub == 0xb6u || sub == 0xb7u || sub == 0xb8u || sub == 0xb9u) {
                xemit_v128_pop(&fc, 1);
                xemit_v128_pop(&fc, 0);
                switch (sub) {
                case 0x6fu: x64_sse_rr(b, 0x66u, 0xecu, 0, 1); break; // PADDSB
                case 0x70u: x64_sse_rr(b, 0x66u, 0xdcu, 0, 1); break; // PADDUSB
                case 0x72u: x64_sse_rr(b, 0x66u, 0xe8u, 0, 1); break; // PSUBSB
                case 0x73u: x64_sse_rr(b, 0x66u, 0xd8u, 0, 1); break; // PSUBUSB
                case 0x8fu: x64_sse_rr(b, 0x66u, 0xedu, 0, 1); break; // PADDSW
                case 0x90u: x64_sse_rr(b, 0x66u, 0xddu, 0, 1); break; // PADDUSW
                case 0x92u: x64_sse_rr(b, 0x66u, 0xe9u, 0, 1); break; // PSUBSW
                case 0x93u: x64_sse_rr(b, 0x66u, 0xd9u, 0, 1); break; // PSUBUSW
                case 0x76u: x64_sse38_rr(b, 0x38u, 0, 1); break;      // PMINSB
                case 0x77u: x64_sse_rr(b, 0x66u, 0xdau, 0, 1); break; // PMINUB
                case 0x78u: x64_sse38_rr(b, 0x3cu, 0, 1); break;      // PMAXSB
                case 0x79u: x64_sse_rr(b, 0x66u, 0xdeu, 0, 1); break; // PMAXUB
                case 0x96u: x64_sse_rr(b, 0x66u, 0xeau, 0, 1); break; // PMINSW
                case 0x97u: x64_sse38_rr(b, 0x3au, 0, 1); break;      // PMINUW
                case 0x98u: x64_sse_rr(b, 0x66u, 0xeeu, 0, 1); break; // PMAXSW
                case 0x99u: x64_sse38_rr(b, 0x3eu, 0, 1); break;      // PMAXUW
                case 0xb6u: x64_sse38_rr(b, 0x39u, 0, 1); break;      // PMINSD
                case 0xb7u: x64_sse38_rr(b, 0x3bu, 0, 1); break;      // PMINUD
                case 0xb8u: x64_sse38_rr(b, 0x3du, 0, 1); break;      // PMAXSD
                case 0xb9u: x64_sse38_rr(b, 0x3fu, 0, 1); break;      // PMAXUD
                default: break;
                }
                xemit_v128_push(&fc, 0);
            } else if (sub == 0xe3u || sub == 0xefu) { // f32x4.sqrt / f64x2.sqrt
                xemit_v128_pop(&fc, 0);
                x64_sse_rr(b, sub == 0xefu ? 0x66u : 0u, 0x51u, 0, 0);
                xemit_v128_push(&fc, 0);
            } else if ((sub >= 0xe4u && sub <= 0xe7u) || (sub >= 0xf0u && sub <= 0xf3u)) {
                int is64 = (sub >= 0xf0u);
                uint32_t k = is64 ? (sub - 0xf0u) : (sub - 0xe4u);
                uint8_t sop = k == 0 ? 0x58u : k == 1 ? 0x5cu : k == 2 ? 0x59u : 0x5eu;
                xemit_v128_pop(&fc, 1);
                xemit_v128_pop(&fc, 0);
                x64_sse_rr(b, is64 ? 0x66u : 0u, sop, 0, 1);
                xemit_v128_push(&fc, 0);
            } else if (sub >= 0x41u && sub <= 0x4cu) { // f32x4 / f64x2 comparisons
                int is64 = (sub >= 0x47u);
                uint32_t k = is64 ? (sub - 0x47u) : (sub - 0x41u);
                xemit_v128_pop(&fc, 1);
                xemit_v128_pop(&fc, 0);
                if (k == 3 || k == 5) { // gt(a,b)=lt(b,a), ge(a,b)=le(b,a)
                    x64_sse_rr(b, is64 ? 0x66u : 0u, 0xc2u, 1, 0);
                    x64_u8(b, k == 3 ? 1u : 2u);
                    xemit_v128_push(&fc, 1);
                } else {
                    uint8_t cc = k == 0 ? 0u : k == 1 ? 4u : k == 2 ? 1u : 2u;
                    x64_sse_rr(b, is64 ? 0x66u : 0u, 0xc2u, 0, 1);
                    x64_u8(b, cc);
                    xemit_v128_push(&fc, 0);
                }
            } else if (sub == 0x23u || sub == 0x24u || sub == 0x2du || sub == 0x2eu ||
                       sub == 0x37u || sub == 0x38u || sub == 0xd6u || sub == 0xd7u) {
                int is_ne = (sub == 0x24u || sub == 0x2eu || sub == 0x38u || sub == 0xd7u);
                xemit_v128_pop(&fc, 1);
                xemit_v128_pop(&fc, 0);
                if (sub <= 0x24u) x64_sse_rr(b, 0x66u, 0x74u, 0, 1);      // PCMPEQB
                else if (sub <= 0x2eu) x64_sse_rr(b, 0x66u, 0x75u, 0, 1); // PCMPEQW
                else if (sub <= 0x38u) x64_sse_rr(b, 0x66u, 0x76u, 0, 1); // PCMPEQD
                else x64_sse38_rr(b, 0x29u, 0, 1);                        // PCMPEQQ
                if (is_ne) {
                    x64_sse_rr(b, 0x66u, 0x76u, 1, 1);
                    x64_sse_rr(b, 0x66u, 0xefu, 0, 1);
                }
                xemit_v128_push(&fc, 0);
            } else if (sub == 0xfau) { // f32x4.convert_i32x4_s -> CVTDQ2PS
                xemit_v128_pop(&fc, 0);
                x64_sse_rr(b, 0u, 0x5bu, 0, 0);
                xemit_v128_push(&fc, 0);
            } else {
                fc.err = 1;
            }
            break;
        }
        case 0xfe: { // WebAssembly Threads / Atomics
            uint32_t sub;
            if (xbc_u32(&r, &sub) != 0) { fc.err = 1; break; }
            if (sub == 0x03u) { // atomic.fence -> MFENCE
                uint8_t z;
                if (xbc_u8(&r, &z) != 0) { fc.err = 1; break; }
                x64_mfence(b);
                break;
            }
            uint32_t align, offset;
            if (xbc_u32(&r, &align) != 0 || xbc_u32(&r, &offset) != 0) { fc.err = 1; break; }
            uint32_t w = wasm_atomic_width(sub);
            if (w == 0) { fc.err = 1; break; }

            // memory.atomic.notify (0x00) and memory.atomic.wait32/64 (0x01, 0x02): OS futex helper
            if (sub <= 0x02u) {
                xvflush_all(&fc);
                int nargs_extra = (sub == 0x00u) ? 1 : 2;
                if (nargs_extra == 2) {
                    xemit_pop(&fc, X64_R11);
                    xemit_pop(&fc, X64_R10);
                } else {
                    xemit_pop(&fc, X64_R10);
                }
                xemit_mem_ea(&fc, offset, w); // RAX = ea
                x64_store_disp(b, 3, WX_VSP, 0, X64_R10);
                if (nargs_extra == 2) x64_store_disp(b, 3, WX_VSP, 8, X64_R11);
                x64_mov_rr(b, 1, X64_ARG2, X64_RAX);
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_mov_ri32(b, X64_ARG1, sub);
                x64_mov_rr(b, 1, X64_ARG3, WX_VSP);
                xemit_call_helper(&fc, XHLP_ATOMIC_OP, (uintptr_t)&x64_helper_atomic_op);
                x64_add_ri(b, 1, WX_VSP, 8);
                fc.depth++;
                break;
            }

            // Hardware-inlined x86-64 atomics (TSO MOV / XCHG / LOCK XADD / LOCK CMPXCHG)
            unsigned sz_log2 = (w == 1u) ? 0u : (w == 2u ? 1u : (w == 4u ? 2u : 3u));
            int is64 = (w == 8u) ? 1 : 0;

            if (sub >= 0x10u && sub <= 0x16u) { // atomic.load* (x86-64 TSO)
                xemit_mem_ea(&fc, offset, w); // RAX = ea
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_rr(b, 1, X64_RCX, WX_MEM);
                x64_load_disp(b, sz_log2, X64_RAX, X64_RCX, 0);
                xemit_push(&fc, X64_RAX);
                break;
            }
            if (sub >= 0x17u && sub <= 0x1du) { // atomic.store* -> XCHG [rcx], rdx (SEQ_CST)
                xemit_pop(&fc, X64_R10);
                xemit_mem_ea(&fc, offset, w);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_rr(b, 1, X64_RCX, WX_MEM);
                x64_mov_rr(b, 1, X64_RDX, X64_R10);
                if (w == 2u) x64_u8(b, 0x66u);
                x64_rex(b, is64, X64_RDX, 0, X64_RCX, 0);
                x64_u8(b, w == 1u ? 0x86u : 0x87u);
                x64_modrm_disp(b, X64_RDX, X64_RCX, 0);
                break;
            }
            if (sub >= 0x1eu && sub <= 0x47u) { // atomic.rmw.{add,sub,and,or,xor,xchg}
                uint32_t group = (sub - 0x1eu) / 7u;
                xemit_pop(&fc, X64_R10);
                xemit_mem_ea(&fc, offset, w);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_rr(b, 1, X64_RCX, WX_MEM);
                if (group == 5u) { // xchg
                    x64_mov_rr(b, 1, X64_RDX, X64_R10);
                    if (w == 2u) x64_u8(b, 0x66u);
                    x64_rex(b, is64, X64_RDX, 0, X64_RCX, 0);
                    x64_u8(b, w == 1u ? 0x86u : 0x87u);
                    x64_modrm_disp(b, X64_RDX, X64_RCX, 0);
                    if (w == 1u) x64_movzx8(b, X64_RDX, X64_RDX);
                    else if (w == 2u) x64_movzx16(b, X64_RDX, X64_RDX);
                    xemit_push(&fc, X64_RDX);
                } else if (group == 0u || group == 1u) { // add / sub -> LOCK XADD [rcx], rdx
                    if (group == 1u) {
                        x64_mov_ri32(b, X64_RDX, 0);
                        x64_sub_rr(b, is64, X64_RDX, X64_R10);
                    } else {
                        x64_mov_rr(b, 1, X64_RDX, X64_R10);
                    }
                    x64_u8(b, 0xf0u); // LOCK
                    if (w == 2u) x64_u8(b, 0x66u);
                    x64_rex(b, is64, X64_RDX, 0, X64_RCX, 0);
                    x64_u8(b, 0x0fu);
                    x64_u8(b, w == 1u ? 0xc0u : 0xc1u);
                    x64_modrm_disp(b, X64_RDX, X64_RCX, 0);
                    if (w == 1u) x64_movzx8(b, X64_RDX, X64_RDX);
                    else if (w == 2u) x64_movzx16(b, X64_RDX, X64_RDX);
                    xemit_push(&fc, X64_RDX);
                } else { // and / or / xor -> LOCK CMPXCHG loop
                    x64_load_disp(b, sz_log2, X64_RAX, X64_RCX, 0);
                    size_t retry = x64_pos(b);
                    x64_mov_rr(b, 1, X64_RDX, X64_RAX);
                    if (group == 2u) x64_and_rr(b, is64, X64_RDX, X64_R10);
                    else if (group == 3u) x64_or_rr(b, is64, X64_RDX, X64_R10);
                    else x64_xor_rr(b, is64, X64_RDX, X64_R10);
                    x64_u8(b, 0xf0u); // LOCK
                    if (w == 2u) x64_u8(b, 0x66u);
                    x64_rex(b, is64, X64_RDX, 0, X64_RCX, 0);
                    x64_u8(b, 0x0fu);
                    x64_u8(b, w == 1u ? 0xb0u : 0xb1u);
                    x64_modrm_disp(b, X64_RDX, X64_RCX, 0);
                    x64_jcc_to(b, X64_NE, retry);
                    if (w == 1u) x64_movzx8(b, X64_RAX, X64_RAX);
                    else if (w == 2u) x64_movzx16(b, X64_RAX, X64_RAX);
                    xemit_push(&fc, X64_RAX);
                }
                break;
            }
            if (sub >= 0x48u && sub <= 0x4eu) { // atomic.rmw.cmpxchg -> LOCK CMPXCHG [rcx], rdx
                xemit_pop(&fc, X64_R11); // rep
                xemit_pop(&fc, X64_R10); // exp
                xemit_mem_ea(&fc, offset, w);
                x64_mov_rr(b, 1, X64_RCX, X64_RAX);
                x64_add_rr(b, 1, X64_RCX, WX_MEM);
                x64_mov_rr(b, 1, X64_RAX, X64_R10);
                x64_mov_rr(b, 1, X64_RDX, X64_R11);
                x64_u8(b, 0xf0u); // LOCK
                if (w == 2u) x64_u8(b, 0x66u);
                x64_rex(b, is64, X64_RDX, 0, X64_RCX, 0);
                x64_u8(b, 0x0fu);
                x64_u8(b, w == 1u ? 0xb0u : 0xb1u);
                x64_modrm_disp(b, X64_RDX, X64_RCX, 0);
                if (w == 1u) x64_movzx8(b, X64_RAX, X64_RAX);
                else if (w == 2u) x64_movzx16(b, X64_RAX, X64_RAX);
                xemit_push(&fc, X64_RAX);
                break;
            }
            fc.err = 1;
            break;
        }
        default: fc.err = 1; break;
        }
    }

done_body:
    xvflush_all(&fc);
    if (fc.err || fc.ctrl_len != 0) goto fail;

    {
        size_t rp = x64_pos(b);
        for (size_t k = 0; k < fc.ret_len; ++k) x64_patch_fixup(b, fc.ret_fxs[k], rp);
        for (uint32_t k = res_slots; k > 0; --k) {
            x64_sub_ri(b, 1, WX_VSP, 8);
            x64_load_disp(b, 3, X64_RAX, WX_VSP, 0);
            x64_store_disp(b, 3, WX_ARGS, (int32_t)((k - 1u) * 8u), X64_RAX);
        }
        x64_mov_ri32(b, X64_RAX, 0);
    }

    {
        size_t ep = x64_pos(b);
        for (size_t k = 0; k < fc.trap_len; ++k) x64_patch_fixup(b, fc.trap_fxs[k], ep);
        x64_store_disp(b, 3, WX_INST, (int32_t)offsetof(WasmJitInstance, sp), WX_LOC);
#ifdef _WIN32
        x64_add_ri(b, 1, X64_RSP, 40);
        x64_pop(b, X64_RSI);
        x64_pop(b, X64_RDI);
#else
        x64_add_ri(b, 1, X64_RSP, 8);
#endif
        x64_pop(b, X64_R15);
        x64_pop(b, X64_R14);
        x64_pop(b, X64_R13);
        x64_pop(b, X64_R12);
        x64_pop(b, X64_RBX);
        x64_pop(b, X64_RBP);
        x64_ret(b);
    }

    free(local_types); free(local_slots);
    free(fc.ctrl); free(fc.ret_fxs); free(fc.trap_fxs);
    return x64_ok(b) ? 0 : -1;

fail:
    free(local_types); free(local_slots);
    for (size_t k = 0; k < fc.ctrl_len; ++k) free(fc.ctrl[k].end_fxs);
    free(fc.ctrl); free(fc.ret_fxs); free(fc.trap_fxs);
    return -1;
}

static int xaot_patch_direct_calls(const WasmJitModule *mod, X64Buf *b, const WasmJitCompiled *out,
                                   const XAotCallList *cl) {
    if (!cl || cl->len == 0) return 0;
    size_t *tramp_off = (size_t *)malloc(mod->func_count * sizeof(size_t));
    if (!tramp_off) return -1;
    for (uint32_t i = 0; i < mod->func_count; ++i) tramp_off[i] = SIZE_MAX;

    for (size_t i = 0; i < cl->len; ++i) {
        size_t cp = cl->sites[i].call_pos;
        uint32_t di = cl->sites[i].target_def_idx;
        size_t target_off = out->func_offsets[di];
        if (target_off == SIZE_MAX) {
            if (tramp_off[di] == SIZE_MAX) {
                tramp_off[di] = x64_pos(b);
                // Tail-call trampoline: ARG0=inst, ARG1=args_res -> x64_helper_call_func(ARG0=inst, ARG1=fidx, ARG2=args_res)
                x64_mov_rr(b, 1, X64_ARG2, X64_ARG1);
                x64_mov_ri32(b, X64_ARG1, mod->import_func_count + di);
                x64_load_disp(b, 3, X64_RAX, WX_INST, (int32_t)offsetof(WasmJitInstance, helpers));
                x64_load_disp(b, 3, X64_RAX, X64_RAX, (int32_t)(XHLP_CALL_FUNC * 8u));
                x64_jmp_reg(b, X64_RAX);
            }
            target_off = tramp_off[di];
        }
        int64_t rel = (int64_t)target_off - (int64_t)(cp + 5u);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            free(tramp_off);
            return -1;
        }
        int32_t rel32 = (int32_t)rel;
        memcpy(b->out + cp + 1u, &rel32, 4);
    }
    free(tramp_off);
    return x64_ok(b) ? 0 : -1;
}

int wasm_jit_compile_x64(const WasmJitModule *mod, uint8_t *code_buf, size_t cap_bytes, WasmJitCompiled *out) {
    memset(out, 0, sizeof(*out));
    if (!mod || !code_buf || cap_bytes == 0) return -1;
    out->module = mod;
    out->code_base = (uintptr_t)code_buf;
    out->func_count = mod->func_count;
    if (mod->func_count > 0) {
        out->func_offsets = (size_t *)calloc(mod->func_count, sizeof(size_t));
        if (!out->func_offsets) return -1;
    }
    X64Buf b;
    x64_buf_init(&b, code_buf, cap_bytes);
    XAotCallList aot_calls = {0};
    for (uint32_t i = 0; i < mod->func_count; ++i) {
        out->func_offsets[i] = x64_pos(&b);
        if (xcompile_function(mod, i, &b, mod->aot_pic ? &aot_calls : NULL) != 0) {
            free(aot_calls.sites);
            wasm_jit_compiled_destroy(out);
            return -1;
        }
    }
    if (mod->aot_pic && xaot_patch_direct_calls(mod, &b, out, &aot_calls) != 0) {
        free(aot_calls.sites);
        wasm_jit_compiled_destroy(out);
        return -1;
    }
    free(aot_calls.sites);
    out->code_bytes = x64_pos(&b);
    return 0;
}

int wasm_jit_compile_x64_partial(const WasmJitModule *mod, uint8_t *code_buf, size_t cap_bytes, WasmJitCompiled *out,
                                 uint32_t *out_compiled_count) {
    memset(out, 0, sizeof(*out));
    if (out_compiled_count) *out_compiled_count = 0;
    if (!mod || !code_buf || cap_bytes == 0) return -1;

    out->module = mod;
    out->code_base = (uintptr_t)code_buf;
    out->func_count = mod->func_count;
    if (mod->func_count > 0) {
        out->func_offsets = (size_t *)malloc(mod->func_count * sizeof(size_t));
        if (!out->func_offsets) return -1;
        for (uint32_t i = 0; i < mod->func_count; ++i) out->func_offsets[i] = SIZE_MAX;
    }

    X64Buf b;
    x64_buf_init(&b, code_buf, cap_bytes);
    XAotCallList aot_calls = {0};
    uint32_t compiled = 0;
    for (uint32_t i = 0; i < mod->func_count; ++i) {
        size_t saved_len = b.len;
        size_t saved_calls = aot_calls.len;
        size_t off = x64_pos(&b);
        if (xcompile_function(mod, i, &b, mod->aot_pic ? &aot_calls : NULL) == 0 && x64_ok(&b)) {
            out->func_offsets[i] = off;
            ++compiled;
        } else {
            int full = b.overflow;
            b.len = saved_len;
            b.overflow = 0;
            b.error = 0;
            aot_calls.len = saved_calls;
            out->func_offsets[i] = SIZE_MAX;
            if (full) break;
        }
    }
    if (mod->aot_pic && xaot_patch_direct_calls(mod, &b, out, &aot_calls) != 0) {
        free(aot_calls.sites);
        wasm_jit_compiled_destroy(out);
        return -1;
    }
    free(aot_calls.sites);
    out->code_bytes = x64_pos(&b);
    if (out_compiled_count) *out_compiled_count = compiled;
    return 0;
}

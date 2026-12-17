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

typedef struct {
    const WasmJitModule *mod;
    X64Buf *b;
    uint32_t nlocals, result_count, depth;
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

static void xemit_push(XFnComp *fc, unsigned reg) {
    x64_store_disp(fc->b, 3, WX_VSP, 0, reg);
    x64_add_ri(fc->b, 1, WX_VSP, 8);
    fc->depth++;
}

static void xemit_pop(XFnComp *fc, unsigned reg) {
    x64_sub_ri(fc->b, 1, WX_VSP, 8);
    x64_load_disp(fc->b, 3, reg, WX_VSP, 0);
    if (fc->depth > 0) fc->depth--;
}

static void xemit_set_vsp(XFnComp *fc, uint32_t depth) {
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
    xemit_pop(fc, X64_RAX);
    x64_mov_rr(fc->b, 0, X64_RAX, X64_RAX); // zero-extend to 64-bit
    if (offset > 0) {
        x64_mov_ri64(fc->b, X64_RCX, offset);
        x64_add_rr(fc->b, 1, X64_RAX, X64_RCX);
    }
    if (fc->mod->use_guard_pages) return;
    x64_lea_disp(fc->b, X64_RCX, X64_RAX, (int32_t)width);
    x64_cmp_rr(fc->b, 1, X64_RCX, WX_MSZ);
    X64Fixup ok = x64_jcc_placeholder(fc->b, X64_BE);
    xemit_trap(fc, WASM_TRAP_MEM_OOB);
    x64_patch_fixup(fc->b, ok, x64_pos(fc->b));
}

static int xparse_block_type(const WasmJitModule *mod, XBc *r, uint32_t *pa, uint32_t *ra) {
    if (r->p >= r->end) return -1;
    uint8_t b = *r->p;
    if (b == 0x40) { r->p++; *pa = 0; *ra = 0; return 0; }
    if (b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) { r->p++; *pa = 0; *ra = 1; return 0; }
    int32_t tidx;
    if (xbc_i32(r, &tidx) != 0 || tidx < 0 || (uint32_t)tidx >= mod->type_count) return -1;
    *pa = mod->types[tidx].param_count;
    *ra = mod->types[tidx].result_count;
    return 0;
}

static int xcompile_function(const WasmJitModule *mod, uint32_t def_idx, X64Buf *b) {
    const WasmFuncDef *fdef = &mod->funcs[def_idx];
    const WasmFuncType *ftype = &mod->types[fdef->type_idx];
    XBc r = {fdef->body, fdef->body + fdef->body_len};

    uint32_t decl_groups;
    if (xbc_u32(&r, &decl_groups) != 0) return -1;
    uint32_t extra = 0;
    for (uint32_t g = 0; g < decl_groups; ++g) {
        uint32_t cnt; uint8_t vt;
        if (xbc_u32(&r, &cnt) != 0 || xbc_u8(&r, &vt) != 0) return -1;
        if (cnt > 65536 || extra > 65536 - cnt) return -1;
        extra += cnt;
    }
    uint32_t nlocals = ftype->param_count + extra;

    XFnComp fc;
    memset(&fc, 0, sizeof(fc));
    fc.mod = mod; fc.b = b; fc.nlocals = nlocals; fc.result_count = ftype->result_count;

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

    for (uint32_t p = 0; p < ftype->param_count; ++p) {
        x64_load_disp(b, 3, X64_RAX, WX_ARGS, (int32_t)(p * 8u));
        x64_store_disp(b, 3, WX_LOC, (int32_t)(p * 8u), X64_RAX);
    }
    if (extra > 0) {
        x64_mov_ri32(b, X64_RAX, 0);
        for (uint32_t l = ftype->param_count; l < nlocals; ++l) {
            x64_store_disp(b, 3, WX_LOC, (int32_t)(l * 8u), X64_RAX);
        }
    }

    if (!xctrl_push(&fc, XCTRL_FUNC, 0, ftype->result_count)) goto fail;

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
            else if (op == 0xfe) { uint32_t sub; if (xbc_u32(&r, &sub) != 0) fc.err = 1; else if (sub == 0x03u) { if (xbc_u8(&r, &u8) != 0) fc.err = 1; } else if (xbc_u32(&r, &u32) != 0 || xbc_u32(&r, &u32_b) != 0) fc.err = 1; }
            continue;
        }

        switch (op) {
        case 0x00: xemit_trap(&fc, WASM_TRAP_UNREACHABLE); top->unreachable = 1; break;
        case 0x01: break;
        case 0x02: case 0x03: case 0x04: {
            uint32_t pa, ra;
            if (xparse_block_type(mod, &r, &pa, &ra) != 0) { fc.err = 1; break; }
            X64Fixup efx = {0};
            if (op == 0x04) {
                xemit_pop(&fc, X64_RAX);
                x64_test_rr(b, 0, X64_RAX, X64_RAX);
                efx = x64_jcc_placeholder(b, X64_E);
            }
            XCtrlFrame *nf = xctrl_push(&fc, op == 0x03 ? XCTRL_LOOP : op == 0x04 ? XCTRL_IF : XCTRL_BLOCK, pa, ra);
            if (!nf) break;
            nf->else_fx = efx;
            break;
        }
        case 0x05:
            if (top->kind != XCTRL_IF) { fc.err = 1; break; }
            top->has_else = 1;
            xfx_push(&top->end_fxs, &top->end_len, &top->end_cap, x64_jmp_placeholder(b), &fc.err);
            x64_patch_fixup(b, top->else_fx, x64_pos(b));
            fc.depth = top->base_depth + top->param_arity;
            xemit_set_vsp(&fc, fc.depth);
            break;
        case 0x0b: {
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
            xemit_branch_to(&fc, rel);
            top->unreachable = 1;
            break;
        }
        case 0x0d: {
            uint32_t rel;
            if (xbc_u32(&r, &rel) != 0) { fc.err = 1; break; }
            xemit_pop(&fc, X64_RAX);
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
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
            xemit_pop(&fc, X64_R8);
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
            xemit_branch_to(&fc, (uint32_t)(fc.ctrl_len - 1));
            top->unreachable = 1;
            break;
        case 0x10: { // call
            uint32_t fidx;
            if (xbc_u32(&r, &fidx) != 0) { fc.err = 1; break; }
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
            uint32_t np = ct->param_count, nr = ct->result_count, slots = np > nr ? np : nr;
            x64_lea_disp(b, X64_RAX, WX_VSP, (int32_t)((slots - np) * 8u));
            x64_store_disp(b, 3, WX_INST, (int32_t)offsetof(WasmJitInstance, sp), X64_RAX);
            if (fidx >= mod->import_func_count) {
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
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_call_func);
                x64_call_reg(b, X64_RAX);
                x64_patch_fixup(b, done_fast, x64_pos(b));
            } else {
                x64_lea_disp(b, X64_ARG2, WX_VSP, -(int32_t)(np * 8u));
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_mov_ri32(b, X64_ARG1, fidx);
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_call_func);
                x64_call_reg(b, X64_RAX);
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
            const WasmFuncType *ct = &mod->types[tidx];
            uint32_t np = ct->param_count, nr = ct->result_count, slots = np > nr ? np : nr;
            xemit_pop(&fc, X64_ARG2); // elem_idx
            x64_lea_disp(b, X64_RAX, WX_VSP, (int32_t)((slots - np) * 8u));
            x64_store_disp(b, 3, WX_INST, (int32_t)offsetof(WasmJitInstance, sp), X64_RAX);
            x64_lea_disp(b, X64_ARG3, WX_VSP, -(int32_t)(np * 8u));
            x64_mov_rr(b, 1, X64_ARG0, WX_INST);
            x64_mov_ri32(b, X64_ARG1, tidx);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_call_indirect);
            x64_call_reg(b, X64_RAX);
            x64_test_rr(b, 0, X64_RAX, X64_RAX);
            xfx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, x64_jcc_placeholder(b, X64_NE), &fc.err);
            int32_t ds = (int32_t)nr - (int32_t)np;
            if (ds != 0) x64_lea_disp(b, WX_VSP, WX_VSP, ds * 8);
            fc.depth = (uint32_t)((int32_t)fc.depth + ds);
            xemit_reload_mem(&fc);
            break;
        }
        case 0x1a: xemit_pop(&fc, X64_RAX); break;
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
            if (op == 0x20) {
                x64_load_disp(b, 3, X64_RAX, WX_LOC, (int32_t)(idx * 8u));
                xemit_push(&fc, X64_RAX);
            } else {
                xemit_pop(&fc, X64_RAX);
                x64_store_disp(b, 3, WX_LOC, (int32_t)(idx * 8u), X64_RAX);
                if (op == 0x22) xemit_push(&fc, X64_RAX);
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
            xemit_pop(&fc, X64_ARG1);
            x64_mov_rr(b, 1, X64_ARG0, WX_INST);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_mem_grow);
            x64_call_reg(b, X64_RAX);
            xemit_reload_mem(&fc);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x41: { int32_t v; if (xbc_i32(&r, &v) != 0) { fc.err = 1; break; } x64_mov_ri32(b, X64_RAX, (uint32_t)v); xemit_push(&fc, X64_RAX); break; }
        case 0x42: { int64_t v; if (xbc_i64(&r, &v) != 0) { fc.err = 1; break; } x64_mov_ri64(b, X64_RAX, (uint64_t)v); xemit_push(&fc, X64_RAX); break; }
        case 0x43: { if ((size_t)(r.end - r.p) < 4) { fc.err = 1; break; } uint32_t w; memcpy(&w, r.p, 4); r.p += 4; x64_mov_ri32(b, X64_RAX, w); xemit_push(&fc, X64_RAX); break; }
        case 0x44: { if ((size_t)(r.end - r.p) < 8) { fc.err = 1; break; } uint64_t w; memcpy(&w, r.p, 8); r.p += 8; x64_mov_ri64(b, X64_RAX, w); xemit_push(&fc, X64_RAX); break; }
        case 0x45: case 0x50:
            xemit_pop(&fc, X64_RAX);
            x64_test_rr(b, op == 0x50, X64_RAX, X64_RAX);
            x64_setcc(b, X64_E, X64_RAX);
            x64_movzx8(b, X64_RAX, X64_RAX);
            xemit_push(&fc, X64_RAX);
            break;
        case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a:
        case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
        case 0x51: case 0x52: case 0x53: case 0x54: case 0x55:
        case 0x56: case 0x57: case 0x58: case 0x59: case 0x5a: {
            int is64 = (op >= 0x51);
            unsigned idx = is64 ? (op - 0x51u) : (op - 0x46u);
            static const X64Cond tbl[10] = {X64_E, X64_NE, X64_L, X64_B, X64_G,
                                            X64_A, X64_LE, X64_BE, X64_GE, X64_AE};
            xemit_pop(&fc, X64_RCX);
            xemit_pop(&fc, X64_RAX);
            x64_cmp_rr(b, is64, X64_RAX, X64_RCX);
            x64_setcc(b, tbl[idx], X64_RAX);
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
            uint64_t (*fn)(uint64_t) =
                op == 0x67 ? x64_helper_clz32 : op == 0x68 ? x64_helper_ctz32 : op == 0x69 ? x64_helper_pop32 :
                op == 0x79 ? x64_helper_clz64 : op == 0x7a ? x64_helper_ctz64 : x64_helper_pop64;
            xemit_pop(&fc, X64_ARG0);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)fn);
            x64_call_reg(b, X64_RAX);
            xemit_push(&fc, X64_RAX);
            break;
        }
        case 0x6a: case 0x6b: case 0x6c: case 0x71: case 0x72: case 0x73:
        case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
        case 0x7c: case 0x7d: case 0x7e: case 0x83: case 0x84: case 0x85:
        case 0x86: case 0x87: case 0x88: case 0x89: case 0x8a: {
            int is64 = (op >= 0x7c);
            uint8_t base = is64 ? (uint8_t)(op - 0x7c + 0x6a) : op;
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
                if (is64) x64_mov_ri64(b, X64_R8, UINT64_C(0x8000000000000000));
                else x64_mov_ri32(b, X64_R8, 0x80000000u);
                x64_cmp_rr(b, is64, X64_RAX, X64_R8);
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
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_fp_unop);
            x64_call_reg(b, X64_RAX);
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
            xemit_pop(&fc, X64_ARG2);
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_fp_binop);
            x64_call_reg(b, X64_RAX);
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
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            x64_mov_rr(b, 1, X64_ARG2, WX_VSP);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_trunc_trap);
            x64_call_reg(b, X64_RAX);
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
            xemit_pop(&fc, X64_ARG1);
            x64_mov_ri32(b, X64_ARG0, op);
            x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_u2fp);
            x64_call_reg(b, X64_RAX);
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
            if (sub <= 7) {
                xemit_pop(&fc, X64_ARG1);
                x64_mov_ri32(b, X64_ARG0, sub);
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_trunc_sat);
                x64_call_reg(b, X64_RAX);
                xemit_push(&fc, X64_RAX);
            } else if (sub == 10 || sub == 11) {
                uint8_t m1, m2;
                if (xbc_u8(&r, &m1) != 0 || (sub == 10 && xbc_u8(&r, &m2) != 0)) { fc.err = 1; break; }
                xemit_pop(&fc, X64_ARG3);
                xemit_pop(&fc, X64_ARG2);
                xemit_pop(&fc, X64_ARG1);
                x64_mov_rr(b, 1, X64_ARG0, WX_INST);
                x64_mov_ri64(b, X64_RAX,
                             (uint64_t)(uintptr_t)(sub == 10 ? &x64_helper_mem_copy : &x64_helper_mem_fill));
                x64_call_reg(b, X64_RAX);
                x64_test_rr(b, 0, X64_RAX, X64_RAX);
                xfx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, x64_jcc_placeholder(b, X64_NE), &fc.err);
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
                x64_mov_ri64(b, X64_RAX, (uint64_t)(uintptr_t)&x64_helper_atomic_op);
                x64_call_reg(b, X64_RAX);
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
    if (fc.err || fc.ctrl_len != 0) goto fail;

    {
        size_t rp = x64_pos(b);
        for (size_t k = 0; k < fc.ret_len; ++k) x64_patch_fixup(b, fc.ret_fxs[k], rp);
        for (uint32_t k = ftype->result_count; k > 0; --k) {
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

    free(fc.ctrl); free(fc.ret_fxs); free(fc.trap_fxs);
    return x64_ok(b) ? 0 : -1;

fail:
    for (size_t k = 0; k < fc.ctrl_len; ++k) free(fc.ctrl[k].end_fxs);
    free(fc.ctrl); free(fc.ret_fxs); free(fc.trap_fxs);
    return -1;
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
    for (uint32_t i = 0; i < mod->func_count; ++i) {
        out->func_offsets[i] = x64_pos(&b);
        if (xcompile_function(mod, i, &b) != 0) {
            wasm_jit_compiled_destroy(out);
            return -1;
        }
    }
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
    uint32_t compiled = 0;
    for (uint32_t i = 0; i < mod->func_count; ++i) {
        size_t saved_len = b.len;
        size_t off = x64_pos(&b);
        if (xcompile_function(mod, i, &b) == 0 && x64_ok(&b)) {
            out->func_offsets[i] = off;
            ++compiled;
        } else {
            int full = b.overflow;
            b.len = saved_len;
            b.overflow = 0;
            b.error = 0;
            out->func_offsets[i] = SIZE_MAX;
            if (full) break;
        }
    }
    out->code_bytes = x64_pos(&b);
    if (out_compiled_count) *out_compiled_count = compiled;
    return 0;
}

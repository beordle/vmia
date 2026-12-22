#include "wasm_jit.h"
#include "atomic_helpers.h"

#include "arch/emit/aarch64_asm.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Fixed callee-saved registers inside every JIT-compiled WASM function:
//   x19 : WasmJitInstance *inst
//   x20 : uint8_t *mem           (cached inst->mem)
//   x21 : uint64_t mem_size      (cached inst->mem_size)
//   x22 : uint64_t *locals       (base of this function's locals on inst->stack)
//   x23 : uint64_t *vsp          (virtual operand stack pointer, grows upward by 8)
//   x24 : uint64_t *args_res     (caller's args_and_results buffer)
enum {
    R_INST = 19,
    R_MEM = 20,
    R_MSZ = 21,
    R_LOC = 22,
    R_VSP = 23,
    R_ARGS = 24,
};

// ---- C runtime helpers (invoked via BLR for rare/complex ops) -------------------------------

static int helper_call_func(WasmJitInstance *inst, uint32_t func_idx, uint64_t *args_res) {
    return wasm_jit_call(inst, func_idx, args_res);
}

static int helper_call_indirect(WasmJitInstance *inst, uint32_t type_idx, uint32_t elem_idx, uint64_t *args_res) {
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
    // Check type equality (structural comparison of param/result signatures)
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

static uint64_t helper_popcnt32(uint64_t v) { return (uint64_t)__builtin_popcount((uint32_t)v); }
static uint64_t helper_popcnt64(uint64_t v) { return (uint64_t)__builtin_popcountll(v); }

static uint64_t helper_mem_grow(WasmJitInstance *inst, uint32_t delta) {
    return (uint64_t)wasm_jit_memory_grow(inst, delta);
}

static int helper_mem_copy(WasmJitInstance *inst, uint32_t dst, uint32_t src, uint32_t len) {
    if ((uint64_t)dst + (uint64_t)len > inst->mem_size || (uint64_t)src + (uint64_t)len > inst->mem_size) {
        inst->last_trap = WASM_TRAP_MEM_OOB;
        return WASM_TRAP_MEM_OOB;
    }
    if (len > 0) memmove(inst->mem + dst, inst->mem + src, len);
    return 0;
}

static int helper_mem_fill(WasmJitInstance *inst, uint32_t dst, uint32_t val, uint32_t len) {
    if ((uint64_t)dst + (uint64_t)len > inst->mem_size) {
        inst->last_trap = WASM_TRAP_MEM_OOB;
        return WASM_TRAP_MEM_OOB;
    }
    if (len > 0) memset(inst->mem + dst, (int)(val & 0xffu), len);
    return 0;
}

static void helper_atomic_op(WasmJitInstance *inst, uint32_t sub, uint64_t ea, uint64_t *vals) {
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

static uint64_t helper_fp_unop(uint32_t op, uint64_t a) {
    if (op >= 0x8d && op <= 0x90) { // f32 ceil/floor/trunc/nearest
        float f;
        uint32_t w = (uint32_t)a;
        memcpy(&f, &w, 4);
        if (op == 0x8d) f = ceilf(f);
        else if (op == 0x8e) f = floorf(f);
        else if (op == 0x8f) f = truncf(f);
        else f = nearbyintf(f);
        memcpy(&w, &f, 4);
        return w;
    }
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

static uint64_t helper_fp_binop(uint32_t op, uint64_t a, uint64_t b) {
    if (op == 0x96 || op == 0x97 || op == 0x98) { // f32 min/max/copysign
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

static int helper_trunc_trap(uint32_t op, uint64_t bits, uint64_t *out) {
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
    case 0xa8: case 0xaa: // i32.trunc_f32/f64_s: [-2147483648.0, 2147483647.0]
        if (td < -2147483648.0 || td >= 2147483648.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint32_t)(int32_t)td;
        return 0;
    case 0xa9: case 0xab: // i32.trunc_f32/f64_u: [0.0, 4294967295.0]
        if (td < 0.0 || td >= 4294967296.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint32_t)td;
        return 0;
    case 0xae: case 0xb0: // i64.trunc_f32/f64_s: [-2^63, 2^63)
        if (td < -9223372036854775808.0 || td >= 9223372036854775808.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint64_t)(int64_t)td;
        return 0;
    default: // 0xaf, 0xb1: i64.trunc_f32/f64_u: [0, 2^64)
        if (td < 0.0 || td >= 18446744073709551616.0) return WASM_TRAP_INT_OVERFLOW;
        *out = (uint64_t)td;
        return 0;
    }
}

static uint64_t helper_trunc_sat(uint32_t subop, uint64_t bits) {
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
    case 0: case 2: // i32.trunc_sat_f32/f64_s
        if (d >= 2147483648.0) return 0x7fffffffu;
        if (d <= -2147483648.0) return 0x80000000u;
        return (uint32_t)(int32_t)d;
    case 1: case 3: // i32.trunc_sat_f32/f64_u
        if (d >= 4294967296.0) return 0xffffffffu;
        if (d <= 0.0) return 0;
        return (uint32_t)d;
    case 4: case 6: // i64.trunc_sat_f32/f64_s
        if (d >= 9223372036854775808.0) return (uint64_t)INT64_MAX;
        if (d <= -9223372036854775808.0) return UINT64_C(1) << 63;
        return (uint64_t)(int64_t)d;
    default: // i64.trunc_sat_f32/f64_u
        if (d >= 18446744073709551616.0) return UINT64_MAX;
        if (d <= 0.0) return 0;
        return (uint64_t)d;
    }
}

// ---- Bytecode reader ------------------------------------------------------------------------

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} Bc;

static int bc_u8(Bc *r, uint8_t *out) {
    if (r->p >= r->end) return -1;
    *out = *r->p++;
    return 0;
}

static int bc_u32(Bc *r, uint32_t *out) {
    uint32_t v = 0;
    unsigned shift = 0;
    for (int i = 0; i < 5; ++i) {
        uint8_t b;
        if (bc_u8(r, &b) != 0) return -1;
        v |= (uint32_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) {
            *out = v;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int bc_i32(Bc *r, int32_t *out) {
    uint32_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (int i = 0; i < 5; ++i) {
        if (bc_u8(r, &b) != 0) return -1;
        v |= (uint32_t)(b & 0x7fu) << shift;
        shift += 7;
        if (!(b & 0x80u)) {
            if (shift < 32 && (b & 0x40u)) v |= (~0u << shift);
            *out = (int32_t)v;
            return 0;
        }
    }
    return -1;
}

static int bc_i64(Bc *r, int64_t *out) {
    uint64_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (int i = 0; i < 10; ++i) {
        if (bc_u8(r, &b) != 0) return -1;
        v |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
        if (!(b & 0x80u)) {
            if (shift < 64 && (b & 0x40u)) v |= (~UINT64_C(0) << shift);
            *out = (int64_t)v;
            return 0;
        }
    }
    return -1;
}

// ---- Control stack & compiler state ---------------------------------------------------------

typedef enum { CTRL_FUNC = 0, CTRL_BLOCK, CTRL_LOOP, CTRL_IF } CtrlKind;

typedef struct {
    CtrlKind kind;
    uint32_t param_arity;
    uint32_t result_arity;
    uint32_t base_depth; // operand stack depth at block entry (excluding params)
    size_t start_pos;
    A64Fixup else_fx;
    int has_else;
    int unreachable;
    A64Fixup *end_fxs;
    size_t end_len;
    size_t end_cap;
} CtrlFrame;

typedef enum { VS_REG = 0, VS_LOCAL = 1, VS_CONST = 2, VS_V128_REG = 3, VS_V128_LOCAL = 4 } VSlotKind;

#define VF_SXTW 1u

typedef struct {
    VSlotKind kind;
    uint8_t reg;        // GPR (VS_REG/VS_LOCAL) or NEON Q-reg (VS_V128_REG/VS_V128_LOCAL)
    uint8_t flags;      // VF_SXTW if v128 lanes are sign-extended from i32x2
    uint64_t imm;       // for VS_CONST
} VSlot;

#define VSTK_MAX 32

static const uint8_t k_vregs[9] = {1, 2, 3, 4, 5, 6, 7, 8, 13};
static const uint8_t k_qregs[8] = {16, 17, 18, 19, 20, 21, 22, 23};

typedef struct {
    size_t word_idx;
    uint32_t target_def_idx;
} AotCallSite;

typedef struct {
    AotCallSite *sites;
    size_t len;
    size_t cap;
} AotCallList;

static void aot_call_push(AotCallList *cl, size_t word_idx, uint32_t target_def_idx, int *err) {
    if (*err) return;
    if (cl->len == cl->cap) {
        size_t nc = cl->cap ? cl->cap * 2u : 32u;
        AotCallSite *p = (AotCallSite *)realloc(cl->sites, nc * sizeof(*p));
        if (!p) {
            *err = 1;
            return;
        }
        cl->sites = p;
        cl->cap = nc;
    }
    cl->sites[cl->len++] = (AotCallSite){word_idx, target_def_idx};
}

typedef struct {
    const WasmJitModule *mod;
    A64Buf *b;
    uint32_t nlocals;
    uint32_t result_count;
    uint32_t depth; // current logical operand stack depth above locals
    int has_mem_ops;
    AotCallList *aot_calls;

    VSlot vstk[VSTK_MAX];
    uint32_t vlen;
    uint32_t vreg_used;       // bitmask over k_vregs[0..8]
    uint32_t vreg_avail_mask; // bitmask of k_vregs[0..8] not claimed by pinned locals
    uint32_t qreg_used;       // bitmask over k_qregs[0..7]
    uint8_t caller_pin_reg[10];
    uint32_t caller_pin_slot[10];
    uint32_t caller_pin_count;

    CtrlFrame *ctrl;
    size_t ctrl_len;
    size_t ctrl_cap;

    A64Fixup *ret_fxs;
    size_t ret_len;
    size_t ret_cap;

    A64Fixup *trap_fxs;
    size_t trap_len;
    size_t trap_cap;

    int err;
} FnComp;

enum {
    HLP_CALL_FUNC = 0,
    HLP_CALL_INDIRECT = 1,
    HLP_MEM_GROW = 2,
    HLP_POPCNT32 = 3,
    HLP_POPCNT64 = 4,
    HLP_FP_UNOP = 5,
    HLP_FP_BINOP = 6,
    HLP_TRUNC_TRAP = 7,
    HLP_TRUNC_SAT = 8,
    HLP_MEM_COPY = 9,
    HLP_MEM_FILL = 10,
    HLP_ATOMIC_OP = 11,
};

const uintptr_t *wasm_jit_a64_helpers(void) {
    static uintptr_t tbl[12];
    static int init = 0;
    if (!init) {
        tbl[HLP_CALL_FUNC] = (uintptr_t)&helper_call_func;
        tbl[HLP_CALL_INDIRECT] = (uintptr_t)&helper_call_indirect;
        tbl[HLP_MEM_GROW] = (uintptr_t)&helper_mem_grow;
        tbl[HLP_POPCNT32] = (uintptr_t)&helper_popcnt32;
        tbl[HLP_POPCNT64] = (uintptr_t)&helper_popcnt64;
        tbl[HLP_FP_UNOP] = (uintptr_t)&helper_fp_unop;
        tbl[HLP_FP_BINOP] = (uintptr_t)&helper_fp_binop;
        tbl[HLP_TRUNC_TRAP] = (uintptr_t)&helper_trunc_trap;
        tbl[HLP_TRUNC_SAT] = (uintptr_t)&helper_trunc_sat;
        tbl[HLP_MEM_COPY] = (uintptr_t)&helper_mem_copy;
        tbl[HLP_MEM_FILL] = (uintptr_t)&helper_mem_fill;
        tbl[HLP_ATOMIC_OP] = (uintptr_t)&helper_atomic_op;
        init = 1;
    }
    return tbl;
}

static void emit_save_caller_pinned(FnComp *fc) {
    for (uint32_t i = 0; i < fc->caller_pin_count; ++i) {
        uint64_t off = (uint64_t)fc->caller_pin_slot[i] * 8u;
        if (off <= 0xfffu * 8u) {
            a64_str_uimm(fc->b, 3, fc->caller_pin_reg[i], R_LOC, (uint32_t)off);
        } else {
            a64_mov_imm64(fc->b, 16, off);
            a64_str_reg(fc->b, 3, fc->caller_pin_reg[i], R_LOC, 16);
        }
    }
}

static void emit_reload_caller_pinned(FnComp *fc) {
    for (uint32_t i = 0; i < fc->caller_pin_count; ++i) {
        uint64_t off = (uint64_t)fc->caller_pin_slot[i] * 8u;
        if (off <= 0xfffu * 8u) {
            a64_ldr_uimm(fc->b, 3, fc->caller_pin_reg[i], R_LOC, (uint32_t)off);
        } else {
            a64_mov_imm64(fc->b, 16, off);
            a64_ldr_reg(fc->b, 3, fc->caller_pin_reg[i], R_LOC, 16);
        }
    }
}

static void emit_call_helper_raw(FnComp *fc, unsigned slot, uintptr_t fn_ptr) {
    if (fc->mod->aot_pic) {
        a64_ldr_uimm(fc->b, 3, 16, R_INST, (uint32_t)offsetof(WasmJitInstance, helpers));
        a64_ldr_uimm(fc->b, 3, 16, 16, slot * 8u);
    } else {
        a64_mov_imm64(fc->b, 16, (uint64_t)fn_ptr);
    }
    a64_blr(fc->b, 16);
}

static void emit_call_helper(FnComp *fc, unsigned slot, uintptr_t fn_ptr) {
    emit_save_caller_pinned(fc);
    emit_call_helper_raw(fc, slot, fn_ptr);
    emit_reload_caller_pinned(fc);
}

static void fx_push(A64Fixup **arr, size_t *len, size_t *cap, A64Fixup fx, int *err) {
    if (*err) return;
    if (*len == *cap) {
        size_t nc = *cap ? *cap * 2 : 16;
        A64Fixup *p = (A64Fixup *)realloc(*arr, nc * sizeof(*p));
        if (!p) {
            *err = 1;
            return;
        }
        *arr = p;
        *cap = nc;
    }
    (*arr)[(*len)++] = fx;
}

static CtrlFrame *ctrl_push(FnComp *fc, CtrlKind kind, uint32_t pa, uint32_t ra) {
    if (fc->ctrl_len == fc->ctrl_cap) {
        size_t nc = fc->ctrl_cap ? fc->ctrl_cap * 2 : 32;
        CtrlFrame *p = (CtrlFrame *)realloc(fc->ctrl, nc * sizeof(*p));
        if (!p) {
            fc->err = 1;
            return NULL;
        }
        fc->ctrl = p;
        fc->ctrl_cap = nc;
    }
    CtrlFrame *f = &fc->ctrl[fc->ctrl_len++];
    memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->param_arity = pa;
    f->result_arity = ra;
    f->base_depth = fc->depth >= pa ? fc->depth - pa : 0;
    f->start_pos = a64_pos(fc->b);
    return f;
}

// ---- Virtual Register Stack (Reg-Stack) & Low-level emitter macros --------------------------
//
// Invariant: R_VSP points to R_LOC + (nlocals + depth - vlen) * 8.
// vflush_all() only uses x10 and x16 as temps (never clobbers x0, x9, x11).

static void vfree_reg(FnComp *fc, unsigned reg) {
    for (uint32_t i = 0; i < 9u; ++i) {
        if (k_vregs[i] == reg) {
            fc->vreg_used &= ~(1u << i);
            return;
        }
    }
}

static void vfree_qreg(FnComp *fc, unsigned reg) {
    for (uint32_t i = 0; i < 8u; ++i) {
        if (k_qregs[i] == reg) {
            fc->qreg_used &= ~(1u << i);
            return;
        }
    }
}

static void vspill_bottom(FnComp *fc) {
    if (fc->vlen == 0) return;
    VSlot s = fc->vstk[0];
    if (s.kind == VS_V128_REG || s.kind == VS_V128_LOCAL) {
        a64_str_q_uimm(fc->b, s.reg, R_VSP, 0);
        if (s.kind == VS_V128_REG) vfree_qreg(fc, s.reg);
        a64_add_imm(fc->b, 1, R_VSP, R_VSP, 16, 0);
    } else if (s.kind == VS_REG) {
        a64_str_uimm(fc->b, 3, s.reg, R_VSP, 0);
        vfree_reg(fc, s.reg);
        a64_add_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    } else if (s.kind == VS_LOCAL) {
        a64_str_uimm(fc->b, 3, s.reg, R_VSP, 0);
        a64_add_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    } else {
        if (s.imm == 0) {
            a64_str_uimm(fc->b, 3, A64_ZR, R_VSP, 0);
        } else {
            a64_mov_imm64(fc->b, 16, s.imm);
            a64_str_uimm(fc->b, 3, 16, R_VSP, 0);
        }
        a64_add_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    }
    fc->vlen--;
    if (fc->vlen > 0) memmove(&fc->vstk[0], &fc->vstk[1], fc->vlen * sizeof(VSlot));
}

static void vflush_all(FnComp *fc) {
    while (fc->vlen > 0) vspill_bottom(fc);
}

static void vdiscard_all(FnComp *fc) {
    fc->vlen = 0;
    fc->vreg_used = 0;
    fc->qreg_used = 0;
}

static unsigned valloc_qreg(FnComp *fc) {
    for (;;) {
        for (uint32_t i = 0; i < 8u; ++i) {
            if ((fc->qreg_used & (1u << i)) == 0) {
                fc->qreg_used |= (1u << i);
                return k_qregs[i];
            }
        }
        if (fc->vlen == 0) {
            fc->qreg_used = 0;
            continue;
        }
        vspill_bottom(fc);
    }
}

static void vdetach_qlocal(FnComp *fc, unsigned qreg) {
    for (uint32_t i = 0; i < fc->vlen; ++i) {
        if (fc->vstk[i].kind == VS_V128_LOCAL && fc->vstk[i].reg == qreg) {
            unsigned r = valloc_qreg(fc);
            int found = 0;
            for (uint32_t j = 0; j < fc->vlen; ++j) {
                if (fc->vstk[j].kind == VS_V128_LOCAL && fc->vstk[j].reg == qreg) {
                    a64_vorr(fc->b, r, qreg, qreg);
                    fc->vstk[j].kind = VS_V128_REG;
                    fc->vstk[j].reg = (uint8_t)r;
                    found = 1;
                    break;
                }
            }
            if (!found) vfree_qreg(fc, r);
            vdetach_qlocal(fc, qreg);
            return;
        }
    }
}

static void vpush_qreg(FnComp *fc, unsigned qreg) {
    if (fc->vlen >= VSTK_MAX) vspill_bottom(fc);
    fc->vstk[fc->vlen++] = (VSlot){.kind = VS_V128_REG, .reg = (uint8_t)qreg, .imm = 0};
    fc->depth += 2;
}

static void vpush_qlocal(FnComp *fc, unsigned qreg) {
    if (fc->vlen >= VSTK_MAX) vspill_bottom(fc);
    fc->vstk[fc->vlen++] = (VSlot){.kind = VS_V128_LOCAL, .reg = (uint8_t)qreg, .imm = 0};
    fc->depth += 2;
}

static unsigned vpop_q(FnComp *fc, unsigned fallback) {
    if (fc->depth >= 2) fc->depth -= 2;
    else fc->depth = 0;
    if (fc->vlen > 0) {
        VSlot s = fc->vstk[--fc->vlen];
        if (s.kind == VS_V128_REG) {
            vfree_qreg(fc, s.reg);
            return s.reg;
        }
        if (s.kind == VS_V128_LOCAL) {
            return s.reg;
        }
        // Unexpected non-v128 slot; shouldn't happen in valid Wasm
        fc->vlen++;
        vflush_all(fc);
    }
    a64_sub_imm(fc->b, 1, R_VSP, R_VSP, 16, 0);
    a64_ldr_q_uimm(fc->b, fallback, R_VSP, 0);
    return fallback;
}

static unsigned valloc_reg(FnComp *fc) {
    for (;;) {
        for (uint32_t i = 0; i < 9u; ++i) {
            if ((fc->vreg_avail_mask & (1u << i)) != 0 && (fc->vreg_used & (1u << i)) == 0) {
                fc->vreg_used |= (1u << i);
                return k_vregs[i];
            }
        }
        // Pool full: spill bottom-most virtual slot until a register frees up
        if (fc->vlen == 0) {
            fc->vreg_used = 0;
            continue;
        }
        vspill_bottom(fc);
    }
}

static void vdetach_local(FnComp *fc, unsigned lreg) {
    for (uint32_t i = 0; i < fc->vlen; ++i) {
        if (fc->vstk[i].kind == VS_LOCAL && fc->vstk[i].reg == lreg) {
            unsigned r = valloc_reg(fc);
            int found = 0;
            for (uint32_t j = 0; j < fc->vlen; ++j) {
                if (fc->vstk[j].kind == VS_LOCAL && fc->vstk[j].reg == lreg) {
                    a64_mov_reg(fc->b, 1, r, lreg);
                    fc->vstk[j].kind = VS_REG;
                    fc->vstk[j].reg = (uint8_t)r;
                    found = 1;
                    break;
                }
            }
            if (!found) vfree_reg(fc, r);
            vdetach_local(fc, lreg);
            return;
        }
    }
}

static void vpush_slot(FnComp *fc, VSlot s) {
    if (fc->vlen >= VSTK_MAX) vspill_bottom(fc);
    fc->vstk[fc->vlen++] = s;
    fc->depth++;
}

static void vpush_const(FnComp *fc, uint64_t imm) {
    vpush_slot(fc, (VSlot){.kind = VS_CONST, .reg = 0, .imm = imm});
}

static void vpush_local(FnComp *fc, unsigned lreg) {
    vpush_slot(fc, (VSlot){.kind = VS_LOCAL, .reg = (uint8_t)lreg, .imm = 0});
}

static void vpush_reg(FnComp *fc, unsigned reg) {
    vpush_slot(fc, (VSlot){.kind = VS_REG, .reg = (uint8_t)reg, .imm = 0});
}

// Pops top of stack into any readable register (returns pinned local or freed scratch reg
// with ZERO instructions when possible; uses `fallback` if constant or in memory).
static unsigned vpop_any(FnComp *fc, unsigned fallback) {
    if (fc->depth > 0) fc->depth--;
    if (fc->vlen > 0) {
        VSlot s = fc->vstk[--fc->vlen];
        if (s.kind == VS_REG) {
            vfree_reg(fc, s.reg);
            return s.reg;
        }
        if (s.kind == VS_LOCAL) {
            return s.reg;
        }
        a64_mov_imm64(fc->b, fallback, s.imm);
        return fallback;
    }
    a64_sub_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    a64_ldr_uimm(fc->b, 3, fallback, R_VSP, 0);
    return fallback;
}

static int vpeek_const(const FnComp *fc, uint64_t *out) {
    if (fc->vlen > 0 && fc->vstk[fc->vlen - 1].kind == VS_CONST) {
        *out = fc->vstk[fc->vlen - 1].imm;
        return 1;
    }
    return 0;
}

static void vdrop_top(FnComp *fc) {
    if (fc->depth > 0) fc->depth--;
    if (fc->vlen > 0) {
        VSlot s = fc->vstk[--fc->vlen];
        if (s.kind == VS_REG) vfree_reg(fc, s.reg);
    } else {
        a64_sub_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    }
}

static void emit_push(FnComp *fc, unsigned reg) {
    unsigned dst = valloc_reg(fc);
    if (dst != reg) a64_mov_reg(fc->b, 1, dst, reg);
    vpush_reg(fc, dst);
}

static void emit_pop(FnComp *fc, unsigned reg) {
    if (fc->depth > 0) fc->depth--;
    if (fc->vlen > 0) {
        VSlot s = fc->vstk[--fc->vlen];
        if (s.kind == VS_REG) {
            if (s.reg != reg) a64_mov_reg(fc->b, 1, reg, s.reg);
            vfree_reg(fc, s.reg);
        } else if (s.kind == VS_LOCAL) {
            if (s.reg != reg) a64_mov_reg(fc->b, 1, reg, s.reg);
        } else {
            a64_mov_imm64(fc->b, reg, s.imm);
        }
        return;
    }
    a64_sub_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    a64_ldr_uimm(fc->b, 3, reg, R_VSP, 0);
}

static void emit_set_vsp_depth(FnComp *fc, uint32_t target_depth) {
    uint64_t byte_off = (uint64_t)(fc->nlocals + target_depth) * 8u;
    if (byte_off <= 0xfffu) {
        a64_add_imm(fc->b, 1, R_VSP, R_LOC, (uint32_t)byte_off, 0);
    } else {
        a64_mov_imm64(fc->b, 16, byte_off);
        a64_add_reg(fc->b, 1, R_VSP, R_LOC, 16);
    }
}

static void emit_reload_mem(FnComp *fc) {
    if (!fc->has_mem_ops) return;
    a64_ldr_uimm(fc->b, 3, R_MEM, R_INST, (uint32_t)offsetof(WasmJitInstance, mem));
    if (!fc->mod->use_guard_pages) {
        a64_ldr_uimm(fc->b, 3, R_MSZ, R_INST, (uint32_t)offsetof(WasmJitInstance, mem_size));
    }
}

static void emit_trap(FnComp *fc, WasmTrap trap) {
    a64_mov_imm32(fc->b, 0, (uint32_t)trap);
    a64_str_uimm(fc->b, 2, 0, R_INST, (uint32_t)offsetof(WasmJitInstance, last_trap));
    fx_push(&fc->trap_fxs, &fc->trap_len, &fc->trap_cap, a64_b_placeholder(fc->b), &fc->err);
}

static void emit_branch_to(FnComp *fc, uint32_t rel_depth) {
    if (rel_depth >= fc->ctrl_len) {
        fc->err = 1;
        return;
    }
    CtrlFrame *t = &fc->ctrl[fc->ctrl_len - 1 - rel_depth];
    uint32_t arity = (t->kind == CTRL_LOOP) ? t->param_arity : t->result_arity;
    if (arity == 1) {
        // Pop top value into x9 without mutating compile-time depth (caller resets depth if unconditional)
        a64_sub_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
        a64_ldr_uimm(fc->b, 3, 9, R_VSP, 0);
        emit_set_vsp_depth(fc, t->base_depth);
        a64_str_uimm(fc->b, 3, 9, R_VSP, 0);
        a64_add_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
    } else if (arity == 0) {
        emit_set_vsp_depth(fc, t->base_depth);
    } else {
        // Multi-value unwind: copy `arity` slots down to base_depth
        uint64_t bytes = (uint64_t)arity * 8u;
        a64_mov_imm64(fc->b, 11, bytes);
        a64_sub_reg(fc->b, 1, 10, R_VSP, 11); // src = R_VSP - arity*8
        emit_set_vsp_depth(fc, t->base_depth);
        for (uint32_t k = 0; k < arity; ++k) {
            a64_ldr_uimm(fc->b, 3, 9, 10, k * 8u);
            a64_str_uimm(fc->b, 3, 9, R_VSP, 0);
            a64_add_imm(fc->b, 1, R_VSP, R_VSP, 8, 0);
        }
    }

    if (t->kind == CTRL_LOOP) {
        a64_b_to(fc->b, t->start_pos);
    } else if (t->kind == CTRL_FUNC) {
        fx_push(&fc->ret_fxs, &fc->ret_len, &fc->ret_cap, a64_b_placeholder(fc->b), &fc->err);
    } else {
        fx_push(&t->end_fxs, &t->end_len, &t->end_cap, a64_b_placeholder(fc->b), &fc->err);
    }
}

static void emit_mem_ea_check(FnComp *fc, uint32_t offset, uint32_t width) {
    // Pops i32 base addr -> computes 64-bit ea in x9; traps WASM_TRAP_MEM_OOB if ea + width > R_MSZ
    // (omitted when use_guard_pages != 0: hardware PROT_NONE guard traps into WASM_TRAP_MEM_OOB).
    unsigned ra = vpop_any(fc, 9);
    a64_uxtw(fc->b, 9, ra);
    if (offset > 0) {
        if (offset <= 0xfffu) {
            a64_add_imm(fc->b, 1, 9, 9, offset, 0);
        } else {
            a64_mov_imm64(fc->b, 10, offset);
            a64_add_reg(fc->b, 1, 9, 9, 10);
        }
    }
    if (fc->mod->use_guard_pages) return;
    a64_add_imm(fc->b, 1, 10, 9, width, 0); // x9 <= 2^33 so no 64-bit overflow possible
    a64_cmp_reg(fc->b, 1, 10, R_MSZ);
    A64Fixup ok_fx = a64_b_cond_placeholder(fc->b, A64_LS);
    emit_trap(fc, WASM_TRAP_MEM_OOB);
    a64_patch_fixup(fc->b, ok_fx, a64_pos(fc->b));
}

static void emit_v128_push(FnComp *fc, unsigned qreg) {
    unsigned qd = valloc_qreg(fc);
    if (qd != qreg) a64_vorr(fc->b, qd, qreg, qreg);
    vpush_qreg(fc, qd);
}

static void emit_v128_pop(FnComp *fc, unsigned qreg) {
    unsigned qs = vpop_q(fc, qreg);
    if (qs != qreg) a64_vorr(fc->b, qreg, qs, qs);
}

static int parse_block_type(const WasmJitModule *mod, Bc *r, uint32_t *pa, uint32_t *ra) {
    if (r->p >= r->end) return -1;
    uint8_t b = *r->p;
    if (b == 0x40) {
        r->p++;
        *pa = 0;
        *ra = 0;
        return 0;
    }
    if (b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) {
        r->p++;
        *pa = 0;
        *ra = 1;
        return 0;
    }
    if (b == 0x7b) {
        r->p++;
        *pa = 0;
        *ra = 2;
        return 0;
    }
    int32_t tidx;
    if (bc_i32(r, &tidx) != 0 || tidx < 0 || (uint32_t)tidx >= mod->type_count) return -1;
    uint32_t ps = 0, rs = 0;
    for (uint32_t i = 0; i < mod->types[tidx].param_count; ++i)
        ps += (mod->types[tidx].params[i] == 0x7bu) ? 2u : 1u;
    for (uint32_t i = 0; i < mod->types[tidx].result_count; ++i)
        rs += (mod->types[tidx].results[i] == 0x7bu) ? 2u : 1u;
    *pa = ps;
    *ra = rs;
    return 0;
}

// Fast linear bytecode pre-scanner: detects memory ops and ranks scalar locals by
// loop-depth-weighted access frequency for multi-register pinning (up to 7 callee-saved regs).
static void prescan_func(const uint8_t *body_start, const uint8_t *body_end, uint32_t nlocals,
                         const uint8_t *local_types, int use_guard_pages,
                         int8_t *local_pin_reg, int *out_has_mem_ops) {
    uint64_t *score = (uint64_t *)calloc(nlocals ? nlocals : 1, sizeof(uint64_t));
    int has_mem = 0;
    int has_calls = 0;
    int has_x12_ops = 0;
    int scan_ok = (score != NULL);
    uint32_t loop_depth = 0;
    uint8_t ctrl_is_loop[256];
    uint32_t cdepth = 0;

    Bc r = {body_start, body_end};
    while (scan_ok && r.p < r.end) {
        uint8_t op;
        if (bc_u8(&r, &op) != 0) { scan_ok = 0; break; }
        switch (op) {
        case 0x00: case 0x01: case 0x05: case 0x0f: case 0x1a: case 0x1b:
            break;
        case 0x02: case 0x03: case 0x04: { // block / loop / if
            if (r.p >= r.end) { scan_ok = 0; break; }
            uint8_t bt = *r.p;
            if (bt == 0x40 || bt == 0x7f || bt == 0x7e || bt == 0x7d || bt == 0x7c || bt == 0x7b) {
                r.p++;
            } else {
                int32_t tidx;
                if (bc_i32(&r, &tidx) != 0) { scan_ok = 0; break; }
            }
            int is_l = (op == 0x03);
            if (cdepth < 256) ctrl_is_loop[cdepth] = (uint8_t)is_l;
            cdepth++;
            if (is_l) loop_depth++;
            break;
        }
        case 0x0b: // end
            if (cdepth > 0) {
                cdepth--;
                if (cdepth < 256 && ctrl_is_loop[cdepth] && loop_depth > 0) loop_depth--;
            }
            break;
        case 0x0c: case 0x0d: case 0x10: case 0x23: case 0x24: {
            uint32_t u;
            if (op == 0x10) has_calls = 1;
            if (bc_u32(&r, &u) != 0) scan_ok = 0;
            break;
        }
        case 0x0e: { // br_table
            uint32_t n, u;
            has_x12_ops = 1;
            if (bc_u32(&r, &n) != 0) { scan_ok = 0; break; }
            for (uint32_t i = 0; i <= n; ++i) {
                if (bc_u32(&r, &u) != 0) { scan_ok = 0; break; }
            }
            break;
        }
        case 0x11: { // call_indirect
            uint32_t a, b2;
            has_calls = 1;
            if (bc_u32(&r, &a) != 0 || bc_u32(&r, &b2) != 0) scan_ok = 0;
            break;
        }
        case 0x1c: { // select t*
            uint32_t n;
            uint8_t vt;
            if (bc_u32(&r, &n) != 0) { scan_ok = 0; break; }
            for (uint32_t i = 0; i < n; ++i) if (bc_u8(&r, &vt) != 0) { scan_ok = 0; break; }
            break;
        }
        case 0x20: case 0x21: case 0x22: { // local.get / set / tee
            uint32_t idx;
            if (bc_u32(&r, &idx) != 0) { scan_ok = 0; break; }
            if (idx < nlocals) {
                unsigned sh = loop_depth < 6u ? loop_depth * 3u : 18u;
                score[idx] += (UINT64_C(1) << sh);
            }
            break;
        }
        case 0x28: case 0x29: case 0x2a: case 0x2b:
        case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35:
        case 0x36: case 0x37: case 0x38: case 0x39:
        case 0x3a: case 0x3b: case 0x3c: case 0x3d:
        case 0x3e: {
            uint32_t a, o;
            has_mem = 1;
            if (bc_u32(&r, &a) != 0 || bc_u32(&r, &o) != 0) scan_ok = 0;
            break;
        }
        case 0x3f: case 0x40: {
            uint8_t m;
            has_mem = 1;
            if (op == 0x40) has_calls = 1;
            if (bc_u8(&r, &m) != 0) scan_ok = 0;
            break;
        }
        case 0x41: { int32_t v; if (bc_i32(&r, &v) != 0) scan_ok = 0; break; }
        case 0x42: { int64_t v; if (bc_i64(&r, &v) != 0) scan_ok = 0; break; }
        case 0x43: if ((size_t)(r.end - r.p) < 4) scan_ok = 0; else r.p += 4; break;
        case 0x44: if ((size_t)(r.end - r.p) < 8) scan_ok = 0; else r.p += 8; break;
        case 0xfc: {
            uint32_t sub;
            has_calls = 1;
            if (bc_u32(&r, &sub) != 0) { scan_ok = 0; break; }
            if (sub <= 7u) break;
            has_mem = 1;
            if (sub == 10u) { uint8_t a, b2; if (bc_u8(&r, &a) != 0 || bc_u8(&r, &b2) != 0) scan_ok = 0; }
            else if (sub == 11u) { uint8_t a; if (bc_u8(&r, &a) != 0) scan_ok = 0; }
            else scan_ok = 0;
            break;
        }
        case 0xfd: {
            uint32_t sub;
            has_x12_ops = 1;
            if (bc_u32(&r, &sub) != 0) { scan_ok = 0; break; }
            if (sub <= 0x0bu || sub == 0x5cu || sub == 0x5du) {
                uint32_t a, o;
                has_mem = 1;
                if (bc_u32(&r, &a) != 0 || bc_u32(&r, &o) != 0) scan_ok = 0;
            } else if (sub == 0x0cu || sub == 0x0du) {
                if ((size_t)(r.end - r.p) < 16) scan_ok = 0; else r.p += 16;
            } else if (sub >= 0x15u && sub <= 0x22u) {
                uint8_t ln;
                if (bc_u8(&r, &ln) != 0) scan_ok = 0;
            } else if (sub >= 0x54u && sub <= 0x5bu) {
                uint32_t a, o;
                uint8_t ln;
                has_mem = 1;
                if (bc_u32(&r, &a) != 0 || bc_u32(&r, &o) != 0 || bc_u8(&r, &ln) != 0) scan_ok = 0;
            } else if (sub > 0xffu) {
                scan_ok = 0;
            }
            break;
        }
        case 0xfe:
            has_mem = 1;
            has_calls = 1;
            has_x12_ops = 1;
            scan_ok = 0;
            break;
        default:
            if (op >= 0x45 && op <= 0xc4) {
                if (op == 0x69 || op == 0x7b || (op >= 0x8b && op <= 0x9e) ||
                    (op >= 0xa4 && op <= 0xab) || (op >= 0xae && op <= 0xb1)) {
                    has_calls = 1;
                }
                if (op == 0x6d || op == 0x6f || op == 0x7f || op == 0x81) {
                    has_x12_ops = 1;
                }
                break;
            }
            scan_ok = 0;
            break;
        }
    }

    if (!scan_ok) { has_mem = 1; has_calls = 1; has_x12_ops = 1; }
    *out_has_mem_ops = has_mem;

    for (uint32_t i = 0; i < nlocals; ++i) local_pin_reg[i] = -1;

    // Pin up to 14-15 scalar locals:
    // - Leaf functions put zero-save caller-saved GPRs first (avoiding prologue stp/ldp).
    // - Non-leaf functions put callee-saved GPRs first, then spill-around-call caller-saved GPRs
    //   so hot loops in functions with a cold call (e.g., zeroize/memcpy) keep all 14+ locals in regs!
    uint8_t pool[16];
    uint32_t npool = 0;
    if (!has_calls) {
        pool[npool++] = 14;
        pool[npool++] = 15;
        if (!has_x12_ops) pool[npool++] = 12;
        pool[npool++] = 13;
        pool[npool++] = 8;
        pool[npool++] = 7;
        pool[npool++] = 6;
    }
    pool[npool++] = 25;
    pool[npool++] = 26;
    pool[npool++] = 27;
    pool[npool++] = 28;
    pool[npool++] = 24; // R_ARGS is spilled to [sp, #args_sp_off]
    if (use_guard_pages) pool[npool++] = 21; // R_MSZ unused with guard pages
    if (!has_mem) pool[npool++] = 20;        // R_MEM unused in pure-compute functions
    if (!has_calls) {
        pool[npool++] = 5; // leaves 4 expression vregs {x1, x2, x3, x4}
    } else if (scan_ok) {
        pool[npool++] = 14;
        pool[npool++] = 15;
        if (!has_x12_ops) pool[npool++] = 12;
        pool[npool++] = 13;
        pool[npool++] = 8;
        pool[npool++] = 7;
        pool[npool++] = 6;
        pool[npool++] = 5;
    }

    if (scan_ok && score) {
        for (uint32_t k = 0; k < npool; ++k) {
            uint32_t best = UINT32_MAX;
            uint64_t best_sc = 0;
            for (uint32_t i = 0; i < nlocals; ++i) {
                if (local_pin_reg[i] >= 0 || local_types[i] == 0x7bu) continue;
                if (score[i] > best_sc) {
                    best_sc = score[i];
                    best = i;
                }
            }
            if (best == UINT32_MAX) break;
            local_pin_reg[best] = (int8_t)pool[k];
        }
        // In leaf functions, pin up to 8 hottest v128 locals in caller-saved NEON v24..v31!
        if (!has_calls) {
            for (uint32_t k = 0; k < 8u; ++k) {
                uint32_t best = UINT32_MAX;
                uint64_t best_sc = 0;
                for (uint32_t i = 0; i < nlocals; ++i) {
                    if (local_pin_reg[i] >= 0 || local_types[i] != 0x7bu) continue;
                    if (score[i] > best_sc) {
                        best_sc = score[i];
                        best = i;
                    }
                }
                if (best == UINT32_MAX) break;
                local_pin_reg[best] = (int8_t)(24u + k);
            }
        }
    } else {
        uint32_t k = 0;
        for (uint32_t i = 0; i < nlocals && k < npool; ++i) {
            if (local_types[i] != 0x7bu) local_pin_reg[i] = (int8_t)pool[k++];
        }
    }
    free(score);
}

static uint32_t a64_type_param_slots(const WasmFuncType *t) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < t->param_count; ++i) s += (t->params[i] == 0x7bu) ? 2u : 1u;
    return s;
}

static uint32_t a64_type_result_slots(const WasmFuncType *t) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < t->result_count; ++i) s += (t->results[i] == 0x7bu) ? 2u : 1u;
    return s;
}

static int try_fuse_local_dest(const FnComp *fc, Bc *r, const int8_t *local_pin_reg,
                               const uint8_t *local_types, uint32_t nlocals,
                               unsigned *out_rd, int *out_is_tee) {
    if (r->p < r->end && (*r->p == 0x21u || *r->p == 0x22u)) {
        Bc pr = {r->p + 1, r->end};
        uint32_t lidx;
        if (bc_u32(&pr, &lidx) == 0 && lidx < nlocals &&
            local_pin_reg[lidx] >= 0 && local_types[lidx] != 0x7bu) {
            unsigned lr = (unsigned)local_pin_reg[lidx];
            for (uint32_t k = 0; k < fc->vlen; ++k) {
                if (fc->vstk[k].kind == VS_LOCAL && fc->vstk[k].reg == lr) return 0;
            }
            *out_rd = lr;
            *out_is_tee = (*r->p == 0x22u);
            r->p = pr.p;
            return 1;
        }
    }
    return 0;
}

static int compile_function(const WasmJitModule *mod, uint32_t def_idx, A64Buf *b,
                            AotCallList *aot_calls) {
    const WasmFuncDef *fdef = &mod->funcs[def_idx];
    const WasmFuncType *ftype = &mod->types[fdef->type_idx];
    Bc r = {fdef->body, fdef->body + fdef->body_len};

    // Parse local declarations
    uint32_t decl_groups;
    if (bc_u32(&r, &decl_groups) != 0) return -1;
    uint32_t extra_locals = 0;
    const uint8_t *decls_start = r.p;
    for (uint32_t g = 0; g < decl_groups; ++g) {
        uint32_t cnt = 0;
        uint8_t vt = 0;
        if (bc_u32(&r, &cnt) != 0 || bc_u8(&r, &vt) != 0) return -1;
        if (cnt > 65536 || extra_locals > 65536 - cnt) return -1;
        extra_locals += cnt;
    }
    uint32_t nlocals = ftype->param_count + extra_locals;
    uint8_t *local_types = (uint8_t *)calloc(nlocals ? nlocals : 1, 1);
    uint32_t *local_slots = (uint32_t *)calloc(nlocals ? nlocals : 1, sizeof(uint32_t));
    if (!local_types || !local_slots) {
        free(local_types);
        free(local_slots);
        return -1;
    }
    for (uint32_t p = 0; p < ftype->param_count; ++p) local_types[p] = ftype->params[p];
    {
        Bc dr = {decls_start, r.p};
        uint32_t at = ftype->param_count;
        for (uint32_t g = 0; g < decl_groups; ++g) {
            uint32_t cnt = 0;
            uint8_t vt = 0;
            (void)bc_u32(&dr, &cnt);
            (void)bc_u8(&dr, &vt);
            for (uint32_t k = 0; k < cnt; ++k) local_types[at++] = vt;
        }
    }
    uint32_t total_local_slots = 0;
    for (uint32_t i = 0; i < nlocals; ++i) {
        local_slots[i] = total_local_slots;
        total_local_slots += (local_types[i] == 0x7bu) ? 2u : 1u;
    }
    uint32_t res_slots = a64_type_result_slots(ftype);

    FnComp fc;
    memset(&fc, 0, sizeof(fc));
    fc.mod = mod;
    fc.b = b;
    fc.nlocals = total_local_slots;
    fc.result_count = res_slots;
    fc.aot_calls = aot_calls;
    fc.vreg_avail_mask = (1u << 9) - 1u;

    int8_t *local_pin_reg = (int8_t *)malloc(nlocals ? nlocals : 1);
    if (!local_pin_reg) {
        free(local_types);
        free(local_slots);
        return -1;
    }
    prescan_func(r.p, r.end, nlocals, local_types, mod->use_guard_pages, local_pin_reg, &fc.has_mem_ops);

    // Minimal callee-saved register list: only save/restore registers actually touched!
    uint32_t save_mask = (1u << R_INST) | (1u << R_LOC) | (1u << R_VSP);
    if (fc.has_mem_ops) {
        save_mask |= (1u << R_MEM);
        if (!mod->use_guard_pages) save_mask |= (1u << R_MSZ);
    }
    for (uint32_t i = 0; i < nlocals; ++i) {
        if (local_pin_reg[i] >= 0 && local_types[i] != 0x7bu) {
            unsigned rno = (unsigned)local_pin_reg[i];
            if (rno >= 19u && rno <= 28u) {
                save_mask |= (1u << rno);
            } else if (fc.caller_pin_count < 10u) {
                fc.caller_pin_reg[fc.caller_pin_count] = (uint8_t)rno;
                fc.caller_pin_slot[fc.caller_pin_count] = local_slots[i];
                fc.caller_pin_count++;
            }
            for (uint32_t k = 0; k < 9u; ++k) {
                if (k_vregs[k] == rno) fc.vreg_avail_mask &= ~(1u << k);
            }
        }
    }
    uint8_t saved_regs[12];
    uint32_t nsaved = 0;
    for (unsigned rno = 19; rno <= 28; ++rno) {
        if (save_mask & (1u << rno)) saved_regs[nsaved++] = (uint8_t)rno;
    }
    int need_args_slot = (res_slots > 0);
    uint32_t total_slots = nsaved + (need_args_slot ? 1u : 0u);
    uint32_t frame_bytes = 16u + ((total_slots + 1u) / 2u) * 16u;
    uint32_t args_sp_off = 16u + nsaved * 8u;

    // Prologue: save FP, LR, only used callee-saved regs, and args_res if results > 0
    a64_stp_pre(b, A64_FP, A64_LR, A64_SP, -(int32_t)frame_bytes);
    a64_mov_sp(b, A64_FP, A64_SP);
    for (uint32_t i = 0; i + 1 < nsaved; i += 2) {
        a64_stp(b, saved_regs[i], saved_regs[i + 1], A64_SP, (int32_t)(16u + i * 8u));
    }
    if (nsaved & 1u) {
        if (need_args_slot) {
            a64_stp(b, saved_regs[nsaved - 1], 1, A64_SP, (int32_t)(16u + (nsaved - 1u) * 8u));
        } else {
            a64_str_uimm(b, 3, saved_regs[nsaved - 1], A64_SP, 16u + (nsaved - 1u) * 8u);
        }
    } else if (need_args_slot) {
        a64_str_uimm(b, 3, 1, A64_SP, args_sp_off);
    }

    a64_mov_reg(b, 1, R_INST, 0);
    emit_reload_mem(&fc);

    // Allocate frame on inst->stack: R_LOC = inst->sp; R_VSP = R_LOC + nlocals * 8
    a64_ldr_uimm(b, 3, R_LOC, R_INST, (uint32_t)offsetof(WasmJitInstance, sp));
    emit_set_vsp_depth(&fc, 0);
    // Guard against stack overflow (reserve 512 slots headroom)
    a64_ldr_uimm(b, 3, 9, R_INST, (uint32_t)offsetof(WasmJitInstance, stack_end));
    a64_add_imm(b, 1, 10, R_VSP, 1, 1); // +4096 bytes (512 * 8)
    a64_cmp_reg(b, 1, 10, 9);
    A64Fixup stk_ok = a64_b_cond_placeholder(b, A64_LS);
    emit_trap(&fc, WASM_TRAP_STACK_OVERFLOW);
    a64_patch_fixup(b, stk_ok, a64_pos(b));

    // Copy parameters from x1 (args_res) into pinned reg or locals[p] (v128 occupies 2 contiguous slots)
    uint32_t arg_slot = 0;
    for (uint32_t p = 0; p < ftype->param_count; ++p) {
        if (local_types[p] == 0x7bu) {
            if (local_pin_reg[p] >= 0) {
                uint32_t aoff = arg_slot * 8u;
                if ((aoff & 15u) == 0 && aoff <= 0xfffu * 16u) {
                    a64_ldr_q_uimm(b, (unsigned)local_pin_reg[p], 1, aoff);
                } else {
                    a64_mov_imm64(b, 16, aoff);
                    a64_ldr_q_reg(b, (unsigned)local_pin_reg[p], 1, 16);
                }
            } else {
                for (uint32_t s = 0; s < 2u; ++s) {
                    a64_ldr_uimm(b, 3, 9, 1, (arg_slot + s) * 8u);
                    uint32_t off = (local_slots[p] + s) * 8u;
                    if (off <= 0xfffu * 8u) {
                        a64_str_uimm(b, 3, 9, R_LOC, off);
                    } else {
                        a64_mov_imm64(b, 16, off);
                        a64_str_reg(b, 3, 9, R_LOC, 16);
                    }
                }
            }
            arg_slot += 2u;
        } else {
            if (local_pin_reg[p] >= 0) {
                a64_ldr_uimm(b, 3, (unsigned)local_pin_reg[p], 1, arg_slot * 8u);
            } else {
                a64_ldr_uimm(b, 3, 9, 1, arg_slot * 8u);
                uint32_t off = local_slots[p] * 8u;
                if (off <= 0xfffu * 8u) {
                    a64_str_uimm(b, 3, 9, R_LOC, off);
                } else {
                    a64_mov_imm64(b, 16, off);
                    a64_str_reg(b, 3, 9, R_LOC, 16);
                }
            }
            arg_slot += 1u;
        }
    }
    // Zero-initialize extra locals
    for (uint32_t l = ftype->param_count; l < nlocals; ++l) {
        if (local_pin_reg[l] >= 0) {
            if (local_types[l] == 0x7bu) {
                unsigned qr = (unsigned)local_pin_reg[l];
                a64_veor(b, qr, qr, qr);
            } else {
                a64_mov_imm32(b, (unsigned)local_pin_reg[l], 0);
            }
        } else {
            uint32_t wslots = (local_types[l] == 0x7bu) ? 2u : 1u;
            for (uint32_t s = 0; s < wslots; ++s) {
                uint32_t off = (local_slots[l] + s) * 8u;
                if (off <= 0xfffu * 8u) {
                    a64_str_uimm(b, 3, A64_ZR, R_LOC, off);
                } else {
                    a64_mov_imm64(b, 16, off);
                    a64_str_reg(b, 3, A64_ZR, R_LOC, 16);
                }
            }
        }
    }

    if (!ctrl_push(&fc, CTRL_FUNC, 0, res_slots)) goto fail;
    int fast_ret_done = 0;

    while (r.p < r.end && !fc.err && a64_ok(b)) {
        uint8_t op;
        if (bc_u8(&r, &op) != 0) {
            fc.err = 1;
            break;
        }
        CtrlFrame *top = &fc.ctrl[fc.ctrl_len - 1];

        // While in unreachable code, skip instructions while maintaining block nesting depth.
        if (top->unreachable) {
            if (op == 0x02 || op == 0x03 || op == 0x04) { // block / loop / if
                uint32_t pa, ra;
                if (parse_block_type(mod, &r, &pa, &ra) != 0) {
                    fc.err = 1;
                    break;
                }
                CtrlFrame *nf = ctrl_push(&fc, op == 0x03 ? CTRL_LOOP : op == 0x04 ? CTRL_IF : CTRL_BLOCK, pa, ra);
                if (!nf) break;
                nf->unreachable = 1;
                continue;
            }
            if (op == 0x05) { // else
                if (top->kind != CTRL_IF) {
                    fc.err = 1;
                    break;
                }
                if (fc.ctrl_len >= 2 && !fc.ctrl[fc.ctrl_len - 2].unreachable) {
                    // Reachable parent: else branch starts reachable!
                    top->unreachable = 0;
                    top->has_else = 1;
                    fx_push(&top->end_fxs, &top->end_len, &top->end_cap, a64_b_placeholder(b), &fc.err);
                    a64_patch_fixup(b, top->else_fx, a64_pos(b));
                    fc.depth = top->base_depth + top->param_arity;
                    emit_set_vsp_depth(&fc, fc.depth);
                } else {
                    top->has_else = 1;
                }
                continue;
            }
            if (op == 0x0b) { // end
                int parent_unreach = (fc.ctrl_len >= 2 && fc.ctrl[fc.ctrl_len - 2].unreachable);
                if (!parent_unreach) {
                    if (top->kind == CTRL_IF && !top->has_else) {
                        a64_patch_fixup(b, top->else_fx, a64_pos(b));
                    }
                    size_t end_pos = a64_pos(b);
                    for (size_t k = 0; k < top->end_len; ++k) a64_patch_fixup(b, top->end_fxs[k], end_pos);
                    fc.depth = top->base_depth + top->result_arity;
                    emit_set_vsp_depth(&fc, fc.depth);
                }
                free(top->end_fxs);
                fc.ctrl_len--;
                if (fc.ctrl_len == 0) break;
                continue;
            }
            // Skip immediate payloads of dead instructions
            uint32_t u32;
            int32_t i32;
            int64_t i64;
            uint8_t u8;
            if (op == 0x0c || op == 0x0d || op == 0x10 || (op >= 0x20 && op <= 0x24)) {
                if (bc_u32(&r, &u32) != 0) fc.err = 1;
            } else if (op == 0x0e) {
                uint32_t n;
                if (bc_u32(&r, &n) != 0) {
                    fc.err = 1;
                } else {
                    for (uint32_t k = 0; k <= n; ++k)
                        if (bc_u32(&r, &u32) != 0) fc.err = 1;
                }
            } else if (op == 0x11) {
                if (bc_u32(&r, &u32) != 0 || bc_u32(&r, &u32) != 0) fc.err = 1;
            } else if (op >= 0x28 && op <= 0x3e) {
                if (bc_u32(&r, &u32) != 0 || bc_u32(&r, &u32) != 0) fc.err = 1;
            } else if (op == 0x3f || op == 0x40) {
                if (bc_u8(&r, &u8) != 0) fc.err = 1;
            } else if (op == 0x41) {
                if (bc_i32(&r, &i32) != 0) fc.err = 1;
            } else if (op == 0x42) {
                if (bc_i64(&r, &i64) != 0) fc.err = 1;
            } else if (op == 0x43) {
                if ((size_t)(r.end - r.p) < 4) fc.err = 1;
                else r.p += 4;
            } else if (op == 0x44) {
                if ((size_t)(r.end - r.p) < 8) fc.err = 1;
                else r.p += 8;
            } else if (op == 0xfc) {
                uint32_t sub;
                if (bc_u32(&r, &sub) != 0) {
                    fc.err = 1;
                } else if (sub == 10) {
                    if (bc_u8(&r, &u8) != 0 || bc_u8(&r, &u8) != 0) fc.err = 1;
                } else if (sub == 11) {
                    if (bc_u8(&r, &u8) != 0) fc.err = 1;
                }
            } else if (op == 0xfd) {
                uint32_t sub;
                if (bc_u32(&r, &sub) != 0) {
                    fc.err = 1;
                } else if (sub <= 11 || (sub >= 84 && sub <= 93)) {
                    if (bc_u32(&r, &u32) != 0 || bc_u32(&r, &u32) != 0) fc.err = 1;
                    if (sub >= 84 && sub <= 91 && bc_u8(&r, &u8) != 0) fc.err = 1;
                } else if (sub == 12 || sub == 13) {
                    if ((size_t)(r.end - r.p) < 16) fc.err = 1;
                    else r.p += 16;
                } else if (sub >= 21 && sub <= 34) {
                    if (bc_u8(&r, &u8) != 0) fc.err = 1;
                }
            } else if (op == 0xfe) {
                uint32_t sub;
                if (bc_u32(&r, &sub) != 0) fc.err = 1;
                else if (sub == 0x03u) { if (bc_u8(&r, &u8) != 0) fc.err = 1; }
                else if (bc_u32(&r, &u32) != 0 || bc_u32(&r, &u32) != 0) fc.err = 1;
            }
            continue;
        }

        switch (op) {
        case 0x00: // unreachable
            vdiscard_all(&fc);
            emit_trap(&fc, WASM_TRAP_UNREACHABLE);
            top->unreachable = 1;
            break;

        case 0x01: // nop
            break;

        case 0x02: // block
        case 0x03: // loop
        case 0x04: { // if
            uint32_t pa, ra;
            if (parse_block_type(mod, &r, &pa, &ra) != 0) {
                fc.err = 1;
                break;
            }
            A64Fixup else_fx = {0, A64_FIXUP_B_COND};
            if (op == 0x04) {
                emit_pop(&fc, 9);
                vflush_all(&fc);
                else_fx = a64_cbz_placeholder(b, 0, 9);
            } else {
                vflush_all(&fc);
            }
            CtrlFrame *nf = ctrl_push(&fc, op == 0x03 ? CTRL_LOOP : op == 0x04 ? CTRL_IF : CTRL_BLOCK, pa, ra);
            if (!nf) break;
            nf->else_fx = else_fx;
            break;
        }

        case 0x05: { // else
            if (top->kind != CTRL_IF) {
                fc.err = 1;
                break;
            }
            vflush_all(&fc);
            top->has_else = 1;
            fx_push(&top->end_fxs, &top->end_len, &top->end_cap, a64_b_placeholder(b), &fc.err);
            a64_patch_fixup(b, top->else_fx, a64_pos(b));
            fc.depth = top->base_depth + top->param_arity;
            emit_set_vsp_depth(&fc, fc.depth);
            break;
        }

        case 0x0b: { // end
            int top_is_v128 = (fc.vlen == 1 && (fc.vstk[0].kind == VS_V128_REG || fc.vstk[0].kind == VS_V128_LOCAL));
            if (fc.ctrl_len == 1 && res_slots == 1 && fc.vlen == 1 && !top_is_v128 && fc.ret_len == 0 &&
                !top->unreachable) {
                unsigned rv = vpop_any(&fc, 9);
                a64_ldr_uimm(b, 3, 10, A64_SP, args_sp_off);
                a64_str_uimm(b, 3, rv, 10, 0);
                a64_mov_imm32(b, 0, 0);
                free(top->end_fxs);
                fc.ctrl_len--;
                fast_ret_done = 1;
                goto done_body;
            }
            if (fc.ctrl_len == 1 && res_slots == 2 && fc.vlen == 1 && top_is_v128 && fc.ret_len == 0 &&
                !top->unreachable) {
                unsigned qv = vpop_q(&fc, 0);
                a64_ldr_uimm(b, 3, 10, A64_SP, args_sp_off);
                a64_str_q_uimm(b, qv, 10, 0);
                a64_mov_imm32(b, 0, 0);
                free(top->end_fxs);
                fc.ctrl_len--;
                fast_ret_done = 1;
                goto done_body;
            }
            vflush_all(&fc);
            if (top->kind == CTRL_IF && !top->has_else) {
                a64_patch_fixup(b, top->else_fx, a64_pos(b));
            }
            size_t end_pos = a64_pos(b);
            for (size_t k = 0; k < top->end_len; ++k) a64_patch_fixup(b, top->end_fxs[k], end_pos);
            fc.depth = top->base_depth + top->result_arity;
            free(top->end_fxs);
            fc.ctrl_len--;
            if (fc.ctrl_len == 0) goto done_body;
            break;
        }

        case 0x0c: { // br
            uint32_t rel;
            if (bc_u32(&r, &rel) != 0) {
                fc.err = 1;
                break;
            }
            vflush_all(&fc);
            emit_branch_to(&fc, rel);
            top->unreachable = 1;
            break;
        }

        case 0x0d: { // br_if
            uint32_t rel;
            if (bc_u32(&r, &rel) != 0) {
                fc.err = 1;
                break;
            }
            unsigned creg = vpop_any(&fc, 9);
            if (fc.vlen > 0) {
                if (creg != 9) a64_mov_reg(b, 0, 9, creg);
                vflush_all(&fc);
                creg = 9;
            }
            if (rel < fc.ctrl_len) {
                CtrlFrame *t = &fc.ctrl[fc.ctrl_len - 1 - rel];
                if (t->kind == CTRL_LOOP && t->param_arity == 0 && fc.depth == t->base_depth) {
                    A64Fixup fx = a64_cbnz_placeholder(b, 0, creg);
                    a64_patch_fixup(b, fx, t->start_pos);
                    break;
                }
                if (t->kind != CTRL_LOOP && t->kind != CTRL_FUNC &&
                    t->result_arity == 0 && fc.depth == t->base_depth) {
                    fx_push(&t->end_fxs, &t->end_len, &t->end_cap,
                            a64_cbnz_placeholder(b, 0, creg), &fc.err);
                    break;
                }
            }
            A64Fixup skip = a64_cbz_placeholder(b, 0, creg);
            emit_branch_to(&fc, rel);
            a64_patch_fixup(b, skip, a64_pos(b));
            break;
        }

        case 0x0e: { // br_table
            uint32_t n;
            if (bc_u32(&r, &n) != 0 || n > 65536) {
                fc.err = 1;
                break;
            }
            uint32_t *targets = (uint32_t *)malloc((size_t)(n + 1) * sizeof(uint32_t));
            if (!targets) {
                fc.err = 1;
                break;
            }
            for (uint32_t k = 0; k <= n; ++k) {
                if (bc_u32(&r, &targets[k]) != 0) {
                    free(targets);
                    fc.err = 1;
                    goto fail;
                }
            }
            emit_pop(&fc, 11); // index in w11
            vflush_all(&fc);
            for (uint32_t k = 0; k < n; ++k) {
                a64_mov_imm32(b, 12, k);
                a64_cmp_reg(b, 0, 11, 12);
                A64Fixup next = a64_b_cond_placeholder(b, A64_NE);
                emit_branch_to(&fc, targets[k]);
                a64_patch_fixup(b, next, a64_pos(b));
            }
            emit_branch_to(&fc, targets[n]); // default
            free(targets);
            top->unreachable = 1;
            break;
        }

        case 0x0f: // return
            vflush_all(&fc);
            emit_branch_to(&fc, (uint32_t)(fc.ctrl_len - 1));
            top->unreachable = 1;
            break;

        case 0x10: { // call
            vflush_all(&fc);
            uint32_t fidx;
            if (bc_u32(&r, &fidx) != 0) {
                fc.err = 1;
                break;
            }
            uint32_t tidx;
            if (fidx < mod->import_func_count) {
                uint32_t seen = 0;
                tidx = UINT32_MAX;
                for (uint32_t k = 0; k < mod->import_count; ++k) {
                    if (mod->imports[k].kind == 0) {
                        if (seen == fidx) {
                            tidx = mod->imports[k].type_idx;
                            break;
                        }
                        ++seen;
                    }
                }
                if (tidx == UINT32_MAX) {
                    fc.err = 1;
                    break;
                }
            } else {
                uint32_t di = fidx - mod->import_func_count;
                if (di >= mod->func_count) {
                    fc.err = 1;
                    break;
                }
                tidx = mod->func_type_indices[di];
            }
            const WasmFuncType *ct = &mod->types[tidx];
            // Callee reads args directly from [R_VSP - np*8] and writes results there (v128 = 2 slots)!
            uint32_t np = a64_type_param_slots(ct), nr = a64_type_result_slots(ct);
            uint32_t slots = np > nr ? np : nr;
            // Save inst->sp = R_VSP + (slots - np)*8 so callee's frame sits above our args/results
            if (slots > np) {
                a64_mov_imm64(b, 9, (uint64_t)(slots - np) * 8u);
                a64_add_reg(b, 1, 9, R_VSP, 9);
            } else {
                a64_mov_reg(b, 1, 9, R_VSP);
            }
            a64_str_uimm(b, 3, 9, R_INST, (uint32_t)offsetof(WasmJitInstance, sp));
            // x2 = args_res = R_VSP - np*8
            if (np > 0) {
                uint64_t np_bytes = (uint64_t)np * 8u;
                if (np_bytes <= 0xfffu) {
                    a64_sub_imm(b, 1, 2, R_VSP, (uint32_t)np_bytes, 0);
                } else {
                    a64_mov_imm64(b, 10, np_bytes);
                    a64_sub_reg(b, 1, 2, R_VSP, 10);
                }
            } else {
                a64_mov_reg(b, 1, 2, R_VSP);
            }
            emit_save_caller_pinned(&fc);
            if (fidx >= mod->import_func_count && mod->aot_pic && fc.aot_calls) {
                // Offline AOT: direct PC-relative BL (patched in pass 2; trampoline if callee uncompiled)
                a64_mov_reg(b, 1, 0, R_INST);
                a64_mov_reg(b, 1, 1, 2);
                size_t call_word = b->len;
                a64_emit(b, 0x94000000u); // BL placeholder
                aot_call_push(fc.aot_calls, call_word, fidx - mod->import_func_count, &fc.err);
            } else if (fidx >= mod->import_func_count) {
                // Direct intra-module JIT -> JIT fast path via inst->fn_ptrs[fidx]
                a64_ldr_uimm(b, 3, 16, R_INST, (uint32_t)offsetof(WasmJitInstance, fn_ptrs));
                A64Fixup no_tbl = a64_cbz_placeholder(b, 1, 16);
                uint64_t foff = (uint64_t)fidx * 8u;
                if (foff <= 0xfffu * 8u) {
                    a64_ldr_uimm(b, 3, 16, 16, (uint32_t)foff);
                } else {
                    a64_mov_imm64(b, 10, foff);
                    a64_ldr_reg(b, 3, 16, 16, 10);
                }
                A64Fixup no_fn = a64_cbz_placeholder(b, 1, 16);
                a64_mov_reg(b, 1, 0, R_INST);
                a64_mov_reg(b, 1, 1, 2);
                a64_blr(b, 16);
                A64Fixup done_fast = a64_b_placeholder(b);
                size_t slow_pos = a64_pos(b);
                a64_patch_fixup(b, no_tbl, slow_pos);
                a64_patch_fixup(b, no_fn, slow_pos);
                a64_mov_reg(b, 1, 0, R_INST);
                a64_mov_imm32(b, 1, fidx);
                emit_call_helper_raw(&fc, HLP_CALL_FUNC, (uintptr_t)&helper_call_func);
                a64_patch_fixup(b, done_fast, a64_pos(b));
            } else {
                a64_mov_reg(b, 1, 0, R_INST);
                a64_mov_imm32(b, 1, fidx);
                emit_call_helper_raw(&fc, HLP_CALL_FUNC, (uintptr_t)&helper_call_func);
            }
            // Propagate trap if return != 0
            fx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, a64_cbnz_placeholder(b, 0, 0), &fc.err);
            emit_reload_caller_pinned(&fc);
            // Adjust R_VSP by (nr - np)*8 and reload cached mem/mem_size
            int64_t delta_slots = (int64_t)nr - (int64_t)np;
            if (delta_slots > 0) {
                a64_mov_imm64(b, 9, (uint64_t)delta_slots * 8u);
                a64_add_reg(b, 1, R_VSP, R_VSP, 9);
            } else if (delta_slots < 0) {
                a64_mov_imm64(b, 9, (uint64_t)(-delta_slots) * 8u);
                a64_sub_reg(b, 1, R_VSP, R_VSP, 9);
            }
            fc.depth = (uint32_t)((int64_t)fc.depth + delta_slots);
            emit_reload_mem(&fc);
            break;
        }

        case 0x11: { // call_indirect
            vflush_all(&fc);
            uint32_t tidx, tbl_idx;
            if (bc_u32(&r, &tidx) != 0 || bc_u32(&r, &tbl_idx) != 0 || tidx >= mod->type_count) {
                fc.err = 1;
                break;
            }
            const WasmFuncType *ct = &mod->types[tidx];
            uint32_t np = a64_type_param_slots(ct), nr = a64_type_result_slots(ct);
            uint32_t slots = np > nr ? np : nr;
            emit_pop(&fc, 2); // elem_idx in w2
            if (slots > np) {
                a64_mov_imm64(b, 9, (uint64_t)(slots - np) * 8u);
                a64_add_reg(b, 1, 9, R_VSP, 9);
            } else {
                a64_mov_reg(b, 1, 9, R_VSP);
            }
            a64_str_uimm(b, 3, 9, R_INST, (uint32_t)offsetof(WasmJitInstance, sp));
            if (np > 0) {
                a64_mov_imm64(b, 10, (uint64_t)np * 8u);
                a64_sub_reg(b, 1, 3, R_VSP, 10);
            } else {
                a64_mov_reg(b, 1, 3, R_VSP);
            }
            a64_mov_reg(b, 1, 0, R_INST);
            a64_mov_imm32(b, 1, tidx);
            emit_call_helper(&fc, HLP_CALL_INDIRECT, (uintptr_t)&helper_call_indirect);
            fx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, a64_cbnz_placeholder(b, 0, 0), &fc.err);
            int64_t delta_slots = (int64_t)nr - (int64_t)np;
            if (delta_slots > 0) {
                a64_mov_imm64(b, 9, (uint64_t)delta_slots * 8u);
                a64_add_reg(b, 1, R_VSP, R_VSP, 9);
            } else if (delta_slots < 0) {
                a64_mov_imm64(b, 9, (uint64_t)(-delta_slots) * 8u);
                a64_sub_reg(b, 1, R_VSP, R_VSP, 9);
            }
            fc.depth = (uint32_t)((int64_t)fc.depth + delta_slots);
            emit_reload_mem(&fc);
            break;
        }

        case 0x1a: // drop
            vdrop_top(&fc);
            break;

        case 0x1b: // select
            emit_pop(&fc, 11); // cond (i32)
            emit_pop(&fc, 10); // val2 (false)
            emit_pop(&fc, 9);  // val1 (true)
            a64_cmp_imm(b, 0, 11, 0);
            a64_csel(b, 1, 9, 9, 10, A64_NE);
            emit_push(&fc, 9);
            break;

        case 0x20: // local.get
        case 0x21: // local.set
        case 0x22: { // local.tee
            uint32_t idx;
            if (bc_u32(&r, &idx) != 0 || idx >= nlocals) {
                fc.err = 1;
                break;
            }
            if (local_types[idx] == 0x7bu) {
                if (local_pin_reg[idx] >= 0) {
                    unsigned qreg = (unsigned)local_pin_reg[idx];
                    if (op == 0x20) {
                        vpush_qlocal(&fc, qreg);
                    } else {
                        int aliased = 0;
                        for (uint32_t k = 0; k + 1 < fc.vlen; ++k) {
                            if (fc.vstk[k].kind == VS_V128_LOCAL && fc.vstk[k].reg == qreg) { aliased = 1; break; }
                        }
                        if (aliased) {
                            unsigned qv = vpop_q(&fc, 0);
                            vdetach_qlocal(&fc, qreg);
                            if (qv != qreg) a64_vorr(b, qreg, qv, qv);
                        } else {
                            unsigned qv = vpop_q(&fc, qreg);
                            if (qv != qreg) a64_vorr(b, qreg, qv, qv);
                        }
                        if (op == 0x22) vpush_qlocal(&fc, qreg);
                    }
                    break;
                }
                uint64_t off = (uint64_t)local_slots[idx] * 8u;
                vflush_all(&fc);
                if (op == 0x20) {
                    a64_mov_imm64(b, 16, off);
                    a64_ldr_q_reg(b, 0, R_LOC, 16);
                    emit_v128_push(&fc, 0);
                } else if (op == 0x21) {
                    emit_v128_pop(&fc, 0);
                    a64_mov_imm64(b, 16, off);
                    a64_str_q_reg(b, 0, R_LOC, 16);
                } else {
                    a64_sub_imm(b, 1, 10, R_VSP, 16, 0);
                    a64_ldr_q_uimm(b, 0, 10, 0);
                    a64_mov_imm64(b, 16, off);
                    a64_str_q_reg(b, 0, R_LOC, 16);
                }
                break;
            }
            if (local_pin_reg[idx] >= 0) {
                unsigned lreg = (unsigned)local_pin_reg[idx];
                if (op == 0x20) {
                    vpush_local(&fc, lreg);
                } else {
                    int aliased = 0;
                    for (uint32_t k = 0; k + 1 < fc.vlen; ++k) {
                        if (fc.vstk[k].kind == VS_LOCAL && fc.vstk[k].reg == lreg) { aliased = 1; break; }
                    }
                    if (aliased) {
                        unsigned rv = vpop_any(&fc, 9);
                        vdetach_local(&fc, lreg);
                        if (rv != lreg) a64_mov_reg(b, 1, lreg, rv);
                    } else {
                        unsigned rv = vpop_any(&fc, lreg);
                        if (rv != lreg) a64_mov_reg(b, 1, lreg, rv);
                    }
                    if (op == 0x22) vpush_local(&fc, lreg);
                }
                break;
            }
            uint64_t off = (uint64_t)local_slots[idx] * 8u;
            if (op == 0x20) {
                unsigned rd = valloc_reg(&fc);
                if (off <= 0xfffu * 8u) a64_ldr_uimm(b, 3, rd, R_LOC, (uint32_t)off);
                else {
                    a64_mov_imm64(b, 16, off);
                    a64_ldr_reg(b, 3, rd, R_LOC, 16);
                }
                vpush_reg(&fc, rd);
            } else {
                unsigned rv = vpop_any(&fc, 9);
                if (off <= 0xfffu * 8u) a64_str_uimm(b, 3, rv, R_LOC, (uint32_t)off);
                else {
                    a64_mov_imm64(b, 16, off);
                    a64_str_reg(b, 3, rv, R_LOC, 16);
                }
                if (op == 0x22) emit_push(&fc, rv);
            }
            break;
        }

        case 0x23: // global.get
        case 0x24: { // global.set
            uint32_t idx;
            if (bc_u32(&r, &idx) != 0 || idx >= mod->global_count) {
                fc.err = 1;
                break;
            }
            uint64_t off = (uint64_t)idx * 8u;
            if (mod->use_global_ptrs) {
                a64_ldr_uimm(b, 3, 10, R_INST, (uint32_t)offsetof(WasmJitInstance, global_ptrs));
                if (off <= 0xfffu * 8u) a64_ldr_uimm(b, 3, 10, 10, (uint32_t)off);
                else {
                    a64_mov_imm64(b, 16, off);
                    a64_ldr_reg(b, 3, 10, 10, 16);
                }
                if (op == 0x23) {
                    a64_ldr_uimm(b, 3, 9, 10, 0);
                    emit_push(&fc, 9);
                } else {
                    emit_pop(&fc, 9);
                    a64_str_uimm(b, 3, 9, 10, 0);
                }
            } else {
                a64_ldr_uimm(b, 3, 10, R_INST, (uint32_t)offsetof(WasmJitInstance, globals));
                if (op == 0x23) {
                    if (off <= 0xfffu * 8u) a64_ldr_uimm(b, 3, 9, 10, (uint32_t)off);
                    else {
                        a64_mov_imm64(b, 16, off);
                        a64_ldr_reg(b, 3, 9, 10, 16);
                    }
                    emit_push(&fc, 9);
                } else {
                    emit_pop(&fc, 9);
                    if (off <= 0xfffu * 8u) a64_str_uimm(b, 3, 9, 10, (uint32_t)off);
                    else {
                        a64_mov_imm64(b, 16, off);
                        a64_str_reg(b, 3, 9, 10, 16);
                    }
                }
            }
            break;
        }

        // ---- Memory loads (0x28..0x35) ------------------------------------------------------
        case 0x28: case 0x29: case 0x2a: case 0x2b:
        case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35: {
            uint32_t align, offset;
            if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) {
                fc.err = 1;
                break;
            }
            unsigned sz = 2;
            int sext = 0, sext64 = 0;
            if (op == 0x28 || op == 0x2a) sz = 2;      // i32/f32.load
            else if (op == 0x29 || op == 0x2b) sz = 3; // i64/f64.load
            else if (op == 0x2c) sz = 0, sext = 1;     // i32.load8_s
            else if (op == 0x2d) sz = 0;               // i32.load8_u
            else if (op == 0x2e) sz = 1, sext = 1;     // i32.load16_s
            else if (op == 0x2f) sz = 1;               // i32.load16_u
            else if (op == 0x30) sz = 0, sext = 1, sext64 = 1; // i64.load8_s
            else if (op == 0x31) sz = 0;                       // i64.load8_u
            else if (op == 0x32) sz = 1, sext = 1, sext64 = 1; // i64.load16_s
            else if (op == 0x33) sz = 1;                       // i64.load16_u
            else if (op == 0x34) sz = 2, sext = 1, sext64 = 1; // i64.load32_s
            else if (op == 0x35) sz = 2;                       // i64.load32_u
            uint64_t caddr = 0;
            if (mod->use_guard_pages && vpeek_const(&fc, &caddr)) {
                uint64_t ea = (uint64_t)(uint32_t)caddr + (uint64_t)offset;
                if ((ea & ((1u << sz) - 1u)) == 0 && (ea >> sz) <= 0xfffu) {
                    vdrop_top(&fc);
                    unsigned rd = 0;
                    int is_tee = 0;
                    int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                    if (!fused_loc) rd = valloc_reg(&fc);
                    if (!sext) {
                        a64_ldr_uimm(b, sz, rd, R_MEM, (uint32_t)ea);
                    } else {
                        unsigned opc = sext64 ? 2u : 3u;
                        a64_emit(b, (sz << 30) | 0x39000000u | (opc << 22) | (((uint32_t)(ea >> sz) & 0xfffu) << 10) |
                                    ((R_MEM & 31u) << 5) | (rd & 31u));
                    }
                    if (fused_loc) { if (is_tee) vpush_local(&fc, rd); }
                    else vpush_reg(&fc, rd);
                    break;
                }
            }
            if (mod->use_guard_pages && offset == 0) {
                unsigned ra = vpop_any(&fc, 9);
                unsigned rd = 0;
                int is_tee = 0;
                int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                if (!fused_loc) rd = valloc_reg(&fc);
                if (!sext) {
                    // LDR[B/H/W/X] rd, [R_MEM, wa, UXTW]
                    a64_emit(b, (sz << 30) | 0x38604800u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | (rd & 31u));
                } else {
                    // LDRSB/LDRSH/LDRSW rd, [R_MEM, wa, UXTW]
                    unsigned opc = sext64 ? 2u : 3u;
                    a64_emit(b, (sz << 30) | 0x38204800u | (opc << 22) | ((ra & 31u) << 16) |
                                ((R_MEM & 31u) << 5) | (rd & 31u));
                }
                if (fused_loc) { if (is_tee) vpush_local(&fc, rd); }
                else vpush_reg(&fc, rd);
            } else if (mod->use_guard_pages && (offset & ((1u << sz) - 1u)) == 0 && (offset >> sz) <= 0xfffu) {
                unsigned ra = vpop_any(&fc, 9);
                unsigned rd = 0;
                int is_tee = 0;
                int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                if (!fused_loc) rd = valloc_reg(&fc);
                // ADD x9, R_MEM, wa, UXTW
                a64_emit(b, 0x8b204000u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | 9u);
                if (!sext) {
                    a64_ldr_uimm(b, sz, rd, 9, offset);
                } else {
                    unsigned opc = sext64 ? 2u : 3u;
                    a64_emit(b, (sz << 30) | 0x39000000u | (opc << 22) | (((offset >> sz) & 0xfffu) << 10) |
                                (9u << 5) | (rd & 31u));
                }
                if (fused_loc) { if (is_tee) vpush_local(&fc, rd); }
                else vpush_reg(&fc, rd);
            } else {
                emit_mem_ea_check(&fc, offset, 1u << sz);
                unsigned rd = 0;
                int is_tee = 0;
                int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                if (!fused_loc) rd = valloc_reg(&fc);
                if (!sext) {
                    a64_ldr_reg(b, sz, rd, R_MEM, 9);
                } else {
                    unsigned opc = sext64 ? 2u : 3u;
                    a64_emit(b, (sz << 30) | 0x38206800u | (opc << 22) | (9u << 16) |
                                ((R_MEM & 31u) << 5) | (rd & 31u));
                }
                if (fused_loc) { if (is_tee) vpush_local(&fc, rd); }
                else vpush_reg(&fc, rd);
            }
            break;
        }

        // ---- Memory stores (0x36..0x3e) -----------------------------------------------------
        case 0x36: case 0x37: case 0x38: case 0x39:
        case 0x3a: case 0x3b: case 0x3c: case 0x3d:
        case 0x3e: {
            uint32_t align, offset;
            if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) {
                fc.err = 1;
                break;
            }
            unsigned sz = 2;
            if (op == 0x36 || op == 0x38 || op == 0x3e) sz = 2;
            else if (op == 0x37 || op == 0x39) sz = 3;
            else if (op == 0x3a || op == 0x3c) sz = 0;
            else sz = 1;
            uint64_t val_cimm = 0;
            unsigned rv;
            if (vpeek_const(&fc, &val_cimm) && (sz == 3 ? val_cimm == 0 : (uint32_t)val_cimm == 0)) {
                vdrop_top(&fc);
                rv = A64_ZR;
            } else {
                rv = vpop_any(&fc, 11);
            }
            uint64_t caddr = 0;
            if (mod->use_guard_pages && vpeek_const(&fc, &caddr)) {
                uint64_t ea = (uint64_t)(uint32_t)caddr + (uint64_t)offset;
                if ((ea & ((1u << sz) - 1u)) == 0 && (ea >> sz) <= 0xfffu) {
                    vdrop_top(&fc);
                    a64_str_uimm(b, sz, rv, R_MEM, (uint32_t)ea);
                    break;
                }
            }
            if (mod->use_guard_pages && offset == 0) {
                unsigned ra = vpop_any(&fc, 9);
                // STR[B/H/W/X] rv, [R_MEM, wa, UXTW]
                a64_emit(b, (sz << 30) | 0x38204800u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | (rv & 31u));
            } else if (mod->use_guard_pages && (offset & ((1u << sz) - 1u)) == 0 && (offset >> sz) <= 0xfffu) {
                unsigned ra = vpop_any(&fc, 9);
                // ADD x9, R_MEM, wa, UXTW
                a64_emit(b, 0x8b204000u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | 9u);
                a64_str_uimm(b, sz, rv, 9, offset);
            } else {
                emit_mem_ea_check(&fc, offset, 1u << sz);
                a64_str_reg(b, sz, rv, R_MEM, 9);
            }
            break;
        }

        case 0x3f: { // memory.size
            uint8_t m;
            if (bc_u8(&r, &m) != 0) {
                fc.err = 1;
                break;
            }
            if (mod->use_guard_pages) {
                a64_ldr_uimm(b, 3, 9, R_INST, (uint32_t)offsetof(WasmJitInstance, mem_size));
                a64_lsr_imm(b, 1, 9, 9, 16);
            } else {
                a64_lsr_imm(b, 1, 9, R_MSZ, 16);
            }
            emit_push(&fc, 9);
            break;
        }

        case 0x40: { // memory.grow
            uint8_t m;
            if (bc_u8(&r, &m) != 0) {
                fc.err = 1;
                break;
            }
            vflush_all(&fc);
            emit_pop(&fc, 1);
            a64_mov_reg(b, 1, 0, R_INST);
            emit_call_helper(&fc, HLP_MEM_GROW, (uintptr_t)&helper_mem_grow);
            emit_reload_mem(&fc);
            emit_push(&fc, 0);
            break;
        }

        // ---- Constants (lazy VS_CONST — 0 instructions emitted!) ----------------------------
        case 0x41: { // i32.const
            int32_t v;
            if (bc_i32(&r, &v) != 0) {
                fc.err = 1;
                break;
            }
            vpush_const(&fc, (uint64_t)(uint32_t)v);
            break;
        }
        case 0x42: { // i64.const
            int64_t v;
            if (bc_i64(&r, &v) != 0) {
                fc.err = 1;
                break;
            }
            vpush_const(&fc, (uint64_t)v);
            break;
        }
        case 0x43: { // f32.const
            if ((size_t)(r.end - r.p) < 4) {
                fc.err = 1;
                break;
            }
            uint32_t w;
            memcpy(&w, r.p, 4);
            r.p += 4;
            vpush_const(&fc, (uint64_t)w);
            break;
        }
        case 0x44: { // f64.const
            if ((size_t)(r.end - r.p) < 8) {
                fc.err = 1;
                break;
            }
            uint64_t w;
            memcpy(&w, r.p, 8);
            r.p += 8;
            vpush_const(&fc, w);
            break;
        }

        // ---- Integer comparisons (i32: 0x45..0x4f, i64: 0x50..0x5a) -------------------------
        // Fuse with immediately following br_if (0x0d) or if (0x04) into single CMP + B.cc!
        case 0x45: // i32.eqz
        case 0x50: // i64.eqz
        case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a:
        case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
        case 0x51: case 0x52: case 0x53: case 0x54: case 0x55:
        case 0x56: case 0x57: case 0x58: case 0x59: case 0x5a: {
            int is_eqz = (op == 0x45 || op == 0x50);
            int is64 = is_eqz ? (op == 0x50) : (op >= 0x51);
            A64Cond cond;
            if (is_eqz) {
                cond = A64_EQ;
            } else {
                static const A64Cond tbl[10] = {A64_EQ, A64_NE, A64_LT, A64_LO, A64_GT,
                                                A64_HI, A64_LE, A64_LS, A64_GE, A64_HS};
                unsigned idx = is64 ? (op - 0x51u) : (op - 0x46u);
                cond = tbl[idx];
            }
            uint8_t next_op = (r.p < r.end) ? *r.p : 0;
            int consumed_eqz = 0;
            if (next_op == 0x45u && (r.p + 1 < r.end) && (r.p[1] == 0x0du || r.p[1] == 0x04u)) {
                cond = (A64Cond)(cond ^ 1u);
                next_op = r.p[1];
                consumed_eqz = 1;
            }
            if (next_op == 0x0du || next_op == 0x04u) {
                // Fused CMP + br_if / if: avoid redundant movs when vstk will be empty after pop!
                int use_imm = 0;
                uint32_t imm12 = 0;
                unsigned ra = 9, rb = 11;
                if (is_eqz) {
                    ra = vpop_any(&fc, 9);
                    use_imm = 1;
                    imm12 = 0;
                } else {
                    uint64_t cimm = 0;
                    if (vpeek_const(&fc, &cimm) && (is64 ? cimm <= 0xfffu : (uint32_t)cimm <= 0xfffu)) {
                        vdrop_top(&fc);
                        ra = vpop_any(&fc, 9);
                        use_imm = 1;
                        imm12 = (uint32_t)cimm;
                    } else {
                        rb = vpop_any(&fc, 11);
                        ra = vpop_any(&fc, 9);
                    }
                }
                if (fc.vlen > 0) {
                    if (ra != 9) { a64_mov_reg(b, 1, 9, ra); ra = 9; }
                    if (!use_imm && rb != 11) { a64_mov_reg(b, 1, 11, rb); rb = 11; }
                    vflush_all(&fc);
                }
                if (consumed_eqz) r.p++; // consume 0x45
                r.p++; // consume 0x0d or 0x04
                int can_cbz = (use_imm && imm12 == 0 && (cond == A64_EQ || cond == A64_NE));
                if (next_op == 0x0du) {
                    uint32_t rel;
                    if (bc_u32(&r, &rel) != 0 || rel >= fc.ctrl_len) { fc.err = 1; break; }
                    CtrlFrame *t = &fc.ctrl[fc.ctrl_len - 1 - rel];
                    if (t->kind == CTRL_LOOP && t->param_arity == 0 && fc.depth == t->base_depth) {
                        if (can_cbz) {
                            if (cond == A64_EQ) a64_cbz_to(b, is64, ra, t->start_pos);
                            else a64_cbnz_to(b, is64, ra, t->start_pos);
                        } else {
                            if (use_imm) a64_cmp_imm(b, is64, ra, imm12);
                            else a64_cmp_reg(b, is64, ra, rb);
                            a64_b_cond_to(b, cond, t->start_pos);
                        }
                    } else if (t->kind != CTRL_LOOP && t->kind != CTRL_FUNC &&
                               t->result_arity == 0 && fc.depth == t->base_depth) {
                        if (can_cbz) {
                            A64Fixup fx = (cond == A64_EQ) ? a64_cbz_placeholder(b, is64, ra)
                                                           : a64_cbnz_placeholder(b, is64, ra);
                            fx_push(&t->end_fxs, &t->end_len, &t->end_cap, fx, &fc.err);
                        } else {
                            if (use_imm) a64_cmp_imm(b, is64, ra, imm12);
                            else a64_cmp_reg(b, is64, ra, rb);
                            fx_push(&t->end_fxs, &t->end_len, &t->end_cap,
                                    a64_b_cond_placeholder(b, cond), &fc.err);
                        }
                    } else {
                        if (use_imm) a64_cmp_imm(b, is64, ra, imm12);
                        else a64_cmp_reg(b, is64, ra, rb);
                        A64Fixup skip = a64_b_cond_placeholder(b, (A64Cond)(cond ^ 1u));
                        emit_branch_to(&fc, rel);
                        a64_patch_fixup(b, skip, a64_pos(b));
                    }
                } else {
                    uint32_t pa, ra_arity;
                    if (parse_block_type(mod, &r, &pa, &ra_arity) != 0) { fc.err = 1; break; }
                    A64Fixup else_fx;
                    if (can_cbz) {
                        else_fx = (cond == A64_EQ) ? a64_cbnz_placeholder(b, is64, ra)
                                                   : a64_cbz_placeholder(b, is64, ra);
                    } else {
                        if (use_imm) a64_cmp_imm(b, is64, ra, imm12);
                        else a64_cmp_reg(b, is64, ra, rb);
                        else_fx = a64_b_cond_placeholder(b, (A64Cond)(cond ^ 1u));
                    }
                    CtrlFrame *nf = ctrl_push(&fc, CTRL_IF, pa, ra_arity);
                    if (!nf) break;
                    nf->else_fx = else_fx;
                }
                break;
            }
            if (is_eqz) {
                unsigned ra = vpop_any(&fc, 9);
                unsigned rd = valloc_reg(&fc);
                a64_cmp_imm(b, is64, ra, 0);
                a64_cset(b, 0, rd, A64_EQ);
                vpush_reg(&fc, rd);
                break;
            }
            uint64_t cimm = 0;
            if (vpeek_const(&fc, &cimm) && (is64 ? cimm <= 0xfffu : (uint32_t)cimm <= 0xfffu)) {
                vdrop_top(&fc);
                unsigned ra = vpop_any(&fc, 9);
                unsigned rd = valloc_reg(&fc);
                a64_cmp_imm(b, is64, ra, (uint32_t)cimm);
                a64_cset(b, 0, rd, cond);
                vpush_reg(&fc, rd);
            } else {
                unsigned rb = vpop_any(&fc, 10);
                unsigned ra = vpop_any(&fc, 9);
                unsigned rd = valloc_reg(&fc);
                a64_cmp_reg(b, is64, ra, rb);
                a64_cset(b, 0, rd, cond);
                vpush_reg(&fc, rd);
            }
            break;
        }

        // ---- Floating-point comparisons (f32: 0x5b..0x60, f64: 0x61..0x66) ------------------
        case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0x60:
        case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: {
            int is64 = (op >= 0x61);
            unsigned idx = is64 ? (op - 0x61u) : (op - 0x5bu);
            // ARMv8 FCMP sets NZCV: EQ(Z=1), LT(N=1->MI), GT(GT), LE(LS), GE(GE), NE(NE, true on NaN!)
            static const A64Cond ftbl[6] = {A64_EQ, A64_NE, A64_MI, A64_GT, A64_LS, A64_GE};
            emit_pop(&fc, 10);
            emit_pop(&fc, 9);
            a64_fmov_to_fp(b, is64, 0, 9);
            a64_fmov_to_fp(b, is64, 1, 10);
            a64_fcmp(b, is64, 0, 1);
            a64_cset(b, 0, 9, ftbl[idx]);
            emit_push(&fc, 9);
            break;
        }

        // ---- Integer unary ops (clz, ctz, popcnt) -------------------------------------------
        case 0x67: case 0x79: // clz
            emit_pop(&fc, 9);
            a64_clz(b, op == 0x79, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0x68: case 0x7a: // ctz
            emit_pop(&fc, 9);
            a64_rbit(b, op == 0x7a, 9, 9);
            a64_clz(b, op == 0x7a, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0x69: case 0x7b: // popcnt
            vflush_all(&fc);
            emit_pop(&fc, 0);
            emit_call_helper(&fc, op == 0x7b ? HLP_POPCNT64 : HLP_POPCNT32,
                             (uintptr_t)(op == 0x7b ? &helper_popcnt64 : &helper_popcnt32));
            emit_push(&fc, 0);
            break;

        // ---- Integer binary ops (i32: 0x6a..0x78, i64: 0x7c..0x8a) --------------------------
        case 0x6a: case 0x6b: case 0x6c: case 0x71: case 0x72: case 0x73:
        case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
        case 0x7c: case 0x7d: case 0x7e: case 0x83: case 0x84: case 0x85:
        case 0x86: case 0x87: case 0x88: case 0x89: case 0x8a: {
            int is64 = (op >= 0x7c);
            uint8_t base = is64 ? (uint8_t)(op - 0x7c + 0x6a) : op;
            uint64_t cimm = 0;
            if ((base == 0x6a || base == 0x6b) && vpeek_const(&fc, &cimm)) {
                uint64_t uv = is64 ? cimm : (uint64_t)(uint32_t)cimm;
                uint64_t neg_uv = is64 ? (0u - uv) : (uint64_t)(uint32_t)(0u - (uint32_t)uv);
                int flip = 0;
                uint32_t imm12 = 0, shift12 = 0;
                int matched = 0;
                if (uv <= 0xfffu) { imm12 = (uint32_t)uv; matched = 1; }
                else if ((uv & 0xfffu) == 0 && (uv >> 12) <= 0xfffu) { imm12 = (uint32_t)(uv >> 12); shift12 = 1; matched = 1; }
                else if (neg_uv <= 0xfffu) { imm12 = (uint32_t)neg_uv; flip = 1; matched = 1; }
                else if ((neg_uv & 0xfffu) == 0 && (neg_uv >> 12) <= 0xfffu) { imm12 = (uint32_t)(neg_uv >> 12); shift12 = 1; flip = 1; matched = 1; }
                if (matched) {
                    vdrop_top(&fc);
                    unsigned ra = vpop_any(&fc, 9);
                    unsigned rd = 0;
                    int is_tee = 0;
                    int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                    if (!fused_loc) rd = valloc_reg(&fc);
                    int do_add = (base == 0x6a) ^ flip;
                    if (do_add) a64_add_imm(b, is64, rd, ra, imm12, shift12);
                    else a64_sub_imm(b, is64, rd, ra, imm12, shift12);
                    if (fused_loc) {
                        if (is_tee) vpush_local(&fc, rd);
                    } else {
                        vpush_reg(&fc, rd);
                    }
                    break;
                }
            }
            if (base == 0x71 && vpeek_const(&fc, &cimm)) {
                // Single-instruction AND rd, ra, #((1<<N)-1) for low-bit masks (0xff, 0xffff, 0x3ffffff, ...)
                uint64_t uv = is64 ? cimm : (uint64_t)(uint32_t)cimm;
                uint64_t all_ones = is64 ? UINT64_MAX : UINT32_MAX;
                if (uv != 0 && uv != all_ones && (uv & (uv + 1u)) == 0) {
                    unsigned ones = 0;
                    for (uint64_t t = uv; t; t >>= 1) ones++;
                    vdrop_top(&fc);
                    unsigned ra = vpop_any(&fc, 9);
                    unsigned rd = 0;
                    int is_tee = 0;
                    int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                    if (!fused_loc) rd = valloc_reg(&fc);
                    a64_emit(b, ((uint32_t)is64 << 31) | 0x12000000u | ((uint32_t)is64 << 22) |
                                (((ones - 1u) & 63u) << 10) | ((ra & 31u) << 5) | (rd & 31u));
                    if (fused_loc) { if (is_tee) vpush_local(&fc, rd); }
                    else vpush_reg(&fc, rd);
                    break;
                }
            }
            if ((base == 0x74 || base == 0x75 || base == 0x76 || base == 0x77 || base == 0x78) &&
                vpeek_const(&fc, &cimm)) {
                vdrop_top(&fc);
                unsigned mask = is64 ? 63u : 31u;
                unsigned sh = (unsigned)(cimm & mask);
                unsigned ra = vpop_any(&fc, 9);
                unsigned rd = 0;
                int is_tee = 0;
                int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                if (!fused_loc) rd = valloc_reg(&fc);
                if (sh == 0) {
                    if (rd != ra) a64_mov_reg(b, is64, rd, ra);
                } else if (base == 0x74) a64_lsl_imm(b, is64, rd, ra, sh);
                else if (base == 0x75) a64_asr_imm(b, is64, rd, ra, sh);
                else if (base == 0x76) a64_lsr_imm(b, is64, rd, ra, sh);
                else {
                    // rotl/rotr by immediate -> single EXTR rd, ra, ra, #ror_amt
                    unsigned ror_amt = (base == 0x77) ? (((is64 ? 64u : 32u) - sh) & mask) : sh;
                    a64_emit(b, ((uint32_t)is64 << 31) | 0x13800000u | ((uint32_t)is64 << 22) |
                                ((ra & 31u) << 16) | ((ror_amt & 63u) << 10) | ((ra & 31u) << 5) | (rd & 31u));
                }
                if (fused_loc) { if (is_tee) vpush_local(&fc, rd); }
                else vpush_reg(&fc, rd);
                break;
            }
            if ((base == 0x6c) && r.p < r.end && *r.p == (is64 ? 0x7cu : 0x6au) && fc.depth >= 3) {
                // Fuse mul + add -> single MADD rd, ra, rb, racc (+ optional local.set/tee)
                r.p++; // consume add
                unsigned rb = vpop_any(&fc, 10);
                unsigned ra = vpop_any(&fc, 9);
                unsigned racc = vpop_any(&fc, 11);
                unsigned rd = 0;
                int is_tee = 0;
                int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
                if (!fused_loc) rd = valloc_reg(&fc);
                a64_emit(b, ((uint32_t)is64 << 31) | 0x1b000000u | ((rb & 31u) << 16) |
                            ((racc & 31u) << 10) | ((ra & 31u) << 5) | (rd & 31u));
                if (fused_loc) {
                    if (is_tee) vpush_local(&fc, rd);
                } else {
                    vpush_reg(&fc, rd);
                }
                break;
            }
            unsigned rb = vpop_any(&fc, 10);
            unsigned ra = vpop_any(&fc, 9);
            unsigned rd = 0;
            int is_tee = 0;
            int fused_loc = try_fuse_local_dest(&fc, &r, local_pin_reg, local_types, nlocals, &rd, &is_tee);
            if (!fused_loc) rd = valloc_reg(&fc);
            switch (base) {
            case 0x6a: a64_add_reg(b, is64, rd, ra, rb); break;
            case 0x6b: a64_sub_reg(b, is64, rd, ra, rb); break;
            case 0x6c: a64_mul(b, is64, rd, ra, rb); break;
            case 0x71: a64_and_reg(b, is64, rd, ra, rb); break;
            case 0x72: a64_orr_reg(b, is64, rd, ra, rb); break;
            case 0x73: a64_eor_reg(b, is64, rd, ra, rb); break;
            case 0x74: a64_lslv(b, is64, rd, ra, rb); break;
            case 0x75: a64_asrv(b, is64, rd, ra, rb); break;
            case 0x76: a64_lsrv(b, is64, rd, ra, rb); break;
            case 0x77:
                a64_neg(b, is64, 10, rb);
                a64_rorv(b, is64, rd, ra, 10);
                break;
            case 0x78: a64_rorv(b, is64, rd, ra, rb); break;
            default: break;
            }
            if (fused_loc) {
                if (is_tee) vpush_local(&fc, rd);
            } else {
                vpush_reg(&fc, rd);
            }
            break;
        }

        // ---- Integer division & remainder (with exact WASM traps) ---------------------------
        case 0x6d: case 0x6e: case 0x6f: case 0x70:
        case 0x7f: case 0x80: case 0x81: case 0x82: {
            int is64 = (op >= 0x7f);
            uint8_t base = is64 ? (uint8_t)(op - 0x7f + 0x6d) : op;
            emit_pop(&fc, 10); // divisor
            emit_pop(&fc, 9);  // dividend
            // Trap on divide by zero
            A64Fixup nz = a64_cbnz_placeholder(b, is64, 10);
            emit_trap(&fc, WASM_TRAP_DIV_BY_ZERO);
            a64_patch_fixup(b, nz, a64_pos(b));
            if (base == 0x6d) { // div_s: trap on INT_MIN / -1
                if (is64) a64_mov_imm64(b, 11, UINT64_C(0x8000000000000000));
                else a64_mov_imm32(b, 11, 0x80000000u);
                a64_cmp_reg(b, is64, 9, 11);
                A64Fixup ok1 = a64_b_cond_placeholder(b, A64_NE);
                if (is64) a64_mov_imm64(b, 12, UINT64_MAX);
                else a64_mov_imm32(b, 12, 0xffffffffu);
                a64_cmp_reg(b, is64, 10, 12);
                A64Fixup ok2 = a64_b_cond_placeholder(b, A64_NE);
                emit_trap(&fc, WASM_TRAP_INT_OVERFLOW);
                size_t ok_pos = a64_pos(b);
                a64_patch_fixup(b, ok1, ok_pos);
                a64_patch_fixup(b, ok2, ok_pos);
                a64_sdiv(b, is64, 9, 9, 10);
            } else if (base == 0x6e) { // div_u
                a64_udiv(b, is64, 9, 9, 10);
            } else if (base == 0x6f) { // rem_s (INT_MIN % -1 == 0 on AArch64 sdiv+msub!)
                a64_sdiv(b, is64, 11, 9, 10);
                a64_msub(b, is64, 9, 11, 10, 9);
            } else { // rem_u
                a64_udiv(b, is64, 11, 9, 10);
                a64_msub(b, is64, 9, 11, 10, 9);
            }
            emit_push(&fc, 9);
            break;
        }

        // ---- Floating-point unary/binary ops (f32: 0x8b..0x98, f64: 0x99..0xa6) -------------
        case 0x8b: case 0x8c: case 0x91:
        case 0x99: case 0x9a: case 0x9f: { // abs, neg, sqrt
            int is64 = (op >= 0x99);
            emit_pop(&fc, 9);
            a64_fmov_to_fp(b, is64, 0, 9);
            if (op == 0x8b || op == 0x99) a64_fabs(b, is64, 0, 0);
            else if (op == 0x8c || op == 0x9a) a64_fneg(b, is64, 0, 0);
            else a64_fsqrt(b, is64, 0, 0);
            a64_fmov_to_gpr(b, is64, 9, 0);
            emit_push(&fc, 9);
            break;
        }
        case 0x8d: case 0x8e: case 0x8f: case 0x90:
        case 0x9b: case 0x9c: case 0x9d: case 0x9e: { // ceil, floor, trunc, nearest
            vflush_all(&fc);
            emit_pop(&fc, 1);
            a64_mov_imm32(b, 0, op);
            emit_call_helper(&fc, HLP_FP_UNOP, (uintptr_t)&helper_fp_unop);
            emit_push(&fc, 0);
            break;
        }
        case 0x92: case 0x93: case 0x94: case 0x95:
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: { // add, sub, mul, div
            int is64 = (op >= 0xa0);
            uint8_t base = is64 ? (uint8_t)(op - 0xa0 + 0x92) : op;
            emit_pop(&fc, 10);
            emit_pop(&fc, 9);
            a64_fmov_to_fp(b, is64, 0, 9);
            a64_fmov_to_fp(b, is64, 1, 10);
            if (base == 0x92) a64_fadd(b, is64, 0, 0, 1);
            else if (base == 0x93) a64_fsub(b, is64, 0, 0, 1);
            else if (base == 0x94) a64_fmul(b, is64, 0, 0, 1);
            else a64_fdiv(b, is64, 0, 0, 1);
            a64_fmov_to_gpr(b, is64, 9, 0);
            emit_push(&fc, 9);
            break;
        }
        case 0x96: case 0x97: case 0x98:
        case 0xa4: case 0xa5: case 0xa6: { // min, max, copysign
            vflush_all(&fc);
            emit_pop(&fc, 2);
            emit_pop(&fc, 1);
            a64_mov_imm32(b, 0, op);
            emit_call_helper(&fc, HLP_FP_BINOP, (uintptr_t)&helper_fp_binop);
            emit_push(&fc, 0);
            break;
        }

        // ---- Conversions (0xa7..0xc4) -------------------------------------------------------
        case 0xa7: // i32.wrap_i64
            emit_pop(&fc, 9);
            a64_uxtw(b, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xac: // i64.extend_i32_s
            emit_pop(&fc, 9);
            a64_sxtw(b, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xad: // i64.extend_i32_u
            emit_pop(&fc, 9);
            a64_uxtw(b, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xa8: case 0xa9: case 0xaa: case 0xab:
        case 0xae: case 0xaf: case 0xb0: case 0xb1: { // trapping trunc float -> int
            vflush_all(&fc);
            emit_pop(&fc, 1);
            a64_mov_imm32(b, 0, op);
            a64_mov_reg(b, 1, 2, R_VSP); // write result directly to [R_VSP]
            emit_call_helper(&fc, HLP_TRUNC_TRAP, (uintptr_t)&helper_trunc_trap);
            A64Fixup ok_fx = a64_cbz_placeholder(b, 0, 0);
            a64_str_uimm(b, 2, 0, R_INST, (uint32_t)offsetof(WasmJitInstance, last_trap));
            fx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, a64_b_placeholder(b), &fc.err);
            a64_patch_fixup(b, ok_fx, a64_pos(b));
            a64_add_imm(b, 1, R_VSP, R_VSP, 8, 0);
            fc.depth++;
            break;
        }
        case 0xb2: case 0xb3: case 0xb4: case 0xb5:
        case 0xb7: case 0xb8: case 0xb9: case 0xba: { // convert int -> float
            int fp64 = (op >= 0xb7);
            int int64 = (op == 0xb4 || op == 0xb5 || op == 0xb9 || op == 0xba);
            int is_u = (op == 0xb3 || op == 0xb5 || op == 0xb8 || op == 0xba);
            emit_pop(&fc, 9);
            if (is_u) a64_ucvtf(b, int64, fp64, 0, 9);
            else a64_scvtf(b, int64, fp64, 0, 9);
            a64_fmov_to_gpr(b, fp64, 9, 0);
            emit_push(&fc, 9);
            break;
        }
        case 0xb6: // f32.demote_f64
            emit_pop(&fc, 9);
            a64_fmov_to_fp(b, 1, 0, 9);
            a64_fcvt_d_to_s(b, 0, 0);
            a64_fmov_to_gpr(b, 0, 9, 0);
            emit_push(&fc, 9);
            break;
        case 0xbb: // f64.promote_f32
            emit_pop(&fc, 9);
            a64_fmov_to_fp(b, 0, 0, 9);
            a64_fcvt_s_to_d(b, 0, 0);
            a64_fmov_to_gpr(b, 1, 9, 0);
            emit_push(&fc, 9);
            break;
        case 0xbc: case 0xbd: case 0xbe: case 0xbf: // reinterpret (no-op on 64-bit bit slots!)
            break;
        case 0xc0: // i32.extend8_s
            emit_pop(&fc, 9);
            a64_sxtb(b, 0, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xc1: // i32.extend16_s
            emit_pop(&fc, 9);
            a64_sxth(b, 0, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xc2: // i64.extend8_s
            emit_pop(&fc, 9);
            a64_sxtb(b, 1, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xc3: // i64.extend16_s
            emit_pop(&fc, 9);
            a64_sxth(b, 1, 9, 9);
            emit_push(&fc, 9);
            break;
        case 0xc4: // i64.extend32_s
            emit_pop(&fc, 9);
            a64_sxtw(b, 9, 9);
            emit_push(&fc, 9);
            break;

        // ---- 0xfc prefix: saturating trunc + bulk memory (memory.copy / memory.fill) --------
        case 0xfc: {
            uint32_t sub;
            if (bc_u32(&r, &sub) != 0) {
                fc.err = 1;
                break;
            }
            if (sub <= 7) { // trunc_sat_*
                vflush_all(&fc);
                emit_pop(&fc, 1);
                a64_mov_imm32(b, 0, sub);
                emit_call_helper(&fc, HLP_TRUNC_SAT, (uintptr_t)&helper_trunc_sat);
                emit_push(&fc, 0);
            } else if (sub == 10) { // memory.copy
                uint8_t m1, m2;
                if (bc_u8(&r, &m1) != 0 || bc_u8(&r, &m2) != 0) {
                    fc.err = 1;
                    break;
                }
                vflush_all(&fc);
                emit_pop(&fc, 3); // len
                emit_pop(&fc, 2); // src
                emit_pop(&fc, 1); // dst
                a64_mov_reg(b, 1, 0, R_INST);
                emit_call_helper(&fc, HLP_MEM_COPY, (uintptr_t)&helper_mem_copy);
                fx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, a64_cbnz_placeholder(b, 0, 0), &fc.err);
            } else if (sub == 11) { // memory.fill
                uint8_t m1;
                if (bc_u8(&r, &m1) != 0) {
                    fc.err = 1;
                    break;
                }
                vflush_all(&fc);
                emit_pop(&fc, 3); // len
                emit_pop(&fc, 2); // val
                emit_pop(&fc, 1); // dst
                a64_mov_reg(b, 1, 0, R_INST);
                emit_call_helper(&fc, HLP_MEM_FILL, (uintptr_t)&helper_mem_fill);
                fx_push(&fc.trap_fxs, &fc.trap_len, &fc.trap_cap, a64_cbnz_placeholder(b, 0, 0), &fc.err);
            } else {
                fc.err = 1;
            }
            break;
        }

        // ---- 0xfd prefix: WebAssembly SIMD128 -> AArch64 NEON Q-registers -------------------
        case 0xfd: {
            uint32_t sub;
            if (bc_u32(&r, &sub) != 0) {
                fc.err = 1;
                break;
            }
            if (sub == 0x00u) { // v128.load
                uint32_t align, offset;
                if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) { fc.err = 1; break; }
                unsigned qd = valloc_qreg(&fc);
                if (mod->use_guard_pages && offset == 0) {
                    unsigned ra = vpop_any(&fc, 9);
                    a64_emit(b, 0x3ce04800u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | (qd & 31u));
                } else {
                    emit_mem_ea_check(&fc, offset, 16);
                    a64_ldr_q_reg(b, qd, R_MEM, 9);
                }
                vpush_qreg(&fc, qd);
            } else if (sub >= 0x01u && sub <= 0x06u) { // v128.load{8x8,16x4,32x2}_{s,u}
                uint32_t align, offset;
                if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) { fc.err = 1; break; }
                unsigned qd = valloc_qreg(&fc);
                if (mod->use_guard_pages && offset == 0) {
                    unsigned ra = vpop_any(&fc, 9);
                    a64_emit(b, 0xfc604800u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | (qd & 31u));
                } else {
                    emit_mem_ea_check(&fc, offset, 8);
                    a64_emit(b, 0xfc696a80u | (qd & 31u)); // LDR D_qd, [x20, x9]
                }
                static const uint32_t k_ext[6] = {
                    0x0f08a400u, 0x2f08a400u, // SXTL / UXTL 8B->8H
                    0x0f10a400u, 0x2f10a400u, // SXTL / UXTL 4H->4S
                    0x0f20a400u, 0x2f20a400u, // SXTL / UXTL 2S->2D
                };
                a64_emit(b, k_ext[sub - 0x01u] | ((qd & 31u) << 5) | (qd & 31u));
                vpush_qreg(&fc, qd);
                if (sub == 0x05u) fc.vstk[fc.vlen - 1].flags = VF_SXTW;
            } else if (sub == 0x5cu || sub == 0x5du) { // v128.load32_zero / v128.load64_zero
                uint32_t align, offset;
                if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) { fc.err = 1; break; }
                unsigned qd = valloc_qreg(&fc);
                if (mod->use_guard_pages && offset == 0) {
                    unsigned ra = vpop_any(&fc, 9);
                    uint32_t base_op = (sub == 0x5cu) ? 0xbc604800u : 0xfc604800u;
                    a64_emit(b, base_op | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | (qd & 31u));
                } else {
                    emit_mem_ea_check(&fc, offset, sub == 0x5cu ? 4u : 8u);
                    a64_emit(b, (sub == 0x5cu ? 0xbc696a80u : 0xfc696a80u) | (qd & 31u));
                }
                vpush_qreg(&fc, qd);
            } else if (sub == 0x0bu) { // v128.store
                uint32_t align, offset;
                if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) { fc.err = 1; break; }
                unsigned qv = vpop_q(&fc, 0);
                if (mod->use_guard_pages && offset == 0) {
                    unsigned ra = vpop_any(&fc, 9);
                    a64_emit(b, 0x3ca04800u | ((ra & 31u) << 16) | ((R_MEM & 31u) << 5) | (qv & 31u));
                } else {
                    emit_mem_ea_check(&fc, offset, 16);
                    a64_str_q_reg(b, qv, R_MEM, 9);
                }
            } else if (sub == 0x0cu) { // v128.const (16 bytes)
                if ((size_t)(r.end - r.p) < 16) { fc.err = 1; break; }
                uint64_t lo, hi;
                memcpy(&lo, r.p, 8);
                memcpy(&hi, r.p + 8, 8);
                r.p += 16;
                unsigned qd = valloc_qreg(&fc);
                if (lo == 0 && hi == 0) {
                    a64_veor(b, qd, qd, qd);
                } else {
                    a64_mov_imm64(b, 9, lo);
                    a64_fmov_to_fp(b, 1, qd, 9);
                    a64_mov_imm64(b, 10, hi);
                    a64_vins_d1_gpr(b, qd, 10);
                }
                vpush_qreg(&fc, qd);
            } else if (sub == 0x0du) { // i8x16.shuffle (16 lane indices)
                if ((size_t)(r.end - r.p) < 16) { fc.err = 1; break; }
                uint64_t lo, hi;
                memcpy(&lo, r.p, 8);
                memcpy(&hi, r.p + 8, 8);
                r.p += 16;
                emit_v128_pop(&fc, 1); // v1 in Q1
                emit_v128_pop(&fc, 0); // v0 in Q0 (contiguous pair Q0,Q1 for TBL2!)
                a64_mov_imm64(b, 9, lo);
                a64_mov_imm64(b, 10, hi);
                a64_fmov_to_fp(b, 1, 2, 9);
                a64_vins_d1_gpr(b, 2, 10);
                a64_vtbl2(b, 0, 0, 2);
                emit_v128_push(&fc, 0);
            } else if (sub == 0x0eu) { // i8x16.swizzle
                emit_v128_pop(&fc, 1);
                emit_v128_pop(&fc, 0);
                a64_vtbl1(b, 0, 0, 1);
                emit_v128_push(&fc, 0);
            } else if (sub >= 0x0fu && sub <= 0x14u) { // splat (i8x16/i16x8/i32x4/i64x2/f32x4/f64x2)
                static const unsigned k_log2[6] = {0, 1, 2, 3, 2, 3};
                unsigned ra = vpop_any(&fc, 9);
                a64_vdup_gpr(b, k_log2[sub - 0x0fu], 0, ra);
                emit_v128_push(&fc, 0);
            } else if (sub >= 0x15u && sub <= 0x22u) { // extract_lane / replace_lane
                uint8_t lane;
                if (bc_u8(&r, &lane) != 0) { fc.err = 1; break; }
                int is_replace = (sub == 0x17u || sub == 0x1au || sub == 0x1cu ||
                                  sub == 0x1eu || sub == 0x20u || sub == 0x22u);
                if (!is_replace) {
                    vflush_all(&fc);
                    a64_sub_imm(b, 1, R_VSP, R_VSP, 16, 0);
                    if (fc.depth >= 2) fc.depth -= 2; else fc.depth = 0;
                    if (sub == 0x15u && lane < 16) a64_ldrsb_uimm(b, 0, 9, R_VSP, lane);
                    else if (sub == 0x16u && lane < 16) a64_ldr_uimm(b, 0, 9, R_VSP, lane);
                    else if (sub == 0x18u && lane < 8) a64_ldrsh_uimm(b, 0, 9, R_VSP, (uint32_t)lane * 2u);
                    else if (sub == 0x19u && lane < 8) a64_ldr_uimm(b, 1, 9, R_VSP, (uint32_t)lane * 2u);
                    else if ((sub == 0x1bu || sub == 0x1fu) && lane < 4) a64_ldr_uimm(b, 2, 9, R_VSP, (uint32_t)lane * 4u);
                    else if ((sub == 0x1du || sub == 0x21u) && lane < 2) a64_ldr_uimm(b, 3, 9, R_VSP, (uint32_t)lane * 8u);
                    else { fc.err = 1; break; }
                    emit_push(&fc, 9);
                } else {
                    emit_pop(&fc, 9); // new lane value
                    vflush_all(&fc);
                    a64_sub_imm(b, 1, 10, R_VSP, 16, 0);
                    if (sub == 0x17u && lane < 16) a64_str_uimm(b, 0, 9, 10, lane);
                    else if (sub == 0x1au && lane < 8) a64_str_uimm(b, 1, 9, 10, (uint32_t)lane * 2u);
                    else if ((sub == 0x1cu || sub == 0x20u) && lane < 4) a64_str_uimm(b, 2, 9, 10, (uint32_t)lane * 4u);
                    else if ((sub == 0x1eu || sub == 0x22u) && lane < 2) a64_str_uimm(b, 3, 9, 10, (uint32_t)lane * 8u);
                    else { fc.err = 1; break; }
                }
            } else if (sub == 0x4du) { // v128.not
                emit_v128_pop(&fc, 0);
                a64_vnot(b, 0, 0);
                emit_v128_push(&fc, 0);
            } else if (sub >= 0x4eu && sub <= 0x51u) { // v128.and / andnot / or / xor
                unsigned qb = vpop_q(&fc, 1);
                unsigned qa = vpop_q(&fc, 0);
                unsigned qd = valloc_qreg(&fc);
                if (sub == 0x4eu) a64_vand(b, qd, qa, qb);
                else if (sub == 0x4fu) a64_vbic(b, qd, qa, qb);
                else if (sub == 0x50u) a64_vorr(b, qd, qa, qb);
                else a64_veor(b, qd, qa, qb);
                vpush_qreg(&fc, qd);
            } else if (sub == 0x52u) { // v128.bitselect(v1, v2, c) -> (c ? v1 : v2)
                emit_v128_pop(&fc, 2); // c -> Q2
                emit_v128_pop(&fc, 1); // v2 -> Q1
                emit_v128_pop(&fc, 0); // v1 -> Q0
                a64_vbsl(b, 2, 0, 1);  // Q2 = (Q2 & Q0) | (~Q2 & Q1)
                emit_v128_push(&fc, 2);
            } else if (sub == 0x6eu || sub == 0x8eu || sub == 0xaeu || sub == 0xceu ||
                       sub == 0x71u || sub == 0x91u || sub == 0xb1u || sub == 0xd1u ||
                       sub == 0x95u || sub == 0xb5u) {
                // Integer vector add / sub / mul (i8x16, i16x8, i32x4, i64x2) directly in Q-regs
                unsigned qb = vpop_q(&fc, 1);
                unsigned qa = vpop_q(&fc, 0);
                unsigned qd = valloc_qreg(&fc);
                if (sub == 0x6eu) a64_vadd(b, 0, qd, qa, qb);
                else if (sub == 0x8eu) a64_vadd(b, 1, qd, qa, qb);
                else if (sub == 0xaeu) a64_vadd(b, 2, qd, qa, qb);
                else if (sub == 0xceu) a64_vadd(b, 3, qd, qa, qb);
                else if (sub == 0x71u) a64_vsub(b, 0, qd, qa, qb);
                else if (sub == 0x91u) a64_vsub(b, 1, qd, qa, qb);
                else if (sub == 0xb1u) a64_vsub(b, 2, qd, qa, qb);
                else if (sub == 0xd1u) a64_vsub(b, 3, qd, qa, qb);
                else if (sub == 0x95u) a64_vmul(b, 1, qd, qa, qb);
                else a64_vmul(b, 2, qd, qa, qb);
                vpush_qreg(&fc, qd);
            } else if (sub == 0x61u || sub == 0x81u || sub == 0xa1u || sub == 0xc1u) {
                // Integer vector neg (i8x16, i16x8, i32x4, i64x2)
                unsigned lg = (sub == 0x61u) ? 0u : (sub == 0x81u) ? 1u : (sub == 0xa1u) ? 2u : 3u;
                emit_v128_pop(&fc, 0);
                a64_vneg(b, lg, 0, 0);
                emit_v128_push(&fc, 0);
            } else if (sub == 0x6fu || sub == 0x70u || sub == 0x72u || sub == 0x73u ||
                       sub == 0x8fu || sub == 0x90u || sub == 0x92u || sub == 0x93u ||
                       sub == 0x76u || sub == 0x77u || sub == 0x78u || sub == 0x79u ||
                       sub == 0x96u || sub == 0x97u || sub == 0x98u || sub == 0x99u ||
                       sub == 0xb6u || sub == 0xb7u || sub == 0xb8u || sub == 0xb9u) {
                // Saturating add/sub (i8x16/i16x8) + min/max (i8x16/i16x8/i32x4)
                emit_v128_pop(&fc, 1);
                emit_v128_pop(&fc, 0);
                switch (sub) {
                case 0x6fu: a64_vsqadd(b, 0, 0, 0, 1); break;
                case 0x70u: a64_vuqadd(b, 0, 0, 0, 1); break;
                case 0x72u: a64_vsqsub(b, 0, 0, 0, 1); break;
                case 0x73u: a64_vuqsub(b, 0, 0, 0, 1); break;
                case 0x8fu: a64_vsqadd(b, 1, 0, 0, 1); break;
                case 0x90u: a64_vuqadd(b, 1, 0, 0, 1); break;
                case 0x92u: a64_vsqsub(b, 1, 0, 0, 1); break;
                case 0x93u: a64_vuqsub(b, 1, 0, 0, 1); break;
                case 0x76u: a64_vsmin(b, 0, 0, 0, 1); break;
                case 0x77u: a64_vumin(b, 0, 0, 0, 1); break;
                case 0x78u: a64_vsmax(b, 0, 0, 0, 1); break;
                case 0x79u: a64_vumax(b, 0, 0, 0, 1); break;
                case 0x96u: a64_vsmin(b, 1, 0, 0, 1); break;
                case 0x97u: a64_vumin(b, 1, 0, 0, 1); break;
                case 0x98u: a64_vsmax(b, 1, 0, 0, 1); break;
                case 0x99u: a64_vumax(b, 1, 0, 0, 1); break;
                case 0xb6u: a64_vsmin(b, 2, 0, 0, 1); break;
                case 0xb7u: a64_vumin(b, 2, 0, 0, 1); break;
                case 0xb8u: a64_vsmax(b, 2, 0, 0, 1); break;
                case 0xb9u: a64_vumax(b, 2, 0, 0, 1); break;
                default: break;
                }
                emit_v128_push(&fc, 0);
            } else if (sub == 0xe3u || sub == 0xefu) { // f32x4.sqrt / f64x2.sqrt
                emit_v128_pop(&fc, 0);
                a64_vfsqrt(b, sub == 0xefu, 0, 0);
                emit_v128_push(&fc, 0);
            } else if ((sub >= 0xe4u && sub <= 0xe7u) || (sub >= 0xf0u && sub <= 0xf3u)) {
                // f32x4 / f64x2 add, sub, mul, div
                int is64 = (sub >= 0xf0u);
                uint32_t k = is64 ? (sub - 0xf0u) : (sub - 0xe4u);
                emit_v128_pop(&fc, 1);
                emit_v128_pop(&fc, 0);
                if (k == 0) a64_vfadd(b, is64, 0, 0, 1);
                else if (k == 1) a64_vfsub(b, is64, 0, 0, 1);
                else if (k == 2) a64_vfmul(b, is64, 0, 0, 1);
                else a64_vfdiv(b, is64, 0, 0, 1);
                emit_v128_push(&fc, 0);
            } else if ((sub >= 0x41u && sub <= 0x4cu)) { // f32x4 / f64x2 comparisons
                int is64 = (sub >= 0x47u);
                uint32_t k = is64 ? (sub - 0x47u) : (sub - 0x41u);
                emit_v128_pop(&fc, 1);
                emit_v128_pop(&fc, 0);
                if (k == 0) a64_vfcmeq(b, is64, 0, 0, 1);
                else if (k == 1) { a64_vfcmeq(b, is64, 0, 0, 1); a64_vnot(b, 0, 0); }
                else if (k == 2) a64_vfcmgt(b, is64, 0, 1, 0); // lt(a,b) == gt(b,a)
                else if (k == 3) a64_vfcmgt(b, is64, 0, 0, 1);
                else if (k == 4) a64_vfcmge(b, is64, 0, 1, 0); // le(a,b) == ge(b,a)
                else a64_vfcmge(b, is64, 0, 0, 1);
                emit_v128_push(&fc, 0);
            } else if (sub == 0x23u || sub == 0x24u || sub == 0x2du || sub == 0x2eu ||
                       sub == 0x37u || sub == 0x38u || sub == 0xd6u || sub == 0xd7u) {
                // i8x16/i16x8/i32x4/i64x2 eq & ne
                unsigned lg = (sub <= 0x24u) ? 0u : (sub <= 0x2eu) ? 1u : (sub <= 0x38u) ? 2u : 3u;
                int is_ne = (sub == 0x24u || sub == 0x2eu || sub == 0x38u || sub == 0xd7u);
                emit_v128_pop(&fc, 1);
                emit_v128_pop(&fc, 0);
                a64_vcmeq(b, lg, 0, 0, 1);
                if (is_ne) a64_vnot(b, 0, 0);
                emit_v128_push(&fc, 0);
            } else if (sub == 0xd5u) { // i64x2.mul directly in Q-regs
                int both_sxtw = (fc.vlen >= 2 &&
                                 (fc.vstk[fc.vlen - 1].flags & VF_SXTW) &&
                                 (fc.vstk[fc.vlen - 2].flags & VF_SXTW));
                unsigned qb = vpop_q(&fc, 1);
                unsigned qa = vpop_q(&fc, 0);
                unsigned qd = valloc_qreg(&fc);
                if (both_sxtw) {
                    // Pure NEON 32x32->64 widening multiply (zero FP<->GPR domain crossing!)
                    a64_emit(b, 0x0ea12800u | ((qa & 31u) << 5) | 0u);  // XTN v0.2s, v_qa.2d
                    a64_emit(b, 0x0ea12800u | ((qb & 31u) << 5) | 1u);  // XTN v1.2s, v_qb.2d
                    a64_emit(b, 0x0ea1c000u | (qd & 31u));              // SMULL v_qd.2d, v0.2s, v1.2s
                } else {
                    a64_emit(b, 0x4e083c09u | ((qa & 31u) << 5)); // UMOV x9, v_qa.d[0]
                    a64_emit(b, 0x4e083c0au | ((qb & 31u) << 5)); // UMOV x10, v_qb.d[0]
                    a64_mul(b, 1, 11, 9, 10);
                    a64_emit(b, 0x4e183c09u | ((qa & 31u) << 5)); // UMOV x9, v_qa.d[1]
                    a64_emit(b, 0x4e183c0au | ((qb & 31u) << 5)); // UMOV x10, v_qb.d[1]
                    a64_mul(b, 1, 12, 9, 10);
                    a64_fmov_to_fp(b, 1, qd, 11);
                    a64_vins_d1_gpr(b, qd, 12);
                }
                vpush_qreg(&fc, qd);
            } else if ((sub >= 0x87u && sub <= 0x8au) || (sub >= 0xa7u && sub <= 0xaau) ||
                       (sub >= 0xc7u && sub <= 0xcau)) {
                // i16x8/i32x4/i64x2.extend_{low,high}_{s,u} -> SXTL/SXTL2/UXTL/UXTL2 directly in Q-regs
                unsigned qa = vpop_q(&fc, 0);
                unsigned qd = valloc_qreg(&fc);
                uint32_t base_op = (sub <= 0x8au) ? 0x0f08a400u : (sub <= 0xaau) ? 0x0f10a400u : 0x0f20a400u;
                uint32_t k = (sub <= 0x8au) ? (sub - 0x87u) : (sub <= 0xaau) ? (sub - 0xa7u) : (sub - 0xc7u);
                uint32_t qbit = (k & 1u) ? 0x40000000u : 0u;
                uint32_t ubit = (k & 2u) ? 0x20000000u : 0u;
                a64_emit(b, base_op | qbit | ubit | ((qa & 31u) << 5) | (qd & 31u));
                vpush_qreg(&fc, qd);
                if (sub == 0xc7u || sub == 0xc8u) fc.vstk[fc.vlen - 1].flags = VF_SXTW;
            } else if (sub >= 0xdcu && sub <= 0xdfu) {
                // i64x2.extmul_{low,high}_i32x4_{s,u} -> SMULL/SMULL2/UMULL/UMULL2 directly in Q-regs
                unsigned qb = vpop_q(&fc, 1);
                unsigned qa = vpop_q(&fc, 0);
                unsigned qd = valloc_qreg(&fc);
                uint32_t k = sub - 0xdcu;
                uint32_t qbit = (k & 1u) ? 0x40000000u : 0u;
                uint32_t ubit = (k & 2u) ? 0x20000000u : 0u;
                a64_emit(b, 0x0ea0c000u | qbit | ubit | ((qb & 31u) << 16) | ((qa & 31u) << 5) | (qd & 31u));
                vpush_qreg(&fc, qd);
            } else if (sub == 0xfau) { // f32x4.convert_i32x4_s
                emit_v128_pop(&fc, 0);
                a64_vscvtf(b, 0, 0, 0);
                emit_v128_push(&fc, 0);
            } else {
                fc.err = 1;
            }
            break;
        }

        // ---- 0xfe prefix: WebAssembly Threads / Atomics -------------------------------------
        case 0xfe: {
            uint32_t sub;
            if (bc_u32(&r, &sub) != 0) { fc.err = 1; break; }
            if (sub == 0x03u) { // atomic.fence -> DMB ISH
                uint8_t z;
                if (bc_u8(&r, &z) != 0) { fc.err = 1; break; }
                a64_emit(b, 0xd5033bbfu); // DMB ISH
                break;
            }
            uint32_t align, offset;
            if (bc_u32(&r, &align) != 0 || bc_u32(&r, &offset) != 0) { fc.err = 1; break; }
            uint32_t w = wasm_atomic_width(sub);
            if (w == 0) { fc.err = 1; break; }

            // memory.atomic.notify (0x00) and memory.atomic.wait32/64 (0x01, 0x02): OS futex helper
            if (sub <= 0x02u) {
                vflush_all(&fc);
                int nargs_extra = (sub == 0x00u) ? 1 : 2;
                if (nargs_extra == 2) {
                    emit_pop(&fc, 12); // timeout_ns
                    emit_pop(&fc, 11); // expected
                } else {
                    emit_pop(&fc, 11); // count
                }
                emit_mem_ea_check(&fc, offset, w); // x9 = ea
                a64_str_uimm(b, 3, 11, R_VSP, 0);
                if (nargs_extra == 2) a64_str_uimm(b, 3, 12, R_VSP, 8);
                a64_mov_reg(b, 1, 0, R_INST);
                a64_mov_imm32(b, 1, sub);
                a64_mov_reg(b, 1, 2, 9);
                a64_mov_reg(b, 1, 3, R_VSP);
                emit_call_helper(&fc, HLP_ATOMIC_OP, (uintptr_t)&helper_atomic_op);
                a64_add_imm(b, 1, R_VSP, R_VSP, 8, 0);
                fc.depth++;
                break;
            }

            // Hardware-inlined ARMv8.0+ atomics (LDAR / STLR / LDAXR+STLXR LL/SC).
            // Scratch regs x9, x10, x11, x12, x14 are all outside k_vregs -> zero stack flushes!
            uint32_t szb = (w == 1u) ? 0u : (w == 2u ? 1u : (w == 4u ? 2u : 3u));
            int sf = (w == 8u) ? 1 : 0;

            if (sub >= 0x10u && sub <= 0x16u) { // atomic.load*
                emit_mem_ea_check(&fc, offset, w); // x9 = ea
                a64_add_reg(b, 1, 9, R_MEM, 9);    // x9 = R_MEM + ea
                a64_emit(b, (szb << 30) | 0x08dffc00u | (9u << 5) | 10u); // LDAR[B/H] r10, [x9]
                emit_push(&fc, 10);
                break;
            }
            if (sub >= 0x17u && sub <= 0x1du) { // atomic.store*
                emit_pop(&fc, 11);                 // x11 = val
                emit_mem_ea_check(&fc, offset, w); // x9 = ea
                a64_add_reg(b, 1, 9, R_MEM, 9);    // x9 = R_MEM + ea
                a64_emit(b, (szb << 30) | 0x089ffc00u | (9u << 5) | 11u); // STLR[B/H] r11, [x9]
                break;
            }
            if (sub >= 0x1eu && sub <= 0x47u) { // atomic.rmw.{add,sub,and,or,xor,xchg}
                uint32_t group = (sub - 0x1eu) / 7u; // 0:add 1:sub 2:and 3:or 4:xor 5:xchg
                emit_pop(&fc, 11);                 // x11 = val
                emit_mem_ea_check(&fc, offset, w); // x9 = ea
                a64_add_reg(b, 1, 9, R_MEM, 9);    // x9 = R_MEM + ea
                // retry:
                a64_emit(b, (szb << 30) | 0x085ffc00u | (9u << 5) | 10u); // LDAXR[B/H] r10, [x9]
                if (group == 5u) { // xchg
                    a64_emit(b, (szb << 30) | 0x0800fc00u | (14u << 16) | (9u << 5) | 11u); // STLXR w14, r11, [x9]
                    a64_emit(b, 0x35000000u | (((uint32_t)-2 & 0x7ffffu) << 5) | 14u);      // CBNZ w14, -2
                } else {
                    if (group == 0u) a64_add_reg(b, sf, 12, 10, 11);
                    else if (group == 1u) a64_sub_reg(b, sf, 12, 10, 11);
                    else if (group == 2u) a64_and_reg(b, sf, 12, 10, 11);
                    else if (group == 3u) a64_orr_reg(b, sf, 12, 10, 11);
                    else a64_eor_reg(b, sf, 12, 10, 11);
                    a64_emit(b, (szb << 30) | 0x0800fc00u | (14u << 16) | (9u << 5) | 12u); // STLXR w14, r12, [x9]
                    a64_emit(b, 0x35000000u | (((uint32_t)-3 & 0x7ffffu) << 5) | 14u);      // CBNZ w14, -3
                }
                emit_push(&fc, 10);
                break;
            }
            if (sub >= 0x48u && sub <= 0x4eu) { // atomic.rmw.cmpxchg
                emit_pop(&fc, 12);                 // x12 = replacement
                emit_pop(&fc, 11);                 // x11 = expected
                emit_mem_ea_check(&fc, offset, w); // x9 = ea
                a64_add_reg(b, 1, 9, R_MEM, 9);    // x9 = R_MEM + ea
                if (w == 1u) a64_emit(b, 0x12001d6bu);      // AND w11, w11, #0xff
                else if (w == 2u) a64_emit(b, 0x12003d6bu); // AND w11, w11, #0xffff
                // retry:
                a64_emit(b, (szb << 30) | 0x085ffc00u | (9u << 5) | 10u); // 0: LDAXR[B/H] r10, [x9]
                a64_cmp_reg(b, sf, 10, 11);                                 // 1: CMP r10, r11
                a64_emit(b, 0x54000081u);                                 // 2: B.NE +4 (-> CLREX)
                a64_emit(b, (szb << 30) | 0x0800fc00u | (14u << 16) | (9u << 5) | 12u); // 3: STLXR w14, r12, [x9]
                a64_emit(b, 0x35000000u | (((uint32_t)-4 & 0x7ffffu) << 5) | 14u);      // 4: CBNZ w14, -4
                a64_emit(b, 0x14000002u);                                 // 5: B +2 (-> done)
                a64_emit(b, 0xd5033f5fu);                                 // 6: CLREX
                // done:
                emit_push(&fc, 10);
                break;
            }
            fc.err = 1;
            break;
        }

        default:
            fc.err = 1;
            break;
        }
    }

done_body:
    if (fc.err || fc.ctrl_len != 0) goto fail;

    // Normal return epilogue: pop results into saved args_res [sp, #args_sp_off]
    if (!fast_ret_done) {
        size_t ret_pos = a64_pos(b);
        for (size_t k = 0; k < fc.ret_len; ++k) a64_patch_fixup(b, fc.ret_fxs[k], ret_pos);
        if (res_slots > 0) {
            a64_ldr_uimm(b, 3, 10, A64_SP, args_sp_off);
            for (uint32_t k = res_slots; k > 0; --k) {
                a64_sub_imm(b, 1, R_VSP, R_VSP, 8, 0);
                a64_ldr_uimm(b, 3, 9, R_VSP, 0);
                a64_str_uimm(b, 3, 9, 10, (k - 1u) * 8u);
            }
        }
        a64_mov_imm32(b, 0, 0); // return WASM_TRAP_NONE
    }

    // Shared exit epilogue (trap path jumps here with trap code in w0)
    {
        size_t exit_pos = a64_pos(b);
        for (size_t k = 0; k < fc.trap_len; ++k) a64_patch_fixup(b, fc.trap_fxs[k], exit_pos);
        // Restore inst->sp = R_LOC
        a64_str_uimm(b, 3, R_LOC, R_INST, (uint32_t)offsetof(WasmJitInstance, sp));
        if (nsaved & 1u) {
            a64_ldr_uimm(b, 3, saved_regs[nsaved - 1], A64_SP, 16u + (nsaved - 1u) * 8u);
        }
        for (int i = (int)(nsaved & ~1u) - 2; i >= 0; i -= 2) {
            a64_ldp(b, saved_regs[i], saved_regs[i + 1], A64_SP, (int32_t)(16u + (uint32_t)i * 8u));
        }
        a64_ldp_post(b, A64_FP, A64_LR, A64_SP, (int32_t)frame_bytes);
        a64_ret(b);
    }

    free(local_pin_reg);
    free(local_types);
    free(local_slots);
    free(fc.ctrl);
    free(fc.ret_fxs);
    free(fc.trap_fxs);
    return a64_ok(b) ? 0 : -1;

fail:
    free(local_pin_reg);
    free(local_types);
    free(local_slots);
    for (size_t k = 0; k < fc.ctrl_len; ++k) free(fc.ctrl[k].end_fxs);
    free(fc.ctrl);
    free(fc.ret_fxs);
    free(fc.trap_fxs);
    return -1;
}

static int aot_patch_direct_calls(const WasmJitModule *mod, A64Buf *b, const WasmJitCompiled *out,
                                  const AotCallList *cl) {
    if (!cl || cl->len == 0) return 0;
    size_t *tramp_off = (size_t *)malloc(sizeof(size_t) * (mod->func_count ? mod->func_count : 1));
    if (!tramp_off) return -1;
    for (uint32_t i = 0; i < mod->func_count; ++i) tramp_off[i] = SIZE_MAX;

    for (size_t i = 0; i < cl->len; ++i) {
        size_t cw = cl->sites[i].word_idx;
        uint32_t di = cl->sites[i].target_def_idx;
        size_t target_bytes = out->func_offsets[di];
        if (target_bytes == SIZE_MAX) {
            if (tramp_off[di] == SIZE_MAX) {
                tramp_off[di] = a64_bytes(b);
                // Tail-call trampoline: x0=inst, x1=args_res -> helper_call_func(x0=inst, w1=fidx, x2=args_res)
                a64_mov_reg(b, 1, 2, 1);
                a64_mov_imm32(b, 1, mod->import_func_count + di);
                a64_ldr_uimm(b, 3, 16, R_INST, (uint32_t)offsetof(WasmJitInstance, helpers));
                a64_ldr_uimm(b, 3, 16, 16, HLP_CALL_FUNC * 8u);
                a64_emit(b, 0xd61f0200u); // BR x16
            }
            target_bytes = tramp_off[di];
        }
        int64_t delta = (int64_t)(target_bytes / 4u) - (int64_t)cw;
        if (delta < -(1LL << 25) || delta >= (1LL << 25)) {
            free(tramp_off);
            return -1;
        }
        b->out[cw] = 0x94000000u | ((uint32_t)delta & 0x03ffffffu);
    }
    free(tramp_off);
    return a64_ok(b) ? 0 : -1;
}

int wasm_jit_compile_a64(const WasmJitModule *mod, uint32_t *code_buf, size_t cap_words, WasmJitCompiled *out) {
    memset(out, 0, sizeof(*out));
    if (!mod || !code_buf || cap_words == 0) return -1;

    out->module = mod;
    out->code_base = (uintptr_t)code_buf;
    out->func_count = mod->func_count;
    if (mod->func_count > 0) {
        out->func_offsets = (size_t *)calloc(mod->func_count, sizeof(size_t));
        if (!out->func_offsets) return -1;
    }

    A64Buf b;
    a64_buf_init(&b, code_buf, cap_words);
    AotCallList aot_calls = {0};

    for (uint32_t i = 0; i < mod->func_count; ++i) {
        out->func_offsets[i] = a64_bytes(&b);
        if (compile_function(mod, i, &b, mod->aot_pic ? &aot_calls : NULL) != 0) {
            free(aot_calls.sites);
            wasm_jit_compiled_destroy(out);
            return -1;
        }
    }
    if (mod->aot_pic && aot_patch_direct_calls(mod, &b, out, &aot_calls) != 0) {
        free(aot_calls.sites);
        wasm_jit_compiled_destroy(out);
        return -1;
    }
    free(aot_calls.sites);

    out->code_bytes = a64_bytes(&b);
    return 0;
}

int wasm_jit_compile_a64_partial(const WasmJitModule *mod, uint32_t *code_buf, size_t cap_words, WasmJitCompiled *out,
                                 uint32_t *out_compiled_count) {
    memset(out, 0, sizeof(*out));
    if (out_compiled_count) *out_compiled_count = 0;
    if (!mod || !code_buf || cap_words == 0) return -1;

    out->module = mod;
    out->code_base = (uintptr_t)code_buf;
    out->func_count = mod->func_count;
    if (mod->func_count > 0) {
        out->func_offsets = (size_t *)malloc(mod->func_count * sizeof(size_t));
        if (!out->func_offsets) return -1;
        for (uint32_t i = 0; i < mod->func_count; ++i) out->func_offsets[i] = SIZE_MAX;
    }

    A64Buf b;
    a64_buf_init(&b, code_buf, cap_words);
    AotCallList aot_calls = {0};
    uint32_t compiled = 0;
    for (uint32_t i = 0; i < mod->func_count; ++i) {
        size_t saved_len = b.len;
        size_t saved_calls = aot_calls.len;
        size_t off = a64_bytes(&b);
        if (compile_function(mod, i, &b, mod->aot_pic ? &aot_calls : NULL) == 0 && a64_ok(&b)) {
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
    if (mod->aot_pic && aot_patch_direct_calls(mod, &b, out, &aot_calls) != 0) {
        free(aot_calls.sites);
        wasm_jit_compiled_destroy(out);
        return -1;
    }
    free(aot_calls.sites);
    out->code_bytes = a64_bytes(&b);
    if (out_compiled_count) *out_compiled_count = compiled;
    return 0;
}

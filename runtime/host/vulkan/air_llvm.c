#include "host/vulkan/air_llvm.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HMODULE AirLlvmDlHandle;
static AirLlvmDlHandle air_llvm_dlopen(const char *name) { return LoadLibraryA(name); }
static void *air_llvm_dlsym(AirLlvmDlHandle h, const char *sym) {
    return h ? (void *)(uintptr_t)GetProcAddress(h, sym) : NULL;
}
#else
#include <dlfcn.h>
typedef void *AirLlvmDlHandle;
static AirLlvmDlHandle air_llvm_dlopen(const char *name) { return dlopen(name, RTLD_LAZY | RTLD_LOCAL); }
static void *air_llvm_dlsym(AirLlvmDlHandle h, const char *sym) { return h ? dlsym(h, sym) : NULL; }
#endif

// Opaque LLVM-C handles (stable ABI across LLVM 16..20, zero build-time LLVM headers).
typedef void *LLVMContextRef;
typedef void *LLVMModuleRef;
typedef void *LLVMMemoryBufferRef;
typedef void *LLVMValueRef;
typedef void *LLVMTypeRef;
typedef void *LLVMBasicBlockRef;

enum {
    LLVM_TK_VOID = 0,
    LLVM_TK_HALF = 1,
    LLVM_TK_FLOAT = 2,
    LLVM_TK_DOUBLE = 3,
    LLVM_TK_INT = 8,
    LLVM_TK_FUNC = 9,
    LLVM_TK_STRUCT = 10,
    LLVM_TK_ARRAY = 11,
    LLVM_TK_PTR = 12,
    LLVM_TK_VEC = 13,
    LLVM_TK_META = 14,
    LLVM_TK_BFLOAT = 18,
};

enum {
    LLVM_OP_RET = 1,
    LLVM_OP_BR = 2,
    LLVM_OP_SWITCH = 3,
    LLVM_OP_ADD = 8,
    LLVM_OP_FADD = 9,
    LLVM_OP_SUB = 10,
    LLVM_OP_FSUB = 11,
    LLVM_OP_MUL = 12,
    LLVM_OP_FMUL = 13,
    LLVM_OP_UDIV = 14,
    LLVM_OP_SDIV = 15,
    LLVM_OP_FDIV = 16,
    LLVM_OP_UREM = 17,
    LLVM_OP_SREM = 18,
    LLVM_OP_FREM = 19,
    LLVM_OP_SHL = 20,
    LLVM_OP_LSHR = 21,
    LLVM_OP_ASHR = 22,
    LLVM_OP_AND = 23,
    LLVM_OP_OR = 24,
    LLVM_OP_XOR = 25,
    LLVM_OP_ALLOCA = 26,
    LLVM_OP_LOAD = 27,
    LLVM_OP_STORE = 28,
    LLVM_OP_GEP = 29,
    LLVM_OP_TRUNC = 30,
    LLVM_OP_ZEXT = 31,
    LLVM_OP_SEXT = 32,
    LLVM_OP_FPTOUI = 33,
    LLVM_OP_FPTOSI = 34,
    LLVM_OP_UITOFP = 35,
    LLVM_OP_SITOFP = 36,
    LLVM_OP_FPTRUNC = 37,
    LLVM_OP_FPEXT = 38,
    LLVM_OP_PTRTOINT = 39,
    LLVM_OP_INTTOPTR = 40,
    LLVM_OP_BITCAST = 41,
    LLVM_OP_ICMP = 42,
    LLVM_OP_FCMP = 43,
    LLVM_OP_PHI = 44,
    LLVM_OP_CALL = 45,
    LLVM_OP_SELECT = 46,
    LLVM_OP_EXTRACTELT = 50,
    LLVM_OP_INSERTELT = 51,
    LLVM_OP_SHUFFLEVEC = 52,
    LLVM_OP_EXTRACTVAL = 53,
    LLVM_OP_INSERTVAL = 54,
    LLVM_OP_FNEG = 66,
};

typedef struct {
    int probed;
    int ready;
    AirLlvmDlHandle handle;
    LLVMContextRef (*ctx_create)(void);
    void (*ctx_dispose)(LLVMContextRef);
    LLVMMemoryBufferRef (*mb_create)(const char *, size_t, const char *, int);
    void (*mb_dispose)(LLVMMemoryBufferRef);
    int (*parse_bc2)(LLVMContextRef, LLVMMemoryBufferRef, LLVMModuleRef *);
    void (*mod_dispose)(LLVMModuleRef);

    LLVMValueRef (*first_fn)(LLVMModuleRef);
    LLVMValueRef (*next_fn)(LLVMValueRef);
    LLVMValueRef (*first_global)(LLVMModuleRef);
    LLVMValueRef (*next_global)(LLVMValueRef);
    int (*is_decl)(LLVMValueRef);
    const char *(*val_name2)(LLVMValueRef, size_t *);
    unsigned (*count_params)(LLVMValueRef);
    LLVMValueRef (*get_param)(LLVMValueRef, unsigned);
    LLVMBasicBlockRef (*first_bb)(LLVMValueRef);
    LLVMBasicBlockRef (*next_bb)(LLVMBasicBlockRef);
    LLVMValueRef (*first_inst)(LLVMBasicBlockRef);
    LLVMValueRef (*next_inst)(LLVMValueRef);
    unsigned (*inst_opcode)(LLVMValueRef);
    int (*num_operands)(LLVMValueRef);
    LLVMValueRef (*get_operand)(LLVMValueRef, unsigned);
    LLVMValueRef (*get_called_val)(LLVMValueRef);
    unsigned (*get_num_arg_ops)(LLVMValueRef);
    unsigned (*get_icmp_pred)(LLVMValueRef);
    unsigned (*get_fcmp_pred)(LLVMValueRef);
    const unsigned *(*get_indices)(LLVMValueRef);
    unsigned (*get_num_indices)(LLVMValueRef);
    unsigned (*count_incoming)(LLVMValueRef);
    LLVMValueRef (*get_incoming_val)(LLVMValueRef, unsigned);
    LLVMBasicBlockRef (*get_incoming_bb)(LLVMValueRef, unsigned);
    unsigned (*get_num_succ)(LLVMValueRef);
    LLVMBasicBlockRef (*get_succ)(LLVMValueRef, unsigned);

    LLVMTypeRef (*type_of)(LLVMValueRef);
    unsigned (*type_kind)(LLVMTypeRef);
    unsigned (*int_width)(LLVMTypeRef);
    unsigned (*vec_size)(LLVMTypeRef);
    LLVMTypeRef (*elem_type)(LLVMTypeRef);
    unsigned (*ptr_addrspace)(LLVMTypeRef);
    const char *(*struct_name)(LLVMTypeRef);
    LLVMTypeRef (*gep_src_elem_ty)(LLVMValueRef);
    unsigned (*count_struct_elems)(LLVMTypeRef);
    LLVMTypeRef (*struct_elem_at)(LLVMTypeRef, unsigned);
    int (*is_packed_struct)(LLVMTypeRef);
    unsigned (*array_len)(LLVMTypeRef);
    LLVMValueRef (*is_const_int)(LLVMValueRef);

    int (*is_const)(LLVMValueRef);
    int (*is_null)(LLVMValueRef);
    int (*is_undef)(LLVMValueRef);
    uint64_t (*const_int_zext)(LLVMValueRef);
    double (*const_real_dbl)(LLVMValueRef, int *);

    unsigned (*named_md_num)(LLVMModuleRef, const char *);
    void (*named_md_ops)(LLVMModuleRef, const char *, LLVMValueRef *);
    unsigned (*md_node_num)(LLVMValueRef);
    void (*md_node_ops)(LLVMValueRef, LLVMValueRef *);
    const char *(*md_string)(LLVMValueRef, unsigned *);

    void *(*create_pb_opts)(void);
    void (*dispose_pb_opts)(void *);
    void *(*run_passes)(LLVMModuleRef, const char *, void *, void *);
    char *(*get_err_msg)(void *);
    void (*dispose_err_msg)(char *);
    unsigned (*get_enum_attr_kind)(const char *, size_t);
    void *(*create_enum_attr)(LLVMContextRef, unsigned, uint64_t);
    void (*add_attr_at_idx)(LLVMValueRef, unsigned, void *);
    void (*remove_enum_attr_at_idx)(LLVMValueRef, unsigned, unsigned);
    LLVMTypeRef (*int1_ty_in_ctx)(LLVMContextRef);
    LLVMValueRef (*const_int)(LLVMTypeRef, unsigned long long, int);
    LLVMValueRef (*const_real)(LLVMTypeRef, double);
    LLVMValueRef (*const_null)(LLVMTypeRef);
    void (*replace_all_uses)(LLVMValueRef, LLVMValueRef);
    void (*erase_inst)(LLVMValueRef);
    unsigned (*get_num_mask_elems)(LLVMValueRef);
    int (*get_mask_val)(LLVMValueRef, unsigned);
    LLVMValueRef (*get_agg_elem)(LLVMValueRef, unsigned);
    const char *(*get_section)(LLVMValueRef);
    LLVMValueRef (*const_vec)(LLVMValueRef *, unsigned);
    void *(*builder_create)(LLVMContextRef);
    void (*builder_dispose)(void *);
    void (*pos_builder_before)(void *, LLVMValueRef);
    LLVMTypeRef (*global_val_ty)(LLVMValueRef);
    LLVMValueRef (*build_call2)(void *, LLVMTypeRef, LLVMValueRef, LLVMValueRef *, unsigned, const char *);
    void (*set_global_const)(LLVMValueRef, int);
} AirLlvmApi;

static AirLlvmApi g_llvm;
static _Atomic int g_llvm_lock = 0;

static int air_llvm_load(void) {
    if (atomic_load_explicit(&g_llvm_lock, memory_order_acquire) == 2) return g_llvm.ready;
    int expected = 0;
    while (!atomic_compare_exchange_weak_explicit(&g_llvm_lock, &expected, 1,
                                                  memory_order_acq_rel, memory_order_acquire)) {
        if (expected == 2) return g_llvm.ready;
        expected = 0;
    }
    if (g_llvm.probed) {
        atomic_store_explicit(&g_llvm_lock, 2, memory_order_release);
        return g_llvm.ready;
    }
    g_llvm.probed = 1;

    static const char *const kNames[] = {
#ifdef _WIN32
        "LLVM-C.dll",
#elif defined(__APPLE__)
        "/opt/homebrew/opt/llvm/lib/libLLVM.dylib",
        "/usr/local/opt/llvm/lib/libLLVM.dylib",
        "libLLVM.dylib",
#else
        "libLLVM.so.20",
        "libLLVM-20.so",
        "libLLVM.so.19.1",
        "/usr/lib/libLLVM.so.19.1",
        "libLLVM-19.so",
        "/usr/lib/libLLVM-19.so",
        "libLLVM.so.18.1",
        "libLLVM-18.so",
        "libLLVM.so.17",
        "libLLVM-17.so",
        "/lib64/libLLVM-17.so",
        "libLLVM-16.so",
        "libLLVM.so",
#endif
    };
    AirLlvmDlHandle h = NULL;
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) {
        h = air_llvm_dlopen(kNames[i]);
        if (h) break;
    }
    if (!h) {
        atomic_store_explicit(&g_llvm_lock, 2, memory_order_release);
        return 0;
    }

    g_llvm.handle = h;
#define LOAD_SYM(field, sym) \
    do { g_llvm.field = air_llvm_dlsym(h, sym); if (!g_llvm.field) { atomic_store_explicit(&g_llvm_lock, 2, memory_order_release); return 0; } } while (0)
    LOAD_SYM(ctx_create, "LLVMContextCreate");
    LOAD_SYM(ctx_dispose, "LLVMContextDispose");
    LOAD_SYM(mb_create, "LLVMCreateMemoryBufferWithMemoryRange");
    LOAD_SYM(mb_dispose, "LLVMDisposeMemoryBuffer");
    LOAD_SYM(parse_bc2, "LLVMParseBitcodeInContext2");
    LOAD_SYM(mod_dispose, "LLVMDisposeModule");
    LOAD_SYM(first_fn, "LLVMGetFirstFunction");
    LOAD_SYM(next_fn, "LLVMGetNextFunction");
    LOAD_SYM(first_global, "LLVMGetFirstGlobal");
    LOAD_SYM(next_global, "LLVMGetNextGlobal");
    LOAD_SYM(is_decl, "LLVMIsDeclaration");
    LOAD_SYM(val_name2, "LLVMGetValueName2");
    LOAD_SYM(count_params, "LLVMCountParams");
    LOAD_SYM(get_param, "LLVMGetParam");
    LOAD_SYM(first_bb, "LLVMGetFirstBasicBlock");
    LOAD_SYM(next_bb, "LLVMGetNextBasicBlock");
    LOAD_SYM(first_inst, "LLVMGetFirstInstruction");
    LOAD_SYM(next_inst, "LLVMGetNextInstruction");
    LOAD_SYM(inst_opcode, "LLVMGetInstructionOpcode");
    LOAD_SYM(num_operands, "LLVMGetNumOperands");
    LOAD_SYM(get_operand, "LLVMGetOperand");
    LOAD_SYM(get_called_val, "LLVMGetCalledValue");
    LOAD_SYM(get_num_arg_ops, "LLVMGetNumArgOperands");
    LOAD_SYM(get_icmp_pred, "LLVMGetICmpPredicate");
    LOAD_SYM(get_fcmp_pred, "LLVMGetFCmpPredicate");
    LOAD_SYM(get_indices, "LLVMGetIndices");
    LOAD_SYM(get_num_indices, "LLVMGetNumIndices");
    LOAD_SYM(count_incoming, "LLVMCountIncoming");
    LOAD_SYM(get_incoming_val, "LLVMGetIncomingValue");
    LOAD_SYM(get_incoming_bb, "LLVMGetIncomingBlock");
    LOAD_SYM(get_num_succ, "LLVMGetNumSuccessors");
    LOAD_SYM(get_succ, "LLVMGetSuccessor");
    LOAD_SYM(type_of, "LLVMTypeOf");
    LOAD_SYM(type_kind, "LLVMGetTypeKind");
    LOAD_SYM(int_width, "LLVMGetIntTypeWidth");
    LOAD_SYM(vec_size, "LLVMGetVectorSize");
    LOAD_SYM(elem_type, "LLVMGetElementType");
    LOAD_SYM(ptr_addrspace, "LLVMGetPointerAddressSpace");
    LOAD_SYM(struct_name, "LLVMGetStructName");
    LOAD_SYM(gep_src_elem_ty, "LLVMGetGEPSourceElementType");
    LOAD_SYM(count_struct_elems, "LLVMCountStructElementTypes");
    LOAD_SYM(struct_elem_at, "LLVMStructGetTypeAtIndex");
    LOAD_SYM(is_packed_struct, "LLVMIsPackedStruct");
    LOAD_SYM(array_len, "LLVMGetArrayLength");
    LOAD_SYM(is_const_int, "LLVMIsAConstantInt");
    LOAD_SYM(is_const, "LLVMIsConstant");
    LOAD_SYM(is_null, "LLVMIsNull");
    LOAD_SYM(is_undef, "LLVMIsUndef");
    LOAD_SYM(const_int_zext, "LLVMConstIntGetZExtValue");
    LOAD_SYM(const_real_dbl, "LLVMConstRealGetDouble");
    LOAD_SYM(named_md_num, "LLVMGetNamedMetadataNumOperands");
    LOAD_SYM(named_md_ops, "LLVMGetNamedMetadataOperands");
    LOAD_SYM(md_node_num, "LLVMGetMDNodeNumOperands");
    LOAD_SYM(md_node_ops, "LLVMGetMDNodeOperands");
    LOAD_SYM(md_string, "LLVMGetMDString");
    // Optional LLVM New Pass Manager C API (for inlining internal helpers + sroa + mem2reg)
    g_llvm.create_pb_opts = air_llvm_dlsym(h, "LLVMCreatePassBuilderOptions");
    g_llvm.dispose_pb_opts = air_llvm_dlsym(h, "LLVMDisposePassBuilderOptions");
    g_llvm.run_passes = air_llvm_dlsym(h, "LLVMRunPasses");
    g_llvm.get_err_msg = air_llvm_dlsym(h, "LLVMGetErrorMessage");
    g_llvm.dispose_err_msg = air_llvm_dlsym(h, "LLVMDisposeErrorMessage");
    g_llvm.get_enum_attr_kind = air_llvm_dlsym(h, "LLVMGetEnumAttributeKindForName");
    g_llvm.create_enum_attr = air_llvm_dlsym(h, "LLVMCreateEnumAttribute");
    g_llvm.add_attr_at_idx = air_llvm_dlsym(h, "LLVMAddAttributeAtIndex");
    g_llvm.remove_enum_attr_at_idx = air_llvm_dlsym(h, "LLVMRemoveEnumAttributeAtIndex");
    g_llvm.int1_ty_in_ctx = air_llvm_dlsym(h, "LLVMInt1TypeInContext");
    g_llvm.const_int = air_llvm_dlsym(h, "LLVMConstInt");
    g_llvm.const_real = air_llvm_dlsym(h, "LLVMConstReal");
    g_llvm.const_null = air_llvm_dlsym(h, "LLVMConstNull");
    g_llvm.replace_all_uses = air_llvm_dlsym(h, "LLVMReplaceAllUsesWith");
    g_llvm.erase_inst = air_llvm_dlsym(h, "LLVMInstructionEraseFromParent");
    g_llvm.get_num_mask_elems = air_llvm_dlsym(h, "LLVMGetNumMaskElements");
    g_llvm.get_mask_val = air_llvm_dlsym(h, "LLVMGetMaskValue");
    g_llvm.get_agg_elem = air_llvm_dlsym(h, "LLVMGetAggregateElement");
    g_llvm.get_section = air_llvm_dlsym(h, "LLVMGetSection");
    g_llvm.const_vec = air_llvm_dlsym(h, "LLVMConstVector");
    g_llvm.builder_create = air_llvm_dlsym(h, "LLVMCreateBuilderInContext");
    g_llvm.builder_dispose = air_llvm_dlsym(h, "LLVMDisposeBuilder");
    g_llvm.pos_builder_before = air_llvm_dlsym(h, "LLVMPositionBuilderBefore");
    g_llvm.global_val_ty = air_llvm_dlsym(h, "LLVMGlobalGetValueType");
    g_llvm.build_call2 = air_llvm_dlsym(h, "LLVMBuildCall2");
    g_llvm.set_global_const = air_llvm_dlsym(h, "LLVMSetGlobalConstant");
#undef LOAD_SYM

    g_llvm.ready = 1;
    atomic_store_explicit(&g_llvm_lock, 2, memory_order_release);
    return 1;
}

int air_llvm_available(void) {
    return air_llvm_load();
}

static char *air_llvm_strdup(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

typedef struct {
    LLVMValueRef key;
    uint32_t ssa_id;
} ValMapEntry;

typedef struct {
    AirBcModule *mod;
    size_t type_cap;
    size_t func_cap;
    size_t const_cap;
    size_t inst_cap;
    ValMapEntry *vmap;
    size_t vmap_cnt;
    size_t vmap_cap;
    LLVMValueRef *fn_refs;
    size_t fn_ref_cap;
    LLVMBasicBlockRef *bbs;
    uint32_t bb_cnt;
    uint32_t bb_cap;
} LlvmLowerCtx;

static uint32_t lower_add_type(LlvmLowerCtx *lc, LLVMTypeRef ty) {
    if (!ty) return 0;
    AirBcModule *m = lc->mod;
    unsigned tk = g_llvm.type_kind(ty);
    // A vector's element comes first: adding it may move m->types.
    uint32_t elem_idx = tk == LLVM_TK_VEC ? lower_add_type(lc, g_llvm.elem_type(ty)) : 0;
    if (m->type_count == lc->type_cap) {
        size_t ncap = lc->type_cap ? lc->type_cap * 2 : 64;
        AirType *nt = realloc(m->types, ncap * sizeof(*nt));
        if (!nt) return 0;
        m->types = nt;
        lc->type_cap = ncap;
    }
    uint32_t idx = (uint32_t)m->type_count++;
    AirType *at = &m->types[idx];
    memset(at, 0, sizeof(*at));
    switch (tk) {
    case LLVM_TK_VOID: at->kind = AIR_TY_VOID; break;
    case LLVM_TK_HALF:
    case LLVM_TK_BFLOAT: at->kind = AIR_TY_HALF; break;
    case LLVM_TK_FLOAT: at->kind = AIR_TY_FLOAT; break;
    case LLVM_TK_DOUBLE: at->kind = AIR_TY_DOUBLE; break;
    case LLVM_TK_INT:
        at->kind = AIR_TY_INT;
        at->bits = g_llvm.int_width(ty);
        break;
    case LLVM_TK_PTR:
        at->kind = AIR_TY_PTR;
        at->bits = g_llvm.ptr_addrspace(ty);
        break;
    case LLVM_TK_VEC:
        at->kind = AIR_TY_VEC;
        at->count = g_llvm.vec_size(ty);
        at->elem_type = elem_idx;
        break;
    case LLVM_TK_ARRAY:
        at->kind = AIR_TY_ARRAY;
        break;
    case LLVM_TK_STRUCT: {
        at->kind = AIR_TY_STRUCT;
        const char *sn = g_llvm.struct_name(ty);
        if (sn && sn[0]) at->name = air_llvm_strdup(sn, strlen(sn));
        break;
    }
    case LLVM_TK_FUNC: at->kind = AIR_TY_FUNC; break;
    case LLVM_TK_META: at->kind = AIR_TY_METADATA; break;
    default: at->kind = AIR_TY_OPAQUE; break;
    }
    return idx;
}

static void lower_put_val(LlvmLowerCtx *lc, LLVMValueRef v, uint32_t ssa_id) {
    if (!v) return;
    if (lc->vmap_cnt == lc->vmap_cap) {
        size_t ncap = lc->vmap_cap ? lc->vmap_cap * 2 : 256;
        ValMapEntry *nm = realloc(lc->vmap, ncap * sizeof(*nm));
        if (!nm) return;
        lc->vmap = nm;
        lc->vmap_cap = ncap;
    }
    lc->vmap[lc->vmap_cnt++] = (ValMapEntry){v, ssa_id};
}

static uint32_t lower_find_val(const LlvmLowerCtx *lc, LLVMValueRef v) {
    if (!v) return UINT32_MAX;
    for (size_t i = 0; i < lc->vmap_cnt; ++i) {
        if (lc->vmap[i].key == v) return lc->vmap[i].ssa_id;
    }
    return UINT32_MAX;
}

static uint32_t lower_find_bb(const LlvmLowerCtx *lc, LLVMBasicBlockRef bb) {
    for (uint32_t i = 0; i < lc->bb_cnt; ++i) {
        if (lc->bbs[i] == bb) return i;
    }
    return 0;
}

static uint32_t lower_find_fn(const LlvmLowerCtx *lc, LLVMValueRef fn) {
    for (size_t i = 0; i < lc->mod->func_count; ++i) {
        if (lc->fn_refs[i] == fn) return (uint32_t)i;
    }
    return UINT32_MAX;
}

static uint32_t lower_intern_const(LlvmLowerCtx *lc, LLVMValueRef v) {
    uint32_t existing = lower_find_val(lc, v);
    if (existing != UINT32_MAX) return existing;
    if (!v || !g_llvm.is_const(v)) return UINT32_MAX;
    AirBcModule *m = lc->mod;
    if (m->const_count == lc->const_cap) {
        size_t ncap = lc->const_cap ? lc->const_cap * 2 : 128;
        AirConst *nc = realloc(m->consts, ncap * sizeof(*nc));
        if (!nc) return UINT32_MAX;
        m->consts = nc;
        lc->const_cap = ncap;
    }
    uint32_t cidx = (uint32_t)m->const_count++;
    AirConst *c = &m->consts[cidx];
    memset(c, 0, sizeof(*c));
    LLVMTypeRef ty = g_llvm.type_of(v);
    c->type_idx = lower_add_type(lc, ty);
    unsigned tk = ty ? g_llvm.type_kind(ty) : LLVM_TK_VOID;
    if (g_llvm.is_undef(v)) {
        c->is_undef = 1;
    } else if (g_llvm.is_null(v)) {
        c->is_null = 1;
    } else if (tk == LLVM_TK_FLOAT || tk == LLVM_TK_HALF || tk == LLVM_TK_DOUBLE || tk == LLVM_TK_BFLOAT) {
        int loses = 0;
        double dv = g_llvm.const_real_dbl(v, &loses);
        float fv = (float)dv;
        uint32_t fbits = 0;
        memcpy(&fbits, &fv, sizeof(fbits));
        c->is_float = 1;
        c->bits = fbits;
    } else if (tk == LLVM_TK_INT) {
        c->bits = g_llvm.const_int_zext(v);
    } else if (tk == LLVM_TK_VEC && g_llvm.get_agg_elem) {
        unsigned vn = g_llvm.vec_size(ty);
        LLVMTypeRef et = g_llvm.elem_type(ty);
        unsigned etk = et ? g_llvm.type_kind(et) : LLVM_TK_VOID;
        if (vn >= 2u && vn <= 4u &&
            (etk == LLVM_TK_FLOAT || etk == LLVM_TK_HALF || etk == LLVM_TK_DOUBLE || etk == LLVM_TK_BFLOAT)) {
            c->is_float = 1;
            c->vec_len = (uint8_t)vn;
            for (unsigned k = 0; k < vn; ++k) {
                LLVMValueRef ev = g_llvm.get_agg_elem(v, k);
                float fv = 0.0f;
                if (ev && !g_llvm.is_undef(ev) && !g_llvm.is_null(ev)) {
                    int loses = 0;
                    fv = (float)g_llvm.const_real_dbl(ev, &loses);
                }
                memcpy(&c->vec_bits[k], &fv, sizeof(fv));
            }
            c->bits = c->vec_bits[0];
        } else {
            c->is_null = 1;
        }
    } else {
        c->is_null = 1;
    }
    // Constants live at [global_val_base .. global_val_base + const_count - 1].
    uint32_t sid = m->global_val_base + cidx;
    lower_put_val(lc, v, sid);
    return sid;
}

static uint32_t lower_resolve_op(LlvmLowerCtx *lc, LLVMValueRef v) {
    uint32_t id = lower_find_val(lc, v);
    if (id != UINT32_MAX) return id;
    if (v && g_llvm.is_const(v)) {
        id = lower_intern_const(lc, v);
        if (id != UINT32_MAX) return id;
    }
    return 0;
}

static void lower_parse_air_md_node(AirBcModule *m, LLVMValueRef node, int is_output, int is_frag, uint32_t out_idx) {
    if (!node || m->binding_count >= 64) return;
    unsigned n = g_llvm.md_node_num(node);
    if (n == 0 || n > 64) return;
    LLVMValueRef ops[64];
    g_llvm.md_node_ops(node, ops);

    int has_kind = 0;
    AirBindingDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.arg_index = is_output ? out_idx : UINT32_MAX;

    if (!is_output && ops[0] && g_llvm.is_const(ops[0])) {
        LLVMTypeRef t0 = g_llvm.type_of(ops[0]);
        if (t0 && g_llvm.type_kind(t0) == LLVM_TK_INT) {
            desc.arg_index = (uint32_t)g_llvm.const_int_zext(ops[0]);
        }
    }

    for (unsigned i = 0; i < n; ++i) {
        if (!ops[i]) continue;
        unsigned slen = 0;
        const char *s = g_llvm.md_string(ops[i], &slen);
        if (!s || slen == 0) continue;
        uint32_t next_u = 0;
        int has_next_u = 0;
        if (i + 1 < n && ops[i + 1] && g_llvm.is_const(ops[i + 1])) {
            LLVMTypeRef tn = g_llvm.type_of(ops[i + 1]);
            if (tn && g_llvm.type_kind(tn) == LLVM_TK_INT) {
                next_u = (uint32_t)g_llvm.const_int_zext(ops[i + 1]);
                has_next_u = 1;
            }
        }
        if (slen == 10 && memcmp(s, "air.buffer", 10) == 0) {
            desc.kind = AIR_BIND_BUFFER; has_kind = 1;
        } else if (slen == 11 && memcmp(s, "air.texture", 11) == 0) {
            desc.kind = AIR_BIND_TEXTURE_2D; has_kind = 1;
        } else if (slen == 11 && memcmp(s, "air.sampler", 11) == 0) {
            desc.kind = AIR_BIND_SAMPLER; has_kind = 1;
        } else if (slen == 16 && memcmp(s, "air.vertex_input", 16) == 0) {
            desc.kind = AIR_BIND_VERTEX_INPUT; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.vertex_output", 17) == 0) {
            desc.kind = AIR_BIND_VERTEX_OUTPUT; has_kind = 1;
        } else if (slen == 18 && memcmp(s, "air.fragment_input", 18) == 0) {
            desc.kind = AIR_BIND_FRAGMENT_INPUT; has_kind = 1;
        } else if (slen == 12 && memcmp(s, "air.position", 12) == 0) {
            desc.kind = AIR_BIND_POSITION_OUT; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.render_target", 17) == 0) {
            desc.kind = is_output ? AIR_BIND_COLOR_OUT : AIR_BIND_COLOR_IN;
            has_kind = 1;
            if (has_next_u) desc.location_index = next_u;
        } else if (slen == 13 && memcmp(s, "air.vertex_id", 13) == 0) {
            desc.kind = AIR_BIND_VERTEX_ID; has_kind = 1;
        } else if (slen == 15 && memcmp(s, "air.instance_id", 15) == 0) {
            desc.kind = AIR_BIND_INSTANCE_ID; has_kind = 1;
        } else if (slen == 27 && memcmp(s, "air.thread_position_in_grid", 27) == 0) {
            desc.kind = AIR_BIND_GLOBAL_INVOCATION_ID; has_kind = 1;
        } else if (slen == 16 && memcmp(s, "air.front_facing", 16) == 0) {
            desc.kind = AIR_BIND_FRONT_FACING; has_kind = 1;
        } else if (slen == 18 && memcmp(s, "air.location_index", 18) == 0 && has_next_u) {
            desc.location_index = next_u;
        } else if (slen == 15 && memcmp(s, "air.buffer_size", 15) == 0 && has_next_u) {
            desc.buffer_size = next_u;
        } else if (slen == 12 && memcmp(s, "air.arg_name", 12) == 0 && i + 1 < n && ops[i + 1]) {
            unsigned nlen = 0;
            const char *an = g_llvm.md_string(ops[i + 1], &nlen);
            if (an && nlen > 0) {
                size_t cp = nlen < sizeof(desc.name) - 1 ? nlen : sizeof(desc.name) - 1;
                memcpy(desc.name, an, cp);
                desc.name[cp] = '\0';
            }
        } else if (slen == 9 && memcmp(s, "air.write", 9) == 0 && desc.kind == AIR_BIND_TEXTURE_2D) {
            desc.kind = AIR_BIND_STORAGE_IMAGE_2D;
        }
    }
    if (!has_kind && is_output && is_frag) {
        desc.kind = AIR_BIND_COLOR_OUT;
        has_kind = 1;
    }
    if (has_kind) m->bindings[m->binding_count++] = desc;
}

static void lower_parse_named_md(AirBcModule *m, LLVMModuleRef lmod, const char *md_name, int is_frag) {
    unsigned n = g_llvm.named_md_num(lmod, md_name);
    if (n == 0 || n > 16) return;
    LLVMValueRef entries[16];
    g_llvm.named_md_ops(lmod, md_name, entries);
    for (unsigned i = 0; i < n; ++i) {
        if (!entries[i]) continue;
        unsigned en = g_llvm.md_node_num(entries[i]);
        if (en < 2 || en > 16) continue;
        LLVMValueRef eops[16];
        g_llvm.md_node_ops(entries[i], eops);
        if (en >= 2 && eops[1]) {
            unsigned on = g_llvm.md_node_num(eops[1]);
            if (on > 0 && on <= 64) {
                LLVMValueRef outs[64];
                g_llvm.md_node_ops(eops[1], outs);
                for (unsigned j = 0; j < on; ++j) lower_parse_air_md_node(m, outs[j], 1, is_frag, j);
            }
        }
        if (en >= 3 && eops[2]) {
            unsigned in = g_llvm.md_node_num(eops[2]);
            if (in > 0 && in <= 64) {
                LLVMValueRef ins[64];
                g_llvm.md_node_ops(eops[2], ins);
                for (unsigned j = 0; j < in; ++j) lower_parse_air_md_node(m, ins[j], 0, is_frag, UINT32_MAX);
            }
        }
    }
}

static AirInst *lower_add_inst(LlvmLowerCtx *lc, AirOpcode op, uint32_t subop, uint32_t bb_idx) {
    AirBcModule *m = lc->mod;
    if (m->inst_count == lc->inst_cap) {
        size_t ncap = lc->inst_cap ? lc->inst_cap * 2 : 128;
        AirInst *ni = realloc(m->insts, ncap * sizeof(*ni));
        if (!ni) return NULL;
        m->insts = ni;
        lc->inst_cap = ncap;
    }
    AirInst *ins = &m->insts[m->inst_count++];
    memset(ins, 0, sizeof(*ins));
    ins->op = op;
    ins->subop = subop;
    ins->bb_idx = bb_idx;
    ins->ssa_id = UINT32_MAX;
    ins->callee_func_idx = UINT32_MAX;
    return ins;
}

static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    if (a <= 1u) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static void llvm_type_size_align(LLVMTypeRef ty, uint32_t *out_sz, uint32_t *out_align, int depth) {
    if (!ty || depth > 16) { *out_sz = 4u; *out_align = 4u; return; }
    unsigned tk = g_llvm.type_kind(ty);
    switch (tk) {
    case LLVM_TK_HALF: case LLVM_TK_BFLOAT:
        *out_sz = 2u; *out_align = 2u; return;
    case LLVM_TK_FLOAT:
        *out_sz = 4u; *out_align = 4u; return;
    case LLVM_TK_DOUBLE:
        *out_sz = 8u; *out_align = 8u; return;
    case LLVM_TK_INT: {
        unsigned w = g_llvm.int_width(ty);
        uint32_t b = (w <= 8u) ? 1u : (w <= 16u) ? 2u : (w <= 32u) ? 4u : 8u;
        *out_sz = b; *out_align = b; return;
    }
    case LLVM_TK_PTR:
        *out_sz = 8u; *out_align = 8u; return;
    case LLVM_TK_VEC: {
        uint32_t esz = 4u, eal = 4u;
        llvm_type_size_align(g_llvm.elem_type(ty), &esz, &eal, depth + 1);
        unsigned n = g_llvm.vec_size(ty);
        if (n == 3u) { *out_sz = esz * 4u; *out_align = esz * 4u; }
        else { uint32_t s = esz * (n ? n : 1u); *out_sz = s; *out_align = s; }
        return;
    }
    case LLVM_TK_ARRAY: {
        uint32_t esz = 4u, eal = 4u;
        llvm_type_size_align(g_llvm.elem_type(ty), &esz, &eal, depth + 1);
        uint32_t stride = align_up_u32(esz, eal);
        unsigned n = g_llvm.array_len(ty);
        *out_sz = stride * n; *out_align = eal; return;
    }
    case LLVM_TK_STRUCT: {
        unsigned nf = g_llvm.count_struct_elems(ty);
        int packed = g_llvm.is_packed_struct(ty);
        uint32_t off = 0u, max_al = 1u;
        for (unsigned i = 0; i < nf && i < 256u; ++i) {
            uint32_t fsz = 4u, fal = 4u;
            llvm_type_size_align(g_llvm.struct_elem_at(ty, i), &fsz, &fal, depth + 1);
            if (!packed) {
                off = align_up_u32(off, fal);
                if (fal > max_al) max_al = fal;
            }
            off += fsz;
        }
        if (!packed) off = align_up_u32(off, max_al);
        *out_sz = off; *out_align = packed ? 1u : max_al; return;
    }
    default:
        *out_sz = 4u; *out_align = 4u; return;
    }
}

static uint32_t llvm_struct_field_offset(LLVMTypeRef st, unsigned field_idx) {
    unsigned nf = g_llvm.count_struct_elems(st);
    int packed = g_llvm.is_packed_struct(st);
    uint32_t off = 0u;
    for (unsigned i = 0; i < field_idx && i < nf && i < 256u; ++i) {
        uint32_t fsz = 4u, fal = 4u;
        llvm_type_size_align(g_llvm.struct_elem_at(st, i), &fsz, &fal, 0);
        if (!packed) off = align_up_u32(off, fal);
        off += fsz;
    }
    if (!packed && field_idx < nf) {
        uint32_t fsz = 4u, fal = 4u;
        llvm_type_size_align(g_llvm.struct_elem_at(st, field_idx), &fsz, &fal, 0);
        off = align_up_u32(off, fal);
    }
    return off;
}

static void lower_compute_gep_layout(AirInst *ai, LLVMValueRef ins) {
    LLVMTypeRef cur_ty = g_llvm.gep_src_elem_ty(ins);
    if (!cur_ty) return;
    int nop = g_llvm.num_operands(ins);
    uint32_t const_bytes = 0u;
    for (int k = 1; k < nop && k < 8; ++k) {
        LLVMValueRef idxv = g_llvm.get_operand(ins, (unsigned)k);
        int is_c = (g_llvm.is_const_int(idxv) != NULL);
        uint32_t cval = is_c ? (uint32_t)g_llvm.const_int_zext(idxv) : 0u;
        if (k == 1) {
            uint32_t sz = 4u, al = 4u;
            llvm_type_size_align(cur_ty, &sz, &al, 0);
            uint32_t stride = align_up_u32(sz, al);
            if (is_c) { const_bytes += cval * stride; ai->gep_strides[0] = 0u; }
            else { ai->gep_strides[0] = stride; }
        } else {
            unsigned tk = g_llvm.type_kind(cur_ty);
            if (tk == LLVM_TK_STRUCT) {
                unsigned nf = g_llvm.count_struct_elems(cur_ty);
                if (cval < nf) {
                    const_bytes += llvm_struct_field_offset(cur_ty, cval);
                    cur_ty = g_llvm.struct_elem_at(cur_ty, cval);
                }
                ai->gep_strides[k - 1] = 0u;
            } else if (tk == LLVM_TK_ARRAY || tk == LLVM_TK_VEC) {
                cur_ty = g_llvm.elem_type(cur_ty);
                uint32_t esz = 4u, eal = 4u;
                llvm_type_size_align(cur_ty, &esz, &eal, 0);
                uint32_t stride = (tk == LLVM_TK_VEC) ? esz : align_up_u32(esz, eal);
                if (is_c) { const_bytes += cval * stride; ai->gep_strides[k - 1] = 0u; }
                else { ai->gep_strides[k - 1] = stride; }
            } else {
                break;
            }
        }
    }
    ai->gep_const_bytes = const_bytes;
    ai->subop = 1u;
}

static int parse_fc_global_info(LLVMValueRef g, uint32_t *out_id, char *out_name, size_t out_cap) {
    if (!g) return 0;
    if (out_name && out_cap) out_name[0] = '\0';
    size_t glen = 0;
    const char *gn = g_llvm.val_name2(g, &glen);
    if (!gn || glen < 14) return 0;
    const char *tag = strstr(gn, "MTL_FC_INIT_");
    if (!tag) return 0;
    *out_id = (uint32_t)strtoul(tag + 12, NULL, 10);
    if (out_name && out_cap > 1) {
        size_t nlen = (size_t)(tag - gn);
        if (nlen > 0 && gn[nlen - 1] == '.') --nlen;
        const char *dot = gn + nlen;
        const char *ns = gn;
        // Demangle simple Itanium C++ prefix: _Z<len><name> or _ZL<len><name>
        if (nlen >= 3 && gn[0] == '_' && gn[1] == 'Z') {
            const char *p = gn + 2;
            if (p < dot && *p == 'L') p++;
            if (p < dot && *p >= '0' && *p <= '9') {
                char *ep = NULL;
                unsigned long ml = strtoul(p, &ep, 10);
                if (ep && ep < dot && ml > 0 && ep + ml <= dot) {
                    ns = ep;
                    nlen = (size_t)ml;
                }
            }
        }
        if (nlen >= out_cap) nlen = out_cap - 1;
        memcpy(out_name, ns, nlen);
        out_name[nlen] = '\0';
    }
    return 1;
}

static int find_fc_match(uint32_t fcid, const char *fcname,
                         const uint32_t *fc_ids, const char *const *fc_names,
                         const uint32_t *fc_vals, uint32_t fc_count, uint32_t *out_val) {
    for (uint32_t k = 0; k < fc_count; ++k) {
        if (fc_names && fc_names[k] && fc_names[k][0]) {
            if (fcname && fcname[0] && strcmp(fc_names[k], fcname) == 0) {
                if (out_val) *out_val = fc_vals[k];
                return 1;
            }
        } else if (fc_ids && fc_ids[k] == fcid) {
            if (out_val) *out_val = fc_vals[k];
            return 1;
        }
    }
    return 0;
}

static LLVMValueRef make_fc_const_val(LLVMTypeRef ty, uint32_t raw_val) {
    if (!ty) return NULL;
    unsigned tk = g_llvm.type_kind(ty);
    if (tk == LLVM_TK_INT) {
        return g_llvm.const_int(ty, (unsigned long long)raw_val, 0);
    }
    if (tk == LLVM_TK_FLOAT || tk == LLVM_TK_HALF || tk == LLVM_TK_DOUBLE) {
        float fv = 0.0f;
        memcpy(&fv, &raw_val, 4);
        return g_llvm.const_real(ty, (double)fv);
    }
    if (tk == LLVM_TK_VEC && g_llvm.const_vec) {
        unsigned vn = g_llvm.vec_size(ty);
        LLVMTypeRef et = g_llvm.elem_type(ty);
        if (vn >= 2u && vn <= 4u && et && g_llvm.type_kind(et) == LLVM_TK_INT) {
            unsigned eb = g_llvm.int_width(et);
            LLVMValueRef elems[4];
            for (unsigned k = 0; k < vn; ++k) {
                // raw_val holds a constant's first 32 bits: 16-bit lanes past the second are not in it.
                uint32_t lane = raw_val;
                if (eb <= 8u) lane = (raw_val >> (k * 8u)) & 0xFFu;
                else if (eb <= 16u) lane = k < 2u ? (raw_val >> (k * 16u)) & 0xFFFFu : 0u;
                elems[k] = g_llvm.const_int(et, (unsigned long long)lane, 0);
            }
            return g_llvm.const_vec(elems, vn);
        }
    }
    return g_llvm.const_null(ty);
}

static void air_llvm_specialize_fcs(LLVMContextRef lctx, LLVMValueRef chosen_fn,
                                    const uint32_t *fc_ids, const char *const *fc_names,
                                    const uint32_t *fc_vals, uint32_t fc_count) {
    if (!chosen_fn || !g_llvm.int1_ty_in_ctx || !g_llvm.const_int || !g_llvm.const_real ||
        !g_llvm.const_null || !g_llvm.replace_all_uses || !g_llvm.erase_inst) {
        return;
    }
    LLVMTypeRef i1_ty = g_llvm.int1_ty_in_ctx(lctx);
    for (LLVMBasicBlockRef bb = g_llvm.first_bb(chosen_fn); bb; bb = g_llvm.next_bb(bb)) {
        LLVMValueRef ins = g_llvm.first_inst(bb);
        while (ins) {
            LLVMValueRef next = g_llvm.next_inst(ins);
            unsigned opc = g_llvm.inst_opcode(ins);
            if (opc == LLVM_OP_LOAD && g_llvm.num_operands(ins) >= 1) {
                LLVMValueRef ptr = g_llvm.get_operand(ins, 0);
                uint32_t fcid = 0;
                char fcname[64];
                if (parse_fc_global_info(ptr, &fcid, fcname, sizeof(fcname))) {
                    uint32_t raw_val = 0u;
                    (void)find_fc_match(fcid, fcname, fc_ids, fc_names, fc_vals, fc_count, &raw_val);
                    LLVMValueRef cv = make_fc_const_val(g_llvm.type_of(ins), raw_val);
                    if (cv) {
                        g_llvm.replace_all_uses(ins, cv);
                        g_llvm.erase_inst(ins);
                    }
                }
            } else if (opc == LLVM_OP_CALL && g_llvm.get_num_arg_ops(ins) >= 1) {
                LLVMValueRef callee = g_llvm.get_called_val(ins);
                size_t clen = 0;
                const char *cn = callee ? g_llvm.val_name2(callee, &clen) : NULL;
                if (cn && strstr(cn, "is_function_constant_defined")) {
                    LLVMValueRef arg0 = g_llvm.get_operand(ins, 0);
                    uint32_t fcid = 0;
                    char fcname[64];
                    int found = 0;
                    if (parse_fc_global_info(arg0, &fcid, fcname, sizeof(fcname))) {
                        found = find_fc_match(fcid, fcname, fc_ids, fc_names, fc_vals, fc_count, NULL);
                    }
                    LLVMValueRef cv = g_llvm.const_int(i1_ty, (unsigned long long)found, 0);
                    if (cv) {
                        g_llvm.replace_all_uses(ins, cv);
                        g_llvm.erase_inst(ins);
                    }
                } else if (cn && strstr(cn, "normalize_function_constant_predicate")) {
                    LLVMValueRef arg0 = g_llvm.get_operand(ins, 0);
                    if (arg0) {
                        g_llvm.replace_all_uses(ins, arg0);
                        g_llvm.erase_inst(ins);
                    }
                }
            }
            ins = next;
        }
    }
}

static int air_llvm_bc_parse_impl(AirBcModule *out, const void *bc_data, size_t bc_size,
                                  const char *preferred_entry, int specialize,
                                  const uint32_t *fc_ids, const char *const *fc_names,
                                  const uint32_t *fc_vals, uint32_t fc_count) {
    if (!out || !bc_data || bc_size < 16) return -1;
    if (!air_llvm_load()) return -2;

    memset(out, 0, sizeof(*out));
    out->entry_func_idx = UINT32_MAX;

    LLVMContextRef lctx = g_llvm.ctx_create();
    if (!lctx) return -3;
    LLVMMemoryBufferRef mb = g_llvm.mb_create((const char *)bc_data, bc_size, "air", 0);
    if (!mb) {
        g_llvm.ctx_dispose(lctx);
        return -4;
    }
    LLVMModuleRef lmod = NULL;
    int prc = g_llvm.parse_bc2(lctx, mb, &lmod);
    g_llvm.mb_dispose(mb);
    if (prc != 0 || !lmod) {
        g_llvm.ctx_dispose(lctx);
        return -5;
    }

    LlvmLowerCtx lc;
    memset(&lc, 0, sizeof(lc));
    lc.mod = out;

    // 1. Collect all functions and pick the true shader entry function (matching preferred_entry or max params).
    LLVMValueRef chosen_fn = NULL;
    uint32_t best_params = 0;
    for (LLVMValueRef fn = g_llvm.first_fn(lmod); fn; fn = g_llvm.next_fn(fn)) {
        if (out->func_count == lc.func_cap) {
            size_t ncap = lc.func_cap ? lc.func_cap * 2 : 64;
            AirBcFuncDecl *nf = realloc(out->funcs, ncap * sizeof(*nf));
            if (nf) out->funcs = nf; // the old block is gone, whatever the next one does
            LLVMValueRef *nr = realloc(lc.fn_refs, ncap * sizeof(*nr));
            if (nr) lc.fn_refs = nr;
            if (!nf || !nr) break;
            memset(nr + lc.func_cap, 0, (ncap - lc.func_cap) * sizeof(*nr));
            lc.func_cap = ncap;
            lc.fn_ref_cap = ncap;
        }
        assert(lc.fn_refs && out->func_count < lc.func_cap);
        size_t nlen = 0;
        const char *fname = g_llvm.val_name2(fn, &nlen);
        int decl = g_llvm.is_decl(fn) ? 1 : 0;
        uint32_t fidx = (uint32_t)out->func_count++;
        out->funcs[fidx].name = (fname && nlen) ? air_llvm_strdup(fname, nlen) : NULL;
        out->funcs[fidx].func_type_idx = 0;
        out->funcs[fidx].is_proto = (uint8_t)decl;
        lc.fn_refs[fidx] = fn;
        if (decl && out->funcs[fidx].name) {
            if (strncmp(out->funcs[fidx].name, "air.", 4) == 0) out->air_intrinsic_count++;
            else if (strncmp(out->funcs[fidx].name, "llvm.", 5) == 0) out->llvm_intrinsic_count++;
        }
        if (!decl) {
            unsigned np = g_llvm.count_params(fn);
            int name_match = (preferred_entry && out->funcs[fidx].name &&
                              strcmp(out->funcs[fidx].name, preferred_entry) == 0);
            if (name_match || !chosen_fn || np > best_params) {
                chosen_fn = fn;
                best_params = np;
                out->entry_func_idx = fidx;
                if (name_match) best_params = UINT32_MAX;
            }
        }
    }

    // 1.5. Universal LLVM pass pipeline:
    // - When concrete Metal [[function_constant(id)]] values are known (specialize != 0), fold all
    //   .MTL_FC_INIT_<id> loads & air.is_function_constant_defined calls first, run sccp+simplifycfg+adce
    //   to prune 95%+ dead uber-shader branches BEFORE inlining, then inline only the live helpers!
    // - When unspecialized (specialize == 0), run sroa+mem2reg+simplifycfg only (keep OpSpecConstant intact).
    if (chosen_fn && g_llvm.run_passes && g_llvm.create_pb_opts && g_llvm.dispose_pb_opts) {
        if (specialize) {
            // Clear `constant` flag on module globals so stores from inlined air.static_init
            // constructors are legal for GVN/SCCP load forwarding (not treated as UB).
            if (g_llvm.set_global_const) {
                for (LLVMValueRef g = g_llvm.first_global(lmod); g; g = g_llvm.next_global(g)) {
                    g_llvm.set_global_const(g, 0);
                }
            }
            // Fold all .MTL_FC_INIT_<id> loads & is_function_constant_defined in chosen_fn AND every
            // air.static_init constructor (_GLOBAL__sub_I_* / __metal_function_constants_init),
            // then prepend calls to those constructors at the top of chosen_fn so LLVM's
            // always-inline + gvn + sccp + simplifycfg + adce forwards all FC struct fields!
            air_llvm_specialize_fcs(lctx, chosen_fn, fc_ids, fc_names, fc_vals, fc_count);
            unsigned k_always = g_llvm.get_enum_attr_kind ? g_llvm.get_enum_attr_kind("alwaysinline", 12) : 0;
            unsigned k_noinline = g_llvm.get_enum_attr_kind ? g_llvm.get_enum_attr_kind("noinline", 8) : 0;
            void *a_always = (k_always && g_llvm.create_enum_attr) ? g_llvm.create_enum_attr(lctx, k_always, 0) : NULL;
            void *bdr = (g_llvm.builder_create && g_llvm.pos_builder_before && g_llvm.build_call2 && g_llvm.global_val_ty)
                            ? g_llvm.builder_create(lctx) : NULL;
            LLVMBasicBlockRef entry_bb = g_llvm.first_bb(chosen_fn);
            LLVMValueRef first_i = entry_bb ? g_llvm.first_inst(entry_bb) : NULL;
            if (bdr && first_i) g_llvm.pos_builder_before(bdr, first_i);
            for (LLVMValueRef fn = g_llvm.first_fn(lmod); fn; fn = g_llvm.next_fn(fn)) {
                if (fn == chosen_fn || g_llvm.is_decl(fn)) continue;
                size_t flen = 0;
                const char *fnm = g_llvm.val_name2(fn, &flen);
                const char *sec = g_llvm.get_section ? g_llvm.get_section(fn) : NULL;
                int is_static_init = (sec && strcmp(sec, "air.static_init") == 0) ||
                                     (fnm && flen >= 14 && memcmp(fnm, "_GLOBAL__sub_I", 14) == 0) ||
                                     (fnm && flen >= 20 && memcmp(fnm, "__metal_function_con", 20) == 0);
                if (is_static_init) {
                    air_llvm_specialize_fcs(lctx, fn, fc_ids, fc_names, fc_vals, fc_count);
                    if (bdr && first_i && g_llvm.count_params(fn) == 0) {
                        LLVMTypeRef fty = g_llvm.global_val_ty(fn);
                        if (fty) (void)g_llvm.build_call2(bdr, fty, fn, NULL, 0, "");
                        if (k_noinline && g_llvm.remove_enum_attr_at_idx)
                            g_llvm.remove_enum_attr_at_idx(fn, 0xFFFFFFFFu, k_noinline);
                        if (a_always && g_llvm.add_attr_at_idx)
                            g_llvm.add_attr_at_idx(fn, 0xFFFFFFFFu, a_always);
                    }
                    continue;
                }
                // Universal compiler inline heuristic: inline small/medium helpers (<= 256 IR insts),
                // plus single/dual-callsite helpers (<= 1500 IR insts, <= 2 callers, e.g. switch dispatchers
                // like RB::Shader::composite_color that collapse after SCCP) without blowing up multi-callsite
                // 24x helpers like apply_color_opcode.
                uint32_t fn_insts = 0;
                for (LLVMBasicBlockRef b = g_llvm.first_bb(fn); b && fn_insts <= 1500u; b = g_llvm.next_bb(b)) {
                    for (LLVMValueRef ii = g_llvm.first_inst(b); ii && fn_insts <= 1500u; ii = g_llvm.next_inst(ii)) {
                        fn_insts++;
                    }
                }
                if (fn_insts > 1500u) continue;
                if (fn_insts > 256u) {
                    uint32_t callers = 0;
                    for (LLVMValueRef cf = g_llvm.first_fn(lmod); cf && callers <= 2u; cf = g_llvm.next_fn(cf)) {
                        if (g_llvm.is_decl(cf)) continue;
                        for (LLVMBasicBlockRef cb = g_llvm.first_bb(cf); cb && callers <= 2u; cb = g_llvm.next_bb(cb)) {
                            for (LLVMValueRef ci = g_llvm.first_inst(cb); ci && callers <= 2u; ci = g_llvm.next_inst(ci)) {
                                if (g_llvm.inst_opcode(ci) == LLVM_OP_CALL && g_llvm.get_called_val(ci) == fn) {
                                    callers++;
                                }
                            }
                        }
                    }
                    if (callers > 2u) continue;
                }
                if (k_noinline && g_llvm.remove_enum_attr_at_idx)
                    g_llvm.remove_enum_attr_at_idx(fn, 0xFFFFFFFFu, k_noinline);
                if (a_always && g_llvm.add_attr_at_idx)
                    g_llvm.add_attr_at_idx(fn, 0xFFFFFFFFu, a_always);
            }
            if (bdr && g_llvm.builder_dispose) g_llvm.builder_dispose(bdr);
        }
        void *opts = g_llvm.create_pb_opts();
        if (opts) {
            const char *pipeline = specialize
                ? "always-inline,function(sroa,mem2reg,gvn,sccp,simplifycfg,adce),globalopt,ipsccp,function(gvn,sccp,simplifycfg,adce)"
                : "function(sroa,mem2reg,simplifycfg)";
            void *err = g_llvm.run_passes(lmod, pipeline, NULL, opts);
            if (err && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                char *msg = g_llvm.get_err_msg(err);
                if (msg) g_llvm.dispose_err_msg(msg);
            }
            g_llvm.dispose_pb_opts(opts);
        }
    }

    // 2. Parse !air.vertex / !air.fragment / !air.kernel metadata + Pitfall 3 varying location alignment.
    lower_parse_named_md(out, lmod, "air.vertex", 0);
    lower_parse_named_md(out, lmod, "air.fragment", 1);
    lower_parse_named_md(out, lmod, "air.kernel", 0);
    air_vk_assign_varying_locations(out->bindings, out->binding_count);

    // 2b. Pitfall 7: Collect all Metal [[function_constant(N)]] globals (@...MTL_FC_INIT_<N>_...).
    // Reserve SSA ID 0 as the unresolved-operand sentinel (lower_resolve_op returns 0 on miss).
    uint32_t global_ssa = 1;
    for (LLVMValueRef g = g_llvm.first_global(lmod); g; g = g_llvm.next_global(g)) {
        size_t glen = 0;
        const char *gname = g_llvm.val_name2(g, &glen);
        if (!gname || glen == 0) continue;
        const char *tag = strstr(gname, ".MTL_FC_INIT_");
        if (tag && out->func_const_count < 128) {
            uint32_t fc_id = (uint32_t)strtoul(tag + 13, NULL, 10);
            uint32_t sid = global_ssa++;
            out->func_consts[out->func_const_count++] = (AirFuncConstGlobal){
                .ssa_id = sid,
                .const_id = fc_id,
                .type_idx = lower_add_type(&lc, g_llvm.type_of(g)),
            };
            lower_put_val(&lc, g, sid);
        } else if (glen >= 19 && memcmp(gname, "__air_sampler_state", 19) == 0 &&
                   out->inline_sampler_count < 32) {
            uint32_t sid = global_ssa++;
            out->inline_sampler_ssas[out->inline_sampler_count++] = sid;
            lower_put_val(&lc, g, sid);
        }
    }

    // 3. Lower the chosen entry function's parameters, constants, basic blocks, and instructions.
    out->global_val_base = global_ssa;
    if (chosen_fn) {
        // Reserve [0 .. 511] for interned constants, then params, then instructions.
        // Pre-scan all operands in the function to intern constants first so const_count is final
        // before assigning param and instruction SSA IDs!
        for (LLVMBasicBlockRef bb = g_llvm.first_bb(chosen_fn); bb; bb = g_llvm.next_bb(bb)) {
            if (lc.bb_cnt == lc.bb_cap) {
                uint32_t ncap = lc.bb_cap ? lc.bb_cap * 2 : 32;
                LLVMBasicBlockRef *nb = realloc(lc.bbs, ncap * sizeof(*nb));
                if (!nb) break;
                lc.bbs = nb;
                lc.bb_cap = ncap;
            }
            lc.bbs[lc.bb_cnt++] = bb;
            for (LLVMValueRef ins = g_llvm.first_inst(bb); ins; ins = g_llvm.next_inst(ins)) {
                int nop = g_llvm.num_operands(ins);
                for (int k = 0; k < nop; ++k) {
                    LLVMValueRef op = g_llvm.get_operand(ins, (unsigned)k);
                    if (op && g_llvm.is_const(op) && lower_find_fn(&lc, op) == UINT32_MAX) {
                        (void)lower_intern_const(&lc, op);
                    }
                }
            }
        }
        out->num_bbs = lc.bb_cnt;

        unsigned np = g_llvm.count_params(chosen_fn);
        out->func_arg_count = np;
        uint32_t ssa_next = out->global_val_base + (uint32_t)out->const_count;
        for (unsigned a = 0; a < np; ++a) {
            LLVMValueRef param = g_llvm.get_param(chosen_fn, a);
            if (a < 32) out->param_types[a] = lower_add_type(&lc, g_llvm.type_of(param));
            lower_put_val(&lc, param, ssa_next++);
        }

        // Pre-assign SSA IDs to all non-void instructions so forward/PHI references resolve cleanly.
        for (uint32_t bi = 0; bi < lc.bb_cnt; ++bi) {
            for (LLVMValueRef ins = g_llvm.first_inst(lc.bbs[bi]); ins; ins = g_llvm.next_inst(ins)) {
                LLVMTypeRef rt = g_llvm.type_of(ins);
                if (rt && g_llvm.type_kind(rt) != LLVM_TK_VOID) {
                    lower_put_val(&lc, ins, ssa_next++);
                }
            }
        }

        // Emit AirInsts in exact basic block order.
        for (uint32_t bi = 0; bi < lc.bb_cnt; ++bi) {
            for (LLVMValueRef ins = g_llvm.first_inst(lc.bbs[bi]); ins; ins = g_llvm.next_inst(ins)) {
                unsigned opc = g_llvm.inst_opcode(ins);
                uint32_t sid = lower_find_val(&lc, ins);
                AirInst *ai = NULL;
                switch (opc) {
                case LLVM_OP_ADD: case LLVM_OP_FADD:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 0, bi); break;
                case LLVM_OP_SUB: case LLVM_OP_FSUB:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 1, bi); break;
                case LLVM_OP_MUL: case LLVM_OP_FMUL:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 2, bi); break;
                case LLVM_OP_UDIV: case LLVM_OP_FDIV:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 3, bi); break;
                case LLVM_OP_SDIV:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 4, bi); break;
                case LLVM_OP_UREM: case LLVM_OP_FREM:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 5, bi); break;
                case LLVM_OP_SREM:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 6, bi); break;
                case LLVM_OP_SHL:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 7, bi); break;
                case LLVM_OP_LSHR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 8, bi); break;
                case LLVM_OP_ASHR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 9, bi); break;
                case LLVM_OP_AND:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 10, bi); break;
                case LLVM_OP_OR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 11, bi); break;
                case LLVM_OP_XOR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 12, bi); break;
                case LLVM_OP_FNEG:
                    ai = lower_add_inst(&lc, AIR_OP_UNOP, 0, bi); break;
                case LLVM_OP_TRUNC: case LLVM_OP_ZEXT: case LLVM_OP_SEXT:
                case LLVM_OP_FPTOUI: case LLVM_OP_FPTOSI: case LLVM_OP_UITOFP:
                case LLVM_OP_SITOFP: case LLVM_OP_FPTRUNC: case LLVM_OP_FPEXT:
                case LLVM_OP_PTRTOINT: case LLVM_OP_INTTOPTR: case LLVM_OP_BITCAST:
                    ai = lower_add_inst(&lc, AIR_OP_CAST, opc - LLVM_OP_TRUNC, bi); break;
                case LLVM_OP_ICMP:
                    ai = lower_add_inst(&lc, AIR_OP_CMP, g_llvm.get_icmp_pred(ins), bi); break;
                case LLVM_OP_FCMP:
                    ai = lower_add_inst(&lc, AIR_OP_CMP, g_llvm.get_fcmp_pred(ins), bi); break;
                case LLVM_OP_SELECT:
                    // AirInst SELECT convention: ops[0]=true, ops[1]=false, ops[2]=cond
                    ai = lower_add_inst(&lc, AIR_OP_SELECT, 0, bi);
                    if (ai && g_llvm.num_operands(ins) >= 3) {
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 1));
                        ai->ops[1] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 2));
                        ai->ops[2] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->op_count = 3;
                    }
                    break;
                case LLVM_OP_LOAD:
                    ai = lower_add_inst(&lc, AIR_OP_LOAD, 0, bi); break;
                case LLVM_OP_STORE:
                    ai = lower_add_inst(&lc, AIR_OP_STORE, 0, bi);
                    if (ai && g_llvm.num_operands(ins) >= 2) {
                        // AirInst STORE convention: ops[0]=ptr, ops[1]=val (LLVM is [val, ptr])
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 1));
                        ai->ops[1] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->op_count = 2;
                    }
                    break;
                case LLVM_OP_GEP:
                    ai = lower_add_inst(&lc, AIR_OP_GEP, 0, bi);
                    if (ai) lower_compute_gep_layout(ai, ins);
                    break;
                case LLVM_OP_ALLOCA:
                    ai = lower_add_inst(&lc, AIR_OP_ALLOCA, 0, bi); break;
                case LLVM_OP_EXTRACTELT:
                    ai = lower_add_inst(&lc, AIR_OP_EXTRACTELT, 0, bi); break;
                case LLVM_OP_INSERTELT:
                    ai = lower_add_inst(&lc, AIR_OP_INSERTELT, 0, bi); break;
                case LLVM_OP_SHUFFLEVEC:
                    ai = lower_add_inst(&lc, AIR_OP_SHUFFLEVEC, 0, bi);
                    if (ai && g_llvm.get_num_mask_elems && g_llvm.get_mask_val) {
                        unsigned nm = g_llvm.get_num_mask_elems(ins);
                        if (nm >= 2u && nm <= 4u) {
                            ai->subop = nm;
                            for (unsigned k = 0; k < nm; ++k) {
                                ai->shuf_mask[k] = g_llvm.get_mask_val(ins, k);
                            }
                        }
                    }
                    break;
                case LLVM_OP_EXTRACTVAL:
                    ai = lower_add_inst(&lc, AIR_OP_EXTRACTVAL, 0, bi);
                    if (ai && g_llvm.num_operands(ins) >= 1) {
                        const unsigned *idxs = g_llvm.get_indices(ins);
                        unsigned ni = g_llvm.get_num_indices(ins);
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->ops[1] = (idxs && ni >= 1) ? idxs[0] : 0u;
                        ai->op_count = 2;
                    }
                    break;
                case LLVM_OP_INSERTVAL:
                    ai = lower_add_inst(&lc, AIR_OP_INSERTVAL, 0, bi);
                    if (ai && g_llvm.num_operands(ins) >= 2) {
                        const unsigned *idxs = g_llvm.get_indices(ins);
                        unsigned ni = g_llvm.get_num_indices(ins);
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->ops[1] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 1));
                        ai->ops[2] = (idxs && ni >= 1) ? idxs[0] : 0u;
                        ai->op_count = 3;
                    }
                    break;
                case LLVM_OP_PHI:
                    ai = lower_add_inst(&lc, AIR_OP_PHI, 0, bi);
                    if (ai) {
                        unsigned ci = g_llvm.count_incoming(ins);
                        if (ci > 0u) {
                            ai->phi_vals = malloc((size_t)ci * sizeof(uint32_t));
                            ai->phi_bbs = malloc((size_t)ci * sizeof(uint32_t));
                            if (ai->phi_vals && ai->phi_bbs) {
                                ai->phi_count = ci;
                                for (unsigned k = 0; k < ci; ++k) {
                                    ai->phi_vals[k] = lower_resolve_op(&lc, g_llvm.get_incoming_val(ins, k));
                                    ai->phi_bbs[k] = lower_find_bb(&lc, g_llvm.get_incoming_bb(ins, k));
                                }
                            } else {
                                free(ai->phi_vals);
                                free(ai->phi_bbs);
                                ai->phi_vals = NULL;
                                ai->phi_bbs = NULL;
                            }
                        }
                        uint32_t cnt = 0;
                        for (unsigned k = 0; k < ci && cnt + 2 <= 8; ++k) {
                            ai->ops[cnt++] = lower_resolve_op(&lc, g_llvm.get_incoming_val(ins, k));
                            ai->ops[cnt++] = lower_find_bb(&lc, g_llvm.get_incoming_bb(ins, k));
                        }
                        ai->op_count = cnt;
                    }
                    break;
                case LLVM_OP_SWITCH:
                    ai = lower_add_inst(&lc, AIR_OP_SWITCH, 0, bi);
                    if (ai && g_llvm.num_operands(ins) >= 2 && g_llvm.get_num_succ(ins) >= 1) {
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->ops[1] = lower_find_bb(&lc, g_llvm.get_succ(ins, 0));
                        ai->op_count = 2;
                        unsigned ns = g_llvm.get_num_succ(ins);
                        unsigned nc = (ns > 1u) ? (ns - 1u) : 0u;
                        if (nc > 0u && 2u + nc * 2u <= (unsigned)g_llvm.num_operands(ins)) {
                            ai->switch_vals = malloc((size_t)nc * sizeof(uint32_t));
                            ai->switch_bbs = malloc((size_t)nc * sizeof(uint32_t));
                            if (ai->switch_vals && ai->switch_bbs) {
                                ai->switch_count = nc;
                                for (unsigned k = 0; k < nc; ++k) {
                                    LLVMValueRef cv = g_llvm.get_operand(ins, 2u + k * 2u);
                                    ai->switch_vals[k] = (cv && g_llvm.is_const(cv))
                                                             ? (uint32_t)g_llvm.const_int_zext(cv) : k;
                                    ai->switch_bbs[k] = lower_find_bb(&lc, g_llvm.get_succ(ins, 1u + k));
                                }
                            } else {
                                free(ai->switch_vals); free(ai->switch_bbs);
                                ai->switch_vals = NULL; ai->switch_bbs = NULL;
                            }
                        }
                    }
                    break;
                case LLVM_OP_BR:
                    ai = lower_add_inst(&lc, AIR_OP_BR, 0, bi);
                    if (ai) {
                        unsigned ns = g_llvm.get_num_succ(ins);
                        if (ns == 1) {
                            ai->ops[0] = lower_find_bb(&lc, g_llvm.get_succ(ins, 0));
                            ai->op_count = 1;
                        } else if (ns >= 2) {
                            ai->ops[0] = lower_find_bb(&lc, g_llvm.get_succ(ins, 0));
                            ai->ops[1] = lower_find_bb(&lc, g_llvm.get_succ(ins, 1));
                            ai->ops[2] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                            ai->op_count = 3;
                        }
                    }
                    break;
                case LLVM_OP_RET:
                    ai = lower_add_inst(&lc, AIR_OP_RET, 0, bi);
                    if (ai && g_llvm.num_operands(ins) >= 1) {
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->op_count = 1;
                    }
                    break;
                case LLVM_OP_CALL:
                    ai = lower_add_inst(&lc, AIR_OP_CALL, 0, bi);
                    if (ai) {
                        LLVMValueRef callee = g_llvm.get_called_val(ins);
                        ai->callee_func_idx = lower_find_fn(&lc, callee);
                        unsigned na = g_llvm.get_num_arg_ops(ins);
                        if (na > 8) na = 8;
                        for (unsigned k = 0; k < na; ++k) {
                            ai->ops[k] = lower_resolve_op(&lc, g_llvm.get_operand(ins, k));
                        }
                        ai->op_count = na;
                    }
                    break;
                default:
                    break;
                }
                if (ai) {
                    ai->ssa_id = sid;
                    ai->type_idx = lower_add_type(&lc, g_llvm.type_of(ins));
                    if (ai->op_count == 0 && opc != LLVM_OP_RET && opc != LLVM_OP_BR &&
                        opc != LLVM_OP_CALL && opc != LLVM_OP_PHI && opc != LLVM_OP_ALLOCA) {
                        int nop = g_llvm.num_operands(ins);
                        if (nop > 8) nop = 8;
                        for (int k = 0; k < nop; ++k) {
                            ai->ops[k] = lower_resolve_op(&lc, g_llvm.get_operand(ins, (unsigned)k));
                        }
                        ai->op_count = (uint32_t)(nop > 0 ? nop : 0);
                    }
                }
            }
        }
    }

    free(lc.vmap);
    free(lc.fn_refs);
    free(lc.bbs);
    g_llvm.mod_dispose(lmod);
    g_llvm.ctx_dispose(lctx);
    return 0;
}

int air_llvm_bc_parse(AirBcModule *out, const void *bc_data, size_t bc_size, const char *preferred_entry) {
    return air_llvm_bc_parse_impl(out, bc_data, bc_size, preferred_entry, 0, NULL, NULL, NULL, 0);
}

int air_llvm_mtlb_translate_to_spirv_specialized(const AirMtlb *lib, const char *name,
                                                 const uint32_t *fc_ids, const char *const *fc_names,
                                                 const uint32_t *fc_vals, uint32_t fc_count,
                                                 AirSpirvModule *out) {
    if (!lib || !name || !out) return -1;
    if (!air_llvm_load()) return -2;
    const AirMtlbFunction *fn = air_mtlb_find(lib, name);
    if (!fn) return -3;
    if (fn->bitcode_offset > lib->slice_size || fn->bitcode_size > lib->slice_size - fn->bitcode_offset) {
        return -4;
    }
    AirBcModule bc;
    int rc = air_llvm_bc_parse_impl(&bc, lib->slice + fn->bitcode_offset, (size_t)fn->bitcode_size,
                                    fn->name, 1, fc_ids, fc_names, fc_vals, fc_count);
    if (rc != 0) return rc;
    rc = air_spirv_emit(out, &bc, fn->type, fn->name);
    air_bc_destroy(&bc);
    return rc;
}

int air_llvm_mtlb_translate_to_spirv(const AirMtlb *lib, const char *name, AirSpirvModule *out) {
    if (!lib || !name || !out) return -1;
    if (!air_llvm_load()) return -2;
    const AirMtlbFunction *fn = air_mtlb_find(lib, name);
    if (!fn) return -3;
    if (fn->bitcode_offset > lib->slice_size || fn->bitcode_size > lib->slice_size - fn->bitcode_offset) {
        return -4;
    }
    AirBcModule bc;
    int rc = air_llvm_bc_parse_impl(&bc, lib->slice + fn->bitcode_offset, (size_t)fn->bitcode_size,
                                    fn->name, 0, NULL, NULL, NULL, 0);
    if (rc != 0) return rc;
    rc = air_spirv_emit(out, &bc, fn->type, fn->name);
    air_bc_destroy(&bc);
    return rc;
}

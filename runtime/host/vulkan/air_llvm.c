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
    LLVM_OP_ADDRSPACECAST = 60,
    LLVM_OP_FNEG = 66,
    LLVM_OP_FREEZE = 68,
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
    const char *(*val_name_legacy)(LLVMValueRef);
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
    LLVMValueRef (*is_const_expr)(LLVMValueRef);
    unsigned (*get_const_opcode)(LLVMValueRef);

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
    LLVMValueRef (*get_initializer)(LLVMValueRef);
    void (*set_initializer)(LLVMValueRef, LLVMValueRef);
    int (*link_modules2)(LLVMModuleRef, LLVMModuleRef);
    LLVMTypeRef (*get_allocated_type)(LLVMValueRef);
    unsigned (*ptr_addr_space)(LLVMTypeRef);
    // Stitched library synthesis APIs
    LLVMModuleRef (*mod_create)(const char *, LLVMContextRef);
    LLVMValueRef (*get_named_fn)(LLVMModuleRef, const char *);
    LLVMValueRef (*add_fn)(LLVMModuleRef, const char *, LLVMTypeRef);
    LLVMTypeRef (*fn_type)(LLVMTypeRef, LLVMTypeRef *, unsigned, int);
    LLVMTypeRef (*void_ty_in_ctx)(LLVMContextRef);
    LLVMTypeRef (*int8_ty_in_ctx)(LLVMContextRef);
    LLVMTypeRef (*int32_ty_in_ctx)(LLVMContextRef);
    LLVMTypeRef (*int64_ty_in_ctx)(LLVMContextRef);
    LLVMTypeRef (*vec_type)(LLVMTypeRef, unsigned);
    LLVMTypeRef (*ptr_type_in_ctx)(LLVMContextRef, unsigned);
    LLVMTypeRef (*ptr_type)(LLVMTypeRef, unsigned);
    LLVMTypeRef (*get_ret_ty)(LLVMTypeRef);
    unsigned (*count_param_tys)(LLVMTypeRef);
    void (*get_param_tys)(LLVMTypeRef, LLVMTypeRef *);
    LLVMBasicBlockRef (*append_bb_in_ctx)(LLVMContextRef, LLVMValueRef, const char *);
    void (*pos_builder_at_end)(void *, LLVMBasicBlockRef);
    LLVMValueRef (*build_gep2)(void *, LLVMTypeRef, LLVMValueRef, LLVMValueRef *, unsigned, const char *);
    LLVMValueRef (*build_load2)(void *, LLVMTypeRef, LLVMValueRef, const char *);
    LLVMValueRef (*build_icmp)(void *, unsigned, LLVMValueRef, LLVMValueRef, const char *);
    LLVMValueRef (*build_cond_br)(void *, LLVMValueRef, LLVMBasicBlockRef, LLVMBasicBlockRef);
    LLVMValueRef (*build_br)(void *, LLVMBasicBlockRef);
    LLVMValueRef (*build_phi)(void *, LLVMTypeRef, const char *);
    void (*add_incoming)(LLVMValueRef, LLVMValueRef *, LLVMBasicBlockRef *, unsigned);
    LLVMValueRef (*build_ret)(void *, LLVMValueRef);
    LLVMValueRef (*build_ret_void)(void *);
    LLVMValueRef (*build_addrspace_cast)(void *, LLVMValueRef, LLVMTypeRef, const char *);
    LLVMValueRef (*build_bitcast)(void *, LLVMValueRef, LLVMTypeRef, const char *);
    LLVMValueRef (*build_shuffle_vec)(void *, LLVMValueRef, LLVMValueRef, LLVMValueRef, const char *);
    LLVMValueRef (*build_extract_elem)(void *, LLVMValueRef, LLVMValueRef, const char *);
    LLVMValueRef (*build_trunc)(void *, LLVMValueRef, LLVMTypeRef, const char *);
    LLVMValueRef (*build_extract_val)(void *, LLVMValueRef, unsigned, const char *);
    LLVMValueRef (*build_insert_val)(void *, LLVMValueRef, LLVMValueRef, unsigned, const char *);
    LLVMValueRef (*get_undef)(LLVMTypeRef);
} AirLlvmApi;

static AirLlvmApi g_llvm;
static _Atomic int g_llvm_lock = 0;

static const char *air_llvm_val_name2_shim(LLVMValueRef v, size_t *out_len) {
    const char *s = g_llvm.val_name_legacy ? g_llvm.val_name_legacy(v) : NULL;
    if (out_len) *out_len = s ? strlen(s) : 0;
    return s;
}

static LLVMTypeRef air_llvm_gep_src_elem_ty_shim(LLVMValueRef ins) {
    if (!ins || g_llvm.num_operands(ins) < 1) return NULL;
    LLVMValueRef base = g_llvm.get_operand(ins, 0);
    LLVMTypeRef bty = base ? g_llvm.type_of(base) : NULL;
    if (!bty || g_llvm.type_kind(bty) != LLVM_TK_PTR) return NULL;
    return g_llvm.elem_type(bty);
}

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
#elif defined(__ANDROID__)
        "libLLVM.so",
        "libLLVM-21.so",
        "libLLVM-20.so",
        "libLLVM-19.so",
        "libLLVM-18.so",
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
    g_llvm.val_name2 = air_llvm_dlsym(h, "LLVMGetValueName2");
    if (!g_llvm.val_name2) {
        g_llvm.val_name_legacy = air_llvm_dlsym(h, "LLVMGetValueName");
        if (!g_llvm.val_name_legacy) {
            atomic_store_explicit(&g_llvm_lock, 2, memory_order_release);
            return 0;
        }
        g_llvm.val_name2 = air_llvm_val_name2_shim;
    }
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
    g_llvm.gep_src_elem_ty = air_llvm_dlsym(h, "LLVMGetGEPSourceElementType");
    if (!g_llvm.gep_src_elem_ty) g_llvm.gep_src_elem_ty = air_llvm_gep_src_elem_ty_shim;
    LOAD_SYM(count_struct_elems, "LLVMCountStructElementTypes");
    LOAD_SYM(struct_elem_at, "LLVMStructGetTypeAtIndex");
    LOAD_SYM(is_packed_struct, "LLVMIsPackedStruct");
    LOAD_SYM(array_len, "LLVMGetArrayLength");
    LOAD_SYM(is_const_int, "LLVMIsAConstantInt");
    g_llvm.is_const_expr = air_llvm_dlsym(h, "LLVMIsAConstantExpr");
    g_llvm.get_const_opcode = air_llvm_dlsym(h, "LLVMGetConstOpcode");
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
    g_llvm.get_initializer = air_llvm_dlsym(h, "LLVMGetInitializer");
    g_llvm.set_initializer = air_llvm_dlsym(h, "LLVMSetInitializer");
    g_llvm.link_modules2 = air_llvm_dlsym(h, "LLVMLinkModules2");
    g_llvm.get_allocated_type = air_llvm_dlsym(h, "LLVMGetAllocatedType");
    g_llvm.ptr_addr_space = air_llvm_dlsym(h, "LLVMGetPointerAddressSpace");
    g_llvm.mod_create = air_llvm_dlsym(h, "LLVMModuleCreateWithNameInContext");
    g_llvm.get_named_fn = air_llvm_dlsym(h, "LLVMGetNamedFunction");
    g_llvm.add_fn = air_llvm_dlsym(h, "LLVMAddFunction");
    g_llvm.fn_type = air_llvm_dlsym(h, "LLVMFunctionType");
    g_llvm.void_ty_in_ctx = air_llvm_dlsym(h, "LLVMVoidTypeInContext");
    g_llvm.int8_ty_in_ctx = air_llvm_dlsym(h, "LLVMInt8TypeInContext");
    g_llvm.int32_ty_in_ctx = air_llvm_dlsym(h, "LLVMInt32TypeInContext");
    g_llvm.int64_ty_in_ctx = air_llvm_dlsym(h, "LLVMInt64TypeInContext");
    g_llvm.vec_type = air_llvm_dlsym(h, "LLVMVectorType");
    g_llvm.ptr_type_in_ctx = air_llvm_dlsym(h, "LLVMPointerTypeInContext");
    g_llvm.ptr_type = air_llvm_dlsym(h, "LLVMPointerType");
    g_llvm.get_ret_ty = air_llvm_dlsym(h, "LLVMGetReturnType");
    g_llvm.count_param_tys = air_llvm_dlsym(h, "LLVMCountParamTypes");
    g_llvm.get_param_tys = air_llvm_dlsym(h, "LLVMGetParamTypes");
    g_llvm.append_bb_in_ctx = air_llvm_dlsym(h, "LLVMAppendBasicBlockInContext");
    g_llvm.pos_builder_at_end = air_llvm_dlsym(h, "LLVMPositionBuilderAtEnd");
    g_llvm.build_gep2 = air_llvm_dlsym(h, "LLVMBuildGEP2");
    g_llvm.build_load2 = air_llvm_dlsym(h, "LLVMBuildLoad2");
    g_llvm.build_icmp = air_llvm_dlsym(h, "LLVMBuildICmp");
    g_llvm.build_cond_br = air_llvm_dlsym(h, "LLVMBuildCondBr");
    g_llvm.build_br = air_llvm_dlsym(h, "LLVMBuildBr");
    g_llvm.build_phi = air_llvm_dlsym(h, "LLVMBuildPhi");
    g_llvm.add_incoming = air_llvm_dlsym(h, "LLVMAddIncoming");
    g_llvm.build_ret = air_llvm_dlsym(h, "LLVMBuildRet");
    g_llvm.build_ret_void = air_llvm_dlsym(h, "LLVMBuildRetVoid");
    g_llvm.build_addrspace_cast = air_llvm_dlsym(h, "LLVMBuildAddrSpaceCast");
    g_llvm.build_bitcast = air_llvm_dlsym(h, "LLVMBuildBitCast");
    g_llvm.build_shuffle_vec = air_llvm_dlsym(h, "LLVMBuildShuffleVector");
    g_llvm.build_extract_elem = air_llvm_dlsym(h, "LLVMBuildExtractElement");
    g_llvm.build_trunc = air_llvm_dlsym(h, "LLVMBuildTrunc");
    g_llvm.build_extract_val = air_llvm_dlsym(h, "LLVMBuildExtractValue");
    g_llvm.build_insert_val = air_llvm_dlsym(h, "LLVMBuildInsertValue");
    g_llvm.get_undef = air_llvm_dlsym(h, "LLVMGetUndef");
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
        at->elem_type = UINT32_MAX; // opaque pointer: do not alias m->types[0]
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
        uint32_t nf = g_llvm.count_struct_elems ? g_llvm.count_struct_elems(ty) : 0u;
        at->count = nf;
        const char *sn = g_llvm.struct_name(ty);
        if (sn && sn[0]) at->name = air_llvm_strdup(sn, strlen(sn));
        if (nf > 0u && nf <= 16u && g_llvm.struct_elem_at) {
            uint32_t subs[16];
            int ok = 1;
            for (uint32_t fi = 0u; fi < nf; ++fi) {
                LLVMTypeRef ft = g_llvm.struct_elem_at(ty, fi);
                if (!ft || g_llvm.type_kind(ft) == LLVM_TK_STRUCT) { ok = 0; break; }
                subs[fi] = lower_add_type(lc, ft);
            }
            if (ok) {
                uint32_t *arr = malloc(nf * sizeof(uint32_t));
                if (arr) {
                    memcpy(arr, subs, nf * sizeof(uint32_t));
                    m->types[idx].subtypes = arr;
                }
            }
        }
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

static void llvm_type_size_align(LLVMTypeRef ty, uint32_t *out_sz, uint32_t *out_align, int depth);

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
        } else if (vn >= 2u && vn <= 4u && etk == LLVM_TK_INT) {
            unsigned eb = g_llvm.int_width ? g_llvm.int_width(et) : 32u;
            c->vec_len = (uint8_t)vn;
            if (eb == 1u) {
                c->is_float = 0;
                for (unsigned k = 0; k < vn; ++k) {
                    LLVMValueRef ev = g_llvm.get_agg_elem(v, k);
                    uint64_t uv = (ev && !g_llvm.is_undef(ev) && !g_llvm.is_null(ev))
                                      ? g_llvm.const_int_zext(ev)
                                      : 0u;
                    c->vec_bits[k] = uv ? 1u : 0u;
                }
            } else {
                // air_spirv represents <2..4 x int> vectors as float vec2/3/4 (SPV_VAL_VEC2/3/4).
                // Sign-extend integer lanes so negative offsets (e.g. <-1, 0> in sdf_gen_gradients) stay exact.
                // For 32-bit int vectors with lanes outside exact f32 integer range (±2^24, e.g. 0x7FFFFFFF /
                // 0x80000000 bitmasks), store raw 32-bit words with is_raw_bits=1 to avoid float rounding/overflow.
                c->is_float = 1;
                int64_t svs[4] = {0, 0, 0, 0};
                uint32_t uvs[4] = {0, 0, 0, 0};
                int needs_raw = 0;
                for (unsigned k = 0; k < vn; ++k) {
                    LLVMValueRef ev = g_llvm.get_agg_elem(v, k);
                    int64_t sv = 0;
                    uint64_t uv = 0;
                    if (ev && !g_llvm.is_undef(ev) && !g_llvm.is_null(ev)) {
                        uv = g_llvm.const_int_zext(ev);
                        if (eb < 64u && (uv & (1ULL << (eb - 1u)))) {
                            sv = (int64_t)(uv | (~0ULL << eb));
                        } else {
                            sv = (int64_t)uv;
                        }
                    }
                    svs[k] = sv;
                    uvs[k] = (uint32_t)uv;
                    if (eb == 32u && (sv < -16777216LL || sv > 16777216LL)) needs_raw = 1;
                }
                if (needs_raw) {
                    c->is_raw_bits = 1;
                    for (unsigned k = 0; k < vn; ++k) c->vec_bits[k] = uvs[k];
                } else {
                    for (unsigned k = 0; k < vn; ++k) {
                        float fv = (float)svs[k];
                        memcpy(&c->vec_bits[k], &fv, sizeof(fv));
                    }
                }
            }
            c->bits = c->vec_bits[0];
        } else {
            c->is_null = 1;
        }
    } else if (tk == LLVM_TK_STRUCT && g_llvm.get_agg_elem) {
        LLVMValueRef f0 = g_llvm.get_agg_elem(v, 0);
        LLVMTypeRef f0t = f0 ? g_llvm.type_of(f0) : NULL;
        unsigned f0tk = f0t ? g_llvm.type_kind(f0t) : LLVM_TK_VOID;
        if (f0 && f0tk == LLVM_TK_VEC) {
            unsigned vn = g_llvm.vec_size(f0t);
            LLVMTypeRef et = g_llvm.elem_type(f0t);
            unsigned etk = et ? g_llvm.type_kind(et) : LLVM_TK_VOID;
            if (vn >= 2u && vn <= 4u &&
                (etk == LLVM_TK_FLOAT || etk == LLVM_TK_HALF || etk == LLVM_TK_DOUBLE || etk == LLVM_TK_BFLOAT)) {
                c->is_float = 1;
                c->vec_len = (uint8_t)vn;
                for (unsigned k = 0; k < vn; ++k) {
                    LLVMValueRef ev = g_llvm.get_agg_elem(f0, k);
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
        } else if (f0 && (f0tk == LLVM_TK_FLOAT || f0tk == LLVM_TK_HALF || f0tk == LLVM_TK_DOUBLE)) {
            int loses = 0;
            float fv = (float)g_llvm.const_real_dbl(f0, &loses);
            uint32_t fbits = 0;
            memcpy(&fbits, &fv, sizeof(fbits));
            c->is_float = 1;
            c->bits = fbits;
        } else {
            c->is_null = 1;
        }
    } else if (tk == LLVM_TK_PTR && g_llvm.is_const_expr && g_llvm.get_const_opcode &&
               g_llvm.is_const_expr(v)) {
        // Unwrap ConstantExpr GEP / BitCast pointing into an addrspace(3) threadgroup global array.
        LLVMValueRef cur = v;
        uint32_t byte_off = 0u;
        uint32_t elem_off = 0u;
        int has_byte_off = 0;
        int matched = 0;
        for (int depth = 0; depth < 6 && cur && g_llvm.is_const_expr(cur); ++depth) {
            unsigned cop = g_llvm.get_const_opcode(cur);
            int cnop = g_llvm.num_operands(cur);
            if (cop == LLVM_OP_GEP && cnop >= 2) {
                LLVMValueRef base_op = g_llvm.get_operand(cur, 0);
                LLVMTypeRef src_ty = g_llvm.gep_src_elem_ty ? g_llvm.gep_src_elem_ty(cur) : NULL;
                if (!src_ty && base_op) {
                    LLVMTypeRef bpt = g_llvm.type_of(base_op);
                    if (bpt && g_llvm.type_kind(bpt) == LLVM_TK_PTR) src_ty = g_llvm.elem_type(bpt);
                }
                if (src_ty) {
                    LLVMTypeRef step_ty = src_ty;
                    for (int oi = 1; oi < cnop; ++oi) {
                        LLVMValueRef idx_val = g_llvm.get_operand(cur, oi);
                        uint32_t idx_v = (idx_val && g_llvm.is_const_int(idx_val))
                                             ? (uint32_t)g_llvm.const_int_zext(idx_val) : 0u;
                        if (oi == 1) {
                            uint32_t sz = 0, al = 4;
                            llvm_type_size_align(step_ty, &sz, &al, 0);
                            if (sz == 0) sz = 1;
                            byte_off += idx_v * sz;
                            has_byte_off = 1;
                        } else if (step_ty && g_llvm.type_kind(step_ty) == LLVM_TK_ARRAY) {
                            LLVMTypeRef et = g_llvm.elem_type(step_ty);
                            uint32_t sz = 0, al = 4;
                            if (et) llvm_type_size_align(et, &sz, &al, 0);
                            if (sz == 0) sz = 4;
                            byte_off += idx_v * sz;
                            has_byte_off = 1;
                            step_ty = et;
                        } else if (step_ty && g_llvm.type_kind(step_ty) == LLVM_TK_STRUCT &&
                                   g_llvm.count_struct_elems && g_llvm.struct_elem_at) {
                            unsigned nf = g_llvm.count_struct_elems(step_ty);
                            uint32_t off = 0;
                            for (unsigned fi = 0; fi < nf && fi < idx_v; ++fi) {
                                LLVMTypeRef ft = g_llvm.struct_elem_at(step_ty, fi);
                                uint32_t fsz = 0, fal = 1;
                                if (ft) llvm_type_size_align(ft, &fsz, &fal, 0);
                                if (fal > 1u) off = (off + fal - 1u) & ~(fal - 1u);
                                off += fsz;
                            }
                            if (idx_v < nf) {
                                LLVMTypeRef ft = g_llvm.struct_elem_at(step_ty, idx_v);
                                uint32_t fsz = 0, fal = 1;
                                if (ft) llvm_type_size_align(ft, &fsz, &fal, 0);
                                if (fal > 1u) off = (off + fal - 1u) & ~(fal - 1u);
                                step_ty = ft;
                            } else {
                                step_ty = NULL;
                            }
                            byte_off += off;
                            has_byte_off = 1;
                        } else if (step_ty && g_llvm.type_kind(step_ty) == LLVM_TK_VEC) {
                            LLVMTypeRef et = g_llvm.elem_type(step_ty);
                            uint32_t sz = 0, al = 4;
                            if (et) llvm_type_size_align(et, &sz, &al, 0);
                            if (sz == 0) sz = 4;
                            byte_off += idx_v * sz;
                            has_byte_off = 1;
                            step_ty = et;
                        }
                    }
                } else {
                    LLVMValueRef last = g_llvm.get_operand(cur, cnop - 1);
                    if (last && g_llvm.is_const_int(last)) {
                        elem_off += (uint32_t)g_llvm.const_int_zext(last);
                    }
                }
                cur = base_op;
            } else if (cop == LLVM_OP_BITCAST && cnop >= 1) {
                cur = g_llvm.get_operand(cur, 0);
            } else {
                break;
            }
        }
        if (cur) {
            uint32_t base_sid = lower_find_val(lc, cur);
            for (uint32_t k = 0; k < m->tg_global_count; ++k) {
                if (m->tg_global_ssas[k] == base_sid) {
                    uint32_t esz = 4u;
                    uint32_t etidx = m->tg_global_elem_tys[k];
                    if (etidx < m->type_count) {
                        const AirType *et = &m->types[etidx];
                        if (et->kind == AIR_TY_HALF) {
                            esz = 2u;
                        } else if (et->kind == AIR_TY_INT) {
                            esz = (et->bits <= 8u) ? 1u : ((et->bits <= 16u) ? 2u : ((et->bits >= 64u) ? 8u : 4u));
                        } else if (et->kind == AIR_TY_VEC) {
                            uint32_t vc = et->count;
                            uint32_t eb = 4u;
                            if (et->elem_type < m->type_count) {
                                const AirType *ee = &m->types[et->elem_type];
                                if (ee->kind == AIR_TY_HALF) eb = 2u;
                                else if (ee->kind == AIR_TY_INT && ee->bits <= 8u) eb = 1u;
                                else if (ee->kind == AIR_TY_INT && ee->bits <= 16u) eb = 2u;
                            }
                            if (vc == 3u) vc = 4u;
                            if (vc >= 2u && vc <= 4u) esz = vc * eb;
                        }
                    }
                    c->is_tg_gep = 1u;
                    c->tg_idx = (uint8_t)k;
                    c->tg_elem = elem_off + (has_byte_off ? (byte_off / esz) : 0u);
                    matched = 1;
                    break;
                }
            }
        }
        if (!matched) c->is_null = 1;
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

static void lower_parse_argbuf_struct_info(AirBcModule *m, const AirBindingDesc *desc,
                                           LLVMValueRef struct_info_md, uint32_t base_off,
                                           uint32_t base_id, int depth) {
    if (!struct_info_md || depth > 4) return;
    unsigned sn = g_llvm.md_node_num(struct_info_md);
    if (sn == 0 || sn > 256) return;
    LLVMValueRef sops[256];
    g_llvm.md_node_ops(struct_info_md, sops);
    for (unsigned k = 0; k < sn; ++k) {
        if (!sops[k] || g_llvm.is_const(sops[k])) continue;
        unsigned klen = 0;
        const char *ks = g_llvm.md_string(sops[k], &klen);
        if (!ks || klen != 21 || memcmp(ks, "air.indirect_argument", 21) != 0) continue;
        if (k < 5u || k + 1u >= sn || !sops[k + 1u]) continue;
        if (!sops[k - 5u] || !g_llvm.is_const(sops[k - 5u])) continue;
        if (!sops[k - 4u] || !g_llvm.is_const(sops[k - 4u])) continue;
        uint32_t f_off = (uint32_t)g_llvm.const_int_zext(sops[k - 5u]);
        uint32_t f_sz  = (uint32_t)g_llvm.const_int_zext(sops[k - 4u]);
        uint32_t f_cnt_hint = (sops[k - 3u] && g_llvm.is_const(sops[k - 3u]))
                                  ? (uint32_t)g_llvm.const_int_zext(sops[k - 3u]) : 0u;
        // Nested struct / metal::array<device T*, N>: preceded by ("air.struct_type_info", !nested) and followed by base_id int
        if (g_llvm.is_const(sops[k + 1u]) && k >= 7u && sops[k - 7u] && !g_llvm.is_const(sops[k - 7u]) && sops[k - 6u]) {
            unsigned taglen = 0;
            const char *tags = g_llvm.md_string(sops[k - 7u], &taglen);
            if (tags && taglen == 20 && memcmp(tags, "air.struct_type_info", 20) == 0) {
                uint32_t sub_base_id = (uint32_t)g_llvm.const_int_zext(sops[k + 1u]);
                lower_parse_argbuf_struct_info(m, desc, sops[k - 6u], base_off + f_off, base_id + sub_base_id, depth + 1);
            }
            continue;
        }
        unsigned tslen = 0;
        const char *ty_str = (sops[k - 2u] && !g_llvm.is_const(sops[k - 2u]))
                                 ? g_llvm.md_string(sops[k - 2u], &tslen) : NULL;
        char ty_buf[96] = {0};
        if (ty_str && tslen > 0) {
            size_t cp = tslen < sizeof(ty_buf) - 1 ? tslen : sizeof(ty_buf) - 1;
            memcpy(ty_buf, ty_str, cp);
        }
        unsigned subn = g_llvm.md_node_num(sops[k + 1u]);
        if (subn == 0 || subn > 64) continue;
        LLVMValueRef subops[64];
        g_llvm.md_node_ops(sops[k + 1u], subops);
        uint8_t f_kind = AIR_ARG_CONST;
        uint8_t is_st = 0, is_cube = 0, is_depth = 0, is_arr = 0, is_3d = 0, is_u = 0, is_s = 0;
        uint32_t f_id = 0, arr_sz = 1u;
        int arr_from_total = 0;
        for (unsigned j = 0; j < subn; ++j) {
            if (!subops[j] || g_llvm.is_const(subops[j])) continue;
            unsigned jlen = 0;
            const char *js = g_llvm.md_string(subops[j], &jlen);
            if (!js) continue;
            if (jlen == 11 && memcmp(js, "air.texture", 11) == 0) f_kind = AIR_ARG_TEXTURE;
            else if (jlen == 11 && memcmp(js, "air.sampler", 11) == 0) f_kind = AIR_ARG_SAMPLER;
            else if (jlen == 10 && memcmp(js, "air.buffer", 10) == 0) f_kind = AIR_ARG_BUFFER;
            else if (jlen == 21 && memcmp(js, "air.indirect_constant", 21) == 0) f_kind = AIR_ARG_CONST;
            else if (jlen == 9 && memcmp(js, "air.write", 9) == 0) is_st = 1;
            else if (jlen == 14 && memcmp(js, "air.read_write", 14) == 0) is_st = 1;
            else if (jlen == 18 && memcmp(js, "air.location_index", 18) == 0 && j + 1u < subn &&
                     subops[j + 1u] && g_llvm.is_const(subops[j + 1u])) {
                f_id = (uint32_t)g_llvm.const_int_zext(subops[j + 1u]);
                if (j + 2u < subn && subops[j + 2u] && g_llvm.is_const(subops[j + 2u])) {
                    uint32_t av = (uint32_t)g_llvm.const_int_zext(subops[j + 2u]);
                    if (av > 1u && av <= 16u) { arr_sz = av; arr_from_total = 1; }
                }
            } else if (jlen == 14 && memcmp(js, "air.array_size", 14) == 0 && j + 1u < subn &&
                       subops[j + 1u] && g_llvm.is_const(subops[j + 1u])) {
                uint32_t av = (uint32_t)g_llvm.const_int_zext(subops[j + 1u]);
                if (av > 1u && av <= 16u) { arr_sz = av; arr_from_total = 1; }
            } else if (jlen == 17 && memcmp(js, "air.arg_type_name", 17) == 0 && j + 1u < subn &&
                       subops[j + 1u] && !g_llvm.is_const(subops[j + 1u])) {
                unsigned atlen = 0;
                const char *atn = g_llvm.md_string(subops[j + 1u], &atlen);
                if (atn && atlen > 0) {
                    size_t cp = atlen < sizeof(ty_buf) - 1 ? atlen : sizeof(ty_buf) - 1;
                    memcpy(ty_buf, atn, cp);
                    ty_buf[cp] = '\0';
                }
            }
        }
        if (arr_sz == 1u && f_cnt_hint > 1u && f_cnt_hint <= 16u) {
            arr_sz = f_cnt_hint;
            arr_from_total = 0;
        }
        if (f_kind == AIR_ARG_TEXTURE) {
            if (strstr(ty_buf, "cube")) is_cube = 1;
            if (strstr(ty_buf, "depth")) is_depth = 1;
            if (strstr(ty_buf, "_array")) is_arr = 1;
            if (strstr(ty_buf, "3d")) is_3d = 1;
            if (strstr(ty_buf, "<uint")) is_u = 1;
            if (strstr(ty_buf, "<int")) is_s = 1;
        }
        uint32_t elem_sz = (arr_from_total && arr_sz > 1u && f_sz >= arr_sz) ? (f_sz / arr_sz) : f_sz;
        for (uint32_t ai = 0; ai < arr_sz && m->argbuf_field_count < 64u; ++ai) {
            AirArgBufField *af = &m->argbuf_fields[m->argbuf_field_count++];
            memset(af, 0, sizeof(*af));
            af->buf_slot = desc->location_index;
            af->arg_index = desc->arg_index;
            af->field_id = base_id + f_id + ai;
            af->byte_offset = base_off + f_off + ai * elem_sz;
            af->byte_size = elem_sz;
            af->kind = f_kind;
            af->is_cube = is_cube;
            af->is_depth = is_depth;
            af->is_storage = is_st;
            af->is_array = is_arr;
            af->is_3d = is_3d;
            af->is_uint = is_u;
            af->is_sint = is_s;
        }
    }
}

static void lower_parse_air_md_node(AirBcModule *m, LLVMValueRef node, int is_output, int is_frag, uint32_t out_idx) {
    if (!node || m->binding_count >= 128) return;
    unsigned n = g_llvm.md_node_num(node);
    if (n == 0 || n > 64) return;
    LLVMValueRef ops[64];
    g_llvm.md_node_ops(node, ops);

    int has_kind = 0;
    int is_indirect = 0;
    LLVMValueRef struct_info_md = NULL;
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
            unsigned tk = tn ? g_llvm.type_kind(tn) : 0;
            if (tk == LLVM_TK_INT) {
                next_u = (uint32_t)g_llvm.const_int_zext(ops[i + 1]);
                has_next_u = 1;
            } else if (tk == LLVM_TK_PTR) {
                LLVMValueRef init = g_llvm.get_initializer ? g_llvm.get_initializer(ops[i + 1]) : NULL;
                if (init && g_llvm.is_const(init)) {
                    LLVMTypeRef it = g_llvm.type_of(init);
                    if (it && g_llvm.type_kind(it) == LLVM_TK_INT) {
                        next_u = (uint32_t)g_llvm.const_int_zext(init);
                        has_next_u = 1;
                    }
                }
                if (!has_next_u) {
                    size_t gnlen = 0;
                    const char *gn = g_llvm.val_name2(ops[i + 1], &gnlen);
                    const char *expr = gn ? strstr(gn, "_int_expr_") : NULL;
                    if (expr && expr[10] >= '0' && expr[10] <= '9') {
                        next_u = (uint32_t)strtoul(expr + 10, NULL, 10);
                        has_next_u = 1;
                    }
                }
            }
        }
        if (slen == 10 && memcmp(s, "air.buffer", 10) == 0) {
            desc.kind = AIR_BIND_BUFFER; has_kind = 1;
        } else if (slen == 19 && memcmp(s, "air.indirect_buffer", 19) == 0) {
            desc.kind = AIR_BIND_BUFFER; has_kind = 1;
            is_indirect = 1;
        } else if (slen == 20 && memcmp(s, "air.struct_type_info", 20) == 0 && i + 1 < n && ops[i + 1]) {
            struct_info_md = ops[i + 1];
        } else if (slen == 11 && memcmp(s, "air.texture", 11) == 0) {
            desc.kind = AIR_BIND_TEXTURE_2D; has_kind = 1;
        } else if (slen == 26 && memcmp(s, "air.visible_function_table", 26) == 0) {
            desc.kind = AIR_BIND_BUFFER; desc.addr_space = 1u; has_kind = 1;
        } else if (slen == 11 && memcmp(s, "air.sampler", 11) == 0) {
            desc.kind = AIR_BIND_SAMPLER; has_kind = 1;
        } else if ((slen == 16 && memcmp(s, "air.vertex_input", 16) == 0) ||
                   (slen == 12 && memcmp(s, "air.stage_in", 12) == 0)) {
            desc.kind = AIR_BIND_VERTEX_INPUT; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.vertex_output", 17) == 0) {
            desc.kind = AIR_BIND_VERTEX_OUTPUT; has_kind = 1;
        } else if (slen == 18 && memcmp(s, "air.fragment_input", 18) == 0) {
            desc.kind = AIR_BIND_FRAGMENT_INPUT; has_kind = 1;
        } else if (slen == 8 && memcmp(s, "air.flat", 8) == 0) {
            desc.is_flat = 1;
        } else if (slen == 18 && memcmp(s, "air.no_perspective", 18) == 0) {
            desc.is_noperspective = 1;
        } else if (slen == 21 && memcmp(s, "air.barycentric_coord", 21) == 0) {
            desc.kind = AIR_BIND_BARYCENTRIC_COORD; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.arg_type_name", 17) == 0 && i + 1 < n) {
            unsigned tlen = 0;
            const char *tn = ops[i + 1] ? g_llvm.md_string(ops[i + 1], &tlen) : NULL;
            if (tn && ((tlen >= 3 && memcmp(tn, "int", 3) == 0) ||
                       (tlen >= 5 && memcmp(tn, "short", 5) == 0) ||
                       (tlen >= 4 && memcmp(tn, "char", 4) == 0))) {
                desc.is_signed_int = 1;
            }
        } else if (slen == 13 && memcmp(s, "air.sample_id", 13) == 0 && !is_output) {
            desc.kind = AIR_BIND_SAMPLE_ID; has_kind = 1;
        } else if (slen == 16 && memcmp(s, "air.primitive_id", 16) == 0 && !is_output) {
            desc.kind = AIR_BIND_PRIMITIVE_ID; has_kind = 1;
        } else if (slen == 15 && memcmp(s, "air.sample_mask", 15) == 0) {
            desc.kind = is_output ? AIR_BIND_SAMPLE_MASK_OUT : AIR_BIND_SAMPLE_MASK_IN; has_kind = 1;
        } else if (slen == 18 && memcmp(s, "air.sample_mask_in", 18) == 0 && !is_output) {
            desc.kind = AIR_BIND_SAMPLE_MASK_IN; has_kind = 1;
        } else if (slen == 12 && memcmp(s, "air.position", 12) == 0) {
            desc.kind = AIR_BIND_POSITION_OUT; has_kind = 1;
        } else if (slen == 14 && memcmp(s, "air.point_size", 14) == 0) {
            desc.kind = AIR_BIND_POINT_SIZE_OUT; has_kind = 1;
        } else if (slen == 15 && memcmp(s, "air.point_coord", 15) == 0) {
            desc.kind = AIR_BIND_POINT_COORD; has_kind = 1;
        } else if (slen == 9 && memcmp(s, "air.depth", 9) == 0 && is_output) {
            desc.kind = AIR_BIND_FRAG_DEPTH_OUT; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.clip_distance", 17) == 0 && is_output) {
            desc.kind = AIR_BIND_CLIP_DISTANCE_OUT; has_kind = 1;
            if (desc.clip_count == 0) desc.clip_count = 1;
        } else if (slen == 28 && memcmp(s, "air.clip_distance_array_size", 28) == 0) {
            if (has_next_u && next_u > 0 && next_u <= 8) desc.clip_count = (uint8_t)next_u;
        } else if (slen == 29 && memcmp(s, "air.render_target_array_index", 29) == 0) {
            desc.kind = AIR_BIND_RENDER_TARGET_ARRAY_INDEX; has_kind = 1;
        } else if (slen == 24 && memcmp(s, "air.viewport_array_index", 24) == 0) {
            desc.kind = AIR_BIND_VIEWPORT_ARRAY_INDEX; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.render_target", 17) == 0) {
            desc.kind = is_output ? AIR_BIND_COLOR_OUT : AIR_BIND_COLOR_IN;
            has_kind = 1;
            if (has_next_u) desc.location_index = next_u;
            if (is_output && i + 2 < n && ops[i + 2] && g_llvm.is_const(ops[i + 2])) {
                LLVMTypeRef t2 = g_llvm.type_of(ops[i + 2]);
                if (t2 && g_llvm.type_kind(t2) == LLVM_TK_INT &&
                    (uint32_t)g_llvm.const_int_zext(ops[i + 2]) == 1u) {
                    desc.dual_src_index = 1u;
                }
            }
        } else if (slen == 13 && memcmp(s, "air.vertex_id", 13) == 0) {
            desc.kind = AIR_BIND_VERTEX_ID; has_kind = 1;
        } else if (slen == 15 && memcmp(s, "air.instance_id", 15) == 0) {
            desc.kind = AIR_BIND_INSTANCE_ID; has_kind = 1;
        } else if (slen == 17 && memcmp(s, "air.base_instance", 17) == 0) {
            desc.kind = AIR_BIND_BASE_INSTANCE; has_kind = 1;
        } else if (slen == 15 && memcmp(s, "air.base_vertex", 15) == 0) {
            desc.kind = AIR_BIND_BASE_VERTEX; has_kind = 1;
        } else if (slen == 20 && memcmp(s, "air.amplification_id", 20) == 0) {
            desc.kind = AIR_BIND_AMP_ID; has_kind = 1;
        } else if (slen == 21 && memcmp(s, "air.position_in_patch", 21) == 0) {
            desc.kind = AIR_BIND_POSITION_IN_PATCH; has_kind = 1;
        } else if (slen == 12 && memcmp(s, "air.patch_id", 12) == 0) {
            desc.kind = AIR_BIND_PATCH_ID; has_kind = 1;
        } else if (slen == 29 && memcmp(s, "air.patch_control_point_input", 29) == 0) {
            desc.kind = AIR_BIND_PATCH_CP_INPUT; has_kind = 1;
            for (unsigned j = i + 1; j < n; ++j) {
                if (!ops[j] || g_llvm.is_const(ops[j])) continue;
                unsigned sl2 = 0;
                if (g_llvm.md_string(ops[j], &sl2)) continue;
                unsigned sn = g_llvm.md_node_num(ops[j]);
                if (sn >= 2 && sn <= 32) {
                    LLVMValueRef sops[32];
                    g_llvm.md_node_ops(ops[j], sops);
                    unsigned klen = 0;
                    const char *ks = sops[0] ? g_llvm.md_string(sops[0], &klen) : NULL;
                    if (ks && klen == 18 && memcmp(ks, "air.location_index", 18) == 0 &&
                        sops[1] && g_llvm.is_const(sops[1]) && m->patch_cp_attr_count < 16u) {
                        m->patch_cp_attr_locs[m->patch_cp_attr_count++] = (uint8_t)g_llvm.const_int_zext(sops[1]);
                    }
                }
            }
        } else if (slen == 27 && memcmp(s, "air.thread_position_in_grid", 27) == 0) {
            desc.kind = AIR_BIND_GLOBAL_INVOCATION_ID; has_kind = 1;
        } else if (slen == 34 && memcmp(s, "air.thread_position_in_threadgroup", 34) == 0) {
            desc.kind = AIR_BIND_LOCAL_INVOCATION_ID; has_kind = 1;
        } else if (slen == 32 && memcmp(s, "air.threadgroup_position_in_grid", 32) == 0) {
            desc.kind = AIR_BIND_WORKGROUP_ID; has_kind = 1;
        } else if (slen == 27 && memcmp(s, "air.threads_per_threadgroup", 27) == 0) {
            desc.kind = AIR_BIND_WORKGROUP_SIZE; has_kind = 1;
        } else if (slen == 25 && memcmp(s, "air.threadgroups_per_grid", 25) == 0) {
            desc.kind = AIR_BIND_NUM_WORKGROUPS; has_kind = 1;
        } else if (slen == 20 && memcmp(s, "air.threads_per_grid", 20) == 0) {
            desc.kind = AIR_BIND_THREADS_PER_GRID; has_kind = 1;
        } else if (slen == 31 && memcmp(s, "air.thread_index_in_threadgroup", 31) == 0) {
            desc.kind = AIR_BIND_LOCAL_INVOCATION_INDEX; has_kind = 1;
        } else if (slen == 25 && memcmp(s, "air.threads_per_simdgroup", 25) == 0) {
            desc.kind = AIR_BIND_SUBGROUP_SIZE; has_kind = 1;
        } else if (slen == 29 && memcmp(s, "air.thread_index_in_simdgroup", 29) == 0) {
            desc.kind = AIR_BIND_SUBGROUP_LOCAL_ID; has_kind = 1;
        } else if (slen == 34 && memcmp(s, "air.simdgroup_index_in_threadgroup", 34) == 0) {
            desc.kind = AIR_BIND_SUBGROUP_ID; has_kind = 1;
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
        } else if (slen == 17 && memcmp(s, "air.address_space", 17) == 0 && has_next_u) {
            if (next_u == 3u && desc.kind == AIR_BIND_BUFFER) desc.kind = AIR_BIND_THREADGROUP_MEM;
            desc.addr_space = next_u;
        } else if (slen == 9 && memcmp(s, "air.write", 9) == 0) {
            if (desc.kind == AIR_BIND_TEXTURE_2D) desc.kind = AIR_BIND_STORAGE_IMAGE_2D;
            else if (desc.kind == AIR_BIND_BUFFER && desc.addr_space != 3u) desc.addr_space = 1u;
        } else if (slen == 14 && memcmp(s, "air.read_write", 14) == 0) {
            if (desc.kind == AIR_BIND_TEXTURE_2D) desc.kind = AIR_BIND_STORAGE_IMAGE_2D;
            else if (desc.kind == AIR_BIND_BUFFER && desc.addr_space != 3u) desc.addr_space = 1u;
        } else if (slen == 20 && memcmp(s, "early_fragment_tests", 20) == 0) {
            m->early_fragment_tests = 1;
        }
    }
    if (!has_kind && is_output && is_frag) {
        desc.kind = AIR_BIND_COLOR_OUT;
        has_kind = 1;
    }
    if (has_kind) {
        m->bindings[m->binding_count++] = desc;
        if (is_indirect && struct_info_md) {
            lower_parse_argbuf_struct_info(m, &desc, struct_info_md, 0u, 0u, 0);
        }
    }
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
            if (on > 0 && on <= 128) {
                LLVMValueRef outs[128];
                g_llvm.md_node_ops(eops[1], outs);
                for (unsigned j = 0; j < on; ++j) lower_parse_air_md_node(m, outs[j], 1, is_frag, j);
            }
        }
        if (en >= 3 && eops[2]) {
            unsigned in = g_llvm.md_node_num(eops[2]);
            if (in > 0 && in <= 128) {
                LLVMValueRef ins[128];
                g_llvm.md_node_ops(eops[2], ins);
                for (unsigned j = 0; j < in; ++j) lower_parse_air_md_node(m, ins[j], 0, is_frag, UINT32_MAX);
            }
        }
        if (g_llvm.md_string) {
            for (unsigned k = 3; k < en; ++k) {
                if (!eops[k] || g_llvm.is_const(eops[k])) continue;
                unsigned slen = 0;
                const char *s = g_llvm.md_string(eops[k], &slen);
                if (is_frag && s && slen == 20 && memcmp(s, "early_fragment_tests", 20) == 0) {
                    m->early_fragment_tests = 1;
                } else if (!s) {
                    unsigned sn = g_llvm.md_node_num(eops[k]);
                    if (sn > 0 && sn <= 16) {
                        LLVMValueRef sops[16];
                        g_llvm.md_node_ops(eops[k], sops);
                        for (unsigned j = 0; j < sn; ++j) {
                            if (!sops[j] || g_llvm.is_const(sops[j])) continue;
                            unsigned sslen = 0;
                            const char *ss = g_llvm.md_string(sops[j], &sslen);
                            if (is_frag && ss && sslen == 20 && memcmp(ss, "early_fragment_tests", 20) == 0) {
                                m->early_fragment_tests = 1;
                            } else if (!is_frag && ss && sslen == 9 && memcmp(ss, "air.patch", 9) == 0 && j + 1 < sn && sops[j + 1]) {
                                unsigned plen = 0;
                                const char *ps = g_llvm.md_string(sops[j + 1], &plen);
                                if (ps && plen == 8 && memcmp(ps, "triangle", 8) == 0) m->patch_type = 1u;
                                else if (ps && plen == 4 && memcmp(ps, "quad", 4) == 0) m->patch_type = 2u;
                            } else if (!is_frag && ss && sslen == 23 && memcmp(ss, "air.patch_control_point", 23) == 0 &&
                                       j + 1 < sn && sops[j + 1] && g_llvm.is_const(sops[j + 1])) {
                                m->patch_cp_count = (uint8_t)g_llvm.const_int_zext(sops[j + 1]);
                            }
                        }
                    }
                }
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

static void llvm_flatten_const_to_words(LLVMValueRef v, uint32_t *words, uint32_t max_words, uint32_t byte_off, int depth) {
    if (!v || depth > 8 || g_llvm.is_undef(v) || g_llvm.is_null(v)) return;
    LLVMTypeRef ty = g_llvm.type_of(v);
    if (!ty) return;
    unsigned tk = g_llvm.type_kind(ty);
    if (tk == LLVM_TK_FLOAT || tk == LLVM_TK_HALF || tk == LLVM_TK_DOUBLE || tk == LLVM_TK_BFLOAT) {
        int loses = 0;
        float fv = (float)g_llvm.const_real_dbl(v, &loses);
        uint32_t wi = byte_off >> 2;
        if (wi < max_words) memcpy(&words[wi], &fv, 4);
    } else if (tk == LLVM_TK_INT) {
        uint64_t uv = g_llvm.const_int_zext(v);
        uint32_t wi = byte_off >> 2;
        if (wi < max_words) words[wi] = (uint32_t)uv;
        if (g_llvm.int_width && g_llvm.int_width(ty) == 64u && wi + 1u < max_words) {
            words[wi + 1u] = (uint32_t)(uv >> 32);
        }
    } else if (tk == LLVM_TK_VEC && g_llvm.get_agg_elem) {
        unsigned vn = g_llvm.vec_size(ty);
        LLVMTypeRef et = g_llvm.elem_type(ty);
        uint32_t esz = 4u, eal = 4u;
        llvm_type_size_align(et, &esz, &eal, 0);
        for (unsigned k = 0; k < vn; ++k) {
            llvm_flatten_const_to_words(g_llvm.get_agg_elem(v, k), words, max_words, byte_off + k * esz, depth + 1);
        }
    } else if (tk == LLVM_TK_ARRAY && g_llvm.get_agg_elem) {
        unsigned n = g_llvm.array_len(ty);
        LLVMTypeRef et = g_llvm.elem_type(ty);
        uint32_t esz = 4u, eal = 4u;
        llvm_type_size_align(et, &esz, &eal, 0);
        uint32_t stride = align_up_u32(esz, eal);
        for (unsigned k = 0; k < n; ++k) {
            llvm_flatten_const_to_words(g_llvm.get_agg_elem(v, k), words, max_words, byte_off + k * stride, depth + 1);
        }
    } else if (tk == LLVM_TK_STRUCT && g_llvm.get_agg_elem) {
        unsigned nf = g_llvm.count_struct_elems(ty);
        for (unsigned k = 0; k < nf && k < 256u; ++k) {
            uint32_t foff = llvm_struct_field_offset(ty, k);
            llvm_flatten_const_to_words(g_llvm.get_agg_elem(v, k), words, max_words, byte_off + foff, depth + 1);
        }
    }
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
                         const AirLlvmFcVal *fc_raw, uint32_t fc_count, AirLlvmFcVal *out_val) {
    for (uint32_t k = 0; k < fc_count; ++k) {
        if (fc_names && fc_names[k] && fc_names[k][0]) {
            if (fcname && fcname[0] && strcmp(fc_names[k], fcname) == 0) {
                if (out_val) *out_val = fc_raw[k];
                return 1;
            }
        } else if (fc_ids && fc_ids[k] == fcid) {
            if (out_val) *out_val = fc_raw[k];
            return 1;
        }
    }
    return 0;
}

static float air_llvm_f16_to_f32(uint16_t h) {
    uint32_t s = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x03FFu;
    uint32_t f;
    if (e == 0u) {
        if (m == 0u) {
            f = s;
        } else {
            e = 1u;
            while ((m & 0x0400u) == 0u) { m <<= 1; e--; }
            m &= 0x03FFu;
            f = s | ((e + 112u) << 23) | (m << 13);
        }
    } else if (e == 31u) {
        f = s | 0x7F800000u | (m << 13);
    } else {
        f = s | ((e + 112u) << 23) | (m << 13);
    }
    float out = 0.0f;
    memcpy(&out, &f, 4);
    return out;
}

static LLVMValueRef make_fc_const_val(LLVMTypeRef ty, const AirLlvmFcVal *raw) {
    if (!ty) return NULL;
    uint8_t b[16];
    memset(b, 0, sizeof(b));
    if (raw) {
        uint32_t n = raw->len < 16u ? raw->len : 16u;
        if (n) memcpy(b, raw->bytes, n);
    }
    unsigned tk = g_llvm.type_kind(ty);
    if (tk == LLVM_TK_INT) {
        unsigned eb = g_llvm.int_width(ty);
        if (eb > 32u) {
            uint64_t v64 = 0;
            memcpy(&v64, b, 8);
            return g_llvm.const_int(ty, (unsigned long long)v64, 0);
        }
        uint32_t v32 = 0;
        memcpy(&v32, b, 4);
        return g_llvm.const_int(ty, (unsigned long long)v32, 0);
    }
    if (tk == LLVM_TK_HALF) {
        uint16_t h16 = 0;
        memcpy(&h16, b, 2);
        return g_llvm.const_real(ty, (double)air_llvm_f16_to_f32(h16));
    }
    if (tk == LLVM_TK_FLOAT) {
        float fv = 0.0f;
        memcpy(&fv, b, 4);
        return g_llvm.const_real(ty, (double)fv);
    }
    if (tk == LLVM_TK_DOUBLE) {
        double dv = 0.0;
        memcpy(&dv, b, 8);
        return g_llvm.const_real(ty, dv);
    }
    if (tk == LLVM_TK_VEC && g_llvm.const_vec) {
        unsigned vn = g_llvm.vec_size(ty);
        LLVMTypeRef et = g_llvm.elem_type(ty);
        if (vn >= 2u && vn <= 4u && et) {
            unsigned etk = g_llvm.type_kind(et);
            if (etk == LLVM_TK_INT) {
                unsigned eb = g_llvm.int_width(et);
                LLVMValueRef elems[4];
                for (unsigned k = 0; k < vn; ++k) {
                    uint32_t lane = 0;
                    if (eb <= 8u) {
                        lane = b[k];
                    } else if (eb <= 16u) {
                        uint16_t u16 = 0;
                        memcpy(&u16, b + k * 2u, 2);
                        lane = u16;
                    } else {
                        memcpy(&lane, b + k * 4u, 4);
                    }
                    elems[k] = g_llvm.const_int(et, (unsigned long long)lane, 0);
                }
                return g_llvm.const_vec(elems, vn);
            } else if (etk == LLVM_TK_HALF) {
                LLVMValueRef elems[4];
                for (unsigned k = 0; k < vn; ++k) {
                    uint16_t h16 = 0;
                    memcpy(&h16, b + k * 2u, 2);
                    elems[k] = g_llvm.const_real(et, (double)air_llvm_f16_to_f32(h16));
                }
                return g_llvm.const_vec(elems, vn);
            } else if (etk == LLVM_TK_FLOAT) {
                LLVMValueRef elems[4];
                for (unsigned k = 0; k < vn; ++k) {
                    float fv = 0.0f;
                    memcpy(&fv, b + k * 4u, 4);
                    elems[k] = g_llvm.const_real(et, (double)fv);
                }
                return g_llvm.const_vec(elems, vn);
            }
        }
    }
    return g_llvm.const_null(ty);
}

static void air_llvm_specialize_fcs(LLVMContextRef lctx, LLVMValueRef chosen_fn,
                                    const uint32_t *fc_ids, const char *const *fc_names,
                                    const AirLlvmFcVal *fc_raw, uint32_t fc_count) {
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
                    AirLlvmFcVal raw_val;
                    memset(&raw_val, 0, sizeof(raw_val));
                    (void)find_fc_match(fcid, fcname, fc_ids, fc_names, fc_raw, fc_count, &raw_val);
                    LLVMValueRef cv = make_fc_const_val(g_llvm.type_of(ins), &raw_val);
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
                        found = find_fc_match(fcid, fcname, fc_ids, fc_names, fc_raw, fc_count, NULL);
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

static int air_llvm_lower_module(AirBcModule *out, LLVMContextRef lctx, LLVMModuleRef lmod,
                                 const char *preferred_entry, int specialize,
                                 const uint32_t *fc_ids, const char *const *fc_names,
                                 const AirLlvmFcVal *fc_raw, uint32_t fc_count,
                                 const AirBindingDesc *override_bindings,
                                 uint32_t override_binding_count) {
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
        unsigned k_always = g_llvm.get_enum_attr_kind ? g_llvm.get_enum_attr_kind("alwaysinline", 12) : 0;
        unsigned k_noinline = g_llvm.get_enum_attr_kind ? g_llvm.get_enum_attr_kind("noinline", 8) : 0;
        void *a_always = (k_always && g_llvm.create_enum_attr) ? g_llvm.create_enum_attr(lctx, k_always, 0) : NULL;
        void *bdr = NULL;
        LLVMBasicBlockRef entry_bb = g_llvm.first_bb(chosen_fn);
        LLVMValueRef first_i = entry_bb ? g_llvm.first_inst(entry_bb) : NULL;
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
            air_llvm_specialize_fcs(lctx, chosen_fn, fc_ids, fc_names, fc_raw, fc_count);
            bdr = (g_llvm.builder_create && g_llvm.pos_builder_before && g_llvm.build_call2 && g_llvm.global_val_ty)
                      ? g_llvm.builder_create(lctx) : NULL;
            if (bdr && first_i) g_llvm.pos_builder_before(bdr, first_i);
        }
        // Inline non-entry internal helper functions in BOTH specialized and unspecialized shaders
        // (e.g. QuartzCore glass_background_base, glass_foreground_base, compute_sdf_with_mode).
        for (LLVMValueRef fn = g_llvm.first_fn(lmod); fn; fn = g_llvm.next_fn(fn)) {
            if (fn == chosen_fn || g_llvm.is_decl(fn)) continue;
            size_t flen = 0;
            const char *fnm = g_llvm.val_name2(fn, &flen);
            const char *sec = g_llvm.get_section ? g_llvm.get_section(fn) : NULL;
            int is_static_init = (sec && strcmp(sec, "air.static_init") == 0) ||
                                 (fnm && flen >= 14 && memcmp(fnm, "_GLOBAL__sub_I", 14) == 0) ||
                                 (fnm && flen >= 20 && memcmp(fnm, "__metal_function_con", 20) == 0);
            if (is_static_init) {
                if (specialize) {
                    air_llvm_specialize_fcs(lctx, fn, fc_ids, fc_names, fc_raw, fc_count);
                    if (bdr && first_i && g_llvm.count_params(fn) == 0) {
                        LLVMTypeRef fty = g_llvm.global_val_ty(fn);
                        if (fty) (void)g_llvm.build_call2(bdr, fty, fn, NULL, 0, "");
                        if (k_noinline && g_llvm.remove_enum_attr_at_idx)
                            g_llvm.remove_enum_attr_at_idx(fn, 0xFFFFFFFFu, k_noinline);
                        if (a_always && g_llvm.add_attr_at_idx)
                            g_llvm.add_attr_at_idx(fn, 0xFFFFFFFFu, a_always);
                    }
                }
                continue;
            }
            // Universal compiler inline heuristic: inline small/medium helpers (<= 256 IR insts),
            // plus single/dual-callsite helpers (<= 1500 IR insts, <= 2 callers, e.g. switch dispatchers
            // like RB::Shader::composite_color or QuartzCore glass_background_base) without blowing up
            // multi-callsite 24x helpers like apply_color_opcode.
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
        void *opts = g_llvm.create_pb_opts();
        if (opts) {
            if (specialize) {
                // Pass 1: inline air.static_init and fold function constants BEFORE globalopt/adce
                // deletes write-only stores to @__metal_implicit_attr_int_expr_* globals.
                void *err1 = g_llvm.run_passes(lmod, "always-inline,function(sroa,mem2reg,gvn,sccp,simplifycfg)", NULL, opts);
                if (err1 && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                    char *msg1 = g_llvm.get_err_msg(err1);
                    if (msg1) g_llvm.dispose_err_msg(msg1);
                }
                // Promote constant stores into internal addrspace(2) globals (from inlined
                // air.static_init, e.g. @_ZL8kNumBins and @__metal_implicit_attr_int_expr_*)
                // back into their LLVM global initializers and mark them constant so Pass 2
                // folds every load across barriers/atomics and !air.* metadata reads exact slots.
                if (chosen_fn && g_llvm.const_real && g_llvm.replace_all_uses) {
                    int folded_conv = 0;
                    for (LLVMBasicBlockRef eb = g_llvm.first_bb(chosen_fn); eb; eb = g_llvm.next_bb(eb)) {
                        for (LLVMValueRef ii = g_llvm.first_inst(eb); ii; ii = g_llvm.next_inst(ii)) {
                            if (g_llvm.inst_opcode(ii) != LLVM_OP_CALL || g_llvm.num_operands(ii) < 2) continue;
                            LLVMValueRef cv = g_llvm.get_called_val(ii);
                            size_t clen = 0;
                            const char *cn = cv ? g_llvm.val_name2(cv, &clen) : NULL;
                            if (!cn) continue;
                            int is_u2f = (strncmp(cn, "air.convert.f.f32.u.", 20) == 0);
                            int is_s2f = (strncmp(cn, "air.convert.f.f32.s.", 20) == 0);
                            if (!is_u2f && !is_s2f) continue;
                            LLVMValueRef a0 = g_llvm.get_operand(ii, 0);
                            if (!a0 || !g_llvm.is_const_int(a0)) continue;
                            LLVMTypeRef at = g_llvm.type_of(a0);
                            LLVMTypeRef rt = g_llvm.type_of(ii);
                            if (!at || !rt || g_llvm.type_kind(at) != LLVM_TK_INT) continue;
                            uint64_t uv = g_llvm.const_int_zext(a0);
                            unsigned bw = g_llvm.int_width(at);
                            double fv = (double)uv;
                            if (is_s2f && bw > 0u && bw < 64u && (uv & (1ull << (bw - 1u)))) {
                                int64_t sv = (int64_t)(uv | (~0ull << bw));
                                fv = (double)sv;
                            } else if (is_s2f && bw == 64u) {
                                fv = (double)(int64_t)uv;
                            }
                            LLVMValueRef rc_val = g_llvm.const_real(rt, fv);
                            if (rc_val) {
                                g_llvm.replace_all_uses(ii, rc_val);
                                folded_conv = 1;
                            }
                        }
                    }
                    if (folded_conv) {
                        void *err_fc = g_llvm.run_passes(lmod, "function(sccp)", NULL, opts);
                        if (err_fc && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                            char *m = g_llvm.get_err_msg(err_fc);
                            if (m) g_llvm.dispose_err_msg(m);
                        }
                    }
                }
                if (chosen_fn && g_llvm.get_initializer && g_llvm.set_initializer) {
                    LLVMValueRef seen_g[64], seen_v[64];
                    uint8_t seen_bad[64] = {0};
                    uint32_t seen_n = 0u;
                    for (LLVMBasicBlockRef eb = g_llvm.first_bb(chosen_fn); eb; eb = g_llvm.next_bb(eb)) {
                        for (LLVMValueRef ii = g_llvm.first_inst(eb); ii; ii = g_llvm.next_inst(ii)) {
                            if (g_llvm.inst_opcode(ii) != LLVM_OP_STORE || g_llvm.num_operands(ii) < 2) continue;
                            LLVMValueRef sv = g_llvm.get_operand(ii, 0);
                            LLVMValueRef dp = g_llvm.get_operand(ii, 1);
                            if (!dp || !g_llvm.is_const(dp)) continue;
                            LLVMTypeRef dt = g_llvm.type_of(dp);
                            if (!dt || g_llvm.type_kind(dt) != LLVM_TK_PTR || g_llvm.ptr_addr_space(dt) != 2u) continue;
                            LLVMValueRef old_init = g_llvm.get_initializer(dp);
                            if (!old_init) continue;
                            int idx = -1;
                            for (uint32_t k = 0; k < seen_n; ++k) {
                                if (seen_g[k] == dp) { idx = (int)k; break; }
                            }
                            if (idx < 0) {
                                if (seen_n >= 64u) continue;
                                idx = (int)seen_n++;
                                seen_g[idx] = dp;
                                seen_v[idx] = (sv && g_llvm.is_const(sv) && g_llvm.type_of(old_init) == g_llvm.type_of(sv)) ? sv : NULL;
                                if (!seen_v[idx]) seen_bad[idx] = 1;
                            } else if (!sv || !g_llvm.is_const(sv) || seen_v[idx] != sv) {
                                seen_bad[idx] = 1;
                            }
                        }
                    }
                    for (uint32_t k = 0; k < seen_n; ++k) {
                        if (!seen_bad[k] && seen_v[k]) {
                            g_llvm.set_initializer(seen_g[k], seen_v[k]);
                            if (g_llvm.set_global_const) g_llvm.set_global_const(seen_g[k], 1);
                        }
                    }
                }
                // Pass 2: dead-global elimination, loop unrolling, and full optimization.
                void *err2 = g_llvm.run_passes(
                    lmod, "globalopt,ipsccp,function(loop-unroll,sroa,mem2reg,gvn,sccp,simplifycfg,adce)", NULL, opts);
                if (err2 && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                    char *msg2 = g_llvm.get_err_msg(err2);
                    if (msg2) g_llvm.dispose_err_msg(msg2);
                    void *err3 = g_llvm.run_passes(
                        lmod, "globalopt,ipsccp,function(gvn,sccp,simplifycfg,adce)", NULL, opts);
                    if (err3 && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                        char *msg3 = g_llvm.get_err_msg(err3);
                        if (msg3) g_llvm.dispose_err_msg(msg3);
                    }
                }
                // Pass 3: post-pruning inlining of surviving live helper calls in chosen_fn.
                // Multi-callsite helpers like QuartzCore's apply_color_opcode are skipped before
                // Pass 1 because dead uber-shader branches contain 24+ calls; after Pass 2 prunes
                // dead branches, only a handful of live calls with constant opcodes survive and
                // fold down to ~10 IR insts each once inlined.
                if (chosen_fn && a_always && g_llvm.add_attr_at_idx) {
                    uint32_t entry_insts = 0u, live_calls = 0u;
                    LLVMValueRef live_callees[32];
                    uint32_t live_callee_n = 0u;
                    for (LLVMBasicBlockRef eb = g_llvm.first_bb(chosen_fn); eb && entry_insts <= 4000u; eb = g_llvm.next_bb(eb)) {
                        for (LLVMValueRef ii = g_llvm.first_inst(eb); ii && entry_insts <= 4000u; ii = g_llvm.next_inst(ii)) {
                            entry_insts++;
                            if (g_llvm.inst_opcode(ii) != LLVM_OP_CALL) continue;
                            LLVMValueRef cv = g_llvm.get_called_val(ii);
                            if (!cv || cv == chosen_fn || g_llvm.is_decl(cv)) continue;
                            live_calls++;
                            int dup = 0;
                            for (uint32_t k = 0; k < live_callee_n; ++k)
                                if (live_callees[k] == cv) { dup = 1; break; }
                            if (!dup && live_callee_n < 32u) live_callees[live_callee_n++] = cv;
                        }
                    }
                    if (live_callee_n > 0u && entry_insts <= 4000u && live_calls <= 16u) {
                        for (uint32_t k = 0; k < live_callee_n; ++k) {
                            if (k_noinline && g_llvm.remove_enum_attr_at_idx)
                                g_llvm.remove_enum_attr_at_idx(live_callees[k], 0xFFFFFFFFu, k_noinline);
                            g_llvm.add_attr_at_idx(live_callees[k], 0xFFFFFFFFu, a_always);
                        }
                        void *err4 = g_llvm.run_passes(
                            lmod, "always-inline,function(sroa,mem2reg,gvn,sccp,simplifycfg,adce)", NULL, opts);
                        if (err4 && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                            char *msg4 = g_llvm.get_err_msg(err4);
                            if (msg4) g_llvm.dispose_err_msg(msg4);
                        }
                    }
                }
            } else {
                void *err = g_llvm.run_passes(lmod, "always-inline,function(sroa,mem2reg,simplifycfg)", NULL, opts);
                if (err && g_llvm.get_err_msg && g_llvm.dispose_err_msg) {
                    char *msg = g_llvm.get_err_msg(err);
                    if (msg) g_llvm.dispose_err_msg(msg);
                }
            }
            g_llvm.dispose_pb_opts(opts);
        }
    }

    // 2. Parse !air.vertex / !air.fragment / !air.kernel metadata + Pitfall 3 varying location alignment.
    if (override_bindings && override_binding_count > 0) {
        uint32_t ncopy = override_binding_count < 128u ? override_binding_count : 128u;
        for (uint32_t bi = 0; bi < ncopy; ++bi) out->bindings[out->binding_count++] = override_bindings[bi];
        // Upgrade any AIR_BIND_TEXTURE_2D parameter written via air.write_texture_* to STORAGE_IMAGE_2D.
        if (chosen_fn) {
            unsigned nparams = g_llvm.count_params(chosen_fn);
            for (LLVMBasicBlockRef b = g_llvm.first_bb(chosen_fn); b; b = g_llvm.next_bb(b)) {
                for (LLVMValueRef ii = g_llvm.first_inst(b); ii; ii = g_llvm.next_inst(ii)) {
                    if (g_llvm.inst_opcode(ii) != LLVM_OP_CALL) continue;
                    LLVMValueRef cv = g_llvm.get_called_val(ii);
                    if (!cv) continue;
                    size_t cnlen = 0;
                    const char *cnm = g_llvm.val_name2(cv, &cnlen);
                    if (!cnm || strncmp(cnm, "air.write_texture", 17) != 0) continue;
                    if (g_llvm.num_operands(ii) < 1) continue;
                    LLVMValueRef tex_arg = g_llvm.get_operand(ii, 0);
                    // Walk through up to 4 bitcasts / addrspacecasts to find the kernel param.
                    for (int hop = 0; hop < 4 && tex_arg; ++hop) {
                        unsigned opc = g_llvm.inst_opcode(tex_arg);
                        if (opc == LLVM_OP_BITCAST || opc == LLVM_OP_ADDRSPACECAST) {
                            tex_arg = g_llvm.get_operand(tex_arg, 0);
                        } else {
                            break;
                        }
                    }
                    for (uint32_t bi = 0; bi < out->binding_count; ++bi) {
                        if (out->bindings[bi].kind == AIR_BIND_TEXTURE_2D &&
                            out->bindings[bi].arg_index < nparams &&
                            g_llvm.get_param(chosen_fn, out->bindings[bi].arg_index) == tex_arg) {
                            out->bindings[bi].kind = AIR_BIND_STORAGE_IMAGE_2D;
                        }
                    }
                }
            }
        }
    } else {
        lower_parse_named_md(out, lmod, "air.vertex", 0);
        lower_parse_named_md(out, lmod, "air.fragment", 1);
        lower_parse_named_md(out, lmod, "air.kernel", 0);
    }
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
            uint64_t sbits = 0;
            if (g_llvm.get_initializer && g_llvm.get_agg_elem && g_llvm.const_int_zext) {
                LLVMValueRef init = g_llvm.get_initializer(g);
                if (init) {
                    LLVMValueRef e0 = g_llvm.get_agg_elem(init, 0);
                    if (e0) sbits = (uint64_t)g_llvm.const_int_zext(e0);
                }
            }
            uint32_t idx = out->inline_sampler_count++;
            out->inline_sampler_ssas[idx] = sid;
            out->inline_sampler_bits[idx] = sbits;
            lower_put_val(&lc, g, sid);
        } else if (g_llvm.ptr_addr_space) {
            LLVMTypeRef gpty = g_llvm.type_of(g);
            unsigned gas = (gpty && g_llvm.type_kind(gpty) == LLVM_TK_PTR) ? g_llvm.ptr_addr_space(gpty) : 0u;
            if (gas == 3u && out->tg_global_count < 8) {
                LLVMTypeRef gvty = g_llvm.global_val_ty ? g_llvm.global_val_ty(g) : g_llvm.elem_type(gpty);
                if (gvty && g_llvm.type_kind(gvty) == LLVM_TK_ARRAY) {
                    unsigned alen = g_llvm.array_len(gvty);
                    unsigned inner_len = 0u;
                    LLVMTypeRef ety = g_llvm.elem_type(gvty);
                    if (ety && g_llvm.type_kind(ety) == LLVM_TK_STRUCT &&
                        g_llvm.count_struct_elems && g_llvm.struct_elem_at &&
                        g_llvm.count_struct_elems(ety) == 1u) {
                        // Unwrap single-field wrapper structs such as metal::_atomic { i32 }
                        // or metal::matrix<T, C, R> { [C x <R x T>] } BEFORE inner-array check.
                        ety = g_llvm.struct_elem_at(ety, 0u);
                    }
                    if (ety && g_llvm.type_kind(ety) == LLVM_TK_ARRAY) {
                        inner_len = g_llvm.array_len(ety);
                        if (inner_len >= 1u && inner_len <= 1024u) {
                            alen *= inner_len;
                            ety = g_llvm.elem_type(ety);
                        }
                    }
                    if (ety && g_llvm.type_kind(ety) == LLVM_TK_STRUCT &&
                        g_llvm.count_struct_elems && g_llvm.struct_elem_at) {
                        unsigned nse = g_llvm.count_struct_elems(ety);
                        if (nse == 1u) {
                            // Unwrap single-field wrapper structs such as metal::_atomic { i32 }
                            ety = g_llvm.struct_elem_at(ety, 0u);
                        } else if (nse > 1u) {
                            // Flatten multi-field threadgroup struct arrays into 32-bit word slots.
                            uint32_t ssz = 0, sal = 4;
                            llvm_type_size_align(ety, &ssz, &sal, 0);
                            uint32_t words = (ssz + 3u) / 4u;
                            if (words >= 1u && alen <= 4096u / words) {
                                alen *= words;
                            }
                        }
                    }
                    if (alen >= 1u && alen <= 4096u && ety) {
                        uint32_t sid = global_ssa++;
                        uint32_t idx = out->tg_global_count++;
                        out->tg_global_ssas[idx] = sid;
                        out->tg_global_lens[idx] = alen;
                        out->tg_global_inner[idx] = inner_len;
                        out->tg_global_elem_tys[idx] = lower_add_type(&lc, ety);
                        lower_put_val(&lc, g, sid);
                    }
                } else if (gvty) {
                    // Scalar threadgroup global (e.g. threadgroup atomic_uint tg_sum -> metal::_atomic { i32 }).
                    LLVMTypeRef ety = gvty;
                    if (g_llvm.type_kind(ety) == LLVM_TK_STRUCT &&
                        g_llvm.count_struct_elems && g_llvm.struct_elem_at &&
                        g_llvm.count_struct_elems(ety) == 1u) {
                        ety = g_llvm.struct_elem_at(ety, 0u);
                    }
                    unsigned etk = ety ? g_llvm.type_kind(ety) : LLVM_TK_VOID;
                    if (etk == LLVM_TK_INT || etk == LLVM_TK_FLOAT || etk == LLVM_TK_HALF || etk == LLVM_TK_VEC) {
                        uint32_t sid = global_ssa++;
                        uint32_t idx = out->tg_global_count++;
                        out->tg_global_ssas[idx] = sid;
                        out->tg_global_lens[idx] = 1u;
                        out->tg_global_inner[idx] = 0u;
                        out->tg_global_elem_tys[idx] = lower_add_type(&lc, ety);
                        lower_put_val(&lc, g, sid);
                    }
                }
            } else if ((gas == 2u || gas == 0u) && out->const_arr_count < 16 &&
                       g_llvm.get_initializer && g_llvm.get_agg_elem) {
                LLVMValueRef init = g_llvm.get_initializer(g);
                LLVMTypeRef gvty = init ? g_llvm.type_of(init) : NULL;
                if (init && !g_llvm.is_undef(init) && gvty && g_llvm.type_kind(gvty) == LLVM_TK_ARRAY) {
                    unsigned outer_len = g_llvm.array_len(gvty);
                    LLVMTypeRef ety = g_llvm.elem_type(gvty);
                    unsigned etk = ety ? g_llvm.type_kind(ety) : LLVM_TK_VOID;
                    unsigned inner_len = 0u;
                    if (etk == LLVM_TK_ARRAY) {
                        inner_len = g_llvm.array_len(ety);
                        ety = g_llvm.elem_type(ety);
                        etk = ety ? g_llvm.type_kind(ety) : LLVM_TK_VOID;
                    }
                    unsigned alen = inner_len ? (outer_len * inner_len) : outer_len;
                    uint8_t comps = 0, is_int = 0;
                    if (etk == LLVM_TK_FLOAT || etk == LLVM_TK_HALF || etk == LLVM_TK_DOUBLE || etk == LLVM_TK_BFLOAT) {
                        comps = 1;
                    } else if (etk == LLVM_TK_INT) {
                        unsigned eb = g_llvm.int_width ? g_llvm.int_width(ety) : 32u;
                        comps = 1;
                        is_int = (eb == 64u) ? 2 : 1;
                    } else if (etk == LLVM_TK_VEC) {
                        unsigned vn = g_llvm.vec_size(ety);
                        LLVMTypeRef vet = g_llvm.elem_type(ety);
                        unsigned vetk = vet ? g_llvm.type_kind(vet) : LLVM_TK_VOID;
                        if (vn >= 2u && vn <= 4u &&
                            (vetk == LLVM_TK_FLOAT || vetk == LLVM_TK_HALF || vetk == LLVM_TK_DOUBLE ||
                             vetk == LLVM_TK_BFLOAT || vetk == LLVM_TK_INT)) {
                            comps = (uint8_t)vn;
                            if (vetk == LLVM_TK_INT) is_int = 1;
                        }
                    } else if (etk == LLVM_TK_STRUCT && !inner_len) {
                        uint32_t ssz = 0u, sal = 4u;
                        llvm_type_size_align(ety, &ssz, &sal, 0);
                        uint32_t sstride = align_up_u32(ssz, sal);
                        uint32_t total_words = (sstride >= 4u && (sstride & 3u) == 0u) ? (outer_len * (sstride >> 2)) : 0u;
                        if (total_words >= 1u && total_words <= 256u) {
                            uint32_t *words = calloc(total_words, sizeof(uint32_t));
                            if (words) {
                                for (unsigned ei = 0; ei < outer_len; ++ei) {
                                    LLVMValueRef ev = g_llvm.get_agg_elem(init, ei);
                                    llvm_flatten_const_to_words(ev, words, total_words, ei * sstride, 0);
                                }
                                uint32_t sid = global_ssa++;
                                uint32_t idx = out->const_arr_count++;
                                out->const_arr_ssas[idx] = sid;
                                out->const_arr_lens[idx] = total_words;
                                out->const_arr_inner[idx] = 0u;
                                out->const_arr_comps[idx] = 1u;
                                out->const_arr_is_int[idx] = 0u;
                                out->const_arr_data[idx] = words;
                                lower_put_val(&lc, g, sid);
                            }
                        }
                    }
                    if (alen >= 1u && alen <= 256u && comps >= 1u && (is_int != 2u || alen <= 128u)) {
                        size_t nwords = (is_int == 2u) ? ((size_t)alen * 2u) : ((size_t)alen * comps);
                        uint32_t *words = calloc(nwords, sizeof(uint32_t));
                        if (words) {
                            for (unsigned ei = 0; ei < alen; ++ei) {
                                LLVMValueRef ev;
                                if (inner_len) {
                                    LLVMValueRef row = g_llvm.get_agg_elem(init, ei / inner_len);
                                    ev = (row && !g_llvm.is_undef(row) && !g_llvm.is_null(row))
                                             ? g_llvm.get_agg_elem(row, ei % inner_len) : NULL;
                                } else {
                                    ev = g_llvm.get_agg_elem(init, ei);
                                }
                                if (!ev || g_llvm.is_undef(ev) || g_llvm.is_null(ev)) continue;
                                if (comps == 1u) {
                                    if (is_int == 2u) {
                                        uint64_t uv = g_llvm.const_int_zext(ev);
                                        words[ei * 2u + 0u] = (uint32_t)(uv & 0xFFFFFFFFULL);
                                        words[ei * 2u + 1u] = (uint32_t)(uv >> 32u);
                                    } else if (is_int) {
                                        words[ei] = (uint32_t)g_llvm.const_int_zext(ev);
                                    } else {
                                        int loses = 0;
                                        float fv = (float)g_llvm.const_real_dbl(ev, &loses);
                                        memcpy(&words[ei], &fv, 4);
                                    }
                                } else {
                                    LLVMTypeRef vet = g_llvm.elem_type(ety);
                                    unsigned vetk = vet ? g_llvm.type_kind(vet) : LLVM_TK_VOID;
                                    unsigned eb = (vetk == LLVM_TK_INT && g_llvm.int_width) ? g_llvm.int_width(vet) : 32u;
                                    for (unsigned ci = 0; ci < comps; ++ci) {
                                        LLVMValueRef cv = g_llvm.get_agg_elem(ev, ci);
                                        float fv = 0.0f;
                                        if (cv && !g_llvm.is_undef(cv) && !g_llvm.is_null(cv)) {
                                            if (vetk == LLVM_TK_INT) {
                                                uint64_t uv = g_llvm.const_int_zext(cv);
                                                int64_t sv = (eb < 64u && (uv & (1ULL << (eb - 1u))))
                                                                 ? (int64_t)(uv | (~0ULL << eb))
                                                                 : (int64_t)uv;
                                                fv = (float)sv;
                                            } else {
                                                int loses = 0;
                                                fv = (float)g_llvm.const_real_dbl(cv, &loses);
                                            }
                                        }
                                        memcpy(&words[ei * comps + ci], &fv, 4);
                                    }
                                }
                            }
                            uint32_t sid = global_ssa++;
                            uint32_t idx = out->const_arr_count++;
                            out->const_arr_ssas[idx] = sid;
                            out->const_arr_lens[idx] = (is_int == 2u) ? (alen * 2u) : alen;
                            out->const_arr_inner[idx] = inner_len;
                            out->const_arr_comps[idx] = comps;
                            out->const_arr_is_int[idx] = is_int;
                            out->const_arr_data[idx] = words;
                            lower_put_val(&lc, g, sid);
                        }
                    }
                }
            }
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
                        LLVMTypeRef opty = g_llvm.type_of(op);
                        if (opty && !g_llvm.is_undef(op) && g_llvm.type_kind(opty) == LLVM_TK_STRUCT &&
                            g_llvm.count_struct_elems && g_llvm.get_agg_elem) {
                            unsigned nf = g_llvm.count_struct_elems(opty);
                            for (unsigned fi = 0; fi < nf && fi < 16u; ++fi) {
                                LLVMValueRef fv = g_llvm.get_agg_elem(op, fi);
                                if (fv && g_llvm.is_const(fv)) (void)lower_intern_const(&lc, fv);
                            }
                        }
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
            if (a < 128) out->param_types[a] = lower_add_type(&lc, g_llvm.type_of(param));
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

        // Emit AirInsts in exact basic block order, splitting a basic block right before any
        // mid-block @air.wg.barrier so every workgroup barrier sits at the start of its own
        // basic block and executes in 100% uniform lockstep in air_spirv.c's CFG dispatcher.
        uint32_t *bb_tail = malloc((lc.bb_cnt ? lc.bb_cnt : 1u) * sizeof(uint32_t));
        if (bb_tail) {
            for (uint32_t bi = 0; bi < lc.bb_cnt; ++bi) bb_tail[bi] = bi;
        }
        uint32_t next_syn_bb = lc.bb_cnt;
        for (uint32_t bi = 0; bi < lc.bb_cnt; ++bi) {
            uint32_t cur_bi = bi;
            int seen_non_phi = 0;
            for (LLVMValueRef ins = g_llvm.first_inst(lc.bbs[bi]); ins; ins = g_llvm.next_inst(ins)) {
                unsigned opc = g_llvm.inst_opcode(ins);
                if (opc == LLVM_OP_CALL && seen_non_phi && bb_tail && g_llvm.get_called_val && g_llvm.val_name2) {
                    LLVMValueRef callee = g_llvm.get_called_val(ins);
                    size_t cnlen = 0;
                    const char *cname = callee ? g_llvm.val_name2(callee, &cnlen) : NULL;
                    if (cname && cnlen >= 14 && strncmp(cname, "air.wg.barrier", 14) == 0) {
                        uint32_t split_bi = next_syn_bb++;
                        AirInst *br = lower_add_inst(&lc, AIR_OP_BR, 0, cur_bi);
                        if (br) {
                            br->ops[0] = split_bi;
                            br->op_count = 1;
                        }
                        cur_bi = split_bi;
                        bb_tail[bi] = cur_bi;
                        seen_non_phi = 0;
                    }
                }
                uint32_t sid = lower_find_val(&lc, ins);
                AirInst *ai = NULL;
                switch (opc) {
                case LLVM_OP_ADD: case LLVM_OP_FADD:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 0, cur_bi); break;
                case LLVM_OP_SUB: case LLVM_OP_FSUB:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 1, cur_bi); break;
                case LLVM_OP_MUL: case LLVM_OP_FMUL:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 2, cur_bi); break;
                case LLVM_OP_UDIV: case LLVM_OP_FDIV:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 3, cur_bi); break;
                case LLVM_OP_SDIV:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 4, cur_bi); break;
                case LLVM_OP_UREM: case LLVM_OP_FREM:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 5, cur_bi); break;
                case LLVM_OP_SREM:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 6, cur_bi); break;
                case LLVM_OP_SHL:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 7, cur_bi); break;
                case LLVM_OP_LSHR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 8, cur_bi); break;
                case LLVM_OP_ASHR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 9, cur_bi); break;
                case LLVM_OP_AND:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 10, cur_bi); break;
                case LLVM_OP_OR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 11, cur_bi); break;
                case LLVM_OP_XOR:
                    ai = lower_add_inst(&lc, AIR_OP_BINOP, 12, cur_bi); break;
                case LLVM_OP_FNEG:
                    ai = lower_add_inst(&lc, AIR_OP_UNOP, 0, cur_bi); break;
                case LLVM_OP_TRUNC: case LLVM_OP_ZEXT: case LLVM_OP_SEXT:
                case LLVM_OP_FPTOUI: case LLVM_OP_FPTOSI: case LLVM_OP_UITOFP:
                case LLVM_OP_SITOFP: case LLVM_OP_FPTRUNC: case LLVM_OP_FPEXT:
                case LLVM_OP_PTRTOINT: case LLVM_OP_INTTOPTR: case LLVM_OP_BITCAST:
                    ai = lower_add_inst(&lc, AIR_OP_CAST, opc - LLVM_OP_TRUNC, cur_bi); break;
                case LLVM_OP_ICMP:
                    ai = lower_add_inst(&lc, AIR_OP_CMP, g_llvm.get_icmp_pred(ins), cur_bi); break;
                case LLVM_OP_FCMP:
                    ai = lower_add_inst(&lc, AIR_OP_CMP, g_llvm.get_fcmp_pred(ins), cur_bi); break;
                case LLVM_OP_SELECT:
                    // AirInst SELECT convention: ops[0]=true, ops[1]=false, ops[2]=cond
                    ai = lower_add_inst(&lc, AIR_OP_SELECT, 0, cur_bi);
                    if (ai && g_llvm.num_operands(ins) >= 3) {
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 1));
                        ai->ops[1] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 2));
                        ai->ops[2] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->op_count = 3;
                    }
                    break;
                case LLVM_OP_LOAD:
                    ai = lower_add_inst(&lc, AIR_OP_LOAD, 0, cur_bi); break;
                case LLVM_OP_STORE:
                    ai = lower_add_inst(&lc, AIR_OP_STORE, 0, cur_bi);
                    if (ai && g_llvm.num_operands(ins) >= 2) {
                        // AirInst STORE convention: ops[0]=ptr, ops[1]=val (LLVM is [val, ptr])
                        LLVMValueRef sval = g_llvm.get_operand(ins, 0);
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 1));
                        ai->ops[1] = lower_resolve_op(&lc, sval);
                        ai->op_count = 2;
                        if (sval) ai->type_idx = lower_add_type(&lc, g_llvm.type_of(sval));
                    }
                    break;
                case LLVM_OP_GEP:
                    ai = lower_add_inst(&lc, AIR_OP_GEP, 0, cur_bi);
                    if (ai) lower_compute_gep_layout(ai, ins);
                    break;
                case LLVM_OP_ALLOCA:
                    ai = lower_add_inst(&lc, AIR_OP_ALLOCA, 0, cur_bi);
                    if (ai) {
                        LLVMTypeRef aty = g_llvm.get_allocated_type ? g_llvm.get_allocated_type(ins) : NULL;
                        if (!aty) {
                            LLVMTypeRef pty = g_llvm.type_of(ins);
                            if (pty && g_llvm.type_kind(pty) == LLVM_TK_PTR) aty = g_llvm.elem_type(pty);
                        }
                        LLVMTypeRef uaty = aty;
                        if (uaty && g_llvm.type_kind(uaty) == LLVM_TK_STRUCT && g_llvm.count_struct_elems &&
                            g_llvm.struct_elem_at && g_llvm.count_struct_elems(uaty) == 1u) {
                            LLVMTypeRef f0 = g_llvm.struct_elem_at(uaty, 0);
                            if (f0 && g_llvm.type_kind(f0) == LLVM_TK_ARRAY) uaty = f0;
                        }
                        if (uaty && g_llvm.type_kind(uaty) == LLVM_TK_ARRAY) {
                            unsigned alen = g_llvm.array_len(uaty);
                            LLVMTypeRef ety = g_llvm.elem_type(uaty);
                            if (ety && (g_llvm.type_kind(ety) == LLVM_TK_STRUCT || g_llvm.type_kind(ety) == LLVM_TK_ARRAY)) {
                                uint32_t sz = 0, al = 4;
                                llvm_type_size_align(uaty, &sz, &al, 0);
                                uint32_t nwords = (sz + 3u) >> 2;
                                if (nwords >= 2u && nwords <= 255u) {
                                    ai->subop = (uint8_t)nwords;
                                    ai->type_idx = UINT32_MAX; // flat f32 word array
                                }
                            } else if (alen >= 2u && alen <= 64u && ety) {
                                ai->subop = (uint8_t)alen;
                                ai->type_idx = lower_add_type(&lc, ety);
                            }
                        } else if (uaty && g_llvm.type_kind(uaty) == LLVM_TK_STRUCT) {
                            uint32_t sz = 0, al = 4;
                            llvm_type_size_align(uaty, &sz, &al, 0);
                            uint32_t nwords = (sz + 3u) >> 2;
                            if (nwords >= 2u && nwords <= 255u) {
                                ai->subop = (uint8_t)nwords;
                                ai->type_idx = UINT32_MAX; // flat f32 word array
                            }
                        }
                    }
                    break;
                case LLVM_OP_EXTRACTELT:
                    ai = lower_add_inst(&lc, AIR_OP_EXTRACTELT, 0, cur_bi); break;
                case LLVM_OP_INSERTELT:
                    ai = lower_add_inst(&lc, AIR_OP_INSERTELT, 0, cur_bi); break;
                case LLVM_OP_SHUFFLEVEC:
                    ai = lower_add_inst(&lc, AIR_OP_SHUFFLEVEC, 0, cur_bi);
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
                    ai = lower_add_inst(&lc, AIR_OP_EXTRACTVAL, 0, cur_bi);
                    if (ai && g_llvm.num_operands(ins) >= 1) {
                        const unsigned *idxs = g_llvm.get_indices(ins);
                        unsigned ni = g_llvm.get_num_indices(ins);
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->ops[1] = (idxs && ni >= 1) ? idxs[0] : 0u;
                        ai->op_count = 2;
                    }
                    break;
                case LLVM_OP_INSERTVAL:
                    if (g_llvm.num_operands(ins) >= 2) {
                        const unsigned *idxs = g_llvm.get_indices(ins);
                        unsigned ni = g_llvm.get_num_indices(ins);
                        uint32_t dst_fi = (idxs && ni >= 1) ? idxs[0] : 0u;
                        LLVMValueRef op0 = g_llvm.get_operand(ins, 0);
                        LLVMTypeRef ty0 = op0 ? g_llvm.type_of(op0) : NULL;
                        uint32_t base_ssa = UINT32_MAX;
                        if (op0 && ty0 && g_llvm.is_const(op0) && !g_llvm.is_undef(op0) &&
                            g_llvm.type_kind(ty0) == LLVM_TK_STRUCT &&
                            g_llvm.count_struct_elems && g_llvm.get_agg_elem) {
                            unsigned nf = g_llvm.count_struct_elems(ty0);
                            if (nf > 0 && nf <= 16) {
                                uint32_t st_ty_idx = lower_add_type(&lc, ty0);
                                uint32_t agg_ssa = UINT32_MAX;
                                for (unsigned fi = 0; fi < nf; ++fi) {
                                    if (fi == dst_fi) continue;
                                    LLVMValueRef fv = g_llvm.get_agg_elem(op0, fi);
                                    if (!fv || g_llvm.is_undef(fv)) continue;
                                    uint32_t f_ssa = lower_resolve_op(&lc, fv);
                                    AirInst *iv = lower_add_inst(&lc, AIR_OP_INSERTVAL, 0, cur_bi);
                                    if (!iv) break;
                                    uint32_t new_ssa = ssa_next++;
                                    iv->ssa_id = new_ssa;
                                    iv->type_idx = st_ty_idx;
                                    iv->ops[0] = agg_ssa;
                                    iv->ops[1] = f_ssa;
                                    iv->ops[2] = fi;
                                    iv->op_count = 3;
                                    agg_ssa = new_ssa;
                                }
                                base_ssa = agg_ssa;
                            }
                        }
                        if (base_ssa == UINT32_MAX) base_ssa = lower_resolve_op(&lc, op0);
                        uint32_t val_ssa = lower_resolve_op(&lc, g_llvm.get_operand(ins, 1));
                        ai = lower_add_inst(&lc, AIR_OP_INSERTVAL, 0, cur_bi);
                        if (ai) {
                            ai->ops[0] = base_ssa;
                            ai->ops[1] = val_ssa;
                            ai->ops[2] = dst_fi;
                            ai->op_count = 3;
                        }
                    }
                    break;
                case LLVM_OP_PHI:
                    ai = lower_add_inst(&lc, AIR_OP_PHI, 0, cur_bi);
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
                    ai = lower_add_inst(&lc, AIR_OP_SWITCH, 0, cur_bi);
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
                    ai = lower_add_inst(&lc, AIR_OP_BR, 0, cur_bi);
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
                case LLVM_OP_FREEZE:
                    ai = lower_add_inst(&lc, AIR_OP_CAST, 11, cur_bi);
                    if (ai && g_llvm.num_operands(ins) >= 1) {
                        ai->ops[0] = lower_resolve_op(&lc, g_llvm.get_operand(ins, 0));
                        ai->op_count = 1;
                    }
                    break;
                case LLVM_OP_RET: {
                    uint32_t ret_ssa = UINT32_MAX;
                    if (g_llvm.num_operands(ins) >= 1) {
                        LLVMValueRef rv = g_llvm.get_operand(ins, 0);
                        LLVMTypeRef rty = rv ? g_llvm.type_of(rv) : NULL;
                        if (rv && rty && g_llvm.is_const(rv) && !g_llvm.is_undef(rv) &&
                            g_llvm.type_kind(rty) == LLVM_TK_STRUCT &&
                            g_llvm.count_struct_elems && g_llvm.get_agg_elem) {
                            unsigned nf = g_llvm.count_struct_elems(rty);
                            if (nf > 0 && nf <= 16) {
                                uint32_t agg_ssa = UINT32_MAX;
                                uint32_t st_ty_idx = lower_add_type(&lc, rty);
                                for (unsigned fi = 0; fi < nf; ++fi) {
                                    LLVMValueRef fv = g_llvm.get_agg_elem(rv, fi);
                                    uint32_t f_ssa = lower_resolve_op(&lc, fv);
                                    AirInst *iv = lower_add_inst(&lc, AIR_OP_INSERTVAL, 0, cur_bi);
                                    if (!iv) break;
                                    uint32_t new_ssa = ssa_next++;
                                    iv->ssa_id = new_ssa;
                                    iv->type_idx = st_ty_idx;
                                    iv->ops[0] = agg_ssa;
                                    iv->ops[1] = f_ssa;
                                    iv->ops[2] = fi;
                                    iv->op_count = 3;
                                    agg_ssa = new_ssa;
                                }
                                ret_ssa = agg_ssa;
                            }
                        }
                        if (ret_ssa == UINT32_MAX) {
                            ret_ssa = lower_resolve_op(&lc, rv);
                        }
                    }
                    ai = lower_add_inst(&lc, AIR_OP_RET, 0, cur_bi);
                    if (ai && ret_ssa != UINT32_MAX) {
                        ai->ops[0] = ret_ssa;
                        ai->op_count = 1;
                    }
                    break;
                }
                case LLVM_OP_CALL:
                    ai = lower_add_inst(&lc, AIR_OP_CALL, 0, cur_bi);
                    if (ai) {
                        LLVMValueRef callee = g_llvm.get_called_val(ins);
                        ai->callee_func_idx = lower_find_fn(&lc, callee);
                        unsigned na = g_llvm.get_num_arg_ops(ins);
                        if (na > 12) na = 12;
                        for (unsigned k = 0; k < na; ++k) {
                            ai->ops[k] = lower_resolve_op(&lc, g_llvm.get_operand(ins, k));
                        }
                        ai->op_count = na;
                    }
                    break;
                default:
                    break;
                }
                if (opc != LLVM_OP_PHI) seen_non_phi = 1;
                if (ai) {
                    ai->ssa_id = sid;
                    if ((opc != LLVM_OP_ALLOCA || ai->subop < 2u) && opc != LLVM_OP_STORE) {
                        ai->type_idx = lower_add_type(&lc, g_llvm.type_of(ins));
                    }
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
        if (bb_tail && next_syn_bb > lc.bb_cnt) {
            for (size_t ii = 0; ii < out->inst_count; ++ii) {
                AirInst *pi = &out->insts[ii];
                if (pi->op != AIR_OP_PHI) continue;
                for (uint32_t k = 0; k < pi->phi_count; ++k) {
                    if (pi->phi_bbs[k] < lc.bb_cnt) pi->phi_bbs[k] = bb_tail[pi->phi_bbs[k]];
                }
                for (uint32_t k = 1; k < pi->op_count; k += 2u) {
                    if (pi->ops[k] < lc.bb_cnt) pi->ops[k] = bb_tail[pi->ops[k]];
                }
            }
        }
        free(bb_tail);
    }

    free(lc.vmap);
    free(lc.fn_refs);
    free(lc.bbs);
    g_llvm.mod_dispose(lmod);
    g_llvm.ctx_dispose(lctx);
    return 0;
}

static int air_llvm_bc_parse_impl(AirBcModule *out, const void *bc_data, size_t bc_size,
                                  const char *preferred_entry, int specialize,
                                  const uint32_t *fc_ids, const char *const *fc_names,
                                  const AirLlvmFcVal *fc_raw, uint32_t fc_count,
                                  const AirLlvmLinkedFn *linked_fns, uint32_t linked_count) {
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

    // 0. Link MTLLinkedFunctions / visible functions into lmod and resolve *.MTL_VISIBLE_FN_REF declarations.
    if (linked_fns && linked_count > 0 && g_llvm.link_modules2 && g_llvm.replace_all_uses) {
        LLVMValueRef linked_defs[16];
        uint32_t linked_def_cnt = 0;
        for (uint32_t li = 0; li < linked_count && li < 16u; ++li) {
            if (!linked_fns[li].bc_data || linked_fns[li].bc_size < 16 || !linked_fns[li].name) continue;
            LLVMMemoryBufferRef lmb = g_llvm.mb_create((const char *)linked_fns[li].bc_data,
                                                       linked_fns[li].bc_size, "air_linked", 0);
            if (!lmb) continue;
            LLVMModuleRef smod = NULL;
            int lrc = g_llvm.parse_bc2(lctx, lmb, &smod);
            g_llvm.mb_dispose(lmb);
            if (lrc == 0 && smod) {
                if (g_llvm.link_modules2(lmod, smod) == 0) {
                    for (LLVMValueRef fn = g_llvm.first_fn(lmod); fn; fn = g_llvm.next_fn(fn)) {
                        if (g_llvm.is_decl(fn)) continue;
                        size_t nlen = 0;
                        const char *fnm = g_llvm.val_name2(fn, &nlen);
                        if (fnm && strcmp(fnm, linked_fns[li].name) == 0) {
                            linked_defs[linked_def_cnt++] = fn;
                            break;
                        }
                    }
                }
            }
        }
        if (linked_def_cnt > 0) {
            unsigned k_always = g_llvm.get_enum_attr_kind ? g_llvm.get_enum_attr_kind("alwaysinline", 12) : 0;
            unsigned k_noinline = g_llvm.get_enum_attr_kind ? g_llvm.get_enum_attr_kind("noinline", 8) : 0;
            void *a_always = (k_always && g_llvm.create_enum_attr) ? g_llvm.create_enum_attr(lctx, k_always, 0) : NULL;
            for (LLVMValueRef fn = g_llvm.first_fn(lmod); fn; fn = g_llvm.next_fn(fn)) {
                if (!g_llvm.is_decl(fn)) continue;
                size_t nlen = 0;
                const char *fnm = g_llvm.val_name2(fn, &nlen);
                if (!fnm || !strstr(fnm, ".MTL_VISIBLE_FN_REF")) continue;
                unsigned dparams = g_llvm.count_params(fn);
                LLVMValueRef target = NULL;
                for (uint32_t di = 0; di < linked_def_cnt; ++di) {
                    if (g_llvm.count_params(linked_defs[di]) == dparams) {
                        target = linked_defs[di];
                        break;
                    }
                }
                if (target) {
                    if (k_noinline && g_llvm.remove_enum_attr_at_idx)
                        g_llvm.remove_enum_attr_at_idx(target, 0xFFFFFFFFu, k_noinline);
                    if (a_always && g_llvm.add_attr_at_idx)
                        g_llvm.add_attr_at_idx(target, 0xFFFFFFFFu, a_always);
                    g_llvm.replace_all_uses(fn, target);
                }
            }
            // Also lower MTLVisibleFunctionTable dynamic calls:
            //   %fp = call i8* @air.get_function_pointer_visible_function_table(%vft, i32 %slot)
            //   %bc = bitcast i8* %fp to Ret(Args...)*
            //   %res = call Ret %bc(args...)
            // into a load of uint32 fn_id from %vft[slot] + an alwaysinline dispatch helper calling linked_defs[].
            if (g_llvm.builder_create && g_llvm.builder_dispose && g_llvm.pos_builder_before &&
                g_llvm.pos_builder_at_end && g_llvm.append_bb_in_ctx && g_llvm.build_gep2 &&
                g_llvm.build_load2 && g_llvm.build_icmp && g_llvm.build_cond_br && g_llvm.build_br &&
                g_llvm.build_phi && g_llvm.add_incoming && g_llvm.build_ret && g_llvm.build_ret_void &&
                g_llvm.build_call2 && g_llvm.fn_type && g_llvm.add_fn && g_llvm.int32_ty_in_ctx &&
                g_llvm.global_val_ty && g_llvm.erase_inst && g_llvm.const_null) {
                LLVMTypeRef i32_ty = g_llvm.int32_ty_in_ctx(lctx);
                LLVMTypeRef i32_p1 = g_llvm.ptr_type ? g_llvm.ptr_type(i32_ty, 1u)
                                                     : (g_llvm.ptr_type_in_ctx ? g_llvm.ptr_type_in_ctx(lctx, 1u) : NULL);
                void *bdr = g_llvm.builder_create(lctx);
                uint32_t disp_seq = 0;
                for (LLVMValueRef efn = g_llvm.first_fn(lmod); efn && i32_p1 && bdr; efn = g_llvm.next_fn(efn)) {
                    if (g_llvm.is_decl(efn)) continue;
                    int is_linked = 0;
                    for (uint32_t di = 0; di < linked_def_cnt; ++di) {
                        if (linked_defs[di] == efn) { is_linked = 1; break; }
                    }
                    if (is_linked) continue;
                    // Pass 1: locate all air.get_function_pointer_visible_function_table calls in efn.
                    struct { LLVMValueRef fp_call; LLVMValueRef fn_id; } vft_loads[32];
                    uint32_t vft_load_cnt = 0;
                    for (LLVMBasicBlockRef bb = g_llvm.first_bb(efn); bb; bb = g_llvm.next_bb(bb)) {
                        for (LLVMValueRef ins = g_llvm.first_inst(bb); ins; ins = g_llvm.next_inst(ins)) {
                            if (g_llvm.inst_opcode(ins) != LLVM_OP_CALL) continue;
                            LLVMValueRef cv = g_llvm.get_called_val(ins);
                            if (!cv) continue;
                            size_t clen = 0;
                            const char *cn = g_llvm.val_name2(cv, &clen);
                            if (!cn || strncmp(cn, "air.get_function_pointer_visible_function_table", 47) != 0) continue;
                            if (g_llvm.get_num_arg_ops(ins) < 2u || vft_load_cnt >= 32u) continue;
                            LLVMValueRef vft_ptr = g_llvm.get_operand(ins, 0);
                            LLVMValueRef slot_v = g_llvm.get_operand(ins, 1);
                            g_llvm.pos_builder_before(bdr, ins);
                            LLVMValueRef p1 = (g_llvm.build_bitcast && g_llvm.type_of(vft_ptr) != i32_p1)
                                                  ? g_llvm.build_bitcast(bdr, vft_ptr, i32_p1, "vft.p")
                                                  : vft_ptr;
                            LLVMValueRef gep = g_llvm.build_gep2(bdr, i32_ty, p1, &slot_v, 1u, "vft.gep");
                            LLVMValueRef fn_id = g_llvm.build_load2(bdr, i32_ty, gep, "vft.id");
                            vft_loads[vft_load_cnt].fp_call = ins;
                            vft_loads[vft_load_cnt].fn_id = fn_id;
                            vft_load_cnt++;
                        }
                    }
                    if (vft_load_cnt == 0u) continue;
                    // Pass 2: rewrite indirect calls whose callee traces back to vft_loads[].
                    LLVMValueRef dead_insts[96];
                    uint32_t dead_cnt = 0;
                    for (LLVMBasicBlockRef bb = g_llvm.first_bb(efn); bb; bb = g_llvm.next_bb(bb)) {
                        for (LLVMValueRef ins = g_llvm.first_inst(bb); ins; ) {
                            LLVMValueRef next_i = g_llvm.next_inst(ins);
                            if (g_llvm.inst_opcode(ins) == LLVM_OP_CALL) {
                                LLVMValueRef cv = g_llvm.get_called_val(ins);
                                LLVMValueRef orig = cv;
                                for (int hops = 0; hops < 4 && orig; ++hops) {
                                    unsigned opc = g_llvm.inst_opcode(orig);
                                    if (opc == LLVM_OP_BITCAST || opc == LLVM_OP_ADDRSPACECAST) {
                                        orig = g_llvm.get_operand(orig, 0);
                                    } else {
                                        break;
                                    }
                                }
                                LLVMValueRef matched_id = NULL;
                                for (uint32_t vi = 0; vi < vft_load_cnt; ++vi) {
                                    if (vft_loads[vi].fp_call == orig) { matched_id = vft_loads[vi].fn_id; break; }
                                }
                                if (matched_id) {
                                    unsigned nargs = g_llvm.get_num_arg_ops(ins);
                                    if (nargs <= 11u) {
                                        LLVMTypeRef ret_ty = g_llvm.type_of(ins);
                                        int is_void = (g_llvm.type_kind(ret_ty) == LLVM_TK_VOID);
                                        LLVMTypeRef disp_ptys[12];
                                        LLVMValueRef call_args[12];
                                        disp_ptys[0] = i32_ty;
                                        call_args[0] = matched_id;
                                        for (unsigned k = 0; k < nargs; ++k) {
                                            LLVMValueRef av = g_llvm.get_operand(ins, k);
                                            disp_ptys[1u + k] = g_llvm.type_of(av);
                                            call_args[1u + k] = av;
                                        }
                                        LLVMTypeRef disp_fty = g_llvm.fn_type(ret_ty, disp_ptys, 1u + nargs, 0);
                                        char dname[64];
                                        snprintf(dname, sizeof(dname), "__vmia_vft_disp_%u", disp_seq++);
                                        LLVMValueRef dfn = g_llvm.add_fn(lmod, dname, disp_fty);
                                        if (a_always && g_llvm.add_attr_at_idx)
                                            g_llvm.add_attr_at_idx(dfn, 0xFFFFFFFFu, a_always);
                                        LLVMBasicBlockRef bb_cur = g_llvm.append_bb_in_ctx(lctx, dfn, "entry");
                                        LLVMBasicBlockRef bb_merge = g_llvm.append_bb_in_ctx(lctx, dfn, "merge");
                                        LLVMValueRef phi_vals[17];
                                        LLVMBasicBlockRef phi_bbs[17];
                                        uint32_t phi_cnt = 0;
                                        LLVMValueRef p_id = g_llvm.get_param(dfn, 0);
                                        LLVMValueRef fwd_args[11];
                                        for (unsigned k = 0; k < nargs; ++k) fwd_args[k] = g_llvm.get_param(dfn, 1u + k);
                                        for (uint32_t di = 0; di < linked_def_cnt; ++di) {
                                            if (g_llvm.count_params(linked_defs[di]) != nargs) continue;
                                            LLVMTypeRef cfty = g_llvm.global_val_ty(linked_defs[di]);
                                            if (!cfty || g_llvm.get_ret_ty(cfty) != ret_ty) continue;
                                            if (k_noinline && g_llvm.remove_enum_attr_at_idx)
                                                g_llvm.remove_enum_attr_at_idx(linked_defs[di], 0xFFFFFFFFu, k_noinline);
                                            if (a_always && g_llvm.add_attr_at_idx)
                                                g_llvm.add_attr_at_idx(linked_defs[di], 0xFFFFFFFFu, a_always);
                                            LLVMBasicBlockRef bb_case = g_llvm.append_bb_in_ctx(lctx, dfn, "vft.case");
                                            LLVMBasicBlockRef bb_next = g_llvm.append_bb_in_ctx(lctx, dfn, "vft.next");
                                            g_llvm.pos_builder_at_end(bdr, bb_cur);
                                            LLVMValueRef cid = g_llvm.const_int(i32_ty, (unsigned long long)(di + 1u), 0);
                                            LLVMValueRef cmp = g_llvm.build_icmp(bdr, 32u /* LLVMIntEQ */, p_id, cid, "vft.eq");
                                            g_llvm.build_cond_br(bdr, cmp, bb_case, bb_next);
                                            g_llvm.pos_builder_at_end(bdr, bb_case);
                                            LLVMValueRef cres = g_llvm.build_call2(bdr, cfty, linked_defs[di], fwd_args, nargs, is_void ? "" : "vft.r");
                                            g_llvm.build_br(bdr, bb_merge);
                                            if (!is_void && phi_cnt < 16u) {
                                                phi_vals[phi_cnt] = cres;
                                                phi_bbs[phi_cnt] = bb_case;
                                                phi_cnt++;
                                            }
                                            bb_cur = bb_next;
                                        }
                                        g_llvm.pos_builder_at_end(bdr, bb_cur);
                                        g_llvm.build_br(bdr, bb_merge);
                                        if (!is_void && phi_cnt < 17u) {
                                            phi_vals[phi_cnt] = g_llvm.const_null(ret_ty);
                                            phi_bbs[phi_cnt] = bb_cur;
                                            phi_cnt++;
                                        }
                                        g_llvm.pos_builder_at_end(bdr, bb_merge);
                                        if (is_void) {
                                            g_llvm.build_ret_void(bdr);
                                        } else {
                                            LLVMValueRef phi = g_llvm.build_phi(bdr, ret_ty, "vft.res");
                                            g_llvm.add_incoming(phi, phi_vals, phi_bbs, phi_cnt);
                                            g_llvm.build_ret(bdr, phi);
                                        }
                                        g_llvm.pos_builder_before(bdr, ins);
                                        LLVMValueRef ncall = g_llvm.build_call2(bdr, disp_fty, dfn, call_args, 1u + nargs, is_void ? "" : "vft.out");
                                        if (!is_void) g_llvm.replace_all_uses(ins, ncall);
                                        g_llvm.erase_inst(ins);
                                        if (cv && cv != orig && dead_cnt < 96u) dead_insts[dead_cnt++] = cv;
                                    }
                                }
                            }
                            ins = next_i;
                        }
                    }
                    for (uint32_t di = 0; di < dead_cnt; ++di) g_llvm.erase_inst(dead_insts[di]);
                    for (uint32_t vi = 0; vi < vft_load_cnt; ++vi) g_llvm.erase_inst(vft_loads[vi].fp_call);
                }
                if (bdr) g_llvm.builder_dispose(bdr);
            }
        }
    }

    return air_llvm_lower_module(out, lctx, lmod, preferred_entry, specialize,
                                 fc_ids, fc_names, fc_raw, fc_count, NULL, 0);
}

int air_llvm_bc_parse(AirBcModule *out, const void *bc_data, size_t bc_size, const char *preferred_entry) {
    return air_llvm_bc_parse_impl(out, bc_data, bc_size, preferred_entry, 0, NULL, NULL, NULL, 0, NULL, 0);
}

int air_llvm_mtlb_translate_to_spirv_linked(const AirMtlb *lib, const char *name,
                                            const uint32_t *fc_ids, const char *const *fc_names,
                                            const AirLlvmFcVal *fc_raw, uint32_t fc_count,
                                            const AirLlvmLinkedFn *linked_fns, uint32_t linked_count,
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
                                    fn->name, 1, fc_ids, fc_names, fc_raw, fc_count,
                                    linked_fns, linked_count);
    if (rc != 0) return rc;
    rc = air_spirv_emit(out, &bc, fn->type, fn->name);
    air_bc_destroy(&bc);
    return rc;
}

int air_llvm_mtlb_translate_to_spirv_specialized(const AirMtlb *lib, const char *name,
                                                 const uint32_t *fc_ids, const char *const *fc_names,
                                                 const uint32_t *fc_vals, uint32_t fc_count,
                                                 AirSpirvModule *out) {
    AirLlvmFcVal stack_raw[64];
    AirLlvmFcVal *raw = stack_raw;
    if (fc_count > 64u) {
        raw = calloc(fc_count, sizeof(*raw));
        if (!raw) return -1;
    }
    for (uint32_t i = 0; i < fc_count; ++i) {
        memset(&raw[i], 0, sizeof(raw[i]));
        if (fc_vals) {
            memcpy(raw[i].bytes, &fc_vals[i], 4);
            raw[i].len = 4u;
        }
    }
    int rc = air_llvm_mtlb_translate_to_spirv_linked(lib, name, fc_ids, fc_names, raw, fc_count,
                                                     NULL, 0, out);
    if (raw != stack_raw) free(raw);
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
                                    fn->name, 0, NULL, NULL, NULL, 0, NULL, 0);
    if (rc != 0) return rc;
    rc = air_spirv_emit(out, &bc, fn->type, fn->name);
    air_bc_destroy(&bc);
    return rc;
}

static LLVMValueRef stitch_adapt_arg(void *bdr, LLVMContextRef lctx, LLVMValueRef val, LLVMTypeRef dst_ty) {
    if (!val || !dst_ty) return val;
    LLVMTypeRef src_ty = g_llvm.type_of(val);
    if (!src_ty || src_ty == dst_ty) return val;
    unsigned sk = g_llvm.type_kind(src_ty);
    unsigned dk = g_llvm.type_kind(dst_ty);
    // Pointer addrspace cast (e.g. addrspace(2) constant -> addrspace(0/1) device/thread)
    if (sk == LLVM_TK_PTR && dk == LLVM_TK_PTR) {
        unsigned sas = g_llvm.ptr_addrspace(src_ty);
        unsigned das = g_llvm.ptr_addrspace(dst_ty);
        if (sas != das && g_llvm.build_addrspace_cast)
            return g_llvm.build_addrspace_cast(bdr, val, dst_ty, "");
        if (g_llvm.build_bitcast)
            return g_llvm.build_bitcast(bdr, val, dst_ty, "");
        return val;
    }
    // Vector narrowing/widening (e.g. TPIG <3 x i32> -> <2 x i32>, <2 x i16>, or i32)
    if (sk == LLVM_TK_VEC && dk == LLVM_TK_VEC && g_llvm.build_shuffle_vec && g_llvm.get_undef && g_llvm.const_vec) {
        unsigned sn = g_llvm.vec_size(src_ty);
        unsigned dn = g_llvm.vec_size(dst_ty);
        LLVMValueRef cur = val;
        if (sn != dn && dn <= 4u) {
            LLVMTypeRef i32_ty = g_llvm.int32_ty_in_ctx(lctx);
            LLVMValueRef mask_elems[4];
            for (unsigned i = 0; i < dn; ++i)
                mask_elems[i] = g_llvm.const_int(i32_ty, i < sn ? i : 0u, 0);
            LLVMValueRef mask = g_llvm.const_vec(mask_elems, dn);
            cur = g_llvm.build_shuffle_vec(bdr, cur, g_llvm.get_undef(src_ty), mask, "");
        }
        LLVMTypeRef cur_ty = g_llvm.type_of(cur);
        if (cur_ty != dst_ty && g_llvm.type_kind(g_llvm.elem_type(cur_ty)) == LLVM_TK_INT &&
            g_llvm.type_kind(g_llvm.elem_type(dst_ty)) == LLVM_TK_INT &&
            g_llvm.int_width(g_llvm.elem_type(cur_ty)) > g_llvm.int_width(g_llvm.elem_type(dst_ty)) &&
            g_llvm.build_trunc) {
            cur = g_llvm.build_trunc(bdr, cur, dst_ty, "");
        }
        return cur;
    }
    if (sk == LLVM_TK_VEC && dk == LLVM_TK_INT && g_llvm.build_extract_elem) {
        LLVMTypeRef i32_ty = g_llvm.int32_ty_in_ctx(lctx);
        LLVMValueRef e0 = g_llvm.build_extract_elem(bdr, val, g_llvm.const_int(i32_ty, 0, 0), "");
        if (g_llvm.type_of(e0) != dst_ty && g_llvm.int_width(g_llvm.type_of(e0)) > g_llvm.int_width(dst_ty) && g_llvm.build_trunc)
            e0 = g_llvm.build_trunc(bdr, e0, dst_ty, "");
        return e0;
    }
    // Struct-to-struct conversion across separately linked modules (e.g. metal::texture2d -> metal::texture2d.127)
    if (sk == LLVM_TK_STRUCT && dk == LLVM_TK_STRUCT && g_llvm.build_extract_val && g_llvm.build_insert_val && g_llvm.get_undef) {
        unsigned sn = g_llvm.count_struct_elems(src_ty);
        unsigned dn = g_llvm.count_struct_elems(dst_ty);
        if (sn == dn && sn > 0) {
            LLVMValueRef res = g_llvm.get_undef(dst_ty);
            for (unsigned i = 0; i < sn; ++i) {
                LLVMValueRef fv = g_llvm.build_extract_val(bdr, val, i, "");
                LLVMTypeRef dft = g_llvm.struct_elem_at(dst_ty, i);
                fv = stitch_adapt_arg(bdr, lctx, fv, dft);
                res = g_llvm.build_insert_val(bdr, res, fv, i, "");
            }
            return res;
        }
    }
    // Single-field wrapper struct <-> inner value (e.g. ptr addrspace(1) <-> %"struct.metal::texture2d")
    if (dk == LLVM_TK_STRUCT && g_llvm.count_struct_elems(dst_ty) == 1u && g_llvm.build_insert_val && g_llvm.get_undef) {
        LLVMTypeRef inner_ty = g_llvm.struct_elem_at(dst_ty, 0u);
        LLVMValueRef iv = stitch_adapt_arg(bdr, lctx, val, inner_ty);
        return g_llvm.build_insert_val(bdr, g_llvm.get_undef(dst_ty), iv, 0u, "");
    }
    if (sk == LLVM_TK_STRUCT && g_llvm.count_struct_elems(src_ty) == 1u && g_llvm.build_extract_val) {
        LLVMValueRef iv = g_llvm.build_extract_val(bdr, val, 0u, "");
        return stitch_adapt_arg(bdr, lctx, iv, dst_ty);
    }
    return val;
}

static uint64_t stitch_type_align(LLVMTypeRef ty);
static uint64_t stitch_type_size(LLVMTypeRef ty) {
    if (!ty) return 4u;
    switch (g_llvm.type_kind(ty)) {
    case LLVM_TK_HALF: case LLVM_TK_BFLOAT: return 2u;
    case LLVM_TK_FLOAT: return 4u;
    case LLVM_TK_DOUBLE: return 8u;
    case LLVM_TK_INT: {
        unsigned w = g_llvm.int_width(ty);
        return w <= 8u ? 1u : (w <= 16u ? 2u : (w <= 32u ? 4u : 8u));
    }
    case LLVM_TK_PTR: return 8u;
    case LLVM_TK_VEC: {
        unsigned n = g_llvm.vec_size(ty);
        uint64_t es = stitch_type_size(g_llvm.elem_type(ty));
        // Metal/AIR pads 3-component vectors (float3/int3) to 4-component alignment/size.
        return (n == 3u ? 4u : (uint64_t)n) * es;
    }
    case LLVM_TK_ARRAY: {
        uint64_t es = stitch_type_size(g_llvm.elem_type(ty));
        uint64_t ea = stitch_type_align(g_llvm.elem_type(ty));
        uint64_t stride = (es + ea - 1u) & ~(ea - 1u);
        return (uint64_t)g_llvm.array_len(ty) * stride;
    }
    case LLVM_TK_STRUCT: {
        int packed = g_llvm.is_packed_struct ? g_llvm.is_packed_struct(ty) : 0;
        unsigned nf = g_llvm.count_struct_elems(ty);
        uint64_t off = 0, max_a = 1u;
        for (unsigned i = 0; i < nf; ++i) {
            LLVMTypeRef ft = g_llvm.struct_elem_at(ty, i);
            uint64_t fa = packed ? 1u : stitch_type_align(ft);
            if (fa > max_a) max_a = fa;
            off = (off + fa - 1u) & ~(fa - 1u);
            off += stitch_type_size(ft);
        }
        return (off + max_a - 1u) & ~(max_a - 1u);
    }
    default: return 4u;
    }
}

static uint64_t stitch_type_align(LLVMTypeRef ty) {
    if (!ty) return 4u;
    switch (g_llvm.type_kind(ty)) {
    case LLVM_TK_HALF: case LLVM_TK_BFLOAT: return 2u;
    case LLVM_TK_FLOAT: return 4u;
    case LLVM_TK_DOUBLE: return 8u;
    case LLVM_TK_INT: {
        unsigned w = g_llvm.int_width(ty);
        return w <= 8u ? 1u : (w <= 16u ? 2u : (w <= 32u ? 4u : 8u));
    }
    case LLVM_TK_PTR: return 8u;
    case LLVM_TK_VEC: return stitch_type_size(ty);
    case LLVM_TK_ARRAY: return stitch_type_align(g_llvm.elem_type(ty));
    case LLVM_TK_STRUCT: {
        if (g_llvm.is_packed_struct && g_llvm.is_packed_struct(ty)) return 1u;
        unsigned nf = g_llvm.count_struct_elems(ty);
        uint64_t max_a = 1u;
        for (unsigned i = 0; i < nf; ++i) {
            uint64_t fa = stitch_type_align(g_llvm.struct_elem_at(ty, i));
            if (fa > max_a) max_a = fa;
        }
        return max_a;
    }
    default: return 4u;
    }
}

static LLVMValueRef stitch_load_typed(void *bdr, LLVMContextRef lctx, LLVMValueRef base_ptr,
                                      uint64_t byte_off, LLVMTypeRef ty) {
    unsigned tk = g_llvm.type_kind(ty);
    if (tk == LLVM_TK_STRUCT && g_llvm.build_insert_val && g_llvm.get_undef) {
        int packed = g_llvm.is_packed_struct ? g_llvm.is_packed_struct(ty) : 0;
        unsigned nf = g_llvm.count_struct_elems(ty);
        LLVMValueRef agg = g_llvm.get_undef(ty);
        uint64_t off = 0;
        for (unsigned i = 0; i < nf; ++i) {
            LLVMTypeRef ft = g_llvm.struct_elem_at(ty, i);
            uint64_t fa = packed ? 1u : stitch_type_align(ft);
            off = (off + fa - 1u) & ~(fa - 1u);
            LLVMValueRef fv = stitch_load_typed(bdr, lctx, base_ptr, byte_off + off, ft);
            agg = g_llvm.build_insert_val(bdr, agg, fv, i, "");
            off += stitch_type_size(ft);
        }
        return agg;
    }
    if (tk == LLVM_TK_ARRAY && g_llvm.build_insert_val && g_llvm.get_undef) {
        unsigned n = g_llvm.array_len(ty);
        LLVMTypeRef et = g_llvm.elem_type(ty);
        uint64_t es = stitch_type_size(et);
        uint64_t ea = stitch_type_align(et);
        uint64_t stride = (es + ea - 1u) & ~(ea - 1u);
        LLVMValueRef agg = g_llvm.get_undef(ty);
        for (unsigned i = 0; i < n; ++i) {
            LLVMValueRef ev = stitch_load_typed(bdr, lctx, base_ptr, byte_off + (uint64_t)i * stride, et);
            agg = g_llvm.build_insert_val(bdr, agg, ev, i, "");
        }
        return agg;
    }
    LLVMValueRef ptr = base_ptr;
    if (byte_off != 0) {
        LLVMTypeRef i8_ty = g_llvm.int8_ty_in_ctx(lctx);
        LLVMTypeRef i64_ty = g_llvm.int64_ty_in_ctx(lctx);
        LLVMValueRef offv = g_llvm.const_int(i64_ty, (unsigned long long)byte_off, 0);
        ptr = g_llvm.build_gep2(bdr, i8_ty, base_ptr, &offv, 1u, "");
    }
    return g_llvm.build_load2(bdr, ty, ptr, "");
}

int air_llvm_stitch_graph_to_spirv(const AirLlvmLinkedFn *funcs, uint32_t func_count,
                                   const char *graph_name,
                                   const AirLlvmStitchNode *nodes, uint32_t node_count,
                                   AirSpirvModule *out) {
    if (!funcs || func_count == 0 || !graph_name || !graph_name[0] || !nodes || node_count == 0 || !out)
        return -1;
    if (!air_llvm_load()) return -2;
    if (!g_llvm.mod_create || !g_llvm.link_modules2 || !g_llvm.get_named_fn || !g_llvm.add_fn ||
        !g_llvm.fn_type || !g_llvm.void_ty_in_ctx || !g_llvm.int8_ty_in_ctx || !g_llvm.int32_ty_in_ctx ||
        !g_llvm.int64_ty_in_ctx || !g_llvm.vec_type || !g_llvm.append_bb_in_ctx || !g_llvm.pos_builder_at_end ||
        !g_llvm.builder_create || !g_llvm.builder_dispose || !g_llvm.build_call2 || !g_llvm.build_gep2 ||
        !g_llvm.build_load2 || !g_llvm.build_icmp || !g_llvm.build_cond_br || !g_llvm.build_ret_void ||
        !g_llvm.global_val_ty || !g_llvm.count_param_tys || !g_llvm.get_param_tys)
        return -3;

    LLVMContextRef lctx = g_llvm.ctx_create();
    if (!lctx) return -4;
    LLVMModuleRef lmod = g_llvm.mod_create("vmia_stitched", lctx);
    if (!lmod) {
        g_llvm.ctx_dispose(lctx);
        return -5;
    }

    // 1. Parse and link every input stitchable AIR bitcode slice into lmod.
    typedef struct {
        const char *name;
        LLVMValueRef fn;
    } StitchFnEntry;
    StitchFnEntry *fn_table = calloc(func_count, sizeof(*fn_table));
    if (!fn_table) {
        g_llvm.mod_dispose(lmod);
        g_llvm.ctx_dispose(lctx);
        return -6;
    }
    uint32_t fn_table_cnt = 0;
    for (uint32_t fi = 0; fi < func_count; ++fi) {
        if (!funcs[fi].bc_data || funcs[fi].bc_size < 16 || !funcs[fi].name) continue;
        LLVMValueRef existing = g_llvm.get_named_fn(lmod, funcs[fi].name);
        if (existing && !g_llvm.is_decl(existing)) {
            fn_table[fn_table_cnt++] = (StitchFnEntry){funcs[fi].name, existing};
            continue;
        }
        LLVMMemoryBufferRef mb = g_llvm.mb_create((const char *)funcs[fi].bc_data, funcs[fi].bc_size, "stitch_fn", 0);
        if (!mb) continue;
        LLVMModuleRef smod = NULL;
        int prc = g_llvm.parse_bc2(lctx, mb, &smod);
        g_llvm.mb_dispose(mb);
        if (prc != 0 || !smod) continue;
        // Find the defined function name inside smod before linking (handles mangled names).
        char def_name[256] = {0};
        for (LLVMValueRef sf = g_llvm.first_fn(smod); sf; sf = g_llvm.next_fn(sf)) {
            if (g_llvm.is_decl(sf)) continue;
            size_t slen = 0;
            const char *sn = g_llvm.val_name2(sf, &slen);
            if (sn && slen > 0) {
                if (strcmp(sn, funcs[fi].name) == 0 || !def_name[0]) {
                    size_t cp = slen < sizeof(def_name) - 1 ? slen : sizeof(def_name) - 1;
                    memcpy(def_name, sn, cp);
                    def_name[cp] = '\0';
                    if (strcmp(sn, funcs[fi].name) == 0) break;
                }
            }
        }
        if (g_llvm.link_modules2(lmod, smod) == 0 && def_name[0]) {
            LLVMValueRef linked = g_llvm.get_named_fn(lmod, def_name);
            if (linked && !g_llvm.is_decl(linked))
                fn_table[fn_table_cnt++] = (StitchFnEntry){funcs[fi].name, linked};
        }
    }

    // Helper: resolve a node's callee LLVMValueRef by name.
    LLVMValueRef *node_callee = calloc(node_count, sizeof(*node_callee));
    LLVMTypeRef *node_inferred_ty = calloc(node_count, sizeof(*node_inferred_ty));
    if (!node_callee || !node_inferred_ty) {
        free(node_callee); free(node_inferred_ty); free(fn_table);
        g_llvm.mod_dispose(lmod); g_llvm.ctx_dispose(lctx);
        return -7;
    }
    for (uint32_t ni = 0; ni < node_count; ++ni) {
        if ((nodes[ni].kind == 1u || nodes[ni].kind == 3u) && nodes[ni].name && nodes[ni].name[0]) {
            LLVMValueRef cf = g_llvm.get_named_fn(lmod, nodes[ni].name);
            if (!cf || g_llvm.is_decl(cf)) {
                for (uint32_t fi = 0; fi < fn_table_cnt; ++fi) {
                    if (strcmp(fn_table[fi].name, nodes[ni].name) == 0) {
                        cf = fn_table[fi].fn;
                        break;
                    }
                }
            }
            node_callee[ni] = cf;
            if (cf) {
                LLVMTypeRef cfty = g_llvm.global_val_ty(cf);
                unsigned npt = cfty ? g_llvm.count_param_tys(cfty) : 0u;
                LLVMTypeRef ptys[64];
                if (npt > 0 && npt <= 64u) {
                    g_llvm.get_param_tys(cfty, ptys);
                    for (uint32_t ai = 0; ai < nodes[ni].arg_count && ai < npt; ++ai) {
                        uint32_t arg_idx = nodes[ni].args[ai];
                        if (arg_idx < ni && !node_inferred_ty[arg_idx])
                            node_inferred_ty[arg_idx] = ptys[ai];
                    }
                }
            }
        }
    }

    // 2. Collect unique kernel parameters & AirBcBindingDesc entries.
    LLVMTypeRef i8_ty = g_llvm.int8_ty_in_ctx(lctx);
    LLVMTypeRef i32_ty = g_llvm.int32_ty_in_ctx(lctx);
    LLVMTypeRef i64_ty = g_llvm.int64_ty_in_ctx(lctx);
    LLVMTypeRef void_ty = g_llvm.void_ty_in_ctx(lctx);
    LLVMTypeRef uvec3_ty = g_llvm.vec_type(i32_ty, 3u);
    LLVMTypeRef ptr_as2 = g_llvm.ptr_type_in_ctx ? g_llvm.ptr_type_in_ctx(lctx, 2u) : g_llvm.ptr_type(i8_ty, 2u);

    LLVMTypeRef param_tys[64];
    AirBindingDesc bindings[64];
    uint32_t param_cnt = 0;
    int32_t tpig_param = -1;
    int32_t tpitg_param = -1;
    int32_t buf_param[32];
    int32_t tex_param[32];
    int32_t samp_param[32];
    for (int i = 0; i < 32; ++i) { buf_param[i] = -1; tex_param[i] = -1; samp_param[i] = -1; }

    for (uint32_t ni = 0; ni < node_count && param_cnt < 64u; ++ni) {
        uint32_t k = nodes[ni].kind;
        uint32_t v0 = (uint32_t)nodes[ni].value0;
        if (k == 5u && tpig_param < 0) { // BUILTIN_TPIG
            tpig_param = (int32_t)param_cnt;
            param_tys[param_cnt] = uvec3_ty;
            bindings[param_cnt] = (AirBindingDesc){
                .kind = AIR_BIND_GLOBAL_INVOCATION_ID, .arg_index = param_cnt,
            };
            param_cnt++;
        } else if (k == 6u && tpitg_param < 0) { // BUILTIN_TPITG
            tpitg_param = (int32_t)param_cnt;
            param_tys[param_cnt] = uvec3_ty;
            bindings[param_cnt] = (AirBindingDesc){
                .kind = AIR_BIND_LOCAL_INVOCATION_ID, .arg_index = param_cnt,
            };
            param_cnt++;
        } else if ((k == 7u || k == 8u) && v0 < 32u && buf_param[v0] < 0) { // INPUT_BUFFER / INPUT_BUFFER_ADDR
            buf_param[v0] = (int32_t)param_cnt;
            param_tys[param_cnt] = ptr_as2;
            bindings[param_cnt] = (AirBindingDesc){
                .kind = AIR_BIND_BUFFER, .arg_index = param_cnt, .location_index = v0, .addr_space = 2u,
            };
            param_cnt++;
        } else if (k == 9u && v0 < 32u && tex_param[v0] < 0) { // INPUT_TEXTURE
            tex_param[v0] = (int32_t)param_cnt;
            param_tys[param_cnt] = node_inferred_ty[ni] ? node_inferred_ty[ni]
                                                        : (g_llvm.ptr_type_in_ctx ? g_llvm.ptr_type_in_ctx(lctx, 1u)
                                                                                  : g_llvm.ptr_type(i8_ty, 1u));
            bindings[param_cnt] = (AirBindingDesc){
                .kind = AIR_BIND_TEXTURE_2D, .arg_index = param_cnt, .location_index = v0,
            };
            param_cnt++;
        } else if (k == 10u && v0 < 32u && samp_param[v0] < 0) { // INPUT_SAMPLER
            samp_param[v0] = (int32_t)param_cnt;
            param_tys[param_cnt] = node_inferred_ty[ni] ? node_inferred_ty[ni] : ptr_as2;
            bindings[param_cnt] = (AirBindingDesc){
                .kind = AIR_BIND_SAMPLER, .arg_index = param_cnt, .location_index = v0,
            };
            param_cnt++;
        }
    }

    // 3. Build the synthesized compute kernel function body.
    LLVMTypeRef kfn_ty = g_llvm.fn_type(void_ty, param_tys, param_cnt, 0);
    LLVMValueRef kfn = g_llvm.add_fn(lmod, graph_name, kfn_ty);
    LLVMBasicBlockRef cur_bb = g_llvm.append_bb_in_ctx(lctx, kfn, "entry");
    void *bdr = g_llvm.builder_create(lctx);
    g_llvm.pos_builder_at_end(bdr, cur_bb);

    LLVMValueRef *node_val = calloc(node_count, sizeof(*node_val));
    uint8_t *node_deref = calloc(node_count, 1);
    int build_ok = (kfn && cur_bb && bdr && node_val && node_deref);
    for (uint32_t ni = 0; build_ok && ni < node_count; ++ni) {
        const AirLlvmStitchNode *nd = &nodes[ni];
        uint32_t v0 = (uint32_t)nd->value0;
        switch (nd->kind) {
        case 5u: // BUILTIN_TPIG
            if (tpig_param >= 0) node_val[ni] = g_llvm.get_param(kfn, (unsigned)tpig_param);
            break;
        case 6u: // BUILTIN_TPITG
            if (tpitg_param >= 0) node_val[ni] = g_llvm.get_param(kfn, (unsigned)tpitg_param);
            break;
        case 7u: // INPUT_BUFFER
        case 8u: { // INPUT_BUFFER_ADDR
            if (v0 < 32u && buf_param[v0] >= 0) {
                LLVMValueRef base = g_llvm.get_param(kfn, (unsigned)buf_param[v0]);
                if (nd->value1 != 0) {
                    LLVMValueRef off = g_llvm.const_int(i64_ty, (unsigned long long)nd->value1, 0);
                    node_val[ni] = g_llvm.build_gep2(bdr, i8_ty, base, &off, 1u, "");
                } else {
                    node_val[ni] = base;
                }
                if (nd->flags & 1u) node_deref[ni] = 1; // VMIA_GPU_STITCH_NODE_DEREF
            }
            break;
        }
        case 9u: // INPUT_TEXTURE
            if (v0 < 32u && tex_param[v0] >= 0) node_val[ni] = g_llvm.get_param(kfn, (unsigned)tex_param[v0]);
            break;
        case 10u: // INPUT_SAMPLER
            if (v0 < 32u && samp_param[v0] >= 0) node_val[ni] = g_llvm.get_param(kfn, (unsigned)samp_param[v0]);
            break;
        case 2u: { // EARLY_RETURN
            if (nd->arg_count >= 1u && nd->args[0] < ni && node_val[nd->args[0]]) {
                LLVMValueRef cond = node_val[nd->args[0]];
                LLVMTypeRef cty = g_llvm.type_of(cond);
                if (cty && g_llvm.type_kind(cty) == LLVM_TK_INT && g_llvm.int_width(cty) > 1u) {
                    cond = g_llvm.build_icmp(bdr, 33u /* LLVMIntNE */, cond, g_llvm.const_null(cty), "");
                }
                LLVMBasicBlockRef ret_bb = g_llvm.append_bb_in_ctx(lctx, kfn, "early_ret");
                LLVMBasicBlockRef cont_bb = g_llvm.append_bb_in_ctx(lctx, kfn, "cont");
                g_llvm.build_cond_br(bdr, cond, ret_bb, cont_bb);
                g_llvm.pos_builder_at_end(bdr, ret_bb);
                g_llvm.build_ret_void(bdr);
                g_llvm.pos_builder_at_end(bdr, cont_bb);
            }
            break;
        }
        case 1u: // FUNCTION
        case 3u: { // FUNCTION_SPI
            LLVMValueRef cf = node_callee[ni];
            if (!cf) { build_ok = 0; break; }
            LLVMTypeRef cfty = g_llvm.global_val_ty(cf);
            unsigned npt = cfty ? g_llvm.count_param_tys(cfty) : 0u;
            if (npt > 64u) { build_ok = 0; break; }
            LLVMTypeRef ptys[64];
            if (npt > 0) g_llvm.get_param_tys(cfty, ptys);
            LLVMValueRef call_args[64];
            unsigned p = 0;
            for (unsigned ai = 0; ai < nd->arg_count; ++ai) {
                uint32_t arg_idx = nd->args[ai];
                if (arg_idx >= ni || !node_val[arg_idx] || p >= npt) { build_ok = 0; break; }
                LLVMValueRef av = node_val[arg_idx];
                LLVMTypeRef av_ty = g_llvm.type_of(av);
                // AIR flattens by-value struct arguments (e.g. coreimage::Sampler = {tex, samp, mat_ptr, coord})
                // into consecutive LLVM parameters of the callee.
                if (!node_deref[arg_idx] && av_ty && g_llvm.type_kind(av_ty) == LLVM_TK_STRUCT &&
                    av_ty != ptys[p] && g_llvm.build_extract_val) {
                    unsigned nfields = g_llvm.count_struct_elems(av_ty);
                    if (nfields > 1u && p + nfields <= npt) {
                        for (unsigned fi = 0; fi < nfields; ++fi) {
                            LLVMValueRef fv = g_llvm.build_extract_val(bdr, av, fi, "");
                            call_args[p] = stitch_adapt_arg(bdr, lctx, fv, ptys[p]);
                            p++;
                        }
                        continue;
                    }
                }
                if (node_deref[arg_idx]) {
                    av = stitch_load_typed(bdr, lctx, av, 0, ptys[p]);
                } else {
                    av = stitch_adapt_arg(bdr, lctx, av, ptys[p]);
                }
                call_args[p++] = av;
            }
            if (!build_ok || p != npt) { build_ok = 0; break; }
            node_val[ni] = g_llvm.build_call2(bdr, cfty, cf, call_args, npt, "");
            break;
        }
        default:
            break;
        }
    }
    if (build_ok) g_llvm.build_ret_void(bdr);
    if (bdr) g_llvm.builder_dispose(bdr);
    free(node_val);
    free(node_deref);
    free(node_callee);
    free(node_inferred_ty);
    free(fn_table);

    if (!build_ok) {
        g_llvm.mod_dispose(lmod);
        g_llvm.ctx_dispose(lctx);
        return -8;
    }

    // 4. Lower the synthesized module (inlining all stitched helpers!) and emit SPIR-V 1.3.
    AirBcModule bc;
    memset(&bc, 0, sizeof(bc));
    bc.entry_func_idx = UINT32_MAX;
    int rc = air_llvm_lower_module(&bc, lctx, lmod, graph_name, 1, NULL, NULL, NULL, 0, bindings, param_cnt);
    if (rc != 0) return rc;
    rc = air_spirv_emit(out, &bc, AIR_FUNC_KERNEL, graph_name);
    air_bc_destroy(&bc);
    return rc;
}

static uint32_t refl_msl_type_to_mtl_data_type(const char *s, unsigned len) {
    if (!s || !len) return 0u;
    if (len == 5 && memcmp(s, "float", 5) == 0) return 3u;
    if (len == 6 && memcmp(s, "float2", 6) == 0) return 4u;
    if (len == 6 && memcmp(s, "float3", 6) == 0) return 5u;
    if (len == 6 && memcmp(s, "float4", 6) == 0) return 6u;
    if (len == 8 && memcmp(s, "float2x2", 8) == 0) return 7u;
    if (len == 8 && memcmp(s, "float3x3", 8) == 0) return 11u;
    if (len == 8 && memcmp(s, "float4x4", 8) == 0) return 15u;
    if (len == 4 && memcmp(s, "half", 4) == 0) return 16u;
    if (len == 5 && memcmp(s, "half2", 5) == 0) return 17u;
    if (len == 5 && memcmp(s, "half3", 5) == 0) return 18u;
    if (len == 5 && memcmp(s, "half4", 5) == 0) return 19u;
    if (len == 3 && memcmp(s, "int", 3) == 0) return 29u;
    if (len == 4 && memcmp(s, "int2", 4) == 0) return 30u;
    if (len == 4 && memcmp(s, "int3", 4) == 0) return 31u;
    if (len == 4 && memcmp(s, "int4", 4) == 0) return 32u;
    if (len == 4 && memcmp(s, "uint", 4) == 0) return 33u;
    if (len == 5 && memcmp(s, "uint2", 5) == 0) return 34u;
    if (len == 5 && memcmp(s, "uint3", 5) == 0) return 35u;
    if (len == 5 && memcmp(s, "uint4", 5) == 0) return 36u;
    if (len == 5 && memcmp(s, "short", 5) == 0) return 37u;
    if (len == 6 && memcmp(s, "ushort", 6) == 0) return 41u;
    if (len == 4 && memcmp(s, "char", 4) == 0) return 45u;
    if (len == 5 && memcmp(s, "uchar", 5) == 0) return 49u;
    if (len == 4 && memcmp(s, "bool", 4) == 0) return 53u;
    return 1u; // MTLDataTypeStruct fallback
}

static uint32_t refl_air_type_md_to_mtl_data_type(LLVMValueRef tmd) {
    if (!tmd || g_llvm.is_const(tmd)) return 0u;
    unsigned n = g_llvm.md_node_num(tmd);
    if (n == 0 || n > 16) return 0u;
    LLVMValueRef ops[16];
    g_llvm.md_node_ops(tmd, ops);
    if (!ops[0] || g_llvm.is_const(ops[0])) return 0u;
    unsigned kl = 0;
    const char *ks = g_llvm.md_string(ops[0], &kl);
    if (!ks) return 0u;
    if (kl == 14 && memcmp(ks, "air.float_type", 14) == 0 && n >= 2 && ops[1] && g_llvm.is_const(ops[1])) {
        uint32_t sz = (uint32_t)g_llvm.const_int_zext(ops[1]);
        return (sz == 2u) ? 16u : 3u; // Half : Float
    }
    if (kl == 12 && memcmp(ks, "air.int_type", 12) == 0 && n >= 2 && ops[1] && g_llvm.is_const(ops[1])) {
        uint32_t sz = (uint32_t)g_llvm.const_int_zext(ops[1]);
        int is_signed = (n >= 4 && ops[3] && g_llvm.is_const(ops[3])) ? (g_llvm.const_int_zext(ops[3]) != 0) : 1;
        if (sz == 1u) return is_signed ? 45u : 49u;
        if (sz == 2u) return is_signed ? 37u : 41u;
        return is_signed ? 29u : 33u;
    }
    if (kl == 13 && memcmp(ks, "air.bool_type", 13) == 0) return 53u;
    if (kl == 15 && memcmp(ks, "air.vector_type", 15) == 0 && n >= 6 && ops[4] && ops[5] && g_llvm.is_const(ops[5])) {
        uint32_t base = refl_air_type_md_to_mtl_data_type(ops[4]);
        uint32_t cnt = (uint32_t)g_llvm.const_int_zext(ops[5]);
        if (base != 0u && cnt >= 2u && cnt <= 4u) return base + (cnt - 1u);
        return base;
    }
    if (kl == 15 && memcmp(ks, "air.struct_type", 15) == 0) return 1u; // MTLDataTypeStruct
    if (kl == 18 && memcmp(ks, "air.stitching_type", 18) == 0 && n >= 2 && ops[1]) {
        return refl_air_type_md_to_mtl_data_type(ops[1]);
    }
    return 0u;
}

int air_llvm_extract_func_reflection(const AirMtlb *lib, const char *name,
                                     void *out_buf, size_t out_cap, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!lib || !name || !out_buf || out_cap < 4u || !air_llvm_available()) return -1;
    const AirMtlbFunction *fn = air_mtlb_find(lib, name);
    if (!fn || fn->bitcode_offset > lib->slice_size || fn->bitcode_size > lib->slice_size - fn->bitcode_offset ||
        fn->bitcode_size < 16u) return -2;

    LLVMContextRef lctx = g_llvm.ctx_create();
    if (!lctx) return -3;
    LLVMMemoryBufferRef mb = g_llvm.mb_create((const char *)(lib->slice + fn->bitcode_offset),
                                              (size_t)fn->bitcode_size, name, 0);
    if (!mb) { g_llvm.ctx_dispose(lctx); return -4; }
    LLVMModuleRef lmod = NULL;
    int prc = g_llvm.parse_bc2(lctx, mb, &lmod);
    g_llvm.mb_dispose(mb);
    if (prc != 0 || !lmod) { g_llvm.ctx_dispose(lctx); return -5; }

    typedef struct {
        uint32_t offset;
        uint32_t data_type;
        uint32_t array_length;
        uint32_t _pad;
        char name[64];
    } ReflMem;
    typedef struct {
        uint32_t kind;
        uint32_t index;
        uint32_t data_size;
        uint32_t align;
        uint32_t access;
        uint32_t data_type;
        uint32_t tex_type;
        uint32_t tex_data_type;
        uint32_t member_count;
        uint32_t _pad;
        char name[64];
        char struct_name[64];
    } ReflArg;

    uint8_t *dst = (uint8_t *)out_buf;
    size_t pos = 4u;
    uint32_t arg_cnt = 0u;
    uint32_t ret_data_type = 0u;
    static const char *const kMdNames[6] = {
        "air.vertex", "air.fragment", "air.kernel",
        "air.visible", "air.stitchable", "air.cikernel"
    };
    for (int mi = 0; mi < 6; ++mi) {
        int is_vis = (mi >= 3);
        unsigned nent = g_llvm.named_md_num(lmod, kMdNames[mi]);
        if (nent == 0 || nent > 16) continue;
        LLVMValueRef entries[16];
        g_llvm.named_md_ops(lmod, kMdNames[mi], entries);
        for (unsigned ei = 0; ei < nent; ++ei) {
            if (!entries[ei]) continue;
            unsigned nops = g_llvm.md_node_num(entries[ei]);
            if (nops < 3 || nops > 16) continue;
            LLVMValueRef eops[16];
            g_llvm.md_node_ops(entries[ei], eops);
            if (!eops[0] || !eops[2]) continue;
            size_t fnlen = 0;
            const char *fstr = g_llvm.val_name2(eops[0], &fnlen);
            if (fstr && fnlen > 0 && strcmp(fstr, name) != 0 && nent > 1) continue;

            // If visible/stitchable function has air.stitching_info in eops[3], parse it directly
            // so struct-by-value arguments (e.g. coreimage::Destination _dst) preserve their struct layout.
            if (is_vis && nops >= 4 && eops[3] && !g_llvm.is_const(eops[3])) {
                unsigned sin = g_llvm.md_node_num(eops[3]);
                if (sin >= 2 && sin <= 64) {
                    LLVMValueRef sops[64];
                    g_llvm.md_node_ops(eops[3], sops);
                    unsigned tagl = 0;
                    const char *tags = (sops[0] && !g_llvm.is_const(sops[0])) ? g_llvm.md_string(sops[0], &tagl) : NULL;
                    if (tags && tagl == 18 && memcmp(tags, "air.stitching_info", 18) == 0) {
                        uint32_t rdt = refl_air_type_md_to_mtl_data_type(sops[1]);
                        if (rdt != 0u) ret_data_type = rdt;
                        for (unsigned si = 2; si < sin; ++si) {
                            if (!sops[si] || g_llvm.is_const(sops[si])) continue;
                            unsigned an = g_llvm.md_node_num(sops[si]);
                            if (an < 3 || an > 8) continue;
                            LLVMValueRef aops[8];
                            g_llvm.md_node_ops(sops[si], aops);
                            unsigned atl = 0, anl = 0;
                            const char *ats = (aops[0] && !g_llvm.is_const(aops[0])) ? g_llvm.md_string(aops[0], &atl) : NULL;
                            const char *ans = (aops[2] && !g_llvm.is_const(aops[2])) ? g_llvm.md_string(aops[2], &anl) : NULL;
                            if (!ats || atl != 22 || memcmp(ats, "air.stitching_argument", 22) != 0 || !ans || anl == 0) continue;
                            ReflArg ra;
                            memset(&ra, 0, sizeof(ra));
                            ra.index = 0u;
                            ra.align = 4u;
                            ra.data_type = refl_air_type_md_to_mtl_data_type(aops[1]);
                            ra.kind = (ra.data_type == 1u) ? 29u : 18u; // MTLBindingTypeStruct(29) / Value(18)
                            size_t cp = anl < sizeof(ra.name) - 1 ? anl : sizeof(ra.name) - 1;
                            memcpy(ra.name, ans, cp);
                            ra.name[cp] = '\0';
                            ReflMem mems[64];
                            uint32_t mcnt = 0u;
                            if (ra.data_type == 1u && aops[1] && !g_llvm.is_const(aops[1])) {
                                unsigned stn = g_llvm.md_node_num(aops[1]);
                                LLVMValueRef stops[8];
                                if (stn >= 2 && stn <= 8) {
                                    g_llvm.md_node_ops(aops[1], stops);
                                    LLVMValueRef st_ty = stops[1];
                                    unsigned srn = (st_ty && !g_llvm.is_const(st_ty)) ? g_llvm.md_node_num(st_ty) : 0;
                                    if (srn >= 6 && srn <= 16) {
                                        LLVMValueRef srops[16];
                                        g_llvm.md_node_ops(st_ty, srops);
                                        if (srops[4] && !g_llvm.is_const(srops[4])) {
                                            unsigned stnl = 0;
                                            const char *stns = g_llvm.md_string(srops[4], &stnl);
                                            if (stns && stnl > 0) {
                                                size_t scp = stnl < sizeof(ra.struct_name) - 1 ? stnl : sizeof(ra.struct_name) - 1;
                                                memcpy(ra.struct_name, stns, scp);
                                                ra.struct_name[scp] = '\0';
                                            }
                                        }
                                        LLVMValueRef flds = srops[5];
                                        unsigned fn_cnt = (flds && !g_llvm.is_const(flds)) ? g_llvm.md_node_num(flds) : 0;
                                        if (fn_cnt > 0 && fn_cnt <= 64) {
                                            LLVMValueRef fops[64];
                                            g_llvm.md_node_ops(flds, fops);
                                            for (unsigned fi = 0; fi < fn_cnt && mcnt < 64u; ++fi) {
                                                if (!fops[fi] || g_llvm.is_const(fops[fi])) continue;
                                                unsigned rn2 = g_llvm.md_node_num(fops[fi]);
                                                if (rn2 < 5 || rn2 > 8) continue;
                                                LLVMValueRef rfops[8];
                                                g_llvm.md_node_ops(fops[fi], rfops);
                                                unsigned rfl = 0, fnl = 0;
                                                const char *rfs = (rfops[0] && !g_llvm.is_const(rfops[0])) ? g_llvm.md_string(rfops[0], &rfl) : NULL;
                                                const char *fns = (rfops[4] && !g_llvm.is_const(rfops[4])) ? g_llvm.md_string(rfops[4], &fnl) : NULL;
                                                if (!rfs || rfl != 16 || memcmp(rfs, "air.record_field", 16) != 0 || !fns || fnl == 0) continue;
                                                ReflMem *rm = &mems[mcnt++];
                                                memset(rm, 0, sizeof(*rm));
                                                rm->offset = (rfops[1] && g_llvm.is_const(rfops[1])) ? (uint32_t)g_llvm.const_int_zext(rfops[1]) : 0u;
                                                rm->data_type = refl_air_type_md_to_mtl_data_type(rfops[3]);
                                                size_t fcp = fnl < sizeof(rm->name) - 1 ? fnl : sizeof(rm->name) - 1;
                                                memcpy(rm->name, fns, fcp);
                                                rm->name[fcp] = '\0';
                                            }
                                        }
                                    }
                                }
                            }
                            ra.member_count = mcnt;
                            size_t need = sizeof(ra) + (size_t)mcnt * sizeof(ReflMem);
                            if (pos + need > out_cap) break;
                            memcpy(dst + pos, &ra, sizeof(ra));
                            pos += sizeof(ra);
                            if (mcnt > 0) {
                                memcpy(dst + pos, mems, (size_t)mcnt * sizeof(ReflMem));
                                pos += (size_t)mcnt * sizeof(ReflMem);
                            }
                            arg_cnt++;
                        }
                        if (arg_cnt > 0) break;
                    }
                }
            }

            // Extract return dataType from eops[1] for visible/stitchable functions.
            if (is_vis && eops[1]) {
                unsigned rn = g_llvm.md_node_num(eops[1]);
                if (rn > 0 && rn <= 32) {
                    LLVMValueRef rops[32];
                    g_llvm.md_node_ops(eops[1], rops);
                    for (unsigned ri = 0; ri < rn; ++ri) {
                        if (!rops[ri] || g_llvm.is_const(rops[ri])) continue;
                        unsigned rlen = 0;
                        const char *rs = g_llvm.md_string(rops[ri], &rlen);
                        if (rs && rlen == 17 && memcmp(rs, "air.arg_type_name", 17) == 0 &&
                            ri + 1u < rn && rops[ri + 1u]) {
                            unsigned tl = 0;
                            const char *tn = g_llvm.md_string(rops[ri + 1u], &tl);
                            if (tn && tl > 0) ret_data_type = refl_msl_type_to_mtl_data_type(tn, tl);
                        } else if (rs && rlen == 10 && memcmp(rs, "air.render", 10) == 0) {
                            // ignore
                        }
                    }
                    if (ret_data_type == 0u && rn == 1u && rops[0] && !g_llvm.is_const(rops[0])) {
                        // Some AIR emitters nest the return tuple inside a 1-element MDNode.
                        unsigned sn = g_llvm.md_node_num(rops[0]);
                        if (sn > 0 && sn <= 32) {
                            LLVMValueRef sops[32];
                            g_llvm.md_node_ops(rops[0], sops);
                            for (unsigned si = 0; si < sn; ++si) {
                                if (!sops[si] || g_llvm.is_const(sops[si])) continue;
                                unsigned sl = 0;
                                const char *ss = g_llvm.md_string(sops[si], &sl);
                                if (ss && sl == 17 && memcmp(ss, "air.arg_type_name", 17) == 0 &&
                                    si + 1u < sn && sops[si + 1u]) {
                                    unsigned tl = 0;
                                    const char *tn = g_llvm.md_string(sops[si + 1u], &tl);
                                    if (tn && tl > 0) ret_data_type = refl_msl_type_to_mtl_data_type(tn, tl);
                                }
                            }
                        }
                    }
                }
            }

            unsigned nin = g_llvm.md_node_num(eops[2]);
            if (nin == 0 || nin > 64) continue;
            LLVMValueRef inops[64];
            g_llvm.md_node_ops(eops[2], inops);
            for (unsigned pi = 0; pi < nin; ++pi) {
                if (!inops[pi]) continue;
                unsigned pn = g_llvm.md_node_num(inops[pi]);
                if (pn == 0 || pn > 64) continue;
                LLVMValueRef pops[64];
                g_llvm.md_node_ops(inops[pi], pops);
                int has_res = 0;
                ReflArg ra;
                memset(&ra, 0, sizeof(ra));
                ra.align = 4u;
                ra.tex_type = 2u;      // MTLTextureType2D
                ra.tex_data_type = 3u; // MTLDataTypeFloat
                if (is_vis) {
                    ra.kind = 0xFFFFFFFFu; // value argument (non-buffer/texture/sampler)
                    ra.index = pi;
                }
                LLVMValueRef struct_md = NULL;
                for (unsigned j = 0; j < pn; ++j) {
                    if (!pops[j] || g_llvm.is_const(pops[j])) continue;
                    unsigned slen = 0;
                    const char *s = g_llvm.md_string(pops[j], &slen);
                    if (!s) continue;
                    int has_u = (j + 1u < pn && pops[j + 1u] && g_llvm.is_const(pops[j + 1u]));
                    uint32_t next_u = has_u ? (uint32_t)g_llvm.const_int_zext(pops[j + 1u]) : 0u;
                    if (slen == 10 && memcmp(s, "air.buffer", 10) == 0) {
                        ra.kind = 0u; has_res = 1;
                    } else if (slen == 11 && memcmp(s, "air.texture", 11) == 0) {
                        ra.kind = 2u; has_res = 1;
                    } else if (slen == 11 && memcmp(s, "air.sampler", 11) == 0) {
                        ra.kind = 3u; has_res = 1;
                    } else if (slen == 18 && memcmp(s, "air.location_index", 18) == 0 && has_u) {
                        ra.index = next_u;
                    } else if (slen == 17 && memcmp(s, "air.arg_type_size", 17) == 0 && has_u) {
                        ra.data_size = next_u;
                    } else if (slen == 15 && memcmp(s, "air.buffer_size", 15) == 0 && has_u && ra.data_size == 0u) {
                        ra.data_size = next_u;
                    } else if (slen == 23 && memcmp(s, "air.arg_type_align_size", 23) == 0 && has_u) {
                        ra.align = next_u ? next_u : 4u;
                    } else if (slen == 9 && memcmp(s, "air.write", 9) == 0) {
                        ra.access = 2u;
                    } else if (slen == 14 && memcmp(s, "air.read_write", 14) == 0) {
                        ra.access = 1u;
                    } else if (slen == 20 && memcmp(s, "air.struct_type_info", 20) == 0 && j + 1u < pn && pops[j + 1u]) {
                        struct_md = pops[j + 1u];
                        ra.data_type = 1u; // MTLDataTypeStruct
                    } else if (slen == 12 && memcmp(s, "air.arg_name", 12) == 0 && j + 1u < pn && pops[j + 1u]) {
                        unsigned nlen = 0;
                        const char *an = g_llvm.md_string(pops[j + 1u], &nlen);
                        if (an && nlen > 0) {
                            size_t cp = nlen < sizeof(ra.name) - 1 ? nlen : sizeof(ra.name) - 1;
                            memcpy(ra.name, an, cp);
                            ra.name[cp] = '\0';
                        }
                    } else if (slen == 17 && memcmp(s, "air.arg_type_name", 17) == 0 && j + 1u < pn && pops[j + 1u]) {
                        unsigned tlen = 0;
                        const char *tn = g_llvm.md_string(pops[j + 1u], &tlen);
                        if (tn && tlen > 0) {
                            if ((ra.kind == 0u || ra.kind == 0xFFFFFFFFu) && ra.data_type == 0u)
                                ra.data_type = refl_msl_type_to_mtl_data_type(tn, tlen);
                            if (ra.kind == 2u) {
                                if (strstr(tn, "2d_array")) ra.tex_type = 3u;
                                else if (strstr(tn, "cube_array")) ra.tex_type = 6u;
                                else if (strstr(tn, "cube")) ra.tex_type = 5u;
                                else if (strstr(tn, "3d")) ra.tex_type = 7u;
                                else if (strstr(tn, "1d")) ra.tex_type = 0u;
                                if (strstr(tn, "half")) ra.tex_data_type = 16u;
                                else if (strstr(tn, "ushort")) ra.tex_data_type = 41u;
                                else if (strstr(tn, "uint")) ra.tex_data_type = 33u;
                                else if (strstr(tn, "int")) ra.tex_data_type = 29u;
                            }
                        }
                    }
                }
                if ((!has_res && !is_vis) || !ra.name[0]) continue;
                ReflMem mems[96];
                uint32_t mcnt = 0u;
                if (struct_md && (ra.kind == 0u || ra.kind == 0xFFFFFFFFu)) {
                    unsigned sn = g_llvm.md_node_num(struct_md);
                    if (sn > 0 && sn <= 512) {
                        LLVMValueRef *sops = (LLVMValueRef *)malloc(sn * sizeof(LLVMValueRef));
                        if (sops) {
                            g_llvm.md_node_ops(struct_md, sops);
                            for (unsigned k = 0; k + 4u < sn && mcnt < 96u; ++k) {
                                if (sops[k] && g_llvm.is_const(sops[k]) &&
                                    sops[k + 1u] && g_llvm.is_const(sops[k + 1u]) &&
                                    sops[k + 2u] && g_llvm.is_const(sops[k + 2u]) &&
                                    sops[k + 3u] && !g_llvm.is_const(sops[k + 3u]) &&
                                    sops[k + 4u] && !g_llvm.is_const(sops[k + 4u])) {
                                    unsigned tl = 0, nl = 0;
                                    const char *ts = g_llvm.md_string(sops[k + 3u], &tl);
                                    const char *ns = g_llvm.md_string(sops[k + 4u], &nl);
                                    if (ts && ns && nl > 0 && !(tl >= 4 && memcmp(ts, "air.", 4) == 0) &&
                                        !(nl >= 4 && memcmp(ns, "air.", 4) == 0)) {
                                        ReflMem *rm = &mems[mcnt++];
                                        memset(rm, 0, sizeof(*rm));
                                        rm->offset = (uint32_t)g_llvm.const_int_zext(sops[k]);
                                        rm->data_type = refl_msl_type_to_mtl_data_type(ts, tl);
                                        size_t cp = nl < sizeof(rm->name) - 1 ? nl : sizeof(rm->name) - 1;
                                        memcpy(rm->name, ns, cp);
                                        rm->name[cp] = '\0';
                                        k += 4u;
                                    }
                                }
                            }
                            free(sops);
                        }
                    }
                }
                ra.member_count = mcnt;
                size_t need = sizeof(ra) + (size_t)mcnt * sizeof(ReflMem);
                if (pos + need > out_cap) break;
                memcpy(dst + pos, &ra, sizeof(ra));
                pos += sizeof(ra);
                if (mcnt > 0) {
                    memcpy(dst + pos, mems, (size_t)mcnt * sizeof(ReflMem));
                    pos += (size_t)mcnt * sizeof(ReflMem);
                }
                arg_cnt++;
            }
            if (arg_cnt > 0) break;
        }
        if (arg_cnt > 0) break;
    }

    uint32_t hdr = (arg_cnt & 0xFFFFu) | ((ret_data_type & 0xFFFFu) << 16);
    memcpy(dst, &hdr, 4u);
    if (out_len) *out_len = pos;
    g_llvm.mod_dispose(lmod);
    g_llvm.ctx_dispose(lctx);
    return 0;
}

#ifndef VMIA_CORE_GPU_AIR_SPIRV_H
#define VMIA_CORE_GPU_AIR_SPIRV_H

#include <stddef.h>
#include <stdint.h>

// Pure standard C (zero LLVM, zero host headers) Apple Metal metallib (MTLB / Fat 0xCAFEBABE)
// container parser, LLVM Bitcode (AIR) decoder, and AIR -> SPIR-V 1.3 translator.

typedef enum {
    AIR_FUNC_VERTEX = 0,
    AIR_FUNC_FRAGMENT = 1,
    AIR_FUNC_KERNEL = 2,
    AIR_FUNC_UNQUALIFIED = 3,
    AIR_FUNC_VISIBLE = 4,
    AIR_FUNC_EXTERN = 5,
    AIR_FUNC_INTERSECTION = 6,
    AIR_FUNC_MESH = 7,
    AIR_FUNC_OBJECT = 8,
    AIR_FUNC_UNKNOWN = 255,
} AirFuncType;

typedef struct {
    char *name;
    AirFuncType type;
    uint64_t bitcode_offset; // relative to MTLB slice start
    uint64_t bitcode_size;
    uint16_t air_major;
    uint16_t air_minor;
    uint16_t lang_major;
    uint16_t lang_minor;
} AirMtlbFunction;

typedef struct {
    uint8_t *owned_buf; // NULL if borrowing caller buffer
    const uint8_t *slice;
    size_t slice_size;
    uint64_t bitcode_base; // relative to slice
    uint64_t bitcode_total;
    AirMtlbFunction *funcs;
    size_t func_count;
} AirMtlb;

// Parse a raw MTLB or Fat (0xCAFEBABE) metallib buffer.
// If copy_buf != 0, makes an owned copy of the selected MTLB slice so caller may free data.
// Returns 0 on success, <0 on malformed/unsupported input.
int air_mtlb_parse(AirMtlb *out, const void *data, size_t size, int copy_buf);
void air_mtlb_destroy(AirMtlb *lib);
const AirMtlbFunction *air_mtlb_find(const AirMtlb *lib, const char *name);

// Decoded LLVM Bitcode (AIR) module representation.
typedef enum {
    AIR_TY_VOID = 0,
    AIR_TY_HALF = 1,
    AIR_TY_FLOAT = 2,
    AIR_TY_DOUBLE = 3,
    AIR_TY_INT = 4,      // bitwidth in `bits` (1, 8, 16, 32, 64)
    AIR_TY_PTR = 5,      // elem_type, addrspace in `bits`
    AIR_TY_VEC = 6,      // elem_type, lane count in `count`
    AIR_TY_ARRAY = 7,    // elem_type, length in `count`
    AIR_TY_STRUCT = 8,   // field_types[0..count-1], optional name
    AIR_TY_FUNC = 9,     // ret_type in `elem_type`, param_types[0..count-1]
    AIR_TY_METADATA = 10,
    AIR_TY_LABEL = 11,
    AIR_TY_OPAQUE = 12,
} AirTypeKind;

typedef struct {
    AirTypeKind kind;
    uint32_t bits;      // INT bitwidth, or PTR address space
    uint32_t count;     // VEC/ARRAY/STRUCT/FUNC element or param count
    uint32_t elem_type; // VEC/ARRAY/PTR element type index, or FUNC return type index
    uint32_t *subtypes; // STRUCT fields or FUNC param types
    char *name;         // STRUCT name (e.g. "struct._texture_2d_t")
} AirType;

typedef enum {
    AIR_OP_NOP = 0,
    AIR_OP_BINOP = 1,
    AIR_OP_CAST = 2,
    AIR_OP_CMP = 3,
    AIR_OP_SELECT = 4,
    AIR_OP_EXTRACTVAL = 5,
    AIR_OP_INSERTVAL = 6,
    AIR_OP_EXTRACTELT = 7,
    AIR_OP_INSERTELT = 8,
    AIR_OP_SHUFFLEVEC = 9,
    AIR_OP_LOAD = 10,
    AIR_OP_STORE = 11,
    AIR_OP_GEP = 12,
    AIR_OP_ALLOCA = 13,
    AIR_OP_CALL = 14,
    AIR_OP_BR = 15,
    AIR_OP_RET = 16,
    AIR_OP_PHI = 17,
    AIR_OP_UNOP = 18,
    AIR_OP_SWITCH = 19,
} AirOpcode;

typedef struct {
    AirOpcode op;
    uint32_t subop;
    uint32_t type_idx;
    uint32_t bb_idx;
    uint32_t ssa_id;          // exact LLVM SSA value ID (UINT32_MAX for void instructions)
    uint32_t callee_func_idx; // for AIR_OP_CALL (index into mod->funcs, UINT32_MAX if indirect)
    uint32_t ops[12];
    uint32_t op_count;
    uint32_t gep_const_bytes; // for AIR_OP_GEP (subop=1): constant byte offset folded from struct/const indices
    uint32_t gep_strides[7];  // for AIR_OP_GEP (subop=1): byte stride for each dynamic index ops[1..7] (0 if folded)
    int32_t shuf_mask[4];     // for AIR_OP_SHUFFLEVEC (subop=2..4): exact LLVM shuffle mask lane indices
    uint32_t *switch_vals;    // for AIR_OP_SWITCH: case integer values [0..switch_count-1]
    uint32_t *switch_bbs;     // for AIR_OP_SWITCH: case target BB indices [0..switch_count-1]
    uint32_t switch_count;
    uint32_t *phi_vals;       // for AIR_OP_PHI: incoming SSA value IDs [0..phi_count-1] (unlimited)
    uint32_t *phi_bbs;        // for AIR_OP_PHI: incoming predecessor BB indices [0..phi_count-1]
    uint32_t phi_count;
} AirInst;

typedef struct {
    uint32_t type_idx;
    uint8_t is_float;
    uint8_t is_raw_bits;      // 1 = vec_bits[0..vec_len-1] hold raw 32-bit int bit patterns (not f32)
    uint8_t is_null;
    uint8_t is_undef;
    uint8_t vec_len;          // 0 = scalar, 2..4 = float vector constant (lanes in vec_bits[0..vec_len-1])
    uint8_t is_tg_gep;        // 1 = constant GEP into addrspace(3) threadgroup global array
    uint8_t tg_idx;           // index into mod->tg_global_*
    uint32_t tg_elem;         // constant element index inside the threadgroup array
    uint64_t bits;            // raw integer or IEEE754 float/half bits
    uint32_t vec_bits[4];     // IEEE754 f32 lane bits when vec_len >= 2
} AirConst;

typedef struct {
    char *name;
    uint32_t func_type_idx;
    uint8_t is_proto; // 1 = declaration (e.g. air.* intrinsic), 0 = definition
} AirBcFuncDecl;

typedef enum {
    AIR_BIND_BUFFER = 0,
    AIR_BIND_TEXTURE_2D = 1,
    AIR_BIND_TEXTURE_CUBE = 2,
    AIR_BIND_SAMPLER = 3,
    AIR_BIND_VERTEX_INPUT = 4,
    AIR_BIND_VERTEX_OUTPUT = 5,
    AIR_BIND_FRAGMENT_INPUT = 6,
    AIR_BIND_POSITION_OUT = 7,
    AIR_BIND_COLOR_OUT = 8,
    AIR_BIND_STORAGE_IMAGE_2D = 9,
    AIR_BIND_VERTEX_ID = 10,
    AIR_BIND_INSTANCE_ID = 11,
    AIR_BIND_GLOBAL_INVOCATION_ID = 12,
    AIR_BIND_FRONT_FACING = 13,
    AIR_BIND_COLOR_IN = 14,
    AIR_BIND_LOCAL_INVOCATION_ID = 15,
    AIR_BIND_WORKGROUP_ID = 16,
    AIR_BIND_LOCAL_INVOCATION_INDEX = 17,
    AIR_BIND_POINT_SIZE_OUT = 18,
    AIR_BIND_THREADGROUP_MEM = 19,
    AIR_BIND_SUBGROUP_SIZE = 20,
    AIR_BIND_SUBGROUP_LOCAL_ID = 21,
    AIR_BIND_SUBGROUP_ID = 22,
    AIR_BIND_POINT_COORD = 23,
    AIR_BIND_CLIP_DISTANCE_OUT = 24,
    AIR_BIND_FRAG_DEPTH_OUT = 25,
    AIR_BIND_WORKGROUP_SIZE = 26,
    AIR_BIND_NUM_WORKGROUPS = 27,
    AIR_BIND_THREADS_PER_GRID = 28,
    AIR_BIND_SAMPLE_ID = 29,
    AIR_BIND_SAMPLE_MASK_OUT = 30,
    AIR_BIND_BASE_INSTANCE = 31,
    AIR_BIND_SAMPLE_MASK_IN = 32,
    AIR_BIND_BASE_VERTEX = 33,
    AIR_BIND_RENDER_TARGET_ARRAY_INDEX = 34,
    AIR_BIND_VIEWPORT_ARRAY_INDEX = 35,
    AIR_BIND_AMP_ID = 36,
    AIR_BIND_POSITION_IN_PATCH = 37,
    AIR_BIND_PATCH_ID = 38,
    AIR_BIND_BARYCENTRIC_COORD = 39,
    AIR_BIND_PATCH_CP_INPUT = 39,
    AIR_BIND_PRIMITIVE_ID = 40,
} AirBindingKind;

typedef struct {
    AirBindingKind kind;
    uint32_t arg_index;      // entry function parameter index (or UINT32_MAX for outputs)
    uint32_t location_index; // Metal [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] / [[attribute(N)]] / [[color(N)]]
    uint32_t buffer_size;    // from air.buffer_size (bytes, 0 if unsized)
    uint32_t addr_space;     // 1 = device (SSBO), 2 = constant (UBO)
    uint8_t is_flat;         // 1 if decorated with "air.flat" interpolation
    uint8_t is_noperspective;// 1 if decorated with "air.no_perspective" interpolation
    uint8_t is_signed_int;   // 1 if air.arg_type_name is signed integer (int/short/char[2..4])
    uint8_t dual_src_index;  // 1 if [[color(0), index(1)]] dual-source blend output
    uint8_t clip_count;      // array length for [[clip_distance]]
    char name[64];
} AirBindingDesc;

typedef enum {
    AIR_ARG_CONST = 0,
    AIR_ARG_BUFFER = 1,
    AIR_ARG_TEXTURE = 2,
    AIR_ARG_SAMPLER = 3,
} AirArgFieldKind;

typedef struct {
    uint32_t buf_slot;      // parent [[buffer(N)]] slot of the air.indirect_buffer
    uint32_t arg_index;     // entry function parameter index of the air.indirect_buffer
    uint32_t field_id;      // Metal [[id(K)]] index
    uint32_t byte_offset;   // byte offset inside the argument buffer struct
    uint32_t byte_size;     // byte size of field
    uint8_t kind;           // AirArgFieldKind
    uint8_t is_cube;        // 1 if texturecube
    uint8_t is_depth;       // 1 if depth texture
    uint8_t is_storage;     // 1 if write/read_write texture
    uint8_t is_array;       // 1 if texture2d_array / texturecube_array
    uint8_t is_3d;          // 1 if texture3d
    uint8_t is_uint;        // 1 if texture<uint>
    uint8_t is_sint;        // 1 if texture<int>
} AirArgBufField;

typedef struct {
    uint32_t ssa_id;    // global SSA ID representing the function constant pointer
    uint32_t const_id;  // Metal [[function_constant(N)]] index N
    uint32_t type_idx;  // AirType index of the constant value
} AirFuncConstGlobal;

typedef struct {
    AirType *types;
    size_t type_count;
    AirBcFuncDecl *funcs;
    size_t func_count;
    AirConst *consts;
    size_t const_count;
    AirInst *insts;
    size_t inst_count;
    AirBindingDesc bindings[64];
    uint32_t binding_count;
    AirArgBufField argbuf_fields[64];
    uint32_t argbuf_field_count;
    AirFuncConstGlobal func_consts[128];
    uint32_t func_const_count;
    uint32_t inline_sampler_ssas[32]; // SSA IDs of constexpr @__air_sampler_state* globals
    uint64_t inline_sampler_bits[32]; // low 64-bit state word of each @__air_sampler_state* global
    uint32_t inline_sampler_count;
    uint32_t tg_global_ssas[8];       // SSA IDs of addrspace(3) threadgroup shared arrays
    uint32_t tg_global_lens[8];       // total element count of each threadgroup array
    uint32_t tg_global_inner[8];      // inner dimension for 2D threadgroup arrays (0 for 1D)
    uint32_t tg_global_elem_tys[8];   // AirType index of each threadgroup array element
    uint32_t tg_global_count;
    uint32_t const_arr_ssas[16];      // SSA IDs of addrspace(2) constant global arrays (blur weights/offsets/LUTs)
    uint32_t const_arr_lens[16];      // element count (1..256)
    uint32_t const_arr_inner[16];     // inner dimension for 2D constant arrays (0 for 1D)
    uint8_t const_arr_comps[16];      // 1 = scalar, 2..4 = vector lanes per element
    uint8_t const_arr_is_int[16];     // 1 = u32 scalar elements, 0 = f32 scalar/vector elements
    uint32_t *const_arr_data[16];     // owned IEEE754 f32 or u32 bits (len * comps words)
    uint32_t const_arr_count;
    uint32_t global_val_base; // number of global values (globals + funcs) before module constants
    uint32_t func_arg_count;  // parameter count of entry function
    uint32_t param_types[32]; // AirType indices for entry function parameters
    uint32_t ret_type_idx;    // AirType index for entry function return type
    uint32_t num_bbs;
    uint32_t entry_func_idx; // index into funcs[] of the defined entry function (UINT32_MAX if none)
    uint32_t air_intrinsic_count;
    uint32_t llvm_intrinsic_count;
    uint8_t early_fragment_tests;
    uint8_t patch_type;              // 0 = none, 1 = triangle, 2 = quad (from !air.patch)
    uint8_t patch_cp_count;          // control points per patch (from !air.patch_control_point)
    uint8_t patch_cp_attr_count;     // number of [[stage_in]] patch_control_point<T> attributes
    uint8_t patch_cp_attr_locs[16];  // ordered Metal [[attribute(loc)]] for patch_control_point<T> fields
    uint8_t emit_bary_mask;          // VS only: bit 0 = persp Loc 14, bit 1 = nopersp Loc 15
} AirBcModule;

// Decode a single LLVM Bitcode module (raw BC\xc0\xde or 0x0B17C0DE wrapper).
// Returns 0 on success, <0 on malformed/unsupported input.
int air_bc_parse(AirBcModule *out, const void *bc_data, size_t bc_size);
void air_bc_destroy(AirBcModule *mod);

// Unified 3-Set Metal -> Vulkan ABI Contract (shared by Pure-C Backend A, Host LLVM Backend B, and gpu_vk.c).
//   Set 0 (VERTEX_BIT):   0..15 STORAGE_BUFFER, 16..31 SAMPLED_IMAGE, 32..39 SAMPLER
//   Set 1 (FRAGMENT_BIT): 0..15 STORAGE_BUFFER, 16..31 SAMPLED_IMAGE, 32..39 SAMPLER
//   Set 2 (COMPUTE_BIT):  0..15 STORAGE_BUFFER, 16..31 SAMPLED_IMAGE, 32..39 STORAGE_IMAGE, 40..47 SAMPLER
//   Push Constants (128B, ALL stages): VmiaVkPushConst (sub-alignment buffer word offsets + unnormalized sampler mask)
enum {
    VMIA_VK_SET_VERTEX = 0,
    VMIA_VK_SET_FRAGMENT = 1,
    VMIA_VK_SET_COMPUTE = 2,
    VMIA_VK_SET_COUNT = 3,

    VMIA_VK_MAX_BUFFERS = 16,
    VMIA_VK_MAX_TOTAL_BUFFERS = 32,
    VMIA_VK_MAX_TEXTURES = 16,
    VMIA_VK_MAX_STORAGE_IMAGES = 8,
    VMIA_VK_MAX_SAMPLERS = 8,

    VMIA_VK_BIND_BUF_BASE = 0,
    VMIA_VK_BIND_TEX_BASE = 16,
    VMIA_VK_BIND_SMP_BASE = 32,
    VMIA_VK_BIND_COMP_IMG_BASE = 32,
    VMIA_VK_BIND_COMP_SMP_BASE = 40,
    VMIA_VK_BIND_FRAG_IMG_BASE = 48,
    VMIA_VK_BIND_HI_BUF_BASE = 56,

    // Pitfall 7: SPIR-V SpecId convention for Metal [[function_constant(id)]]:
    //   SpecId = id                        -> constant value (uint32_t / float / bool)
    //   SpecId = VMIA_VK_SPEC_DEFINED_BASE + id -> VkBool32 (1 if provided in MTLFunctionConstantValues, 0 otherwise)
    VMIA_VK_SPEC_DEFINED_BASE = 10000,
};

// 128-byte Push Constant block (guaranteed minimum maxPushConstantsSize in Vulkan 1.1).
// Each stage's 16 buffer sub-alignment word offsets ((off - aligned_off) >> 2) are packed 2 per uint32_t
// (low 16 bits = even slot, high 16 bits = odd slot).
// unnorm_sampler_mask: bits 0..7 = VS samplers 0..7, bits 8..15 = FS samplers 0..7, bits 16..23 = CS samplers 0..7.
typedef struct {
    uint32_t v_sub_words[8];       // 32B: VS buffer(0..15) sub-alignment word offsets
    uint32_t f_sub_words[8];       // 32B: FS buffer(0..15) sub-alignment word offsets
    uint32_t c_sub_words[8];       // 32B: CS buffer(0..15) sub-alignment word offsets
    uint32_t unnorm_sampler_mask;  //  4B: 1 = coord::pixel (divide by textureSize), 0 = coord::normalized
    uint32_t flags;                //  4B: word 25 (active [[viewport_array_index]])
    uint32_t c_grid_size[3];       // 12B: CS [[threads_per_grid]] (words 26..28)
    uint32_t v_base_instance;      //  4B: VS [[base_instance]] (word 29)
    uint32_t v_base_vertex;        //  4B: VS [[base_vertex]] (word 30)
    uint32_t rt_array_layer;       //  4B: active [[render_target_array_index]] target layer (word 31)
} VmiaVkPushConst;

// SPIR-V binary output + reflection metadata for Vulkan / WebGPU pipeline creation.
typedef enum {
    AIR_RES_BUFFER = 0,
    AIR_RES_TEXTURE_2D = 1,
    AIR_RES_TEXTURE_CUBE = 2,
    AIR_RES_SAMPLER = 3,
    AIR_RES_STORAGE_IMAGE_2D = 4,
} AirResourceKind;

static inline uint32_t air_vk_stage_set(AirFuncType stage) {
    if (stage == AIR_FUNC_VERTEX) return VMIA_VK_SET_VERTEX;
    if (stage == AIR_FUNC_KERNEL) return VMIA_VK_SET_COMPUTE;
    return VMIA_VK_SET_FRAGMENT;
}

static inline uint32_t air_vk_tex_slot(uint32_t metal_index) {
    return (metal_index < 16u) ? metal_index : ((metal_index + (metal_index >> 4)) & 15u);
}

static inline uint32_t air_vk_buf_binding(uint32_t bslot) {
    return (bslot < 16u) ? (VMIA_VK_BIND_BUF_BASE + bslot)
                         : (VMIA_VK_BIND_HI_BUF_BASE + ((bslot - 16u) & 15u));
}

static inline uint32_t air_vk_binding(AirFuncType stage, AirResourceKind kind, uint32_t metal_index) {
    if (kind == AIR_RES_BUFFER) return VMIA_VK_BIND_BUF_BASE + (metal_index & 15u);
    if (kind == AIR_RES_TEXTURE_2D || kind == AIR_RES_TEXTURE_CUBE)
        return VMIA_VK_BIND_TEX_BASE + air_vk_tex_slot(metal_index);
    if (kind == AIR_RES_STORAGE_IMAGE_2D) {
        if (stage == AIR_FUNC_KERNEL) return VMIA_VK_BIND_COMP_IMG_BASE + (metal_index & 7u);
        if (stage == AIR_FUNC_FRAGMENT) return VMIA_VK_BIND_FRAG_IMG_BASE + (metal_index & 7u);
        return VMIA_VK_BIND_TEX_BASE + (metal_index & 15u);
    }
    if (kind == AIR_RES_SAMPLER) {
        return (stage == AIR_FUNC_KERNEL) ? (VMIA_VK_BIND_COMP_SMP_BASE + (metal_index & 7u))
                                          : (VMIA_VK_BIND_SMP_BASE + (metal_index & 7u));
    }
    return metal_index & 15u;
}

typedef struct {
    uint32_t set;
    uint32_t binding;
    AirResourceKind kind;
    uint32_t metal_index; // [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]]
} AirSpirvBinding;

typedef struct {
    uint8_t argbuf_buf_slot; // Metal [[buffer(N)]] slot holding the encoded argument buffer
    uint8_t kind;            // AirArgFieldKind (0=CONST, 1=BUFFER, 2=TEXTURE, 3=SAMPLER)
    uint8_t dst_slot;        // Allocated synthetic Vulkan descriptor slot in this stage
    uint8_t is_storage;      // 1 if storage image (write/read_write)
    uint32_t byte_offset;    // Byte offset inside the argument buffer
    uint32_t field_id;       // Metal [[id(K)]] index
    uint32_t byte_size;      // Byte size of field
} AirSpirvArgBufEntry;

typedef struct {
    uint32_t loc;            // SPIR-V Location assigned by air_vk_assign_varying_locations
    uint32_t var_id;         // SPIR-V OpVariable ID decorated with Location
    char name[32];           // Metal air.arg_name (empty for default unused slots)
} AirSpirvVarying;

typedef struct {
    uint32_t *words;
    size_t word_count;
    AirFuncType stage;
    char entry_name[128];
    AirSpirvBinding bindings[32];
    uint32_t binding_count;
    AirSpirvArgBufEntry argbuf_entries[32];
    uint32_t argbuf_entry_count;
    uint32_t argbuf_encoded_len[16];
    AirSpirvVarying varyings[16];
    uint8_t varying_count;
    uint32_t translated_insts;
    uint32_t lowered_intrinsics;
    uint32_t fallback_intrinsics;
    char fallback_names[4][48];        // deduplicated names of unrecognized air.* intrinsics
    uint8_t fallback_name_count;
    uint32_t inline_sampler_states[4]; // @__air_sampler_state low-16-bit flags for sampler slots 4..7
    uint8_t inline_sampler_mask;       // bit k (0..3) => slot (4 + k) is a constexpr inline sampler
    uint16_t cube_read_mask;           // bit s => texture slot s is a cube read via 2D_ARRAY view
    uint8_t frag_color_out_mask;       // bit c (0..3) => fragment shader declares color output Location c
    uint8_t dref_sampler_mask;         // bit s (0..7) => sampler slot s is used with OpImage*Dref* depth compare
    uint8_t has_vp_idx_out;            // 1 => vertex shader writes [[viewport_array_index]]
    uint8_t patch_type;                // 0 = none, 1 = triangle, 2 = quad
    uint8_t patch_cp_count;            // control points per patch
    uint8_t patch_cp_attr_count;       // number of [[stage_in]] patch_control_point<T> attributes
    uint8_t patch_cp_attr_locs[16];    // Metal [[attribute(loc)]] for each field in order
    uint8_t tile_imgblk_mask;          // bit c (0..3) => tile shader reads/writes imageblock [[color(c)]]
    uint8_t comp_stage_in_count;       // number of compute [[stage_in]] attributes
    uint8_t comp_stage_in_locs[16];    // Metal [[attribute(loc)]] for each compute [[stage_in]] param in order
    uint8_t has_barycentric;           // FS only: bit 0 = persp, bit 1 = nopersp [[barycentric_coord]]
} AirSpirvModule;

// Pitfall 3: Unified varying location assignment shared by Route A and Route B.
// Sorts non-position AIR_BIND_VERTEX_OUTPUT / AIR_BIND_FRAGMENT_INPUT deterministically by air.arg_name
// (or declaration order when unnamed) and assigns contiguous Vulkan locations 0, 1, 2, ...
void air_vk_assign_varying_locations(AirBindingDesc *bindings, uint32_t count);

// Translate a decoded AIR bitcode module into a valid Vulkan 1.1 / SPIR-V 1.3 binary.
// Returns 0 on success, <0 on error.
int air_spirv_emit(AirSpirvModule *out, const AirBcModule *mod, AirFuncType stage, const char *entry_name);

// Convenience: parse function `name` from `lib` and emit SPIR-V in one call.
int air_mtlb_translate_to_spirv(const AirMtlb *lib, const char *name, AirSpirvModule *out);

// Structural validator for generated SPIR-V (magic, version, bound, section order, instruction bounds).
// Returns 0 if valid, <0 with reason code if invalid.
int air_spirv_validate_basic(const uint32_t *words, size_t word_count);

void air_spirv_destroy(AirSpirvModule *spv);

#endif

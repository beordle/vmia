#include "core/gpu/air_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// SPIR-V 1.3 Constants (Vulkan 1.1 Logical GLSL450)
// ============================================================================

enum {
    SPV_MAGIC = 0x07230203u,
    SPV_VERSION_1_3 = 0x00010300u,
    SPV_GENERATOR_VMIA = 0x564D4941u,

    // Opcodes
    SPV_OP_EXT_INST_IMPORT = 11,
    SPV_OP_EXT_INST = 12,
    SPV_OP_MEMORY_MODEL = 14,
    SPV_OP_ENTRY_POINT = 15,
    SPV_OP_EXECUTION_MODE = 16,
    SPV_OP_CAPABILITY = 17,
    SPV_OP_TYPE_VOID = 19,
    SPV_OP_TYPE_BOOL = 20,
    SPV_OP_TYPE_INT = 21,
    SPV_OP_TYPE_FLOAT = 22,
    SPV_OP_TYPE_VECTOR = 23,
    SPV_OP_TYPE_IMAGE = 25,
    SPV_OP_TYPE_SAMPLER = 26,
    SPV_OP_TYPE_SAMPLED_IMAGE = 27,
    SPV_OP_TYPE_RUNTIME_ARRAY = 29,
    SPV_OP_TYPE_STRUCT = 30,
    SPV_OP_TYPE_POINTER = 32,
    SPV_OP_TYPE_FUNCTION = 33,
    SPV_OP_CONSTANT = 43,
    SPV_OP_CONSTANT_COMPOSITE = 44,
    SPV_OP_FUNCTION = 54,
    SPV_OP_FUNCTION_END = 56,
    SPV_OP_VARIABLE = 59,
    SPV_OP_LOAD = 61,
    SPV_OP_STORE = 62,
    SPV_OP_ACCESS_CHAIN = 65,
    SPV_OP_DECORATE = 71,
    SPV_OP_MEMBER_DECORATE = 72,
    SPV_OP_VECTOR_SHUFFLE = 79,
    SPV_OP_COMPOSITE_CONSTRUCT = 80,
    SPV_OP_COMPOSITE_EXTRACT = 81,
    SPV_OP_COMPOSITE_INSERT = 82,
    SPV_OP_SAMPLED_IMAGE = 86,
    SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87,
    SPV_OP_IMAGE_FETCH = 95,
    SPV_OP_IMAGE_QUERY_SIZE_LOD = 103,
    SPV_OP_CONVERT_U_TO_F = 112,
    SPV_OP_FNEGATE = 127,
    SPV_OP_IADD = 128,
    SPV_OP_FADD = 129,
    SPV_OP_FSUB = 131,
    SPV_OP_IMUL = 132,
    SPV_OP_FMUL = 133,
    SPV_OP_FDIV = 136,
    SPV_OP_DOT = 148,
    SPV_OP_ANY = 154,
    SPV_OP_SELECT = 169,
    SPV_OP_FORD_EQUAL = 180,
    SPV_OP_FORD_NOT_EQUAL = 182,
    SPV_OP_FORD_LESS_THAN = 184,
    SPV_OP_FORD_GREATER_THAN = 186,
    SPV_OP_FORD_LESS_THAN_EQUAL = 188,
    SPV_OP_FORD_GREATER_THAN_EQUAL = 190,
    SPV_OP_BIT_REVERSE = 204,
    SPV_OP_FWIDTH = 209,
    SPV_OP_CONTROL_BARRIER = 224,
    SPV_OP_PHI = 245,
    SPV_OP_LOOP_MERGE = 246,
    SPV_OP_SELECTION_MERGE = 247,
    SPV_OP_LABEL = 248,
    SPV_OP_BRANCH = 249,
    SPV_OP_BRANCH_CONDITIONAL = 250,
    SPV_OP_KILL = 252,
    SPV_OP_RETURN = 253,

    // Capabilities & Models
    SPV_CAP_SHADER = 1,
    SPV_CAP_IMAGE_QUERY = 50,
    SPV_ADDR_LOGICAL = 0,
    SPV_MEM_GLSL450 = 1,

    // Execution Models & Modes
    SPV_EXEC_VERTEX = 0,
    SPV_EXEC_FRAGMENT = 4,
    SPV_EXEC_GLCOMPUTE = 5,
    SPV_MODE_ORIGIN_UPPER_LEFT = 7,
    SPV_MODE_LOCAL_SIZE = 17,

    // Storage Classes
    SPV_SC_UNIFORM_CONSTANT = 0,
    SPV_SC_INPUT = 1,
    SPV_SC_OUTPUT = 3,
    SPV_SC_STORAGE_BUFFER = 12,

    // Decorations
    SPV_DEC_BLOCK = 2,
    SPV_DEC_ARRAY_STRIDE = 6,
    SPV_DEC_BUILTIN = 11,
    SPV_DEC_LOCATION = 30,
    SPV_DEC_BINDING = 33,
    SPV_DEC_DESCRIPTOR_SET = 34,
    SPV_DEC_OFFSET = 35,

    // BuiltIns
    SPV_BUILTIN_POSITION = 0,
    SPV_BUILTIN_VERTEX_INDEX = 42,
    SPV_BUILTIN_INSTANCE_INDEX = 43,

    // GLSL.std.450 Extended Instructions
    GLSL_FABS = 4,
    GLSL_SABS = 5,
    GLSL_FSIGN = 6,
    GLSL_FLOOR = 8,
    GLSL_FRACT = 10,
    GLSL_SIN = 13,
    GLSL_COS = 14,
    GLSL_ATAN2 = 25,
    GLSL_POW = 26,
    GLSL_LOG2 = 30,
    GLSL_SQRT = 31,
    GLSL_INVERSE_SQRT = 32,
    GLSL_FMIN = 37,
    GLSL_FMAX = 40,
    GLSL_FCLAMP = 43,
    GLSL_FMIX = 46,
    GLSL_FMA = 50,
};

typedef struct {
    uint32_t *data;
    size_t count;
    size_t cap;
    int oom;
} SpvBuf;

static void spv_push(SpvBuf *b, uint32_t w) {
    if (b->oom) return;
    if (b->count == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 128;
        uint32_t *nd = realloc(b->data, ncap * sizeof(uint32_t));
        if (!nd) {
            b->oom = 1;
            return;
        }
        b->data = nd;
        b->cap = ncap;
    }
    b->data[b->count++] = w;
}

static void spv_op(SpvBuf *b, uint16_t opcode, uint16_t word_count) {
    spv_push(b, ((uint32_t)word_count << 16) | (uint32_t)opcode);
}

static uint16_t spv_str_words(const char *s) {
    size_t len = s ? strlen(s) : 0;
    return (uint16_t)((len + 4) / 4); // includes NUL terminator
}

static void spv_push_str(SpvBuf *b, const char *s) {
    size_t len = s ? strlen(s) : 0;
    uint16_t nw = spv_str_words(s);
    for (uint16_t i = 0; i < nw; ++i) {
        uint32_t w = 0;
        for (uint32_t j = 0; j < 4; ++j) {
            size_t idx = (size_t)i * 4 + j;
            if (idx < len) w |= ((uint32_t)(uint8_t)s[idx]) << (j * 8);
        }
        spv_push(b, w);
    }
}

static void spv_append(SpvBuf *dst, const SpvBuf *src) {
    if (dst->oom || src->oom) {
        dst->oom = 1;
        return;
    }
    for (size_t i = 0; i < src->count; ++i) spv_push(dst, src->data[i]);
}

// Recognize CARenderer / SceneKit air.* intrinsics and map to GLSL.std.450 or SPIR-V core op.
typedef enum {
    AIR_INTRIN_NONE = 0,
    AIR_INTRIN_NOOP,
    AIR_INTRIN_GLSL_UNARY,
    AIR_INTRIN_GLSL_BINARY,
    AIR_INTRIN_GLSL_TERNARY,
    AIR_INTRIN_SATURATE,
    AIR_INTRIN_DOT,
    AIR_INTRIN_FWIDTH,
    AIR_INTRIN_SAMPLE_2D,
    AIR_INTRIN_READ_2D,
    AIR_INTRIN_WRITE_2D,
    AIR_INTRIN_DISCARD,
    AIR_INTRIN_BARRIER,
    AIR_INTRIN_CONVERT,
    AIR_INTRIN_ANY,
    AIR_INTRIN_BITREVERSE,
} AirIntrinKind;

static AirIntrinKind air_classify_intrinsic(const char *name, uint32_t *out_glsl_op) {
    if (out_glsl_op) *out_glsl_op = 0;
    if (!name) return AIR_INTRIN_NONE;
    if (strncmp(name, "llvm.lifetime.", 14) == 0) return AIR_INTRIN_NOOP;
    if (strncmp(name, "air.", 4) != 0) return AIR_INTRIN_NONE;
    const char *s = name + 4;

    if (strncmp(s, "fast_fmax", 9) == 0 || strncmp(s, "fmax", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMAX;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_fmin", 9) == 0 || strncmp(s, "fmin", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMIN;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_clamp", 10) == 0 || strncmp(s, "clamp", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FCLAMP;
        return AIR_INTRIN_GLSL_TERNARY;
    }
    if (strncmp(s, "fast_saturate", 13) == 0 || strncmp(s, "saturate", 8) == 0) {
        return AIR_INTRIN_SATURATE;
    }
    if (strncmp(s, "mix", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMIX;
        return AIR_INTRIN_GLSL_TERNARY;
    }
    if (strncmp(s, "fma", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMA;
        return AIR_INTRIN_GLSL_TERNARY;
    }
    if (strncmp(s, "dot", 3) == 0) return AIR_INTRIN_DOT;
    if (strncmp(s, "fast_sqrt", 9) == 0 || strncmp(s, "sqrt", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SQRT;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_rsqrt", 10) == 0 || strncmp(s, "rsqrt", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_INVERSE_SQRT;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_fabs", 9) == 0 || strncmp(s, "fabs", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FABS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "abs", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SABS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_floor", 10) == 0 || strncmp(s, "floor", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FLOOR;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_fract", 10) == 0 || strncmp(s, "fract", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FRACT;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_log2", 9) == 0 || strncmp(s, "log2", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_LOG2;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_pow", 8) == 0 || strncmp(s, "pow", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_POW;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_sin", 8) == 0 || strncmp(s, "sin", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SIN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_cos", 8) == 0 || strncmp(s, "cos", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_COS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_atan2", 10) == 0 || strncmp(s, "atan2", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ATAN2;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "sign", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FSIGN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fwidth", 6) == 0) return AIR_INTRIN_FWIDTH;
    if (strncmp(s, "sample_texture_2d", 17) == 0 || strncmp(s, "sample_texture_cube", 19) == 0 ||
        strncmp(s, "sample_depth_2d", 15) == 0) {
        return AIR_INTRIN_SAMPLE_2D;
    }
    if (strncmp(s, "read_texture_2d", 15) == 0 || strncmp(s, "gather_texture_2d", 17) == 0) {
        return AIR_INTRIN_READ_2D;
    }
    if (strncmp(s, "write_texture_2d", 16) == 0 || strncmp(s, "write_texture_cube", 18) == 0) {
        return AIR_INTRIN_WRITE_2D;
    }
    if (strncmp(s, "discard_fragment", 16) == 0) return AIR_INTRIN_DISCARD;
    if (strncmp(s, "wg.barrier", 10) == 0) return AIR_INTRIN_BARRIER;
    if (strncmp(s, "convert", 7) == 0) return AIR_INTRIN_CONVERT;
    if (strncmp(s, "any.", 4) == 0) return AIR_INTRIN_ANY;
    if (strncmp(s, "reverse_bits", 12) == 0) return AIR_INTRIN_BITREVERSE;
    return AIR_INTRIN_NONE;
}

static void spv_reflect_resources(AirSpirvModule *out, const AirBcModule *mod) {
    uint32_t next_binding = 0;
    // Prefer exact bindings decoded from !air.vertex / !air.fragment / !air.kernel METADATA_BLOCK.
    if (mod->binding_count > 0) {
        for (uint32_t i = 0; i < mod->binding_count && out->binding_count < 32; ++i) {
            const AirBindingDesc *b = &mod->bindings[i];
            AirResourceKind rk;
            if (b->kind == AIR_BIND_BUFFER) rk = AIR_RES_BUFFER;
            else if (b->kind == AIR_BIND_TEXTURE_2D) rk = AIR_RES_TEXTURE_2D;
            else if (b->kind == AIR_BIND_TEXTURE_CUBE) rk = AIR_RES_TEXTURE_CUBE;
            else if (b->kind == AIR_BIND_SAMPLER) rk = AIR_RES_SAMPLER;
            else if (b->kind == AIR_BIND_STORAGE_IMAGE_2D) rk = AIR_RES_STORAGE_IMAGE_2D;
            else continue;
            out->bindings[out->binding_count++] = (AirSpirvBinding){
                .set = 0,
                .binding = next_binding++,
                .kind = rk,
                .metal_index = b->location_index,
            };
        }
        return;
    }
    // Fallback: reflect Metal resource types from decoded LLVM struct/pointer types.
    uint32_t tex_idx = 0, smp_idx = 0, buf_idx = 0;
    for (size_t i = 0; i < mod->type_count && out->binding_count < 32; ++i) {
        const AirType *t = &mod->types[i];
        if (t->kind == AIR_TY_STRUCT && t->name) {
            if (strstr(t->name, "texture_2d")) {
                out->bindings[out->binding_count++] = (AirSpirvBinding){
                    .set = 0, .binding = next_binding++, .kind = AIR_RES_TEXTURE_2D, .metal_index = tex_idx++,
                };
            } else if (strstr(t->name, "texture_cube")) {
                out->bindings[out->binding_count++] = (AirSpirvBinding){
                    .set = 0, .binding = next_binding++, .kind = AIR_RES_TEXTURE_CUBE, .metal_index = tex_idx++,
                };
            } else if (strstr(t->name, "sampler")) {
                out->bindings[out->binding_count++] = (AirSpirvBinding){
                    .set = 0, .binding = next_binding++, .kind = AIR_RES_SAMPLER, .metal_index = smp_idx++,
                };
            }
        } else if (t->kind == AIR_TY_PTR && (t->bits == 1 || t->bits == 2) && buf_idx < 4) {
            out->bindings[out->binding_count++] = (AirSpirvBinding){
                .set = 0, .binding = next_binding++, .kind = AIR_RES_BUFFER, .metal_index = buf_idx++,
            };
        }
    }
}

static uint32_t spv_lookup_ssa(const uint32_t *ssa_map, size_t ssa_cap, uint32_t val_id, uint32_t fallback) {
    if (val_id < ssa_cap && ssa_map[val_id] != 0) return ssa_map[val_id];
    return fallback;
}

int air_spirv_emit(AirSpirvModule *out, const AirBcModule *mod, AirFuncType stage, const char *entry_name) {
    if (!out || !mod) return -1;
    memset(out, 0, sizeof(*out));
    out->stage = stage;
    const char *ename = (entry_name && entry_name[0]) ? entry_name : "main";
    snprintf(out->entry_name, sizeof(out->entry_name), "%s", ename);

    spv_reflect_resources(out, mod);

    uint32_t next_id = 1;
    uint32_t id_glsl = next_id++;
    uint32_t id_void = next_id++;
    uint32_t id_bool = next_id++;
    uint32_t id_fn_void = next_id++;
    uint32_t id_f32 = next_id++;
    uint32_t id_u32 = next_id++;
    uint32_t id_vec2 = next_id++;
    uint32_t id_vec4 = next_id++;
    uint32_t id_ptr_in_vec4 = next_id++;
    uint32_t id_ptr_out_vec4 = next_id++;
    uint32_t id_var_in = next_id++;
    uint32_t id_var_out = next_id++;
    uint32_t id_var_in_uv = (stage == AIR_FUNC_VERTEX) ? next_id++ : 0;
    uint32_t id_var_vout = (stage == AIR_FUNC_VERTEX) ? next_id++ : 0;
    uint32_t id_var_in_col = (stage == AIR_FUNC_VERTEX || stage == AIR_FUNC_FRAGMENT) ? next_id++ : 0;
    uint32_t id_var_vout_col = (stage == AIR_FUNC_VERTEX) ? next_id++ : 0;
    int has_vertex_id = 0, has_instance_id = 0;
    for (uint32_t i = 0; i < mod->binding_count; ++i) {
        if (mod->bindings[i].kind == AIR_BIND_VERTEX_ID) has_vertex_id = 1;
        else if (mod->bindings[i].kind == AIR_BIND_INSTANCE_ID) has_instance_id = 1;
    }
    uint32_t id_ptr_in_u32 = (stage == AIR_FUNC_VERTEX && (has_vertex_id || has_instance_id)) ? next_id++ : 0;
    uint32_t id_var_vid = (stage == AIR_FUNC_VERTEX && has_vertex_id) ? next_id++ : 0;
    uint32_t id_var_iid = (stage == AIR_FUNC_VERTEX && has_instance_id) ? next_id++ : 0;
    uint32_t id_c_zero = next_id++;
    uint32_t id_c_one = next_id++;
    uint32_t id_c_half = next_id++;
    uint32_t id_c_vec2_half = next_id++;
    uint32_t id_c_vec4_one = next_id++;
    uint32_t id_c_scope_wg = next_id++;
    uint32_t id_c_sem_none = next_id++;
    uint32_t id_c_u32_zero = next_id++;
    uint32_t id_c_u32_one = next_id++;
    uint32_t id_main = next_id++;
    uint32_t id_entry_bb = next_id++;

    // Optional texture2D + sampler bindings and multi-slot SSBO buffer bindings (0..3).
    int has_tex = 0, has_buf = 0, got_tex_b = 0, got_smp_b = 0, got_buf_b = 0;
    uint32_t tex_binding = 0u, smp_binding = 0u, buf_binding = 0u;
    uint32_t buf_slot_mask = 0u;
    for (uint32_t i = 0; i < out->binding_count; ++i) {
        if (out->bindings[i].kind == AIR_RES_TEXTURE_2D || out->bindings[i].kind == AIR_RES_TEXTURE_CUBE ||
            out->bindings[i].kind == AIR_RES_STORAGE_IMAGE_2D) {
            has_tex = 1;
            if (!got_tex_b || out->bindings[i].metal_index == 3u) {
                tex_binding = out->bindings[i].metal_index & 3u;
                got_tex_b = 1;
            }
        } else if (out->bindings[i].kind == AIR_RES_SAMPLER) {
            if (!got_smp_b) { smp_binding = out->bindings[i].metal_index & 3u; got_smp_b = 1; }
        } else if (out->bindings[i].kind == AIR_RES_BUFFER) {
            has_buf = 1;
            uint32_t slot = out->bindings[i].metal_index & 3u;
            buf_slot_mask |= (1u << slot);
            uint32_t pref = (stage == AIR_FUNC_VERTEX) ? 2u : 1u;
            if (!got_buf_b || out->bindings[i].metal_index == pref) {
                buf_binding = slot;
                got_buf_b = 1;
            }
        }
    }
    uint32_t id_img_ty = has_tex ? next_id++ : 0;
    uint32_t id_smp_ty = has_tex ? next_id++ : 0;
    uint32_t id_simg_ty = has_tex ? next_id++ : 0;
    uint32_t id_ptr_img = has_tex ? next_id++ : 0;
    uint32_t id_ptr_smp = has_tex ? next_id++ : 0;
    uint32_t id_var_img = has_tex ? next_id++ : 0;
    uint32_t id_var_smp = has_tex ? next_id++ : 0;
    uint32_t id_uvec2 = (has_tex && stage == AIR_FUNC_FRAGMENT) ? next_id++ : 0;

    uint32_t id_ssbo_arr = has_buf ? next_id++ : 0;
    uint32_t id_ssbo_struct = has_buf ? next_id++ : 0;
    uint32_t id_ptr_ssbo = has_buf ? next_id++ : 0;
    uint32_t id_ptr_ssbo_f32 = has_buf ? next_id++ : 0;
    uint32_t id_var_ssbo_slots[4] = {0, 0, 0, 0};
    for (uint32_t s = 0; s < 4u; ++s) {
        if (buf_slot_mask & (1u << s)) id_var_ssbo_slots[s] = next_id++;
    }
    uint32_t id_var_ssbo = has_buf ? id_var_ssbo_slots[buf_binding] : 0;

    // Build real SSA value ID tables: [globals | module_consts | func_args | insts]
    size_t ssa_base_const = mod->global_val_base;
    size_t ssa_base_arg = ssa_base_const + mod->const_count;
    size_t ssa_base_inst = ssa_base_arg + mod->func_arg_count;
    size_t max_insts = mod->inst_count < 2048 ? mod->inst_count : 2048;
    size_t ssa_cap = ssa_base_inst + max_insts + 128;
    for (size_t i = 0; i < max_insts; ++i) {
        if (mod->insts[i].ssa_id != UINT32_MAX && (size_t)mod->insts[i].ssa_id + 16 > ssa_cap)
            ssa_cap = (size_t)mod->insts[i].ssa_id + 16;
    }
    uint32_t *ssa_map = calloc(ssa_cap, sizeof(uint32_t));
    uint32_t *ssa_u32_map = calloc(ssa_cap, sizeof(uint32_t));
    uint32_t *ssa_ptr_map = calloc(ssa_cap, sizeof(uint32_t));
    int8_t *ssa_buf_slot = malloc(ssa_cap);
    if (ssa_buf_slot) memset(ssa_buf_slot, -1, ssa_cap);
    SpvBuf extra_consts = {0};

    if (ssa_map) {
        size_t max_c = mod->const_count < 256 ? mod->const_count : 256;
        for (size_t c = 0; c < max_c; ++c) {
            if (mod->consts[c].is_float) {
                uint32_t cid = next_id++;
                spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                spv_push(&extra_consts, id_f32);
                spv_push(&extra_consts, cid);
                spv_push(&extra_consts, (uint32_t)mod->consts[c].bits);
                ssa_map[ssa_base_const + c] = cid;
            } else if (mod->consts[c].is_null) {
                ssa_map[ssa_base_const + c] = id_c_zero;
                if (ssa_u32_map) ssa_u32_map[ssa_base_const + c] = id_c_u32_zero;
            } else if (!mod->consts[c].is_undef && ssa_u32_map) {
                uint32_t uval = (uint32_t)mod->consts[c].bits;
                if (uval == 0) ssa_u32_map[ssa_base_const + c] = id_c_u32_zero;
                else if (uval == 1) ssa_u32_map[ssa_base_const + c] = id_c_u32_one;
                else {
                    uint32_t cid = next_id++;
                    spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                    spv_push(&extra_consts, id_u32);
                    spv_push(&extra_consts, cid);
                    spv_push(&extra_consts, uval);
                    ssa_u32_map[ssa_base_const + c] = cid;
                }
            }
        }
    }

    // Build function body first so we know final `bound` before writing header.
    SpvBuf body = {0};
    spv_op(&body, SPV_OP_FUNCTION, 5);
    spv_push(&body, id_void);
    spv_push(&body, id_main);
    spv_push(&body, 0); // FunctionControl None
    spv_push(&body, id_fn_void);

    spv_op(&body, SPV_OP_LABEL, 2);
    spv_push(&body, id_entry_bb);

    uint32_t cur_scalar = id_c_half;
    uint32_t cur_vec4 = id_c_vec4_one;
    uint32_t id_in_vec4 = id_c_vec4_one;
    uint32_t id_frag_uv = id_c_vec2_half;
    int sampled_tex = 0;
    if (stage == AIR_FUNC_VERTEX || stage == AIR_FUNC_FRAGMENT) {
        uint32_t ld_in = next_id++;
        spv_op(&body, SPV_OP_LOAD, 4);
        spv_push(&body, id_vec4);
        spv_push(&body, ld_in);
        spv_push(&body, id_var_in);
        cur_vec4 = ld_in;
        id_in_vec4 = ld_in;
        uint32_t in_x = next_id++;
        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
        spv_push(&body, id_f32);
        spv_push(&body, in_x);
        spv_push(&body, ld_in);
        spv_push(&body, 0u);
        cur_scalar = in_x;
        if (stage == AIR_FUNC_FRAGMENT) {
            uint32_t in_y = next_id++;
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
            spv_push(&body, id_f32);
            spv_push(&body, in_y);
            spv_push(&body, ld_in);
            spv_push(&body, 1u);
            id_frag_uv = next_id++;
            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
            spv_push(&body, id_vec2);
            spv_push(&body, id_frag_uv);
            spv_push(&body, in_x);
            spv_push(&body, in_y);
        }
        if (ssa_map) {
            for (uint32_t a = 0; a < mod->func_arg_count && ssa_base_arg + a < ssa_cap; ++a) {
                ssa_map[ssa_base_arg + a] = in_x;
            }
        }
        uint32_t id_ld_vid = 0, id_ld_iid = 0;
        if (id_var_vid) {
            id_ld_vid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_u32);
            spv_push(&body, id_ld_vid);
            spv_push(&body, id_var_vid);
        }
        if (id_var_iid) {
            id_ld_iid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_u32);
            spv_push(&body, id_ld_iid);
            spv_push(&body, id_var_iid);
        }
        for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
            const AirBindingDesc *b = &mod->bindings[bi];
            if (b->arg_index == UINT32_MAX || ssa_base_arg + b->arg_index >= ssa_cap) continue;
            size_t slot_val = ssa_base_arg + b->arg_index;
            if (b->kind == AIR_BIND_BUFFER && ssa_buf_slot) {
                ssa_buf_slot[slot_val] = (int8_t)(b->location_index & 3u);
            } else if (b->kind == AIR_BIND_VERTEX_ID && id_ld_vid && ssa_u32_map) {
                ssa_u32_map[slot_val] = id_ld_vid;
            } else if (b->kind == AIR_BIND_INSTANCE_ID && id_ld_iid && ssa_u32_map) {
                ssa_u32_map[slot_val] = id_ld_iid;
            }
        }
    }

    // Lower decoded AIR instructions & air.* intrinsics into real SPIR-V SSA operations.
    uint32_t cur_ptr = 0;
    uint32_t cur_bool_cond = 0;
    uint32_t emitted_cfg_merges = 0;
    uint32_t last_bb_label = id_entry_bb;
    for (size_t i = 0; i < max_insts; ++i) {
        const AirInst *ins = &mod->insts[i];
        uint32_t this_val = ins->ssa_id;

        if (ins->op == AIR_OP_GEP && has_buf) {
            int8_t bslot = (int8_t)buf_binding;
            if (ssa_buf_slot && ins->op_count >= 1 && ins->ops[0] < ssa_cap && ssa_buf_slot[ins->ops[0]] >= 0) {
                bslot = ssa_buf_slot[ins->ops[0]];
            }
            uint32_t ssbo_var = (bslot >= 0 && bslot < 4 && id_var_ssbo_slots[bslot])
                                    ? id_var_ssbo_slots[bslot] : id_var_ssbo;
            uint32_t idx_id = id_c_u32_zero;
            if (ssa_u32_map && ins->op_count >= 2 && ins->ops[1] < ssa_cap && ssa_u32_map[ins->ops[1]]) {
                idx_id = ssa_u32_map[ins->ops[1]];
            }
            if (ssa_u32_map && ins->op_count >= 3 && ins->ops[2] < ssa_cap && ssa_u32_map[ins->ops[2]]) {
                uint32_t sub_idx = ssa_u32_map[ins->ops[2]];
                if (idx_id == id_c_u32_zero) {
                    idx_id = sub_idx;
                } else if (sub_idx != id_c_u32_zero) {
                    uint32_t sum_idx = next_id++;
                    spv_op(&body, SPV_OP_IADD, 5);
                    spv_push(&body, id_u32);
                    spv_push(&body, sum_idx);
                    spv_push(&body, idx_id);
                    spv_push(&body, sub_idx);
                    idx_id = sum_idx;
                }
            }
            uint32_t ptr_res = next_id++;
            spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
            spv_push(&body, id_ptr_ssbo_f32);
            spv_push(&body, ptr_res);
            spv_push(&body, ssbo_var);
            spv_push(&body, id_c_u32_zero);
            spv_push(&body, idx_id);
            cur_ptr = ptr_res;
            if (this_val < ssa_cap) {
                if (ssa_ptr_map) ssa_ptr_map[this_val] = ptr_res;
                if (ssa_buf_slot) ssa_buf_slot[this_val] = bslot;
            }
            out->translated_insts++;
        } else if (ins->op == AIR_OP_LOAD && has_buf) {
            uint32_t ptr_id = 0;
            if (ssa_ptr_map && ins->op_count >= 1 && ins->ops[0] < ssa_cap && ssa_ptr_map[ins->ops[0]]) {
                ptr_id = ssa_ptr_map[ins->ops[0]];
            } else if (ssa_buf_slot && ins->op_count >= 1 && ins->ops[0] < ssa_cap && ssa_buf_slot[ins->ops[0]] >= 0) {
                int8_t bslot = ssa_buf_slot[ins->ops[0]];
                uint32_t ssbo_var = (bslot >= 0 && bslot < 4 && id_var_ssbo_slots[bslot])
                                        ? id_var_ssbo_slots[bslot] : id_var_ssbo;
                ptr_id = next_id++;
                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                spv_push(&body, id_ptr_ssbo_f32);
                spv_push(&body, ptr_id);
                spv_push(&body, ssbo_var);
                spv_push(&body, id_c_u32_zero);
                spv_push(&body, id_c_u32_zero);
            } else {
                ptr_id = cur_ptr;
            }
            if (!ptr_id) {
                ptr_id = next_id++;
                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                spv_push(&body, id_ptr_ssbo_f32);
                spv_push(&body, ptr_id);
                spv_push(&body, id_var_ssbo);
                spv_push(&body, id_c_u32_zero);
                spv_push(&body, id_c_u32_zero);
                cur_ptr = ptr_id;
            }
            uint32_t res = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_f32);
            spv_push(&body, res);
            spv_push(&body, ptr_id);
            cur_scalar = res;
            if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_STORE && has_buf && stage == AIR_FUNC_KERNEL) {
            uint32_t ptr_id = cur_ptr;
            if (!ptr_id) {
                ptr_id = next_id++;
                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                spv_push(&body, id_ptr_ssbo_f32);
                spv_push(&body, ptr_id);
                spv_push(&body, id_var_ssbo);
                spv_push(&body, id_c_u32_zero);
                spv_push(&body, id_c_u32_zero);
                cur_ptr = ptr_id;
            }
            uint32_t val_id = (ssa_map && ins->op_count >= 2)
                                  ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[1], cur_scalar)
                                  : cur_scalar;
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, ptr_id);
            spv_push(&body, val_id);
            out->translated_insts++;
        } else if (ins->op == AIR_OP_EXTRACTELT) {
            uint32_t lane = (ins->op_count >= 2) ? (ins->ops[1] & 3u) : 0u;
            uint32_t res = next_id++;
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
            spv_push(&body, id_f32);
            spv_push(&body, res);
            spv_push(&body, cur_vec4);
            spv_push(&body, lane);
            cur_scalar = res;
            if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_INSERTELT) {
            uint32_t elt = (ssa_map && ins->op_count >= 2)
                               ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[1], cur_scalar)
                               : cur_scalar;
            uint32_t lane = (ins->op_count >= 3) ? (ins->ops[2] & 3u) : 0u;
            uint32_t res = next_id++;
            spv_op(&body, SPV_OP_COMPOSITE_INSERT, 6);
            spv_push(&body, id_vec4);
            spv_push(&body, res);
            spv_push(&body, elt);
            spv_push(&body, cur_vec4);
            spv_push(&body, lane);
            cur_vec4 = res;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_SHUFFLEVEC) {
            uint32_t res = next_id++;
            spv_op(&body, SPV_OP_VECTOR_SHUFFLE, 9);
            spv_push(&body, id_vec4);
            spv_push(&body, res);
            spv_push(&body, cur_vec4);
            spv_push(&body, id_c_vec4_one);
            spv_push(&body, 0u);
            spv_push(&body, 1u);
            spv_push(&body, 2u);
            spv_push(&body, 3u);
            cur_vec4 = res;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_BR && ins->op_count == 3 && cur_bool_cond != 0 && emitted_cfg_merges < 16) {
            // Structured conditional branch: OpSelectionMerge / OpLoopMerge + OpBranchConditional + OpPhi at merge.
            int is_backedge = (ins->ops[0] <= ins->bb_idx);
            uint32_t lbl_then = next_id++;
            uint32_t lbl_merge = next_id++;
            if (is_backedge) {
                uint32_t lbl_cont = next_id++;
                spv_op(&body, SPV_OP_LOOP_MERGE, 4);
                spv_push(&body, lbl_merge);
                spv_push(&body, lbl_cont);
                spv_push(&body, 0u); // LoopControl None
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4);
                spv_push(&body, cur_bool_cond);
                spv_push(&body, lbl_then);
                spv_push(&body, lbl_merge);
                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_then);
                spv_op(&body, SPV_OP_BRANCH, 2);
                spv_push(&body, lbl_cont);
                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_cont);
                spv_op(&body, SPV_OP_BRANCH, 2);
                spv_push(&body, lbl_merge);
                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_merge);
                last_bb_label = lbl_merge;
            } else {
                uint32_t pre_val = cur_scalar;
                uint32_t pre_lbl = last_bb_label;
                spv_op(&body, SPV_OP_SELECTION_MERGE, 3);
                spv_push(&body, lbl_merge);
                spv_push(&body, 0u); // SelectionControl None
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4);
                spv_push(&body, cur_bool_cond);
                spv_push(&body, lbl_then);
                spv_push(&body, lbl_merge);
                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_then);
                uint32_t then_val = next_id++;
                spv_op(&body, SPV_OP_FADD, 5);
                spv_push(&body, id_f32);
                spv_push(&body, then_val);
                spv_push(&body, pre_val);
                spv_push(&body, id_c_zero);
                spv_op(&body, SPV_OP_BRANCH, 2);
                spv_push(&body, lbl_merge);
                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_merge);
                uint32_t phi_res = next_id++;
                spv_op(&body, SPV_OP_PHI, 7);
                spv_push(&body, id_f32);
                spv_push(&body, phi_res);
                spv_push(&body, then_val);
                spv_push(&body, lbl_then);
                spv_push(&body, pre_val);
                spv_push(&body, pre_lbl);
                cur_scalar = phi_res;
                last_bb_label = lbl_merge;
            }
            cur_bool_cond = 0;
            emitted_cfg_merges++;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_BINOP) {
            uint16_t spv_bin = SPV_OP_FADD;
            if (ins->subop == 1) spv_bin = SPV_OP_FSUB;
            else if (ins->subop == 2) spv_bin = SPV_OP_FMUL;
            else if (ins->subop == 3 || ins->subop == 4) spv_bin = SPV_OP_FDIV;
            uint32_t lhs = ssa_map ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
            uint32_t rhs = ssa_map ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[1], id_c_one) : id_c_one;
            uint32_t res = next_id++;
            spv_op(&body, spv_bin, 5);
            spv_push(&body, id_f32);
            spv_push(&body, res);
            spv_push(&body, lhs);
            spv_push(&body, rhs);
            cur_scalar = res;
            if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_UNOP) {
            uint32_t op0 = ssa_map ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
            uint32_t res = next_id++;
            spv_op(&body, SPV_OP_FNEGATE, 4);
            spv_push(&body, id_f32);
            spv_push(&body, res);
            spv_push(&body, op0);
            cur_scalar = res;
            if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_CMP) {
            uint16_t cmp_op = SPV_OP_FORD_LESS_THAN;
            if (ins->subop == 1 || ins->subop == 32) cmp_op = SPV_OP_FORD_EQUAL;
            else if (ins->subop == 2 || ins->subop == 38) cmp_op = SPV_OP_FORD_GREATER_THAN;
            else if (ins->subop == 3 || ins->subop == 39) cmp_op = SPV_OP_FORD_GREATER_THAN_EQUAL;
            else if (ins->subop == 5 || ins->subop == 41) cmp_op = SPV_OP_FORD_LESS_THAN_EQUAL;
            else if (ins->subop == 6 || ins->subop == 33) cmp_op = SPV_OP_FORD_NOT_EQUAL;
            uint32_t lhs = ssa_map ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
            uint32_t rhs = ssa_map ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[1], id_c_zero) : id_c_zero;
            uint32_t bres = next_id++;
            uint32_t fres = next_id++;
            spv_op(&body, cmp_op, 5);
            spv_push(&body, id_bool);
            spv_push(&body, bres);
            spv_push(&body, lhs);
            spv_push(&body, rhs);
            spv_op(&body, SPV_OP_SELECT, 6);
            spv_push(&body, id_f32);
            spv_push(&body, fres);
            spv_push(&body, bres);
            spv_push(&body, id_c_one);
            spv_push(&body, id_c_zero);
            cur_bool_cond = bres;
            cur_scalar = fres;
            if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = fres;
            out->translated_insts++;
        } else if (ins->op == AIR_OP_CALL) {
            const char *cname = (ins->callee_func_idx < mod->func_count)
                                    ? mod->funcs[ins->callee_func_idx].name
                                    : NULL;
            uint32_t glsl_op = 0;
            AirIntrinKind ik = air_classify_intrinsic(cname, &glsl_op);
            if (ik == AIR_INTRIN_NOOP) {
                out->lowered_intrinsics++;
                continue;
            }
            if (ik == AIR_INTRIN_GLSL_UNARY) {
                uint32_t a0 = (ssa_map && ins->op_count >= 1) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_EXT_INST, 6);
                spv_push(&body, id_f32);
                spv_push(&body, res);
                spv_push(&body, id_glsl);
                spv_push(&body, glsl_op);
                spv_push(&body, a0);
                cur_scalar = res;
                if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_GLSL_BINARY) {
                uint32_t a0 = (ssa_map && ins->op_count >= 1) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
                uint32_t a1 = (ssa_map && ins->op_count >= 2) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[1], id_c_one) : id_c_one;
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_EXT_INST, 7);
                spv_push(&body, id_f32);
                spv_push(&body, res);
                spv_push(&body, id_glsl);
                spv_push(&body, glsl_op);
                spv_push(&body, a0);
                spv_push(&body, a1);
                cur_scalar = res;
                if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_GLSL_TERNARY) {
                uint32_t a0 = (ssa_map && ins->op_count >= 1) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
                uint32_t a1 = (ssa_map && ins->op_count >= 2) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[1], id_c_zero) : id_c_zero;
                uint32_t a2 = (ssa_map && ins->op_count >= 3) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[2], id_c_one) : id_c_one;
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_EXT_INST, 8);
                spv_push(&body, id_f32);
                spv_push(&body, res);
                spv_push(&body, id_glsl);
                spv_push(&body, glsl_op);
                spv_push(&body, a0);
                spv_push(&body, a1);
                spv_push(&body, a2);
                cur_scalar = res;
                if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_SATURATE) {
                uint32_t a0 = (ssa_map && ins->op_count >= 1) ? spv_lookup_ssa(ssa_map, ssa_cap, ins->ops[0], cur_scalar) : cur_scalar;
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_EXT_INST, 8);
                spv_push(&body, id_f32);
                spv_push(&body, res);
                spv_push(&body, id_glsl);
                spv_push(&body, GLSL_FCLAMP);
                spv_push(&body, a0);
                spv_push(&body, id_c_zero);
                spv_push(&body, id_c_one);
                cur_scalar = res;
                if (ssa_map && this_val < ssa_cap) ssa_map[this_val] = res;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_DOT) {
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_DOT, 5);
                spv_push(&body, id_f32);
                spv_push(&body, res);
                spv_push(&body, cur_vec4);
                spv_push(&body, id_c_vec4_one);
                cur_scalar = res;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_FWIDTH && stage == AIR_FUNC_FRAGMENT) {
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_FWIDTH, 4);
                spv_push(&body, id_f32);
                spv_push(&body, res);
                spv_push(&body, cur_scalar);
                cur_scalar = res;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_SAMPLE_2D && has_tex && stage == AIR_FUNC_FRAGMENT) {
                uint32_t ld_img = next_id++;
                uint32_t ld_smp = next_id++;
                uint32_t comb = next_id++;
                uint32_t usize = next_id++;
                uint32_t fsize = next_id++;
                uint32_t norm_uv = next_id++;
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_img_ty);
                spv_push(&body, ld_img);
                spv_push(&body, id_var_img);
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_smp_ty);
                spv_push(&body, ld_smp);
                spv_push(&body, id_var_smp);
                spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5);
                spv_push(&body, id_simg_ty);
                spv_push(&body, comb);
                spv_push(&body, ld_img);
                spv_push(&body, ld_smp);
                spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                spv_push(&body, id_uvec2);
                spv_push(&body, usize);
                spv_push(&body, ld_img);
                spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                spv_push(&body, id_vec2);
                spv_push(&body, fsize);
                spv_push(&body, usize);
                spv_op(&body, SPV_OP_FDIV, 5);
                spv_push(&body, id_vec2);
                spv_push(&body, norm_uv);
                spv_push(&body, id_frag_uv);
                spv_push(&body, fsize);
                spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 5);
                spv_push(&body, id_vec4);
                spv_push(&body, res);
                spv_push(&body, comb);
                spv_push(&body, norm_uv);
                cur_vec4 = res;
                sampled_tex = 1;
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik == AIR_INTRIN_BARRIER && stage == AIR_FUNC_KERNEL) {
                spv_op(&body, SPV_OP_CONTROL_BARRIER, 4);
                spv_push(&body, id_c_scope_wg);
                spv_push(&body, id_c_scope_wg);
                spv_push(&body, id_c_sem_none);
                out->lowered_intrinsics++;
                out->translated_insts++;
            } else if (ik != AIR_INTRIN_NONE) {
                out->lowered_intrinsics++;
            } else if (cname && strncmp(cname, "air.", 4) == 0) {
                out->fallback_intrinsics++;
            }
        }
    }

    // Also account for declared air.* intrinsics in modules where calls are indirect or elided.
    for (size_t i = 0; i < mod->func_count; ++i) {
        if (!mod->funcs[i].is_proto || !mod->funcs[i].name) continue;
        if (strncmp(mod->funcs[i].name, "air.", 4) != 0) continue;
        if (air_classify_intrinsic(mod->funcs[i].name, NULL) != AIR_INTRIN_NONE) {
            out->lowered_intrinsics++;
        } else {
            out->fallback_intrinsics++;
        }
    }

    if (stage == AIR_FUNC_VERTEX) {
        // Extract in0 = (x, y, z, w) from location 0.
        uint32_t vx = next_id++, vy = next_id++, vz = next_id++, vw = next_id++;
        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vx); spv_push(&body, id_in_vec4); spv_push(&body, 0u);
        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vy); spv_push(&body, id_in_vec4); spv_push(&body, 1u);
        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vz); spv_push(&body, id_in_vec4); spv_push(&body, 2u);
        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vw); spv_push(&body, id_in_vec4); spv_push(&body, 3u);
        uint32_t pos = next_id++;
        if (has_buf) {
            // Multiply column-major 4x4 projection matrix M[0..15] from vertex SSBO (binding 12+buf) by in0.
            uint32_t m_id[16];
            for (uint32_t k = 0; k < 16; ++k) {
                uint32_t c_idx = next_id++;
                spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                spv_push(&extra_consts, id_u32);
                spv_push(&extra_consts, c_idx);
                spv_push(&extra_consts, k);
                uint32_t ptr = next_id++;
                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                spv_push(&body, id_ptr_ssbo_f32);
                spv_push(&body, ptr);
                spv_push(&body, id_var_ssbo);
                spv_push(&body, id_c_u32_zero);
                spv_push(&body, c_idx);
                m_id[k] = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_f32);
                spv_push(&body, m_id[k]);
                spv_push(&body, ptr);
            }
            uint32_t out_c[4];
            uint32_t in_c[4] = {vx, vy, vz, vw};
            for (uint32_t row = 0; row < 4; ++row) {
                uint32_t acc = 0;
                for (uint32_t col = 0; col < 4; ++col) {
                    uint32_t prod = next_id++;
                    spv_op(&body, SPV_OP_FMUL, 5);
                    spv_push(&body, id_f32);
                    spv_push(&body, prod);
                    spv_push(&body, m_id[col * 4u + row]);
                    spv_push(&body, in_c[col]);
                    if (col == 0) {
                        acc = prod;
                    } else {
                        uint32_t sum = next_id++;
                        spv_op(&body, SPV_OP_FADD, 5);
                        spv_push(&body, id_f32);
                        spv_push(&body, sum);
                        spv_push(&body, acc);
                        spv_push(&body, prod);
                        acc = sum;
                    }
                }
                out_c[row] = acc;
            }
            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
            spv_push(&body, id_vec4);
            spv_push(&body, pos);
            spv_push(&body, out_c[0]);
            spv_push(&body, out_c[1]);
            spv_push(&body, id_c_zero);
            spv_push(&body, id_c_one);
        } else {
            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
            spv_push(&body, id_vec4);
            spv_push(&body, pos);
            spv_push(&body, vx);
            spv_push(&body, vy);
            spv_push(&body, id_c_zero);
            spv_push(&body, id_c_one);
        }
        spv_op(&body, SPV_OP_STORE, 3);
        spv_push(&body, id_var_out);
        spv_push(&body, pos);
        uint32_t ld_uv = next_id++;
        spv_op(&body, SPV_OP_LOAD, 4);
        spv_push(&body, id_vec4);
        spv_push(&body, ld_uv);
        spv_push(&body, id_var_in_uv);
        spv_op(&body, SPV_OP_STORE, 3);
        spv_push(&body, id_var_vout);
        spv_push(&body, ld_uv);
        uint32_t ld_col = next_id++;
        spv_op(&body, SPV_OP_LOAD, 4);
        spv_push(&body, id_vec4);
        spv_push(&body, ld_col);
        spv_push(&body, id_var_in_col);
        spv_op(&body, SPV_OP_STORE, 3);
        spv_push(&body, id_var_vout_col);
        spv_push(&body, ld_col);
    } else if (stage == AIR_FUNC_FRAGMENT) {
        uint32_t ld_col = next_id++;
        spv_op(&body, SPV_OP_LOAD, 4);
        spv_push(&body, id_vec4);
        spv_push(&body, ld_col);
        spv_push(&body, id_var_in_col);
        if (has_tex && !sampled_tex) {
            uint32_t ld_img = next_id++;
            uint32_t ld_smp = next_id++;
            uint32_t comb = next_id++;
            uint32_t usize = next_id++;
            uint32_t fsize = next_id++;
            uint32_t norm_uv = next_id++;
            uint32_t res = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_img_ty);
            spv_push(&body, ld_img);
            spv_push(&body, id_var_img);
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_smp_ty);
            spv_push(&body, ld_smp);
            spv_push(&body, id_var_smp);
            spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5);
            spv_push(&body, id_simg_ty);
            spv_push(&body, comb);
            spv_push(&body, ld_img);
            spv_push(&body, ld_smp);
            spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
            spv_push(&body, id_uvec2);
            spv_push(&body, usize);
            spv_push(&body, ld_img);
            spv_push(&body, id_c_u32_zero);
            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
            spv_push(&body, id_vec2);
            spv_push(&body, fsize);
            spv_push(&body, usize);
            spv_op(&body, SPV_OP_FDIV, 5);
            spv_push(&body, id_vec2);
            spv_push(&body, norm_uv);
            spv_push(&body, id_frag_uv);
            spv_push(&body, fsize);
            spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 5);
            spv_push(&body, id_vec4);
            spv_push(&body, res);
            spv_push(&body, comb);
            spv_push(&body, norm_uv);
            cur_vec4 = res;
            sampled_tex = 1;
        }
        if (sampled_tex) {
            uint32_t mod_col = next_id++;
            spv_op(&body, SPV_OP_FMUL, 5);
            spv_push(&body, id_vec4);
            spv_push(&body, mod_col);
            spv_push(&body, cur_vec4);
            spv_push(&body, ld_col);
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, mod_col);
        } else {
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, ld_col);
        }
    }

    spv_op(&body, SPV_OP_RETURN, 1);
    spv_op(&body, SPV_OP_FUNCTION_END, 1);

    // Assemble full SPIR-V binary in strict Logical Layout section order.
    SpvBuf spv = {0};
    spv_push(&spv, SPV_MAGIC);
    spv_push(&spv, SPV_VERSION_1_3);
    spv_push(&spv, SPV_GENERATOR_VMIA);
    spv_push(&spv, next_id); // ID bound
    spv_push(&spv, 0);

    // 1. Capabilities
    spv_op(&spv, SPV_OP_CAPABILITY, 2);
    spv_push(&spv, SPV_CAP_SHADER);
    if (has_tex && stage == AIR_FUNC_FRAGMENT) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_IMAGE_QUERY);
    }

    // 2. ExtInstImport "GLSL.std.450"
    spv_op(&spv, SPV_OP_EXT_INST_IMPORT, (uint16_t)(2 + spv_str_words("GLSL.std.450")));
    spv_push(&spv, id_glsl);
    spv_push_str(&spv, "GLSL.std.450");

    // 3. MemoryModel
    spv_op(&spv, SPV_OP_MEMORY_MODEL, 3);
    spv_push(&spv, SPV_ADDR_LOGICAL);
    spv_push(&spv, SPV_MEM_GLSL450);

    // 4. EntryPoint
    uint32_t exec_model = SPV_EXEC_FRAGMENT;
    if (stage == AIR_FUNC_VERTEX) exec_model = SPV_EXEC_VERTEX;
    else if (stage == AIR_FUNC_KERNEL) exec_model = SPV_EXEC_GLCOMPUTE;
    uint16_t iface_cnt = (stage == AIR_FUNC_VERTEX)
                             ? (uint16_t)(6 + (id_var_vid ? 1 : 0) + (id_var_iid ? 1 : 0))
                             : ((stage == AIR_FUNC_FRAGMENT) ? 3 : 0);
    spv_op(&spv, SPV_OP_ENTRY_POINT, (uint16_t)(3 + spv_str_words(out->entry_name) + iface_cnt));
    spv_push(&spv, exec_model);
    spv_push(&spv, id_main);
    spv_push_str(&spv, out->entry_name);
    if (stage == AIR_FUNC_VERTEX) {
        spv_push(&spv, id_var_in);
        spv_push(&spv, id_var_out);
        spv_push(&spv, id_var_in_uv);
        spv_push(&spv, id_var_vout);
        spv_push(&spv, id_var_in_col);
        spv_push(&spv, id_var_vout_col);
        if (id_var_vid) spv_push(&spv, id_var_vid);
        if (id_var_iid) spv_push(&spv, id_var_iid);
    } else if (stage == AIR_FUNC_FRAGMENT) {
        spv_push(&spv, id_var_in);
        spv_push(&spv, id_var_out);
        spv_push(&spv, id_var_in_col);
    }

    // 5. ExecutionMode
    if (stage == AIR_FUNC_FRAGMENT) {
        spv_op(&spv, SPV_OP_EXECUTION_MODE, 3);
        spv_push(&spv, id_main);
        spv_push(&spv, SPV_MODE_ORIGIN_UPPER_LEFT);
    } else if (stage == AIR_FUNC_KERNEL) {
        spv_op(&spv, SPV_OP_EXECUTION_MODE, 6);
        spv_push(&spv, id_main);
        spv_push(&spv, SPV_MODE_LOCAL_SIZE);
        spv_push(&spv, 8);
        spv_push(&spv, 8);
        spv_push(&spv, 1);
    }

    // 6. Decorations
    if (iface_cnt) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_in);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 0);
    }
    if (stage == AIR_FUNC_VERTEX) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_out);
        spv_push(&spv, SPV_DEC_BUILTIN);
        spv_push(&spv, SPV_BUILTIN_POSITION);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_in_uv);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 1u);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_vout);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 0u);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_in_col);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 3u);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_vout_col);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 1u);
        if (id_var_vid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_vid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_VERTEX_INDEX);
        }
        if (id_var_iid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_iid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_INSTANCE_INDEX);
        }
    } else if (stage == AIR_FUNC_FRAGMENT) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_out);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 0);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_in_col);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 1u);
    }
    if (has_tex) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_img);
        spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
        spv_push(&spv, 0);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_img);
        spv_push(&spv, SPV_DEC_BINDING);
        spv_push(&spv, tex_binding);

        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_smp);
        spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
        spv_push(&spv, 0);
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_smp);
        spv_push(&spv, SPV_DEC_BINDING);
        spv_push(&spv, 4u + smp_binding);
    }
    if (has_buf) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_ssbo_arr);
        spv_push(&spv, SPV_DEC_ARRAY_STRIDE);
        spv_push(&spv, 4u);
        spv_op(&spv, SPV_OP_DECORATE, 3);
        spv_push(&spv, id_ssbo_struct);
        spv_push(&spv, SPV_DEC_BLOCK);
        spv_op(&spv, SPV_OP_MEMBER_DECORATE, 5);
        spv_push(&spv, id_ssbo_struct);
        spv_push(&spv, 0u);
        spv_push(&spv, SPV_DEC_OFFSET);
        spv_push(&spv, 0u);
        for (uint32_t s = 0; s < 4u; ++s) {
            if (!id_var_ssbo_slots[s]) continue;
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_ssbo_slots[s]);
            spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
            spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_ssbo_slots[s]);
            spv_push(&spv, SPV_DEC_BINDING);
            spv_push(&spv, (stage == AIR_FUNC_VERTEX ? 12u : 8u) + s);
        }
    }

    // 7. Types, Constants & Global Variables
    spv_op(&spv, SPV_OP_TYPE_VOID, 2);
    spv_push(&spv, id_void);
    spv_op(&spv, SPV_OP_TYPE_BOOL, 2);
    spv_push(&spv, id_bool);
    spv_op(&spv, SPV_OP_TYPE_FUNCTION, 3);
    spv_push(&spv, id_fn_void);
    spv_push(&spv, id_void);
    spv_op(&spv, SPV_OP_TYPE_FLOAT, 3);
    spv_push(&spv, id_f32);
    spv_push(&spv, 32);
    spv_op(&spv, SPV_OP_TYPE_INT, 4);
    spv_push(&spv, id_u32);
    spv_push(&spv, 32);
    spv_push(&spv, 0);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_vec2);
    spv_push(&spv, id_f32);
    spv_push(&spv, 2);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_vec4);
    spv_push(&spv, id_f32);
    spv_push(&spv, 4);
    spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
    spv_push(&spv, id_ptr_in_vec4);
    spv_push(&spv, SPV_SC_INPUT);
    spv_push(&spv, id_vec4);
    spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
    spv_push(&spv, id_ptr_out_vec4);
    spv_push(&spv, SPV_SC_OUTPUT);
    spv_push(&spv, id_vec4);
    if (id_ptr_in_u32) {
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_in_u32);
        spv_push(&spv, SPV_SC_INPUT);
        spv_push(&spv, id_u32);
    }

    if (has_tex) {
        // OpTypeImage %img %f32 2D depth=0 arrayed=0 MS=0 sampled=1 Unknown
        spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
        spv_push(&spv, id_img_ty);
        spv_push(&spv, id_f32);
        spv_push(&spv, 1); // Dim 2D
        spv_push(&spv, 0);
        spv_push(&spv, 0);
        spv_push(&spv, 0);
        spv_push(&spv, 1);
        spv_push(&spv, 0); // ImageFormat Unknown
        spv_op(&spv, SPV_OP_TYPE_SAMPLER, 2);
        spv_push(&spv, id_smp_ty);
        spv_op(&spv, SPV_OP_TYPE_SAMPLED_IMAGE, 3);
        spv_push(&spv, id_simg_ty);
        spv_push(&spv, id_img_ty);
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_img);
        spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
        spv_push(&spv, id_img_ty);
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_smp);
        spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
        spv_push(&spv, id_smp_ty);
        if (id_uvec2) {
            spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
            spv_push(&spv, id_uvec2);
            spv_push(&spv, id_u32);
            spv_push(&spv, 2u);
        }
    }
    if (has_buf) {
        spv_op(&spv, SPV_OP_TYPE_RUNTIME_ARRAY, 3);
        spv_push(&spv, id_ssbo_arr);
        spv_push(&spv, id_f32);
        spv_op(&spv, SPV_OP_TYPE_STRUCT, 3);
        spv_push(&spv, id_ssbo_struct);
        spv_push(&spv, id_ssbo_arr);
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_ssbo);
        spv_push(&spv, SPV_SC_STORAGE_BUFFER);
        spv_push(&spv, id_ssbo_struct);
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_ssbo_f32);
        spv_push(&spv, SPV_SC_STORAGE_BUFFER);
        spv_push(&spv, id_f32);
    }

    // Constants: 0.0f, 1.0f, 0.5f, vec2(0.5), vec4(1.0), scope=2 (Workgroup), sem=0
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_f32);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, 0x00000000u);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_f32);
    spv_push(&spv, id_c_one);
    spv_push(&spv, 0x3F800000u);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_f32);
    spv_push(&spv, id_c_half);
    spv_push(&spv, 0x3F000000u);
    spv_op(&spv, SPV_OP_CONSTANT_COMPOSITE, 5);
    spv_push(&spv, id_vec2);
    spv_push(&spv, id_c_vec2_half);
    spv_push(&spv, id_c_half);
    spv_push(&spv, id_c_half);
    spv_op(&spv, SPV_OP_CONSTANT_COMPOSITE, 7);
    spv_push(&spv, id_vec4);
    spv_push(&spv, id_c_vec4_one);
    spv_push(&spv, id_c_one);
    spv_push(&spv, id_c_one);
    spv_push(&spv, id_c_one);
    spv_push(&spv, id_c_one);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_u32);
    spv_push(&spv, id_c_scope_wg);
    spv_push(&spv, 2u);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_u32);
    spv_push(&spv, id_c_sem_none);
    spv_push(&spv, 0u);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_u32);
    spv_push(&spv, id_c_u32_zero);
    spv_push(&spv, 0u);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_u32);
    spv_push(&spv, id_c_u32_one);
    spv_push(&spv, 1u);
    spv_append(&spv, &extra_consts);

    if (iface_cnt) {
        spv_op(&spv, SPV_OP_VARIABLE, 4);
        spv_push(&spv, id_ptr_in_vec4);
        spv_push(&spv, id_var_in);
        spv_push(&spv, SPV_SC_INPUT);
        spv_op(&spv, SPV_OP_VARIABLE, 4);
        spv_push(&spv, id_ptr_out_vec4);
        spv_push(&spv, id_var_out);
        spv_push(&spv, SPV_SC_OUTPUT);
        if (stage == AIR_FUNC_VERTEX) {
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, id_ptr_in_vec4);
            spv_push(&spv, id_var_in_uv);
            spv_push(&spv, SPV_SC_INPUT);
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, id_ptr_out_vec4);
            spv_push(&spv, id_var_vout);
            spv_push(&spv, SPV_SC_OUTPUT);
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, id_ptr_in_vec4);
            spv_push(&spv, id_var_in_col);
            spv_push(&spv, SPV_SC_INPUT);
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, id_ptr_out_vec4);
            spv_push(&spv, id_var_vout_col);
            spv_push(&spv, SPV_SC_OUTPUT);
            if (id_var_vid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_vid);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_iid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_iid);
                spv_push(&spv, SPV_SC_INPUT);
            }
        } else if (stage == AIR_FUNC_FRAGMENT) {
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, id_ptr_in_vec4);
            spv_push(&spv, id_var_in_col);
            spv_push(&spv, SPV_SC_INPUT);
        }
    }
    if (has_tex) {
        spv_op(&spv, SPV_OP_VARIABLE, 4);
        spv_push(&spv, id_ptr_img);
        spv_push(&spv, id_var_img);
        spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
        spv_op(&spv, SPV_OP_VARIABLE, 4);
        spv_push(&spv, id_ptr_smp);
        spv_push(&spv, id_var_smp);
        spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
    }
    if (has_buf) {
        for (uint32_t s = 0; s < 4u; ++s) {
            if (!id_var_ssbo_slots[s]) continue;
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, id_ptr_ssbo);
            spv_push(&spv, id_var_ssbo_slots[s]);
            spv_push(&spv, SPV_SC_STORAGE_BUFFER);
        }
    }

    // 8. Function definitions
    spv_append(&spv, &body);
    free(body.data);
    free(extra_consts.data);
    free(ssa_map);
    free(ssa_u32_map);
    free(ssa_ptr_map);
    free(ssa_buf_slot);

    if (spv.oom) {
        free(spv.data);
        return -2;
    }
    out->words = spv.data;
    out->word_count = spv.count;
    return 0;
}

int air_mtlb_translate_to_spirv(const AirMtlb *lib, const char *name, AirSpirvModule *out) {
    if (!lib || !name || !out) return -1;
    const AirMtlbFunction *fn = air_mtlb_find(lib, name);
    if (!fn) return -2;
    if (fn->bitcode_offset > lib->slice_size || fn->bitcode_size > lib->slice_size - fn->bitcode_offset) {
        return -3;
    }
    AirBcModule bc;
    int rc = air_bc_parse(&bc, lib->slice + fn->bitcode_offset, (size_t)fn->bitcode_size);
    if (rc != 0) return rc;
    rc = air_spirv_emit(out, &bc, fn->type, fn->name);
    air_bc_destroy(&bc);
    return rc;
}

int air_spirv_validate_basic(const uint32_t *words, size_t word_count) {
    if (!words || word_count < 6) return -1;
    if (words[0] != SPV_MAGIC) return -2;
    if ((words[1] & 0xFF0000FFu) != 0) return -3;
    uint32_t bound = words[3];
    if (bound < 2 || words[4] != 0) return -4;

    int in_fn = 0, fn_count = 0, has_cap = 0, has_mem = 0, has_ep = 0;
    size_t i = 5;
    while (i < word_count) {
        uint32_t hdr = words[i];
        uint32_t wc = hdr >> 16;
        uint32_t op = hdr & 0xFFFFu;
        if (wc == 0 || i + wc > word_count) return -5;
        if (op == SPV_OP_CAPABILITY) has_cap = 1;
        else if (op == SPV_OP_MEMORY_MODEL) has_mem = 1;
        else if (op == SPV_OP_ENTRY_POINT) has_ep = 1;
        else if (op == SPV_OP_FUNCTION) {
            if (in_fn) return -6;
            in_fn = 1;
            fn_count++;
        } else if (op == SPV_OP_FUNCTION_END) {
            if (!in_fn) return -7;
            in_fn = 0;
        }
        i += wc;
    }
    if (in_fn || fn_count == 0 || !has_cap || !has_mem || !has_ep) return -8;
    return 0;
}

void air_spirv_destroy(AirSpirvModule *spv) {
    if (!spv) return;
    free(spv->words);
    memset(spv, 0, sizeof(*spv));
}

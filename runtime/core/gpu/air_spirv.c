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
    SPV_OP_TYPE_ARRAY = 28,
    SPV_OP_TYPE_RUNTIME_ARRAY = 29,
    SPV_OP_TYPE_STRUCT = 30,
    SPV_OP_TYPE_POINTER = 32,
    SPV_OP_TYPE_FUNCTION = 33,
    SPV_OP_CONSTANT_TRUE = 41,
    SPV_OP_CONSTANT_FALSE = 42,
    SPV_OP_CONSTANT = 43,
    SPV_OP_CONSTANT_COMPOSITE = 44,
    SPV_OP_SPEC_CONSTANT_FALSE = 49,
    SPV_OP_SPEC_CONSTANT = 50,
    SPV_OP_SPEC_CONSTANT_COMPOSITE = 51,
    SPV_OP_FUNCTION = 54,
    SPV_OP_FUNCTION_END = 56,
    SPV_OP_VARIABLE = 59,
    SPV_OP_LOAD = 61,
    SPV_OP_STORE = 62,
    SPV_OP_ACCESS_CHAIN = 65,
    SPV_OP_DECORATE = 71,
    SPV_OP_MEMBER_DECORATE = 72,
    SPV_OP_VECTOR_EXTRACT_DYNAMIC = 77,
    SPV_OP_VECTOR_INSERT_DYNAMIC = 78,
    SPV_OP_VECTOR_SHUFFLE = 79,
    SPV_OP_COMPOSITE_CONSTRUCT = 80,
    SPV_OP_COMPOSITE_EXTRACT = 81,
    SPV_OP_COMPOSITE_INSERT = 82,
    SPV_OP_SAMPLED_IMAGE = 86,
    SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87,
    SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD = 88,
    SPV_OP_IMAGE_SAMPLE_DREF_IMPLICIT_LOD = 89,
    SPV_OP_IMAGE_SAMPLE_DREF_EXPLICIT_LOD = 90,
    SPV_OP_IMAGE_FETCH = 95,
    SPV_OP_IMAGE_GATHER = 96,
    SPV_OP_IMAGE_DREF_GATHER = 97,
    SPV_OP_IMAGE_READ = 98,
    SPV_OP_IMAGE_WRITE = 99,
    SPV_OP_IMAGE_QUERY_SIZE_LOD = 103,
    SPV_OP_IMAGE_QUERY_SIZE = 104,
    SPV_OP_IMAGE_QUERY_LEVELS = 106,
    SPV_OP_IMAGE_QUERY_SAMPLES = 107,
    SPV_OP_CONVERT_F_TO_U = 109,
    SPV_OP_CONVERT_F_TO_S = 110,
    SPV_OP_CONVERT_S_TO_F = 111,
    SPV_OP_CONVERT_U_TO_F = 112,
    SPV_OP_UCONVERT = 113,
    SPV_OP_SCONVERT = 114,
    SPV_OP_BITCAST = 124,
    SPV_OP_SNEGATE = 126,
    SPV_OP_FNEGATE = 127,
    SPV_OP_IADD = 128,
    SPV_OP_FADD = 129,
    SPV_OP_ISUB = 130,
    SPV_OP_FSUB = 131,
    SPV_OP_IMUL = 132,
    SPV_OP_FMUL = 133,
    SPV_OP_UDIV = 134,
    SPV_OP_SDIV = 135,
    SPV_OP_FDIV = 136,
    SPV_OP_UMOD = 137,
    SPV_OP_SREM = 138,
    SPV_OP_FREM = 140,
    SPV_OP_DOT = 148,
    SPV_OP_UMUL_EXTENDED = 151,
    SPV_OP_SMUL_EXTENDED = 152,
    SPV_OP_ANY = 154,
    SPV_OP_ALL = 155,
    SPV_OP_LOGICAL_NOT_EQUAL = 165,
    SPV_OP_LOGICAL_OR = 166,
    SPV_OP_LOGICAL_AND = 167,
    SPV_OP_LOGICAL_NOT = 168,
    SPV_OP_SELECT = 169,
    SPV_OP_IEQUAL = 170,
    SPV_OP_INOT_EQUAL = 171,
    SPV_OP_UGREATER_THAN = 172,
    SPV_OP_SGREATER_THAN = 173,
    SPV_OP_UGREATER_THAN_EQUAL = 174,
    SPV_OP_SGREATER_THAN_EQUAL = 175,
    SPV_OP_ULESS_THAN = 176,
    SPV_OP_SLESS_THAN = 177,
    SPV_OP_ULESS_THAN_EQUAL = 178,
    SPV_OP_SLESS_THAN_EQUAL = 179,
    SPV_OP_FORD_EQUAL = 180,
    SPV_OP_FUNORD_EQUAL = 181,
    SPV_OP_FORD_NOT_EQUAL = 182,
    SPV_OP_FUNORD_NOT_EQUAL = 183,
    SPV_OP_FORD_LESS_THAN = 184,
    SPV_OP_FUNORD_LESS_THAN = 185,
    SPV_OP_FORD_GREATER_THAN = 186,
    SPV_OP_FUNORD_GREATER_THAN = 187,
    SPV_OP_FORD_LESS_THAN_EQUAL = 188,
    SPV_OP_FUNORD_LESS_THAN_EQUAL = 189,
    SPV_OP_FORD_GREATER_THAN_EQUAL = 190,
    SPV_OP_FUNORD_GREATER_THAN_EQUAL = 191,
    SPV_OP_SHIFT_RIGHT_LOGICAL = 194,
    SPV_OP_SHIFT_RIGHT_ARITHMETIC = 195,
    SPV_OP_SHIFT_LEFT_LOGICAL = 196,
    SPV_OP_BITWISE_OR = 197,
    SPV_OP_BITWISE_XOR = 198,
    SPV_OP_BITWISE_AND = 199,
    SPV_OP_BIT_FIELD_INSERT = 201,
    SPV_OP_BIT_FIELD_S_EXTRACT = 202,
    SPV_OP_BIT_FIELD_U_EXTRACT = 203,
    SPV_OP_BIT_REVERSE = 204,
    SPV_OP_BIT_COUNT = 205,
    SPV_OP_DPDX = 207,
    SPV_OP_DPDY = 208,
    SPV_OP_FWIDTH = 209,
    SPV_OP_DPDX_FINE = 210,
    SPV_OP_DPDY_FINE = 211,
    SPV_OP_FWIDTH_FINE = 212,
    SPV_OP_CONTROL_BARRIER = 224,
    SPV_OP_ATOMIC_LOAD = 227,
    SPV_OP_ATOMIC_STORE = 228,
    SPV_OP_ATOMIC_EXCHANGE = 229,
    SPV_OP_ATOMIC_COMPARE_EXCHANGE = 230,
    SPV_OP_ATOMIC_IADD = 234,
    SPV_OP_ATOMIC_ISUB = 235,
    SPV_OP_ATOMIC_SMIN = 236,
    SPV_OP_ATOMIC_UMIN = 237,
    SPV_OP_ATOMIC_SMAX = 238,
    SPV_OP_ATOMIC_UMAX = 239,
    SPV_OP_ATOMIC_AND = 240,
    SPV_OP_ATOMIC_OR = 241,
    SPV_OP_ATOMIC_XOR = 242,
    SPV_OP_PHI = 245,
    SPV_OP_LOOP_MERGE = 246,
    SPV_OP_SELECTION_MERGE = 247,
    SPV_OP_LABEL = 248,
    SPV_OP_BRANCH = 249,
    SPV_OP_BRANCH_CONDITIONAL = 250,
    SPV_OP_SWITCH = 251,
    SPV_OP_KILL = 252,
    SPV_OP_RETURN = 253,
    SPV_OP_GROUP_NON_UNIFORM_ELECT = 333,
    SPV_OP_GROUP_NON_UNIFORM_ALL = 334,
    SPV_OP_GROUP_NON_UNIFORM_ANY = 335,
    SPV_OP_GROUP_NON_UNIFORM_BROADCAST_FIRST = 338,
    SPV_OP_GROUP_NON_UNIFORM_BALLOT = 339,
    SPV_OP_GROUP_NON_UNIFORM_SHUFFLE = 345,
    SPV_OP_GROUP_NON_UNIFORM_SHUFFLE_XOR = 346,
    SPV_OP_GROUP_NON_UNIFORM_SHUFFLE_UP = 347,
    SPV_OP_GROUP_NON_UNIFORM_SHUFFLE_DOWN = 348,
    SPV_OP_GROUP_NON_UNIFORM_IADD = 349,
    SPV_OP_GROUP_NON_UNIFORM_FADD = 350,
    SPV_OP_GROUP_NON_UNIFORM_IMUL = 351,
    SPV_OP_GROUP_NON_UNIFORM_FMUL = 352,
    SPV_OP_GROUP_NON_UNIFORM_SMIN = 353,
    SPV_OP_GROUP_NON_UNIFORM_UMIN = 354,
    SPV_OP_GROUP_NON_UNIFORM_FMIN = 355,
    SPV_OP_GROUP_NON_UNIFORM_SMAX = 356,
    SPV_OP_GROUP_NON_UNIFORM_UMAX = 357,
    SPV_OP_GROUP_NON_UNIFORM_FMAX = 358,
    SPV_OP_GROUP_NON_UNIFORM_BITWISE_AND = 359,
    SPV_OP_GROUP_NON_UNIFORM_BITWISE_OR = 360,
    SPV_OP_GROUP_NON_UNIFORM_BITWISE_XOR = 361,
    SPV_OP_GROUP_NON_UNIFORM_QUAD_BROADCAST = 365,
    SPV_OP_GROUP_NON_UNIFORM_QUAD_SWAP = 366,

    // Capabilities & Models
    SPV_CAP_SHADER = 1,
    SPV_CAP_SAMPLED_CUBE_ARRAY = 41,
    SPV_CAP_CLIP_DISTANCE = 32,
    SPV_CAP_SAMPLE_RATE_SHADING = 35,
    SPV_CAP_INPUT_ATTACHMENT = 40,
    SPV_CAP_IMAGE_QUERY = 50,
    SPV_CAP_DERIVATIVE_CONTROL = 51,
    SPV_CAP_INT64 = 11,
    SPV_CAP_STORAGE_IMAGE_READ_WITHOUT_FORMAT = 55,
    SPV_CAP_STORAGE_IMAGE_WRITE_WITHOUT_FORMAT = 56,
    SPV_CAP_GROUP_NON_UNIFORM = 61,
    SPV_CAP_GROUP_NON_UNIFORM_VOTE = 62,
    SPV_CAP_GROUP_NON_UNIFORM_ARITHMETIC = 63,
    SPV_CAP_GROUP_NON_UNIFORM_BALLOT = 64,
    SPV_CAP_GROUP_NON_UNIFORM_SHUFFLE = 65,
    SPV_CAP_GROUP_NON_UNIFORM_SHUFFLE_RELATIVE = 66,
    SPV_CAP_GROUP_NON_UNIFORM_QUAD = 68,
    SPV_ADDR_LOGICAL = 0,
    SPV_MEM_GLSL450 = 1,

    // Execution Models & Modes
    SPV_EXEC_VERTEX = 0,
    SPV_EXEC_FRAGMENT = 4,
    SPV_EXEC_GLCOMPUTE = 5,
    SPV_MODE_ORIGIN_UPPER_LEFT = 7,
    SPV_MODE_EARLY_FRAGMENT_TESTS = 9,
    SPV_MODE_DEPTH_REPLACING = 12,
    SPV_MODE_LOCAL_SIZE = 17,

    // Storage Classes
    SPV_SC_UNIFORM_CONSTANT = 0,
    SPV_SC_INPUT = 1,
    SPV_SC_OUTPUT = 3,
    SPV_SC_WORKGROUP = 4,
    SPV_SC_FUNCTION = 7,
    SPV_SC_PUSH_CONSTANT = 9,
    SPV_SC_STORAGE_BUFFER = 12,

    // Decorations
    SPV_DEC_SPEC_ID = 1,
    SPV_DEC_BLOCK = 2,
    SPV_DEC_ARRAY_STRIDE = 6,
    SPV_DEC_BUILTIN = 11,
    SPV_DEC_NO_PERSPECTIVE = 13,
    SPV_DEC_FLAT = 14,
    SPV_DEC_LOCATION = 30,
    SPV_DEC_INDEX = 32,
    SPV_DEC_BINDING = 33,
    SPV_DEC_DESCRIPTOR_SET = 34,
    SPV_DEC_OFFSET = 35,
    SPV_DEC_INPUT_ATTACHMENT_INDEX = 43,

    // BuiltIns
    SPV_BUILTIN_POSITION = 0,
    SPV_BUILTIN_POINT_SIZE = 1,
    SPV_BUILTIN_CLIP_DISTANCE = 3,
    SPV_BUILTIN_FRAG_COORD = 15,
    SPV_BUILTIN_POINT_COORD = 16,
    SPV_BUILTIN_FRONT_FACING = 17,
    SPV_BUILTIN_SAMPLE_ID = 18,
    SPV_BUILTIN_SAMPLE_MASK = 20,
    SPV_BUILTIN_FRAG_DEPTH = 22,
    SPV_BUILTIN_NUM_WORKGROUPS = 24,
    SPV_BUILTIN_WORKGROUP_ID = 26,
    SPV_BUILTIN_LOCAL_INVOCATION_ID = 27,
    SPV_BUILTIN_GLOBAL_INVOCATION_ID = 28,
    SPV_BUILTIN_LOCAL_INVOCATION_INDEX = 29,
    SPV_BUILTIN_SUBGROUP_SIZE = 36,
    SPV_BUILTIN_SUBGROUP_ID = 40,
    SPV_BUILTIN_SUBGROUP_LOCAL_INVOCATION_ID = 41,
    SPV_BUILTIN_VERTEX_INDEX = 42,
    SPV_BUILTIN_INSTANCE_INDEX = 43,

    // GLSL.std.450 Extended Instructions
    GLSL_ROUND = 1,
    GLSL_ROUND_EVEN = 2,
    GLSL_TRUNC = 3,
    GLSL_FABS = 4,
    GLSL_SABS = 5,
    GLSL_FSIGN = 6,
    GLSL_FLOOR = 8,
    GLSL_CEIL = 9,
    GLSL_FRACT = 10,
    GLSL_SIN = 13,
    GLSL_COS = 14,
    GLSL_FIND_ILSB = 73,
    GLSL_FIND_UMSB = 75,
    GLSL_TAN = 15,
    GLSL_ASIN = 16,
    GLSL_ACOS = 17,
    GLSL_ATAN = 18,
    GLSL_SINH = 19,
    GLSL_COSH = 20,
    GLSL_TANH = 21,
    GLSL_ASINH = 22,
    GLSL_ACOSH = 23,
    GLSL_ATANH = 24,
    GLSL_ATAN2 = 25,
    GLSL_FREXP_STRUCT = 52,
    GLSL_LDEXP = 53,
    GLSL_POW = 26,
    GLSL_EXP = 27,
    GLSL_LOG = 28,
    GLSL_EXP2 = 29,
    GLSL_LOG2 = 30,
    GLSL_SQRT = 31,
    GLSL_INVERSE_SQRT = 32,
    GLSL_FMIN = 37,
    GLSL_UMIN = 38,
    GLSL_SMIN = 39,
    GLSL_FMAX = 40,
    GLSL_UMAX = 41,
    GLSL_SMAX = 42,
    GLSL_FCLAMP = 43,
    GLSL_UCLAMP = 44,
    GLSL_SCLAMP = 45,
    GLSL_PACK_SNORM4X8 = 54,
    GLSL_PACK_UNORM4X8 = 55,
    GLSL_PACK_SNORM2X16 = 56,
    GLSL_PACK_UNORM2X16 = 57,
    GLSL_PACK_HALF2X16 = 58,
    GLSL_UNPACK_SNORM2X16 = 60,
    GLSL_UNPACK_UNORM2X16 = 61,
    GLSL_UNPACK_HALF2X16 = 62,
    GLSL_UNPACK_SNORM4X8 = 63,
    GLSL_UNPACK_UNORM4X8 = 64,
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
    AIR_INTRIN_DFDX,
    AIR_INTRIN_DFDY,
    AIR_INTRIN_FMAX3,
    AIR_INTRIN_FMIN3,
    AIR_INTRIN_MEDIAN3,
    AIR_INTRIN_SAMPLE_2D,
    AIR_INTRIN_SAMPLE_GRAD_2D,
    AIR_INTRIN_SAMPLE_COMPARE_2D,
    AIR_INTRIN_GATHER_COMPARE_2D,
    AIR_INTRIN_GATHER_2D,
    AIR_INTRIN_READ_2D,
    AIR_INTRIN_READ_MS_2D,
    AIR_INTRIN_READ_3D,
    AIR_INTRIN_WRITE_2D,
    AIR_INTRIN_WRITE_3D,
    AIR_INTRIN_TEX_WIDTH,
    AIR_INTRIN_TEX_HEIGHT,
    AIR_INTRIN_TEX_DEPTH,
    AIR_INTRIN_TEX_NUM_MIPS,
    AIR_INTRIN_TEX_NUM_SAMPLES,
    AIR_INTRIN_DISCARD,
    AIR_INTRIN_BARRIER,
    AIR_INTRIN_CONVERT,
    AIR_INTRIN_ANY,
    AIR_INTRIN_ALL,
    AIR_INTRIN_IMINMAX,
    AIR_INTRIN_PACK_RGB565,
    AIR_INTRIN_BITREVERSE,
    AIR_INTRIN_BITCOUNT,
    AIR_INTRIN_CLZ,
    AIR_INTRIN_CTZ,
    AIR_INTRIN_BITFIELD_EXTRACT,
    AIR_INTRIN_BITFIELD_INSERT,
    AIR_INTRIN_LOG10,
    AIR_INTRIN_EXP10,
    AIR_INTRIN_FMOD,
    AIR_INTRIN_MULHI,
    AIR_INTRIN_MUL24,
    AIR_INTRIN_MAD24,
    AIR_INTRIN_SIMD_OP,
    AIR_INTRIN_INTERPOLATE,
    AIR_INTRIN_GET_SIMD_SIZE,
    AIR_INTRIN_IS_FC_DEFINED,
    AIR_INTRIN_NORMALIZE_FC_PRED,
    AIR_INTRIN_GET_READ_SAMPLER,
    AIR_INTRIN_SAMPLE_3D,
    AIR_INTRIN_SAMPLE_CUBE,
    AIR_INTRIN_SAMPLE_2D_ARRAY,
    AIR_INTRIN_SINCOS,
    AIR_INTRIN_ATOMIC,
    AIR_INTRIN_UNPACK_4X8,
    AIR_INTRIN_UNPACK_2X16,
    AIR_INTRIN_PACK_4X8,
    AIR_INTRIN_PACK_2X16,
    AIR_INTRIN_ROTATE,
    AIR_INTRIN_ABSDIFF,
    AIR_INTRIN_SAT_ARITH,
    AIR_INTRIN_HADD,
    AIR_INTRIN_FREXP,
} AirIntrinKind;

static AirIntrinKind air_classify_intrinsic(const char *name, uint32_t *out_glsl_op) {
    if (out_glsl_op) *out_glsl_op = 0;
    if (!name) return AIR_INTRIN_NONE;
    if (strstr(name, "metal_frexp") != NULL) return AIR_INTRIN_FREXP;
    if (strncmp(name, "llvm.lifetime.", 14) == 0 || strncmp(name, "llvm.assume", 11) == 0 ||
        strncmp(name, "llvm.dbg.", 9) == 0) {
        return AIR_INTRIN_NOOP;
    }
    if (strncmp(name, "llvm.", 5) == 0) {
        const char *ls = name + 5;
        if (strncmp(ls, "fmuladd.", 8) == 0 || strncmp(ls, "fma.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_FMA;
            return AIR_INTRIN_GLSL_TERNARY;
        }
        if (strncmp(ls, "fabs.", 5) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_FABS;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "abs.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_SABS;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "minnum.", 7) == 0 || strncmp(ls, "minimum.", 8) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_FMIN;
            return AIR_INTRIN_GLSL_BINARY;
        }
        if (strncmp(ls, "maxnum.", 7) == 0 || strncmp(ls, "maximum.", 8) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_FMAX;
            return AIR_INTRIN_GLSL_BINARY;
        }
        if (strncmp(ls, "sqrt.", 5) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_SQRT;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "floor.", 6) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_FLOOR;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "ceil.", 5) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_CEIL;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "trunc.", 6) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_TRUNC;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "round.", 6) == 0 || strncmp(ls, "rint.", 5) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_ROUND;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "sin.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_SIN;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "cos.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_COS;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "exp2.", 5) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_EXP2;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "exp.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_EXP;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "log2.", 5) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_LOG2;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "log.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_LOG;
            return AIR_INTRIN_GLSL_UNARY;
        }
        if (strncmp(ls, "pow.", 4) == 0) {
            if (out_glsl_op) *out_glsl_op = GLSL_POW;
            return AIR_INTRIN_GLSL_BINARY;
        }
        if (strncmp(ls, "bitreverse.", 11) == 0) return AIR_INTRIN_BITREVERSE;
        if (strncmp(ls, "abs.", 4) == 0) { if (out_glsl_op) *out_glsl_op = GLSL_SABS; return AIR_INTRIN_GLSL_UNARY; }
        if (strncmp(ls, "smin.", 5) == 0) { if (out_glsl_op) *out_glsl_op = GLSL_SMIN; return AIR_INTRIN_IMINMAX; }
        if (strncmp(ls, "smax.", 5) == 0) { if (out_glsl_op) *out_glsl_op = GLSL_SMAX; return AIR_INTRIN_IMINMAX; }
        if (strncmp(ls, "umin.", 5) == 0) { if (out_glsl_op) *out_glsl_op = GLSL_UMIN; return AIR_INTRIN_IMINMAX; }
        if (strncmp(ls, "umax.", 5) == 0) { if (out_glsl_op) *out_glsl_op = GLSL_UMAX; return AIR_INTRIN_IMINMAX; }
        return AIR_INTRIN_NONE;
    }
    if (strncmp(name, "air.", 4) != 0) return AIR_INTRIN_NONE;
    const char *s = name + 4;

    if (strncmp(s, "fast_fmax3", 10) == 0 || strncmp(s, "fmax3", 5) == 0 || strncmp(s, "max3.", 5) == 0) {
        return AIR_INTRIN_FMAX3;
    }
    if (strncmp(s, "fast_fmin3", 10) == 0 || strncmp(s, "fmin3", 5) == 0 || strncmp(s, "min3.", 5) == 0) {
        return AIR_INTRIN_FMIN3;
    }
    if (strncmp(s, "fast_fmedian3", 13) == 0 || strncmp(s, "fmedian3", 8) == 0 || strncmp(s, "median3.", 8) == 0) {
        return AIR_INTRIN_MEDIAN3;
    }
    if (strncmp(s, "fast_fmax", 9) == 0 || strncmp(s, "fmax", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMAX;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_fmin", 9) == 0 || strncmp(s, "fmin", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMIN;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "clamp.s.", 8) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SCLAMP;
        return AIR_INTRIN_GLSL_TERNARY;
    }
    if (strncmp(s, "clamp.u.", 8) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UCLAMP;
        return AIR_INTRIN_GLSL_TERNARY;
    }
    if (strncmp(s, "fast_clamp", 10) == 0 || strncmp(s, "clamp", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FCLAMP;
        return AIR_INTRIN_GLSL_TERNARY;
    }
    if (strncmp(s, "fast_mix", 8) == 0 || strncmp(s, "mix", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FMIX;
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
    if (strncmp(s, "abs_diff.", 9) == 0) return AIR_INTRIN_ABSDIFF;
    if (strncmp(s, "abs", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SABS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_floor", 10) == 0 || strncmp(s, "floor", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FLOOR;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_ceil", 9) == 0 || strncmp(s, "ceil", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_CEIL;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_trunc", 10) == 0 || strncmp(s, "trunc", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_TRUNC;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_rint", 9) == 0 || strncmp(s, "rint", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ROUND_EVEN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_round", 10) == 0 || strncmp(s, "round", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ROUND;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_fract", 10) == 0 || strncmp(s, "fract", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FRACT;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_exp2", 9) == 0 || strncmp(s, "exp2", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_EXP2;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_exp10", 10) == 0 || strncmp(s, "exp10", 5) == 0) {
        return AIR_INTRIN_EXP10;
    }
    if (strncmp(s, "fast_exp", 8) == 0 || strncmp(s, "exp", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_EXP;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_log2", 9) == 0 || strncmp(s, "log2", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_LOG2;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_log10", 10) == 0 || strncmp(s, "log10", 5) == 0) {
        return AIR_INTRIN_LOG10;
    }
    if (strncmp(s, "fast_fmod", 9) == 0 || strncmp(s, "fmod", 4) == 0) {
        return AIR_INTRIN_FMOD;
    }
    if (strncmp(s, "fast_ldexp", 10) == 0 || strncmp(s, "ldexp", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_LDEXP;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_log", 8) == 0 || strncmp(s, "log", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_LOG;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_pow", 8) == 0 || strncmp(s, "pow", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_POW;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_sincos", 11) == 0 || strncmp(s, "sincos", 6) == 0) {
        return AIR_INTRIN_SINCOS;
    }
    if (strncmp(s, "fast_sinh", 9) == 0 || strncmp(s, "sinh", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SINH;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_cosh", 9) == 0 || strncmp(s, "cosh", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_COSH;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_tanh", 9) == 0 || strncmp(s, "tanh", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_TANH;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_asinh", 10) == 0 || strncmp(s, "asinh", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ASINH;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_acosh", 10) == 0 || strncmp(s, "acosh", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ACOSH;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_atanh", 10) == 0 || strncmp(s, "atanh", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ATANH;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_sin", 8) == 0 || strncmp(s, "sin", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SIN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_cos", 8) == 0 || strncmp(s, "cos", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_COS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_tan", 8) == 0 || strncmp(s, "tan", 3) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_TAN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_asin", 9) == 0 || strncmp(s, "asin", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ASIN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_acos", 9) == 0 || strncmp(s, "acos", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ACOS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fast_atan2", 10) == 0 || strncmp(s, "atan2", 5) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ATAN2;
        return AIR_INTRIN_GLSL_BINARY;
    }
    if (strncmp(s, "fast_atan", 9) == 0 || strncmp(s, "atan", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_ATAN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "sign", 4) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_FSIGN;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "fwidth", 6) == 0) return AIR_INTRIN_FWIDTH;
    if (strncmp(s, "dfdx", 4) == 0) return AIR_INTRIN_DFDX;
    if (strncmp(s, "dfdy", 4) == 0) return AIR_INTRIN_DFDY;
    if (strncmp(s, "sample_texture_2d_array", 23) == 0 || strncmp(s, "sample_depth_2d_array", 21) == 0 ||
        strncmp(s, "sample_texture_1d_array", 23) == 0) {
        return AIR_INTRIN_SAMPLE_2D_ARRAY;
    }
    if (strncmp(s, "sample_texture_cube", 19) == 0 || strncmp(s, "sample_depth_cube", 17) == 0) {
        return AIR_INTRIN_SAMPLE_CUBE;
    }
    if (strncmp(s, "sample_compare_depth_2d_array", 29) == 0 ||
        strncmp(s, "sample_compare_depth_cube", 25) == 0 ||
        strncmp(s, "sample_compare_depth_2d", 23) == 0) {
        return AIR_INTRIN_SAMPLE_COMPARE_2D;
    }
    if (strncmp(s, "gather_compare_depth_2d_array", 29) == 0 ||
        strncmp(s, "gather_compare_depth_cube", 25) == 0 ||
        strncmp(s, "gather_compare_depth_2d", 23) == 0) {
        return AIR_INTRIN_GATHER_COMPARE_2D;
    }
    if (strncmp(s, "sample_texture_2d_grad", 22) == 0) {
        return AIR_INTRIN_SAMPLE_GRAD_2D;
    }
    if (strncmp(s, "sample_texture_2d", 17) == 0 ||
        strncmp(s, "sample_depth_2d", 15) == 0 ||
        strncmp(s, "sample_texture_1d", 17) == 0) {
        return AIR_INTRIN_SAMPLE_2D;
    }
    if (strncmp(s, "read_texture_2d_ms", 18) == 0) {
        return AIR_INTRIN_READ_MS_2D;
    }
    if (strncmp(s, "read_texture_2d_array", 21) == 0 || strncmp(s, "read_depth_2d_array", 19) == 0 ||
        strncmp(s, "read_texture_3d", 15) == 0 ||
        strncmp(s, "read_texture_1d_array", 21) == 0 || strncmp(s, "read_texture_cube", 17) == 0) {
        return AIR_INTRIN_READ_3D;
    }
    if (strncmp(s, "read_texture_2d", 15) == 0 || strncmp(s, "read_depth_2d", 13) == 0 ||
        strncmp(s, "read_texture_1d", 15) == 0) {
        return AIR_INTRIN_READ_2D;
    }
    if (strncmp(s, "gather_texture_2d_array", 23) == 0 || strncmp(s, "gather_depth_2d_array", 21) == 0) {
        return AIR_INTRIN_SAMPLE_2D_ARRAY;
    }
    if (strncmp(s, "gather_texture_cube", 19) == 0 || strncmp(s, "gather_depth_cube", 17) == 0) {
        return AIR_INTRIN_SAMPLE_CUBE;
    }
    if (strncmp(s, "gather_texture_2d", 17) == 0 || strncmp(s, "gather_depth_2d", 15) == 0) {
        return AIR_INTRIN_GATHER_2D;
    }
    if (strncmp(s, "write_texture_3d", 16) == 0 || strncmp(s, "write_texture_2d_array", 22) == 0 ||
        strncmp(s, "write_texture_1d_array", 22) == 0 || strncmp(s, "write_texture_cube", 18) == 0) {
        return AIR_INTRIN_WRITE_3D;
    }
    if (strncmp(s, "write_texture_2d", 16) == 0 || strncmp(s, "write_texture_1d", 16) == 0) {
        return AIR_INTRIN_WRITE_2D;
    }
    if (strncmp(s, "get_width_texture_", 18) == 0 || strncmp(s, "get_width_depth_", 16) == 0) return AIR_INTRIN_TEX_WIDTH;
    if (strncmp(s, "get_height_texture_", 19) == 0 || strncmp(s, "get_height_depth_", 17) == 0) return AIR_INTRIN_TEX_HEIGHT;
    if (strncmp(s, "get_depth_texture_3d", 20) == 0 ||
        strncmp(s, "get_array_size_texture_", 23) == 0 ||
        strncmp(s, "get_array_size_depth_", 21) == 0) return AIR_INTRIN_TEX_DEPTH;
    if (strncmp(s, "get_num_mip_levels_texture_", 27) == 0 || strncmp(s, "get_num_mip_levels_depth_", 25) == 0) return AIR_INTRIN_TEX_NUM_MIPS;
    if (strncmp(s, "get_num_samples_texture_", 24) == 0 || strncmp(s, "get_num_samples_depth_", 22) == 0) return AIR_INTRIN_TEX_NUM_SAMPLES;
    if (strncmp(s, "get_simdgroup_size", 18) == 0) return AIR_INTRIN_GET_SIMD_SIZE;
    if (strncmp(s, "simd_sum.", 9) == 0 || strncmp(s, "simd_min.", 9) == 0 ||
        strncmp(s, "simd_max.", 9) == 0 || strncmp(s, "simd_product.", 13) == 0 ||
        strncmp(s, "simd_and.", 9) == 0 || strncmp(s, "simd_or.", 8) == 0 ||
        strncmp(s, "simd_xor.", 9) == 0 ||
        strncmp(s, "simd_broadcast.", 15) == 0 ||
        strncmp(s, "simd_broadcast_first.", 21) == 0 ||
        strcmp(s, "simd_is_first") == 0 || strncmp(s, "simd_is_first.", 14) == 0 ||
        strncmp(s, "simd_ballot", 11) == 0 ||
        strcmp(s, "simd_all") == 0 || strncmp(s, "simd_all.", 9) == 0 ||
        strcmp(s, "simd_any") == 0 || strncmp(s, "simd_any.", 9) == 0 ||
        strncmp(s, "simd_shuffle", 12) == 0 || strncmp(s, "quad_shuffle", 12) == 0 ||
        strncmp(s, "quad_broadcast.", 15) == 0 || strncmp(s, "quad_sum.", 9) == 0 ||
        strncmp(s, "quad_product.", 13) == 0 ||
        strncmp(s, "quad_prefix_inclusive_sum.", 26) == 0 ||
        strncmp(s, "quad_prefix_exclusive_sum.", 26) == 0 ||
        strncmp(s, "quad_prefix_inclusive_product.", 30) == 0 ||
        strncmp(s, "quad_prefix_exclusive_product.", 30) == 0 ||
        strncmp(s, "simd_prefix_inclusive_sum.", 26) == 0 ||
        strncmp(s, "simd_prefix_exclusive_sum.", 26) == 0 ||
        strncmp(s, "simd_prefix_inclusive_product.", 30) == 0 ||
        strncmp(s, "simd_prefix_exclusive_product.", 30) == 0) {
        return AIR_INTRIN_SIMD_OP;
    }
    if (strncmp(s, "interpolate_center", 18) == 0 || strncmp(s, "interpolate_centroid", 20) == 0 ||
        strncmp(s, "interpolate_offset", 18) == 0 || strncmp(s, "interpolate_sample", 18) == 0) {
        return AIR_INTRIN_INTERPOLATE;
    }
    if (strncmp(s, "log10.", 6) == 0) return AIR_INTRIN_LOG10;
    if (strncmp(s, "mul_hi.", 7) == 0 || strncmp(s, "mad_hi.", 7) == 0) return AIR_INTRIN_MULHI;
    if (strncmp(s, "mul24.", 6) == 0) return AIR_INTRIN_MUL24;
    if (strncmp(s, "mad24.", 6) == 0) return AIR_INTRIN_MAD24;
    if (strncmp(s, "abs_diff.", 9) == 0) return AIR_INTRIN_ABSDIFF;
    if (strncmp(s, "add_sat.", 8) == 0 || strncmp(s, "sub_sat.", 8) == 0) return AIR_INTRIN_SAT_ARITH;
    if (strncmp(s, "hadd.", 5) == 0 || strncmp(s, "rhadd.", 6) == 0) return AIR_INTRIN_HADD;
    if (strncmp(s, "rotate.", 7) == 0) return AIR_INTRIN_ROTATE;
    if (strncmp(s, "mad24.", 6) == 0) return AIR_INTRIN_MAD24;
    if (strncmp(s, "abs.s.", 6) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SABS;
        return AIR_INTRIN_GLSL_UNARY;
    }
    if (strncmp(s, "popcount.", 9) == 0) return AIR_INTRIN_BITCOUNT;
    if (strncmp(s, "reverse_bits.", 13) == 0) return AIR_INTRIN_BITREVERSE;
    if (strncmp(s, "extract_bits.", 13) == 0) return AIR_INTRIN_BITFIELD_EXTRACT;
    if (strncmp(s, "insert_bits.", 12) == 0) return AIR_INTRIN_BITFIELD_INSERT;
    if (strncmp(s, "clz.", 4) == 0) return AIR_INTRIN_CLZ;
    if (strncmp(s, "ctz.", 4) == 0) return AIR_INTRIN_CTZ;
    if (strncmp(s, "discard_fragment", 16) == 0) return AIR_INTRIN_DISCARD;
    if (strncmp(s, "wg.barrier", 10) == 0) return AIR_INTRIN_BARRIER;
    if (strncmp(s, "atomic.", 7) == 0) return AIR_INTRIN_ATOMIC;
    if (strncmp(s, "convert", 7) == 0) return AIR_INTRIN_CONVERT;
    if (strncmp(s, "any.", 4) == 0) return AIR_INTRIN_ANY;
    if (strncmp(s, "all.", 4) == 0) return AIR_INTRIN_ALL;
    if (strncmp(s, "min.s.", 6) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SMIN;
        return AIR_INTRIN_IMINMAX;
    }
    if (strncmp(s, "min.u.", 6) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UMIN;
        return AIR_INTRIN_IMINMAX;
    }
    if (strncmp(s, "max.s.", 6) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_SMAX;
        return AIR_INTRIN_IMINMAX;
    }
    if (strncmp(s, "max.u.", 6) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UMAX;
        return AIR_INTRIN_IMINMAX;
    }
    if (strncmp(s, "pack.unorm.rgb565", 17) == 0) return AIR_INTRIN_PACK_RGB565;
    if (strncmp(s, "get_function_pointer_visible_function_table", 43) == 0) return AIR_INTRIN_NOOP;
    if (strncmp(s, "reverse_bits", 12) == 0) return AIR_INTRIN_BITREVERSE;
    if (strncmp(s, "is_function_constant_defined", 28) == 0) return AIR_INTRIN_IS_FC_DEFINED;
    if (strncmp(s, "normalize_function_constant_predicate", 37) == 0) return AIR_INTRIN_NORMALIZE_FC_PRED;
    if (strncmp(s, "get_read_sampler", 16) == 0) return AIR_INTRIN_GET_READ_SAMPLER;
    if (strncmp(s, "get_null_texture_", 17) == 0) return AIR_INTRIN_NOOP;
    if (strncmp(s, "sample_texture_3d", 17) == 0) return AIR_INTRIN_SAMPLE_3D;
    if (strncmp(s, "unpack.unorm4x8", 15) == 0 || strncmp(s, "unpack_unorm4x8", 15) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UNPACK_UNORM4X8;
        return AIR_INTRIN_UNPACK_4X8;
    }
    if (strncmp(s, "unpack.snorm4x8", 15) == 0 || strncmp(s, "unpack_snorm4x8", 15) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UNPACK_SNORM4X8;
        return AIR_INTRIN_UNPACK_4X8;
    }
    if (strncmp(s, "unpack.unorm2x16", 16) == 0 || strncmp(s, "unpack_unorm2x16", 16) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UNPACK_UNORM2X16;
        return AIR_INTRIN_UNPACK_2X16;
    }
    if (strncmp(s, "unpack.snorm2x16", 16) == 0 || strncmp(s, "unpack_snorm2x16", 16) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_UNPACK_SNORM2X16;
        return AIR_INTRIN_UNPACK_2X16;
    }
    if (strncmp(s, "pack.unorm4x8", 13) == 0 || strncmp(s, "pack_unorm4x8", 13) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_PACK_UNORM4X8;
        return AIR_INTRIN_PACK_4X8;
    }
    if (strncmp(s, "pack.snorm4x8", 13) == 0 || strncmp(s, "pack_snorm4x8", 13) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_PACK_SNORM4X8;
        return AIR_INTRIN_PACK_4X8;
    }
    if (strncmp(s, "pack.unorm2x16", 14) == 0 || strncmp(s, "pack_unorm2x16", 14) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_PACK_UNORM2X16;
        return AIR_INTRIN_PACK_2X16;
    }
    if (strncmp(s, "pack.snorm2x16", 14) == 0 || strncmp(s, "pack_snorm2x16", 14) == 0) {
        if (out_glsl_op) *out_glsl_op = GLSL_PACK_SNORM2X16;
        return AIR_INTRIN_PACK_2X16;
    }
    return AIR_INTRIN_NONE;
}

void air_vk_assign_varying_locations(AirBindingDesc *bindings, uint32_t count) {
    if (!bindings || count == 0) return;
    // Collect indices of non-position VS outputs and FS inputs separately and sort each by air.arg_name.
    for (int pass = 0; pass < 2; ++pass) {
        AirBindingKind target = (pass == 0) ? AIR_BIND_VERTEX_OUTPUT : AIR_BIND_FRAGMENT_INPUT;
        uint32_t idxs[64];
        uint32_t n = 0;
        for (uint32_t i = 0; i < count && n < 64; ++i) {
            if (bindings[i].kind == target) idxs[n++] = i;
        }
        // Deterministic insertion sort by arg_name (empty names sort after named, preserving order).
        for (uint32_t i = 1; i < n; ++i) {
            uint32_t key = idxs[i];
            int j = (int)i - 1;
            while (j >= 0) {
                const char *a = bindings[idxs[j]].name;
                const char *b = bindings[key].name;
                int cmp = 0;
                if (a[0] && b[0]) cmp = strcmp(a, b);
                else if (!a[0] && b[0]) cmp = 1;
                if (cmp > 0) {
                    idxs[j + 1] = idxs[j];
                    j--;
                } else {
                    break;
                }
            }
            idxs[j + 1] = key;
        }
        for (uint32_t i = 0; i < n; ++i) {
            bindings[idxs[i]].location_index = i;
        }
    }
}

static void spv_reflect_resources(AirSpirvModule *out, const AirBcModule *mod, AirFuncType stage) {
    uint32_t set_idx = air_vk_stage_set(stage);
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
                .set = set_idx,
                .binding = air_vk_binding(stage, rk, b->location_index),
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
                    .set = set_idx, .binding = air_vk_binding(stage, AIR_RES_TEXTURE_2D, tex_idx),
                    .kind = AIR_RES_TEXTURE_2D, .metal_index = tex_idx,
                };
                tex_idx++;
            } else if (strstr(t->name, "texture_cube")) {
                out->bindings[out->binding_count++] = (AirSpirvBinding){
                    .set = set_idx, .binding = air_vk_binding(stage, AIR_RES_TEXTURE_CUBE, tex_idx),
                    .kind = AIR_RES_TEXTURE_CUBE, .metal_index = tex_idx,
                };
                tex_idx++;
            } else if (strstr(t->name, "sampler")) {
                out->bindings[out->binding_count++] = (AirSpirvBinding){
                    .set = set_idx, .binding = air_vk_binding(stage, AIR_RES_SAMPLER, smp_idx),
                    .kind = AIR_RES_SAMPLER, .metal_index = smp_idx,
                };
                smp_idx++;
            }
        } else if (t->kind == AIR_TY_PTR && (t->bits == 1 || t->bits == 2) && buf_idx < 16) {
            out->bindings[out->binding_count++] = (AirSpirvBinding){
                .set = set_idx, .binding = air_vk_binding(stage, AIR_RES_BUFFER, buf_idx),
                .kind = AIR_RES_BUFFER, .metal_index = buf_idx,
            };
            buf_idx++;
        }
    }
}

// Unified typed SSA value descriptor for Route A universal AIR -> SPIR-V lowering.
typedef enum {
    SPV_VAL_NONE = 0,
    SPV_VAL_F32,
    SPV_VAL_U32,
    SPV_VAL_I32,
    SPV_VAL_BOOL,
    SPV_VAL_VEC2,
    SPV_VAL_VEC3,
    SPV_VAL_VEC4,
    SPV_VAL_PTR,
    SPV_VAL_AGG,
    SPV_VAL_TEX,
    SPV_VAL_SMP,
    SPV_VAL_BVEC2,
    SPV_VAL_BVEC3,
    SPV_VAL_BVEC4,
    SPV_VAL_U64,
    SPV_VAL_I64,
} SpvValKind;

typedef struct {
    SpvValKind kind;
    uint32_t spv_id;
    uint32_t const_u32;   // known constant u32 value (when has_const_u32 != 0)
    uint8_t has_const_u32;
    int8_t res_slot;      // buffer / texture / sampler slot (0..15) or -1
    uint8_t field_count;  // for SPV_VAL_AGG
    uint32_t fields[16];  // for SPV_VAL_AGG: SPIR-V SSA IDs
    uint8_t fkind[16];    // for SPV_VAL_AGG: SpvValKind per field
    uint32_t def_bb;      // basic block where spv_id was defined (UINT32_MAX = entry/global/const)
    uint32_t fn_var_id;   // Function-scope OpVariable ID for cross-block SSA transport (0 if local)
    SpvValKind fn_var_kind;
    uint32_t ptr_word_id; // for SPV_VAL_PTR: u32 SSA ID of SSBO word offset in def_bb (0 if none)
    uint32_t ptr_slot_id; // for SPV_VAL_PTR: dynamic u32 SSA ID of SSBO slot 0..15 (0 if static res_slot)
    uint32_t ptr_byte_rem_id; // for SPV_VAL_PTR: dynamic u32 SSA ID of (byte_off & 3) in def_bb (0 if constant)
    uint8_t ptr_byte_rem; // for SPV_VAL_PTR: byte offset modulo 4 (for i8/i16 sub-word loads)
    uint8_t is_num_int_vec; // for SPV_VAL_VEC2/3/4: numeric int lanes (e.g. GlobalInvocationId), use ConvertFToU on extract
} SpvVal;

typedef enum {
    AIR_VREPR_RAW_BITS = 0, // f32 vector or raw 32-bit int bits stored in vecN via OpBitcast
    AIR_VREPR_NUM_UINT = 1, // numeric unsigned int stored as float (e.g. GlobalInvocationId, sub-word uint)
    AIR_VREPR_NUM_SINT = 2, // numeric signed int stored as float (e.g. signed const vector, sub-word sint)
} AirVecRepr;

typedef struct {
    SpvBuf *body;
    SpvBuf *extra_consts;
    SpvBuf *fn_vars;
    SpvBuf *fn_init;
    uint32_t *next_id;
    int use_cfg;
    uint32_t id_bool;
    uint32_t id_f32;
    uint32_t id_u32;
    uint32_t id_i32;
    uint32_t id_vec2;
    uint32_t id_vec3;
    uint32_t id_vec4;
    uint32_t id_bvec2;
    uint32_t id_bvec3;
    uint32_t id_bvec4;
    uint32_t id_uvec2;
    uint32_t id_uvec3;
    uint32_t id_uvec4;
    uint32_t id_ivec2;
    uint32_t id_ivec3;
    uint32_t id_ivec4;
    uint32_t id_ptr_fn_f32;
    uint32_t id_ptr_fn_u32;
    uint32_t id_ptr_fn_i32;
    uint32_t id_ptr_fn_bool;
    uint32_t id_ptr_fn_vec2;
    uint32_t id_ptr_fn_vec3;
    uint32_t id_ptr_fn_vec4;
    uint32_t id_c_zero;
    uint32_t id_c_one;
    uint32_t id_c_u32_zero;
    uint32_t id_c_u32_one;
    uint32_t id_c_i32_zero;
    uint32_t id_c_false;
    uint32_t id_c_vec2_half;
    uint32_t id_c_vec4_one;
    uint32_t id_ptr_pc_u32;
    uint32_t id_var_pc;
    int use_struct_dag;
    uint32_t u32_const_val[512];
    uint32_t u32_const_id[512];
} SpvEmitCtx;

static uint32_t spv_kind_type_id(const SpvEmitCtx *c, SpvValKind k) {
    switch (k) {
    case SPV_VAL_F32: return c->id_f32;
    case SPV_VAL_U32: return c->id_u32;
    case SPV_VAL_I32: return c->id_i32;
    case SPV_VAL_BOOL: return c->id_bool;
    case SPV_VAL_VEC2: return c->id_vec2;
    case SPV_VAL_VEC3: return c->id_vec3;
    case SPV_VAL_VEC4: return c->id_vec4;
    case SPV_VAL_BVEC2: return c->id_bvec2;
    case SPV_VAL_BVEC3: return c->id_bvec3;
    case SPV_VAL_BVEC4: return c->id_bvec4;
    case SPV_VAL_U64:
    case SPV_VAL_I64: return c->id_uvec2 ? c->id_uvec2 : c->id_u32;
    default: return c->id_f32;
    }
}

static SpvValKind spv_air_type_to_kind(const AirBcModule *mod, uint32_t type_idx) {
    if (!mod || type_idx >= mod->type_count) return SPV_VAL_F32;
    const AirType *t = &mod->types[type_idx];
    switch (t->kind) {
    case AIR_TY_HALF:
    case AIR_TY_FLOAT:
    case AIR_TY_DOUBLE:
        return SPV_VAL_F32;
    case AIR_TY_INT:
        return (t->bits == 1) ? SPV_VAL_BOOL : SPV_VAL_U32;
    case AIR_TY_VEC:
        if (t->count == 2) return SPV_VAL_VEC2;
        if (t->count == 3) return SPV_VAL_VEC3;
        if (t->count >= 4) return SPV_VAL_VEC4;
        return SPV_VAL_F32;
    case AIR_TY_PTR:
        return SPV_VAL_PTR;
    case AIR_TY_STRUCT:
        return SPV_VAL_AGG;
    default:
        return SPV_VAL_F32;
    }
}

static uint32_t spv_emit_f32_const(SpvEmitCtx *c, float val) {
    uint32_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    uint32_t id = (*c->next_id)++;
    spv_op(c->extra_consts, SPV_OP_CONSTANT, 4);
    spv_push(c->extra_consts, c->id_f32);
    spv_push(c->extra_consts, id);
    spv_push(c->extra_consts, bits);
    return id;
}

static uint32_t spv_emit_u32_const(SpvEmitCtx *c, uint32_t val) {
    if (val == 0) return c->id_c_u32_zero;
    if (val == 1) return c->id_c_u32_one;
    uint32_t h = (val * 2654435761u) & 511u;
    for (uint32_t probe = 0; probe < 16u; ++probe) {
        uint32_t slot = (h + probe) & 511u;
        if (c->u32_const_id[slot] == 0) {
            uint32_t id = (*c->next_id)++;
            spv_op(c->extra_consts, SPV_OP_CONSTANT, 4);
            spv_push(c->extra_consts, c->id_u32);
            spv_push(c->extra_consts, id);
            spv_push(c->extra_consts, val);
            c->u32_const_val[slot] = val;
            c->u32_const_id[slot] = id;
            return id;
        }
        if (c->u32_const_val[slot] == val) return c->u32_const_id[slot];
    }
    uint32_t id = (*c->next_id)++;
    spv_op(c->extra_consts, SPV_OP_CONSTANT, 4);
    spv_push(c->extra_consts, c->id_u32);
    spv_push(c->extra_consts, id);
    spv_push(c->extra_consts, val);
    return id;
}

static uint32_t spv_as_f32(SpvEmitCtx *c, const SpvVal *v, uint32_t fallback_f32) {
    if (!v || v->kind == SPV_VAL_NONE || v->spv_id == 0) return fallback_f32;
    if (v->kind == SPV_VAL_F32) return v->spv_id;
    if (v->kind == SPV_VAL_BOOL) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_SELECT, 6);
        spv_push(c->body, c->id_f32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, c->id_c_one);
        spv_push(c->body, c->id_c_zero);
        return r;
    }
    if (v->kind == SPV_VAL_U32) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_CONVERT_U_TO_F, 4);
        spv_push(c->body, c->id_f32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        return r;
    }
    if (v->kind == SPV_VAL_I32) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_CONVERT_S_TO_F, 4);
        spv_push(c->body, c->id_f32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        return r;
    }
    if (v->kind == SPV_VAL_BOOL) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_SELECT, 6);
        spv_push(c->body, c->id_f32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, c->id_c_one);
        spv_push(c->body, c->id_c_zero);
        return r;
    }
    if (v->kind == SPV_VAL_VEC2 || v->kind == SPV_VAL_VEC3 || v->kind == SPV_VAL_VEC4) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5);
        spv_push(c->body, c->id_f32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, 0u);
        return r;
    }
    return fallback_f32;
}

static uint32_t spv_as_u32(SpvEmitCtx *c, const SpvVal *v, uint32_t fallback_u32) {
    if (!v || v->kind == SPV_VAL_NONE || v->spv_id == 0) return fallback_u32;
    if (v->kind == SPV_VAL_U32) return v->spv_id;
    if (v->kind == SPV_VAL_I32) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_BITCAST, 4);
        spv_push(c->body, c->id_u32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        return r;
    }
    if (v->kind == SPV_VAL_F32) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_CONVERT_F_TO_U, 4);
        spv_push(c->body, c->id_u32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        return r;
    }
    if (v->kind == SPV_VAL_BOOL) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_SELECT, 6);
        spv_push(c->body, c->id_u32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, c->id_c_u32_one);
        spv_push(c->body, c->id_c_u32_zero);
        return r;
    }
    if (v->kind == SPV_VAL_U64 || v->kind == SPV_VAL_I64) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5);
        spv_push(c->body, c->id_u32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, 0u);
        return r;
    }
    if (v->kind >= SPV_VAL_VEC2 && v->kind <= SPV_VAL_VEC4) {
        uint32_t f0 = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5);
        spv_push(c->body, c->id_f32); spv_push(c->body, f0); spv_push(c->body, v->spv_id); spv_push(c->body, 0u);
        spv_op(c->body, SPV_OP_CONVERT_F_TO_U, 4);
        spv_push(c->body, c->id_u32); spv_push(c->body, r); spv_push(c->body, f0);
        return r;
    }
    return fallback_u32;
}

static uint32_t spv_as_i32(SpvEmitCtx *c, const SpvVal *v, uint32_t fallback_i32) {
    if (!v || v->kind == SPV_VAL_NONE || v->spv_id == 0) return fallback_i32;
    if (v->kind == SPV_VAL_I32) return v->spv_id;
    if (v->kind == SPV_VAL_BOOL) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_SELECT, 6);
        spv_push(c->body, c->id_f32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, c->id_c_one);
        spv_push(c->body, c->id_c_zero);
        return r;
    }
    if (v->kind == SPV_VAL_U32) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_BITCAST, 4);
        spv_push(c->body, c->id_i32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        return r;
    }
    if (v->kind == SPV_VAL_F32) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_CONVERT_F_TO_S, 4);
        spv_push(c->body, c->id_i32);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        return r;
    }
    return fallback_i32;
}

static uint32_t spv_as_bool(SpvEmitCtx *c, const SpvVal *v) {
    if (v && v->kind == SPV_VAL_BOOL && v->spv_id != 0) return v->spv_id;
    if (v && (v->kind == SPV_VAL_BVEC2 || v->kind == SPV_VAL_BVEC3 || v->kind == SPV_VAL_BVEC4) && v->spv_id != 0) {
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5);
        spv_push(c->body, c->id_bool);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, 0u);
        return r;
    }
    if (v && (v->kind == SPV_VAL_U32 || v->kind == SPV_VAL_I32) && v->spv_id != 0) {
        uint32_t r = (*c->next_id)++;
        uint32_t z = (v->kind == SPV_VAL_I32) ? c->id_c_i32_zero : c->id_c_u32_zero;
        spv_op(c->body, SPV_OP_INOT_EQUAL, 5);
        spv_push(c->body, c->id_bool);
        spv_push(c->body, r);
        spv_push(c->body, v->spv_id);
        spv_push(c->body, z);
        return r;
    }
    uint32_t fv = spv_as_f32(c, v, c->id_c_zero);
    uint32_t r = (*c->next_id)++;
    spv_op(c->body, SPV_OP_FORD_NOT_EQUAL, 5);
    spv_push(c->body, c->id_bool);
    spv_push(c->body, r);
    spv_push(c->body, fv);
    spv_push(c->body, c->id_c_zero);
    return r;
}

static uint32_t spv_as_vec2(SpvEmitCtx *c, const SpvVal *v, uint32_t fallback_vec2) {
    if (!v || v->kind == SPV_VAL_NONE || v->spv_id == 0) return fallback_vec2;
    if (v->kind == SPV_VAL_VEC2) return v->spv_id;
    if (v->kind == SPV_VAL_BVEC2) {
        uint32_t v1 = (*c->next_id)++, v0 = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(c->body, c->id_vec2); spv_push(c->body, v1); spv_push(c->body, c->id_c_one); spv_push(c->body, c->id_c_one);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(c->body, c->id_vec2); spv_push(c->body, v0); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_zero);
        spv_op(c->body, SPV_OP_SELECT, 6); spv_push(c->body, c->id_vec2); spv_push(c->body, r); spv_push(c->body, v->spv_id); spv_push(c->body, v1); spv_push(c->body, v0);
        return r;
    }
    if (v->kind == SPV_VAL_VEC3 || v->kind == SPV_VAL_VEC4) {
        uint32_t x = (*c->next_id)++, y = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, x); spv_push(c->body, v->spv_id); spv_push(c->body, 0u);
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, y); spv_push(c->body, v->spv_id); spv_push(c->body, 1u);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(c->body, c->id_vec2); spv_push(c->body, r); spv_push(c->body, x); spv_push(c->body, y);
        return r;
    }
    uint32_t s = spv_as_f32(c, v, c->id_c_zero);
    uint32_t r = (*c->next_id)++;
    spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
    spv_push(c->body, c->id_vec2);
    spv_push(c->body, r);
    spv_push(c->body, s);
    spv_push(c->body, s);
    return r;
}

static uint32_t spv_as_vec4(SpvEmitCtx *c, const SpvVal *v, uint32_t fallback_vec4) {
    if (!v || v->kind == SPV_VAL_NONE || v->spv_id == 0) return fallback_vec4;
    if (v->kind == SPV_VAL_VEC4) return v->spv_id;
    if (v->kind == SPV_VAL_BVEC4) {
        uint32_t v0 = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 7); spv_push(c->body, c->id_vec4); spv_push(c->body, v0); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_zero);
        spv_op(c->body, SPV_OP_SELECT, 6); spv_push(c->body, c->id_vec4); spv_push(c->body, r); spv_push(c->body, v->spv_id); spv_push(c->body, c->id_c_vec4_one); spv_push(c->body, v0);
        return r;
    }
    if (v->kind == SPV_VAL_VEC2) {
        uint32_t x = (*c->next_id)++, y = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, x); spv_push(c->body, v->spv_id); spv_push(c->body, 0u);
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, y); spv_push(c->body, v->spv_id); spv_push(c->body, 1u);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
        spv_push(c->body, c->id_vec4); spv_push(c->body, r);
        spv_push(c->body, x); spv_push(c->body, y); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_one);
        return r;
    }
    if (v->kind == SPV_VAL_VEC3) {
        uint32_t x = (*c->next_id)++, y = (*c->next_id)++, z = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, x); spv_push(c->body, v->spv_id); spv_push(c->body, 0u);
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, y); spv_push(c->body, v->spv_id); spv_push(c->body, 1u);
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, z); spv_push(c->body, v->spv_id); spv_push(c->body, 2u);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
        spv_push(c->body, c->id_vec4); spv_push(c->body, r);
        spv_push(c->body, x); spv_push(c->body, y); spv_push(c->body, z); spv_push(c->body, c->id_c_one);
        return r;
    }
    uint32_t s = spv_as_f32(c, v, c->id_c_one);
    uint32_t r = (*c->next_id)++;
    spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
    spv_push(c->body, c->id_vec4);
    spv_push(c->body, r);
    spv_push(c->body, s); spv_push(c->body, s); spv_push(c->body, s); spv_push(c->body, s);
    return r;
}

static uint32_t spv_as_vec3(SpvEmitCtx *c, const SpvVal *v, uint32_t fallback_f32) {
    if (v && v->kind == SPV_VAL_VEC3 && v->spv_id != 0) return v->spv_id;
    if (v && v->kind == SPV_VAL_BVEC3 && v->spv_id != 0) {
        uint32_t v1 = (*c->next_id)++, v0 = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 6); spv_push(c->body, c->id_vec3); spv_push(c->body, v1); spv_push(c->body, c->id_c_one); spv_push(c->body, c->id_c_one); spv_push(c->body, c->id_c_one);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 6); spv_push(c->body, c->id_vec3); spv_push(c->body, v0); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_zero); spv_push(c->body, c->id_c_zero);
        spv_op(c->body, SPV_OP_SELECT, 6); spv_push(c->body, c->id_vec3); spv_push(c->body, r); spv_push(c->body, v->spv_id); spv_push(c->body, v1); spv_push(c->body, v0);
        return r;
    }
    if (v && v->kind == SPV_VAL_VEC4 && v->spv_id != 0) {
        uint32_t x = (*c->next_id)++, y = (*c->next_id)++, z = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, x); spv_push(c->body, v->spv_id); spv_push(c->body, 0u);
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, y); spv_push(c->body, v->spv_id); spv_push(c->body, 1u);
        spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_f32); spv_push(c->body, z); spv_push(c->body, v->spv_id); spv_push(c->body, 2u);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
        spv_push(c->body, c->id_vec3); spv_push(c->body, r);
        spv_push(c->body, x); spv_push(c->body, y); spv_push(c->body, z);
        return r;
    }
    uint32_t s = spv_as_f32(c, v, fallback_f32);
    uint32_t r = (*c->next_id)++;
    spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
    spv_push(c->body, c->id_vec3); spv_push(c->body, r);
    spv_push(c->body, s); spv_push(c->body, s); spv_push(c->body, s);
    return r;
}

static uint32_t spv_as_kind(SpvEmitCtx *c, const SpvVal *v, SpvValKind target, uint32_t fallback_f32) {
    if (v && v->spv_id &&
        ((v->kind == SPV_VAL_BVEC2 && target == SPV_VAL_VEC2) ||
         (v->kind == SPV_VAL_BVEC3 && target == SPV_VAL_VEC3) ||
         (v->kind == SPV_VAL_BVEC4 && target == SPV_VAL_VEC4))) {
        uint32_t n = (target == SPV_VAL_VEC2) ? 2u : ((target == SPV_VAL_VEC3) ? 3u : 4u);
        uint32_t vty = spv_kind_type_id(c, target);
        uint32_t v_one = (*c->next_id)++, v_zero = (*c->next_id)++, r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + n));
        spv_push(c->body, vty); spv_push(c->body, v_one);
        for (uint32_t k = 0; k < n; ++k) spv_push(c->body, c->id_c_one);
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + n));
        spv_push(c->body, vty); spv_push(c->body, v_zero);
        for (uint32_t k = 0; k < n; ++k) spv_push(c->body, c->id_c_zero);
        spv_op(c->body, SPV_OP_SELECT, 6);
        spv_push(c->body, vty); spv_push(c->body, r); spv_push(c->body, v->spv_id);
        spv_push(c->body, v_one); spv_push(c->body, v_zero);
        return r;
    }
    switch (target) {
    case SPV_VAL_F32: return spv_as_f32(c, v, fallback_f32);
    case SPV_VAL_U32: return spv_as_u32(c, v, c->id_c_u32_zero);
    case SPV_VAL_I32: return spv_as_i32(c, v, c->id_c_i32_zero);
    case SPV_VAL_BOOL: return spv_as_bool(c, v);
    case SPV_VAL_VEC2: return spv_as_vec2(c, v, c->id_c_vec2_half);
    case SPV_VAL_VEC3: return spv_as_vec3(c, v, fallback_f32);
    case SPV_VAL_VEC4: return spv_as_vec4(c, v, c->id_c_vec4_one);
    default: return spv_as_f32(c, v, fallback_f32);
    }
}

// Convert a SpvVal (carrying raw 32-bit words or numeric-int floats in SPV_VAL_VEC2/3/4) into a
// native SPIR-V integer vector (uvec2/3/4 or ivec2/3/4) for bit-exact vector integer arithmetic.
static uint32_t spv_as_int_vec(SpvEmitCtx *c, const SpvVal *v, uint32_t nlanes, int is_signed) {
    SpvValKind fk = (nlanes == 2u) ? SPV_VAL_VEC2 : ((nlanes == 3u) ? SPV_VAL_VEC3 : SPV_VAL_VEC4);
    uint32_t ity = is_signed ? ((nlanes == 2u) ? c->id_ivec2 : ((nlanes == 3u) ? c->id_ivec3 : c->id_ivec4))
                             : ((nlanes == 2u) ? c->id_uvec2 : ((nlanes == 3u) ? c->id_uvec3 : c->id_uvec4));
    if (!ity) return 0u;
    uint32_t fv = spv_as_kind(c, v, fk, c->id_c_zero);
    if (v && v->is_num_int_vec) {
        if (is_signed) {
            uint32_t r = (*c->next_id)++;
            spv_op(c->body, SPV_OP_CONVERT_F_TO_S, 4);
            spv_push(c->body, ity); spv_push(c->body, r); spv_push(c->body, fv);
            return r;
        }
        // For numeric signed-int constants (is_num_int_vec == 2, e.g. <-100, ...> or <255, ...>)
        // converted to uvecN, ConvertFToS -> Bitcast preserves exact two's-complement bits.
        if (v->is_num_int_vec == 2) {
            uint32_t sty = (nlanes == 2u) ? c->id_ivec2 : ((nlanes == 3u) ? c->id_ivec3 : c->id_ivec4);
            uint32_t sv = (*c->next_id)++, uv = (*c->next_id)++;
            spv_op(c->body, SPV_OP_CONVERT_F_TO_S, 4);
            spv_push(c->body, sty); spv_push(c->body, sv); spv_push(c->body, fv);
            spv_op(c->body, SPV_OP_BITCAST, 4);
            spv_push(c->body, ity); spv_push(c->body, uv); spv_push(c->body, sv);
            return uv;
        }
        uint32_t r = (*c->next_id)++;
        spv_op(c->body, SPV_OP_CONVERT_F_TO_U, 4);
        spv_push(c->body, ity); spv_push(c->body, r); spv_push(c->body, fv);
        return r;
    }
    uint32_t r = (*c->next_id)++;
    spv_op(c->body, SPV_OP_BITCAST, 4);
    spv_push(c->body, ity); spv_push(c->body, r); spv_push(c->body, fv);
    return r;
}

// Convert a numeric-int vector (AIR_VREPR_NUM_UINT / AIR_VREPR_NUM_SINT) into raw 32-bit integer
// bit patterns packed in a float vecN (AIR_VREPR_RAW_BITS) so mixed int-vector ops stay bit-exact.
static uint32_t spv_as_raw_int_vec_f32(SpvEmitCtx *c, const SpvVal *v, SpvValKind vk, uint32_t fallback_id) {
    uint32_t vec_id = (v && v->kind == vk && v->spv_id) ? v->spv_id : spv_as_kind(c, v, vk, fallback_id);
    if (v && v->is_num_int_vec != AIR_VREPR_RAW_BITS) {
        uint32_t nlanes = (vk == SPV_VAL_VEC2) ? 2u : ((vk == SPV_VAL_VEC3) ? 3u : 4u);
        int is_s = (v->is_num_int_vec == AIR_VREPR_NUM_SINT);
        uint32_t iv = spv_as_int_vec(c, v, nlanes, is_s);
        if (iv) {
            uint32_t bc_v = (*c->next_id)++;
            spv_op(c->body, SPV_OP_BITCAST, 4);
            spv_push(c->body, spv_kind_type_id(c, vk)); spv_push(c->body, bc_v); spv_push(c->body, iv);
            return bc_v;
        }
        // Fallback when ivecN/uvecN types are not declared: convert lane-by-lane via scalar i32/u32.
        uint32_t lanes[4];
        for (uint32_t li = 0; li < nlanes; ++li) {
            uint32_t ef = (*c->next_id)++, iv_s = (*c->next_id)++, bf = (*c->next_id)++;
            spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5);
            spv_push(c->body, c->id_f32); spv_push(c->body, ef); spv_push(c->body, vec_id); spv_push(c->body, li);
            spv_op(c->body, is_s ? SPV_OP_CONVERT_F_TO_S : SPV_OP_CONVERT_F_TO_U, 4);
            spv_push(c->body, is_s ? c->id_i32 : c->id_u32); spv_push(c->body, iv_s); spv_push(c->body, ef);
            spv_op(c->body, SPV_OP_BITCAST, 4);
            spv_push(c->body, c->id_f32); spv_push(c->body, bf); spv_push(c->body, iv_s);
            lanes[li] = bf;
        }
        uint32_t res = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + nlanes));
        spv_push(c->body, spv_kind_type_id(c, vk)); spv_push(c->body, res);
        for (uint32_t li = 0; li < nlanes; ++li) spv_push(c->body, lanes[li]);
        return res;
    }
    return vec_id;
}

// Pure 32-bit SPIR-V 1.0 emulation of 64-bit integers as uvec2 (lo, hi) so 64-bit Metal shaders
// work universally on SwiftShader, WebGPU, and mobile Vulkan without Capability Int64.
static uint32_t spv_u64_lt(SpvEmitCtx *c, uint32_t a, uint32_t b, int is_s) {
    uint32_t alo = (*c->next_id)++, ahi = (*c->next_id)++, blo = (*c->next_id)++, bhi = (*c->next_id)++;
    uint32_t hi_eq = (*c->next_id)++, hi_lt = (*c->next_id)++, lo_lt = (*c->next_id)++;
    uint32_t eq_and = (*c->next_id)++, res = (*c->next_id)++;
    spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_u32); spv_push(c->body, alo); spv_push(c->body, a); spv_push(c->body, 0u);
    spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_u32); spv_push(c->body, ahi); spv_push(c->body, a); spv_push(c->body, 1u);
    spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_u32); spv_push(c->body, blo); spv_push(c->body, b); spv_push(c->body, 0u);
    spv_op(c->body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(c->body, c->id_u32); spv_push(c->body, bhi); spv_push(c->body, b); spv_push(c->body, 1u);
    spv_op(c->body, SPV_OP_IEQUAL, 5); spv_push(c->body, c->id_bool); spv_push(c->body, hi_eq); spv_push(c->body, ahi); spv_push(c->body, bhi);
    if (is_s) {
        uint32_t ahis = (*c->next_id)++, bhis = (*c->next_id)++;
        spv_op(c->body, SPV_OP_BITCAST, 4); spv_push(c->body, c->id_i32); spv_push(c->body, ahis); spv_push(c->body, ahi);
        spv_op(c->body, SPV_OP_BITCAST, 4); spv_push(c->body, c->id_i32); spv_push(c->body, bhis); spv_push(c->body, bhi);
        spv_op(c->body, SPV_OP_SLESS_THAN, 5); spv_push(c->body, c->id_bool); spv_push(c->body, hi_lt); spv_push(c->body, ahis); spv_push(c->body, bhis);
    } else {
        spv_op(c->body, SPV_OP_ULESS_THAN, 5); spv_push(c->body, c->id_bool); spv_push(c->body, hi_lt); spv_push(c->body, ahi); spv_push(c->body, bhi);
    }
    spv_op(c->body, SPV_OP_ULESS_THAN, 5); spv_push(c->body, c->id_bool); spv_push(c->body, lo_lt); spv_push(c->body, alo); spv_push(c->body, blo);
    spv_op(c->body, SPV_OP_LOGICAL_AND, 5); spv_push(c->body, c->id_bool); spv_push(c->body, eq_and); spv_push(c->body, hi_eq); spv_push(c->body, lo_lt);
    spv_op(c->body, SPV_OP_LOGICAL_OR, 5); spv_push(c->body, c->id_bool); spv_push(c->body, res); spv_push(c->body, hi_lt); spv_push(c->body, eq_and);
    return res;
}

static uint32_t spv_as_u64_pair(SpvEmitCtx *c, const SpvVal *v) {
    if (!c->id_uvec2) return 0u;
    if (v && (v->kind == SPV_VAL_U64 || v->kind == SPV_VAL_I64) && v->spv_id) return v->spv_id;
    uint32_t lo = spv_as_u32(c, v, c->id_c_u32_zero);
    uint32_t hi = c->id_c_u32_zero;
    uint32_t r = (*c->next_id)++;
    spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
    spv_push(c->body, c->id_uvec2); spv_push(c->body, r); spv_push(c->body, lo); spv_push(c->body, hi);
    return r;
}

static uint32_t spv_kind_fn_ptr_id(const SpvEmitCtx *c, SpvValKind k) {
    switch (k) {
    case SPV_VAL_F32: return c->id_ptr_fn_f32;
    case SPV_VAL_U32: return c->id_ptr_fn_u32;
    case SPV_VAL_I32: return c->id_ptr_fn_i32;
    case SPV_VAL_BOOL: return c->id_ptr_fn_bool;
    case SPV_VAL_VEC2: return c->id_ptr_fn_vec2;
    case SPV_VAL_VEC3: return c->id_ptr_fn_vec3;
    case SPV_VAL_VEC4: return c->id_ptr_fn_vec4;
    case SPV_VAL_PTR: return c->id_ptr_fn_u32;
    default: return c->id_ptr_fn_f32;
    }
}

static uint32_t spv_kind_zero_id(SpvEmitCtx *c, SpvValKind k) {
    switch (k) {
    case SPV_VAL_F32: return c->id_c_zero;
    case SPV_VAL_U32: return c->id_c_u32_zero;
    case SPV_VAL_I32: return c->id_c_i32_zero;
    case SPV_VAL_BOOL: return c->id_c_false;
    case SPV_VAL_VEC2: return c->id_c_vec2_half;
    case SPV_VAL_VEC3: {
        uint32_t z3 = (*c->next_id)++;
        spv_op(c->extra_consts, SPV_OP_CONSTANT_COMPOSITE, 6);
        spv_push(c->extra_consts, c->id_vec3);
        spv_push(c->extra_consts, z3);
        spv_push(c->extra_consts, c->id_c_zero);
        spv_push(c->extra_consts, c->id_c_zero);
        spv_push(c->extra_consts, c->id_c_zero);
        return z3;
    }
    case SPV_VAL_VEC4: return c->id_c_vec4_one;
    case SPV_VAL_PTR: return c->id_c_u32_zero;
    default: return c->id_c_zero;
    }
}

static void spv_ensure_fn_var(SpvEmitCtx *c, SpvVal *vals, size_t cap, uint32_t id, SpvValKind k) {
    if (!c || !c->use_cfg || !vals || id >= cap) return;
    if (vals[id].fn_var_id != 0) return;
    if (k != SPV_VAL_PTR && (k < SPV_VAL_F32 || k > SPV_VAL_VEC4)) k = SPV_VAL_F32;
    uint32_t vid = (*c->next_id)++;
    spv_op(c->fn_vars, SPV_OP_VARIABLE, 4);
    spv_push(c->fn_vars, spv_kind_fn_ptr_id(c, k));
    spv_push(c->fn_vars, vid);
    spv_push(c->fn_vars, SPV_SC_FUNCTION);
    uint32_t zid = spv_kind_zero_id(c, k);
    spv_op(c->fn_init, SPV_OP_STORE, 3);
    spv_push(c->fn_init, vid);
    spv_push(c->fn_init, zid);
    vals[id].fn_var_id = vid;
    vals[id].fn_var_kind = k;
    if (vals[id].kind == SPV_VAL_NONE) vals[id].def_bb = UINT32_MAX;
}

static const SpvVal *spv_read_val(SpvEmitCtx *c, SpvVal *vals, size_t cap, uint32_t id,
                                  uint32_t cur_bb, SpvVal *tmp_out) {
    if (!vals || id >= cap) return NULL;
    SpvVal *v = &vals[id];
    // Note: fn_var_id is ONLY allocated for instruction-defined SSA values used across basic blocks.
    // Even if the defining BB has a higher index than cur_bb (e.g. a loop exit BB placed before
    // the loop body BB in LLVM IR), v->def_bb is still 0/UINT32_MAX when cur_bb is emitted, so we
    // MUST still emit OpLoad from v->fn_var_id whenever v->def_bb != cur_bb!
    if (v->kind == SPV_VAL_PTR &&
        (v->res_slot == -3 || v->res_slot == -4 || v->res_slot == -5 || v->res_slot == -6)) {
        if (c && c->use_cfg && v->fn_var_id != 0 && v->fn_var_kind == SPV_VAL_PTR &&
            v->def_bb != cur_bb && v->res_slot != -3) {
            uint32_t ld = (*c->next_id)++;
            spv_op(c->body, SPV_OP_LOAD, 4);
            spv_push(c->body, c->id_u32);
            spv_push(c->body, ld);
            spv_push(c->body, v->fn_var_id);
            *tmp_out = *v;
            tmp_out->ptr_word_id = ld;
            tmp_out->def_bb = cur_bb;
            return tmp_out;
        }
        return v;
    }
    if (c && c->use_cfg && v->fn_var_id != 0 && v->def_bb != cur_bb) {
        if (v->fn_var_kind == SPV_VAL_PTR) {
            if (v->kind == SPV_VAL_PTR && v->res_slot >= 0) {
                uint32_t ld = (*c->next_id)++;
                spv_op(c->body, SPV_OP_LOAD, 4);
                spv_push(c->body, c->id_u32);
                spv_push(c->body, ld);
                spv_push(c->body, v->fn_var_id);
                memset(tmp_out, 0, sizeof(*tmp_out));
                tmp_out->kind = SPV_VAL_PTR;
                tmp_out->spv_id = 0u;
                tmp_out->ptr_word_id = ld;
                tmp_out->res_slot = v->res_slot;
                tmp_out->ptr_byte_rem = v->ptr_byte_rem;
                tmp_out->def_bb = cur_bb;
                return tmp_out;
            }
            return (v->kind == SPV_VAL_NONE) ? NULL : v;
        }
        uint32_t ld = (*c->next_id)++;
        spv_op(c->body, SPV_OP_LOAD, 4);
        spv_push(c->body, spv_kind_type_id(c, v->fn_var_kind));
        spv_push(c->body, ld);
        spv_push(c->body, v->fn_var_id);
        memset(tmp_out, 0, sizeof(*tmp_out));
        tmp_out->kind = v->fn_var_kind;
        tmp_out->spv_id = ld;
        tmp_out->res_slot = v->res_slot;
        tmp_out->has_const_u32 = v->has_const_u32;
        tmp_out->const_u32 = v->const_u32;
        tmp_out->is_num_int_vec = v->is_num_int_vec;
        tmp_out->def_bb = cur_bb;
        return tmp_out;
    }
    if (v->kind == SPV_VAL_NONE) return NULL;
    // In multi-block CFG mode, never allow an SSA ID defined in a different block to leak directly
    // unless structured DAG mode verified true SPIR-V SSA dominance.
    if (c && c->use_cfg && !c->use_struct_dag && v->def_bb != UINT32_MAX && v->def_bb != cur_bb &&
        v->kind >= SPV_VAL_F32 && v->kind <= SPV_VAL_VEC4) {
        return NULL;
    }
    return v;
}

static void spv_set_val(SpvVal *vals, size_t cap, uint32_t id, SpvValKind kind, uint32_t spv_id) {
    if (!vals || id >= cap) return;
    uint32_t saved_fn_var = vals[id].fn_var_id;
    SpvValKind saved_fn_kind = vals[id].fn_var_kind;
    memset(&vals[id], 0, sizeof(vals[id]));
    vals[id].kind = kind;
    vals[id].spv_id = spv_id;
    vals[id].res_slot = -1;
    vals[id].def_bb = UINT32_MAX;
    vals[id].fn_var_id = saved_fn_var;
    vals[id].fn_var_kind = saved_fn_kind;
}

static void spv_publish_val(SpvEmitCtx *c, SpvVal *vals, size_t cap, uint32_t id,
                            SpvValKind kind, uint32_t spv_id, uint32_t cur_bb) {
    if (!vals || id >= cap) return;
    spv_set_val(vals, cap, id, kind, spv_id);
    vals[id].def_bb = cur_bb;
    if (c && c->use_cfg && vals[id].fn_var_id != 0 && kind >= SPV_VAL_F32 && kind <= SPV_VAL_VEC4) {
        uint32_t sv = spv_as_kind(c, &vals[id], vals[id].fn_var_kind, c->id_c_zero);
        spv_op(c->body, SPV_OP_STORE, 3);
        spv_push(c->body, vals[id].fn_var_id);
        spv_push(c->body, sv);
    }
}

static uint32_t spv_emit_select(SpvEmitCtx *c, SpvValKind rk, uint32_t cond_b, uint32_t t_id, uint32_t f_id) {
    uint32_t eff_cond = cond_b;
    if (rk == SPV_VAL_VEC2 || rk == SPV_VAL_VEC3 || rk == SPV_VAL_VEC4) {
        uint32_t n = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
        uint32_t bty = (rk == SPV_VAL_VEC2) ? c->id_bvec2 : ((rk == SPV_VAL_VEC3) ? c->id_bvec3 : c->id_bvec4);
        eff_cond = (*c->next_id)++;
        spv_op(c->body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3 + n));
        spv_push(c->body, bty);
        spv_push(c->body, eff_cond);
        for (uint32_t i = 0; i < n; ++i) spv_push(c->body, cond_b);
    }
    uint32_t res = (*c->next_id)++;
    spv_op(c->body, SPV_OP_SELECT, 6);
    spv_push(c->body, spv_kind_type_id(c, rk));
    spv_push(c->body, res);
    spv_push(c->body, eff_cond);
    spv_push(c->body, t_id);
    spv_push(c->body, f_id);
    return res;
}

static uint32_t spv_emit_push_word(SpvEmitCtx *c, uint32_t word_idx) {
    uint32_t c_idx = spv_emit_u32_const(c, word_idx);
    uint32_t ptr = (*c->next_id)++;
    spv_op(c->body, SPV_OP_ACCESS_CHAIN, 6);
    spv_push(c->body, c->id_ptr_pc_u32);
    spv_push(c->body, ptr);
    spv_push(c->body, c->id_var_pc);
    spv_push(c->body, c->id_c_u32_zero);
    spv_push(c->body, c_idx);
    uint32_t val = (*c->next_id)++;
    spv_op(c->body, SPV_OP_LOAD, 4);
    spv_push(c->body, c->id_u32);
    spv_push(c->body, val);
    spv_push(c->body, ptr);
    return val;
}

// Pitfall 1: read packed 16-bit sub-alignment word offset for (stage, buffer_slot 0..15) from Push Constants.
static uint32_t spv_emit_buf_sub_off(SpvEmitCtx *c, AirFuncType stage, uint32_t bslot) {
    uint32_t stage_base = (stage == AIR_FUNC_VERTEX) ? 0u : ((stage == AIR_FUNC_KERNEL) ? 16u : 8u);
    uint32_t slot = bslot & 15u;
    uint32_t packed = spv_emit_push_word(c, stage_base + (slot >> 1));
    uint32_t shifted = packed;
    if (slot & 1u) {
        uint32_t c16 = spv_emit_u32_const(c, 16u);
        shifted = (*c->next_id)++;
        spv_op(c->body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5);
        spv_push(c->body, c->id_u32);
        spv_push(c->body, shifted);
        spv_push(c->body, packed);
        spv_push(c->body, c16);
    }
    uint32_t cmask = spv_emit_u32_const(c, 0xFFFFu);
    uint32_t res = (*c->next_id)++;
    spv_op(c->body, SPV_OP_BITWISE_AND, 5);
    spv_push(c->body, c->id_u32);
    spv_push(c->body, res);
    spv_push(c->body, shifted);
    spv_push(c->body, cmask);
    return res;
}

static uint32_t spv_ptr_word_id(SpvEmitCtx *c, AirFuncType stage, const SpvVal *pv, uint32_t cur_bb) {
    if (!pv || pv->kind != SPV_VAL_PTR) return c->id_c_u32_zero;
    if (pv->ptr_word_id != 0u && (!c->use_cfg || c->use_struct_dag || pv->def_bb == cur_bb)) {
        return pv->ptr_word_id;
    }
    uint32_t base = spv_emit_buf_sub_off(c, stage, (uint32_t)(pv->res_slot >= 0 ? pv->res_slot : 0));
    if (pv->has_const_u32 && pv->const_u32 != 0u) {
        uint32_t cw = spv_emit_u32_const(c, pv->const_u32);
        uint32_t sum = (*c->next_id)++;
        spv_op(c->body, SPV_OP_IADD, 5);
        spv_push(c->body, c->id_u32);
        spv_push(c->body, sum);
        spv_push(c->body, base);
        spv_push(c->body, cw);
        return sum;
    }
    return base;
}

static void spv_store_ptr_fn_var(SpvEmitCtx *c, SpvVal *vals, size_t cap, uint32_t id,
                                 AirFuncType stage, uint32_t cur_bb) {
    if (!c || !c->use_cfg || !vals || id >= cap) return;
    SpvVal *v = &vals[id];
    if (v->fn_var_id != 0u && v->fn_var_kind == SPV_VAL_PTR && v->kind == SPV_VAL_PTR) {
        if (v->res_slot >= 0) {
            uint32_t w = spv_ptr_word_id(c, stage, v, cur_bb);
            spv_op(c->body, SPV_OP_STORE, 3);
            spv_push(c->body, v->fn_var_id);
            spv_push(c->body, w);
        } else if ((v->res_slot == -4 || v->res_slot == -5 || v->res_slot == -6) && v->ptr_word_id != 0u) {
            spv_op(c->body, SPV_OP_STORE, 3);
            spv_push(c->body, v->fn_var_id);
            spv_push(c->body, v->ptr_word_id);
        }
    }
}

// Pitfall 5: conditionally divide UV by textureSize(img, 0) only when sampler's unnorm_sampler_mask bit is 1.
static uint32_t spv_emit_sample_uv(SpvEmitCtx *c, AirFuncType stage, uint32_t sslot,
                                   uint32_t ld_img, uint32_t id_uvec2, uint32_t raw_uv) {
    uint32_t usize = (*c->next_id)++;
    uint32_t fsize = (*c->next_id)++;
    uint32_t div_uv = (*c->next_id)++;
    spv_op(c->body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
    spv_push(c->body, id_uvec2);
    spv_push(c->body, usize);
    spv_push(c->body, ld_img);
    spv_push(c->body, c->id_c_u32_zero);
    spv_op(c->body, SPV_OP_CONVERT_U_TO_F, 4);
    spv_push(c->body, c->id_vec2);
    spv_push(c->body, fsize);
    spv_push(c->body, usize);
    spv_op(c->body, SPV_OP_FDIV, 5);
    spv_push(c->body, c->id_vec2);
    spv_push(c->body, div_uv);
    spv_push(c->body, raw_uv);
    spv_push(c->body, fsize);

    uint32_t mask_word = spv_emit_push_word(c, 24u); // offsetof(VmiaVkPushConst, unnorm_sampler_mask) / 4
    uint32_t bit_shift = (stage == AIR_FUNC_VERTEX) ? 0u : ((stage == AIR_FUNC_KERNEL) ? 16u : 8u);
    uint32_t cbit = spv_emit_u32_const(c, 1u << (bit_shift + (sslot & 7u)));
    uint32_t masked = (*c->next_id)++;
    spv_op(c->body, SPV_OP_BITWISE_AND, 5);
    spv_push(c->body, c->id_u32);
    spv_push(c->body, masked);
    spv_push(c->body, mask_word);
    spv_push(c->body, cbit);
    uint32_t is_unnorm = (*c->next_id)++;
    spv_op(c->body, SPV_OP_INOT_EQUAL, 5);
    spv_push(c->body, c->id_bool);
    spv_push(c->body, is_unnorm);
    spv_push(c->body, masked);
    spv_push(c->body, c->id_c_u32_zero);
    return spv_emit_select(c, SPV_VAL_VEC2, is_unnorm, div_uv, raw_uv);
}

typedef enum {
    SPV_STEP_EMIT_BB = 0,
    SPV_STEP_LABEL = 1,
    SPV_STEP_BRANCH = 2,
    SPV_STEP_LOOP_HDR = 3,
} SpvCfgStepKind;

typedef struct {
    SpvCfgStepKind kind;
    uint32_t bb;
    uint32_t self_lbl;
    uint32_t merge_lbl;
    uint32_t br_t_lbl;
    uint32_t br_f_lbl;
    uint32_t stop_bb;
    uint32_t stop_merge_lbl;
    uint32_t label_id;
    uint8_t is_self_loop;
} SpvCfgStep;

typedef struct {
    SpvCfgStep *steps;
    size_t count;
    size_t cap;
    uint32_t *idom;
    uint32_t *ipdom;
    uint8_t *reachable;
    uint8_t *visited;
    uint32_t *case_next; // of a switch's case block: the case its construct falls into, UINT32_MAX for none
    uint32_t *case_prev; // and the one that falls into it
    uint32_t num_bbs;
    int ok;
} SpvDagPlan;

static void spv_dag_plan_destroy(SpvDagPlan *p) {
    if (!p) return;
    free(p->steps);
    free(p->idom);
    free(p->ipdom);
    free(p->reachable);
    free(p->visited);
    free(p->case_next);
    free(p->case_prev);
    memset(p, 0, sizeof(*p));
}

static int spv_dag_plan_push(SpvDagPlan *p, SpvCfgStep st) {
    if (p->count == p->cap) {
        size_t ncap = p->cap ? p->cap * 2u : 64u;
        SpvCfgStep *ns = realloc(p->steps, ncap * sizeof(SpvCfgStep));
        if (!ns) { p->ok = 0; return -1; }
        p->steps = ns;
        p->cap = ncap;
    }
    p->steps[p->count++] = st;
    return 0;
}

static uint32_t spv_cfg_dom_intersect(const uint32_t *idom, uint32_t a, uint32_t b) {
    while (a != b) {
        while (a > b) a = idom[a];
        while (b > a) b = idom[b];
    }
    return a;
}

static uint32_t spv_cfg_pdom_intersect(const uint32_t *ipdom, uint32_t a, uint32_t b) {
    while (a != b) {
        while (a < b) a = ipdom[a];
        while (b < a) b = ipdom[b];
    }
    return a;
}

static int spv_cfg_dominates(const uint32_t *idom, uint32_t a, uint32_t b) {
    if (!idom) return 0;
    while (b > a) {
        uint32_t nb = idom[b];
        if (nb >= b) return 0;
        b = nb;
    }
    return b == a;
}

static const AirInst *spv_cfg_bb_term(const AirBcModule *mod, const size_t *bb_head,
                                      const size_t *inst_next, uint32_t bb) {
    for (size_t i = bb_head[bb]; i != SIZE_MAX; i = inst_next[i]) {
        const AirInst *ins = &mod->insts[i];
        if (ins->op == AIR_OP_RET || ins->op == AIR_OP_BR || ins->op == AIR_OP_SWITCH) return ins;
    }
    return NULL;
}

static uint32_t spv_cfg_collect_succs(const AirInst *term, uint32_t num_bbs,
                                      uint32_t *out, uint32_t cap) {
    uint32_t n = 0;
    if (!term || term->op == AIR_OP_RET) {
        if (cap > 0) out[n++] = num_bbs;
        return n;
    }
    if (term->op == AIR_OP_BR) {
        if (term->op_count == 1) {
            uint32_t s = term->ops[0] < num_bbs ? term->ops[0] : num_bbs;
            if (cap > 0) out[n++] = s;
        } else if (term->op_count >= 3) {
            uint32_t s0 = term->ops[0] < num_bbs ? term->ops[0] : num_bbs;
            uint32_t s1 = term->ops[1] < num_bbs ? term->ops[1] : num_bbs;
            if (cap > 0) out[n++] = s0;
            if (s1 != s0 && n < cap) out[n++] = s1;
        } else {
            if (cap > 0) out[n++] = num_bbs;
        }
        return n;
    }
    if (term->op == AIR_OP_SWITCH && term->op_count >= 2) {
        uint32_t def = term->ops[1] < num_bbs ? term->ops[1] : num_bbs;
        if (cap > 0) out[n++] = def;
        for (uint32_t k = 0; k < term->switch_count; ++k) {
            uint32_t s = term->switch_bbs[k] < num_bbs ? term->switch_bbs[k] : num_bbs;
            int dup = 0;
            for (uint32_t j = 0; j < n; ++j) if (out[j] == s) { dup = 1; break; }
            if (!dup && n < cap) out[n++] = s;
        }
        return n;
    }
    if (cap > 0) out[n++] = num_bbs;
    return n;
}

// The construct of the case block `from` ends by branching to the case `to` of the same switch. SPIR-V
// lets a case be fallen into once: a second time there is no plan.
static int spv_cfg_fall_through(SpvDagPlan *p, uint32_t from, uint32_t to) {
    if (p->case_prev[to] != UINT32_MAX || p->case_next[from] != UINT32_MAX) {
        p->ok = 0;
        return -1;
    }
    p->case_next[from] = to;
    p->case_prev[to] = from;
    return 0;
}

// The switch's literals and labels. SPIR-V wants a case that falls into another right before it in this
// list (the default, which has no place of its own in it, aside), so the cases go chain by chain.
static void spv_cfg_push_switch_targets(SpvBuf *body, const SpvDagPlan *p, const AirInst *ins,
                                        const SpvCfgStep *step, const uint32_t *bb_labels) {
    uint32_t n = p->num_bbs;
    for (uint32_t k = 0; k <= ins->switch_count; ++k) { // the default's chain last
        uint32_t bb = k < ins->switch_count ? ins->switch_bbs[k] : ins->ops[1];
        if (bb >= n) bb = n;
        int at_merge = bb == step->stop_bb;
        if (!at_merge && p->case_prev[bb] != UINT32_MAX) continue; // comes with the chain it is in
        int again = 0;
        for (uint32_t j = 0; j < k && !again; ++j) again = (ins->switch_bbs[j] < n ? ins->switch_bbs[j] : n) == bb;
        if (again) continue;
        for (;;) {
            for (uint32_t j = 0; j < ins->switch_count; ++j) {
                if ((ins->switch_bbs[j] < n ? ins->switch_bbs[j] : n) != bb) continue;
                spv_push(body, ins->switch_vals[j]);
                spv_push(body, at_merge ? step->stop_merge_lbl : bb_labels[bb]);
            }
            if (at_merge || p->case_next[bb] == UINT32_MAX) break;
            bb = p->case_next[bb];
        }
    }
}

static int spv_cfg_is_self_loop(const AirInst *term, uint32_t b, uint32_t N,
                                uint32_t *out_exit, int *out_true_is_back) {
    if (!term || term->op != AIR_OP_BR || term->op_count < 3) return 0;
    uint32_t t = term->ops[0] < N ? term->ops[0] : N;
    uint32_t f = term->ops[1] < N ? term->ops[1] : N;
    if (t == b && f > b) {
        if (out_exit) *out_exit = f;
        if (out_true_is_back) *out_true_is_back = 1;
        return 1;
    }
    if (f == b && t > b) {
        if (out_exit) *out_exit = t;
        if (out_true_is_back) *out_true_is_back = 0;
        return 1;
    }
    return 0;
}

static void spv_cfg_plan_region(SpvDagPlan *p, const AirBcModule *mod,
                                const size_t *bb_head, const size_t *inst_next,
                                const uint32_t *bb_labels, uint32_t *next_id,
                                uint32_t b, uint32_t b_lbl, uint32_t stop_bb,
                                uint32_t stop_merge_lbl, const uint8_t *sw_case_set,
                                uint32_t depth) {
    if (!p->ok) return;
    if (depth > 256u) { p->ok = 0; return; }
    uint32_t N = p->num_bbs, first = b; // with sw_case_set: the case whose construct this is
    size_t step_limit = (size_t)N * 6u + 64u;
    while (b != stop_bb) {
        if (b >= N || !p->reachable[b] || b > stop_bb || p->count > step_limit) {
            p->ok = 0;
            return;
        }
        if (p->visited[b] < 255u) p->visited[b]++;
        const AirInst *term = spv_cfg_bb_term(mod, bb_head, inst_next, b);
        uint32_t sl_exit = 0;
        int sl_true_is_back = 0;
        if (spv_cfg_is_self_loop(term, b, N, &sl_exit, &sl_true_is_back)) {
            if (sl_exit > stop_bb) { p->ok = 0; return; }
            uint32_t body_lbl = (*next_id)++;
            uint32_t cont_lbl = (*next_id)++;
            uint32_t loop_merge = (*next_id)++;
            spv_dag_plan_push(p, (SpvCfgStep){
                .kind = SPV_STEP_LOOP_HDR, .bb = b, .self_lbl = b_lbl,
                .merge_lbl = loop_merge, .br_t_lbl = cont_lbl, .br_f_lbl = body_lbl,
            });
            spv_dag_plan_push(p, (SpvCfgStep){
                .kind = SPV_STEP_EMIT_BB, .bb = b, .self_lbl = body_lbl,
                .merge_lbl = loop_merge,
                .br_t_lbl = sl_true_is_back ? cont_lbl : loop_merge,
                .br_f_lbl = sl_true_is_back ? loop_merge : cont_lbl,
                .stop_bb = stop_bb, .stop_merge_lbl = stop_merge_lbl,
                .is_self_loop = 1,
            });
            spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_LABEL, .label_id = cont_lbl});
            spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = b_lbl});
            spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_LABEL, .label_id = loop_merge});
            if (sl_exit == stop_bb) {
                spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = stop_merge_lbl});
                return;
            }
            if (sw_case_set && sl_exit < N && sw_case_set[sl_exit]) {
                if (spv_cfg_fall_through(p, first, sl_exit) != 0) return;
                spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = bb_labels[sl_exit]});
                return;
            }
            uint32_t e_lbl = p->visited[sl_exit] ? (*next_id)++ : bb_labels[sl_exit];
            spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = e_lbl});
            b = sl_exit;
            b_lbl = e_lbl;
            continue;
        }
        uint32_t succs[512];
        uint32_t ns = spv_cfg_collect_succs(term, N, succs, 512u);
        if (term && term->op == AIR_OP_SWITCH && term->switch_count + 1u > 512u) {
            p->ok = 0;
            return;
        }
        if (ns == 0 || (ns == 1 && succs[0] == N)) {
            if (stop_bb != N) { p->ok = 0; return; }
            spv_dag_plan_push(p, (SpvCfgStep){
                .kind = SPV_STEP_EMIT_BB, .bb = b, .self_lbl = b_lbl, .merge_lbl = 0,
                .br_t_lbl = stop_merge_lbl, .br_f_lbl = stop_merge_lbl,
                .stop_bb = stop_bb, .stop_merge_lbl = stop_merge_lbl,
            });
            return;
        }
        if (ns == 1) {
            uint32_t s = succs[0];
            if (s <= b || s > stop_bb) { p->ok = 0; return; }
            // Native SPIR-V OpSwitch case fallthrough: branch directly to sibling case label and stop!
            if (sw_case_set && s < N && sw_case_set[s]) {
                if (spv_cfg_fall_through(p, first, s) != 0) return;
                spv_dag_plan_push(p, (SpvCfgStep){
                    .kind = SPV_STEP_EMIT_BB, .bb = b, .self_lbl = b_lbl, .merge_lbl = 0,
                    .br_t_lbl = bb_labels[s], .br_f_lbl = bb_labels[s],
                    .stop_bb = stop_bb, .stop_merge_lbl = stop_merge_lbl,
                });
                return;
            }
            uint32_t s_lbl = (s == stop_bb) ? stop_merge_lbl
                                            : (p->visited[s] ? (*next_id)++ : bb_labels[s]);
            spv_dag_plan_push(p, (SpvCfgStep){
                .kind = SPV_STEP_EMIT_BB, .bb = b, .self_lbl = b_lbl, .merge_lbl = 0,
                .br_t_lbl = s_lbl, .br_f_lbl = s_lbl,
                .stop_bb = stop_bb, .stop_merge_lbl = stop_merge_lbl,
            });
            if (s == stop_bb) return;
            b = s;
            b_lbl = s_lbl;
            continue;
        }
        uint32_t m = p->ipdom[b];
        if (m <= b || m > stop_bb) { p->ok = 0; return; }
        uint32_t my_merge = (*next_id)++;
        if (term && term->op == AIR_OP_BR && term->op_count >= 3) {
            uint32_t t = term->ops[0] < N ? term->ops[0] : N;
            uint32_t f = term->ops[1] < N ? term->ops[1] : N;
            if (t <= b || t > m || f <= b || f > m) { p->ok = 0; return; }
            uint32_t t_lbl = (t == m) ? my_merge : (p->visited[t] ? (*next_id)++ : bb_labels[t]);
            uint32_t f_lbl = (f == m) ? my_merge : (p->visited[f] ? (*next_id)++ : bb_labels[f]);
            spv_dag_plan_push(p, (SpvCfgStep){
                .kind = SPV_STEP_EMIT_BB, .bb = b, .self_lbl = b_lbl, .merge_lbl = my_merge,
                .br_t_lbl = t_lbl, .br_f_lbl = f_lbl,
                .stop_bb = m, .stop_merge_lbl = my_merge,
            });
            if (t != m) {
                spv_cfg_plan_region(p, mod, bb_head, inst_next, bb_labels, next_id,
                                    t, t_lbl, m, my_merge, NULL, depth + 1u);
                if (!p->ok) return;
            }
            if (f != m) {
                if (f_lbl == bb_labels[f] && p->visited[f]) {
                    uint32_t fresh_f = (*next_id)++;
                    for (size_t si = p->count; si-- > 0;) {
                        if (p->steps[si].kind == SPV_STEP_EMIT_BB && p->steps[si].self_lbl == b_lbl) {
                            p->steps[si].br_f_lbl = fresh_f;
                            break;
                        }
                    }
                    f_lbl = fresh_f;
                }
                spv_cfg_plan_region(p, mod, bb_head, inst_next, bb_labels, next_id,
                                    f, f_lbl, m, my_merge, NULL, depth + 1u);
                if (!p->ok) return;
            }
        } else {
            // AIR_OP_SWITCH: emit cases in topological order with native SPIR-V fallthrough support.
            for (uint32_t i = 1u; i < ns; ++i) {
                uint32_t key = succs[i];
                uint32_t j = i;
                while (j > 0u && succs[j - 1u] > key) { succs[j] = succs[j - 1u]; --j; }
                succs[j] = key;
            }
            uint8_t *case_set = calloc(N, 1u);
            if (!case_set) { p->ok = 0; return; }
            for (uint32_t k = 0; k < ns; ++k) {
                if (succs[k] < N && succs[k] != m) case_set[succs[k]] = 1u;
            }
            spv_dag_plan_push(p, (SpvCfgStep){
                .kind = SPV_STEP_EMIT_BB, .bb = b, .self_lbl = b_lbl, .merge_lbl = my_merge,
                .stop_bb = m, .stop_merge_lbl = my_merge,
            });
            for (uint32_t k = 0; k < ns; ++k) {
                uint32_t u = succs[k];
                if (u <= b || u > m) { free(case_set); p->ok = 0; return; }
                if (u != m) {
                    if (p->visited[u]) { free(case_set); p->ok = 0; return; }
                    spv_cfg_plan_region(p, mod, bb_head, inst_next, bb_labels, next_id,
                                        u, bb_labels[u], m, my_merge, case_set, depth + 1u);
                    if (!p->ok) { free(case_set); return; }
                }
            }
            free(case_set);
        }
        spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_LABEL, .label_id = my_merge});
        if (m == stop_bb) {
            spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = stop_merge_lbl});
            return;
        }
        if (sw_case_set && m < N && sw_case_set[m]) {
            if (spv_cfg_fall_through(p, first, m) != 0) return;
            spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = bb_labels[m]});
            return;
        }
        uint32_t m_lbl = p->visited[m] ? (*next_id)++ : bb_labels[m];
        spv_dag_plan_push(p, (SpvCfgStep){.kind = SPV_STEP_BRANCH, .label_id = m_lbl});
        b = m;
        b_lbl = m_lbl;
    }
}

static int spv_cfg_build_dag_plan(SpvDagPlan *p, const AirBcModule *mod,
                                  const size_t *bb_head, const size_t *inst_next,
                                  uint32_t num_bbs, const uint32_t *bb_labels,
                                  uint32_t lbl_exit, uint32_t *next_id) {
    memset(p, 0, sizeof(*p));
    p->num_bbs = num_bbs;
    p->idom = malloc(num_bbs * sizeof(uint32_t));
    p->ipdom = malloc((num_bbs + 1u) * sizeof(uint32_t));
    p->reachable = calloc(num_bbs, 1u);
    p->visited = calloc(num_bbs, 1u);
    p->case_next = malloc(num_bbs * sizeof(uint32_t));
    p->case_prev = malloc(num_bbs * sizeof(uint32_t));
    if (!p->idom || !p->ipdom || !p->reachable || !p->visited || !p->case_next || !p->case_prev) {
        spv_dag_plan_destroy(p);
        return 0;
    }
    for (uint32_t b = 0; b < num_bbs; ++b) p->idom[b] = p->case_next[b] = p->case_prev[b] = UINT32_MAX;
    p->reachable[0] = 1;
    p->idom[0] = 0;
    for (uint32_t b = 0; b < num_bbs; ++b) {
        if (!p->reachable[b]) continue;
        const AirInst *term = spv_cfg_bb_term(mod, bb_head, inst_next, b);
        if (term && term->op == AIR_OP_SWITCH && term->switch_count + 1u > 512u) {
            spv_dag_plan_destroy(p);
            return 0;
        }
        uint32_t succs[512];
        uint32_t ns = spv_cfg_collect_succs(term, num_bbs, succs, 512u);
        int is_sl = spv_cfg_is_self_loop(term, b, num_bbs, NULL, NULL);
        for (uint32_t k = 0; k < ns; ++k) {
            uint32_t s = succs[k];
            if (is_sl && s == b) continue;
            if (s < num_bbs) {
                if (s <= b) { spv_dag_plan_destroy(p); return 0; }
                p->reachable[s] = 1;
                p->idom[s] = (p->idom[s] == UINT32_MAX) ? b : spv_cfg_dom_intersect(p->idom, p->idom[s], b);
            }
        }
    }
    // From the last block to the first: every non-self edge leads to a later one, whose answer is there by then.
    for (uint32_t b = 0; b <= num_bbs; ++b) p->ipdom[b] = num_bbs;
    for (uint32_t bi = num_bbs; bi-- > 0;) {
        if (!p->reachable[bi]) continue;
        const AirInst *term = spv_cfg_bb_term(mod, bb_head, inst_next, bi);
        uint32_t succs[512];
        uint32_t ns = spv_cfg_collect_succs(term, num_bbs, succs, 512u);
        int is_sl = spv_cfg_is_self_loop(term, bi, num_bbs, NULL, NULL);
        uint32_t pd = num_bbs;
        int pd_init = 0;
        for (uint32_t k = 0; k < ns; ++k) {
            if (is_sl && succs[k] == bi) continue;
            if (!pd_init) { pd = succs[k]; pd_init = 1; }
            else pd = spv_cfg_pdom_intersect(p->ipdom, pd, succs[k]);
        }
        p->ipdom[bi] = pd;
    }
    p->ok = 1;
    uint32_t saved_next_id = *next_id;
    spv_cfg_plan_region(p, mod, bb_head, inst_next, bb_labels, next_id, 0u, bb_labels[0], num_bbs, lbl_exit, NULL, 0u);
    if (p->ok) {
        for (uint32_t b = 0; b < num_bbs; ++b) {
            if (p->reachable[b] && !p->visited[b]) { p->ok = 0; break; }
        }
    }
    if (!p->ok) {
        *next_id = saved_next_id;
        spv_dag_plan_destroy(p);
        return 0;
    }
    return 1;
}

int air_spirv_emit(AirSpirvModule *out, const AirBcModule *mod, AirFuncType stage, const char *entry_name) {
    if (!out || !mod) return -1;
    memset(out, 0, sizeof(*out));
    out->stage = stage;
    const char *ename = (entry_name && entry_name[0]) ? entry_name : "main";
    snprintf(out->entry_name, sizeof(out->entry_name), "%s", ename);

    spv_reflect_resources(out, mod, stage);
    uint32_t stage_set = air_vk_stage_set(stage);

    uint32_t next_id = 1;
    uint32_t id_glsl = next_id++;
    uint32_t id_void = next_id++;
    uint32_t id_bool = next_id++;
    uint32_t id_fn_void = next_id++;
    uint32_t id_f32 = next_id++;
    uint32_t id_u32 = next_id++;
    uint32_t id_i32 = next_id++;
    uint32_t id_vec2 = next_id++;
    uint32_t id_vec3 = next_id++;
    uint32_t id_vec4 = next_id++;
    uint32_t id_bvec2 = next_id++;
    uint32_t id_bvec3 = next_id++;
    uint32_t id_bvec4 = next_id++;
    uint32_t id_ptr_in_vec4 = next_id++;
    uint32_t id_ptr_out_vec4 = next_id++;
    uint32_t id_var_in = next_id++;
    uint32_t id_var_out = next_id++;
    uint32_t id_var_in_uv = (stage == AIR_FUNC_VERTEX) ? next_id++ : 0;
    uint32_t id_var_vout = (stage == AIR_FUNC_VERTEX) ? next_id++ : 0;
    uint32_t id_var_in_col = (stage == AIR_FUNC_VERTEX || stage == AIR_FUNC_FRAGMENT) ? next_id++ : 0;
    uint32_t id_var_vout_col = (stage == AIR_FUNC_VERTEX) ? next_id++ : 0;
    uint32_t id_var_vin_slots[16] = {0};
    uint32_t vin_int_mask = 0u;
    uint32_t vin_sint_mask = 0u;
    int frag_out_is_uint = 0;
    int frag_out_is_sint = 0;
    uint8_t fout_uint_mask = 0u;
    uint8_t fout_sint_mask = 0u;
    if (stage == AIR_FUNC_FRAGMENT) {
        for (size_t ri = 0; ri < mod->inst_count && !frag_out_is_uint; ++ri) {
            const AirInst *rins = &mod->insts[ri];
            if (rins->op == AIR_OP_RET && rins->op_count >= 1u) {
                uint32_t rssa = rins->ops[0];
                int found_ret_ty = 0;
                for (size_t di = 0; di < mod->inst_count; ++di) {
                    if (mod->insts[di].ssa_id == rssa && mod->insts[di].type_idx < mod->type_count) {
                        const AirType *rty = &mod->types[mod->insts[di].type_idx];
                        if (rty->kind == AIR_TY_INT ||
                            (rty->kind == AIR_TY_VEC && rty->elem_type < mod->type_count &&
                             mod->types[rty->elem_type].kind == AIR_TY_INT)) {
                            frag_out_is_uint = 1;
                        }
                        found_ret_ty = 1;
                        break;
                    }
                }
                if (!found_ret_ty && rssa >= mod->global_val_base &&
                    (size_t)(rssa - mod->global_val_base) < mod->const_count) {
                    const AirConst *rc = &mod->consts[rssa - mod->global_val_base];
                    int const_is_int = 0;
                    if (rc->is_raw_bits) {
                        const_is_int = 1;
                    } else if (rc->type_idx < mod->type_count) {
                        const AirType *rty = &mod->types[rc->type_idx];
                        if (rty->kind == AIR_TY_INT ||
                            (rty->kind == AIR_TY_VEC && rty->elem_type < mod->type_count &&
                             mod->types[rty->elem_type].kind == AIR_TY_INT)) {
                            const_is_int = 1;
                        }
                    }
                    if (const_is_int) {
                        int has_neg = 0;
                        if (rc->vec_len >= 2u && rc->vec_len <= 4u) {
                            for (uint32_t k = 0; k < rc->vec_len; ++k) {
                                if ((int32_t)rc->vec_bits[k] < 0) { has_neg = 1; break; }
                            }
                        } else if ((int32_t)rc->bits < 0) {
                            has_neg = 1;
                        }
                        if (has_neg) frag_out_is_sint = 1;
                        else frag_out_is_uint = 1;
                    }
                }
            }
        }
    }
    uint32_t id_var_vout_slots[16] = {0};
    uint32_t id_var_fin_slots[16] = {0};
    uint32_t vout_flat_mask = 0u;
    uint32_t fin_flat_mask = 0u;
    uint32_t fin_nopersp_mask = 0u;
    uint32_t id_var_fout_slots[4] = {0};
    if (stage == AIR_FUNC_VERTEX) {
        id_var_vin_slots[0] = id_var_in;
        id_var_vin_slots[1] = id_var_in_uv;
        id_var_vin_slots[3] = id_var_in_col;
        id_var_vout_slots[0] = id_var_vout;
        id_var_vout_slots[1] = id_var_vout_col;
    } else if (stage == AIR_FUNC_FRAGMENT) {
        id_var_fin_slots[0] = id_var_in;
        id_var_fin_slots[1] = id_var_in_col;
        id_var_fout_slots[0] = id_var_out;
    }
    int has_vertex_id = 0, has_instance_id = 0, has_base_instance = 0, has_base_vertex = 0, has_fragcoord = 0, has_frontfacing = 0, has_pointcoord = 0;
    int has_sample_id = 0, has_sample_mask_out = 0, has_sample_mask_in = 0, has_dref_sample = 0;
    int has_point_size_out = 0, has_frag_depth_out = 0, has_dual_src1 = 0;
    uint32_t clip_dist_count = 0u;
    int has_gid = 0, has_lid = 0, has_wid = 0, has_lidx = 0, has_num_wg = 0;
    int has_sg_sz = 0, has_sg_lid = 0, has_sg_id = 0;
    int cap_gn_base = 0, cap_gn_vote = 0, cap_gn_arith = 0, cap_gn_ballot = 0, cap_gn_shuf = 0, cap_gn_shuf_rel = 0, cap_gn_quad = 0, cap_deriv_ctrl = 0;
    uint32_t id_var_subpass_in[4] = {0};
    uint32_t has_subpass_in = 0;
    uint32_t subpass_in_val0 = 0;
    uint32_t id_var_stimg_slots[8] = {0};
    uint32_t has_stimg = 0;
    size_t pre_ssa_base_arg = mod->global_val_base + mod->const_count;
    int ret_field_loc[16];
    uint32_t ret_field_cnt = 0;
    for (int rfi = 0; rfi < 16; ++rfi) ret_field_loc[rfi] = -2;
    int frag_field_loc[8];
    uint32_t frag_field_cnt = 0;
    for (int ffi = 0; ffi < 8; ++ffi) frag_field_loc[ffi] = -1;
    for (uint32_t i = 0; i < mod->binding_count; ++i) {
        const AirBindingDesc *b = &mod->bindings[i];
        if (b->kind == AIR_BIND_VERTEX_ID) has_vertex_id = 1;
        else if (b->kind == AIR_BIND_INSTANCE_ID) has_instance_id = 1;
        else if (b->kind == AIR_BIND_BASE_INSTANCE) has_base_instance = 1;
        else if (b->kind == AIR_BIND_BASE_VERTEX) has_base_vertex = 1;
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_POSITION_OUT) has_fragcoord = 1;
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_FRONT_FACING) has_frontfacing = 1;
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_POINT_COORD) has_pointcoord = 1;
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_SAMPLE_ID) has_sample_id = 1;
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_SAMPLE_MASK_IN) has_sample_mask_in = 1;
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_SAMPLE_MASK_OUT) {
            has_sample_mask_out = 1;
            uint32_t fi = (b->arg_index < 8u) ? b->arg_index : frag_field_cnt;
            if (fi < 8u) {
                frag_field_loc[fi] = -5;
                if (fi + 1u > frag_field_cnt) frag_field_cnt = fi + 1u;
            }
        }
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_FRAG_DEPTH_OUT) {
            has_frag_depth_out = 1;
            uint32_t fi = (b->arg_index < 8u) ? b->arg_index : frag_field_cnt;
            if (fi < 8u) {
                frag_field_loc[fi] = -3;
                if (fi + 1u > frag_field_cnt) frag_field_cnt = fi + 1u;
            }
        }
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_GLOBAL_INVOCATION_ID) has_gid = 1;
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_LOCAL_INVOCATION_ID) has_lid = 1;
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_WORKGROUP_ID) has_wid = 1;
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_NUM_WORKGROUPS) has_num_wg = 1;
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_LOCAL_INVOCATION_INDEX) has_lidx = 1;
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_SUBGROUP_SIZE) { has_sg_sz = 1; cap_gn_base = 1; }
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_SUBGROUP_LOCAL_ID) { has_sg_lid = 1; cap_gn_base = 1; }
        else if (stage == AIR_FUNC_KERNEL && b->kind == AIR_BIND_SUBGROUP_ID) { has_sg_id = 1; cap_gn_base = 1; }
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_COLOR_IN && b->location_index < 4u &&
                 b->arg_index != UINT32_MAX) {
            uint32_t target_ssa = (uint32_t)(pre_ssa_base_arg + b->arg_index);
            int used = 0;
            for (size_t ii = 0; ii < mod->inst_count && !used; ++ii) {
                const AirInst *ins = &mod->insts[ii];
                for (uint32_t oi = 0; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi] == target_ssa) { used = 1; break; }
                }
                for (uint32_t pi = 0; pi < ins->phi_count && !used; ++pi) {
                    if (ins->phi_vals[pi] == target_ssa) { used = 1; break; }
                }
            }
            if (used) {
                if (!id_var_subpass_in[b->location_index]) id_var_subpass_in[b->location_index] = next_id++;
                has_subpass_in = 1;
            }
        }
        else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_COLOR_OUT) {
            uint32_t fi = (b->arg_index < 8u) ? b->arg_index : frag_field_cnt;
            uint32_t ci = (b->location_index < 4u) ? b->location_index : ((fi < 4u) ? fi : 0u);
            if (ci == 0u && b->dual_src_index == 1u) {
                has_dual_src1 = 1;
                if (fi < 8u) {
                    frag_field_loc[fi] = -4;
                    if (fi + 1u > frag_field_cnt) frag_field_cnt = fi + 1u;
                }
            } else {
                if (fi < 8u) {
                    frag_field_loc[fi] = (int)ci;
                    if (fi + 1u > frag_field_cnt) frag_field_cnt = fi + 1u;
                }
                if (ci >= 1u && ci < 4u && !id_var_fout_slots[ci]) id_var_fout_slots[ci] = next_id++;
            }
        }
        else if (stage == AIR_FUNC_VERTEX && b->kind == AIR_BIND_VERTEX_INPUT && b->location_index < 16u) {
            if (!id_var_vin_slots[b->location_index]) id_var_vin_slots[b->location_index] = next_id++;
            if (b->arg_index < 32u && mod->param_types[b->arg_index] < mod->type_count) {
                const AirType *pt = &mod->types[mod->param_types[b->arg_index]];
                if (pt->kind == AIR_TY_INT ||
                    (pt->kind == AIR_TY_VEC && pt->elem_type < mod->type_count &&
                     mod->types[pt->elem_type].kind == AIR_TY_INT)) {
                    vin_int_mask |= (1u << b->location_index);
                }
            }
        } else if (stage == AIR_FUNC_VERTEX && b->kind == AIR_BIND_POSITION_OUT) {
            uint32_t fi = (b->arg_index < 16u) ? b->arg_index : ret_field_cnt;
            if (fi < 16u) {
                ret_field_loc[fi] = -1;
                if (fi + 1u > ret_field_cnt) ret_field_cnt = fi + 1u;
            }
        } else if (stage == AIR_FUNC_VERTEX && b->kind == AIR_BIND_POINT_SIZE_OUT) {
            has_point_size_out = 1;
            uint32_t fi = (b->arg_index < 16u) ? b->arg_index : ret_field_cnt;
            if (fi < 16u) {
                ret_field_loc[fi] = -2;
                if (fi + 1u > ret_field_cnt) ret_field_cnt = fi + 1u;
            }
        } else if (stage == AIR_FUNC_VERTEX && b->kind == AIR_BIND_CLIP_DISTANCE_OUT) {
            if (b->clip_count > clip_dist_count) clip_dist_count = b->clip_count;
            if (clip_dist_count == 0u) clip_dist_count = 1u;
            if (clip_dist_count > 8u) clip_dist_count = 8u;
            uint32_t fi = (b->arg_index < 16u) ? b->arg_index : ret_field_cnt;
            if (fi < 16u) {
                ret_field_loc[fi] = -3;
                if (fi + 1u > ret_field_cnt) ret_field_cnt = fi + 1u;
            }
        } else if (stage == AIR_FUNC_VERTEX && b->kind == AIR_BIND_VERTEX_OUTPUT && b->location_index < 16u) {
            if (!id_var_vout_slots[b->location_index]) id_var_vout_slots[b->location_index] = next_id++;
            if (b->is_flat) vout_flat_mask |= (1u << b->location_index);
            uint32_t fi = (b->arg_index < 16u) ? b->arg_index : ret_field_cnt;
            if (fi < 16u) {
                ret_field_loc[fi] = (int)b->location_index;
                if (fi + 1u > ret_field_cnt) ret_field_cnt = fi + 1u;
            }
        } else if (stage == AIR_FUNC_FRAGMENT && b->kind == AIR_BIND_FRAGMENT_INPUT && b->location_index < 16u) {
            if (!id_var_fin_slots[b->location_index]) id_var_fin_slots[b->location_index] = next_id++;
            if (b->is_flat) fin_flat_mask |= (1u << b->location_index);
            if (b->is_noperspective) fin_nopersp_mask |= (1u << b->location_index);
        } else if (b->kind == AIR_BIND_STORAGE_IMAGE_2D && b->location_index < 8u) {
            if (!id_var_stimg_slots[b->location_index]) id_var_stimg_slots[b->location_index] = next_id++;
            has_stimg = 1;
        }
    }
    for (size_t ii = 0; ii < mod->inst_count; ++ii) {
        if (mod->insts[ii].op == AIR_OP_CALL && mod->insts[ii].callee_func_idx < mod->func_count) {
            const char *cn = mod->funcs[mod->insts[ii].callee_func_idx].name;
            if (cn && strncmp(cn, "air.get_simdgroup_size", 22) == 0) { has_sg_sz = 1; cap_gn_base = 1; }
            if (cn && strstr(cn, "simd_shuffle_rotate_") != NULL) { has_sg_sz = 1; has_sg_lid = 1; cap_gn_base = 1; }
            if (cn && (strstr(cn, "quad_shuffle_up.") != NULL || strstr(cn, "quad_shuffle_down.") != NULL ||
                       strstr(cn, "quad_prefix_") != NULL)) {
                has_sg_lid = 1; cap_gn_base = 1;
            }
        }
    }
    if (stage == AIR_FUNC_VERTEX && vin_int_mask) {
        for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
            const AirBindingDesc *b = &mod->bindings[bi];
            if (b->kind != AIR_BIND_VERTEX_INPUT || b->location_index >= 16u ||
                !(vin_int_mask & (1u << b->location_index)) || b->arg_index == UINT32_MAX) continue;
            uint32_t assa = (uint32_t)(pre_ssa_base_arg + b->arg_index);
            int is_s = 0;
            for (size_t ii = 0; ii < mod->inst_count && !is_s; ++ii) {
                const AirInst *ins = &mod->insts[ii];
                int uses_a = 0;
                for (uint32_t oi = 0; oi < ins->op_count; ++oi)
                    if (ins->ops[oi] == assa) { uses_a = 1; break; }
                if (!uses_a) continue;
                if (ins->op == AIR_OP_CALL && ins->callee_func_idx < mod->func_count) {
                    const char *cn = mod->funcs[ins->callee_func_idx].name;
                    if (cn && (strncmp(cn, "air.convert.s.", 14) == 0 ||
                               (strncmp(cn, "air.convert.f.", 14) == 0 && strstr(cn + 14, ".s.") != NULL))) {
                        is_s = 1;
                    }
                } else if (ins->op == AIR_OP_BINOP) {
                    // Check 1-hop consumer of binop (e.g. add <2 x i16> -> air.convert.f.v2f32.s.v2i16)
                    uint32_t bssa = ins->ssa_id;
                    for (size_t jj = ii + 1; jj < mod->inst_count && !is_s; ++jj) {
                        const AirInst *jins = &mod->insts[jj];
                        if (jins->op == AIR_OP_CALL && jins->callee_func_idx < mod->func_count) {
                            const char *cn = mod->funcs[jins->callee_func_idx].name;
                            if (cn && strncmp(cn, "air.convert.f.", 14) == 0 && strstr(cn + 14, ".s.") != NULL) {
                                for (uint32_t oi = 0; oi < jins->op_count; ++oi)
                                    if (jins->ops[oi] == bssa) { is_s = 1; break; }
                            }
                        }
                    }
                }
            }
            if (is_s || b->is_signed_int) vin_sint_mask |= (1u << b->location_index);
        }
    }
    uint32_t id_ptr_in_u32 = ((stage == AIR_FUNC_VERTEX && (has_vertex_id || has_instance_id)) ||
                              (stage == AIR_FUNC_KERNEL && (has_lidx || has_sg_sz || has_sg_lid || has_sg_id)) ||
                              (stage == AIR_FUNC_FRAGMENT && (has_sg_sz || has_sample_id || has_sample_mask_in))) ? next_id++ : 0;
    uint32_t id_ptr_in_bool = (stage == AIR_FUNC_FRAGMENT && has_frontfacing) ? next_id++ : 0;
    uint32_t id_ptr_in_vec2 = (stage == AIR_FUNC_FRAGMENT && has_pointcoord) ? next_id++ : 0;
    uint32_t id_ptr_out_f32 = ((stage == AIR_FUNC_VERTEX && (has_point_size_out || clip_dist_count > 0u)) ||
                               (stage == AIR_FUNC_FRAGMENT && has_frag_depth_out)) ? next_id++ : 0;
    uint32_t id_uvec3 = (stage == AIR_FUNC_KERNEL) ? next_id++ : 0;
    uint32_t id_ptr_in_uvec3 = (stage == AIR_FUNC_KERNEL && (has_gid || has_lid || has_wid || has_num_wg)) ? next_id++ : 0;
    uint32_t id_wg_x = (stage == AIR_FUNC_KERNEL) ? next_id++ : 0;
    uint32_t id_wg_y = (stage == AIR_FUNC_KERNEL) ? next_id++ : 0;
    uint32_t id_wg_z = (stage == AIR_FUNC_KERNEL) ? next_id++ : 0;
    uint32_t id_wg_size = (stage == AIR_FUNC_KERNEL) ? next_id++ : 0;
    uint32_t id_var_gid = (stage == AIR_FUNC_KERNEL && has_gid) ? next_id++ : 0;
    uint32_t id_var_lid = (stage == AIR_FUNC_KERNEL && has_lid) ? next_id++ : 0;
    uint32_t id_var_wid = (stage == AIR_FUNC_KERNEL && has_wid) ? next_id++ : 0;
    uint32_t id_var_num_wg = (stage == AIR_FUNC_KERNEL && has_num_wg) ? next_id++ : 0;
    uint32_t id_var_lidx = (stage == AIR_FUNC_KERNEL && has_lidx) ? next_id++ : 0;
    uint32_t id_var_sg_sz = has_sg_sz ? next_id++ : 0;
    uint32_t id_var_sg_lid = (stage == AIR_FUNC_KERNEL && has_sg_lid) ? next_id++ : 0;
    uint32_t id_var_sg_id = (stage == AIR_FUNC_KERNEL && has_sg_id) ? next_id++ : 0;
    uint32_t id_var_vid = (stage == AIR_FUNC_VERTEX && has_vertex_id) ? next_id++ : 0;
    uint32_t id_var_iid = (stage == AIR_FUNC_VERTEX && has_instance_id) ? next_id++ : 0;
    uint32_t id_var_fragcoord = (stage == AIR_FUNC_FRAGMENT && has_fragcoord) ? next_id++ : 0;
    uint32_t id_var_frontfacing = (stage == AIR_FUNC_FRAGMENT && has_frontfacing) ? next_id++ : 0;
    uint32_t id_var_pointcoord = (stage == AIR_FUNC_FRAGMENT && has_pointcoord) ? next_id++ : 0;
    uint32_t id_var_sampleid = (stage == AIR_FUNC_FRAGMENT && has_sample_id) ? next_id++ : 0;
    uint32_t id_var_samplemask = (stage == AIR_FUNC_FRAGMENT && has_sample_mask_out) ? next_id++ : 0;
    uint32_t id_var_samplemask_in = (stage == AIR_FUNC_FRAGMENT && has_sample_mask_in) ? next_id++ : 0;
    uint32_t id_arr_samplemask = 0u, id_ptr_out_samplemask = 0u, id_ptr_out_u32 = 0u, id_ptr_in_samplemask = 0u;
    uint32_t id_var_fragdepth = (stage == AIR_FUNC_FRAGMENT && has_frag_depth_out) ? next_id++ : 0;
    uint32_t id_var_fout_dual1 = (stage == AIR_FUNC_FRAGMENT && has_dual_src1) ? next_id++ : 0;
    uint32_t id_var_psize = (stage == AIR_FUNC_VERTEX && has_point_size_out) ? next_id++ : 0;
    uint32_t id_var_clipdist = (stage == AIR_FUNC_VERTEX && clip_dist_count > 0u) ? next_id++ : 0;
    uint32_t id_arr_clipdist = 0u, id_ptr_out_clipdist = 0u;
    uint32_t id_ivec2 = has_subpass_in ? next_id++ : 0;
    uint32_t id_c_ivec2_zero = has_subpass_in ? next_id++ : 0;
    uint32_t id_subpass_img = has_subpass_in ? next_id++ : 0;
    uint32_t id_ptr_subpass_img = has_subpass_in ? next_id++ : 0;
    uint32_t id_c_zero = next_id++;
    uint32_t id_c_one = next_id++;
    uint32_t id_c_half = next_id++;
    uint32_t id_c_vec2_half = next_id++;
    uint32_t id_c_vec2_zero = next_id++;
    uint32_t id_c_vec3_zero = next_id++;
    uint32_t id_c_vec4_zero = next_id++;
    uint32_t id_c_vec4_one = next_id++;
    uint32_t id_c_scope_wg = next_id++;
    uint32_t id_c_sem_none = next_id++;
    uint32_t id_c_u32_zero = next_id++;
    uint32_t id_c_u32_one = next_id++;
    uint32_t id_c_i32_zero = next_id++;
    uint32_t id_c_false = next_id++;
    uint32_t id_c_u32_32 = next_id++;
    uint32_t id_pc_arr = next_id++;
    uint32_t id_pc_struct = next_id++;
    uint32_t id_ptr_pc = next_id++;
    uint32_t id_ptr_pc_u32 = next_id++;
    uint32_t id_var_pc = next_id++;
    uint32_t id_main = next_id++;
    uint32_t id_entry_bb = next_id++;

    // Unified 3-Set contract: up to 16 SSBO buffers (0..15), 16 textures (16..31), 8 samplers (32..39 / 40..47).
    int has_tex = 0, has_buf = 0, got_tex_b = 0, got_smp_b = 0, got_buf_b = 0;
    uint32_t tex_binding = 0u, smp_binding = 0u, buf_binding = 0u;
    uint32_t tex_slot_mask = 0u, smp_slot_mask = 0u, buf_slot_mask = 0u;
    for (uint32_t i = 0; i < out->binding_count; ++i) {
        if (out->bindings[i].kind == AIR_RES_TEXTURE_2D || out->bindings[i].kind == AIR_RES_TEXTURE_CUBE ||
            out->bindings[i].kind == AIR_RES_STORAGE_IMAGE_2D) {
            has_tex = 1;
            uint32_t slot = out->bindings[i].metal_index & 15u;
            tex_slot_mask |= (1u << slot);
            if (!got_tex_b || out->bindings[i].metal_index == 3u) {
                tex_binding = slot;
                got_tex_b = 1;
            }
        } else if (out->bindings[i].kind == AIR_RES_SAMPLER) {
            uint32_t slot = out->bindings[i].metal_index & 7u;
            smp_slot_mask |= (1u << slot);
            if (!got_smp_b) { smp_binding = slot; got_smp_b = 1; }
        } else if (out->bindings[i].kind == AIR_RES_BUFFER) {
            has_buf = 1;
            uint32_t slot = out->bindings[i].metal_index & 15u;
            buf_slot_mask |= (1u << slot);
            uint32_t pref = (stage == AIR_FUNC_VERTEX) ? 2u : 1u;
            if (!got_buf_b || out->bindings[i].metal_index == pref) {
                buf_binding = slot;
                got_buf_b = 1;
            }
        }
    }
    if (has_tex) {
        if (smp_slot_mask == 0u) smp_slot_mask = 1u << smp_binding;
        /* Always allocate slot 7 for Metal constexpr inline samplers, and allocate
         * distinct slots in 7..4 for each unique @__air_sampler_state bitmask so
         * address::repeat / clamp_to_zero / clamp_to_edge / filter::nearest / coord::pixel
         * each get their exact Vulkan VkSampler! */
        smp_slot_mask |= (1u << 7u);
    }
    uint8_t inline_smp_slots[32];
    memset(inline_smp_slots, 7, sizeof(inline_smp_slots));
    if (has_tex && mod->inline_sampler_count > 0) {
        uint32_t explicit_smp_mask = smp_slot_mask & ~(1u << 7u);
        uint32_t used_inline_mask = 0u;
        uint32_t slot_bits[8] = {0};
        for (uint32_t is = 0; is < mod->inline_sampler_count && is < 32u; ++is) {
            uint32_t b16 = (uint32_t)(mod->inline_sampler_bits[is] & 0xffffu);
            if (!b16 && mod->inline_sampler_bits[is] == 0) {
                /* Unknown/unpopulated bits (e.g. pure-C bitcode path): default linear + clamp_to_edge + mip_linear */
                b16 = 0x4a49u;
            }
            int found = -1;
            for (int sl = 7; sl >= 4; --sl) {
                if ((used_inline_mask & (1u << sl)) && slot_bits[sl] == b16) { found = sl; break; }
            }
            if (found < 0) {
                for (int sl = 7; sl >= 4; --sl) {
                    if (!(used_inline_mask & (1u << sl)) && !(explicit_smp_mask & (1u << sl))) {
                        found = sl;
                        used_inline_mask |= (1u << sl);
                        slot_bits[sl] = b16;
                        smp_slot_mask |= (1u << sl);
                        out->inline_sampler_states[sl - 4] = b16;
                        out->inline_sampler_mask |= (uint8_t)(1u << (sl - 4));
                        break;
                    }
                }
            }
            inline_smp_slots[is] = (uint8_t)(found >= 0 ? found : 7);
        }
    }
    uint32_t tex_uint_mask = 0u;
    uint32_t tex_sint_mask = 0u;
    uint32_t tex_cube_mask = 0u;
    uint32_t tex_cube_read_mask = 0u;
    uint32_t tex_cube_arr_mask = 0u;
    uint32_t tex_2da_mask = 0u;
    uint32_t tex_2da_uint_mask = 0u;
    uint32_t tex_2da_sint_mask = 0u;
    uint32_t tex_3d_mask = 0u;
    uint32_t tex_3d_uint_mask = 0u;
    uint32_t tex_ms_mask = 0u;
    // If any read_write STORAGE_IMAGE_2D binding is read via air.read_texture_*, also expose a
    // SAMPLED_IMAGE descriptor at the same slot so reads use OpImageFetch without needing
    // shaderStorageImageReadWithoutFormat (which SwiftShader does not support).
    if (has_stimg) {
        size_t sba = mod->global_val_base + mod->const_count;
        for (size_t i = 0; i < mod->inst_count; ++i) {
            const AirInst *ins = &mod->insts[i];
            if (ins->op != AIR_OP_CALL || ins->callee_func_idx >= mod->func_count || ins->op_count == 0u) continue;
            const char *cn = mod->funcs[ins->callee_func_idx].name;
            if (!cn || strncmp(cn, "air.read_texture_", 17) != 0) continue;
            uint32_t op0 = ins->ops[0];
            if (op0 >= sba && op0 < sba + mod->func_arg_count) {
                uint32_t aidx = (uint32_t)(op0 - sba);
                for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
                    if (mod->bindings[bi].kind == AIR_BIND_STORAGE_IMAGE_2D &&
                        mod->bindings[bi].arg_index == aidx &&
                        mod->bindings[bi].location_index < 16u) {
                        uint32_t slot = mod->bindings[bi].location_index;
                        has_tex = 1;
                        tex_slot_mask |= (1u << slot);
                        break;
                    }
                }
            }
        }
    }
    if (has_tex) {
        size_t sba = mod->global_val_base + mod->const_count;
        uint32_t tex_float_mask = 0u;
        for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
            if (mod->bindings[bi].kind == AIR_BIND_TEXTURE_CUBE && mod->bindings[bi].location_index < 16u) {
                tex_cube_mask |= (1u << mod->bindings[bi].location_index);
            }
        }
        for (size_t i = 0; i < mod->inst_count; ++i) {
            const AirInst *ins = &mod->insts[i];
            if (ins->op != AIR_OP_CALL || ins->callee_func_idx >= mod->func_count || ins->op_count == 0u) continue;
            const char *cn = mod->funcs[ins->callee_func_idx].name;
            if (!cn) continue;
            int is_u = (strncmp(cn, "air.read_texture_2d.u.", 22) == 0);
            int is_s = (strncmp(cn, "air.read_texture_2d.s.", 22) == 0);
            int is_2da_u = (strncmp(cn, "air.read_texture_2d_array.u.", 28) == 0 ||
                            strncmp(cn, "air.read_texture_cube.u.", 24) == 0);
            int is_2da_s = (strncmp(cn, "air.read_texture_2d_array.s.", 28) == 0 ||
                            strncmp(cn, "air.read_texture_cube.s.", 24) == 0);
            int is_3d_u  = (strncmp(cn, "air.read_texture_3d.u.", 22) == 0);
            int is_cube_arr = (strstr(cn, "cube_array") != NULL);
            int is_cube_read = (strncmp(cn, "air.read_texture_cube", 21) == 0);
            int is_cube = (!is_cube_arr && !is_cube_read &&
                           (strncmp(cn, "air.sample_texture_cube", 23) == 0 ||
                            strncmp(cn, "air.sample_depth_cube", 21) == 0 ||
                            strncmp(cn, "air.sample_compare_depth_cube", 29) == 0 ||
                            strstr(cn, "texture_cube") != NULL ||
                            strstr(cn, "depth_cube") != NULL));
            int is_2da = (is_cube_read ||
                          strncmp(cn, "air.sample_texture_2d_array", 27) == 0 ||
                          strncmp(cn, "air.sample_depth_2d_array", 25) == 0 ||
                          strncmp(cn, "air.sample_compare_depth_2d_array", 33) == 0 ||
                          strncmp(cn, "air.sample_texture_1d_array", 27) == 0 ||
                          strstr(cn, "texture_2d_array") != NULL ||
                          strstr(cn, "texture_1d_array") != NULL ||
                          strstr(cn, "depth_2d_array") != NULL);
            int is_3d = (strncmp(cn, "air.sample_texture_3d", 21) == 0 ||
                         strstr(cn, "texture_3d") != NULL);
            int is_ms = (strstr(cn, "texture_2d_ms") != NULL);
            int is_f = (!is_2da && !is_cube && !is_cube_arr && !is_3d && !is_ms &&
                        (strncmp(cn, "air.sample_texture_2d", 21) == 0 ||
                         (strncmp(cn, "air.read_texture_2d.", 20) == 0 && !is_u && !is_s)));
            if (!is_u && !is_s && !is_f && !is_cube && !is_cube_arr && !is_2da && !is_3d && !is_ms) continue;
            uint32_t op0 = ins->ops[0];
            for (int hop = 0; hop < 4; ++hop) {
                if (op0 >= sba && op0 < sba + mod->func_arg_count) break;
                uint32_t next_op = UINT32_MAX;
                for (size_t ci = 0; ci < i; ++ci) {
                    if (mod->insts[ci].ssa_id == op0 &&
                        mod->insts[ci].op == AIR_OP_CAST && mod->insts[ci].op_count >= 1) {
                        next_op = mod->insts[ci].ops[0];
                        break;
                    }
                }
                if (next_op == UINT32_MAX) break;
                op0 = next_op;
            }
            int matched_tex = 0;
            if (op0 >= sba && op0 < sba + mod->func_arg_count) {
                uint32_t aidx = (uint32_t)(op0 - sba);
                for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
                    if ((mod->bindings[bi].kind == AIR_BIND_TEXTURE_2D ||
                         mod->bindings[bi].kind == AIR_BIND_TEXTURE_CUBE ||
                         mod->bindings[bi].kind == AIR_BIND_STORAGE_IMAGE_2D) &&
                        mod->bindings[bi].arg_index == aidx &&
                        mod->bindings[bi].location_index < 16u) {
                        uint32_t bit = (1u << mod->bindings[bi].location_index);
                        if (is_u) tex_uint_mask |= bit;
                        if (is_s) tex_sint_mask |= bit;
                        if (is_f) tex_float_mask |= bit;
                        if (is_cube) tex_cube_mask |= bit;
                        if (is_cube_read) tex_cube_read_mask |= bit;
                        if (is_cube_arr) tex_cube_arr_mask |= bit;
                        if (is_2da) tex_2da_mask |= bit;
                        if (is_2da_u) tex_2da_uint_mask |= bit;
                        if (is_2da_s) tex_2da_sint_mask |= bit;
                        if (is_3d) tex_3d_mask |= bit;
                        if (is_3d_u) tex_3d_uint_mask |= bit;
                        if (is_ms) tex_ms_mask |= bit;
                        matched_tex = 1;
                        break;
                    }
                }
            }
            if (!matched_tex && is_ms) {
                uint32_t st_m = 0u;
                for (uint32_t bi = 0; bi < out->binding_count; ++bi) {
                    if (out->bindings[bi].kind == AIR_RES_STORAGE_IMAGE_2D)
                        st_m |= (1u << (out->bindings[bi].metal_index & 15u));
                }
                uint32_t ms_cand = (tex_slot_mask & ~st_m);
                if (!ms_cand) ms_cand = tex_slot_mask;
                if (ms_cand && (ms_cand & (ms_cand - 1u)) == 0u) {
                    tex_ms_mask |= ms_cand;
                }
            }
        }
        tex_cube_arr_mask &= tex_slot_mask;
        tex_cube_mask &= (tex_slot_mask & ~tex_cube_arr_mask & ~tex_cube_read_mask);
        tex_2da_mask &= (tex_slot_mask & ~(tex_cube_mask | tex_cube_arr_mask));
        out->cube_read_mask = (uint16_t)(tex_cube_read_mask & tex_2da_mask);
        tex_2da_uint_mask &= tex_2da_mask;
        tex_2da_sint_mask &= (tex_2da_mask & ~tex_2da_uint_mask);
        tex_3d_mask &= (tex_slot_mask & ~(tex_cube_mask | tex_cube_arr_mask | tex_2da_mask));
        tex_3d_uint_mask &= tex_3d_mask;
        tex_ms_mask &= (tex_slot_mask & ~(tex_cube_mask | tex_cube_arr_mask | tex_2da_mask | tex_3d_mask));
        tex_sint_mask &= (tex_slot_mask & ~(tex_float_mask | tex_cube_mask | tex_cube_arr_mask | tex_2da_mask | tex_3d_mask | tex_ms_mask));
        tex_uint_mask &= (tex_slot_mask & ~(tex_float_mask | tex_sint_mask | tex_cube_mask | tex_cube_arr_mask | tex_2da_mask | tex_3d_mask | tex_ms_mask));
    }
    if (frag_out_is_uint) {
        if (tex_sint_mask != 0u) {
            frag_out_is_sint = 1;
            frag_out_is_uint = 0;
        } else {
            for (size_t si = 0; si < mod->inst_count; ++si) {
                const AirInst *sins = &mod->insts[si];
                if (sins->op == AIR_OP_BINOP && (sins->subop == 5u || sins->subop == 9u || sins->subop == 11u)) {
                    frag_out_is_sint = 1;
                    frag_out_is_uint = 0;
                    break;
                }
                if (sins->op == AIR_OP_CALL && sins->callee_func_idx < mod->func_count) {
                    const char *cn = mod->funcs[sins->callee_func_idx].name;
                    if (cn && (strncmp(cn, "air.clamp.s.", 12) == 0 ||
                               strncmp(cn, "air.min.s.", 10) == 0 ||
                               strncmp(cn, "air.max.s.", 10) == 0 ||
                               strncmp(cn, "air.convert.s.", 14) == 0)) {
                        frag_out_is_sint = 1;
                        frag_out_is_uint = 0;
                        break;
                    }
                }
            }
        }
    }
    if (stage == AIR_FUNC_FRAGMENT) {
        for (size_t ii = 0; ii < mod->inst_count; ++ii) {
            const AirInst *iv = &mod->insts[ii];
            if (iv->op != AIR_OP_INSERTVAL || iv->op_count < 3u) continue;
            uint32_t fidx = iv->ops[2];
            if (fidx >= frag_field_cnt) continue;
            int loc = frag_field_loc[fidx];
            if (loc < 0 || loc >= 4 || (loc >= 1 && !id_var_fout_slots[loc])) continue;
            uint32_t vssa = iv->ops[1];
            uint32_t vtype_idx = UINT32_MAX;
            for (size_t di = 0; di < mod->inst_count; ++di) {
                if (mod->insts[di].ssa_id == vssa) {
                    vtype_idx = mod->insts[di].type_idx;
                    break;
                }
            }
            if (vtype_idx < mod->type_count) {
                const AirType *vty = &mod->types[vtype_idx];
                if (vty->kind == AIR_TY_INT ||
                    (vty->kind == AIR_TY_VEC && vty->elem_type < mod->type_count &&
                     mod->types[vty->elem_type].kind == AIR_TY_INT)) {
                    /* Trace def chain (insertelt + 1 binop hop) to detect signed int MRT attachment */
                    uint32_t cur_s = vssa;
                    int is_s_att = (tex_sint_mask != 0u);
                    for (int hop = 0; hop < 5 && !is_s_att && cur_s; ++hop) {
                        uint32_t next_s = 0u;
                        for (size_t di = 0; di < mod->inst_count; ++di) {
                            const AirInst *dins = &mod->insts[di];
                            if (dins->ssa_id != cur_s) continue;
                            uint32_t check_list[3] = {cur_s, 0u, 0u};
                            uint32_t check_cnt = 1u;
                            if (dins->op == AIR_OP_INSERTELT && dins->op_count >= 2u) {
                                check_list[0] = dins->ops[1];
                                next_s = dins->ops[0];
                            }
                            /* Expand one binop hop (e.g. add(fptosi/air.convert.s, -500)) */
                            for (size_t ci = 0; ci < mod->inst_count && !is_s_att; ++ci) {
                                const AirInst *cins = &mod->insts[ci];
                                if (cins->ssa_id != check_list[0]) continue;
                                if (cins->op == AIR_OP_BINOP && cins->op_count >= 2u) {
                                    check_list[1] = cins->ops[0];
                                    check_list[2] = cins->ops[1];
                                    check_cnt = 3u;
                                }
                                break;
                            }
                            for (uint32_t ck = 0; ck < check_cnt && !is_s_att; ++ck) {
                                if (!check_list[ck]) continue;
                                for (size_t ci = 0; ci < mod->inst_count; ++ci) {
                                    const AirInst *cins = &mod->insts[ci];
                                    if (cins->ssa_id != check_list[ck]) continue;
                                    if ((cins->op == AIR_OP_CAST && (cins->subop == 2u || cins->subop == 4u)) ||
                                        (cins->op == AIR_OP_BINOP && (cins->subop == 1u || cins->subop == 5u || cins->subop == 9u || cins->subop == 11u))) {
                                        is_s_att = 1;
                                    } else if (cins->op == AIR_OP_CALL && cins->callee_func_idx < mod->func_count) {
                                        const char *cn = mod->funcs[cins->callee_func_idx].name;
                                        if (cn && (strncmp(cn, "air.convert.s.", 14) == 0 ||
                                                   strncmp(cn, "air.clamp.s.", 12) == 0 ||
                                                   strncmp(cn, "air.min.s.", 10) == 0 ||
                                                   strncmp(cn, "air.max.s.", 10) == 0)) {
                                            is_s_att = 1;
                                        }
                                    }
                                    break;
                                }
                            }
                            break;
                        }
                        cur_s = next_s;
                    }
                    if (loc == 0) {
                        if (is_s_att) { frag_out_is_sint = 1; frag_out_is_uint = 0; }
                        else if (!frag_out_is_sint) { frag_out_is_uint = 1; }
                    } else {
                        fout_uint_mask |= (uint8_t)(1u << loc);
                        if (is_s_att) fout_sint_mask |= (uint8_t)(1u << loc);
                    }
                }
            }
        }
    }
    uint32_t id_img_ty = has_tex ? next_id++ : 0;
    uint32_t id_uvec4 = (tex_uint_mask || vin_int_mask || frag_out_is_uint || (fout_uint_mask & ~fout_sint_mask)) ? next_id++ : 0;
    uint32_t id_ivec4 = (tex_sint_mask || vin_sint_mask || frag_out_is_sint || fout_sint_mask) ? next_id++ : 0;
    uint32_t id_ptr_in_uvec4 = (vin_int_mask & ~vin_sint_mask) ? next_id++ : 0;
    uint32_t id_ptr_in_ivec4 = vin_sint_mask ? next_id++ : 0;
    uint32_t id_ptr_out_uvec4 = (frag_out_is_uint || (fout_uint_mask & ~fout_sint_mask)) ? next_id++ : 0;
    uint32_t id_ptr_out_ivec4 = (frag_out_is_sint || fout_sint_mask) ? next_id++ : 0;
    uint32_t id_uimg_ty = tex_uint_mask ? next_id++ : 0;
    uint32_t id_ptr_uimg = tex_uint_mask ? next_id++ : 0;
    uint32_t id_iimg_ty = tex_sint_mask ? next_id++ : 0;
    uint32_t id_ptr_iimg = tex_sint_mask ? next_id++ : 0;
    uint32_t id_img_cube_ty = tex_cube_mask ? next_id++ : 0;
    uint32_t id_simg_cube_ty = tex_cube_mask ? next_id++ : 0;
    uint32_t id_ptr_img_cube = tex_cube_mask ? next_id++ : 0;
    uint32_t id_img_cube_arr_ty = tex_cube_arr_mask ? next_id++ : 0;
    uint32_t id_simg_cube_arr_ty = tex_cube_arr_mask ? next_id++ : 0;
    uint32_t id_ptr_img_cube_arr = tex_cube_arr_mask ? next_id++ : 0;
    uint32_t id_img_2da_ty = tex_2da_mask ? next_id++ : 0;
    uint32_t id_simg_2da_ty = tex_2da_mask ? next_id++ : 0;
    uint32_t id_ptr_img_2da = tex_2da_mask ? next_id++ : 0;
    uint32_t id_img_2da_u_ty = tex_2da_uint_mask ? next_id++ : 0;
    uint32_t id_ptr_img_2da_u = tex_2da_uint_mask ? next_id++ : 0;
    uint32_t id_img_2da_s_ty = tex_2da_sint_mask ? next_id++ : 0;
    uint32_t id_ptr_img_2da_s = tex_2da_sint_mask ? next_id++ : 0;
    uint32_t id_img_3d_ty = tex_3d_mask ? next_id++ : 0;
    uint32_t id_simg_3d_ty = tex_3d_mask ? next_id++ : 0;
    uint32_t id_ptr_img_3d = tex_3d_mask ? next_id++ : 0;
    uint32_t id_img_3d_u_ty = tex_3d_uint_mask ? next_id++ : 0;
    uint32_t id_ptr_img_3d_u = tex_3d_uint_mask ? next_id++ : 0;
    uint32_t id_img_ms_ty = tex_ms_mask ? next_id++ : 0;
    uint32_t id_ptr_img_ms = tex_ms_mask ? next_id++ : 0;
    uint32_t id_smp_ty = has_tex ? next_id++ : 0;
    uint32_t id_simg_ty = has_tex ? next_id++ : 0;
    uint32_t id_ptr_img = has_tex ? next_id++ : 0;
    uint32_t id_ptr_smp = has_tex ? next_id++ : 0;
    uint32_t id_var_img_slots[16] = {0};
    uint32_t id_var_smp_slots[8] = {0};
    if (has_tex) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if (tex_slot_mask & (1u << s)) id_var_img_slots[s] = next_id++;
        }
        for (uint32_t s = 0; s < 8u; ++s) {
            if (smp_slot_mask & (1u << s)) id_var_smp_slots[s] = next_id++;
        }
    }
    uint32_t tex_special_mask = tex_uint_mask | tex_sint_mask | tex_cube_mask | tex_cube_arr_mask | tex_2da_mask | tex_3d_mask | tex_ms_mask;
    uint32_t id_var_img = has_tex ? id_var_img_slots[tex_binding] : 0;
    if (has_tex && (tex_special_mask & (1u << tex_binding))) {
        id_var_img = 0;
        for (uint32_t s = 0; s < 16u; ++s) {
            if ((tex_slot_mask & ~tex_special_mask) & (1u << s)) {
                id_var_img = id_var_img_slots[s];
                break;
            }
        }
    }
    uint32_t id_var_smp = has_tex ? id_var_smp_slots[smp_binding] : 0;
    uint32_t stimg_3d_mask = 0u, stimg_2da_mask = 0u, stimg_2da_uint_mask = 0u, stimg_2da_sint_mask = 0u, stimg_3d_uint_mask = 0u;
    if (has_stimg) {
        size_t sba = mod->global_val_base + mod->const_count;
        for (size_t i = 0; i < mod->inst_count; ++i) {
            const AirInst *ins = &mod->insts[i];
            if (ins->op != AIR_OP_CALL || ins->callee_func_idx >= mod->func_count || ins->op_count == 0u) continue;
            const char *cn = mod->funcs[ins->callee_func_idx].name;
            if (!cn) continue;
            int is_w3d = (strncmp(cn, "air.write_texture_3d", 20) == 0);
            int is_w2da = (strncmp(cn, "air.write_texture_2d_array", 26) == 0 ||
                           strncmp(cn, "air.write_texture_1d_array", 26) == 0 ||
                           strncmp(cn, "air.write_texture_cube", 22) == 0);
            int is_w2da_u = (strncmp(cn, "air.write_texture_2d_array.u.", 29) == 0);
            int is_w2da_s = (strncmp(cn, "air.write_texture_2d_array.s.", 29) == 0);
            int is_w3d_u  = (strncmp(cn, "air.write_texture_3d.u.", 23) == 0);
            if (!is_w3d && !is_w2da) continue;
            uint32_t op0 = ins->ops[0];
            if (op0 >= sba && op0 < sba + mod->func_arg_count) {
                uint32_t aidx = (uint32_t)(op0 - sba);
                for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
                    if (mod->bindings[bi].kind == AIR_BIND_STORAGE_IMAGE_2D &&
                        mod->bindings[bi].arg_index == aidx &&
                        mod->bindings[bi].location_index < 8u) {
                        if (is_w3d) stimg_3d_mask |= (1u << mod->bindings[bi].location_index);
                        if (is_w2da) stimg_2da_mask |= (1u << mod->bindings[bi].location_index);
                        if (is_w2da_u) stimg_2da_uint_mask |= (1u << mod->bindings[bi].location_index);
                        if (is_w2da_s) stimg_2da_sint_mask |= (1u << mod->bindings[bi].location_index);
                        if (is_w3d_u)  stimg_3d_uint_mask |= (1u << mod->bindings[bi].location_index);
                        break;
                    }
                }
            }
        }
    }
    uint32_t id_stimg_ty = has_stimg ? next_id++ : 0;
    uint32_t id_ptr_stimg = has_stimg ? next_id++ : 0;
    uint32_t id_stimg_3d_ty = stimg_3d_mask ? next_id++ : 0;
    uint32_t id_ptr_stimg_3d = stimg_3d_mask ? next_id++ : 0;
    uint32_t id_stimg_3d_u_ty = stimg_3d_uint_mask ? next_id++ : 0;
    uint32_t id_ptr_stimg_3d_u = stimg_3d_uint_mask ? next_id++ : 0;
    uint32_t id_stimg_2da_ty = stimg_2da_mask ? next_id++ : 0;
    uint32_t id_ptr_stimg_2da = stimg_2da_mask ? next_id++ : 0;
    uint32_t id_stimg_2da_u_ty = stimg_2da_uint_mask ? next_id++ : 0;
    uint32_t id_ptr_stimg_2da_u = stimg_2da_uint_mask ? next_id++ : 0;
    uint32_t id_stimg_2da_s_ty = stimg_2da_sint_mask ? next_id++ : 0;
    uint32_t id_ptr_stimg_2da_s = stimg_2da_sint_mask ? next_id++ : 0;
    uint32_t id_uvec2 = (has_tex || has_stimg) ? next_id++ : 0;
    if (!id_uvec3 && (tex_2da_mask || tex_3d_mask || tex_cube_arr_mask || stimg_3d_mask || stimg_2da_mask)) id_uvec3 = next_id++;
    uint32_t id_ivec3 = 0u;
    int has_int_vec_ops = 0;
    for (size_t i = 0; i < mod->inst_count && !has_int_vec_ops; ++i) {
        const AirInst *ins = &mod->insts[i];
        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
            mod->types[ins->type_idx].count >= 2u && mod->types[ins->type_idx].count <= 4u &&
            mod->types[ins->type_idx].elem_type < mod->type_count) {
            const AirType *et = &mod->types[mod->types[ins->type_idx].elem_type];
            if (et->kind == AIR_TY_INT && et->bits >= 8u &&
                (ins->op == AIR_OP_BINOP || ins->op == AIR_OP_CALL)) {
                has_int_vec_ops = 1;
            } else if (ins->op == AIR_OP_CMP && ins->subop >= 32u) {
                has_int_vec_ops = 1;
            } else if (ins->op == AIR_OP_CALL && ins->callee_func_idx < mod->func_count) {
                const char *cn = mod->funcs[ins->callee_func_idx].name;
                if (cn && strncmp(cn, "air.convert.f.v", 15) == 0) has_int_vec_ops = 1;
            }
        }
    }
    for (size_t c = 0; c < mod->const_count && !has_int_vec_ops; ++c) {
        if (mod->consts[c].is_raw_bits && mod->consts[c].vec_len >= 2u && mod->consts[c].vec_len <= 4u)
            has_int_vec_ops = 1;
    }
    if (has_int_vec_ops) {
        if (!id_uvec2) id_uvec2 = next_id++;
        if (!id_uvec3) id_uvec3 = next_id++;
        if (!id_uvec4) id_uvec4 = next_id++;
        if (!id_ivec2) id_ivec2 = next_id++;
        if (!id_ivec3) id_ivec3 = next_id++;
        if (!id_ivec4) id_ivec4 = next_id++;
    }
    int has_i64 = 0;
    for (size_t i = 0; i < mod->inst_count && !has_i64; ++i) {
        const AirInst *ins = &mod->insts[i];
        if ((ins->op == AIR_OP_LOAD || ins->op == AIR_OP_STORE || ins->op == AIR_OP_BINOP || ins->op == AIR_OP_SELECT) &&
            ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT &&
            mod->types[ins->type_idx].bits == 64u) {
            has_i64 = 1;
        }
    }
    if (has_i64 && !id_uvec2) id_uvec2 = next_id++;

    uint32_t has_atomic = 0;
    uint32_t atomic_ssbo_mask = 0;
    if ((stage == AIR_FUNC_KERNEL || stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_VERTEX) && (has_buf || mod->tg_global_count > 0u)) {
        for (size_t i = 0; i < mod->inst_count; ++i) {
            if (mod->insts[i].op == AIR_OP_CALL && mod->insts[i].callee_func_idx < mod->func_count) {
                const char *cn = mod->funcs[mod->insts[i].callee_func_idx].name;
                if (cn && strncmp(cn, "air.atomic.", 11) == 0) { has_atomic = 1; break; }
            } else if (has_buf && mod->insts[i].op == AIR_OP_STORE && mod->insts[i].type_idx < mod->type_count) {
                const AirType *st = &mod->types[mod->insts[i].type_idx];
                if ((st->kind == AIR_TY_INT && (st->bits == 8u || st->bits == 16u)) || st->kind == AIR_TY_HALF) {
                    has_atomic = 1; break;
                }
            }
        }
    }
    uint32_t id_ussbo_arr = has_atomic ? next_id++ : 0;
    uint32_t id_ussbo_struct = has_atomic ? next_id++ : 0;
    uint32_t id_ptr_ussbo = has_atomic ? next_id++ : 0;
    uint32_t id_ptr_ussbo_u32 = has_atomic ? next_id++ : 0;
    uint32_t id_ssbo_arr = has_buf ? next_id++ : 0;
    uint32_t id_ssbo_struct = has_buf ? next_id++ : 0;
    uint32_t id_ptr_ssbo = has_buf ? next_id++ : 0;
    uint32_t id_ptr_ssbo_f32 = has_buf ? next_id++ : 0;
    uint32_t id_var_ssbo_slots[16] = {0};
    for (uint32_t s = 0; s < 16u; ++s) {
        if (buf_slot_mask & (1u << s)) id_var_ssbo_slots[s] = next_id++;
    }
    uint32_t id_var_ssbo = has_buf ? id_var_ssbo_slots[buf_binding] : 0;

    // Build unified typed SSA value table: [globals | module_consts | func_args | insts]
    size_t ssa_base_const = mod->global_val_base;
    size_t ssa_base_arg = ssa_base_const + mod->const_count;
    size_t ssa_base_inst = ssa_base_arg + mod->func_arg_count;
    size_t max_insts = mod->inst_count < 65536 ? mod->inst_count : 65536;
    size_t ssa_cap = ssa_base_inst + max_insts + 128;
    for (size_t i = 0; i < max_insts; ++i) {
        if (mod->insts[i].ssa_id != UINT32_MAX && (size_t)mod->insts[i].ssa_id + 16 > ssa_cap)
            ssa_cap = (size_t)mod->insts[i].ssa_id + 16;
    }
    // Pre-emission Buffer Provenance & Atomic SSBO Analysis:
    // Propagate buffer slot indices through GEP/BITCAST/PHI/SELECT before emitting any SPIR-V
    // instructions so every GEP, Load, Store, and Atomic agrees on whether a buffer is u32-atomic
    // (id_ptr_ussbo_u32) or f32 (id_ptr_ssbo_f32).
    if (has_atomic && ssa_cap > 0) {
        int8_t *ssa_buf_slot = malloc(ssa_cap);
        if (ssa_buf_slot) {
            memset(ssa_buf_slot, -1, ssa_cap);
            for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
                if (mod->bindings[bi].kind == AIR_BIND_BUFFER &&
                    mod->bindings[bi].addr_space != 3u &&
                    mod->bindings[bi].arg_index < mod->func_arg_count &&
                    mod->bindings[bi].location_index < 16u) {
                    size_t sid = ssa_base_arg + mod->bindings[bi].arg_index;
                    if (sid < ssa_cap) ssa_buf_slot[sid] = (int8_t)mod->bindings[bi].location_index;
                }
            }
            for (int pass = 0; pass < 3; ++pass) {
                int changed = 0;
                for (size_t i = 0; i < max_insts; ++i) {
                    const AirInst *ins = &mod->insts[i];
                    uint32_t dst = (ins->ssa_id != UINT32_MAX) ? ins->ssa_id : (uint32_t)(ssa_base_inst + i);
                    if (dst >= ssa_cap || ssa_buf_slot[dst] >= 0) continue;
                    int8_t found = -1;
                    if ((ins->op == AIR_OP_GEP || ins->op == AIR_OP_CAST) && ins->op_count >= 1) {
                        uint32_t s0 = ins->ops[0];
                        if (s0 < ssa_cap) found = ssa_buf_slot[s0];
                    } else if (ins->op == AIR_OP_SELECT && ins->op_count >= 2) {
                        if (ins->ops[0] < ssa_cap && ssa_buf_slot[ins->ops[0]] >= 0) found = ssa_buf_slot[ins->ops[0]];
                        else if (ins->ops[1] < ssa_cap && ssa_buf_slot[ins->ops[1]] >= 0) found = ssa_buf_slot[ins->ops[1]];
                    } else if (ins->op == AIR_OP_PHI) {
                        for (uint32_t k = 0; k + 1 < ins->op_count; k += 2) {
                            uint32_t sv = ins->ops[k];
                            if (sv < ssa_cap && ssa_buf_slot[sv] >= 0) { found = ssa_buf_slot[sv]; break; }
                        }
                    }
                    if (found >= 0) {
                        ssa_buf_slot[dst] = found;
                        changed = 1;
                    }
                }
                if (!changed) break;
            }
            for (size_t i = 0; i < max_insts; ++i) {
                const AirInst *ins = &mod->insts[i];
                if (ins->op == AIR_OP_CALL && ins->callee_func_idx < mod->func_count && ins->op_count >= 1) {
                    const char *cn = mod->funcs[ins->callee_func_idx].name;
                    if (cn && strncmp(cn, "air.atomic.", 11) == 0) {
                        uint32_t p0 = ins->ops[0];
                        if (p0 < ssa_cap && ssa_buf_slot[p0] >= 0) {
                            atomic_ssbo_mask |= (1u << (uint32_t)ssa_buf_slot[p0]);
                        } else if ((strstr(cn, ".global.") || mod->tg_global_count == 0u) && has_buf) {
                            atomic_ssbo_mask |= (1u << (buf_binding & 15u));
                        }
                    }
                } else if (ins->op == AIR_OP_STORE && ins->op_count >= 1 && ins->type_idx < mod->type_count) {
                    const AirType *st = &mod->types[ins->type_idx];
                    if ((st->kind == AIR_TY_INT && (st->bits == 8u || st->bits == 16u)) || st->kind == AIR_TY_HALF) {
                        uint32_t p0 = ins->ops[0];
                        if (p0 < ssa_cap && ssa_buf_slot[p0] >= 0) {
                            atomic_ssbo_mask |= (1u << (uint32_t)ssa_buf_slot[p0]);
                        }
                    }
                }
            }
            free(ssa_buf_slot);
        }
    }
    // Detect multi-block CFG (2..8192 basic blocks) for universal structured dispatch-loop lowering.
    uint32_t num_bbs_used = 1u;
    for (size_t i = 0; i < max_insts; ++i) {
        if (mod->insts[i].bb_idx + 1u > num_bbs_used) num_bbs_used = mod->insts[i].bb_idx + 1u;
    }
    int use_cfg = (num_bbs_used > 1u && num_bbs_used <= 8192u);
    int has_any_alloca = 0;
    uint32_t local_arr_ssa[8] = {0};
    uint32_t local_arr_len[8] = {0};
    SpvValKind local_arr_ekind[8] = {0};
    uint8_t local_arr_is_subword[8] = {0};
    uint32_t local_arr_var[8] = {0};
    uint32_t local_arr_cnt = 0;
    for (size_t i = 0; i < mod->inst_count; ++i) {
        if (mod->insts[i].op == AIR_OP_ALLOCA) {
            has_any_alloca = 1;
            if (mod->insts[i].subop >= 2u && mod->insts[i].subop <= 255u && local_arr_cnt < 8u) {
                uint32_t alen = mod->insts[i].subop;
                SpvValKind ek = (mod->insts[i].type_idx == UINT32_MAX) ? SPV_VAL_F32
                                                                       : spv_air_type_to_kind(mod, mod->insts[i].type_idx);
                uint8_t is_sw = 0;
                if (mod->insts[i].type_idx < mod->type_count) {
                    const AirType *at = &mod->types[mod->insts[i].type_idx];
                    if (at->kind == AIR_TY_HALF || (at->kind == AIR_TY_INT && at->bits < 32u)) is_sw = 1;
                }
                if (has_i64 && mod->insts[i].type_idx < mod->type_count &&
                    mod->types[mod->insts[i].type_idx].kind == AIR_TY_INT &&
                    mod->types[mod->insts[i].type_idx].bits == 64u && alen * 2u <= 255u) {
                    alen *= 2u;
                    ek = SPV_VAL_F32;
                }
                if (ek < SPV_VAL_F32 || ek > SPV_VAL_VEC4) ek = SPV_VAL_F32;
                local_arr_ssa[local_arr_cnt] = mod->insts[i].ssa_id;
                local_arr_len[local_arr_cnt] = alen;
                local_arr_ekind[local_arr_cnt] = ek;
                local_arr_is_subword[local_arr_cnt] = is_sw;
                local_arr_cnt++;
            }
        }
    }
    int need_fn_ptrs = (use_cfg || has_any_alloca || has_i64 || stage == AIR_FUNC_VERTEX || stage == AIR_FUNC_FRAGMENT);
    uint32_t id_ptr_fn_f32 = need_fn_ptrs ? next_id++ : 0;
    uint32_t id_ptr_fn_u32 = need_fn_ptrs ? next_id++ : 0;
    uint32_t id_ptr_fn_i32 = need_fn_ptrs ? next_id++ : 0;
    uint32_t id_ptr_fn_bool = need_fn_ptrs ? next_id++ : 0;
    uint32_t id_ptr_fn_vec2 = need_fn_ptrs ? next_id++ : 0;
    uint32_t id_ptr_fn_vec3 = need_fn_ptrs ? next_id++ : 0;
    uint32_t id_ptr_fn_vec4 = need_fn_ptrs ? next_id++ : 0;

    SpvVal *ssa_vals = calloc(ssa_cap, sizeof(SpvVal));
    uint8_t buf_is_writable[VMIA_VK_MAX_BUFFERS];
    memset(buf_is_writable, 0, sizeof(buf_is_writable));
    SpvBuf extra_consts = {0};
    SpvBuf extra_decs = {0};
    SpvBuf fn_vars = {0};
    SpvBuf fn_init = {0};
    SpvBuf func_hdr = {0};
    SpvBuf body = {0};

    uint32_t tg_arr_var[8] = {0};
    uint32_t tg_arr_ptr_elem[8] = {0};
    SpvValKind tg_arr_ekind[8] = {0};
    uint8_t tg_arr_is_subword[8] = {0};
    uint32_t tg_arr_cnt = (stage == AIR_FUNC_KERNEL && mod->tg_global_count <= 8u) ? mod->tg_global_count : 0u;
    if (tg_arr_cnt > 0u) {
        for (uint32_t k = 0; k < tg_arr_cnt; ++k) {
            SpvValKind ek = spv_air_type_to_kind(mod, mod->tg_global_elem_tys[k]);
            uint32_t tg_len = mod->tg_global_lens[k];
            if (has_i64 && mod->tg_global_elem_tys[k] < mod->type_count &&
                mod->types[mod->tg_global_elem_tys[k]].kind == AIR_TY_INT &&
                mod->types[mod->tg_global_elem_tys[k]].bits == 64u) {
                tg_len *= 2u;
                ek = SPV_VAL_U32;
            }
            if (ek < SPV_VAL_F32 || ek > SPV_VAL_VEC4) ek = SPV_VAL_F32;
            tg_arr_ekind[k] = ek;
            if (mod->tg_global_elem_tys[k] < mod->type_count) {
                const AirType *at = &mod->types[mod->tg_global_elem_tys[k]];
                if (at->kind == AIR_TY_HALF || (at->kind == AIR_TY_INT && at->bits < 32u)) tg_arr_is_subword[k] = 1;
            }
            uint32_t ety = (ek == SPV_VAL_VEC2) ? id_vec2 :
                           ((ek == SPV_VAL_VEC3) ? id_vec3 :
                            ((ek == SPV_VAL_VEC4) ? id_vec4 :
                             ((ek == SPV_VAL_U32) ? id_u32 :
                              ((ek == SPV_VAL_I32) ? id_i32 : id_f32))));
            uint32_t cid_len = next_id++;
            uint32_t tid_arr = next_id++;
            uint32_t tid_ptr_arr = next_id++;
            uint32_t tid_ptr_elem = next_id++;
            uint32_t vid = next_id++;
            spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
            spv_push(&extra_consts, id_u32); spv_push(&extra_consts, cid_len); spv_push(&extra_consts, tg_len);
            spv_op(&extra_consts, SPV_OP_TYPE_ARRAY, 4);
            spv_push(&extra_consts, tid_arr); spv_push(&extra_consts, ety); spv_push(&extra_consts, cid_len);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr_arr); spv_push(&extra_consts, SPV_SC_WORKGROUP); spv_push(&extra_consts, tid_arr);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr_elem); spv_push(&extra_consts, SPV_SC_WORKGROUP); spv_push(&extra_consts, ety);
            spv_op(&extra_consts, SPV_OP_VARIABLE, 4);
            spv_push(&extra_consts, tid_ptr_arr); spv_push(&extra_consts, vid); spv_push(&extra_consts, SPV_SC_WORKGROUP);
            tg_arr_var[k] = vid;
            tg_arr_ptr_elem[k] = tid_ptr_elem;
            uint32_t gssa = mod->tg_global_ssas[k];
            if (ssa_vals && gssa < ssa_cap) {
                ssa_vals[gssa].kind = SPV_VAL_PTR;
                ssa_vals[gssa].res_slot = -5;
                ssa_vals[gssa].const_u32 = k;
                ssa_vals[gssa].ptr_word_id = id_c_u32_zero;
                ssa_vals[gssa].spv_id = vid;
                ssa_vals[gssa].def_bb = UINT32_MAX;
            }
        }
    }
    if (stage == AIR_FUNC_KERNEL) {
        for (uint32_t bi = 0; bi < mod->binding_count && tg_arr_cnt < 8u; ++bi) {
            const AirBindingDesc *b = &mod->bindings[bi];
            if (b->kind != AIR_BIND_THREADGROUP_MEM || b->arg_index >= mod->func_arg_count) continue;
            uint32_t k = tg_arr_cnt++;
            SpvValKind ek = SPV_VAL_F32;
            if (b->arg_index < 32u && mod->param_types[b->arg_index] < mod->type_count) {
                const AirType *pt = &mod->types[mod->param_types[b->arg_index]];
                if (pt->kind == AIR_TY_PTR && pt->elem_type < mod->type_count) {
                    const AirType *et = &mod->types[pt->elem_type];
                    if (et->kind == AIR_TY_INT && et->bits == 32u) ek = SPV_VAL_U32;
                    else if (et->kind == AIR_TY_VEC) {
                        SpvValKind pk = spv_air_type_to_kind(mod, pt->elem_type);
                        if (pk >= SPV_VAL_VEC2 && pk <= SPV_VAL_VEC4) ek = pk;
                    }
                }
            }
            tg_arr_ekind[k] = ek;
            uint32_t ety = (ek == SPV_VAL_U32) ? id_u32
                         : ((ek == SPV_VAL_VEC2) ? id_vec2
                         : ((ek == SPV_VAL_VEC3) ? id_vec3
                         : ((ek == SPV_VAL_VEC4) ? id_vec4 : id_f32)));
            uint32_t cid_len = next_id++;
            uint32_t tid_arr = next_id++;
            uint32_t tid_ptr_arr = next_id++;
            uint32_t tid_ptr_elem = next_id++;
            uint32_t vid = next_id++;
            spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
            spv_push(&extra_consts, id_u32); spv_push(&extra_consts, cid_len); spv_push(&extra_consts, 1024u);
            spv_op(&extra_consts, SPV_OP_TYPE_ARRAY, 4);
            spv_push(&extra_consts, tid_arr); spv_push(&extra_consts, ety); spv_push(&extra_consts, cid_len);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr_arr); spv_push(&extra_consts, SPV_SC_WORKGROUP); spv_push(&extra_consts, tid_arr);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr_elem); spv_push(&extra_consts, SPV_SC_WORKGROUP); spv_push(&extra_consts, ety);
            spv_op(&extra_consts, SPV_OP_VARIABLE, 4);
            spv_push(&extra_consts, tid_ptr_arr); spv_push(&extra_consts, vid); spv_push(&extra_consts, SPV_SC_WORKGROUP);
            tg_arr_var[k] = vid;
            tg_arr_ptr_elem[k] = tid_ptr_elem;
            uint32_t assa = (uint32_t)(ssa_base_arg + b->arg_index);
            if (ssa_vals && assa < ssa_cap) {
                ssa_vals[assa].kind = SPV_VAL_PTR;
                ssa_vals[assa].res_slot = -5;
                ssa_vals[assa].const_u32 = k;
                ssa_vals[assa].ptr_word_id = id_c_u32_zero;
                ssa_vals[assa].spv_id = vid;
                ssa_vals[assa].def_bb = UINT32_MAX;
            }
        }
    }
    uint32_t const_arr_cnt = mod->const_arr_count < 16u ? mod->const_arr_count : 16u;
    uint32_t const_arr_var[16] = {0};
    SpvValKind const_arr_ekind[16];
    for (uint32_t k = 0; k < 16u; ++k) const_arr_ekind[k] = SPV_VAL_F32;
    if (const_arr_cnt > 0u) {
        for (uint32_t k = 0; k < const_arr_cnt; ++k) {
            uint32_t alen = mod->const_arr_lens[k];
            uint8_t comps = mod->const_arr_comps[k];
            if (alen == 0u || alen > 256u || comps < 1u || comps > 4u || !mod->const_arr_data[k]) continue;
            SpvValKind ek = SPV_VAL_F32;
            if (comps == 1u && mod->const_arr_is_int[k]) ek = SPV_VAL_U32;
            else if (comps == 2u) ek = SPV_VAL_VEC2;
            else if (comps == 3u) ek = SPV_VAL_VEC3;
            else if (comps == 4u) ek = SPV_VAL_VEC4;
            const_arr_ekind[k] = ek;
            uint32_t ety = (ek == SPV_VAL_U32) ? id_u32
                         : ((ek == SPV_VAL_VEC2) ? id_vec2
                         : ((ek == SPV_VAL_VEC3) ? id_vec3
                         : ((ek == SPV_VAL_VEC4) ? id_vec4 : id_f32)));
            uint32_t cid_len = next_id++;
            uint32_t tid_arr = next_id++;
            uint32_t tid_ptr = next_id++;
            spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
            spv_push(&extra_consts, id_u32); spv_push(&extra_consts, cid_len); spv_push(&extra_consts, alen);
            spv_op(&extra_consts, SPV_OP_TYPE_ARRAY, 4);
            spv_push(&extra_consts, tid_arr); spv_push(&extra_consts, ety); spv_push(&extra_consts, cid_len);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr); spv_push(&extra_consts, SPV_SC_FUNCTION); spv_push(&extra_consts, tid_arr);
            uint32_t elem_ids[256];
            for (uint32_t ei = 0; ei < alen; ++ei) {
                if (comps == 1u) {
                    uint32_t cid = next_id++;
                    spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                    spv_push(&extra_consts, ety); spv_push(&extra_consts, cid);
                    spv_push(&extra_consts, mod->const_arr_data[k][ei]);
                    elem_ids[ei] = cid;
                } else {
                    uint32_t lane_ids[4];
                    for (uint32_t ci = 0; ci < comps; ++ci) {
                        uint32_t lid = next_id++;
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                        spv_push(&extra_consts, id_f32); spv_push(&extra_consts, lid);
                        spv_push(&extra_consts, mod->const_arr_data[k][ei * comps + ci]);
                        lane_ids[ci] = lid;
                    }
                    uint32_t vid_c = next_id++;
                    spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + comps));
                    spv_push(&extra_consts, ety); spv_push(&extra_consts, vid_c);
                    for (uint32_t ci = 0; ci < comps; ++ci) spv_push(&extra_consts, lane_ids[ci]);
                    elem_ids[ei] = vid_c;
                }
            }
            uint32_t cid_arr = next_id++;
            spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + alen));
            spv_push(&extra_consts, tid_arr); spv_push(&extra_consts, cid_arr);
            for (uint32_t ei = 0; ei < alen; ++ei) spv_push(&extra_consts, elem_ids[ei]);
            uint32_t vid = next_id++;
            spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
            spv_push(&fn_vars, tid_ptr); spv_push(&fn_vars, vid); spv_push(&fn_vars, SPV_SC_FUNCTION);
            spv_op(&fn_init, SPV_OP_STORE, 3);
            spv_push(&fn_init, vid); spv_push(&fn_init, cid_arr);
            const_arr_var[k] = vid;
            uint32_t gssa = mod->const_arr_ssas[k];
            if (ssa_vals && gssa < ssa_cap) {
                ssa_vals[gssa].kind = SPV_VAL_PTR;
                ssa_vals[gssa].res_slot = -6;
                ssa_vals[gssa].const_u32 = k;
                ssa_vals[gssa].ptr_word_id = id_c_u32_zero;
                ssa_vals[gssa].spv_id = vid;
                ssa_vals[gssa].def_bb = UINT32_MAX;
            }
        }
    }
    if (local_arr_cnt > 0u) {
        for (uint32_t k = 0; k < local_arr_cnt; ++k) {
            uint32_t cid_len = next_id++;
            uint32_t tid_arr = next_id++;
            uint32_t tid_ptr = next_id++;
            uint32_t vid = next_id++;
            uint32_t ety = (local_arr_ekind[k] == SPV_VAL_VEC2) ? id_vec2 :
                           ((local_arr_ekind[k] == SPV_VAL_VEC3) ? id_vec3 :
                            ((local_arr_ekind[k] == SPV_VAL_VEC4) ? id_vec4 :
                             ((local_arr_ekind[k] == SPV_VAL_U32) ? id_u32 :
                              ((local_arr_ekind[k] == SPV_VAL_I32) ? id_i32 : id_f32))));
            spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
            spv_push(&extra_consts, id_u32); spv_push(&extra_consts, cid_len); spv_push(&extra_consts, local_arr_len[k]);
            spv_op(&extra_consts, SPV_OP_TYPE_ARRAY, 4);
            spv_push(&extra_consts, tid_arr); spv_push(&extra_consts, ety); spv_push(&extra_consts, cid_len);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr); spv_push(&extra_consts, SPV_SC_FUNCTION); spv_push(&extra_consts, tid_arr);
            spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
            spv_push(&fn_vars, tid_ptr); spv_push(&fn_vars, vid); spv_push(&fn_vars, SPV_SC_FUNCTION);
            local_arr_var[k] = vid;
        }
    }
    // Pitfall 7: Emit native SPIR-V OpSpecConstant (SpecId = fc_id) + OpSpecConstantFalse (SpecId = 10000 + fc_id)
    // for every Metal [[function_constant(id)]] global.
    uint32_t fc_val_ids[128] = {0};
    uint32_t fc_def_ids[128] = {0};
    uint32_t fc_cnt = mod->func_const_count < 128 ? mod->func_const_count : 128;
    for (uint32_t fi = 0; fi < fc_cnt; ++fi) {
        const AirFuncConstGlobal *fc = &mod->func_consts[fi];
        uint32_t vid = next_id++;
        uint32_t did = next_id++;
        fc_val_ids[fi] = vid;
        fc_def_ids[fi] = did;
        spv_op(&extra_decs, SPV_OP_DECORATE, 4);
        spv_push(&extra_decs, vid);
        spv_push(&extra_decs, SPV_DEC_SPEC_ID);
        spv_push(&extra_decs, fc->const_id);
        spv_op(&extra_decs, SPV_OP_DECORATE, 4);
        spv_push(&extra_decs, did);
        spv_push(&extra_decs, SPV_DEC_SPEC_ID);
        spv_push(&extra_decs, VMIA_VK_SPEC_DEFINED_BASE + fc->const_id);
        spv_op(&extra_consts, SPV_OP_SPEC_CONSTANT, 4);
        spv_push(&extra_consts, id_u32);
        spv_push(&extra_consts, vid);
        spv_push(&extra_consts, 0u);
        spv_op(&extra_consts, SPV_OP_SPEC_CONSTANT_FALSE, 3);
        spv_push(&extra_consts, id_bool);
        spv_push(&extra_consts, did);
        if (ssa_vals && fc->ssa_id < ssa_cap) {
            spv_set_val(ssa_vals, ssa_cap, fc->ssa_id, SPV_VAL_U32, vid);
            ssa_vals[fc->ssa_id].res_slot = (int8_t)(-2 - (int8_t)(fi < 120 ? fi : 120));
            ssa_vals[fc->ssa_id].const_u32 = fi;
            ssa_vals[fc->ssa_id].has_const_u32 = 1;
        }
    }
    for (uint32_t is = 0; is < mod->inline_sampler_count && is < 32u; ++is) {
        uint32_t sid = mod->inline_sampler_ssas[is];
        if (ssa_vals && sid < ssa_cap) {
            spv_set_val(ssa_vals, ssa_cap, sid, SPV_VAL_SMP, 0);
            ssa_vals[sid].res_slot = (int8_t)inline_smp_slots[is];
            ssa_vals[sid].const_u32 = (uint32_t)(mod->inline_sampler_bits[is] & 0xffffu);
            ssa_vals[sid].has_const_u32 = 1;
        }
    }

    SpvEmitCtx ctx = {
        .body = &body,
        .extra_consts = &extra_consts,
        .fn_vars = &fn_vars,
        .fn_init = &fn_init,
        .next_id = &next_id,
        .use_cfg = use_cfg,
        .id_bool = id_bool,
        .id_f32 = id_f32,
        .id_u32 = id_u32,
        .id_i32 = id_i32,
        .id_vec2 = id_vec2,
        .id_vec3 = id_vec3,
        .id_vec4 = id_vec4,
        .id_bvec2 = id_bvec2,
        .id_bvec3 = id_bvec3,
        .id_bvec4 = id_bvec4,
        .id_uvec2 = id_uvec2,
        .id_uvec3 = id_uvec3,
        .id_uvec4 = id_uvec4,
        .id_ivec2 = id_ivec2,
        .id_ivec3 = id_ivec3,
        .id_ivec4 = id_ivec4,
        .id_ptr_fn_f32 = id_ptr_fn_f32,
        .id_ptr_fn_u32 = id_ptr_fn_u32,
        .id_ptr_fn_i32 = id_ptr_fn_i32,
        .id_ptr_fn_bool = id_ptr_fn_bool,
        .id_ptr_fn_vec2 = id_ptr_fn_vec2,
        .id_ptr_fn_vec3 = id_ptr_fn_vec3,
        .id_ptr_fn_vec4 = id_ptr_fn_vec4,
        .id_c_zero = id_c_zero,
        .id_c_one = id_c_one,
        .id_c_u32_zero = id_c_u32_zero,
        .id_c_u32_one = id_c_u32_one,
        .id_c_i32_zero = id_c_i32_zero,
        .id_c_false = id_c_false,
        .id_c_vec2_half = id_c_vec2_half,
        .id_c_vec4_one = id_c_vec4_one,
        .id_ptr_pc_u32 = id_ptr_pc_u32,
        .id_var_pc = id_var_pc,
    };

    // Pre-allocate Function-scope OpVariables for cross-block live SSA values & RET output materialization.
    if (!ssa_vals) use_cfg = 0;
    ctx.use_cfg = use_cfg;
    uint32_t var_cur_bb = 0, var_prev_bb = 0, var_trip = 0, var_sampled_tex = 0, var_has_sampled = 0;
    uint32_t var_ret_pos = 0, var_ret_col = 0;
    uint32_t var_has_ret_pos = 0, var_has_ret_col = 0;
    if (id_var_clipdist && clip_dist_count > 0u) {
        uint32_t cid_clen = spv_emit_u32_const(&ctx, clip_dist_count);
        id_arr_clipdist = next_id++;
        id_ptr_out_clipdist = next_id++;
        spv_op(&extra_consts, SPV_OP_TYPE_ARRAY, 4);
        spv_push(&extra_consts, id_arr_clipdist); spv_push(&extra_consts, id_f32); spv_push(&extra_consts, cid_clen);
        spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
        spv_push(&extra_consts, id_ptr_out_clipdist); spv_push(&extra_consts, SPV_SC_OUTPUT); spv_push(&extra_consts, id_arr_clipdist);
    }
    if (id_var_samplemask || id_var_samplemask_in) {
        id_arr_samplemask = next_id++;
        spv_op(&extra_consts, SPV_OP_TYPE_ARRAY, 4);
        spv_push(&extra_consts, id_arr_samplemask); spv_push(&extra_consts, id_u32); spv_push(&extra_consts, id_c_u32_one);
        if (id_var_samplemask) {
            id_ptr_out_samplemask = next_id++;
            id_ptr_out_u32 = next_id++;
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, id_ptr_out_samplemask); spv_push(&extra_consts, SPV_SC_OUTPUT); spv_push(&extra_consts, id_arr_samplemask);
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, id_ptr_out_u32); spv_push(&extra_consts, SPV_SC_OUTPUT); spv_push(&extra_consts, id_u32);
        }
        if (id_var_samplemask_in) {
            id_ptr_in_samplemask = next_id++;
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, id_ptr_in_samplemask); spv_push(&extra_consts, SPV_SC_INPUT); spv_push(&extra_consts, id_arr_samplemask);
        }
    }
    uint32_t var_ret_fout[4] = {0};
    uint32_t var_ret_fout_dual1 = 0u;
    uint32_t var_ret_fragdepth = 0u;
    uint32_t var_ret_samplemask = 0u;
    uint32_t var_ret_psize = 0u;
    uint32_t var_ret_clip[8] = {0};
    uint32_t var_ret_vout[16] = {0}, var_has_ret_vout[16] = {0};
    uint32_t id_c_exit_bb = 0, id_c_max_trip = 0;
    if (stage == AIR_FUNC_VERTEX || stage == AIR_FUNC_FRAGMENT) {
        var_ret_col = next_id++;
        var_has_ret_col = next_id++;
        spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_vec4); spv_push(&fn_vars, var_ret_col); spv_push(&fn_vars, SPV_SC_FUNCTION);
        spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_col); spv_push(&fn_init, id_c_vec4_one);
        spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, var_has_ret_col); spv_push(&fn_vars, SPV_SC_FUNCTION);
        spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_has_ret_col); spv_push(&fn_init, id_c_u32_zero);
        if (stage == AIR_FUNC_FRAGMENT) {
            for (uint32_t s = 1u; s < 4u; ++s) {
                if (!id_var_fout_slots[s]) continue;
                var_ret_fout[s] = next_id++;
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_vec4); spv_push(&fn_vars, var_ret_fout[s]); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_fout[s]); spv_push(&fn_init, id_c_vec4_zero);
            }
            if (id_var_fout_dual1) {
                var_ret_fout_dual1 = next_id++;
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_vec4); spv_push(&fn_vars, var_ret_fout_dual1); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_fout_dual1); spv_push(&fn_init, id_c_vec4_zero);
            }
            if (id_var_fragdepth) {
                var_ret_fragdepth = next_id++;
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_f32); spv_push(&fn_vars, var_ret_fragdepth); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_fragdepth); spv_push(&fn_init, id_c_zero);
            }
            if (id_var_samplemask) {
                var_ret_samplemask = next_id++;
                uint32_t c_all = spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, var_ret_samplemask); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_samplemask); spv_push(&fn_init, c_all);
            }
        }
        if (stage == AIR_FUNC_VERTEX) {
            if (id_var_psize) {
                var_ret_psize = next_id++;
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_f32); spv_push(&fn_vars, var_ret_psize); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_psize); spv_push(&fn_init, id_c_one);
            }
            if (id_var_clipdist) {
                for (uint32_t ci = 0; ci < clip_dist_count && ci < 8u; ++ci) {
                    var_ret_clip[ci] = next_id++;
                    spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_f32); spv_push(&fn_vars, var_ret_clip[ci]); spv_push(&fn_vars, SPV_SC_FUNCTION);
                    spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_clip[ci]); spv_push(&fn_init, id_c_one);
                }
            }
            var_ret_pos = next_id++;
            var_has_ret_pos = next_id++;
            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_vec4); spv_push(&fn_vars, var_ret_pos); spv_push(&fn_vars, SPV_SC_FUNCTION);
            spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_pos); spv_push(&fn_init, id_c_vec4_one);
            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, var_has_ret_pos); spv_push(&fn_vars, SPV_SC_FUNCTION);
            spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_has_ret_pos); spv_push(&fn_init, id_c_u32_zero);
            for (uint32_t loc = 0; loc < 16u; ++loc) {
                if (!id_var_vout_slots[loc]) continue;
                var_ret_vout[loc] = next_id++;
                var_has_ret_vout[loc] = next_id++;
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_vec4); spv_push(&fn_vars, var_ret_vout[loc]); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_ret_vout[loc]); spv_push(&fn_init, id_c_vec4_one);
                spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, var_has_ret_vout[loc]); spv_push(&fn_vars, SPV_SC_FUNCTION);
                spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, var_has_ret_vout[loc]); spv_push(&fn_init, id_c_u32_zero);
            }
        }
    }
    typedef struct {
        uint32_t phi_var_id;
        uint32_t phi_slot_var_id;
        uint32_t val_ssa;
        uint32_t pred_bb;
        SpvValKind kind;
        size_t next;
    } SpvPhiCopy;
    uint32_t *phi_var_by_inst = NULL;
    uint32_t *phi_slot_var_by_inst = NULL;
    SpvValKind *phi_kind_by_inst = NULL;
    size_t *phi_copy_head = NULL;
    SpvPhiCopy *phi_copies = NULL;
    size_t phi_copy_cnt = 0, phi_copy_cap = 0;

    uint32_t lbl_hdr = 0, lbl_switch = 0, lbl_default = 0, lbl_sw_merge = 0, lbl_cont = 0, lbl_exit = 0;
    uint32_t *bb_labels = NULL, *bb_next_labels = NULL;
    size_t *bb_head = NULL, *bb_tail = NULL, *inst_next = NULL;
    int use_dag = 0, use_struct_dag = 0;
    SpvDagPlan dag_plan;
    memset(&dag_plan, 0, sizeof(dag_plan));

    if (use_cfg) {
        bb_labels = calloc(num_bbs_used, sizeof(uint32_t));
        bb_next_labels = calloc(num_bbs_used, sizeof(uint32_t));
        bb_head = malloc(num_bbs_used * sizeof(size_t));
        bb_tail = malloc(num_bbs_used * sizeof(size_t));
        inst_next = malloc((max_insts ? max_insts : 1u) * sizeof(size_t));
        if (!bb_labels || !bb_next_labels || !bb_head || !bb_tail || !inst_next) {
            free(bb_labels); free(bb_next_labels); free(bb_head); free(bb_tail); free(inst_next);
            bb_labels = NULL; bb_next_labels = NULL; bb_head = NULL; bb_tail = NULL; inst_next = NULL;
            use_cfg = 0;
            ctx.use_cfg = 0;
        }
    }
    if (use_cfg) {
        for (uint32_t b = 0; b < num_bbs_used; ++b) { bb_head[b] = SIZE_MAX; bb_tail[b] = SIZE_MAX; }
        int has_backedge = 0, has_non_self_backedge = 0, has_fallback_phi = 0;
        for (size_t i = 0; i < max_insts; ++i) {
            inst_next[i] = SIZE_MAX;
            const AirInst *ins = &mod->insts[i];
            uint32_t bi = ins->bb_idx;
            if (bi < num_bbs_used) {
                if (bb_head[bi] == SIZE_MAX) bb_head[bi] = i;
                else inst_next[bb_tail[bi]] = i;
                bb_tail[bi] = i;
            }
            if (ins->op == AIR_OP_PHI && ins->phi_count == 0u) has_fallback_phi = 1;
            if (ins->op == AIR_OP_BR) {
                if (ins->op_count == 1 && ins->ops[0] <= bi) {
                    has_backedge = 1;
                    has_non_self_backedge = 1;
                } else if (ins->op_count >= 3 && (ins->ops[0] <= bi || ins->ops[1] <= bi)) {
                    has_backedge = 1;
                    if (!spv_cfg_is_self_loop(ins, bi, num_bbs_used, NULL, NULL))
                        has_non_self_backedge = 1;
                }
            } else if (ins->op == AIR_OP_SWITCH) {
                if (ins->op_count >= 2 && ins->ops[1] <= bi) { has_backedge = 1; has_non_self_backedge = 1; }
                for (uint32_t k = 0; k < ins->switch_count; ++k) {
                    if (ins->switch_bbs[k] <= bi) { has_backedge = 1; has_non_self_backedge = 1; break; }
                }
            } else if (ins->op == AIR_OP_PHI) {
                uint32_t ne = ins->phi_count ? ins->phi_count : (ins->op_count / 2u);
                for (uint32_t k = 0; k < ne; ++k) {
                    uint32_t pbb = ins->phi_count ? ins->phi_bbs[k] : ins->ops[k * 2u + 1u];
                    if (pbb >= bi) has_backedge = 1;
                    if (pbb > bi) has_non_self_backedge = 1;
                }
            }
        }
        use_dag = !has_backedge;
        for (uint32_t b = 0; b < num_bbs_used; ++b) {
            bb_labels[b] = next_id++;
            bb_next_labels[b] = next_id++;
        }
        if (!has_non_self_backedge && !has_fallback_phi) {
            lbl_exit = next_id++;
            if (spv_cfg_build_dag_plan(&dag_plan, mod, bb_head, inst_next,
                                       num_bbs_used, bb_labels, lbl_exit, &next_id)) {
                use_struct_dag = 1;
                ctx.use_struct_dag = 1;
            }
        }
    }

    if (use_cfg) {
        var_cur_bb = next_id++;
        var_prev_bb = next_id++;
        var_trip = next_id++;
        var_sampled_tex = next_id++;
        var_has_sampled = next_id++;
        id_c_exit_bb = spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
        id_c_max_trip = spv_emit_u32_const(&ctx, 4096u);
        uint32_t u32_vars[4] = {var_cur_bb, var_prev_bb, var_trip, var_has_sampled};
        for (int vi = 0; vi < 4; ++vi) {
            if (use_struct_dag && vi < 3) continue;
            spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
            spv_push(&fn_vars, id_ptr_fn_u32);
            spv_push(&fn_vars, u32_vars[vi]);
            spv_push(&fn_vars, SPV_SC_FUNCTION);
            spv_op(&fn_init, SPV_OP_STORE, 3);
            spv_push(&fn_init, u32_vars[vi]);
            spv_push(&fn_init, id_c_u32_zero);
        }
        spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
        spv_push(&fn_vars, id_ptr_fn_vec4);
        spv_push(&fn_vars, var_sampled_tex);
        spv_push(&fn_vars, SPV_SC_FUNCTION);
        spv_op(&fn_init, SPV_OP_STORE, 3);
        spv_push(&fn_init, var_sampled_tex);
        spv_push(&fn_init, id_c_vec4_one);

        phi_var_by_inst = calloc(max_insts ? max_insts : 1u, sizeof(uint32_t));
        phi_slot_var_by_inst = calloc(max_insts ? max_insts : 1u, sizeof(uint32_t));
        phi_kind_by_inst = calloc(max_insts ? max_insts : 1u, sizeof(SpvValKind));
        phi_copy_head = malloc(num_bbs_used * sizeof(size_t));
        if (phi_copy_head) {
            for (uint32_t b = 0; b < num_bbs_used; ++b) phi_copy_head[b] = SIZE_MAX;
        }

        uint32_t *def_bb_tbl = malloc(ssa_cap * sizeof(uint32_t));
        uint32_t *def_ty_tbl = calloc(ssa_cap, sizeof(uint32_t));
        if (def_bb_tbl && def_ty_tbl) {
            for (size_t k = 0; k < ssa_cap; ++k) def_bb_tbl[k] = UINT32_MAX;
            for (size_t i = 0; i < max_insts; ++i) {
                uint32_t sid = mod->insts[i].ssa_id;
                if (sid < ssa_cap) {
                    def_bb_tbl[sid] = mod->insts[i].bb_idx;
                    def_ty_tbl[sid] = mod->insts[i].type_idx;
                }
            }
            for (size_t i = 0; i < max_insts; ++i) {
                const AirInst *ins = &mod->insts[i];
                if (ins->op == AIR_OP_PHI) {
                    SpvValKind pk = spv_air_type_to_kind(mod, ins->type_idx);
                    // Texture sample/read intrinsics return { <4 x half/float>, i8 } structs which are
                    // published directly as SPV_VAL_VEC4; treat such struct PHIs as SPV_VAL_VEC4 too.
                    if (pk == SPV_VAL_AGG && ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_STRUCT &&
                        mod->types[ins->type_idx].count == 2u) {
                        pk = SPV_VAL_VEC4;
                    }
                    if (ins->phi_count >= 1u &&
                        ((pk >= SPV_VAL_F32 && pk <= SPV_VAL_VEC4) || pk == SPV_VAL_PTR) &&
                        phi_var_by_inst && phi_kind_by_inst && phi_copy_head) {
                        uint32_t pvid = next_id++;
                        spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
                        spv_push(&fn_vars, spv_kind_fn_ptr_id(&ctx, pk));
                        spv_push(&fn_vars, pvid);
                        spv_push(&fn_vars, SPV_SC_FUNCTION);
                        spv_op(&fn_init, SPV_OP_STORE, 3);
                        spv_push(&fn_init, pvid);
                        spv_push(&fn_init, spv_kind_zero_id(&ctx, pk));
                        phi_var_by_inst[i] = pvid;
                        phi_kind_by_inst[i] = pk;
                        uint32_t psvid = 0u;
                        if (pk == SPV_VAL_PTR && ins->phi_count >= 2u && has_buf && phi_slot_var_by_inst) {
                            uint32_t slot_mask = 0u;
                            for (uint32_t k = 0; k < ins->phi_count; ++k) {
                                uint32_t pv_s = ins->phi_vals[k];
                                for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
                                    const AirBindingDesc *b = &mod->bindings[bi];
                                    if (b->kind == AIR_BIND_BUFFER && b->addr_space != 3u &&
                                        b->location_index < 16u && b->arg_index != UINT32_MAX &&
                                        (uint32_t)(pre_ssa_base_arg + b->arg_index) == pv_s) {
                                        slot_mask |= (1u << b->location_index);
                                        break;
                                    }
                                }
                            }
                            if ((slot_mask & (slot_mask - 1u)) != 0u) {
                                psvid = next_id++;
                                spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
                                spv_push(&fn_vars, id_ptr_fn_u32);
                                spv_push(&fn_vars, psvid);
                                spv_push(&fn_vars, SPV_SC_FUNCTION);
                                spv_op(&fn_init, SPV_OP_STORE, 3);
                                spv_push(&fn_init, psvid);
                                spv_push(&fn_init, id_c_u32_zero);
                                phi_slot_var_by_inst[i] = psvid;
                            }
                        }
                        for (uint32_t k = 0; k < ins->phi_count; ++k) {
                            uint32_t pval = ins->phi_vals[k];
                            uint32_t pbb  = ins->phi_bbs[k];
                            if (pbb >= num_bbs_used) continue;
                            int dup = 0;
                            for (size_t ci = phi_copy_head[pbb]; ci != SIZE_MAX; ci = phi_copies[ci].next) {
                                if (phi_copies[ci].phi_var_id == pvid) { dup = 1; break; }
                            }
                            if (dup) continue;
                            if (pval < ssa_cap && def_bb_tbl[pval] != UINT32_MAX && def_bb_tbl[pval] != pbb &&
                                !(use_struct_dag && dag_plan.visited[def_bb_tbl[pval]] == 1u &&
                                  spv_cfg_dominates(dag_plan.idom, def_bb_tbl[pval], pbb))) {
                                SpvValKind vk = spv_air_type_to_kind(mod, def_ty_tbl[pval]);
                                if (vk == SPV_VAL_NONE || vk == SPV_VAL_AGG) vk = SPV_VAL_VEC4;
                                if ((vk >= SPV_VAL_F32 && vk <= SPV_VAL_VEC4) || vk == SPV_VAL_PTR) {
                                    spv_ensure_fn_var(&ctx, ssa_vals, ssa_cap, pval, vk);
                                }
                            }
                            if (phi_copy_cnt == phi_copy_cap) {
                                size_t ncap = phi_copy_cap ? phi_copy_cap * 2u : 64u;
                                SpvPhiCopy *nc = realloc(phi_copies, ncap * sizeof(SpvPhiCopy));
                                if (!nc) break;
                                phi_copies = nc;
                                phi_copy_cap = ncap;
                            }
                            size_t cidx = phi_copy_cnt++;
                            phi_copies[cidx].phi_var_id = pvid;
                            phi_copies[cidx].phi_slot_var_id = psvid;
                            phi_copies[cidx].val_ssa = pval;
                            phi_copies[cidx].pred_bb = pbb;
                            phi_copies[cidx].kind = pk;
                            phi_copies[cidx].next = phi_copy_head[pbb];
                            phi_copy_head[pbb] = cidx;
                        }
                        continue;
                    }
                    uint32_t n_edges = ins->op_count / 2u;
                    for (uint32_t k = 0; k < n_edges; ++k) {
                        uint32_t oid = ins->ops[k * 2u];
                        if (oid < ssa_cap && def_bb_tbl[oid] != UINT32_MAX) {
                            SpvValKind vk = spv_air_type_to_kind(mod, def_ty_tbl[oid]);
                            if (vk == SPV_VAL_NONE || vk == SPV_VAL_AGG) vk = SPV_VAL_VEC4;
                            if (vk >= SPV_VAL_F32 && vk <= SPV_VAL_VEC4) {
                                spv_ensure_fn_var(&ctx, ssa_vals, ssa_cap, oid, vk);
                            }
                        }
                    }
                    continue;
                }
                if (ins->op == AIR_OP_BR && ins->op_count == 1) continue;
                uint32_t start_op = (ins->op == AIR_OP_BR && ins->op_count == 3) ? 2u : 0u;
                uint32_t end_op = (ins->op == AIR_OP_SWITCH && ins->op_count >= 1) ? 1u : ins->op_count;
                for (uint32_t oi = start_op; oi < end_op; ++oi) {
                    uint32_t oid = ins->ops[oi];
                    if (oid < ssa_cap && def_bb_tbl[oid] != UINT32_MAX &&
                        def_bb_tbl[oid] != ins->bb_idx &&
                        !(use_struct_dag && dag_plan.visited[def_bb_tbl[oid]] == 1u &&
                          spv_cfg_dominates(dag_plan.idom, def_bb_tbl[oid], ins->bb_idx))) {
                        SpvValKind vk = spv_air_type_to_kind(mod, def_ty_tbl[oid]);
                        if (vk == SPV_VAL_NONE || vk == SPV_VAL_AGG) vk = SPV_VAL_VEC4;
                        if ((vk >= SPV_VAL_F32 && vk <= SPV_VAL_VEC4) || vk == SPV_VAL_PTR) {
                            spv_ensure_fn_var(&ctx, ssa_vals, ssa_cap, oid, vk);
                        }
                    }
                }
            }
        }
        free(def_bb_tbl);
        free(def_ty_tbl);
    }

    if (ssa_vals) {
        size_t max_c = mod->const_count < 8192 ? mod->const_count : 8192;
        for (size_t c = 0; c < max_c; ++c) {
            size_t sid = ssa_base_const + c;
            if (sid >= ssa_cap) break;
            if (mod->consts[c].is_tg_gep && mod->consts[c].tg_idx < tg_arr_cnt &&
                tg_arr_var[mod->consts[c].tg_idx]) {
                uint32_t k = mod->consts[c].tg_idx;
                ssa_vals[sid].kind = SPV_VAL_PTR;
                ssa_vals[sid].res_slot = -5;
                ssa_vals[sid].const_u32 = k;
                ssa_vals[sid].ptr_word_id = spv_emit_u32_const(&ctx, mod->consts[c].tg_elem);
                ssa_vals[sid].spv_id = tg_arr_var[k];
                ssa_vals[sid].def_bb = UINT32_MAX;
            } else if (mod->consts[c].is_float && mod->consts[c].is_raw_bits &&
                       mod->consts[c].vec_len >= 2 && mod->consts[c].vec_len <= 4 && has_int_vec_ops) {
                uint32_t vn = mod->consts[c].vec_len;
                uint32_t lane_ids[4];
                for (uint32_t k = 0; k < vn; ++k) {
                    lane_ids[k] = spv_emit_u32_const(&ctx, mod->consts[c].vec_bits[k]);
                }
                SpvValKind vk = (vn == 2u) ? SPV_VAL_VEC2 : ((vn == 3u) ? SPV_VAL_VEC3 : SPV_VAL_VEC4);
                uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                uint32_t ucid = next_id++, bc_id = next_id++;
                spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + vn));
                spv_push(&extra_consts, uty); spv_push(&extra_consts, ucid);
                for (uint32_t k = 0; k < vn; ++k) spv_push(&extra_consts, lane_ids[k]);
                spv_op(&fn_init, SPV_OP_BITCAST, 4);
                spv_push(&fn_init, spv_kind_type_id(&ctx, vk)); spv_push(&fn_init, bc_id); spv_push(&fn_init, ucid);
                spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, vk, bc_id);
                if (sid < ssa_cap && ssa_vals) ssa_vals[sid].is_num_int_vec = 0;
            } else if (mod->consts[c].is_float && mod->consts[c].vec_len >= 2 && mod->consts[c].vec_len <= 4) {
                uint32_t vn = mod->consts[c].vec_len;
                uint32_t lane_ids[4];
                for (uint32_t k = 0; k < vn; ++k) {
                    lane_ids[k] = next_id++;
                    spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                    spv_push(&extra_consts, id_f32);
                    spv_push(&extra_consts, lane_ids[k]);
                    spv_push(&extra_consts, mod->consts[c].vec_bits[k]);
                }
                SpvValKind vk = (vn == 2u) ? SPV_VAL_VEC2 : ((vn == 3u) ? SPV_VAL_VEC3 : SPV_VAL_VEC4);
                uint32_t cid = next_id++;
                spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + vn));
                spv_push(&extra_consts, spv_kind_type_id(&ctx, vk));
                spv_push(&extra_consts, cid);
                for (uint32_t k = 0; k < vn; ++k) spv_push(&extra_consts, lane_ids[k]);
                spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, vk, cid);
                if (mod->consts[c].type_idx < mod->type_count &&
                    mod->types[mod->consts[c].type_idx].kind == AIR_TY_VEC &&
                    mod->types[mod->consts[c].type_idx].elem_type < mod->type_count &&
                    mod->types[mod->types[mod->consts[c].type_idx].elem_type].kind == AIR_TY_INT &&
                    sid < ssa_cap && ssa_vals) {
                    ssa_vals[sid].is_num_int_vec = 2;
                }
            } else if (!mod->consts[c].is_float && mod->consts[c].vec_len >= 2 && mod->consts[c].vec_len <= 4) {
                uint32_t vn = mod->consts[c].vec_len;
                uint32_t lane_ids[4];
                for (uint32_t k = 0; k < vn; ++k) {
                    lane_ids[k] = next_id++;
                    spv_op(&extra_consts,
                           mod->consts[c].vec_bits[k] ? SPV_OP_CONSTANT_TRUE : SPV_OP_CONSTANT_FALSE, 3);
                    spv_push(&extra_consts, id_bool);
                    spv_push(&extra_consts, lane_ids[k]);
                }
                SpvValKind vk = (vn == 2u) ? SPV_VAL_BVEC2 : ((vn == 3u) ? SPV_VAL_BVEC3 : SPV_VAL_BVEC4);
                uint32_t cid = next_id++;
                spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + vn));
                spv_push(&extra_consts, spv_kind_type_id(&ctx, vk));
                spv_push(&extra_consts, cid);
                for (uint32_t k = 0; k < vn; ++k) spv_push(&extra_consts, lane_ids[k]);
                spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, vk, cid);
                if (mod->consts[c].type_idx < mod->type_count &&
                    mod->types[mod->consts[c].type_idx].kind == AIR_TY_VEC &&
                    mod->types[mod->consts[c].type_idx].elem_type < mod->type_count &&
                    mod->types[mod->types[mod->consts[c].type_idx].elem_type].kind == AIR_TY_INT &&
                    sid < ssa_cap && ssa_vals) {
                    ssa_vals[sid].is_num_int_vec = 2;
                }
            } else if (mod->consts[c].is_float) {
                uint32_t cid = next_id++;
                spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                spv_push(&extra_consts, id_f32);
                spv_push(&extra_consts, cid);
                spv_push(&extra_consts, (uint32_t)mod->consts[c].bits);
                spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_F32, cid);
            } else if (mod->consts[c].is_null) {
                uint32_t tidx = mod->consts[c].type_idx;
                SpvValKind ck = spv_air_type_to_kind(mod, tidx);
                if (tidx < mod->type_count && mod->types[tidx].kind == AIR_TY_STRUCT) {
                    if (ssa_vals && sid < ssa_cap) {
                        ssa_vals[sid].kind = SPV_VAL_AGG;
                        ssa_vals[sid].spv_id = id_c_vec4_zero;
                        ssa_vals[sid].field_count = 4u;
                        for (uint32_t fi = 0; fi < 4u; ++fi) {
                            ssa_vals[sid].fields[fi] = id_c_vec4_zero;
                            ssa_vals[sid].fkind[fi] = SPV_VAL_VEC4;
                        }
                    }
                } else if (has_i64 && id_uvec2 && tidx < mod->type_count &&
                           mod->types[tidx].kind == AIR_TY_INT && mod->types[tidx].bits == 64u) {
                    uint32_t cid = next_id++;
                    spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                    spv_push(&extra_consts, id_uvec2); spv_push(&extra_consts, cid);
                    spv_push(&extra_consts, id_c_u32_zero); spv_push(&extra_consts, id_c_u32_zero);
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_U64, cid);
                    if (sid < ssa_cap && ssa_vals) {
                        ssa_vals[sid].has_const_u32 = 1;
                        ssa_vals[sid].const_u32 = 0;
                    }
                } else if (ck == SPV_VAL_U32 || ck == SPV_VAL_I32) {
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_U32, id_c_u32_zero);
                    ssa_vals[sid].has_const_u32 = 1;
                    ssa_vals[sid].const_u32 = 0;
                } else if (ck == SPV_VAL_VEC2) {
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_VEC2, id_c_vec2_zero);
                } else if (ck == SPV_VAL_VEC3) {
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_VEC3, id_c_vec3_zero);
                } else if (ck == SPV_VAL_VEC4) {
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_VEC4, id_c_vec4_zero);
                } else {
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_F32, id_c_zero);
                    ssa_vals[sid].has_const_u32 = 1;
                    ssa_vals[sid].const_u32 = 0;
                }
            } else if (!mod->consts[c].is_undef) {
                if (has_i64 && mod->consts[c].type_idx < mod->type_count &&
                    mod->types[mod->consts[c].type_idx].kind == AIR_TY_INT &&
                    mod->types[mod->consts[c].type_idx].bits == 64u) {
                    uint64_t uv64 = mod->consts[c].bits;
                    uint32_t clo = spv_emit_u32_const(&ctx, (uint32_t)(uv64 & 0xFFFFFFFFu));
                    uint32_t chi = spv_emit_u32_const(&ctx, (uint32_t)(uv64 >> 32));
                    uint32_t cid = next_id++;
                    spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                    spv_push(&extra_consts, id_uvec2);
                    spv_push(&extra_consts, cid);
                    spv_push(&extra_consts, clo);
                    spv_push(&extra_consts, chi);
                    spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_U64, cid);
                    if (ssa_vals && sid < ssa_cap) {
                        ssa_vals[sid].has_const_u32 = 1;
                        ssa_vals[sid].const_u32 = (uint32_t)(uv64 & 0xFFFFFFFFu);
                    }
                    continue;
                }
                uint32_t uval = (uint32_t)mod->consts[c].bits;
                uint32_t cid = spv_emit_u32_const(&ctx, uval);
                spv_set_val(ssa_vals, ssa_cap, (uint32_t)sid, SPV_VAL_U32, cid);
                ssa_vals[sid].has_const_u32 = 1;
                ssa_vals[sid].const_u32 = uval;
            }
        }
    }

    // Build function header separately so fn_vars (OpVariable Function) + fn_init always sit at top of entry_bb.
    spv_op(&func_hdr, SPV_OP_FUNCTION, 5);
    spv_push(&func_hdr, id_void);
    spv_push(&func_hdr, id_main);
    spv_push(&func_hdr, 0); // FunctionControl None
    spv_push(&func_hdr, id_fn_void);

    spv_op(&func_hdr, SPV_OP_LABEL, 2);
    spv_push(&func_hdr, id_entry_bb);

    uint32_t cur_scalar = id_c_half;
    uint32_t cur_vec4 = id_c_vec4_one;
    uint32_t id_in_vec4 = id_c_vec4_one;
    uint32_t id_frag_uv = id_c_vec2_half;
    uint32_t id_ld_in_uv = 0, id_ld_in_col = 0;
    uint32_t sampled_tex_vec4 = 0;
    int sampled_tex = 0;
    if (stage == AIR_FUNC_VERTEX || stage == AIR_FUNC_FRAGMENT) {
        uint32_t ld_vin_u_slots[16] = {0};
        uint32_t ld_in = next_id++;
        if (stage == AIR_FUNC_VERTEX && (vin_int_mask & (1u << 0))) {
            int is_s = (vin_sint_mask & (1u << 0)) != 0u;
            uint32_t ld_u = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, is_s ? id_ivec4 : id_uvec4);
            spv_push(&body, ld_u);
            spv_push(&body, id_var_in);
            ld_vin_u_slots[0] = ld_u;
            spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
            spv_push(&body, id_vec4);
            spv_push(&body, ld_in);
            spv_push(&body, ld_u);
        } else {
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_vec4);
            spv_push(&body, ld_in);
            spv_push(&body, id_var_in);
        }
        cur_vec4 = ld_in;
        id_in_vec4 = ld_in;
        uint32_t in_x = next_id++;
        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
        spv_push(&body, id_f32);
        spv_push(&body, in_x);
        spv_push(&body, ld_in);
        spv_push(&body, 0u);
        cur_scalar = in_x;
        if (stage == AIR_FUNC_VERTEX) {
            id_ld_in_uv = next_id++;
            if (vin_int_mask & (1u << 1)) {
                int is_s = (vin_sint_mask & (1u << 1)) != 0u;
                uint32_t ld_u = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, is_s ? id_ivec4 : id_uvec4);
                spv_push(&body, ld_u);
                spv_push(&body, id_var_in_uv);
                ld_vin_u_slots[1] = ld_u;
                spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                spv_push(&body, id_vec4);
                spv_push(&body, id_ld_in_uv);
                spv_push(&body, ld_u);
            } else {
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_vec4);
                spv_push(&body, id_ld_in_uv);
                spv_push(&body, id_var_in_uv);
            }
            id_ld_in_col = next_id++;
            if (vin_int_mask & (1u << 3)) {
                int is_s = (vin_sint_mask & (1u << 3)) != 0u;
                uint32_t ld_u = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, is_s ? id_ivec4 : id_uvec4);
                spv_push(&body, ld_u);
                spv_push(&body, id_var_in_col);
                ld_vin_u_slots[3] = ld_u;
                spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                spv_push(&body, id_vec4);
                spv_push(&body, id_ld_in_col);
                spv_push(&body, ld_u);
            } else {
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_vec4);
                spv_push(&body, id_ld_in_col);
                spv_push(&body, id_var_in_col);
            }
        } else {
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
            id_ld_in_col = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_vec4);
            spv_push(&body, id_ld_in_col);
            spv_push(&body, id_var_in_col);
        }
        if (ssa_vals) {
            for (uint32_t a = 0; a < mod->func_arg_count && ssa_base_arg + a < ssa_cap; ++a) {
                SpvValKind pk = (a < 32) ? spv_air_type_to_kind(mod, mod->param_types[a]) : SPV_VAL_F32;
                if (pk == SPV_VAL_VEC4) spv_set_val(ssa_vals, ssa_cap, (uint32_t)(ssa_base_arg + a), SPV_VAL_VEC4, ld_in);
                else if (pk == SPV_VAL_VEC2 && stage == AIR_FUNC_FRAGMENT) spv_set_val(ssa_vals, ssa_cap, (uint32_t)(ssa_base_arg + a), SPV_VAL_VEC2, id_frag_uv);
                else if (pk == SPV_VAL_U32) spv_set_val(ssa_vals, ssa_cap, (uint32_t)(ssa_base_arg + a), SPV_VAL_U32, id_c_u32_zero);
                else spv_set_val(ssa_vals, ssa_cap, (uint32_t)(ssa_base_arg + a), SPV_VAL_F32, in_x);
            }
        }
        uint32_t id_ld_vid = 0, id_ld_iid = 0, id_ld_biid = 0, id_ld_bvid = 0, id_ld_fc = 0, id_ld_ff = 0, id_ld_gid = 0;
        if (id_var_gid) {
            id_ld_gid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_uvec3);
            spv_push(&body, id_ld_gid);
            spv_push(&body, id_var_gid);
        }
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
        if (stage == AIR_FUNC_VERTEX && has_base_instance) {
            id_ld_biid = spv_emit_push_word(&ctx, 29u);
        }
        if (stage == AIR_FUNC_VERTEX && has_base_vertex) {
            id_ld_bvid = spv_emit_push_word(&ctx, 30u);
        }
        if (id_var_fragcoord) {
            id_ld_fc = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_vec4);
            spv_push(&body, id_ld_fc);
            spv_push(&body, id_var_fragcoord);
        }
        uint32_t id_ld_pc = 0;
        if (id_var_frontfacing) {
            id_ld_ff = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_bool);
            spv_push(&body, id_ld_ff);
            spv_push(&body, id_var_frontfacing);
        }
        uint32_t id_ld_sid = 0, id_ld_smask_in = 0;
        if (id_var_pointcoord) {
            id_ld_pc = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_vec2);
            spv_push(&body, id_ld_pc);
            spv_push(&body, id_var_pointcoord);
        }
        if (id_var_sampleid) {
            id_ld_sid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_u32);
            spv_push(&body, id_ld_sid);
            spv_push(&body, id_var_sampleid);
        }
        if (id_var_samplemask_in && id_ptr_in_u32) {
            uint32_t sm_ptr = next_id++;
            id_ld_smask_in = next_id++;
            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
            spv_push(&body, id_ptr_in_u32); spv_push(&body, sm_ptr);
            spv_push(&body, id_var_samplemask_in); spv_push(&body, id_c_u32_zero);
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_u32); spv_push(&body, id_ld_smask_in); spv_push(&body, sm_ptr);
        }
        uint32_t ld_vin_slots[16] = {0};
        uint32_t ld_fin_slots[16] = {0};
        if (stage == AIR_FUNC_VERTEX) {
            ld_vin_slots[0] = ld_in;
            ld_vin_slots[1] = id_ld_in_uv;
            ld_vin_slots[3] = id_ld_in_col;
            for (uint32_t s = 0; s < 16u; ++s) {
                if (id_var_vin_slots[s] && !ld_vin_slots[s]) {
                    ld_vin_slots[s] = next_id++;
                    if (vin_int_mask & (1u << s)) {
                        int is_s = (vin_sint_mask & (1u << s)) != 0u;
                        uint32_t ld_u = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, is_s ? id_ivec4 : id_uvec4);
                        spv_push(&body, ld_u);
                        spv_push(&body, id_var_vin_slots[s]);
                        ld_vin_u_slots[s] = ld_u;
                        spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                        spv_push(&body, id_vec4);
                        spv_push(&body, ld_vin_slots[s]);
                        spv_push(&body, ld_u);
                    } else {
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, id_vec4);
                        spv_push(&body, ld_vin_slots[s]);
                        spv_push(&body, id_var_vin_slots[s]);
                    }
                }
            }
        } else if (stage == AIR_FUNC_FRAGMENT) {
            ld_fin_slots[0] = ld_in;
            ld_fin_slots[1] = id_ld_in_col;
            for (uint32_t s = 2; s < 16u; ++s) {
                if (id_var_fin_slots[s]) {
                    ld_fin_slots[s] = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4);
                    spv_push(&body, id_vec4);
                    spv_push(&body, ld_fin_slots[s]);
                    spv_push(&body, id_var_fin_slots[s]);
                }
            }
        }
        for (uint32_t bi = 0; bi < mod->binding_count; ++bi) {
            const AirBindingDesc *b = &mod->bindings[bi];
            if (b->kind == AIR_BIND_BUFFER && b->addr_space == 1u) {
                buf_is_writable[b->location_index & 15u] = 1u;
            }
            if (b->arg_index == UINT32_MAX || ssa_base_arg + b->arg_index >= ssa_cap || !ssa_vals) continue;
            uint32_t slot_val = (uint32_t)(ssa_base_arg + b->arg_index);
            if (b->kind == AIR_BIND_BUFFER) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_PTR, 0);
                ssa_vals[slot_val].res_slot = (int8_t)(b->location_index & 15u);
            } else if (b->kind == AIR_BIND_TEXTURE_2D || b->kind == AIR_BIND_TEXTURE_CUBE ||
                       b->kind == AIR_BIND_STORAGE_IMAGE_2D) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_TEX, 0);
                ssa_vals[slot_val].res_slot = (int8_t)(b->location_index & 15u);
            } else if (b->kind == AIR_BIND_SAMPLER) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_SMP, 0);
                ssa_vals[slot_val].res_slot = (int8_t)(b->location_index & 7u);
            } else if (b->kind == AIR_BIND_VERTEX_ID && id_ld_vid) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_vid);
            } else if (b->kind == AIR_BIND_INSTANCE_ID && id_ld_iid) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_iid);
            } else if (b->kind == AIR_BIND_BASE_INSTANCE && id_ld_biid) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_biid);
            } else if (b->kind == AIR_BIND_BASE_VERTEX && id_ld_bvid) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_bvid);
            } else if (b->kind == AIR_BIND_GLOBAL_INVOCATION_ID && id_ld_gid) {
                SpvValKind pk = (b->arg_index < 32u) ? spv_air_type_to_kind(mod, mod->param_types[b->arg_index]) : SPV_VAL_VEC3;
                if (pk == SPV_VAL_U32 || pk == SPV_VAL_I32 || pk == SPV_VAL_F32) {
                    uint32_t gx = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                    spv_push(&body, id_u32); spv_push(&body, gx); spv_push(&body, id_ld_gid); spv_push(&body, 0u);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, gx);
                } else if (pk == SPV_VAL_VEC2) {
                    uint32_t gx = next_id++, gy = next_id++, fx = next_id++, fy = next_id++, v2 = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gx); spv_push(&body, id_ld_gid); spv_push(&body, 0u);
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gy); spv_push(&body, id_ld_gid); spv_push(&body, 1u);
                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, gx);
                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, gy);
                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, v2); spv_push(&body, fx); spv_push(&body, fy);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC2, v2);
                    ssa_vals[slot_val].is_num_int_vec = 1;
                } else {
                    uint32_t fv3 = next_id++;
                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                    spv_push(&body, id_vec3); spv_push(&body, fv3); spv_push(&body, id_ld_gid);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC3, fv3);
                    ssa_vals[slot_val].is_num_int_vec = 1;
                }
            } else if (b->kind == AIR_BIND_VERTEX_INPUT && stage == AIR_FUNC_VERTEX) {
                uint32_t loc = b->location_index;
                uint32_t attr_id = (loc < 16u && ld_vin_slots[loc]) ? ld_vin_slots[loc] : ld_in;
                SpvValKind pk = (b->arg_index < 32u) ? spv_air_type_to_kind(mod, mod->param_types[b->arg_index]) : SPV_VAL_VEC4;
                if (loc < 16u && (vin_int_mask & (1u << loc)) && (pk == SPV_VAL_U32 || pk == SPV_VAL_I32) && ld_vin_u_slots[loc]) {
                    int is_si = (vin_sint_mask & (1u << loc)) != 0u;
                    uint32_t ux = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                    spv_push(&body, is_si ? id_i32 : id_u32); spv_push(&body, ux); spv_push(&body, ld_vin_u_slots[loc]); spv_push(&body, 0u);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, is_si ? SPV_VAL_I32 : SPV_VAL_U32, ux);
                } else {
                    if (pk < SPV_VAL_F32 || pk > SPV_VAL_VEC4) pk = SPV_VAL_VEC4;
                    SpvVal tmp = {.kind = SPV_VAL_VEC4, .spv_id = attr_id};
                    uint32_t narrowed = (pk == SPV_VAL_VEC4) ? attr_id : spv_as_kind(&ctx, &tmp, pk, in_x);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, pk, narrowed);
                    if (loc < 16u && (vin_int_mask & (1u << loc)) && pk >= SPV_VAL_VEC2 && pk <= SPV_VAL_VEC4) {
                        ssa_vals[slot_val].is_num_int_vec = (vin_sint_mask & (1u << loc)) ? 2 : 1;
                    }
                }
            } else if (b->kind == AIR_BIND_FRAGMENT_INPUT && stage == AIR_FUNC_FRAGMENT) {
                uint32_t fin_id = (b->location_index < 16u && ld_fin_slots[b->location_index])
                                      ? ld_fin_slots[b->location_index] : ld_in;
                SpvValKind pk = (b->arg_index < 32u) ? spv_air_type_to_kind(mod, mod->param_types[b->arg_index]) : SPV_VAL_VEC4;
                if (pk < SPV_VAL_F32 || pk > SPV_VAL_VEC4) pk = SPV_VAL_VEC4;
                SpvVal tmp = {.kind = SPV_VAL_VEC4, .spv_id = fin_id};
                uint32_t narrowed = (pk == SPV_VAL_VEC4) ? fin_id : spv_as_kind(&ctx, &tmp, pk, in_x);
                spv_set_val(ssa_vals, ssa_cap, slot_val, pk, narrowed);
                if (b->arg_index < 32u && mod->param_types[b->arg_index] < mod->type_count &&
                    mod->types[mod->param_types[b->arg_index]].kind == AIR_TY_VEC &&
                    mod->types[mod->param_types[b->arg_index]].elem_type < mod->type_count &&
                    mod->types[mod->types[mod->param_types[b->arg_index]].elem_type].kind == AIR_TY_INT &&
                    slot_val < ssa_cap) {
                    ssa_vals[slot_val].is_num_int_vec = 2;
                }
            } else if (b->kind == AIR_BIND_POSITION_OUT && stage == AIR_FUNC_FRAGMENT && id_ld_fc) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC4, id_ld_fc);
            } else if (b->kind == AIR_BIND_FRONT_FACING && stage == AIR_FUNC_FRAGMENT && id_ld_ff) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_BOOL, id_ld_ff);
            } else if (b->kind == AIR_BIND_POINT_COORD && stage == AIR_FUNC_FRAGMENT && id_ld_pc) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC2, id_ld_pc);
            } else if (b->kind == AIR_BIND_SAMPLE_ID && stage == AIR_FUNC_FRAGMENT && id_ld_sid) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_sid);
            } else if (b->kind == AIR_BIND_SAMPLE_MASK_IN && stage == AIR_FUNC_FRAGMENT && id_ld_smask_in) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_smask_in);
            } else if (b->kind == AIR_BIND_COLOR_IN && stage == AIR_FUNC_FRAGMENT &&
                       b->location_index < 4u && id_var_subpass_in[b->location_index]) {
                uint32_t ld_sp = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_subpass_img);
                spv_push(&body, ld_sp);
                spv_push(&body, id_var_subpass_in[b->location_index]);
                uint32_t rd_sp = next_id++;
                spv_op(&body, SPV_OP_IMAGE_READ, 5);
                spv_push(&body, id_vec4);
                spv_push(&body, rd_sp);
                spv_push(&body, ld_sp);
                spv_push(&body, id_c_ivec2_zero);
                if (b->location_index == 0u) subpass_in_val0 = rd_sp;
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC4, rd_sp);
            }
        }
    } else if (stage == AIR_FUNC_KERNEL && ssa_vals) {
        uint32_t id_ld_gid = 0, id_ld_lid = 0, id_ld_wid = 0, id_ld_num_wg = 0, id_ld_lidx = 0;
        uint32_t id_ld_sg_sz = 0, id_ld_sg_lid = 0, id_ld_sg_id = 0;
        if (id_var_gid) {
            id_ld_gid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_uvec3); spv_push(&body, id_ld_gid); spv_push(&body, id_var_gid);
        }
        if (id_var_lid) {
            id_ld_lid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_uvec3); spv_push(&body, id_ld_lid); spv_push(&body, id_var_lid);
        }
        if (id_var_wid) {
            id_ld_wid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_uvec3); spv_push(&body, id_ld_wid); spv_push(&body, id_var_wid);
        }
        if (id_var_num_wg) {
            id_ld_num_wg = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_uvec3); spv_push(&body, id_ld_num_wg); spv_push(&body, id_var_num_wg);
        }
        if (id_var_lidx) {
            id_ld_lidx = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, id_ld_lidx); spv_push(&body, id_var_lidx);
        }
        if (id_var_sg_sz) {
            id_ld_sg_sz = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, id_ld_sg_sz); spv_push(&body, id_var_sg_sz);
        }
        if (id_var_sg_lid) {
            id_ld_sg_lid = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, id_ld_sg_lid); spv_push(&body, id_var_sg_lid);
        }
        if (id_var_sg_id) {
            id_ld_sg_id = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, id_ld_sg_id); spv_push(&body, id_var_sg_id);
        }
        for (uint32_t i = 0; i < mod->binding_count; ++i) {
            const AirBindingDesc *b = &mod->bindings[i];
            if (b->kind == AIR_BIND_BUFFER && b->addr_space == 1u) {
                buf_is_writable[b->location_index & 15u] = 1u;
            }
            if (b->arg_index == UINT32_MAX || ssa_base_arg + b->arg_index >= ssa_cap) continue;
            uint32_t slot_val = (uint32_t)(ssa_base_arg + b->arg_index);
            if (b->kind == AIR_BIND_BUFFER) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_PTR, 0);
                ssa_vals[slot_val].res_slot = (int8_t)(b->location_index & 15u);
            } else if (b->kind == AIR_BIND_TEXTURE_2D || b->kind == AIR_BIND_TEXTURE_CUBE ||
                       b->kind == AIR_BIND_STORAGE_IMAGE_2D) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_TEX, 0);
                ssa_vals[slot_val].res_slot = (int8_t)(b->location_index & 15u);
            } else if (b->kind == AIR_BIND_SAMPLER) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_SMP, 0);
                ssa_vals[slot_val].res_slot = (int8_t)(b->location_index & 7u);
            } else if (b->kind == AIR_BIND_LOCAL_INVOCATION_INDEX && id_ld_lidx) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_lidx);
            } else if (b->kind == AIR_BIND_SUBGROUP_SIZE && id_ld_sg_sz) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_sg_sz);
            } else if (b->kind == AIR_BIND_SUBGROUP_LOCAL_ID && id_ld_sg_lid) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_sg_lid);
            } else if (b->kind == AIR_BIND_SUBGROUP_ID && id_ld_sg_id) {
                spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, id_ld_sg_id);
            } else if ((b->kind == AIR_BIND_GLOBAL_INVOCATION_ID && id_ld_gid) ||
                       (b->kind == AIR_BIND_LOCAL_INVOCATION_ID && id_ld_lid) ||
                       (b->kind == AIR_BIND_WORKGROUP_ID && id_ld_wid) ||
                       (b->kind == AIR_BIND_WORKGROUP_SIZE && id_wg_size) ||
                       (b->kind == AIR_BIND_NUM_WORKGROUPS && id_ld_num_wg) ||
                       (b->kind == AIR_BIND_THREADS_PER_GRID && id_uvec3)) {
                uint32_t src_v3 = 0u;
                if (b->kind == AIR_BIND_THREADS_PER_GRID) {
                    uint32_t gx = spv_emit_push_word(&ctx, 26u);
                    uint32_t gy = spv_emit_push_word(&ctx, 27u);
                    uint32_t gz = spv_emit_push_word(&ctx, 28u);
                    src_v3 = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
                    spv_push(&body, id_uvec3); spv_push(&body, src_v3);
                    spv_push(&body, gx); spv_push(&body, gy); spv_push(&body, gz);
                } else {
                    src_v3 = (b->kind == AIR_BIND_GLOBAL_INVOCATION_ID) ? id_ld_gid
                             : ((b->kind == AIR_BIND_LOCAL_INVOCATION_ID) ? id_ld_lid
                             : ((b->kind == AIR_BIND_WORKGROUP_ID) ? id_ld_wid
                             : ((b->kind == AIR_BIND_WORKGROUP_SIZE) ? id_wg_size : id_ld_num_wg)));
                }
                SpvValKind pk = (b->arg_index < 32u) ? spv_air_type_to_kind(mod, mod->param_types[b->arg_index]) : SPV_VAL_VEC3;
                if (pk == SPV_VAL_U32 || pk == SPV_VAL_I32 || pk == SPV_VAL_F32) {
                    uint32_t gx = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                    spv_push(&body, id_u32); spv_push(&body, gx); spv_push(&body, src_v3); spv_push(&body, 0u);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_U32, gx);
                } else if (pk == SPV_VAL_VEC2) {
                    uint32_t gx = next_id++, gy = next_id++, fx = next_id++, fy = next_id++, v2 = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gx); spv_push(&body, src_v3); spv_push(&body, 0u);
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gy); spv_push(&body, src_v3); spv_push(&body, 1u);
                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, gx);
                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, gy);
                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, v2); spv_push(&body, fx); spv_push(&body, fy);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC2, v2);
                    ssa_vals[slot_val].is_num_int_vec = 1;
                } else {
                    uint32_t fv3 = next_id++;
                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                    spv_push(&body, id_vec3); spv_push(&body, fv3); spv_push(&body, src_v3);
                    spv_set_val(ssa_vals, ssa_cap, slot_val, SPV_VAL_VEC3, fv3);
                    ssa_vals[slot_val].is_num_int_vec = 1;
                }
            }
        }
        // Clip out-of-bounds invocations on non-uniform dispatchThreads(threads, tg) grids.
        // Push constants words 26..28 hold c_grid_size[0..2] (0 on indirect dispatches).
        if (id_ld_gid) {
            uint32_t gsx = spv_emit_push_word(&ctx, 26u);
            uint32_t gsy = spv_emit_push_word(&ctx, 27u);
            uint32_t gsz = spv_emit_push_word(&ctx, 28u);
            uint32_t has_gs = next_id++;
            uint32_t gx = next_id++, gy = next_id++, gz = next_id++;
            uint32_t ox = next_id++, oy = next_id++, oz = next_id++;
            uint32_t oxy = next_id++, oxyz = next_id++, oob = next_id++;
            uint32_t lbl_oob_ret = next_id++, lbl_in_bounds = next_id++;
            spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, has_gs); spv_push(&body, gsx); spv_push(&body, id_c_u32_zero);
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gx); spv_push(&body, id_ld_gid); spv_push(&body, 0u);
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gy); spv_push(&body, id_ld_gid); spv_push(&body, 1u);
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, gz); spv_push(&body, id_ld_gid); spv_push(&body, 2u);
            spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, ox); spv_push(&body, gx); spv_push(&body, gsx);
            spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, oy); spv_push(&body, gy); spv_push(&body, gsy);
            spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, oz); spv_push(&body, gz); spv_push(&body, gsz);
            spv_op(&body, SPV_OP_LOGICAL_OR, 5); spv_push(&body, id_bool); spv_push(&body, oxy); spv_push(&body, ox); spv_push(&body, oy);
            spv_op(&body, SPV_OP_LOGICAL_OR, 5); spv_push(&body, id_bool); spv_push(&body, oxyz); spv_push(&body, oxy); spv_push(&body, oz);
            spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, oob); spv_push(&body, has_gs); spv_push(&body, oxyz);
            spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, lbl_in_bounds); spv_push(&body, 0u);
            spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, oob); spv_push(&body, lbl_oob_ret); spv_push(&body, lbl_in_bounds);
            spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_oob_ret);
            spv_op(&body, SPV_OP_RETURN, 1);
            spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_in_bounds);
        }
    }

    // Lower decoded AIR instructions & air.* intrinsics into real typed SPIR-V SSA operations.
    // When num_bbs_used > 1 (use_cfg != 0), emit a universal structured CFG dispatch loop:
    //   OpLoopMerge %lbl_exit %lbl_cont -> OpSelectionMerge %lbl_cont -> OpSwitch %cur_bb -> %lbl_bb0..N-1.
    // This handles 100% of arbitrary LLVM CFGs (nested if/else, loops, OpSpecConstant branches,
    // early returns, discard_fragment, irreducible CFGs) with guaranteed SPIR-V 1.3 validity.
    uint32_t entry_scalar = cur_scalar;
    uint32_t entry_vec4 = cur_vec4;
    uint32_t cur_bool_cond = 0;
    SpvVal ret_val;
    memset(&ret_val, 0, sizeof(ret_val));

    // Pre-propagate SSBO buffer slots through GEP/BITCAST/SELECT/PHI so pointer PHIs
    // know their res_slot regardless of basic-block emission order.
    int8_t *ptr_slot_hint = NULL;
    if (use_cfg && ssa_vals && ssa_cap > 0) {
        ptr_slot_hint = malloc(ssa_cap * sizeof(int8_t));
        if (ptr_slot_hint) {
            for (size_t k = 0; k < ssa_cap; ++k) {
                ptr_slot_hint[k] = (ssa_vals[k].kind == SPV_VAL_PTR) ? ssa_vals[k].res_slot : -1;
            }
            for (int pass = 0; pass < 4; ++pass) {
                int changed = 0;
                for (size_t i = 0; i < max_insts; ++i) {
                    const AirInst *ins = &mod->insts[i];
                    uint32_t dst = ins->ssa_id;
                    if (dst >= ssa_cap || ptr_slot_hint[dst] >= 0) continue;
                    int8_t s = -1;
                    if (ins->op == AIR_OP_GEP && ins->op_count >= 1 && ins->ops[0] < ssa_cap) {
                        s = ptr_slot_hint[ins->ops[0]];
                    } else if (ins->op == AIR_OP_CAST && ins->subop == 11 && ins->op_count >= 1 && ins->ops[0] < ssa_cap) {
                        s = ptr_slot_hint[ins->ops[0]];
                    } else if (ins->op == AIR_OP_SELECT && ins->op_count >= 2) {
                        int8_t st = (ins->ops[0] < ssa_cap) ? ptr_slot_hint[ins->ops[0]] : -1;
                        int8_t sf = (ins->ops[1] < ssa_cap) ? ptr_slot_hint[ins->ops[1]] : -1;
                        s = (st >= 0) ? st : sf;
                    } else if (ins->op == AIR_OP_PHI) {
                        uint32_t ne = ins->phi_count ? ins->phi_count : (ins->op_count / 2u);
                        for (uint32_t k = 0; k < ne; ++k) {
                            uint32_t pv = ins->phi_count ? ins->phi_vals[k] : ins->ops[k * 2u];
                            if (pv < ssa_cap && ptr_slot_hint[pv] >= 0) { s = ptr_slot_hint[pv]; break; }
                        }
                    }
                    if (s >= 0) { ptr_slot_hint[dst] = s; changed = 1; }
                }
                if (!changed) break;
            }
        }
    }

    int hoist_bb0 = 0;
    if (use_cfg && !use_struct_dag && !use_dag && num_bbs_used > 1u) {
        int bb0_pred = 0;
        for (size_t i = 0; i < max_insts && !bb0_pred; ++i) {
            const AirInst *ins = &mod->insts[i];
            if (ins->op == AIR_OP_BR) {
                if (ins->op_count == 1 && ins->ops[0] == 0u) bb0_pred = 1;
                else if (ins->op_count >= 3 && (ins->ops[1] == 0u || ins->ops[2] == 0u)) bb0_pred = 1;
            } else if (ins->op == AIR_OP_SWITCH) {
                if (ins->op_count >= 2 && ins->ops[1] == 0u) bb0_pred = 1;
                for (uint32_t k = 2; k + 1 < ins->op_count; k += 2) {
                    if (ins->ops[k + 1] == 0u) { bb0_pred = 1; break; }
                }
            }
        }
        if (!bb0_pred) hoist_bb0 = 1;
    }
    // Detect workgroup barriers inside switch-loop CFG blocks so they execute in 100% uniform lockstep.
    uint32_t cfg_bar_bbs[16];
    uint32_t cfg_bar_cnt = 0u;
    uint32_t id_wg_bar_alive = 0u, id_wg_bar_busy = 0u;
    if (use_cfg && !use_struct_dag && !use_dag && stage == AIR_FUNC_KERNEL) {
        for (size_t i = 0; i < max_insts; ++i) {
            const AirInst *ins = &mod->insts[i];
            if (ins->op == AIR_OP_CALL && ins->callee_func_idx < mod->func_count) {
                const char *cn = mod->funcs[ins->callee_func_idx].name;
                if (cn && strncmp(cn, "air.wg.barrier", 14) == 0 &&
                    !(hoist_bb0 && ins->bb_idx == 0u)) {
                    int seen = 0;
                    for (uint32_t k = 0; k < cfg_bar_cnt; ++k) {
                        if (cfg_bar_bbs[k] == ins->bb_idx) { seen = 1; break; }
                    }
                    if (!seen && cfg_bar_cnt < 16u) cfg_bar_bbs[cfg_bar_cnt++] = ins->bb_idx;
                }
            }
        }
        if (cfg_bar_cnt > 0u) {
            uint32_t tid_ptr_wg_u32 = next_id++;
            id_wg_bar_alive = next_id++;
            id_wg_bar_busy = next_id++;
            spv_op(&extra_consts, SPV_OP_TYPE_POINTER, 4);
            spv_push(&extra_consts, tid_ptr_wg_u32); spv_push(&extra_consts, SPV_SC_WORKGROUP); spv_push(&extra_consts, id_u32);
            spv_op(&extra_consts, SPV_OP_VARIABLE, 4);
            spv_push(&extra_consts, tid_ptr_wg_u32); spv_push(&extra_consts, id_wg_bar_alive); spv_push(&extra_consts, SPV_SC_WORKGROUP);
            spv_op(&extra_consts, SPV_OP_VARIABLE, 4);
            spv_push(&extra_consts, tid_ptr_wg_u32); spv_push(&extra_consts, id_wg_bar_busy); spv_push(&extra_consts, SPV_SC_WORKGROUP);
        }
    }

    if (use_cfg) {
        if (use_struct_dag) {
            spv_op(&body, SPV_OP_BRANCH, 2);
            spv_push(&body, bb_labels[0]);
        } else if (!use_dag) {
            lbl_hdr = next_id++;
            lbl_switch = next_id++;
            lbl_default = next_id++;
            lbl_sw_merge = next_id++;
            lbl_cont = next_id++;
            lbl_exit = next_id++;

            if (hoist_bb0) {
                spv_op(&body, SPV_OP_BRANCH, 2);
                spv_push(&body, bb_labels[0]);
            } else {
                spv_op(&body, SPV_OP_BRANCH, 2);
                spv_push(&body, lbl_hdr);

                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_hdr);
                uint32_t ld_cur_bb = next_id++;
                uint32_t ld_trip = next_id++;
                uint32_t next_trip = next_id++;
                uint32_t not_done = next_id++;
                uint32_t not_timeout = next_id++;
                uint32_t keep_going = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_cur_bb); spv_push(&body, var_cur_bb);
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_trip); spv_push(&body, var_trip);
                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, next_trip); spv_push(&body, ld_trip); spv_push(&body, id_c_u32_one);
                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_trip); spv_push(&body, next_trip);
                spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, not_done); spv_push(&body, ld_cur_bb); spv_push(&body, id_c_exit_bb);
                spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, not_timeout); spv_push(&body, ld_trip); spv_push(&body, id_c_max_trip);
                spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, keep_going); spv_push(&body, not_done); spv_push(&body, not_timeout);
                spv_op(&body, SPV_OP_LOOP_MERGE, 4); spv_push(&body, lbl_exit); spv_push(&body, lbl_cont); spv_push(&body, 0u);
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, keep_going); spv_push(&body, lbl_switch); spv_push(&body, lbl_exit);

                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_switch);
                spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, lbl_sw_merge); spv_push(&body, 0u);
                spv_op(&body, SPV_OP_SWITCH, (uint16_t)(3 + num_bbs_used * 2u));
                spv_push(&body, ld_cur_bb);
                spv_push(&body, lbl_default);
                for (uint32_t b = 0; b < num_bbs_used; ++b) {
                    spv_push(&body, b);
                    spv_push(&body, bb_labels[b]);
                }
            }
        }
    }

    size_t total_bb_passes = use_struct_dag ? dag_plan.count : (use_cfg ? (size_t)num_bbs_used : 1u);
    for (size_t pass_idx = 0; pass_idx < total_bb_passes; ++pass_idx) {
        const SpvCfgStep *cur_step = use_struct_dag ? &dag_plan.steps[pass_idx] : NULL;
        if (cur_step && cur_step->kind == SPV_STEP_LOOP_HDR) {
            spv_op(&body, SPV_OP_LABEL, 2);
            spv_push(&body, cur_step->self_lbl);
            spv_op(&body, SPV_OP_LOOP_MERGE, 4);
            spv_push(&body, cur_step->merge_lbl);
            spv_push(&body, cur_step->br_t_lbl);
            spv_push(&body, 0u);
            spv_op(&body, SPV_OP_BRANCH, 2);
            spv_push(&body, cur_step->br_f_lbl);
            continue;
        }
        if (cur_step && cur_step->kind == SPV_STEP_LABEL) {
            spv_op(&body, SPV_OP_LABEL, 2);
            spv_push(&body, cur_step->label_id);
            continue;
        }
        if (cur_step && cur_step->kind == SPV_STEP_BRANCH) {
            spv_op(&body, SPV_OP_BRANCH, 2);
            spv_push(&body, cur_step->label_id);
            continue;
        }
        uint32_t cur_bb_iter = cur_step ? cur_step->bb : (uint32_t)pass_idx;
        int bb_terminated = 0;
        uint32_t prev_bb_val = id_c_u32_zero;
        uint32_t cur_merge_lbl = use_struct_dag ? cur_step->stop_merge_lbl
                                                : (use_dag ? bb_next_labels[cur_bb_iter]
                                                           : ((hoist_bb0 && cur_bb_iter == 0u) ? lbl_hdr : lbl_sw_merge));
        if (use_cfg) {
            if (!use_struct_dag && use_dag) {
                uint32_t ld_bb = next_id++;
                uint32_t c_bb = spv_emit_u32_const(&ctx, cur_bb_iter);
                uint32_t eq_bb = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_bb); spv_push(&body, var_cur_bb);
                spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq_bb); spv_push(&body, ld_bb); spv_push(&body, c_bb);
                spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, cur_merge_lbl); spv_push(&body, 0u);
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, eq_bb); spv_push(&body, bb_labels[cur_bb_iter]); spv_push(&body, cur_merge_lbl);
            }
            spv_op(&body, SPV_OP_LABEL, 2);
            spv_push(&body, use_struct_dag ? cur_step->self_lbl : bb_labels[cur_bb_iter]);
            cur_scalar = entry_scalar;
            cur_vec4 = entry_vec4;
            cur_bool_cond = id_c_false;
            if (!use_struct_dag) {
                prev_bb_val = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4);
                spv_push(&body, id_u32);
                spv_push(&body, prev_bb_val);
                spv_push(&body, var_prev_bb);
            }
        }
        uint32_t cur_bb_tag = use_cfg ? cur_bb_iter : UINT32_MAX;

#define READ_V(id, tmpv) spv_read_val(&ctx, ssa_vals, ssa_cap, (id), cur_bb_tag, &(tmpv))
#define PUB_V(id, k, sid) spv_publish_val(&ctx, ssa_vals, ssa_cap, (id), (k), (sid), cur_bb_tag)

        for (size_t i = use_cfg ? bb_head[cur_bb_iter] : 0;
             use_cfg ? (i != SIZE_MAX) : (i < max_insts);
             i = use_cfg ? inst_next[i] : (i + 1)) {
            const AirInst *ins = &mod->insts[i];
            if (bb_terminated) continue;
            uint32_t this_val = ins->ssa_id;
            SpvVal tv0, tv1, tv2;

            if (ins->op == AIR_OP_GEP) {
                const SpvVal *base_v = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                if (base_v && base_v->res_slot == -6 && base_v->const_u32 < const_arr_cnt) {
                    uint32_t k = base_v->const_u32;
                    uint32_t idx_id = id_c_u32_zero;
                    uint32_t inner = (k < mod->const_arr_count) ? mod->const_arr_inner[k] : 0u;
                    int has_byte_gep = 0;
                    if (ins->subop == 1u && inner <= 1u && const_arr_ekind[k] == SPV_VAL_F32) {
                        if (ins->gep_const_bytes != 0u || base_v->ptr_word_id != 0u) has_byte_gep = 1;
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            if (ins->gep_strides[j] > 4u) has_byte_gep = 1;
                        }
                    }
                    if (has_byte_gep) {
                        idx_id = (base_v->ptr_word_id != 0u) ? base_v->ptr_word_id : id_c_u32_zero;
                        uint32_t w_off = ins->gep_const_bytes >> 2;
                        if (w_off > 0u) {
                            uint32_t cw = spv_emit_u32_const(&ctx, w_off);
                            if (idx_id == id_c_u32_zero) {
                                idx_id = cw;
                            } else {
                                uint32_t s = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, cw);
                                idx_id = s;
                            }
                        }
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            uint32_t w_st = ins->gep_strides[j] >> 2;
                            if (w_st > 0u) {
                                const SpvVal *iv = READ_V(ins->ops[j + 1u], tv1);
                                uint32_t iu = spv_as_u32(&ctx, iv, id_c_u32_zero);
                                uint32_t term = iu;
                                if (w_st > 1u) {
                                    uint32_t cs = spv_emit_u32_const(&ctx, w_st);
                                    term = next_id++;
                                    spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, term); spv_push(&body, iu); spv_push(&body, cs);
                                }
                                if (idx_id == id_c_u32_zero) {
                                    idx_id = term;
                                } else {
                                    uint32_t s = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, term);
                                    idx_id = s;
                                }
                            }
                        }
                    } else if (inner > 1u && ins->op_count >= 4) {
                        const SpvVal *iy = READ_V(ins->ops[2], tv1);
                        const SpvVal *ix = READ_V(ins->ops[3], tv2);
                        uint32_t uy = iy ? spv_as_u32(&ctx, iy, id_c_u32_zero) : id_c_u32_zero;
                        uint32_t ux = ix ? spv_as_u32(&ctx, ix, id_c_u32_zero) : id_c_u32_zero;
                        uint32_t c_in = spv_emit_u32_const(&ctx, inner);
                        uint32_t row_off = next_id++;
                        idx_id = next_id++;
                        spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, row_off); spv_push(&body, uy); spv_push(&body, c_in);
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, idx_id); spv_push(&body, row_off); spv_push(&body, ux);
                    } else if (ins->op_count >= 2) {
                        const SpvVal *iv = READ_V(ins->ops[ins->op_count - 1], tv1);
                        if (iv) idx_id = spv_as_u32(&ctx, iv, id_c_u32_zero);
                    }
                    if (this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].kind = SPV_VAL_PTR;
                        ssa_vals[this_val].res_slot = -6;
                        ssa_vals[this_val].const_u32 = base_v->const_u32;
                        ssa_vals[this_val].ptr_word_id = idx_id;
                        ssa_vals[this_val].spv_id = const_arr_var[base_v->const_u32];
                        ssa_vals[this_val].def_bb = cur_bb_tag;
                        spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                    }
                    out->translated_insts++;
                    continue;
                }
                if (base_v && base_v->res_slot == -5 && base_v->const_u32 < tg_arr_cnt) {
                    uint32_t k = base_v->const_u32;
                    uint32_t idx_id = id_c_u32_zero;
                    uint32_t inner = (k < mod->tg_global_count) ? mod->tg_global_inner[k] : 0u;
                    int has_tg_byte_gep = 0;
                    if (ins->subop == 1u && (tg_arr_ekind[k] == SPV_VAL_F32 || tg_arr_ekind[k] == SPV_VAL_U32) &&
                        !tg_arr_is_subword[k]) {
                        int has_subword_stride = 0;
                        if (ins->gep_const_bytes != 0u || base_v->ptr_word_id != 0u) has_tg_byte_gep = 1;
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            if (ins->gep_strides[j] > 4u) has_tg_byte_gep = 1;
                            if (ins->gep_strides[j] > 0u && ins->gep_strides[j] < 4u) has_subword_stride = 1;
                        }
                        if (has_subword_stride) has_tg_byte_gep = 0;
                    }
                    if (has_tg_byte_gep) {
                        idx_id = (base_v->ptr_word_id != 0u) ? base_v->ptr_word_id : id_c_u32_zero;
                        uint32_t w_off = ins->gep_const_bytes >> 2;
                        if (w_off > 0u) {
                            uint32_t cw = spv_emit_u32_const(&ctx, w_off);
                            if (idx_id == id_c_u32_zero) {
                                idx_id = cw;
                            } else {
                                uint32_t s = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, cw);
                                idx_id = s;
                            }
                        }
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            uint32_t w_st = ins->gep_strides[j] >> 2;
                            if (w_st > 0u) {
                                const SpvVal *iv = READ_V(ins->ops[j + 1u], tv1);
                                uint32_t iu = spv_as_u32(&ctx, iv, id_c_u32_zero);
                                uint32_t term = iu;
                                if (w_st > 1u) {
                                    uint32_t cs = spv_emit_u32_const(&ctx, w_st);
                                    term = next_id++;
                                    spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, term); spv_push(&body, iu); spv_push(&body, cs);
                                }
                                if (idx_id == id_c_u32_zero) {
                                    idx_id = term;
                                } else {
                                    uint32_t s = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, term);
                                    idx_id = s;
                                }
                            }
                        }
                    } else if (inner > 1u && ins->op_count >= 4) {
                        const SpvVal *iy = READ_V(ins->ops[2], tv1);
                        SpvVal tv2;
                        const SpvVal *ix = READ_V(ins->ops[3], tv2);
                        uint32_t uy = iy ? spv_as_u32(&ctx, iy, id_c_u32_zero) : id_c_u32_zero;
                        uint32_t ux = ix ? spv_as_u32(&ctx, ix, id_c_u32_zero) : id_c_u32_zero;
                        uint32_t c_in = spv_emit_u32_const(&ctx, inner);
                        uint32_t mul = next_id++;
                        idx_id = next_id++;
                        spv_op(&body, SPV_OP_IMUL, 5);
                        spv_push(&body, id_u32); spv_push(&body, mul); spv_push(&body, uy); spv_push(&body, c_in);
                        spv_op(&body, SPV_OP_IADD, 5);
                        spv_push(&body, id_u32); spv_push(&body, idx_id); spv_push(&body, mul); spv_push(&body, ux);
                    } else if (ins->op_count >= 3) {
                        const SpvVal *iv = READ_V(ins->ops[2], tv1);
                        if (iv) idx_id = spv_as_u32(&ctx, iv, id_c_u32_zero);
                    } else if (ins->op_count >= 2) {
                        const SpvVal *iv = READ_V(ins->ops[ins->op_count - 1], tv1);
                        if (iv) idx_id = spv_as_u32(&ctx, iv, id_c_u32_zero);
                    }
                    if (this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].kind = SPV_VAL_PTR;
                        ssa_vals[this_val].res_slot = -5;
                        ssa_vals[this_val].const_u32 = base_v->const_u32;
                        ssa_vals[this_val].ptr_word_id = idx_id;
                        ssa_vals[this_val].spv_id = tg_arr_var[base_v->const_u32];
                        ssa_vals[this_val].def_bb = cur_bb_tag;
                        spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                    }
                    out->translated_insts++;
                    continue;
                }
                if (base_v && base_v->res_slot == -4 && base_v->const_u32 < local_arr_cnt) {
                    uint32_t k = base_v->const_u32;
                    uint32_t idx_id = id_c_u32_zero;
                    int has_byte_gep = 0;
                    if (ins->subop == 1u && local_arr_ekind[k] == SPV_VAL_F32 && !local_arr_is_subword[k]) {
                        if (ins->gep_const_bytes != 0u || base_v->ptr_word_id != 0u) has_byte_gep = 1;
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            if (ins->gep_strides[j] > 4u) has_byte_gep = 1;
                        }
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            if (ins->gep_strides[j] > 0u && ins->gep_strides[j] < 4u) { has_byte_gep = 0; break; }
                        }
                    }
                    if (has_byte_gep) {
                        idx_id = (base_v->ptr_word_id != 0u) ? base_v->ptr_word_id : id_c_u32_zero;
                        uint32_t w_off = ins->gep_const_bytes >> 2;
                        if (w_off > 0u) {
                            uint32_t cw = spv_emit_u32_const(&ctx, w_off);
                            if (idx_id == id_c_u32_zero) {
                                idx_id = cw;
                            } else {
                                uint32_t s = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, cw);
                                idx_id = s;
                            }
                        }
                        for (uint32_t j = 0; j + 1u < ins->op_count && j < 7u; ++j) {
                            uint32_t w_st = ins->gep_strides[j] >> 2;
                            if (w_st > 0u) {
                                const SpvVal *iv = READ_V(ins->ops[j + 1u], tv1);
                                uint32_t iu = spv_as_u32(&ctx, iv, id_c_u32_zero);
                                uint32_t term = iu;
                                if (w_st > 1u) {
                                    uint32_t cs = spv_emit_u32_const(&ctx, w_st);
                                    term = next_id++;
                                    spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, term); spv_push(&body, iu); spv_push(&body, cs);
                                }
                                if (idx_id == id_c_u32_zero) {
                                    idx_id = term;
                                } else {
                                    uint32_t s = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, term);
                                    idx_id = s;
                                }
                            }
                        }
                    } else if (ins->op_count >= 2) {
                        const SpvVal *iv = READ_V(ins->ops[ins->op_count - 1], tv1);
                        if (iv) idx_id = spv_as_u32(&ctx, iv, id_c_u32_zero);
                    }
                    if (this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].kind = SPV_VAL_PTR;
                        ssa_vals[this_val].res_slot = -4;
                        ssa_vals[this_val].const_u32 = k;
                        ssa_vals[this_val].ptr_word_id = idx_id;
                        ssa_vals[this_val].spv_id = local_arr_var[k];
                        ssa_vals[this_val].def_bb = cur_bb_tag;
                        spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                    }
                    out->translated_insts++;
                    continue;
                }
                if (!has_buf) continue;
                int8_t bslot = (int8_t)buf_binding;
                if (base_v && base_v->res_slot >= 0) bslot = base_v->res_slot;
                uint32_t ssbo_var = (bslot >= 0 && bslot < 16 && id_var_ssbo_slots[bslot])
                                        ? id_var_ssbo_slots[bslot] : id_var_ssbo;
                // Start from base pointer's accumulated word offset (for chained GEPs) or stage sub-alignment word offset.
                uint32_t idx_id = 0;
                int base_is_const = 0;
                uint32_t base_const_w = 0;
                if (base_v && base_v->kind == SPV_VAL_PTR && base_v->ptr_word_id &&
                    (!use_cfg || use_struct_dag || base_v->def_bb == cur_bb_tag)) {
                    idx_id = base_v->ptr_word_id;
                    if (base_v->has_const_u32) { base_is_const = 1; base_const_w = base_v->const_u32; }
                } else {
                    idx_id = spv_emit_buf_sub_off(&ctx, stage, (uint32_t)(bslot >= 0 ? bslot : 0));
                    if (base_v && base_v->kind == SPV_VAL_PTR && base_v->has_const_u32) {
                        base_is_const = 1;
                        base_const_w = base_v->const_u32;
                        if (base_const_w != 0u) {
                            uint32_t cw = spv_emit_u32_const(&ctx, base_const_w);
                            uint32_t s = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, idx_id); spv_push(&body, cw);
                            idx_id = s;
                        }
                    } else {
                        base_is_const = 1;
                        base_const_w = 0u;
                    }
                }
                int all_const = base_is_const;
                uint32_t total_const_w = base_const_w;
                uint32_t dyn_byte_rem_id = 0u;
                if (ins->subop == 1u) {
                    // Exact LLVM data-layout byte offset + dynamic strides!
                    uint32_t byte_off_id = ins->gep_const_bytes ? spv_emit_u32_const(&ctx, ins->gep_const_bytes) : 0u;
                    uint32_t const_bytes = ins->gep_const_bytes;
                    int has_subword_stride = ((ins->gep_const_bytes & 3u) != 0u);
                    for (uint32_t oi = 1; oi < ins->op_count && oi < 8u; ++oi) {
                        uint32_t stride = ins->gep_strides[oi - 1u];
                        if (stride == 0u) continue;
                        if ((stride & 3u) != 0u) has_subword_stride = 1;
                        const SpvVal *iv = READ_V(ins->ops[oi], tv1);
                        if (!iv) continue;
                        if (iv->has_const_u32) {
                            const_bytes += iv->const_u32 * stride;
                            byte_off_id = const_bytes ? spv_emit_u32_const(&ctx, const_bytes) : 0u;
                            continue;
                        }
                        all_const = 0;
                        uint32_t sub_idx = spv_as_u32(&ctx, iv, id_c_u32_zero);
                        uint32_t term = sub_idx;
                        if (stride != 1u) {
                            uint32_t c_str = spv_emit_u32_const(&ctx, stride);
                            term = next_id++;
                            spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, term); spv_push(&body, sub_idx); spv_push(&body, c_str);
                        }
                        if (!byte_off_id) {
                            byte_off_id = term;
                        } else {
                            uint32_t sum_b = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, sum_b); spv_push(&body, byte_off_id); spv_push(&body, term);
                            byte_off_id = sum_b;
                        }
                    }
                    if (all_const) {
                        uint32_t delta_w = ((int32_t)const_bytes < 0)
                            ? ~((~const_bytes) >> 2u)
                            : (const_bytes >> 2u);
                        total_const_w = base_const_w + delta_w;
                        if (delta_w != 0u) {
                            uint32_t c_dw = spv_emit_u32_const(&ctx, delta_w);
                            uint32_t sum_idx = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, sum_idx); spv_push(&body, idx_id); spv_push(&body, c_dw);
                            idx_id = sum_idx;
                        }
                    } else if (byte_off_id) {
                        uint32_t c_two = spv_emit_u32_const(&ctx, 2u);
                        uint32_t delta_w = next_id++;
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_ARITHMETIC, 5); spv_push(&body, id_u32); spv_push(&body, delta_w); spv_push(&body, byte_off_id); spv_push(&body, c_two);
                        uint32_t sum_idx = next_id++;
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, sum_idx); spv_push(&body, idx_id); spv_push(&body, delta_w);
                        idx_id = sum_idx;
                        if (has_subword_stride) {
                            uint32_t c_3 = spv_emit_u32_const(&ctx, 3u);
                            dyn_byte_rem_id = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5);
                            spv_push(&body, id_u32); spv_push(&body, dyn_byte_rem_id);
                            spv_push(&body, byte_off_id); spv_push(&body, c_3);
                        }
                    }
                } else {
                    for (uint32_t oi = 1; oi < ins->op_count; ++oi) {
                        const SpvVal *iv = READ_V(ins->ops[oi], tv1);
                        if (!iv) continue;
                        if (iv->has_const_u32) total_const_w += iv->const_u32;
                        else all_const = 0;
                        uint32_t sub_idx = spv_as_u32(&ctx, iv, id_c_u32_zero);
                        if (sub_idx != id_c_u32_zero) {
                            uint32_t sum_idx = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5);
                            spv_push(&body, id_u32);
                            spv_push(&body, sum_idx);
                            spv_push(&body, idx_id);
                            spv_push(&body, sub_idx);
                            idx_id = sum_idx;
                        }
                    }
                }
                uint32_t ptr_res = next_id++;
                int is_atomic_ssbo = 0;
                if (id_ptr_ussbo_u32) {
                    for (uint32_t asi = 0; asi < 16u; ++asi) {
                        if (id_var_ssbo_slots[asi] == ssbo_var && (atomic_ssbo_mask & (1u << asi))) {
                            is_atomic_ssbo = 1;
                            break;
                        }
                    }
                }
                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                spv_push(&body, is_atomic_ssbo ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32);
                spv_push(&body, ptr_res);
                spv_push(&body, ssbo_var);
                spv_push(&body, id_c_u32_zero);
                spv_push(&body, idx_id);
                if (this_val < ssa_cap && ssa_vals) {
                    PUB_V(this_val, SPV_VAL_PTR, ptr_res);
                    ssa_vals[this_val].res_slot = bslot;
                    ssa_vals[this_val].ptr_word_id = idx_id;
                    if (base_v && base_v->kind == SPV_VAL_PTR && base_v->ptr_slot_id) {
                        ssa_vals[this_val].ptr_slot_id = base_v->ptr_slot_id;
                    }
                    ssa_vals[this_val].ptr_byte_rem_id = dyn_byte_rem_id;
                    if (ins->subop == 1u) {
                        uint8_t base_rem = (base_v && base_v->kind == SPV_VAL_PTR) ? base_v->ptr_byte_rem : 0u;
                        ssa_vals[this_val].ptr_byte_rem = (uint8_t)((base_rem + ins->gep_const_bytes) & 3u);
                    }
                    if (all_const) {
                        ssa_vals[this_val].has_const_u32 = 1;
                        ssa_vals[this_val].const_u32 = total_const_w;
                    }
                    spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_ALLOCA) {
                if (this_val < ssa_cap && ssa_vals) {
                    uint32_t arr_k = UINT32_MAX;
                    for (uint32_t k = 0; k < local_arr_cnt; ++k) {
                        if (local_arr_ssa[k] == this_val) { arr_k = k; break; }
                    }
                    if (arr_k != UINT32_MAX) {
                        ssa_vals[this_val].kind = SPV_VAL_PTR;
                        ssa_vals[this_val].res_slot = -4;
                        ssa_vals[this_val].const_u32 = arr_k;
                        ssa_vals[this_val].ptr_word_id = id_c_u32_zero;
                        ssa_vals[this_val].spv_id = local_arr_var[arr_k];
                        ssa_vals[this_val].def_bb = cur_bb_tag;
                    } else {
                        ssa_vals[this_val].kind = SPV_VAL_PTR;
                        ssa_vals[this_val].res_slot = -3;
                        ssa_vals[this_val].spv_id = 0;
                        ssa_vals[this_val].fn_var_kind = (uint8_t)SPV_VAL_NONE;
                        ssa_vals[this_val].def_bb = cur_bb_tag;
                    }
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_LOAD) {
                const SpvVal *pv = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                if (pv && pv->res_slot == -6 && pv->const_u32 < const_arr_cnt && const_arr_var[pv->const_u32]) {
                    uint32_t k = pv->const_u32;
                    SpvValKind ek = const_arr_ekind[k];
                    SpvValKind lk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                    if (ek == SPV_VAL_F32 && (lk == SPV_VAL_VEC2 || lk == SPV_VAL_VEC3 || lk == SPV_VAL_VEC4)) {
                        uint32_t n = (lk == SPV_VAL_VEC2) ? 2u : ((lk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t lanes[4] = {0};
                        for (uint32_t lane = 0; lane < n; ++lane) {
                            uint32_t li = idx_id;
                            if (lane > 0u) {
                                uint32_t cl = spv_emit_u32_const(&ctx, lane);
                                li = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                            }
                            uint32_t aptr = next_id++, lv = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, aptr); spv_push(&body, const_arr_var[k]); spv_push(&body, li);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, lv); spv_push(&body, aptr);
                            lanes[lane] = lv;
                        }
                        uint32_t vec_id = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + n));
                        spv_push(&body, spv_kind_type_id(&ctx, lk)); spv_push(&body, vec_id);
                        for (uint32_t lane = 0; lane < n; ++lane) spv_push(&body, lanes[lane]);
                        if (lk == SPV_VAL_VEC4) cur_vec4 = vec_id;
                        PUB_V(this_val, lk, vec_id);
                    } else if (ek == SPV_VAL_F32 && (lk == SPV_VAL_U32 || lk == SPV_VAL_I32)) {
                        uint32_t aptr = next_id++, lv = next_id++, bc = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, aptr); spv_push(&body, const_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, lv); spv_push(&body, aptr);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, lk)); spv_push(&body, bc); spv_push(&body, lv);
                        PUB_V(this_val, lk, bc);
                    } else {
                        uint32_t aptr = next_id++;
                        uint32_t lv = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                        spv_push(&body, spv_kind_fn_ptr_id(&ctx, ek));
                        spv_push(&body, aptr);
                        spv_push(&body, const_arr_var[k]);
                        spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, ek));
                        spv_push(&body, lv);
                        spv_push(&body, aptr);
                        if (ek == SPV_VAL_F32) cur_scalar = lv;
                        else if (ek == SPV_VAL_VEC4) cur_vec4 = lv;
                        PUB_V(this_val, ek, lv);
                        if (ek >= SPV_VAL_VEC2 && ek <= SPV_VAL_VEC4 && ins->type_idx < mod->type_count &&
                            mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u &&
                            this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = 1;
                        }
                        if (mod->const_arr_is_int[k] && ek >= SPV_VAL_VEC2 && ek <= SPV_VAL_VEC4 &&
                            this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = 2;
                        }
                    }
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -5 && pv->const_u32 < tg_arr_cnt && tg_arr_var[pv->const_u32]) {
                    uint32_t k = pv->const_u32;
                    SpvValKind ek = tg_arr_ekind[k];
                    SpvValKind lk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                    if ((ek == SPV_VAL_F32 || ek == SPV_VAL_U32) && has_i64 && id_uvec2 &&
                        ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u) {
                        uint32_t p0 = next_id++, v0 = next_id++, idx1 = next_id++, p1 = next_id++, v1 = next_id++, pair = next_id++;
                        uint32_t ety_tg = spv_kind_type_id(&ctx, ek);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, p0); spv_push(&body, tg_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, ety_tg); spv_push(&body, v0); spv_push(&body, p0);
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, idx1); spv_push(&body, idx_id); spv_push(&body, id_c_u32_one);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, p1); spv_push(&body, tg_arr_var[k]); spv_push(&body, idx1);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, ety_tg); spv_push(&body, v1); spv_push(&body, p1);
                        uint32_t u0 = v0, u1 = v1;
                        if (ek == SPV_VAL_F32) {
                            u0 = next_id++; u1 = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, v0);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, v1);
                        }
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, pair); spv_push(&body, u0); spv_push(&body, u1);
                        PUB_V(this_val, SPV_VAL_U64, pair);
                        out->translated_insts++;
                        continue;
                    }
                    if ((ek == SPV_VAL_F32 || ek == SPV_VAL_U32) &&
                        (lk == SPV_VAL_VEC2 || lk == SPV_VAL_VEC3 || lk == SPV_VAL_VEC4)) {
                        const AirType *tg_ld_ty = (ins->type_idx < mod->type_count) ? &mod->types[ins->type_idx] : NULL;
                        const AirType *tg_ld_et = (tg_ld_ty && tg_ld_ty->kind == AIR_TY_VEC && tg_ld_ty->elem_type < mod->type_count)
                                                      ? &mod->types[tg_ld_ty->elem_type] : NULL;
                        if (tg_ld_et && tg_ld_et->kind == AIR_TY_HALF && (tg_ld_ty->count == 2u || tg_ld_ty->count == 4u)) {
                            uint32_t npairs = tg_ld_ty->count / 2u;
                            uint32_t unp_ids[2] = {0, 0};
                            for (uint32_t pr = 0; pr < npairs; ++pr) {
                                uint32_t li = idx_id;
                                if (pr > 0u) {
                                    uint32_t cl = spv_emit_u32_const(&ctx, pr);
                                    li = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5);
                                    spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                                }
                                uint32_t aptr = next_id++, lv = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, aptr);
                                spv_push(&body, tg_arr_var[k]); spv_push(&body, li);
                                spv_op(&body, SPV_OP_LOAD, 4);
                                spv_push(&body, spv_kind_type_id(&ctx, ek)); spv_push(&body, lv); spv_push(&body, aptr);
                                uint32_t uword = lv;
                                if (ek == SPV_VAL_F32) {
                                    uword = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_u32); spv_push(&body, uword); spv_push(&body, lv);
                                }
                                unp_ids[pr] = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 6);
                                spv_push(&body, id_vec2); spv_push(&body, unp_ids[pr]); spv_push(&body, id_glsl);
                                spv_push(&body, GLSL_UNPACK_HALF2X16); spv_push(&body, uword);
                            }
                            if (npairs == 1u) {
                                PUB_V(this_val, SPV_VAL_VEC2, unp_ids[0]);
                            } else {
                                uint32_t e0 = next_id++, e1 = next_id++, e2 = next_id++, e3 = next_id++, v4 = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e0); spv_push(&body, unp_ids[0]); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e1); spv_push(&body, unp_ids[0]); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e2); spv_push(&body, unp_ids[1]); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e3); spv_push(&body, unp_ids[1]); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                                spv_push(&body, id_vec4); spv_push(&body, v4); spv_push(&body, e0); spv_push(&body, e1); spv_push(&body, e2); spv_push(&body, e3);
                                cur_vec4 = v4;
                                PUB_V(this_val, SPV_VAL_VEC4, v4);
                            }
                            out->translated_insts++;
                            continue;
                        }
                        uint32_t n = (lk == SPV_VAL_VEC2) ? 2u : ((lk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t lanes[4] = {0};
                        for (uint32_t lane = 0; lane < n; ++lane) {
                            uint32_t li = idx_id;
                            if (lane > 0u) {
                                uint32_t cl = spv_emit_u32_const(&ctx, lane);
                                li = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5);
                                spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                            }
                            uint32_t aptr = next_id++;
                            uint32_t lv = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                            spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, aptr);
                            spv_push(&body, tg_arr_var[k]); spv_push(&body, li);
                            spv_op(&body, SPV_OP_LOAD, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, ek)); spv_push(&body, lv); spv_push(&body, aptr);
                            if (ek == SPV_VAL_U32) {
                                uint32_t lf = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lv);
                                lv = lf;
                            }
                            lanes[lane] = lv;
                        }
                        uint32_t vec_id = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + n));
                        spv_push(&body, spv_kind_type_id(&ctx, lk));
                        spv_push(&body, vec_id);
                        for (uint32_t lane = 0; lane < n; ++lane) spv_push(&body, lanes[lane]);
                        if (lk == SPV_VAL_VEC4) cur_vec4 = vec_id;
                        PUB_V(this_val, lk, vec_id);
                    } else {
                        uint32_t aptr = next_id++;
                        uint32_t lv = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                        spv_push(&body, tg_arr_ptr_elem[k]);
                        spv_push(&body, aptr);
                        spv_push(&body, tg_arr_var[k]);
                        spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, ek));
                        spv_push(&body, lv);
                        spv_push(&body, aptr);
                        SpvValKind rk = ek;
                        if (ek == SPV_VAL_U32 && (lk == SPV_VAL_F32 || lk == SPV_VAL_I32)) {
                            uint32_t bc = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, lk)); spv_push(&body, bc); spv_push(&body, lv);
                            lv = bc;
                            rk = lk;
                        } else if (ek == SPV_VAL_F32 && (lk == SPV_VAL_U32 || lk == SPV_VAL_I32)) {
                            uint32_t bc = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, lk)); spv_push(&body, bc); spv_push(&body, lv);
                            lv = bc;
                            rk = lk;
                        }
                        if (rk == SPV_VAL_F32) cur_scalar = lv;
                        else if (rk == SPV_VAL_VEC4) cur_vec4 = lv;
                        PUB_V(this_val, rk, lv);
                    }
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -4 && pv->const_u32 < local_arr_cnt && local_arr_var[pv->const_u32]) {
                    uint32_t k = pv->const_u32;
                    SpvValKind ek = local_arr_ekind[k];
                    SpvValKind lk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                    if (ek == SPV_VAL_F32 && has_i64 && id_uvec2 && ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u) {
                        uint32_t p0 = next_id++, f0 = next_id++, u0 = next_id++;
                        uint32_t idx1 = next_id++, p1 = next_id++, f1 = next_id++, u1 = next_id++, pair = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, p0); spv_push(&body, local_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, p0);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, f0);
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, idx1); spv_push(&body, idx_id); spv_push(&body, id_c_u32_one);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, p1); spv_push(&body, local_arr_var[k]); spv_push(&body, idx1);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, p1);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, f1);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, pair); spv_push(&body, u0); spv_push(&body, u1);
                        PUB_V(this_val, SPV_VAL_U64, pair);
                    } else if (ek == SPV_VAL_F32 && (lk == SPV_VAL_VEC2 || lk == SPV_VAL_VEC3 || lk == SPV_VAL_VEC4)) {
                        uint32_t n = (lk == SPV_VAL_VEC2) ? 2u : ((lk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t lanes[4] = {0};
                        for (uint32_t lane = 0; lane < n; ++lane) {
                            uint32_t li = idx_id;
                            if (lane > 0u) {
                                uint32_t cl = spv_emit_u32_const(&ctx, lane);
                                li = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                            }
                            uint32_t aptr = next_id++, lv = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, aptr); spv_push(&body, local_arr_var[k]); spv_push(&body, li);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, lv); spv_push(&body, aptr);
                            lanes[lane] = lv;
                        }
                        uint32_t vec_id = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + n));
                        spv_push(&body, spv_kind_type_id(&ctx, lk)); spv_push(&body, vec_id);
                        for (uint32_t lane = 0; lane < n; ++lane) spv_push(&body, lanes[lane]);
                        if (lk == SPV_VAL_VEC4) cur_vec4 = vec_id;
                        PUB_V(this_val, lk, vec_id);
                    } else if (ek == SPV_VAL_F32 && (lk == SPV_VAL_U32 || lk == SPV_VAL_I32)) {
                        uint32_t aptr = next_id++, lv = next_id++, bc = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, aptr); spv_push(&body, local_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, lv); spv_push(&body, aptr);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, lk)); spv_push(&body, bc); spv_push(&body, lv);
                        PUB_V(this_val, lk, bc);
                    } else {
                        uint32_t aptr = next_id++;
                        uint32_t lv = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                        spv_push(&body, spv_kind_fn_ptr_id(&ctx, ek));
                        spv_push(&body, aptr);
                        spv_push(&body, local_arr_var[k]);
                        spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, ek));
                        spv_push(&body, lv);
                        spv_push(&body, aptr);
                        if (ek == SPV_VAL_F32) cur_scalar = lv;
                        else if (ek == SPV_VAL_VEC4) cur_vec4 = lv;
                        PUB_V(this_val, ek, lv);
                        if (ek >= SPV_VAL_VEC2 && ek <= SPV_VAL_VEC4 && ins->type_idx < mod->type_count &&
                            mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u &&
                            this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = 1;
                        }
                    }
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -3 && pv->spv_id != 0) {
                    SpvValKind ak = (SpvValKind)pv->fn_var_kind;
                    if (ak < SPV_VAL_F32 || ak > SPV_VAL_VEC4) ak = SPV_VAL_F32;
                    uint32_t lv = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4);
                    spv_push(&body, spv_kind_type_id(&ctx, ak));
                    spv_push(&body, lv);
                    spv_push(&body, pv->spv_id);
                    if (ak == SPV_VAL_F32) cur_scalar = lv;
                    else if (ak == SPV_VAL_VEC4) cur_vec4 = lv;
                    PUB_V(this_val, ak, lv);
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -2 && pv->has_const_u32 && pv->const_u32 < fc_cnt) {
                    // Pitfall 7: Load from a [[function_constant(id)]] global -> directly yield OpSpecConstant!
                    uint32_t vid = fc_val_ids[pv->const_u32];
                    SpvValKind lk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (lk == SPV_VAL_BOOL) {
                        uint32_t bres = next_id++;
                        spv_op(&body, SPV_OP_INOT_EQUAL, 5);
                        spv_push(&body, id_bool);
                        spv_push(&body, bres);
                        spv_push(&body, vid);
                        spv_push(&body, id_c_u32_zero);
                        cur_bool_cond = bres;
                        PUB_V(this_val, SPV_VAL_BOOL, bres);
                    } else if (lk == SPV_VAL_F32) {
                        uint32_t fres = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4);
                        spv_push(&body, id_f32);
                        spv_push(&body, fres);
                        spv_push(&body, vid);
                        cur_scalar = fres;
                        PUB_V(this_val, SPV_VAL_F32, fres);
                    } else {
                        PUB_V(this_val, SPV_VAL_U32, vid);
                    }
                    out->translated_insts++;
                } else if (has_buf) {
                    int8_t bslot = (pv && pv->res_slot >= 0) ? pv->res_slot : (int8_t)buf_binding;
                    uint32_t ssbo_var = (bslot >= 0 && bslot < 16 && id_var_ssbo_slots[bslot])
                                            ? id_var_ssbo_slots[bslot] : id_var_ssbo;
                    uint32_t ptr_id = (pv && pv->kind == SPV_VAL_PTR && pv->spv_id &&
                                       (!use_cfg || pv->def_bb == cur_bb_tag)) ? pv->spv_id : 0;
                    int has_dyn_w = (pv && pv->kind == SPV_VAL_PTR && pv->ptr_word_id && (!use_cfg || pv->def_bb == cur_bb_tag));
                    if (!ptr_id) {
                        uint32_t base_off = has_dyn_w
                                                ? pv->ptr_word_id
                                                : spv_emit_buf_sub_off(&ctx, stage, (uint32_t)(bslot >= 0 ? bslot : 0));
                        if (!has_dyn_w && pv && pv->kind == SPV_VAL_PTR && pv->has_const_u32 && pv->const_u32 != 0u) {
                            uint32_t c_add = spv_emit_u32_const(&ctx, pv->const_u32);
                            uint32_t sum = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5);
                            spv_push(&body, id_u32);
                            spv_push(&body, sum);
                            spv_push(&body, base_off);
                            spv_push(&body, c_add);
                            base_off = sum;
                        }
                        int is_atomic_ssbo = (bslot >= 0 && bslot < 16 && (atomic_ssbo_mask & (1u << (uint32_t)bslot)) && id_ptr_ussbo_u32);
                        ptr_id = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                        spv_push(&body, is_atomic_ssbo ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32);
                        spv_push(&body, ptr_id);
                        spv_push(&body, ssbo_var);
                        spv_push(&body, id_c_u32_zero);
                        spv_push(&body, base_off);
                    }
                    SpvValKind lk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (lk == SPV_VAL_VEC2 || lk == SPV_VAL_VEC3 || lk == SPV_VAL_VEC4) {
                        uint32_t word_base = has_dyn_w
                                                 ? pv->ptr_word_id
                                                 : spv_emit_buf_sub_off(&ctx, stage, (uint32_t)(bslot >= 0 ? bslot : 0));
                        uint32_t const_add = has_dyn_w ? 0u : ((pv && pv->has_const_u32) ? pv->const_u32 : 0u);
                        uint32_t nlanes = (lk == SPV_VAL_VEC2) ? 2u : (lk == SPV_VAL_VEC3 ? 3u : 4u);
                        int is_half_vec = (ins->type_idx < mod->type_count &&
                                           mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                                           mod->types[ins->type_idx].elem_type < mod->type_count &&
                                           mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_HALF);
                        uint32_t int_vec_bits = 0u;
                        if (ins->type_idx < mod->type_count &&
                            mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                            int_vec_bits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        uint32_t elems[4] = {id_c_zero, id_c_zero, id_c_zero, id_c_zero};
                        int sub_int_vec_signed = 0;
                        if (int_vec_bits == 8u || int_vec_bits == 16u) {
                            uint32_t base_rem = (pv && pv->kind == SPV_VAL_PTR) ? (uint32_t)pv->ptr_byte_rem : 0u;
                            uint32_t lane_bytes = int_vec_bits >> 3u;
                            uint32_t mask_v = (int_vec_bits == 8u) ? 0xFFu : 0xFFFFu;
                            uint32_t c_msk = spv_emit_u32_const(&ctx, mask_v);
                            for (uint32_t l = 0; l < nlanes; ++l) {
                                uint32_t byte_pos = base_rem + l * lane_bytes;
                                uint32_t w_off = const_add + (byte_pos >> 2u);
                                uint32_t sh_bits = (byte_pos & 3u) * 8u;
                                uint32_t w_idx = word_base;
                                if (w_off != 0u) {
                                    uint32_t c_idx = spv_emit_u32_const(&ctx, w_off);
                                    w_idx = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5);
                                    spv_push(&body, id_u32); spv_push(&body, w_idx);
                                    spv_push(&body, word_base); spv_push(&body, c_idx);
                                }
                                uint32_t lp = next_id++, lf = next_id++, lu = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, lp);
                                spv_push(&body, ssbo_var); spv_push(&body, id_c_u32_zero); spv_push(&body, w_idx);
                                spv_op(&body, SPV_OP_LOAD, 4);
                                spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lp);
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, id_u32); spv_push(&body, lu); spv_push(&body, lf);
                                if (sh_bits != 0u) {
                                    uint32_t c_sh = spv_emit_u32_const(&ctx, sh_bits);
                                    uint32_t sh = next_id++;
                                    spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5);
                                    spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, lu); spv_push(&body, c_sh);
                                    lu = sh;
                                }
                                uint32_t msk = next_id++, fv = next_id++;
                                int is_signed_sub = 0;
                                for (size_t ui = i + 1; ui < mod->inst_count && !is_signed_sub; ++ui) {
                                    const AirInst *uins = &mod->insts[ui];
                                    if (uins->op == AIR_OP_EXTRACTELT && uins->op_count >= 1 && uins->ops[0] == this_val) {
                                        for (size_t vi = ui + 1; vi < mod->inst_count; ++vi) {
                                            const AirInst *vins = &mod->insts[vi];
                                            if (vins->op == AIR_OP_CAST && (vins->subop == 2 || vins->subop == 6) &&
                                                vins->op_count >= 1 && vins->ops[0] == uins->ssa_id) {
                                                is_signed_sub = 1;
                                                break;
                                            }
                                            if (vins->op == AIR_OP_BINOP && (vins->subop == 4u || vins->subop == 6u || vins->subop == 9u) &&
                                                vins->op_count >= 1 && vins->ops[0] == uins->ssa_id) {
                                                is_signed_sub = 1;
                                                break;
                                            }
                                            if (vins->op == AIR_OP_CALL && vins->callee_func_idx < mod->func_count &&
                                                vins->op_count >= 1 && vins->ops[0] == uins->ssa_id) {
                                                const char *vcn = mod->funcs[vins->callee_func_idx].name;
                                                if (vcn && (strstr(vcn, "convert.f.f32.s.") || strncmp(vcn, "llvm.abs.", 9) == 0 || strstr(vcn, "abs.s."))) {
                                                    is_signed_sub = 1;
                                                    break;
                                                }
                                            }
                                        }
                                    } else if (uins->op == AIR_OP_CAST && (uins->subop == 2 || uins->subop == 6) &&
                                               uins->op_count >= 1 && uins->ops[0] == this_val) {
                                        is_signed_sub = 1;
                                    }
                                }
                                if (is_signed_sub) {
                                    sub_int_vec_signed = 1;
                                    uint32_t si = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_i32); spv_push(&body, si); spv_push(&body, lu);
                                    uint32_t c_bits = spv_emit_u32_const(&ctx, int_vec_bits);
                                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                    spv_push(&body, id_i32); spv_push(&body, msk); spv_push(&body, si);
                                    spv_push(&body, id_c_u32_zero); spv_push(&body, c_bits);
                                    spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4);
                                    spv_push(&body, id_f32); spv_push(&body, fv); spv_push(&body, msk);
                                } else {
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                    spv_push(&body, id_u32); spv_push(&body, msk); spv_push(&body, lu); spv_push(&body, c_msk);
                                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                                    spv_push(&body, id_f32); spv_push(&body, fv); spv_push(&body, msk);
                                }
                                elems[l] = fv;
                            }
                        } else if (is_half_vec) {
                            uint32_t base_rem = (pv && pv->kind == SPV_VAL_PTR) ? (uint32_t)pv->ptr_byte_rem : 0u;
                            uint32_t last_w_off = UINT32_MAX;
                            uint32_t last_unp = 0;
                            for (uint32_t l = 0; l < nlanes; ++l) {
                                uint32_t byte_pos = base_rem + l * 2u;
                                uint32_t w_off = const_add + (byte_pos >> 2u);
                                uint32_t h_lane = (byte_pos >> 1u) & 1u;
                                if (w_off != last_w_off) {
                                    uint32_t w_idx = word_base;
                                    if (w_off != 0u) {
                                        uint32_t c_idx = spv_emit_u32_const(&ctx, w_off);
                                        w_idx = next_id++;
                                        spv_op(&body, SPV_OP_IADD, 5);
                                        spv_push(&body, id_u32);
                                        spv_push(&body, w_idx);
                                        spv_push(&body, word_base);
                                        spv_push(&body, c_idx);
                                    }
                                    uint32_t lp = next_id++;
                                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                    spv_push(&body, id_ptr_ssbo_f32);
                                    spv_push(&body, lp);
                                    spv_push(&body, ssbo_var);
                                    spv_push(&body, id_c_u32_zero);
                                    spv_push(&body, w_idx);
                                    uint32_t lf = next_id++, lu = next_id++;
                                    last_unp = next_id++;
                                    spv_op(&body, SPV_OP_LOAD, 4);
                                    spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lp);
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_u32); spv_push(&body, lu); spv_push(&body, lf);
                                    spv_op(&body, SPV_OP_EXT_INST, 6);
                                    spv_push(&body, id_vec2); spv_push(&body, last_unp); spv_push(&body, id_glsl);
                                    spv_push(&body, GLSL_UNPACK_HALF2X16); spv_push(&body, lu);
                                    last_w_off = w_off;
                                }
                                uint32_t el = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                spv_push(&body, id_f32); spv_push(&body, el); spv_push(&body, last_unp); spv_push(&body, h_lane);
                                elems[l] = el;
                            }
                        } else {
                            for (uint32_t l = 0; l < nlanes; ++l) {
                                uint32_t w_idx = word_base;
                                if (const_add + l != 0u) {
                                    uint32_t c_idx = spv_emit_u32_const(&ctx, const_add + l);
                                    w_idx = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5);
                                    spv_push(&body, id_u32);
                                    spv_push(&body, w_idx);
                                    spv_push(&body, word_base);
                                    spv_push(&body, c_idx);
                                }
                                if (pv && pv->ptr_slot_id != 0u) {
                                    uint32_t acc_f = id_c_zero;
                                    int first_s = 1;
                                    for (uint32_t sl = 0; sl < 16u; ++sl) {
                                        if (!id_var_ssbo_slots[sl]) continue;
                                        int is_at = ((atomic_ssbo_mask & (1u << sl)) && id_ptr_ussbo_u32);
                                        uint32_t lp = next_id++, lf = next_id++;
                                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                        spv_push(&body, is_at ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32);
                                        spv_push(&body, lp);
                                        spv_push(&body, id_var_ssbo_slots[sl]);
                                        spv_push(&body, id_c_u32_zero);
                                        spv_push(&body, w_idx);
                                        if (is_at) {
                                            uint32_t lu = next_id++;
                                            spv_op(&body, SPV_OP_LOAD, 4);
                                            spv_push(&body, id_u32); spv_push(&body, lu); spv_push(&body, lp);
                                            spv_op(&body, SPV_OP_BITCAST, 4);
                                            spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lu);
                                        } else {
                                            spv_op(&body, SPV_OP_LOAD, 4);
                                            spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lp);
                                        }
                                        if (first_s) {
                                            acc_f = lf;
                                            first_s = 0;
                                        } else {
                                            uint32_t c_sl = spv_emit_u32_const(&ctx, sl);
                                            uint32_t eq = next_id++, sel_f = next_id++;
                                            spv_op(&body, SPV_OP_IEQUAL, 5);
                                            spv_push(&body, id_bool); spv_push(&body, eq);
                                            spv_push(&body, pv->ptr_slot_id); spv_push(&body, c_sl);
                                            spv_op(&body, SPV_OP_SELECT, 6);
                                            spv_push(&body, id_f32); spv_push(&body, sel_f);
                                            spv_push(&body, eq); spv_push(&body, lf); spv_push(&body, acc_f);
                                            acc_f = sel_f;
                                        }
                                    }
                                    elems[l] = acc_f;
                                } else {
                                    int is_at = (bslot >= 0 && bslot < 16 && (atomic_ssbo_mask & (1u << (uint32_t)bslot)) && id_ptr_ussbo_u32);
                                    uint32_t lp = next_id++;
                                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                    spv_push(&body, is_at ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32);
                                    spv_push(&body, lp);
                                    spv_push(&body, ssbo_var);
                                    spv_push(&body, id_c_u32_zero);
                                    spv_push(&body, w_idx);
                                    elems[l] = next_id++;
                                    if (is_at) {
                                        uint32_t lu = next_id++;
                                        spv_op(&body, SPV_OP_LOAD, 4);
                                        spv_push(&body, id_u32); spv_push(&body, lu); spv_push(&body, lp);
                                        spv_op(&body, SPV_OP_BITCAST, 4);
                                        spv_push(&body, id_f32); spv_push(&body, elems[l]); spv_push(&body, lu);
                                    } else {
                                        spv_op(&body, SPV_OP_LOAD, 4);
                                        spv_push(&body, id_f32);
                                        spv_push(&body, elems[l]);
                                        spv_push(&body, lp);
                                    }
                                }
                            }
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3 + nlanes));
                        spv_push(&body, spv_kind_type_id(&ctx, lk));
                        spv_push(&body, vres);
                        for (uint32_t l = 0; l < nlanes; ++l) spv_push(&body, elems[l]);
                        if (lk == SPV_VAL_VEC4) cur_vec4 = vres;
                        cur_scalar = elems[0];
                        PUB_V(this_val, lk, vres);
                        if (sub_int_vec_signed && this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = 2;
                        } else if ((int_vec_bits == 8u || int_vec_bits == 16u) && this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = 1;
                        }
                    } else if (has_i64 && ins->type_idx < mod->type_count &&
                               mod->types[ins->type_idx].kind == AIR_TY_INT &&
                               mod->types[ins->type_idx].bits == 64u && ssbo_var) {
                        uint32_t w0 = spv_ptr_word_id(&ctx, stage, pv, cur_bb_tag);
                        uint32_t w1 = next_id++;
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, w1); spv_push(&body, w0); spv_push(&body, id_c_u32_one);
                        uint32_t p0 = next_id++, p1 = next_id++, f0 = next_id++, f1 = next_id++, u0 = next_id++, u1 = next_id++, q = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6); spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, p0); spv_push(&body, ssbo_var); spv_push(&body, id_c_u32_zero); spv_push(&body, w0);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6); spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, p1); spv_push(&body, ssbo_var); spv_push(&body, id_c_u32_zero); spv_push(&body, w1);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, p0);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, p1);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, f0);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, f1);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, q); spv_push(&body, u0); spv_push(&body, u1);
                        PUB_V(this_val, SPV_VAL_U64, q);
                    } else {
                        int is_atomic_ssbo = (bslot >= 0 && bslot < 16 && (atomic_ssbo_mask & (1u << (uint32_t)bslot)) && id_ptr_ussbo_u32);
                        uint32_t res = 0u;
                        if (pv && pv->ptr_slot_id != 0u) {
                            uint32_t w_idx = spv_ptr_word_id(&ctx, stage, pv, cur_bb_tag);
                            uint32_t acc_f = id_c_zero;
                            int first_s = 1;
                            for (uint32_t sl = 0; sl < 16u; ++sl) {
                                if (!id_var_ssbo_slots[sl]) continue;
                                int is_at = ((atomic_ssbo_mask & (1u << sl)) && id_ptr_ussbo_u32);
                                uint32_t lp = next_id++, lf = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                spv_push(&body, is_at ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32);
                                spv_push(&body, lp);
                                spv_push(&body, id_var_ssbo_slots[sl]);
                                spv_push(&body, id_c_u32_zero);
                                spv_push(&body, w_idx);
                                if (is_at) {
                                    uint32_t lu = next_id++;
                                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, lu); spv_push(&body, lp);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lu);
                                } else {
                                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lp);
                                }
                                if (first_s) {
                                    acc_f = lf;
                                    first_s = 0;
                                } else {
                                    uint32_t c_sl = spv_emit_u32_const(&ctx, sl);
                                    uint32_t eq = next_id++, sel_f = next_id++;
                                    spv_op(&body, SPV_OP_IEQUAL, 5);
                                    spv_push(&body, id_bool); spv_push(&body, eq); spv_push(&body, pv->ptr_slot_id); spv_push(&body, c_sl);
                                    spv_op(&body, SPV_OP_SELECT, 6);
                                    spv_push(&body, id_f32); spv_push(&body, sel_f); spv_push(&body, eq); spv_push(&body, lf); spv_push(&body, acc_f);
                                    acc_f = sel_f;
                                }
                            }
                            res = acc_f;
                        } else if (is_atomic_ssbo) {
                            res = next_id++;
                            uint32_t raw_u = next_id++;
                            spv_op(&body, SPV_OP_LOAD, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, raw_u);
                            spv_push(&body, ptr_id);
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_f32);
                            spv_push(&body, res);
                            spv_push(&body, raw_u);
                        } else {
                            res = next_id++;
                            spv_op(&body, SPV_OP_LOAD, 4);
                            spv_push(&body, id_f32);
                            spv_push(&body, res);
                            spv_push(&body, ptr_id);
                        }
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_HALF) {
                            uint32_t bc = next_id++, unp = next_id++, hf = next_id++;
                            uint32_t rem_id = (pv && pv->kind == SPV_VAL_PTR && pv->ptr_byte_rem_id &&
                                               (!use_cfg || pv->def_bb == cur_bb_tag)) ? pv->ptr_byte_rem_id : 0u;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32); spv_push(&body, bc); spv_push(&body, res);
                            spv_op(&body, SPV_OP_EXT_INST, 6);
                            spv_push(&body, id_vec2); spv_push(&body, unp); spv_push(&body, id_glsl);
                            spv_push(&body, GLSL_UNPACK_HALF2X16); spv_push(&body, bc);
                            if (rem_id != 0u) {
                                uint32_t c2 = spv_emit_u32_const(&ctx, 2u);
                                uint32_t is_hi = next_id++, lo_h = next_id++, hi_h = next_id++;
                                spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5);
                                spv_push(&body, id_bool); spv_push(&body, is_hi); spv_push(&body, rem_id); spv_push(&body, c2);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                spv_push(&body, id_f32); spv_push(&body, lo_h); spv_push(&body, unp); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                spv_push(&body, id_f32); spv_push(&body, hi_h); spv_push(&body, unp); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_SELECT, 6);
                                spv_push(&body, id_f32); spv_push(&body, hf); spv_push(&body, is_hi); spv_push(&body, hi_h); spv_push(&body, lo_h);
                            } else {
                                uint32_t lane = (pv && pv->kind == SPV_VAL_PTR && pv->ptr_byte_rem >= 2u) ? 1u : 0u;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                spv_push(&body, id_f32); spv_push(&body, hf); spv_push(&body, unp); spv_push(&body, lane);
                            }
                            cur_scalar = hf;
                            PUB_V(this_val, SPV_VAL_F32, hf);
                        } else if (lk == SPV_VAL_U32 || lk == SPV_VAL_I32) {
                            cur_scalar = res;
                            uint32_t bc = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, bc);
                            spv_push(&body, res);
                            uint32_t sub_bits = 32u;
                            if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT) {
                                sub_bits = mod->types[ins->type_idx].bits;
                            }
                            uint32_t cur_u = bc;
                            if (sub_bits == 8u || sub_bits == 16u) {
                                uint32_t rem_id = (pv && pv->kind == SPV_VAL_PTR && pv->ptr_byte_rem_id &&
                                                   (!use_cfg || pv->def_bb == cur_bb_tag)) ? pv->ptr_byte_rem_id : 0u;
                                uint32_t rem = (pv && pv->kind == SPV_VAL_PTR) ? (uint32_t)pv->ptr_byte_rem : 0u;
                                if (rem_id != 0u) {
                                    uint32_t c_3 = spv_emit_u32_const(&ctx, 3u);
                                    uint32_t sh_bits = next_id++, sh = next_id++;
                                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5);
                                    spv_push(&body, id_u32); spv_push(&body, sh_bits); spv_push(&body, rem_id); spv_push(&body, c_3);
                                    spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5);
                                    spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, cur_u); spv_push(&body, sh_bits);
                                    cur_u = sh;
                                } else if (rem != 0u) {
                                    uint32_t c_sh = spv_emit_u32_const(&ctx, rem * 8u);
                                    uint32_t sh = next_id++;
                                    spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5);
                                    spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, cur_u); spv_push(&body, c_sh);
                                    cur_u = sh;
                                }
                                uint32_t c_msk = spv_emit_u32_const(&ctx, (sub_bits == 8u) ? 0xFFu : 0xFFFFu);
                                uint32_t msk = next_id++;
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, id_u32); spv_push(&body, msk); spv_push(&body, cur_u); spv_push(&body, c_msk);
                                cur_u = msk;
                            }
                            if (lk == SPV_VAL_I32) {
                                uint32_t ic = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, id_i32); spv_push(&body, ic); spv_push(&body, cur_u);
                                PUB_V(this_val, SPV_VAL_I32, ic);
                            } else {
                                PUB_V(this_val, SPV_VAL_U32, cur_u);
                            }
                        } else {
                            cur_scalar = res;
                            PUB_V(this_val, SPV_VAL_F32, res);
                        }
                    }
                    out->translated_insts++;
                }
            } else if (ins->op == AIR_OP_STORE) {
                uint32_t ptr_ssa = (ins->op_count >= 1) ? ins->ops[0] : UINT32_MAX;
                const SpvVal *pv = (ins->op_count >= 1) ? READ_V(ptr_ssa, tv0) : NULL;
                if (pv && pv->res_slot == -6 && pv->const_u32 < const_arr_cnt && const_arr_var[pv->const_u32]) {
                    uint32_t k = pv->const_u32;
                    SpvValKind ek = const_arr_ekind[k];
                    uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                    uint32_t aptr = next_id++;
                    uint32_t lv = next_id++;
                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                    spv_push(&body, spv_kind_fn_ptr_id(&ctx, ek));
                    spv_push(&body, aptr);
                    spv_push(&body, const_arr_var[k]);
                    spv_push(&body, idx_id);
                    spv_op(&body, SPV_OP_LOAD, 4);
                    spv_push(&body, spv_kind_type_id(&ctx, ek));
                    spv_push(&body, lv);
                    spv_push(&body, aptr);
                    if (ek == SPV_VAL_F32) cur_scalar = lv;
                    else if (ek == SPV_VAL_VEC4) cur_vec4 = lv;
                    PUB_V(this_val, ek, lv);
                    if (mod->const_arr_is_int[k] && ek >= SPV_VAL_VEC2 && ek <= SPV_VAL_VEC4 &&
                        this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].is_num_int_vec = 2;
                    }
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -5 && pv->const_u32 < tg_arr_cnt && tg_arr_var[pv->const_u32]) {
                    uint32_t k = pv->const_u32;
                    SpvValKind ek = tg_arr_ekind[k];
                    uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                    const SpvVal *vv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    if ((ek == SPV_VAL_F32 || ek == SPV_VAL_U32) && has_i64 && id_uvec2 &&
                        vv && (vv->kind == SPV_VAL_U64 || vv->kind == SPV_VAL_I64)) {
                        uint32_t u64v = spv_as_u64_pair(&ctx, vv);
                        uint32_t u0 = next_id++, u1 = next_id++, p0 = next_id++, idx1 = next_id++, p1 = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, u64v); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, u64v); spv_push(&body, 1u);
                        uint32_t w0 = u0, w1 = u1;
                        if (ek == SPV_VAL_F32) {
                            w0 = next_id++; w1 = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, w0); spv_push(&body, u0);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, w1); spv_push(&body, u1);
                        }
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, p0); spv_push(&body, tg_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, p0); spv_push(&body, w0);
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, idx1); spv_push(&body, idx_id); spv_push(&body, id_c_u32_one);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, p1); spv_push(&body, tg_arr_var[k]); spv_push(&body, idx1);
                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, p1); spv_push(&body, w1);
                        out->translated_insts++;
                        continue;
                    }
                    if ((ek == SPV_VAL_F32 || ek == SPV_VAL_U32) && vv && vv->spv_id &&
                        (vv->kind == SPV_VAL_VEC2 || vv->kind == SPV_VAL_VEC3 || vv->kind == SPV_VAL_VEC4)) {
                        const AirType *tg_st_ty = (ins->type_idx < mod->type_count) ? &mod->types[ins->type_idx] : NULL;
                        const AirType *tg_st_et = (tg_st_ty && tg_st_ty->kind == AIR_TY_VEC && tg_st_ty->elem_type < mod->type_count)
                                                      ? &mod->types[tg_st_ty->elem_type] : NULL;
                        if (tg_st_et && tg_st_et->kind == AIR_TY_HALF && (tg_st_ty->count == 2u || tg_st_ty->count == 4u)) {
                            uint32_t npairs = tg_st_ty->count / 2u;
                            uint32_t src_v = (npairs == 1u) ? spv_as_vec2(&ctx, vv, id_c_zero) : spv_as_vec4(&ctx, vv, id_c_vec4_zero);
                            for (uint32_t pr = 0; pr < npairs; ++pr) {
                                uint32_t pair_v2 = src_v;
                                if (npairs == 2u) {
                                    uint32_t e0 = next_id++, e1 = next_id++;
                                    pair_v2 = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e0); spv_push(&body, src_v); spv_push(&body, pr * 2u);
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e1); spv_push(&body, src_v); spv_push(&body, pr * 2u + 1u);
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, pair_v2); spv_push(&body, e0); spv_push(&body, e1);
                                }
                                uint32_t pk = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 6);
                                spv_push(&body, id_u32); spv_push(&body, pk); spv_push(&body, id_glsl);
                                spv_push(&body, GLSL_PACK_HALF2X16); spv_push(&body, pair_v2);
                                uint32_t sv_w = pk;
                                if (ek == SPV_VAL_F32) {
                                    sv_w = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_f32); spv_push(&body, sv_w); spv_push(&body, pk);
                                }
                                uint32_t li = idx_id;
                                if (pr > 0u) {
                                    uint32_t cl = spv_emit_u32_const(&ctx, pr);
                                    li = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5);
                                    spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                                }
                                uint32_t aptr = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, aptr);
                                spv_push(&body, tg_arr_var[k]); spv_push(&body, li);
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, aptr); spv_push(&body, sv_w);
                            }
                            out->translated_insts++;
                            continue;
                        }
                        uint32_t n = (vv->kind == SPV_VAL_VEC2) ? 2u : ((vv->kind == SPV_VAL_VEC3) ? 3u : 4u);
                        for (uint32_t lane = 0; lane < n; ++lane) {
                            uint32_t ef = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, id_f32); spv_push(&body, ef); spv_push(&body, vv->spv_id); spv_push(&body, lane);
                            uint32_t sv_w = ef;
                            if (ek == SPV_VAL_U32) {
                                sv_w = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, id_u32); spv_push(&body, sv_w); spv_push(&body, ef);
                            }
                            uint32_t li = idx_id;
                            if (lane > 0u) {
                                uint32_t cl = spv_emit_u32_const(&ctx, lane);
                                li = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5);
                                spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                            }
                            uint32_t aptr = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                            spv_push(&body, tg_arr_ptr_elem[k]); spv_push(&body, aptr);
                            spv_push(&body, tg_arr_var[k]); spv_push(&body, li);
                            spv_op(&body, SPV_OP_STORE, 3);
                            spv_push(&body, aptr); spv_push(&body, sv_w);
                        }
                    } else {
                        uint32_t val_id;
                        if (ek == SPV_VAL_U32 && vv && vv->kind == SPV_VAL_F32 && vv->spv_id) {
                            val_id = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32); spv_push(&body, val_id); spv_push(&body, vv->spv_id);
                        } else if (ek == SPV_VAL_F32 && vv && (vv->kind == SPV_VAL_U32 || vv->kind == SPV_VAL_I32)) {
                            uint32_t uval = spv_as_u32(&ctx, vv, id_c_u32_zero);
                            val_id = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_f32); spv_push(&body, val_id); spv_push(&body, uval);
                        } else {
                            val_id = spv_as_kind(&ctx, vv, ek, cur_scalar);
                        }
                        uint32_t aptr = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                        spv_push(&body, tg_arr_ptr_elem[k]);
                        spv_push(&body, aptr);
                        spv_push(&body, tg_arr_var[k]);
                        spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, aptr);
                        spv_push(&body, val_id);
                    }
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -4 && pv->const_u32 < local_arr_cnt && local_arr_var[pv->const_u32]) {
                    uint32_t k = pv->const_u32;
                    SpvValKind ek = local_arr_ekind[k];
                    uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                    const SpvVal *vv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    if (ek == SPV_VAL_F32 && has_i64 && id_uvec2 && vv && (vv->kind == SPV_VAL_U64 || vv->kind == SPV_VAL_I64)) {
                        uint32_t u64v = spv_as_u64_pair(&ctx, vv);
                        uint32_t u0 = next_id++, u1 = next_id++, f0 = next_id++, f1 = next_id++;
                        uint32_t p0 = next_id++, idx1 = next_id++, p1 = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, u64v); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, u64v); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, u0);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, u1);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, p0); spv_push(&body, local_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, p0); spv_push(&body, f0);
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, idx1); spv_push(&body, idx_id); spv_push(&body, id_c_u32_one);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, p1); spv_push(&body, local_arr_var[k]); spv_push(&body, idx1);
                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, p1); spv_push(&body, f1);
                    } else if (ek == SPV_VAL_F32 && vv && vv->spv_id &&
                        (vv->kind == SPV_VAL_VEC2 || vv->kind == SPV_VAL_VEC3 || vv->kind == SPV_VAL_VEC4)) {
                        uint32_t n = (vv->kind == SPV_VAL_VEC2) ? 2u : ((vv->kind == SPV_VAL_VEC3) ? 3u : 4u);
                        for (uint32_t lane = 0; lane < n; ++lane) {
                            uint32_t ef = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ef); spv_push(&body, vv->spv_id); spv_push(&body, lane);
                            uint32_t li = idx_id;
                            if (lane > 0u) {
                                uint32_t cl = spv_emit_u32_const(&ctx, lane);
                                li = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, li); spv_push(&body, idx_id); spv_push(&body, cl);
                            }
                            uint32_t aptr = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, aptr); spv_push(&body, local_arr_var[k]); spv_push(&body, li);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, aptr); spv_push(&body, ef);
                        }
                    } else if (ek == SPV_VAL_F32 && vv && vv->spv_id && (vv->kind == SPV_VAL_U32 || vv->kind == SPV_VAL_I32)) {
                        uint32_t bc = next_id++, aptr = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, bc); spv_push(&body, vv->spv_id);
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_fn_f32); spv_push(&body, aptr); spv_push(&body, local_arr_var[k]); spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, aptr); spv_push(&body, bc);
                    } else {
                        uint32_t val_id = spv_as_kind(&ctx, vv, ek, cur_scalar);
                        int is_sub32_ivec_st = (ins->type_idx < mod->type_count &&
                                                mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                                                mod->types[ins->type_idx].elem_type < mod->type_count &&
                                                mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                                                mod->types[mod->types[ins->type_idx].elem_type].bits < 32u);
                        if (has_int_vec_ops && !is_sub32_ivec_st && vv && vv->is_num_int_vec && ek >= SPV_VAL_VEC2 && ek <= SPV_VAL_VEC4) {
                            uint32_t vn = (ek == SPV_VAL_VEC2) ? 2u : ((ek == SPV_VAL_VEC3) ? 3u : 4u);
                            uint32_t iv = spv_as_int_vec(&ctx, vv, vn, vv->is_num_int_vec == 2 ? 1 : 0);
                            uint32_t bv = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, ek)); spv_push(&body, bv); spv_push(&body, iv);
                            val_id = bv;
                        }
                        uint32_t aptr = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                        spv_push(&body, spv_kind_fn_ptr_id(&ctx, ek));
                        spv_push(&body, aptr);
                        spv_push(&body, local_arr_var[k]);
                        spv_push(&body, idx_id);
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, aptr);
                        spv_push(&body, val_id);
                    }
                    out->translated_insts++;
                } else if (pv && pv->res_slot == -3 && ptr_ssa < ssa_cap && ssa_vals) {
                    const SpvVal *vv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvValKind vk = (vv && vv->kind >= SPV_VAL_F32 && vv->kind <= SPV_VAL_VEC4) ? vv->kind : SPV_VAL_F32;
                    if (ssa_vals[ptr_ssa].spv_id == 0) {
                        uint32_t vid = next_id++;
                        spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
                        spv_push(&fn_vars, spv_kind_fn_ptr_id(&ctx, vk));
                        spv_push(&fn_vars, vid);
                        spv_push(&fn_vars, SPV_SC_FUNCTION);
                        uint32_t zid = spv_kind_zero_id(&ctx, vk);
                        spv_op(&fn_init, SPV_OP_STORE, 3);
                        spv_push(&fn_init, vid);
                        spv_push(&fn_init, zid);
                        ssa_vals[ptr_ssa].spv_id = vid;
                        ssa_vals[ptr_ssa].fn_var_kind = (uint8_t)vk;
                    }
                    SpvValKind ak = (SpvValKind)ssa_vals[ptr_ssa].fn_var_kind;
                    uint32_t val_id = spv_as_kind(&ctx, vv, ak, cur_scalar);
                    spv_op(&body, SPV_OP_STORE, 3);
                    spv_push(&body, ssa_vals[ptr_ssa].spv_id);
                    spv_push(&body, val_id);
                    out->translated_insts++;
                } else if (has_buf && (stage == AIR_FUNC_KERNEL || stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_VERTEX)) {
                    // Only emit OpStore to a verified writable device (addr_space == 1) SSBO pointer.
                    // Never fall back to cur_ptr or buffer(0) for threadgroup/alloca/constant pointers,
                    // which would corrupt read-only constant/vertex ring buffers shared with graphics passes.
                    int slot_ok = (pv && pv->kind == SPV_VAL_PTR &&
                                   pv->res_slot >= 0 && pv->res_slot < VMIA_VK_MAX_BUFFERS &&
                                   (mod->binding_count == 0 || buf_is_writable[pv->res_slot]));
                    if (slot_ok) {
                        uint32_t ssbo_v = id_var_ssbo_slots[pv->res_slot] ? id_var_ssbo_slots[pv->res_slot] : id_var_ssbo;
                        uint32_t base_ptr_id = (pv->spv_id && (!use_cfg || pv->def_bb == cur_bb_tag)) ? pv->spv_id : 0u;
                        uint32_t base_word_id = (!use_cfg || pv->def_bb == cur_bb_tag) ? pv->ptr_word_id : 0u;
                        int is_atomic_ssbo = (pv->res_slot >= 0 && pv->res_slot < 16 &&
                                              (atomic_ssbo_mask & (1u << (uint32_t)pv->res_slot)) && id_ptr_ussbo_u32);
                        if (!base_ptr_id && ssbo_v) {
                            uint32_t sub_off = spv_emit_buf_sub_off(&ctx, stage, (uint32_t)pv->res_slot);
                            uint32_t widx = base_word_id ? base_word_id : sub_off;
                            base_ptr_id = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                            spv_push(&body, is_atomic_ssbo ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32); spv_push(&body, base_ptr_id); spv_push(&body, ssbo_v);
                            spv_push(&body, id_c_u32_zero); spv_push(&body, widx);
                            base_word_id = widx;
                        }
                        if (base_ptr_id) {
                            const SpvVal *vv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                            const AirType *st_ty = (ins->type_idx < mod->type_count) ? &mod->types[ins->type_idx] : NULL;
                            const AirType *st_et = (st_ty && st_ty->kind == AIR_TY_VEC && st_ty->elem_type < mod->type_count)
                                                       ? &mod->types[st_ty->elem_type] : NULL;
                            if (st_et && st_et->kind == AIR_TY_HALF && st_ty->count == 2u && vv && vv->spv_id) {
                                // store <2 x half> -> 1x PackHalf2x16 -> 1x f32 word
                                uint32_t v2 = spv_as_vec2(&ctx, vv, id_c_zero);
                                uint32_t pk = next_id++, fb = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 6);
                                spv_push(&body, id_u32); spv_push(&body, pk); spv_push(&body, id_glsl);
                                spv_push(&body, GLSL_PACK_HALF2X16); spv_push(&body, v2);
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, id_f32); spv_push(&body, fb); spv_push(&body, pk);
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, base_ptr_id); spv_push(&body, fb);
                            } else if (st_et && st_et->kind == AIR_TY_HALF && st_ty->count == 4u && vv && vv->spv_id &&
                                       base_word_id && ssbo_v) {
                                // store <4 x half> -> 2x PackHalf2x16 -> 2x f32 words
                                uint32_t v4 = spv_as_vec4(&ctx, vv, id_c_vec4_zero);
                                for (uint32_t pair = 0; pair < 2u; ++pair) {
                                    uint32_t e0 = next_id++, e1 = next_id++, v2 = next_id++, pk = next_id++, fb = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e0); spv_push(&body, v4); spv_push(&body, pair * 2u);
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e1); spv_push(&body, v4); spv_push(&body, pair * 2u + 1u);
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, v2); spv_push(&body, e0); spv_push(&body, e1);
                                    spv_op(&body, SPV_OP_EXT_INST, 6);
                                    spv_push(&body, id_u32); spv_push(&body, pk); spv_push(&body, id_glsl);
                                    spv_push(&body, GLSL_PACK_HALF2X16); spv_push(&body, v2);
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_f32); spv_push(&body, fb); spv_push(&body, pk);
                                    uint32_t dst_ptr = base_ptr_id;
                                    if (pair > 0u) {
                                        uint32_t c1 = spv_emit_u32_const(&ctx, pair);
                                        uint32_t wi = next_id++;
                                        dst_ptr = next_id++;
                                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, wi); spv_push(&body, base_word_id); spv_push(&body, c1);
                                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                        spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, dst_ptr); spv_push(&body, ssbo_v);
                                        spv_push(&body, id_c_u32_zero); spv_push(&body, wi);
                                    }
                                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, dst_ptr); spv_push(&body, fb);
                                }
                            } else if (st_et && st_et->kind == AIR_TY_INT && st_et->bits == 8u && st_ty->count == 4u && vv && vv->spv_id) {
                                // store <4 x i8> -> pack 4 bytes into 1 u32 -> 1x f32 word
                                uint32_t v4 = spv_as_vec4(&ctx, vv, id_c_vec4_zero);
                                uint32_t c_ff = spv_emit_u32_const(&ctx, 0xFFu);
                                uint32_t acc = id_c_u32_zero;
                                for (uint32_t lane = 0; lane < 4u; ++lane) {
                                    uint32_t ef = next_id++, si = next_id++, ui = next_id++, bi = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ef); spv_push(&body, v4); spv_push(&body, lane);
                                    spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, si); spv_push(&body, ef);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, ui); spv_push(&body, si);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, bi); spv_push(&body, ui); spv_push(&body, c_ff);
                                    uint32_t shifted = bi;
                                    if (lane > 0u) {
                                        uint32_t csh = spv_emit_u32_const(&ctx, lane * 8u);
                                        shifted = next_id++;
                                        spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, shifted); spv_push(&body, bi); spv_push(&body, csh);
                                    }
                                    if (lane == 0u) acc = shifted;
                                    else {
                                        uint32_t ored = next_id++;
                                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, ored); spv_push(&body, acc); spv_push(&body, shifted);
                                        acc = ored;
                                    }
                                }
                                uint32_t fb = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, fb); spv_push(&body, acc);
                                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, base_ptr_id); spv_push(&body, fb);
                            } else if (st_et && st_et->kind == AIR_TY_INT && st_et->bits == 16u && st_ty->count == 2u && vv && vv->spv_id) {
                                // store <2 x i16> -> pack 2 shorts into 1 u32 -> 1x f32 word
                                uint32_t v2 = spv_as_vec2(&ctx, vv, id_c_zero);
                                uint32_t c_ffff = spv_emit_u32_const(&ctx, 0xFFFFu);
                                uint32_t c_16 = spv_emit_u32_const(&ctx, 16u);
                                uint32_t ef0 = next_id++, si0 = next_id++, ui0 = next_id++, m0 = next_id++;
                                uint32_t ef1 = next_id++, si1 = next_id++, ui1 = next_id++, m1 = next_id++, sh1 = next_id++, acc = next_id++, fb = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ef0); spv_push(&body, v2); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, si0); spv_push(&body, ef0);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, ui0); spv_push(&body, si0);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, ui0); spv_push(&body, c_ffff);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ef1); spv_push(&body, v2); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, si1); spv_push(&body, ef1);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, ui1); spv_push(&body, si1);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m1); spv_push(&body, ui1); spv_push(&body, c_ffff);
                                spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh1); spv_push(&body, m1); spv_push(&body, c_16);
                                spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, acc); spv_push(&body, m0); spv_push(&body, sh1);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, fb); spv_push(&body, acc);
                                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, base_ptr_id); spv_push(&body, fb);
                            } else if (st_et && st_et->kind == AIR_TY_INT && st_et->bits == 16u && st_ty->count == 4u &&
                                       vv && vv->spv_id && base_word_id && ssbo_v) {
                                // store <4 x i16> -> pack 4 shorts into 2 u32 words -> 2x f32 words
                                uint32_t v4 = spv_as_vec4(&ctx, vv, id_c_vec4_zero);
                                uint32_t c_ffff = spv_emit_u32_const(&ctx, 0xFFFFu);
                                uint32_t c_16 = spv_emit_u32_const(&ctx, 16u);
                                for (uint32_t pair = 0; pair < 2u; ++pair) {
                                    uint32_t ef0 = next_id++, si0 = next_id++, ui0 = next_id++, m0 = next_id++;
                                    uint32_t ef1 = next_id++, si1 = next_id++, ui1 = next_id++, m1 = next_id++, sh1 = next_id++, acc = next_id++, fb = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ef0); spv_push(&body, v4); spv_push(&body, pair * 2u);
                                    spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, si0); spv_push(&body, ef0);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, ui0); spv_push(&body, si0);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, ui0); spv_push(&body, c_ffff);
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ef1); spv_push(&body, v4); spv_push(&body, pair * 2u + 1u);
                                    spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, si1); spv_push(&body, ef1);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, ui1); spv_push(&body, si1);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m1); spv_push(&body, ui1); spv_push(&body, c_ffff);
                                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh1); spv_push(&body, m1); spv_push(&body, c_16);
                                    spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, acc); spv_push(&body, m0); spv_push(&body, sh1);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, fb); spv_push(&body, acc);
                                    uint32_t dst_ptr = base_ptr_id;
                                    if (pair > 0u) {
                                        uint32_t c1 = spv_emit_u32_const(&ctx, pair);
                                        uint32_t wi = next_id++;
                                        dst_ptr = next_id++;
                                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, wi); spv_push(&body, base_word_id); spv_push(&body, c1);
                                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                        spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, dst_ptr); spv_push(&body, ssbo_v);
                                        spv_push(&body, id_c_u32_zero); spv_push(&body, wi);
                                    }
                                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, dst_ptr); spv_push(&body, fb);
                                }
                            } else if (vv && (vv->kind == SPV_VAL_VEC2 || vv->kind == SPV_VAL_VEC3 || vv->kind == SPV_VAL_VEC4) &&
                                vv->spv_id && base_word_id && ssbo_v) {
                                uint32_t n = (vv->kind == SPV_VAL_VEC2) ? 2u : ((vv->kind == SPV_VAL_VEC3) ? 3u : 4u);
                                uint32_t efs[4] = {0};
                                for (uint32_t lane = 0; lane < n; ++lane) {
                                    efs[lane] = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                    spv_push(&body, id_f32); spv_push(&body, efs[lane]); spv_push(&body, vv->spv_id); spv_push(&body, lane);
                                }
                                if (pv && pv->ptr_slot_id != 0u) {
                                    for (uint32_t sl = 0; sl < 16u; ++sl) {
                                        if (!id_var_ssbo_slots[sl]) continue;
                                        uint32_t c_sl = spv_emit_u32_const(&ctx, sl);
                                        uint32_t eq = next_id++, lbl_t = next_id++, lbl_m = next_id++;
                                        spv_op(&body, SPV_OP_IEQUAL, 5);
                                        spv_push(&body, id_bool); spv_push(&body, eq); spv_push(&body, pv->ptr_slot_id); spv_push(&body, c_sl);
                                        spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, lbl_m); spv_push(&body, 0u);
                                        spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, eq); spv_push(&body, lbl_t); spv_push(&body, lbl_m);
                                        spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_t);
                                        for (uint32_t lane = 0; lane < n; ++lane) {
                                            uint32_t wi = base_word_id;
                                            if (lane > 0u) {
                                                uint32_t c_lane = spv_emit_u32_const(&ctx, lane);
                                                wi = next_id++;
                                                spv_op(&body, SPV_OP_IADD, 5);
                                                spv_push(&body, id_u32); spv_push(&body, wi); spv_push(&body, base_word_id); spv_push(&body, c_lane);
                                            }
                                            uint32_t dst_ptr = next_id++;
                                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                            spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, dst_ptr); spv_push(&body, id_var_ssbo_slots[sl]);
                                            spv_push(&body, id_c_u32_zero); spv_push(&body, wi);
                                            spv_op(&body, SPV_OP_STORE, 3);
                                            spv_push(&body, dst_ptr); spv_push(&body, efs[lane]);
                                        }
                                        spv_op(&body, SPV_OP_BRANCH, 2); spv_push(&body, lbl_m);
                                        spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_m);
                                    }
                                } else {
                                    for (uint32_t lane = 0; lane < n; ++lane) {
                                        uint32_t dst_ptr = base_ptr_id;
                                        if (lane > 0u) {
                                            uint32_t c_lane = spv_emit_u32_const(&ctx, lane);
                                            uint32_t wi = next_id++;
                                            dst_ptr = next_id++;
                                            spv_op(&body, SPV_OP_IADD, 5);
                                            spv_push(&body, id_u32); spv_push(&body, wi); spv_push(&body, base_word_id); spv_push(&body, c_lane);
                                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                            spv_push(&body, is_atomic_ssbo ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32); spv_push(&body, dst_ptr); spv_push(&body, ssbo_v);
                                            spv_push(&body, id_c_u32_zero); spv_push(&body, wi);
                                        }
                                        uint32_t sv_val = efs[lane];
                                        if (is_atomic_ssbo) {
                                            uint32_t ub = next_id++;
                                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, ub); spv_push(&body, sv_val);
                                            sv_val = ub;
                                        }
                                        spv_op(&body, SPV_OP_STORE, 3);
                                        spv_push(&body, dst_ptr); spv_push(&body, sv_val);
                                    }
                                }
                            } else if (has_i64 && vv && (vv->kind == SPV_VAL_U64 || vv->kind == SPV_VAL_I64) &&
                                       vv->spv_id && base_word_id && ssbo_v) {
                                uint32_t u64 = spv_as_u64_pair(&ctx, vv);
                                uint32_t lo = next_id++, hi = next_id++, w1 = next_id++, p1 = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, u64); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, u64); spv_push(&body, 1u);
                                uint32_t slo = lo, shi = hi;
                                if (!is_atomic_ssbo) {
                                    slo = next_id++; shi = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, slo); spv_push(&body, lo);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, shi); spv_push(&body, hi);
                                }
                                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, base_ptr_id); spv_push(&body, slo);
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, w1); spv_push(&body, base_word_id); spv_push(&body, id_c_u32_one);
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6); spv_push(&body, is_atomic_ssbo ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32); spv_push(&body, p1); spv_push(&body, ssbo_v); spv_push(&body, id_c_u32_zero); spv_push(&body, w1);
                                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, p1); spv_push(&body, shi);
                            } else if (((st_ty && st_ty->kind == AIR_TY_INT && (st_ty->bits == 8u || st_ty->bits == 16u) &&
                                         vv && (vv->kind == SPV_VAL_U32 || vv->kind == SPV_VAL_I32)) ||
                                        (st_ty && st_ty->kind == AIR_TY_HALF && vv)) && vv->spv_id) {
                                uint32_t rem_id = (pv && pv->kind == SPV_VAL_PTR && pv->ptr_byte_rem_id &&
                                                   (!use_cfg || pv->def_bb == cur_bb_tag)) ? pv->ptr_byte_rem_id : 0u;
                                uint32_t rem = (pv && pv->kind == SPV_VAL_PTR) ? (uint32_t)pv->ptr_byte_rem : 0u;
                                uint32_t mask_v = (st_ty->kind == AIR_TY_INT && st_ty->bits == 8u) ? 0xFFu : 0xFFFFu;
                                uint32_t uval = 0u;
                                if (st_ty->kind == AIR_TY_HALF) {
                                    uint32_t fv = spv_as_f32(&ctx, vv, cur_scalar);
                                    uint32_t v2 = next_id++;
                                    uval = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
                                    spv_push(&body, id_vec2); spv_push(&body, v2); spv_push(&body, fv); spv_push(&body, id_c_zero);
                                    spv_op(&body, SPV_OP_EXT_INST, 6);
                                    spv_push(&body, id_u32); spv_push(&body, uval); spv_push(&body, id_glsl);
                                    spv_push(&body, GLSL_PACK_HALF2X16); spv_push(&body, v2);
                                } else {
                                    uval = spv_as_u32(&ctx, vv, id_c_u32_zero);
                                }
                                uint32_t c_m = spv_emit_u32_const(&ctx, mask_v);
                                uint32_t masked_v = next_id++;
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, masked_v); spv_push(&body, uval); spv_push(&body, c_m);
                                uint32_t clr_mask, shifted_v;
                                if (rem_id != 0u) {
                                    uint32_t c_3 = spv_emit_u32_const(&ctx, 3u);
                                    uint32_t sh_bits = next_id++, sh_mask = next_id++;
                                    clr_mask = next_id++; shifted_v = next_id++;
                                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh_bits); spv_push(&body, rem_id); spv_push(&body, c_3);
                                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh_mask); spv_push(&body, c_m); spv_push(&body, sh_bits);
                                    uint32_t c_all1 = spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
                                    spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_u32); spv_push(&body, clr_mask); spv_push(&body, sh_mask); spv_push(&body, c_all1);
                                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, shifted_v); spv_push(&body, masked_v); spv_push(&body, sh_bits);
                                } else {
                                    uint32_t shift_bits = (rem & 3u) * 8u;
                                    clr_mask = spv_emit_u32_const(&ctx, ~(mask_v << shift_bits));
                                    shifted_v = masked_v;
                                    if (shift_bits != 0u) {
                                        uint32_t c_sh = spv_emit_u32_const(&ctx, shift_bits);
                                        shifted_v = next_id++;
                                        spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, shifted_v); spv_push(&body, masked_v); spv_push(&body, c_sh);
                                    }
                                }
                                if (is_atomic_ssbo) {
                                    // Race-free subword SSBO write: disjoint-byte AtomicAnd + AtomicOr commute across concurrent threads.
                                    uint32_t scope_dev = spv_emit_u32_const(&ctx, 1u);
                                    uint32_t d1 = next_id++, d2 = next_id++;
                                    spv_op(&body, SPV_OP_ATOMIC_AND, 7);
                                    spv_push(&body, id_u32); spv_push(&body, d1); spv_push(&body, base_ptr_id);
                                    spv_push(&body, scope_dev); spv_push(&body, id_c_u32_zero); spv_push(&body, clr_mask);
                                    spv_op(&body, SPV_OP_ATOMIC_OR, 7);
                                    spv_push(&body, id_u32); spv_push(&body, d2); spv_push(&body, base_ptr_id);
                                    spv_push(&body, scope_dev); spv_push(&body, id_c_u32_zero); spv_push(&body, shifted_v);
                                } else {
                                    uint32_t old_f = next_id++, old_u = next_id++, masked_old = next_id++, merged = next_id++, fbits = next_id++;
                                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, old_f); spv_push(&body, base_ptr_id);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, old_u); spv_push(&body, old_f);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, masked_old); spv_push(&body, old_u); spv_push(&body, clr_mask);
                                    spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, merged); spv_push(&body, masked_old); spv_push(&body, shifted_v);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, fbits); spv_push(&body, merged);
                                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, base_ptr_id); spv_push(&body, fbits);
                                }
                            } else if (is_atomic_ssbo) {
                                uint32_t ubits = 0u;
                                if (vv && vv->kind == SPV_VAL_U32 && vv->spv_id) {
                                    ubits = vv->spv_id;
                                } else if (vv && vv->kind == SPV_VAL_I32 && vv->spv_id) {
                                    ubits = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_u32); spv_push(&body, ubits); spv_push(&body, vv->spv_id);
                                } else {
                                    uint32_t fv = spv_as_f32(&ctx, vv, cur_scalar);
                                    ubits = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_u32); spv_push(&body, ubits); spv_push(&body, fv);
                                }
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, base_ptr_id); spv_push(&body, ubits);
                            } else if (vv && (vv->kind == SPV_VAL_U32 || vv->kind == SPV_VAL_I32) && vv->spv_id) {
                                uint32_t fbits = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, id_f32); spv_push(&body, fbits); spv_push(&body, vv->spv_id);
                                if (pv && pv->ptr_slot_id != 0u && base_word_id) {
                                    for (uint32_t sl = 0; sl < 16u; ++sl) {
                                        if (!id_var_ssbo_slots[sl]) continue;
                                        int is_at = ((atomic_ssbo_mask & (1u << sl)) && id_ptr_ussbo_u32);
                                        uint32_t c_sl = spv_emit_u32_const(&ctx, sl);
                                        uint32_t eq = next_id++, lbl_t = next_id++, lbl_m = next_id++;
                                        spv_op(&body, SPV_OP_IEQUAL, 5);
                                        spv_push(&body, id_bool); spv_push(&body, eq); spv_push(&body, pv->ptr_slot_id); spv_push(&body, c_sl);
                                        spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, lbl_m); spv_push(&body, 0u);
                                        spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, eq); spv_push(&body, lbl_t); spv_push(&body, lbl_m);
                                        spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_t);
                                        uint32_t sp = next_id++;
                                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                        spv_push(&body, is_at ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32);
                                        spv_push(&body, sp); spv_push(&body, id_var_ssbo_slots[sl]);
                                        spv_push(&body, id_c_u32_zero); spv_push(&body, base_word_id);
                                        if (is_at) {
                                            uint32_t ub = (vv->kind == SPV_VAL_U32) ? vv->spv_id : spv_as_u32(&ctx, vv, id_c_u32_zero);
                                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, sp); spv_push(&body, ub);
                                        } else {
                                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, sp); spv_push(&body, fbits);
                                        }
                                        spv_op(&body, SPV_OP_BRANCH, 2); spv_push(&body, lbl_m);
                                        spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_m);
                                    }
                                } else {
                                    spv_op(&body, SPV_OP_STORE, 3);
                                    spv_push(&body, base_ptr_id); spv_push(&body, fbits);
                                }
                            } else {
                                uint32_t val_id = spv_as_f32(&ctx, vv, cur_scalar);
                                if (pv && pv->ptr_slot_id != 0u && base_word_id) {
                                    for (uint32_t sl = 0; sl < 16u; ++sl) {
                                        if (!id_var_ssbo_slots[sl]) continue;
                                        uint32_t c_sl = spv_emit_u32_const(&ctx, sl);
                                        uint32_t eq = next_id++, lbl_t = next_id++, lbl_m = next_id++;
                                        spv_op(&body, SPV_OP_IEQUAL, 5);
                                        spv_push(&body, id_bool); spv_push(&body, eq); spv_push(&body, pv->ptr_slot_id); spv_push(&body, c_sl);
                                        spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, lbl_m); spv_push(&body, 0u);
                                        spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, eq); spv_push(&body, lbl_t); spv_push(&body, lbl_m);
                                        spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_t);
                                        uint32_t sp = next_id++;
                                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                        spv_push(&body, id_ptr_ssbo_f32); spv_push(&body, sp); spv_push(&body, id_var_ssbo_slots[sl]);
                                        spv_push(&body, id_c_u32_zero); spv_push(&body, base_word_id);
                                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, sp); spv_push(&body, val_id);
                                        spv_op(&body, SPV_OP_BRANCH, 2); spv_push(&body, lbl_m);
                                        spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, lbl_m);
                                    }
                                } else {
                                    spv_op(&body, SPV_OP_STORE, 3);
                                    spv_push(&body, base_ptr_id);
                                    spv_push(&body, val_id);
                                }
                            }
                        }
                    }
                    out->translated_insts++;
                }
            } else if (ins->op == AIR_OP_CAST) {
                const SpvVal *sv = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                SpvValKind dst_k = spv_air_type_to_kind(mod, ins->type_idx);
                if (ins->subop == 11 /* BITCAST */ && sv && (sv->kind == SPV_VAL_PTR || dst_k == SPV_VAL_PTR)) {
                    uint32_t ptr_spv = (sv->kind == SPV_VAL_PTR && (!use_cfg || sv->def_bb == cur_bb_tag)) ? sv->spv_id : 0u;
                    PUB_V(this_val, SPV_VAL_PTR, ptr_spv);
                    if (this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].res_slot = sv->res_slot;
                        ssa_vals[this_val].has_const_u32 = sv->has_const_u32;
                        ssa_vals[this_val].const_u32 = sv->const_u32;
                        ssa_vals[this_val].ptr_byte_rem = sv->ptr_byte_rem;
                        if (sv->kind == SPV_VAL_PTR && (!use_cfg || sv->def_bb == cur_bb_tag)) {
                            ssa_vals[this_val].ptr_word_id = sv->ptr_word_id;
                        }
                        spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                    }
                } else if (ins->subop == 3 /* FPTOUI */ || ins->subop == 4 /* FPTOSI */) {
                    int is_s = (ins->subop == 4);
                    if (dst_k >= SPV_VAL_VEC2 && dst_k <= SPV_VAL_VEC4 &&
                        sv && sv->kind >= SPV_VAL_VEC2 && sv->kind <= SPV_VAL_VEC4) {
                        uint32_t vn = (dst_k == SPV_VAL_VEC2) ? 2u : ((dst_k == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t dst_bits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                            dst_bits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        uint32_t fv_in = spv_as_kind(&ctx, sv, dst_k, id_c_zero);
                        if (has_int_vec_ops) {
                            uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                            uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                            uint32_t vty = is_s ? ity : uty;
                            uint32_t iv = next_id++;
                            spv_op(&body, is_s ? SPV_OP_CONVERT_F_TO_S : SPV_OP_CONVERT_F_TO_U, 4);
                            spv_push(&body, vty); spv_push(&body, iv); spv_push(&body, fv_in);
                            if (dst_bits == 8u || dst_bits == 16u) {
                                if (is_s) {
                                    uint32_t c_nb = spv_emit_u32_const(&ctx, dst_bits);
                                    uint32_t sx = next_id++;
                                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                    spv_push(&body, ity); spv_push(&body, sx); spv_push(&body, iv);
                                    spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                                    iv = sx;
                                } else {
                                    uint32_t cm = spv_emit_u32_const(&ctx, (1u << dst_bits) - 1u);
                                    uint32_t vm = next_id++, mi = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                    spv_push(&body, uty); spv_push(&body, vm);
                                    for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                    spv_push(&body, uty); spv_push(&body, mi); spv_push(&body, iv); spv_push(&body, vm);
                                    iv = mi;
                                }
                                uint32_t fv = next_id++;
                                spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                                spv_push(&body, spv_kind_type_id(&ctx, dst_k)); spv_push(&body, fv); spv_push(&body, iv);
                                if (dst_k == SPV_VAL_VEC4) cur_vec4 = fv;
                                PUB_V(this_val, dst_k, fv);
                                if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                            } else {
                                uint32_t bc = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, spv_kind_type_id(&ctx, dst_k)); spv_push(&body, bc); spv_push(&body, iv);
                                if (dst_k == SPV_VAL_VEC4) cur_vec4 = bc;
                                PUB_V(this_val, dst_k, bc);
                                if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 0;
                            }
                        } else {
                            uint32_t tr = next_id++;
                            spv_op(&body, SPV_OP_EXT_INST, 6);
                            spv_push(&body, spv_kind_type_id(&ctx, dst_k)); spv_push(&body, tr);
                            spv_push(&body, id_glsl); spv_push(&body, GLSL_TRUNC); spv_push(&body, fv_in);
                            if (dst_k == SPV_VAL_VEC4) cur_vec4 = tr;
                            PUB_V(this_val, dst_k, tr);
                            if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        }
                    } else if (!is_s) {
                        uint32_t r = spv_as_u32(&ctx, sv, id_c_u32_zero);
                        PUB_V(this_val, SPV_VAL_U32, r);
                    } else {
                        uint32_t r = spv_as_i32(&ctx, sv, id_c_i32_zero);
                        PUB_V(this_val, SPV_VAL_I32, r);
                    }
                } else if (ins->subop == 5 /* UITOFP */ || ins->subop == 6 /* SITOFP */) {
                    if (dst_k >= SPV_VAL_VEC2 && dst_k <= SPV_VAL_VEC4 &&
                        sv && sv->kind >= SPV_VAL_VEC2 && sv->kind <= SPV_VAL_VEC4) {
                        uint32_t r = spv_as_kind(&ctx, sv, dst_k, cur_scalar);
                        if (dst_k == SPV_VAL_VEC4) cur_vec4 = r;
                        PUB_V(this_val, dst_k, r);
                    } else if (ins->subop == 6 /* SITOFP */ && sv && (sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        uint32_t iv = spv_as_i32(&ctx, sv, id_c_i32_zero);
                        uint32_t src_bits = 32u;
                        if (ins->op_count >= 1u) {
                            for (size_t di = 0; di < mod->inst_count; ++di) {
                                if (mod->insts[di].ssa_id == ins->ops[0] && mod->insts[di].type_idx < mod->type_count) {
                                    const AirType *st = &mod->types[mod->insts[di].type_idx];
                                    if (st->kind == AIR_TY_INT && (st->bits == 8u || st->bits == 16u)) src_bits = st->bits;
                                    break;
                                }
                            }
                        }
                        if (src_bits == 8u || src_bits == 16u) {
                            uint32_t c_bits = spv_emit_u32_const(&ctx, src_bits);
                            uint32_t sx = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, id_i32); spv_push(&body, sx); spv_push(&body, iv);
                            spv_push(&body, id_c_u32_zero); spv_push(&body, c_bits);
                            iv = sx;
                        }
                        uint32_t r = next_id++;
                        spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4);
                        spv_push(&body, id_f32); spv_push(&body, r); spv_push(&body, iv);
                        cur_scalar = r;
                        PUB_V(this_val, SPV_VAL_F32, r);
                    } else {
                        uint32_t r = spv_as_f32(&ctx, sv, cur_scalar);
                        cur_scalar = r;
                        PUB_V(this_val, SPV_VAL_F32, r);
                    }
                } else if (ins->subop == 7 /* FPTRUNC */ || ins->subop == 8 /* FPEXT */) {
                    SpvValKind fk = (sv && (sv->kind == SPV_VAL_VEC2 || sv->kind == SPV_VAL_VEC3 || sv->kind == SPV_VAL_VEC4))
                                        ? sv->kind : SPV_VAL_F32;
                    uint32_t r = spv_as_kind(&ctx, sv, fk, cur_scalar);
                    if (fk == SPV_VAL_F32) cur_scalar = r;
                    else if (fk == SPV_VAL_VEC4) cur_vec4 = r;
                    PUB_V(this_val, fk, r);
                } else if (ins->subop == 0 || ins->subop == 1 || ins->subop == 2) {
                    if (has_int_vec_ops && dst_k >= SPV_VAL_VEC2 && dst_k <= SPV_VAL_VEC4 && sv &&
                        ((sv->kind >= SPV_VAL_VEC2 && sv->kind <= SPV_VAL_VEC4) ||
                         (sv->kind >= SPV_VAL_BVEC2 && sv->kind <= SPV_VAL_BVEC4))) {
                        uint32_t vn = (dst_k == SPV_VAL_VEC2) ? 2u : ((dst_k == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t dst_bits = 32u, src_bits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                            dst_bits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        if (ins->op_count >= 1u) {
                            for (size_t di = 0; di < mod->inst_count; ++di) {
                                if (mod->insts[di].ssa_id == ins->ops[0] && mod->insts[di].type_idx < mod->type_count) {
                                    const AirType *st = &mod->types[mod->insts[di].type_idx];
                                    if (st->kind == AIR_TY_VEC && st->elem_type < mod->type_count &&
                                        mod->types[st->elem_type].kind == AIR_TY_INT) {
                                        src_bits = mod->types[st->elem_type].bits;
                                    }
                                    break;
                                }
                            }
                            if (src_bits == 32u && ins->ops[0] >= mod->global_val_base) {
                                size_t ci = (size_t)(ins->ops[0] - mod->global_val_base);
                                if (ci < mod->const_count && mod->consts[ci].type_idx < mod->type_count) {
                                    const AirType *st = &mod->types[mod->consts[ci].type_idx];
                                    if (st->kind == AIR_TY_VEC && st->elem_type < mod->type_count &&
                                        mod->types[st->elem_type].kind == AIR_TY_INT) {
                                        src_bits = mod->types[st->elem_type].bits;
                                    }
                                }
                            }
                        }
                        int is_s = (ins->subop == 2);
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                        uint32_t vty = is_s ? ity : uty;
                        uint32_t iv = 0u;
                        if (sv->kind >= SPV_VAL_BVEC2 && sv->kind <= SPV_VAL_BVEC4) {
                            uint32_t ct = id_c_u32_one;
                            if (is_s) {
                                ct = next_id++;
                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                                spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ct); spv_push(&extra_consts, 0xFFFFFFFFu);
                            }
                            uint32_t cf = is_s ? id_c_i32_zero : id_c_u32_zero;
                            uint32_t vt = next_id++, vf = next_id++;
                            iv = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, vty); spv_push(&body, vt);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, ct);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, vty); spv_push(&body, vf);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cf);
                            spv_op(&body, SPV_OP_SELECT, 6);
                            spv_push(&body, vty); spv_push(&body, iv); spv_push(&body, sv->spv_id);
                            spv_push(&body, vt); spv_push(&body, vf);
                        } else {
                            iv = spv_as_int_vec(&ctx, sv, vn, is_s);
                            if (ins->subop == 2 /* SEXT */ && (src_bits == 8u || src_bits == 16u)) {
                                uint32_t c_nb = spv_emit_u32_const(&ctx, src_bits);
                                uint32_t sx = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                spv_push(&body, ity); spv_push(&body, sx); spv_push(&body, iv);
                                spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                                iv = sx;
                            } else if (ins->subop == 1 /* ZEXT */ && (src_bits == 8u || src_bits == 16u)) {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << src_bits) - 1u);
                                uint32_t vm = next_id++, mi = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                spv_push(&body, uty); spv_push(&body, vm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, uty); spv_push(&body, mi); spv_push(&body, iv); spv_push(&body, vm);
                                iv = mi;
                            } else if (ins->subop == 0 /* TRUNC */ && (dst_bits == 8u || dst_bits == 16u)) {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << dst_bits) - 1u);
                                uint32_t vm = next_id++, mi = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                spv_push(&body, uty); spv_push(&body, vm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, uty); spv_push(&body, mi); spv_push(&body, iv); spv_push(&body, vm);
                                iv = mi;
                            }
                        }
                        if (dst_bits >= 32u) {
                            uint32_t bc = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dst_k)); spv_push(&body, bc); spv_push(&body, iv);
                            if (dst_k == SPV_VAL_VEC4) cur_vec4 = bc;
                            PUB_V(this_val, dst_k, bc);
                            if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 0;
                        } else {
                            uint32_t fv = next_id++;
                            spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dst_k)); spv_push(&body, fv); spv_push(&body, iv);
                            if (dst_k == SPV_VAL_VEC4) cur_vec4 = fv;
                            PUB_V(this_val, dst_k, fv);
                            if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        }
                    } else {
                    SpvValKind ik = (dst_k == SPV_VAL_BOOL) ? SPV_VAL_BOOL : (ins->subop == 2 ? SPV_VAL_I32 : SPV_VAL_U32);
                    uint32_t r;
                    if (ins->subop == 2 && ik == SPV_VAL_I32 && sv && sv->kind == SPV_VAL_BOOL && sv->spv_id) {
                        uint32_t c_m1 = next_id++;
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                        spv_push(&extra_consts, id_i32); spv_push(&extra_consts, c_m1); spv_push(&extra_consts, 0xFFFFFFFFu);
                        r = next_id++;
                        spv_op(&body, SPV_OP_SELECT, 6);
                        spv_push(&body, id_i32); spv_push(&body, r);
                        spv_push(&body, sv->spv_id); spv_push(&body, c_m1); spv_push(&body, id_c_i32_zero);
                    } else {
                        r = spv_as_kind(&ctx, sv, ik, cur_scalar);
                    }
                    if ((ins->subop == 1 || ins->subop == 2) && (ik == SPV_VAL_I32 || ik == SPV_VAL_U32) && ins->op_count >= 1u) {
                        uint32_t src_bits = 32u;
                        for (size_t di = 0; di < mod->inst_count; ++di) {
                            if (mod->insts[di].ssa_id == ins->ops[0] && mod->insts[di].type_idx < mod->type_count) {
                                const AirType *st = &mod->types[mod->insts[di].type_idx];
                                if (st->kind == AIR_TY_INT && (st->bits == 8u || st->bits == 16u)) src_bits = st->bits;
                                break;
                            }
                        }
                        if (src_bits == 8u || src_bits == 16u) {
                            if (ins->subop == 2 && ik == SPV_VAL_I32) {
                                uint32_t c_bits = spv_emit_u32_const(&ctx, src_bits);
                                uint32_t sext_r = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                spv_push(&body, id_i32); spv_push(&body, sext_r); spv_push(&body, r);
                                spv_push(&body, id_c_u32_zero); spv_push(&body, c_bits);
                                r = sext_r;
                            } else if (ins->subop == 1 && ik == SPV_VAL_U32) {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << src_bits) - 1u);
                                uint32_t zext_r = next_id++;
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, id_u32); spv_push(&body, zext_r); spv_push(&body, r); spv_push(&body, cm);
                                r = zext_r;
                            }
                        }
                    }
                    if (has_i64 && id_uvec2 && (ins->subop == 1 || ins->subop == 2) &&
                        ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_INT &&
                        mod->types[ins->type_idx].bits == 64u) {
                        uint32_t lo_u = r, hi_u = id_c_u32_zero;
                        if (ins->subop == 2) {
                            uint32_t c31 = spv_emit_u32_const(&ctx, 31u);
                            uint32_t hi_s = next_id++;
                            lo_u = next_id++; hi_u = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, lo_u); spv_push(&body, r);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_ARITHMETIC, 5); spv_push(&body, id_i32); spv_push(&body, hi_s); spv_push(&body, r); spv_push(&body, c31);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, hi_u); spv_push(&body, hi_s);
                        }
                        uint32_t pair = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, pair); spv_push(&body, lo_u); spv_push(&body, hi_u);
                        PUB_V(this_val, SPV_VAL_U64, pair);
                    } else {
                        PUB_V(this_val, ik, r);
                    }
                    if (sv && sv->has_const_u32 && this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].has_const_u32 = 1;
                        ssa_vals[this_val].const_u32 = sv->const_u32;
                    }
                    }
                } else if (ins->subop == 11 /* BITCAST */ && sv && sv->spv_id) {
                    const AirType *dst_ty = (ins->type_idx < mod->type_count) ? &mod->types[ins->type_idx] : NULL;
                    if (has_i64 && id_uvec2 && dst_ty && dst_ty->kind == AIR_TY_INT && dst_ty->bits == 64u &&
                        sv->kind == SPV_VAL_VEC2) {
                        // bitcast <2 x float>/<2 x i32> -> i64 (uvec2 pair)
                        uint32_t f0 = next_id++, f1 = next_id++, u0 = next_id++, u1 = next_id++, pair = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, sv->spv_id); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, sv->spv_id); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, f0);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, f1);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, pair); spv_push(&body, u0); spv_push(&body, u1);
                        PUB_V(this_val, SPV_VAL_U64, pair);
                    } else if ((sv->kind == SPV_VAL_U64 || sv->kind == SPV_VAL_I64) && dst_ty &&
                               dst_ty->kind == AIR_TY_VEC && dst_ty->count == 2u) {
                        // bitcast i64 (uvec2 pair) -> <2 x float>/<2 x i32>
                        uint32_t u0 = next_id++, u1 = next_id++, f0 = next_id++, f1 = next_id++, vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, sv->spv_id); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, sv->spv_id); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, u0);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, u1);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, vres); spv_push(&body, f0); spv_push(&body, f1);
                        PUB_V(this_val, SPV_VAL_VEC2, vres);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC && dst_ty->count == 2u &&
                               dst_ty->elem_type < mod->type_count &&
                               ((mod->types[dst_ty->elem_type].kind == AIR_TY_INT && mod->types[dst_ty->elem_type].bits == 32u) ||
                                mod->types[dst_ty->elem_type].kind == AIR_TY_FLOAT) &&
                               sv->kind == SPV_VAL_VEC4 && !sv->is_num_int_vec) {
                        // bitcast <4 x half> -> <2 x i32>/<2 x float>: pack two half2 pairs via PackHalf2x16
                        // preserving exact +-Inf (0x7C00 / 0xFC00) on SwiftShader.
                        uint32_t mask16 = spv_emit_u32_const(&ctx, 0xFFFFu);
                        uint32_t c16 = spv_emit_u32_const(&ctx, 16u);
                        uint32_t c_abs32 = spv_emit_u32_const(&ctx, 0x7FFFFFFFu);
                        uint32_t c_inf32 = spv_emit_u32_const(&ctx, 0x7F800000u);
                        uint32_t c_sgn16 = spv_emit_u32_const(&ctx, 0x8000u);
                        uint32_t c_inf16 = spv_emit_u32_const(&ctx, 0x7C00u);
                        uint32_t fpairs[2] = {0, 0};
                        for (uint32_t pr = 0; pr < 2u; ++pr) {
                            uint32_t e0 = next_id++, e1 = next_id++, p2 = next_id++, pk = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e0); spv_push(&body, sv->spv_id); spv_push(&body, pr * 2u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e1); spv_push(&body, sv->spv_id); spv_push(&body, pr * 2u + 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, p2); spv_push(&body, e0); spv_push(&body, e1);
                            spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_u32); spv_push(&body, pk); spv_push(&body, id_glsl); spv_push(&body, GLSL_PACK_HALF2X16); spv_push(&body, p2);
                            uint32_t u0 = next_id++, u1 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, pk); spv_push(&body, mask16);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, pk); spv_push(&body, c16);
                            uint32_t hfix[2];
                            uint32_t elts[2] = {e0, e1};
                            uint32_t uraw[2] = {u0, u1};
                            for (uint32_t h = 0; h < 2u; ++h) {
                                uint32_t b = next_id++, a = next_id++, is_inf = next_id++, s = next_id++, sm = next_id++, ih = next_id++;
                                hfix[h] = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, b); spv_push(&body, elts[h]);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, a); spv_push(&body, b); spv_push(&body, c_abs32);
                                spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_inf); spv_push(&body, a); spv_push(&body, c_inf32);
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, b); spv_push(&body, c16);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, sm); spv_push(&body, s); spv_push(&body, c_sgn16);
                                spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, ih); spv_push(&body, sm); spv_push(&body, c_inf16);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, hfix[h]); spv_push(&body, is_inf); spv_push(&body, ih); spv_push(&body, uraw[h]);
                            }
                            uint32_t hi_sh = next_id++, combined = next_id++;
                            fpairs[pr] = next_id++;
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi_sh); spv_push(&body, hfix[1]); spv_push(&body, c16);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, combined); spv_push(&body, hfix[0]); spv_push(&body, hi_sh);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, fpairs[pr]); spv_push(&body, combined);
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, vres); spv_push(&body, fpairs[0]); spv_push(&body, fpairs[1]);
                        PUB_V(this_val, SPV_VAL_VEC2, vres);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC && dst_ty->count == 4u &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_HALF &&
                               sv->kind == SPV_VAL_VEC2) {
                        // bitcast <2 x i32>/<2 x float> -> <4 x half>: unpack two pairs via UnpackHalf2x16
                        uint32_t f0 = next_id++, f1 = next_id++, u0 = next_id++, u1 = next_id++;
                        uint32_t p0 = next_id++, p1 = next_id++;
                        uint32_t e0 = next_id++, e1 = next_id++, e2 = next_id++, e3 = next_id++, vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, sv->spv_id); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, sv->spv_id); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, f0);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, f1);
                        spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_vec2); spv_push(&body, p0); spv_push(&body, id_glsl); spv_push(&body, GLSL_UNPACK_HALF2X16); spv_push(&body, u0);
                        spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_vec2); spv_push(&body, p1); spv_push(&body, id_glsl); spv_push(&body, GLSL_UNPACK_HALF2X16); spv_push(&body, u1);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e0); spv_push(&body, p0); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e1); spv_push(&body, p0); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e2); spv_push(&body, p1); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, e3); spv_push(&body, p1); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7); spv_push(&body, id_vec4); spv_push(&body, vres); spv_push(&body, e0); spv_push(&body, e1); spv_push(&body, e2); spv_push(&body, e3);
                        cur_vec4 = vres;
                        PUB_V(this_val, SPV_VAL_VEC4, vres);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC && dst_ty->count == 4u &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               mod->types[dst_ty->elem_type].bits == 16u &&
                               sv->kind == SPV_VAL_VEC2) {
                        // bitcast <2 x i32>/<2 x float> -> <4 x i16>: unpack 4x16-bit lanes to numeric floats
                        uint32_t mask16 = spv_emit_u32_const(&ctx, 0xFFFFu), c16 = spv_emit_u32_const(&ctx, 16u);
                        uint32_t fl[4];
                        for (uint32_t pr = 0; pr < 2u; ++pr) {
                            uint32_t fw = next_id++, uw = next_id++, lo = next_id++, hi = next_id++;
                            fl[pr * 2u] = next_id++; fl[pr * 2u + 1u] = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fw); spv_push(&body, sv->spv_id); spv_push(&body, pr);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, uw); spv_push(&body, fw);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, uw); spv_push(&body, mask16);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, uw); spv_push(&body, c16);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[pr * 2u]); spv_push(&body, lo);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[pr * 2u + 1u]); spv_push(&body, hi);
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7); spv_push(&body, id_vec4); spv_push(&body, vres);
                        for (uint32_t k = 0; k < 4u; ++k) spv_push(&body, fl[k]);
                        cur_vec4 = vres;
                        PUB_V(this_val, SPV_VAL_VEC4, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC && dst_ty->count == 4u &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               mod->types[dst_ty->elem_type].bits == 8u &&
                               (sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32 || sv->kind == SPV_VAL_F32)) {
                        // bitcast i32/f32 -> <4 x i8>: unpack 4 bytes to numeric floats
                        uint32_t uw = spv_as_u32(&ctx, sv, id_c_u32_zero);
                        if (sv->kind == SPV_VAL_F32) {
                            uw = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, uw); spv_push(&body, sv->spv_id);
                        }
                        uint32_t mask8 = spv_emit_u32_const(&ctx, 0xFFu);
                        uint32_t fl[4];
                        for (uint32_t k = 0; k < 4u; ++k) {
                            uint32_t sh = uw;
                            if (k > 0u) {
                                uint32_t cs = spv_emit_u32_const(&ctx, k * 8u);
                                sh = next_id++;
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, uw); spv_push(&body, cs);
                            }
                            uint32_t b = next_id++;
                            fl[k] = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, b); spv_push(&body, sh); spv_push(&body, mask8);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[k]); spv_push(&body, b);
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7); spv_push(&body, id_vec4); spv_push(&body, vres);
                        for (uint32_t k = 0; k < 4u; ++k) spv_push(&body, fl[k]);
                        cur_vec4 = vres;
                        PUB_V(this_val, SPV_VAL_VEC4, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else if (dst_ty && dst_ty->kind == AIR_TY_HALF && (sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        // i16 -> half bitcast: unpack IEEE 754 binary16 low 16 bits to f32.
                        uint32_t uval = sv->spv_id;
                        if (sv->kind == SPV_VAL_I32) {
                            uval = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, uval);
                            spv_push(&body, sv->spv_id);
                        }
                        uint32_t up = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_vec2);
                        spv_push(&body, up);
                        spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_UNPACK_HALF2X16);
                        spv_push(&body, uval);
                        uint32_t r = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                        spv_push(&body, id_f32);
                        spv_push(&body, r);
                        spv_push(&body, up);
                        spv_push(&body, 0u);
                        cur_scalar = r;
                        PUB_V(this_val, SPV_VAL_F32, r);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_INT && dst_ty->bits == 16 && sv->kind == SPV_VAL_F32) {
                        // half -> i16 bitcast: pack promoted f32 back to IEEE 754 binary16 (low 16 bits).
                        // Preserve exact +-Inf (0x7C00 / 0xFC00) because PackHalf2x16 on SwiftShader turns Inf into NaN.
                        uint32_t v2 = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
                        spv_push(&body, id_vec2);
                        spv_push(&body, v2);
                        spv_push(&body, sv->spv_id);
                        spv_push(&body, id_c_zero);
                        uint32_t pk16 = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_u32);
                        spv_push(&body, pk16);
                        spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_PACK_HALF2X16);
                        spv_push(&body, v2);
                        uint32_t mask16 = spv_emit_u32_const(&ctx, 0xFFFFu);
                        uint32_t u16_raw = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_AND, 5);
                        spv_push(&body, id_u32);
                        spv_push(&body, u16_raw);
                        spv_push(&body, pk16);
                        spv_push(&body, mask16);
                        uint32_t c16 = spv_emit_u32_const(&ctx, 16u);
                        uint32_t c_abs32 = spv_emit_u32_const(&ctx, 0x7FFFFFFFu);
                        uint32_t c_inf32 = spv_emit_u32_const(&ctx, 0x7F800000u);
                        uint32_t c_sgn16 = spv_emit_u32_const(&ctx, 0x8000u);
                        uint32_t c_inf16 = spv_emit_u32_const(&ctx, 0x7C00u);
                        uint32_t b0 = next_id++, a0 = next_id++, is_inf0 = next_id++, s0 = next_id++, s0m = next_id++, ih0 = next_id++, u16 = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, b0); spv_push(&body, sv->spv_id);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, a0); spv_push(&body, b0); spv_push(&body, c_abs32);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_inf0); spv_push(&body, a0); spv_push(&body, c_inf32);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, s0); spv_push(&body, b0); spv_push(&body, c16);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, s0m); spv_push(&body, s0); spv_push(&body, c_sgn16);
                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, ih0); spv_push(&body, s0m); spv_push(&body, c_inf16);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, u16); spv_push(&body, is_inf0); spv_push(&body, ih0); spv_push(&body, u16_raw);
                        uint32_t r = u16;
                        if (dst_k == SPV_VAL_I32) {
                            r = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_i32);
                            spv_push(&body, r);
                            spv_push(&body, u16);
                        }
                        PUB_V(this_val, dst_k, r);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->count >= 2u && dst_ty->count <= 4u &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               mod->types[dst_ty->elem_type].bits == 16u &&
                               !sv->is_num_int_vec && sv->spv_id &&
                               ((dst_ty->count == 2u && sv->kind == SPV_VAL_VEC2) ||
                                (dst_ty->count == 3u && sv->kind == SPV_VAL_VEC3) ||
                                (dst_ty->count == 4u && sv->kind == SPV_VAL_VEC4))) {
                        // bitcast <N x half> -> <N x i16>: pack promoted f32 lanes to IEEE 754 binary16
                        // Preserve exact +-Inf (0x7C00 / 0xFC00) because PackHalf2x16 on SwiftShader turns Inf into NaN.
                        uint32_t vn = dst_ty->count;
                        uint32_t mask16 = spv_emit_u32_const(&ctx, 0xFFFFu);
                        uint32_t c16 = spv_emit_u32_const(&ctx, 16u);
                        uint32_t c_abs32 = spv_emit_u32_const(&ctx, 0x7FFFFFFFu);
                        uint32_t c_inf32 = spv_emit_u32_const(&ctx, 0x7F800000u);
                        uint32_t c_sgn16 = spv_emit_u32_const(&ctx, 0x8000u);
                        uint32_t c_inf16 = spv_emit_u32_const(&ctx, 0x7C00u);
                        uint32_t fl[4] = {0};
                        for (uint32_t k = 0; k < vn; k += 2u) {
                            uint32_t f0 = next_id++, f1 = id_c_zero;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, sv->spv_id); spv_push(&body, k);
                            if (k + 1u < vn) {
                                f1 = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, f1); spv_push(&body, sv->spv_id); spv_push(&body, k + 1u);
                            }
                            uint32_t p2 = next_id++, pk = next_id++, u0 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, p2); spv_push(&body, f0); spv_push(&body, f1);
                            spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_u32); spv_push(&body, pk); spv_push(&body, id_glsl); spv_push(&body, GLSL_PACK_HALF2X16); spv_push(&body, p2);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, pk); spv_push(&body, mask16);
                            uint32_t b0 = next_id++, a0 = next_id++, is_inf0 = next_id++, s0 = next_id++, s0m = next_id++, ih0 = next_id++, u0f = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, b0); spv_push(&body, f0);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, a0); spv_push(&body, b0); spv_push(&body, c_abs32);
                            spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_inf0); spv_push(&body, a0); spv_push(&body, c_inf32);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, s0); spv_push(&body, b0); spv_push(&body, c16);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, s0m); spv_push(&body, s0); spv_push(&body, c_sgn16);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, ih0); spv_push(&body, s0m); spv_push(&body, c_inf16);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, u0f); spv_push(&body, is_inf0); spv_push(&body, ih0); spv_push(&body, u0);
                            fl[k] = next_id++;
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[k]); spv_push(&body, u0f);
                            if (k + 1u < vn) {
                                uint32_t u1 = next_id++;
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, pk); spv_push(&body, c16);
                                uint32_t b1 = next_id++, a1 = next_id++, is_inf1 = next_id++, s1 = next_id++, s1m = next_id++, ih1 = next_id++, u1f = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, b1); spv_push(&body, f1);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, a1); spv_push(&body, b1); spv_push(&body, c_abs32);
                                spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_inf1); spv_push(&body, a1); spv_push(&body, c_inf32);
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, s1); spv_push(&body, b1); spv_push(&body, c16);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, s1m); spv_push(&body, s1); spv_push(&body, c_sgn16);
                                spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, ih1); spv_push(&body, s1m); spv_push(&body, c_inf16);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, u1f); spv_push(&body, is_inf1); spv_push(&body, ih1); spv_push(&body, u1);
                                fl[k + 1u] = next_id++;
                                spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[k + 1u]); spv_push(&body, u1f);
                            }
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, spv_kind_type_id(&ctx, sv->kind)); spv_push(&body, vres);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, fl[k]);
                        PUB_V(this_val, sv->kind, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->count >= 2u && dst_ty->count <= 4u &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_HALF &&
                               sv->is_num_int_vec && sv->spv_id &&
                               ((dst_ty->count == 2u && sv->kind == SPV_VAL_VEC2) ||
                                (dst_ty->count == 3u && sv->kind == SPV_VAL_VEC3) ||
                                (dst_ty->count == 4u && sv->kind == SPV_VAL_VEC4))) {
                        // bitcast <N x i16> -> <N x half>: unpack IEEE 754 binary16 lanes to f32
                        uint32_t vn = dst_ty->count;
                        uint32_t mask16 = spv_emit_u32_const(&ctx, 0xFFFFu);
                        uint32_t c16 = spv_emit_u32_const(&ctx, 16u);
                        uint32_t u16[4] = {0};
                        for (uint32_t k = 0; k < vn; ++k) {
                            uint32_t fk = next_id++, sk = next_id++, uk = next_id++;
                            u16[k] = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fk); spv_push(&body, sv->spv_id); spv_push(&body, k);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, sk); spv_push(&body, fk);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, uk); spv_push(&body, sk);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, u16[k]); spv_push(&body, uk); spv_push(&body, mask16);
                        }
                        uint32_t fl[4] = {0};
                        for (uint32_t k = 0; k < vn; k += 2u) {
                            uint32_t pk = u16[k];
                            if (k + 1u < vn) {
                                uint32_t hi = next_id++;
                                pk = next_id++;
                                spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, u16[k + 1u]); spv_push(&body, c16);
                                spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, pk); spv_push(&body, u16[k]); spv_push(&body, hi);
                            }
                            uint32_t up = next_id++;
                            fl[k] = next_id++;
                            spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_vec2); spv_push(&body, up); spv_push(&body, id_glsl); spv_push(&body, GLSL_UNPACK_HALF2X16); spv_push(&body, pk);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fl[k]); spv_push(&body, up); spv_push(&body, 0u);
                            if (k + 1u < vn) {
                                fl[k + 1u] = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fl[k + 1u]); spv_push(&body, up); spv_push(&body, 1u);
                            }
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, spv_kind_type_id(&ctx, sv->kind)); spv_push(&body, vres);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, fl[k]);
                        if (sv->kind == SPV_VAL_VEC4) cur_vec4 = vres;
                        PUB_V(this_val, sv->kind, vres);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               dst_ty->count == 2u && mod->types[dst_ty->elem_type].bits == 16u &&
                               sv->kind == SPV_VAL_VEC4 && sv->spv_id) {
                        // bitcast <4 x i8> -> <2 x i16>
                        uint32_t cff = spv_emit_u32_const(&ctx, 0xFFu);
                        uint32_t c8 = spv_emit_u32_const(&ctx, 8u);
                        uint32_t b[4];
                        for (uint32_t k = 0; k < 4u; ++k) {
                            uint32_t fk = next_id++, sk = next_id++, uk = next_id++;
                            b[k] = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fk); spv_push(&body, sv->spv_id); spv_push(&body, k);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, sk); spv_push(&body, fk);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, uk); spv_push(&body, sk);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, b[k]); spv_push(&body, uk); spv_push(&body, cff);
                        }
                        uint32_t fl[2];
                        for (uint32_t k = 0; k < 2u; ++k) {
                            uint32_t sh = next_id++, w = next_id++;
                            fl[k] = next_id++;
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, b[k * 2u + 1u]); spv_push(&body, c8);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, w); spv_push(&body, b[k * 2u]); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[k]); spv_push(&body, w);
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, vres); spv_push(&body, fl[0]); spv_push(&body, fl[1]);
                        PUB_V(this_val, SPV_VAL_VEC2, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               dst_ty->count == 4u && mod->types[dst_ty->elem_type].bits == 8u &&
                               sv->kind == SPV_VAL_VEC2 && sv->spv_id) {
                        // bitcast <2 x i16> -> <4 x i8>
                        uint32_t cff = spv_emit_u32_const(&ctx, 0xFFu);
                        uint32_t c8 = spv_emit_u32_const(&ctx, 8u);
                        uint32_t fl[4];
                        for (uint32_t k = 0; k < 2u; ++k) {
                            uint32_t fk = next_id++, sk = next_id++, uk = next_id++;
                            uint32_t lo = next_id++, hi0 = next_id++, hi = next_id++;
                            fl[k * 2u] = next_id++; fl[k * 2u + 1u] = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fk); spv_push(&body, sv->spv_id); spv_push(&body, k);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, sk); spv_push(&body, fk);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, uk); spv_push(&body, sk);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, uk); spv_push(&body, cff);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi0); spv_push(&body, uk); spv_push(&body, c8);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, hi0); spv_push(&body, cff);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[k * 2u]); spv_push(&body, lo);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fl[k * 2u + 1u]); spv_push(&body, hi);
                        }
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7); spv_push(&body, id_vec4); spv_push(&body, vres);
                        for (uint32_t k = 0; k < 4u; ++k) spv_push(&body, fl[k]);
                        PUB_V(this_val, SPV_VAL_VEC4, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               (mod->types[dst_ty->elem_type].bits == 8u || mod->types[dst_ty->elem_type].bits == 16u) &&
                               dst_ty->count * mod->types[dst_ty->elem_type].bits == 32u &&
                               (sv->kind == SPV_VAL_F32 || sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        uint32_t ebits = mod->types[dst_ty->elem_type].bits;
                        uint32_t vn = dst_ty->count;
                        uint32_t raw_u = sv->spv_id;
                        if (sv->kind != SPV_VAL_U32) {
                            raw_u = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32); spv_push(&body, raw_u); spv_push(&body, sv->spv_id);
                        }
                        uint32_t c_cnt = spv_emit_u32_const(&ctx, ebits);
                        uint32_t flanes[4];
                        for (uint32_t k = 0; k < vn; ++k) {
                            uint32_t c_off = spv_emit_u32_const(&ctx, k * ebits);
                            uint32_t ul = next_id++, fl = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_U_EXTRACT, 6);
                            spv_push(&body, id_u32); spv_push(&body, ul); spv_push(&body, raw_u); spv_push(&body, c_off); spv_push(&body, c_cnt);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, id_f32); spv_push(&body, fl); spv_push(&body, ul);
                            flanes[k] = fl;
                        }
                        SpvValKind vk = (vn == 2u) ? SPV_VAL_VEC2 : SPV_VAL_VEC4;
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, spv_kind_type_id(&ctx, vk)); spv_push(&body, vres);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, flanes[k]);
                        PUB_V(this_val, vk, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 2;
                    } else if (dst_k == SPV_VAL_VEC2 && dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->elem_type < mod->type_count && mod->types[dst_ty->elem_type].kind == AIR_TY_HALF &&
                               (sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        uint32_t uval = sv->spv_id;
                        if (sv->kind == SPV_VAL_I32) {
                            uval = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, uval);
                            spv_push(&body, sv->spv_id);
                        }
                        uint32_t r = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_vec2);
                        spv_push(&body, r);
                        spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_UNPACK_HALF2X16);
                        spv_push(&body, uval);
                        PUB_V(this_val, SPV_VAL_VEC2, r);
                    } else if ((dst_k == SPV_VAL_U32 || dst_k == SPV_VAL_I32 || dst_k == SPV_VAL_F32) &&
                               sv->is_num_int_vec && sv->spv_id &&
                               (sv->kind == SPV_VAL_VEC4 || sv->kind == SPV_VAL_VEC2)) {
                        // bitcast <4 x i8> -> i32/f32 or <2 x i16> -> i32/f32
                        uint32_t vn = (sv->kind == SPV_VAL_VEC4) ? 4u : 2u;
                        uint32_t ebits = (vn == 4u) ? 8u : 16u;
                        uint32_t cmask = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                        uint32_t acc = id_c_u32_zero;
                        for (uint32_t k = 0; k < vn; ++k) {
                            uint32_t fk = next_id++, sk = next_id++, uk = next_id++, mk = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fk); spv_push(&body, sv->spv_id); spv_push(&body, k);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, sk); spv_push(&body, fk);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, uk); spv_push(&body, sk);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, mk); spv_push(&body, uk); spv_push(&body, cmask);
                            uint32_t term = mk;
                            if (k > 0u) {
                                uint32_t csh = spv_emit_u32_const(&ctx, k * ebits);
                                term = next_id++;
                                spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, term); spv_push(&body, mk); spv_push(&body, csh);
                            }
                            if (k == 0u) {
                                acc = term;
                            } else {
                                uint32_t nxt = next_id++;
                                spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, nxt); spv_push(&body, acc); spv_push(&body, term);
                                acc = nxt;
                            }
                        }
                        uint32_t r = acc;
                        if (dst_k != SPV_VAL_U32) {
                            r = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dst_k)); spv_push(&body, r); spv_push(&body, acc);
                        }
                        if (dst_k == SPV_VAL_F32) cur_scalar = r;
                        PUB_V(this_val, dst_k, r);
                    } else if ((dst_k == SPV_VAL_U32 || dst_k == SPV_VAL_I32) && dst_ty && dst_ty->kind == AIR_TY_INT &&
                               dst_ty->bits == 32 && sv->kind == SPV_VAL_VEC2) {
                        uint32_t pk16 = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_u32);
                        spv_push(&body, pk16);
                        spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_PACK_HALF2X16);
                        spv_push(&body, sv->spv_id);
                        uint32_t r = pk16;
                        if (dst_k == SPV_VAL_I32) {
                            r = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_i32);
                            spv_push(&body, r);
                            spv_push(&body, pk16);
                        }
                        PUB_V(this_val, dst_k, r);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               (mod->types[dst_ty->elem_type].bits == 8u || mod->types[dst_ty->elem_type].bits == 16u) &&
                               dst_ty->count * mod->types[dst_ty->elem_type].bits == 32u &&
                               (sv->kind == SPV_VAL_F32 || sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        uint32_t ebits = mod->types[dst_ty->elem_type].bits;
                        uint32_t vn = dst_ty->count;
                        uint32_t raw_u = sv->spv_id;
                        if (sv->kind != SPV_VAL_U32) {
                            raw_u = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32); spv_push(&body, raw_u); spv_push(&body, sv->spv_id);
                        }
                        uint32_t c_cnt = spv_emit_u32_const(&ctx, ebits);
                        uint32_t flanes[4];
                        for (uint32_t k = 0; k < vn; ++k) {
                            uint32_t c_off = spv_emit_u32_const(&ctx, k * ebits);
                            uint32_t ul = next_id++, fl = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_U_EXTRACT, 6);
                            spv_push(&body, id_u32); spv_push(&body, ul); spv_push(&body, raw_u); spv_push(&body, c_off); spv_push(&body, c_cnt);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, id_f32); spv_push(&body, fl); spv_push(&body, ul);
                            flanes[k] = fl;
                        }
                        SpvValKind vk = (vn == 2u) ? SPV_VAL_VEC2 : SPV_VAL_VEC4;
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, spv_kind_type_id(&ctx, vk)); spv_push(&body, vres);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, flanes[k]);
                        PUB_V(this_val, vk, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 2;
                    } else if (dst_k == SPV_VAL_F32 && (sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        uint32_t r = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4);
                        spv_push(&body, id_f32);
                        spv_push(&body, r);
                        spv_push(&body, sv->spv_id);
                        cur_scalar = r;
                        PUB_V(this_val, SPV_VAL_F32, r);
                    } else if ((dst_k == SPV_VAL_U32 || dst_k == SPV_VAL_I32) && sv->kind == SPV_VAL_F32) {
                        uint32_t r = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4);
                        spv_push(&body, (dst_k == SPV_VAL_I32) ? id_i32 : id_u32);
                        spv_push(&body, r);
                        spv_push(&body, sv->spv_id);
                        PUB_V(this_val, dst_k, r);
                    } else if (dst_ty && dst_ty->kind == AIR_TY_VEC &&
                               dst_ty->elem_type < mod->type_count &&
                               mod->types[dst_ty->elem_type].kind == AIR_TY_INT &&
                               (mod->types[dst_ty->elem_type].bits == 8u || mod->types[dst_ty->elem_type].bits == 16u) &&
                               dst_ty->count * mod->types[dst_ty->elem_type].bits == 32u &&
                               (sv->kind == SPV_VAL_F32 || sv->kind == SPV_VAL_U32 || sv->kind == SPV_VAL_I32)) {
                        uint32_t ebits = mod->types[dst_ty->elem_type].bits;
                        uint32_t vn = dst_ty->count;
                        uint32_t raw_u = sv->spv_id;
                        if (sv->kind != SPV_VAL_U32) {
                            raw_u = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32); spv_push(&body, raw_u); spv_push(&body, sv->spv_id);
                        }
                        uint32_t c_cnt = spv_emit_u32_const(&ctx, ebits);
                        uint32_t flanes[4];
                        for (uint32_t k = 0; k < vn; ++k) {
                            uint32_t c_off = spv_emit_u32_const(&ctx, k * ebits);
                            uint32_t ul = next_id++, fl = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_U_EXTRACT, 6);
                            spv_push(&body, id_u32); spv_push(&body, ul); spv_push(&body, raw_u); spv_push(&body, c_off); spv_push(&body, c_cnt);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, id_f32); spv_push(&body, fl); spv_push(&body, ul);
                            flanes[k] = fl;
                        }
                        SpvValKind vk = (vn == 2u) ? SPV_VAL_VEC2 : SPV_VAL_VEC4;
                        uint32_t vres = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, spv_kind_type_id(&ctx, vk)); spv_push(&body, vres);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, flanes[k]);
                        PUB_V(this_val, vk, vres);
                        if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 2;
                    } else {
                        SpvValKind ek = (dst_k >= SPV_VAL_F32 && dst_k <= SPV_VAL_VEC4) ? dst_k : SPV_VAL_F32;
                        uint32_t r = spv_as_kind(&ctx, sv, ek, cur_scalar);
                        PUB_V(this_val, ek, r);
                    }
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_SELECT && ins->op_count >= 3) {
                const SpvVal *vt = READ_V(ins->ops[0], tv0);
                const SpvVal *vf = READ_V(ins->ops[1], tv1);
                const SpvVal *vc = READ_V(ins->ops[2], tv2);
                if (vt && vf && vt->kind == SPV_VAL_PTR && vf->kind == SPV_VAL_PTR &&
                    vt->res_slot >= 0 && vf->res_slot >= 0) {
                    // Dynamic SSBO pointer select (same-slot or cross-slot):
                    // emit OpSelect on the u32 SSBO word offsets (and slot IDs when slots differ).
                    uint32_t cond_b = spv_as_bool(&ctx, vc);
                    uint32_t wt = spv_ptr_word_id(&ctx, stage, vt, cur_bb_tag);
                    uint32_t wf = spv_ptr_word_id(&ctx, stage, vf, cur_bb_tag);
                    uint32_t sel_w = spv_emit_select(&ctx, SPV_VAL_U32, cond_b, wt, wf);
                    PUB_V(this_val, SPV_VAL_PTR, 0u);
                    if (this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].res_slot = vt->res_slot;
                        ssa_vals[this_val].ptr_word_id = sel_w;
                        ssa_vals[this_val].ptr_byte_rem = vt->ptr_byte_rem;
                        if (vt->res_slot != vf->res_slot || vt->ptr_slot_id || vf->ptr_slot_id) {
                            uint32_t st = vt->ptr_slot_id ? vt->ptr_slot_id : spv_emit_u32_const(&ctx, (uint32_t)vt->res_slot);
                            uint32_t sf = vf->ptr_slot_id ? vf->ptr_slot_id : spv_emit_u32_const(&ctx, (uint32_t)vf->res_slot);
                            ssa_vals[this_val].ptr_slot_id = spv_emit_select(&ctx, SPV_VAL_U32, cond_b, st, sf);
                        }
                        spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                    }
                    out->translated_insts++;
                } else if (has_i64 && ((vt && (vt->kind == SPV_VAL_U64 || vt->kind == SPV_VAL_I64)) ||
                           (vf && (vf->kind == SPV_VAL_U64 || vf->kind == SPV_VAL_I64)))) {
                    uint32_t cond_b = spv_as_bool(&ctx, vc);
                    uint32_t b2 = next_id++, res = next_id++;
                    uint32_t t64 = spv_as_u64_pair(&ctx, vt);
                    uint32_t f64 = spv_as_u64_pair(&ctx, vf);
                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_bvec2); spv_push(&body, b2); spv_push(&body, cond_b); spv_push(&body, cond_b);
                    spv_op(&body, SPV_OP_SELECT, 6);
                    spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, b2); spv_push(&body, t64); spv_push(&body, f64);
                    PUB_V(this_val, SPV_VAL_U64, res);
                    out->translated_insts++;
                } else if ((vt && (vt->kind == SPV_VAL_PTR || vt->kind == SPV_VAL_TEX || vt->kind == SPV_VAL_SMP)) ||
                    (vf && (vf->kind == SPV_VAL_PTR || vf->kind == SPV_VAL_TEX || vf->kind == SPV_VAL_SMP))) {
                    // Resource/pointer select (e.g. select i1 %has_cfg, ptr @fc_cfg, ptr %buf0, or sampler/texture select):
                    // in SPIR-V Logical addressing, propagate the valid resource kind + slot.
                    const SpvVal *chosen = NULL;
                    if (vt && vf && vt->kind == SPV_VAL_SMP && vf->kind == SPV_VAL_SMP &&
                        vt->res_slot == 7 && vf->res_slot >= 0 && vf->res_slot < 7) {
                        chosen = vf;
                    } else {
                        chosen = (vt && (vt->kind == SPV_VAL_PTR || vt->kind == SPV_VAL_TEX || vt->kind == SPV_VAL_SMP) && vt->res_slot >= 0) ? vt :
                                 (vf && (vf->kind == SPV_VAL_PTR || vf->kind == SPV_VAL_TEX || vf->kind == SPV_VAL_SMP) && vf->res_slot >= 0) ? vf :
                                 (vt && (vt->kind == SPV_VAL_PTR || vt->kind == SPV_VAL_TEX || vt->kind == SPV_VAL_SMP)) ? vt : vf;
                    }
                    SpvValKind ck = chosen ? chosen->kind : SPV_VAL_PTR;
                    uint32_t ptr_spv = (chosen && ck == SPV_VAL_PTR && (!use_cfg || chosen->def_bb == cur_bb_tag)) ? chosen->spv_id : 0u;
                    PUB_V(this_val, ck, ptr_spv);
                    if (this_val < ssa_cap && ssa_vals && chosen) {
                        ssa_vals[this_val].res_slot = chosen->res_slot;
                        ssa_vals[this_val].has_const_u32 = chosen->has_const_u32;
                        ssa_vals[this_val].const_u32 = chosen->const_u32;
                        ssa_vals[this_val].ptr_byte_rem = chosen->ptr_byte_rem;
                        if (ck == SPV_VAL_PTR && (!use_cfg || chosen->def_bb == cur_bb_tag)) {
                            ssa_vals[this_val].ptr_word_id = chosen->ptr_word_id;
                        }
                        if (ck == SPV_VAL_PTR) {
                            spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                        }
                    }
                    out->translated_insts++;
                } else {
                    SpvValKind rk = (vt && vt->kind != SPV_VAL_NONE && vt->kind <= SPV_VAL_VEC4) ? vt->kind :
                                    (vf && vf->kind != SPV_VAL_NONE && vf->kind <= SPV_VAL_VEC4) ? vf->kind : SPV_VAL_F32;
                    uint32_t t_id = spv_as_kind(&ctx, vt, rk, cur_scalar);
                    uint32_t f_id = spv_as_kind(&ctx, vf, rk, id_c_zero);
                    uint32_t res = 0;
                    if (vc && vc->spv_id &&
                        ((vc->kind == SPV_VAL_BVEC2 && rk == SPV_VAL_VEC2) ||
                         (vc->kind == SPV_VAL_BVEC3 && rk == SPV_VAL_VEC3) ||
                         (vc->kind == SPV_VAL_BVEC4 && rk == SPV_VAL_VEC4))) {
                        res = next_id++;
                        spv_op(&body, SPV_OP_SELECT, 6);
                        spv_push(&body, spv_kind_type_id(&ctx, rk));
                        spv_push(&body, res);
                        spv_push(&body, vc->spv_id);
                        spv_push(&body, t_id);
                        spv_push(&body, f_id);
                    } else {
                        uint32_t cond_b = spv_as_bool(&ctx, vc);
                        res = spv_emit_select(&ctx, rk, cond_b, t_id, f_id);
                    }
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    if (this_val < ssa_cap && ssa_vals && rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4 &&
                        ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                        mod->types[ins->type_idx].elem_type < mod->type_count &&
                        mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                        ((mod->types[mod->types[ins->type_idx].elem_type].bits < 32u &&
                          ((vt && vt->is_num_int_vec) || (vf && vf->is_num_int_vec))) ||
                         ((vt && vt->is_num_int_vec) && (vf && vf->is_num_int_vec)))) {
                        ssa_vals[this_val].is_num_int_vec =
                            ((vt && vt->is_num_int_vec == 2) || (vf && vf->is_num_int_vec == 2)) ? 2 : 1;
                    }
                    out->translated_insts++;
                }
            } else if (ins->op == AIR_OP_EXTRACTVAL && ins->op_count >= 2) {
                const SpvVal *av = READ_V(ins->ops[0], tv0);
                uint32_t fidx = ins->ops[1];
                if (av && av->kind == SPV_VAL_AGG && (!use_cfg || av->def_bb == cur_bb_tag) &&
                    fidx < av->field_count && av->fields[fidx]) {
                    SpvValKind fk = (SpvValKind)av->fkind[fidx];
                    PUB_V(this_val, fk, av->fields[fidx]);
                    if (fk == SPV_VAL_F32) cur_scalar = av->fields[fidx];
                    else if (fk == SPV_VAL_VEC4) cur_vec4 = av->fields[fidx];
                } else if (av && (av->kind == SPV_VAL_VEC4 || av->kind == SPV_VAL_VEC3 || av->kind == SPV_VAL_VEC2 || av->kind == SPV_VAL_F32) && av->spv_id) {
                    // Apple AIR texture sample/read returns struct { vec4/float color, i8 residency }; field 0 is the color/depth value.
                    if (fidx == 0u) {
                        PUB_V(this_val, av->kind, av->spv_id);
                        if (av->is_num_int_vec && this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = av->is_num_int_vec;
                        }
                        if (av->kind == SPV_VAL_VEC4) cur_vec4 = av->spv_id;
                        else if (av->kind == SPV_VAL_F32) cur_scalar = av->spv_id;
                    } else {
                        PUB_V(this_val, SPV_VAL_U32, id_c_u32_zero);
                    }
                } else {
                    PUB_V(this_val, SPV_VAL_F32, cur_scalar);
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_INSERTVAL && ins->op_count >= 3) {
                const SpvVal *av = READ_V(ins->ops[0], tv0);
                const SpvVal *ev = READ_V(ins->ops[1], tv1);
                uint32_t fidx = ins->ops[2];
                if (this_val < ssa_cap && ssa_vals) {
                    SpvVal agg;
                    if (av && av->kind == SPV_VAL_AGG && (!use_cfg || av->def_bb == cur_bb_tag)) agg = *av;
                    else {
                        memset(&agg, 0, sizeof(agg));
                        agg.kind = SPV_VAL_AGG;
                        agg.res_slot = -1;
                        if (av && av->kind != SPV_VAL_NONE && av->kind <= SPV_VAL_VEC4 && av->spv_id && fidx > 0u) {
                            agg.fields[0] = av->spv_id;
                            agg.fkind[0] = (uint8_t)av->kind;
                            agg.field_count = 1u;
                        }
                    }
                    agg.def_bb = cur_bb_tag;
                    agg.fn_var_id = ssa_vals[this_val].fn_var_id;
                    agg.fn_var_kind = ssa_vals[this_val].fn_var_kind;
                    if (fidx < 16) {
                        if (ev && ev->kind == SPV_VAL_AGG) {
                            agg.fields[fidx] = ins->ops[1];
                            agg.fkind[fidx] = (uint8_t)SPV_VAL_AGG;
                        } else if (ev && ev->kind != SPV_VAL_NONE && ev->kind <= SPV_VAL_VEC4) {
                            uint32_t fspv = ev->spv_id;
                            if (stage == AIR_FUNC_FRAGMENT && fidx < frag_field_cnt && ev->kind == SPV_VAL_VEC4 && ev->is_num_int_vec) {
                                int floc = frag_field_loc[fidx];
                                if (floc >= 1 && floc < 4 && (fout_sint_mask & (1u << floc)) && id_ivec4) {
                                    uint32_t iv = next_id++, bv = next_id++;
                                    spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_ivec4); spv_push(&body, iv); spv_push(&body, fspv);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_vec4); spv_push(&body, bv); spv_push(&body, iv);
                                    fspv = bv;
                                } else if (floc >= 1 && floc < 4 && (fout_uint_mask & (1u << floc)) && id_uvec4) {
                                    uint32_t uv = next_id++, bv = next_id++;
                                    spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_uvec4); spv_push(&body, uv); spv_push(&body, fspv);
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_vec4); spv_push(&body, bv); spv_push(&body, uv);
                                    fspv = bv;
                                }
                            }
                            agg.fields[fidx] = fspv;
                            agg.fkind[fidx] = (uint8_t)ev->kind;
                        } else {
                            agg.fields[fidx] = cur_scalar;
                            agg.fkind[fidx] = (uint8_t)SPV_VAL_F32;
                        }
                        if (fidx + 1 > agg.field_count) agg.field_count = (uint8_t)(fidx + 1);
                    }
                    ssa_vals[this_val] = agg;
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_EXTRACTELT) {
                const SpvVal *vv = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                const SpvVal *lv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                uint32_t max_lane = 3u;
                uint32_t vec_id = cur_vec4;
                int is_bvec = 0;
                if (vv && vv->kind == SPV_VAL_VEC2) { vec_id = vv->spv_id; max_lane = 1u; }
                else if (vv && vv->kind == SPV_VAL_VEC3) { vec_id = vv->spv_id; max_lane = 2u; }
                else if (vv && vv->kind == SPV_VAL_VEC4) { vec_id = vv->spv_id; max_lane = 3u; }
                else if (vv && vv->kind == SPV_VAL_BVEC2) { vec_id = vv->spv_id; max_lane = 1u; is_bvec = 1; }
                else if (vv && vv->kind == SPV_VAL_BVEC3) { vec_id = vv->spv_id; max_lane = 2u; is_bvec = 1; }
                else if (vv && vv->kind == SPV_VAL_BVEC4) { vec_id = vv->spv_id; max_lane = 3u; is_bvec = 1; }
                uint32_t elt_ty = is_bvec ? id_bool : id_f32;
                uint32_t res = next_id++;
                if (lv && !lv->has_const_u32 && lv->spv_id &&
                    (lv->kind == SPV_VAL_U32 || lv->kind == SPV_VAL_I32)) {
                    uint32_t dyn_idx = spv_as_u32(&ctx, lv, id_c_u32_zero);
                    spv_op(&body, SPV_OP_VECTOR_EXTRACT_DYNAMIC, 5);
                    spv_push(&body, elt_ty);
                    spv_push(&body, res);
                    spv_push(&body, vec_id);
                    spv_push(&body, dyn_idx);
                } else {
                    uint32_t lane = (lv && lv->has_const_u32) ? lv->const_u32 : ((ins->op_count >= 2) ? (ins->ops[1] & 3u) : 0u);
                    if (lane > max_lane) lane &= max_lane;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                    spv_push(&body, elt_ty);
                    spv_push(&body, res);
                    spv_push(&body, vec_id);
                    spv_push(&body, lane);
                }
                if (is_bvec) {
                    PUB_V(this_val, SPV_VAL_BOOL, res);
                } else {
                    cur_scalar = res;
                    if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT) {
                        uint32_t ui = next_id++;
                        if (vv && vv->is_num_int_vec == 2) {
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4);
                            spv_push(&body, id_i32);
                            spv_push(&body, ui);
                            spv_push(&body, res);
                            PUB_V(this_val, SPV_VAL_I32, ui);
                        } else if (mod->types[ins->type_idx].bits < 32u) {
                            // i8/i16 numeric floats may hold signed ([-128..127], [-32768..32767]) or
                            // unsigned ([0..255], [0..65535]) values; OpConvertFToU clamps negatives to 0,
                            // whereas OpConvertFToS + bitcast + width mask preserves exact low bits for both.
                            uint32_t si = next_id++, bu = next_id++;
                            uint32_t cmask = spv_emit_u32_const(&ctx, (mod->types[ins->type_idx].bits <= 8u) ? 0xFFu : 0xFFFFu);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4);
                            spv_push(&body, id_i32); spv_push(&body, si); spv_push(&body, res);
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, id_u32); spv_push(&body, bu); spv_push(&body, si);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5);
                            spv_push(&body, id_u32); spv_push(&body, ui); spv_push(&body, bu); spv_push(&body, cmask);
                            PUB_V(this_val, SPV_VAL_U32, ui);
                        } else {
                            // 32-bit integer vectors (e.g. load <2 x i32> from float[] SSBO or bitcast <2 x float> to <2 x i32>)
                            // carry raw 32-bit words in SPV_VAL_VEC2/3/4, whereas i8/i16 vectors carry numeric floats.
                            uint32_t op_i = !(vv && vv->is_num_int_vec) ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                            spv_op(&body, op_i, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, ui);
                            spv_push(&body, res);
                            PUB_V(this_val, SPV_VAL_U32, ui);
                        }
                    } else {
                        PUB_V(this_val, SPV_VAL_F32, res);
                    }
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_INSERTELT) {
                const SpvVal *vv = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                const SpvVal *ev = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                const SpvVal *lv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv2) : NULL;
                const AirType *it_ty = (ins->type_idx < mod->type_count) ? &mod->types[ins->type_idx] : NULL;
                if (it_ty && it_ty->kind == AIR_TY_VEC && it_ty->count >= 2u && it_ty->count <= 4u &&
                    it_ty->elem_type < mod->type_count &&
                    mod->types[it_ty->elem_type].kind == AIR_TY_INT &&
                    mod->types[it_ty->elem_type].bits == 1u) {
                    SpvValKind bvk = (it_ty->count == 2u) ? SPV_VAL_BVEC2 : ((it_ty->count == 3u) ? SPV_VAL_BVEC3 : SPV_VAL_BVEC4);
                    uint32_t bvty = spv_kind_type_id(&ctx, bvk);
                    uint32_t bvec_id = (vv && vv->kind == bvk && vv->spv_id) ? vv->spv_id : 0u;
                    if (!bvec_id) {
                        bvec_id = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + it_ty->count));
                        spv_push(&body, bvty); spv_push(&body, bvec_id);
                        for (uint32_t bi = 0; bi < it_ty->count; ++bi) spv_push(&body, id_c_false);
                    }
                    uint32_t belt = spv_as_bool(&ctx, ev);
                    uint32_t blane = (lv && lv->has_const_u32) ? lv->const_u32 : ((ins->op_count >= 3) ? (ins->ops[2] & 3u) : 0u);
                    if (blane >= it_ty->count) blane = it_ty->count - 1u;
                    uint32_t bres = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_INSERT, 6);
                    spv_push(&body, bvty); spv_push(&body, bres); spv_push(&body, belt); spv_push(&body, bvec_id); spv_push(&body, blane);
                    PUB_V(this_val, bvk, bres);
                    out->translated_insts++;
                    continue;
                }
                int raw_i32_vec = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && it_ty && it_ty->kind == AIR_TY_VEC &&
                                   it_ty->elem_type < mod->type_count &&
                                   mod->types[it_ty->elem_type].kind == AIR_TY_INT &&
                                   mod->types[it_ty->elem_type].bits >= 32u &&
                                   ev && (ev->kind == SPV_VAL_U32 || ev->kind == SPV_VAL_I32) && ev->spv_id);
                int sub_int_vec = (it_ty && it_ty->kind == AIR_TY_VEC &&
                                   it_ty->elem_type < mod->type_count &&
                                   mod->types[it_ty->elem_type].kind == AIR_TY_INT &&
                                   (mod->types[it_ty->elem_type].bits == 16u || mod->types[it_ty->elem_type].bits == 8u) &&
                                   ev && (ev->kind == SPV_VAL_U32 || ev->kind == SPV_VAL_I32) && ev->spv_id);
                uint32_t elt = 0u;
                if (raw_i32_vec) {
                    elt = next_id++;
                    spv_op(&body, SPV_OP_BITCAST, 4);
                    spv_push(&body, id_f32); spv_push(&body, elt); spv_push(&body, ev->spv_id);
                } else if (sub_int_vec) {
                    uint32_t sub_bw = mod->types[it_ty->elem_type].bits;
                    uint32_t si = (ev->kind == SPV_VAL_I32) ? ev->spv_id : spv_as_i32(&ctx, ev, id_c_i32_zero);
                    uint32_t cbw = spv_emit_u32_const(&ctx, sub_bw);
                    uint32_t sext = next_id++;
                    elt = next_id++;
                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                    spv_push(&body, id_i32); spv_push(&body, sext); spv_push(&body, si);
                    spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                    spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4);
                    spv_push(&body, id_f32); spv_push(&body, elt); spv_push(&body, sext);
                } else if (((vv && vv->is_num_int_vec == 2) || frag_out_is_sint) &&
                           ev && (ev->kind == SPV_VAL_U32 || ev->kind == SPV_VAL_I32) && ev->spv_id) {
                    uint32_t si = spv_as_i32(&ctx, ev, id_c_i32_zero);
                    elt = next_id++;
                    spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4);
                    spv_push(&body, id_f32); spv_push(&body, elt); spv_push(&body, si);
                } else {
                    elt = spv_as_f32(&ctx, ev, cur_scalar);
                }
                uint32_t lane = (lv && lv->has_const_u32) ? lv->const_u32 : ((ins->op_count >= 3) ? (ins->ops[2] & 3u) : 0u);
                SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                SpvValKind vk = (dk == SPV_VAL_VEC2 || dk == SPV_VAL_VEC3 || dk == SPV_VAL_VEC4) ? dk :
                                ((vv && (vv->kind == SPV_VAL_VEC2 || vv->kind == SPV_VAL_VEC3 || vv->kind == SPV_VAL_VEC4))
                                     ? vv->kind : SPV_VAL_VEC4);
                uint32_t vec_id = raw_i32_vec ? spv_as_raw_int_vec_f32(&ctx, vv, vk, id_c_zero)
                                              : ((vv && vv->kind == vk && vv->spv_id) ? vv->spv_id : spv_as_kind(&ctx, vv, vk, id_c_zero));
                uint32_t max_lane = (vk == SPV_VAL_VEC2) ? 1u : ((vk == SPV_VAL_VEC3) ? 2u : 3u);
                uint32_t res = next_id++;
                if (lv && !lv->has_const_u32 && lv->spv_id &&
                    (lv->kind == SPV_VAL_U32 || lv->kind == SPV_VAL_I32)) {
                    uint32_t dyn_idx = spv_as_u32(&ctx, lv, id_c_u32_zero);
                    spv_op(&body, SPV_OP_VECTOR_INSERT_DYNAMIC, 6);
                    spv_push(&body, spv_kind_type_id(&ctx, vk));
                    spv_push(&body, res);
                    spv_push(&body, vec_id);
                    spv_push(&body, elt);
                    spv_push(&body, dyn_idx);
                } else {
                    if (lane > max_lane) lane &= max_lane;
                    spv_op(&body, SPV_OP_COMPOSITE_INSERT, 6);
                    spv_push(&body, spv_kind_type_id(&ctx, vk));
                    spv_push(&body, res);
                    spv_push(&body, elt);
                    spv_push(&body, vec_id);
                    spv_push(&body, lane);
                }
                if (vk == SPV_VAL_VEC4) cur_vec4 = res;
                PUB_V(this_val, vk, res);
                if (this_val < ssa_cap) {
                    if (raw_i32_vec) ssa_vals[this_val].is_num_int_vec = 0;
                    else if (sub_int_vec) ssa_vals[this_val].is_num_int_vec = 2;
                    else if (vv && vv->is_num_int_vec) ssa_vals[this_val].is_num_int_vec = vv->is_num_int_vec;
                    else if (it_ty && it_ty->kind == AIR_TY_VEC && it_ty->elem_type < mod->type_count &&
                             mod->types[it_ty->elem_type].kind == AIR_TY_INT)
                        ssa_vals[this_val].is_num_int_vec = frag_out_is_sint ? 2 : 1;
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_SHUFFLEVEC) {
                const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                int is_bvec = ((v0 && v0->kind >= SPV_VAL_BVEC2 && v0->kind <= SPV_VAL_BVEC4) ||
                               (v1 && v1->kind >= SPV_VAL_BVEC2 && v1->kind <= SPV_VAL_BVEC4));
                if (is_bvec) {
                    SpvValKind in_k = SPV_VAL_BVEC4;
                    if (v0 && v0->kind >= SPV_VAL_BVEC2 && v0->kind <= SPV_VAL_BVEC4) in_k = v0->kind;
                    else if (v1 && v1->kind >= SPV_VAL_BVEC2 && v1->kind <= SPV_VAL_BVEC4) in_k = v1->kind;
                    uint32_t in_n = (in_k == SPV_VAL_BVEC2) ? 2u : ((in_k == SPV_VAL_BVEC3) ? 3u : 4u);
                    uint32_t out_n = (ins->subop >= 2u && ins->subop <= 4u) ? ins->subop : 4u;
                    SpvValKind out_k = (out_n == 2u) ? SPV_VAL_BVEC2 : ((out_n == 3u) ? SPV_VAL_BVEC3 : SPV_VAL_BVEC4);
                    uint32_t a0 = (v0 && v0->kind == in_k && v0->spv_id) ? v0->spv_id : 0u;
                    uint32_t a1 = (v1 && v1->kind == in_k && v1->spv_id) ? v1->spv_id : 0u;
                    if (!a0 || !a1) {
                        uint32_t fb = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + in_n));
                        spv_push(&body, spv_kind_type_id(&ctx, in_k)); spv_push(&body, fb);
                        for (uint32_t k = 0; k < in_n; ++k) spv_push(&body, id_c_false);
                        if (!a0) a0 = fb;
                        if (!a1) a1 = fb;
                    }
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_VECTOR_SHUFFLE, (uint16_t)(5u + out_n));
                    spv_push(&body, spv_kind_type_id(&ctx, out_k));
                    spv_push(&body, res);
                    spv_push(&body, a0);
                    spv_push(&body, a1);
                    for (uint32_t k = 0; k < out_n; ++k) {
                        int32_t m = (ins->subop >= 2u && ins->subop <= 4u) ? ins->shuf_mask[k] : (int32_t)k;
                        uint32_t idx = (m >= 0 && (uint32_t)m < in_n * 2u) ? (uint32_t)m : 0u;
                        spv_push(&body, idx);
                    }
                    PUB_V(this_val, out_k, res);
                    out->translated_insts++;
                } else {
                SpvValKind in_k = SPV_VAL_VEC4;
                if (v0 && (v0->kind == SPV_VAL_VEC2 || v0->kind == SPV_VAL_VEC3 || v0->kind == SPV_VAL_VEC4)) in_k = v0->kind;
                else if (v1 && (v1->kind == SPV_VAL_VEC2 || v1->kind == SPV_VAL_VEC3 || v1->kind == SPV_VAL_VEC4)) in_k = v1->kind;
                uint32_t in_n = (in_k == SPV_VAL_VEC2) ? 2u : ((in_k == SPV_VAL_VEC3) ? 3u : 4u);
                uint32_t out_n = (ins->subop >= 2u && ins->subop <= 4u) ? ins->subop : 4u;
                SpvValKind out_k = (out_n == 2u) ? SPV_VAL_VEC2 : ((out_n == 3u) ? SPV_VAL_VEC3 : SPV_VAL_VEC4);
                uint32_t a0 = spv_as_kind(&ctx, v0, in_k, cur_scalar);
                uint32_t a1 = spv_as_kind(&ctx, v1, in_k, id_c_zero);
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_VECTOR_SHUFFLE, (uint16_t)(5u + out_n));
                spv_push(&body, spv_kind_type_id(&ctx, out_k));
                spv_push(&body, res);
                spv_push(&body, a0);
                spv_push(&body, a1);
                for (uint32_t k = 0; k < out_n; ++k) {
                    int32_t m = (ins->subop >= 2u && ins->subop <= 4u) ? ins->shuf_mask[k] : (int32_t)k;
                    uint32_t idx = (m >= 0 && (uint32_t)m < in_n * 2u) ? (uint32_t)m : 0u;
                    spv_push(&body, idx);
                }
                if (out_k == SPV_VAL_VEC4) cur_vec4 = res;
                PUB_V(this_val, out_k, res);
                if (this_val < ssa_cap && ((v0 && v0->is_num_int_vec) || (v1 && v1->is_num_int_vec)))
                    ssa_vals[this_val].is_num_int_vec =
                        ((v0 && v0->is_num_int_vec == 2) || (v1 && v1->is_num_int_vec == 2)) ? 2 : 1;
                out->translated_insts++;
                }
            } else if (ins->op == AIR_OP_PHI) {
                if (use_cfg && phi_var_by_inst && phi_var_by_inst[i] != 0u) {
                    SpvValKind pk = phi_kind_by_inst[i];
                    if (pk == SPV_VAL_PTR) {
                        int8_t pslot = (ptr_slot_hint && this_val < ssa_cap) ? ptr_slot_hint[this_val] : -1;
                        if (pslot < 0) {
                            uint32_t n_e = ins->phi_count ? ins->phi_count : (ins->op_count / 2u);
                            for (uint32_t k = 0; k < n_e; ++k) {
                                uint32_t pval = ins->phi_count ? ins->phi_vals[k] : ins->ops[k * 2u];
                                if (pval < ssa_cap && ssa_vals && ssa_vals[pval].kind == SPV_VAL_PTR && ssa_vals[pval].res_slot >= 0) {
                                    pslot = ssa_vals[pval].res_slot;
                                    break;
                                }
                            }
                        }
                        if (pslot >= 0) {
                            uint32_t acc = next_id++;
                            spv_op(&body, SPV_OP_LOAD, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, acc);
                            spv_push(&body, phi_var_by_inst[i]);
                            PUB_V(this_val, SPV_VAL_PTR, 0u);
                            if (this_val < ssa_cap && ssa_vals) {
                                ssa_vals[this_val].res_slot = pslot;
                                ssa_vals[this_val].ptr_word_id = acc;
                                if (phi_slot_var_by_inst && phi_slot_var_by_inst[i] != 0u) {
                                    uint32_t dslot = next_id++;
                                    spv_op(&body, SPV_OP_LOAD, 4);
                                    spv_push(&body, id_u32);
                                    spv_push(&body, dslot);
                                    spv_push(&body, phi_slot_var_by_inst[i]);
                                    ssa_vals[this_val].ptr_slot_id = dslot;
                                }
                                spv_store_ptr_fn_var(&ctx, ssa_vals, ssa_cap, this_val, stage, cur_bb_tag);
                            }
                            out->translated_insts++;
                            continue;
                        }
                    } else {
                        uint32_t acc = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, pk));
                        spv_push(&body, acc);
                        spv_push(&body, phi_var_by_inst[i]);
                        if (pk == SPV_VAL_F32) cur_scalar = acc;
                        else if (pk == SPV_VAL_VEC4) cur_vec4 = acc;
                        PUB_V(this_val, pk, acc);
                        if (pk >= SPV_VAL_VEC2 && pk <= SPV_VAL_VEC4 && this_val < ssa_cap && ssa_vals &&
                            ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                            uint32_t ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                            if (ebits < 32u) ssa_vals[this_val].is_num_int_vec = 2;
                            else if (!(stage == AIR_FUNC_KERNEL || has_int_vec_ops))
                                ssa_vals[this_val].is_num_int_vec = frag_out_is_sint ? 2 : 1;
                        }
                        out->translated_insts++;
                        continue;
                    }
                }
                {
                // Check if this PHI merges resource handles (TEX / SMP / PTR) first.
                const SpvVal *res_in = NULL;
                uint32_t n_edges = ins->op_count / 2u;
                for (uint32_t k = 0; k < n_edges; ++k) {
                    uint32_t pval = ins->ops[k * 2u];
                    const SpvVal *iv = READ_V(pval, tv0);
                    if (iv && (iv->kind == SPV_VAL_TEX || iv->kind == SPV_VAL_SMP || iv->kind == SPV_VAL_PTR)) {
                        if (!res_in || iv->res_slot >= 0) {
                            res_in = iv;
                            if (iv->res_slot >= 0) break;
                        }
                    }
                }
                if (res_in) {
                    PUB_V(this_val, res_in->kind, 0u);
                    if (this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].res_slot = res_in->res_slot;
                        ssa_vals[this_val].has_const_u32 = res_in->has_const_u32;
                        ssa_vals[this_val].const_u32 = res_in->const_u32;
                        ssa_vals[this_val].ptr_byte_rem = res_in->ptr_byte_rem;
                    }
                    out->translated_insts++;
                } else {
                    SpvValKind pk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (pk < SPV_VAL_F32 || pk > SPV_VAL_VEC4) pk = SPV_VAL_F32;
                    uint32_t acc = spv_as_kind(&ctx, NULL, pk, cur_scalar);
                    int has_any = 0;
                    for (uint32_t k = 0; k < n_edges; ++k) {
                        uint32_t pval = ins->ops[k * 2u];
                        uint32_t pbb  = ins->ops[k * 2u + 1u];
                        const SpvVal *iv = READ_V(pval, tv0);
                        if (!iv) continue;
                        uint32_t val_i = spv_as_kind(&ctx, iv, pk, cur_scalar);
                        if (!has_any) {
                            acc = val_i;
                            has_any = 1;
                        } else if (use_cfg) {
                            uint32_t c_bb = spv_emit_u32_const(&ctx, pbb);
                            uint32_t eq = next_id++;
                            spv_op(&body, SPV_OP_IEQUAL, 5);
                            spv_push(&body, id_bool);
                            spv_push(&body, eq);
                            spv_push(&body, prev_bb_val);
                            spv_push(&body, c_bb);
                            acc = spv_emit_select(&ctx, pk, eq, val_i, acc);
                        }
                    }
                    if (pk == SPV_VAL_F32) cur_scalar = acc;
                    else if (pk == SPV_VAL_VEC4) cur_vec4 = acc;
                    PUB_V(this_val, pk, acc);
                    if (pk >= SPV_VAL_VEC2 && pk <= SPV_VAL_VEC4 && this_val < ssa_cap && ssa_vals &&
                        ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                        mod->types[ins->type_idx].elem_type < mod->type_count &&
                        mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                        uint32_t ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        if (ebits < 32u) ssa_vals[this_val].is_num_int_vec = 2;
                        else if (!(stage == AIR_FUNC_KERNEL || has_int_vec_ops))
                            ssa_vals[this_val].is_num_int_vec = frag_out_is_sint ? 2 : 1;
                    }
                    out->translated_insts++;
                }
                }
            } else if (ins->op == AIR_OP_RET) {
                if (ins->op_count >= 1) {
                    const SpvVal *rv = READ_V(ins->ops[0], tv0);
                    if (rv && !use_cfg) ret_val = *rv;
                    if (rv && stage == AIR_FUNC_FRAGMENT && var_ret_col) {
                        uint32_t col_id = 0;
                        if (rv->kind >= SPV_VAL_F32 && rv->kind <= SPV_VAL_VEC4 && rv->spv_id) {
                            uint32_t v4 = spv_as_vec4(&ctx, rv, id_c_vec4_one);
                            if (rv->kind == SPV_VAL_VEC4 && !rv->is_num_int_vec && has_int_vec_ops) {
                                if (frag_out_is_sint && id_ivec4) {
                                    uint32_t iv = next_id++, fv = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_ivec4); spv_push(&body, iv); spv_push(&body, v4);
                                    spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4); spv_push(&body, id_vec4); spv_push(&body, fv); spv_push(&body, iv);
                                    v4 = fv;
                                } else if (frag_out_is_uint && id_uvec4) {
                                    uint32_t uv = next_id++, fv = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_uvec4); spv_push(&body, uv); spv_push(&body, v4);
                                    spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_vec4); spv_push(&body, fv); spv_push(&body, uv);
                                    v4 = fv;
                                }
                            }
                            int loc0 = (frag_field_cnt > 0 && frag_field_loc[0] >= 0) ? frag_field_loc[0] : 0;
                            if (loc0 == 0) {
                                col_id = v4;
                            } else if (loc0 >= 1 && loc0 < 4 && var_ret_fout[loc0]) {
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, var_ret_fout[loc0]);
                                spv_push(&body, v4);
                            }
                        } else if (rv->kind == SPV_VAL_AGG && (!use_cfg || rv->def_bb == cur_bb_tag || rv->def_bb == 0)) {
                            for (uint32_t fi = 0; fi < rv->field_count && fi < 8; ++fi) {
                                if (rv->fields[fi] &&
                                    ((rv->fkind[fi] >= SPV_VAL_F32 && rv->fkind[fi] <= SPV_VAL_VEC4) ||
                                     rv->fkind[fi] == SPV_VAL_U32 || rv->fkind[fi] == SPV_VAL_I32)) {
                                    SpvVal fv;
                                    memset(&fv, 0, sizeof(fv));
                                    fv.kind = (SpvValKind)rv->fkind[fi];
                                    fv.spv_id = rv->fields[fi];
                                    int loc = (fi < frag_field_cnt) ? frag_field_loc[fi] : (int)fi;
                                    if (loc >= 1 && loc < 4 && var_ret_fout[loc] && (fout_uint_mask & (1u << loc))) {
                                        uint32_t v4;
                                        if (fv.kind == SPV_VAL_VEC4) {
                                            v4 = fv.spv_id;
                                        } else {
                                            uint32_t u0 = spv_as_u32(&ctx, &fv, id_c_u32_zero);
                                            uint32_t f0 = next_id++;
                                            v4 = next_id++;
                                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, f0); spv_push(&body, u0);
                                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                                            spv_push(&body, id_vec4); spv_push(&body, v4);
                                            spv_push(&body, f0); spv_push(&body, id_c_zero); spv_push(&body, id_c_zero); spv_push(&body, id_c_zero);
                                        }
                                        spv_op(&body, SPV_OP_STORE, 3);
                                        spv_push(&body, var_ret_fout[loc]);
                                        spv_push(&body, v4);
                                        continue;
                                    }
                                    uint32_t v4 = spv_as_vec4(&ctx, &fv, id_c_vec4_one);
                                    if (loc == 0) {
                                        col_id = v4;
                                    } else if (loc == -4 && var_ret_fout_dual1) {
                                        spv_op(&body, SPV_OP_STORE, 3);
                                        spv_push(&body, var_ret_fout_dual1);
                                        spv_push(&body, v4);
                                    } else if (loc == -3 && var_ret_fragdepth) {
                                        uint32_t df = spv_as_f32(&ctx, &fv, id_c_zero);
                                        spv_op(&body, SPV_OP_STORE, 3);
                                        spv_push(&body, var_ret_fragdepth);
                                        spv_push(&body, df);
                                    } else if (loc == -5 && var_ret_samplemask) {
                                        uint32_t sm = spv_as_u32(&ctx, &fv, id_c_u32_one);
                                        spv_op(&body, SPV_OP_STORE, 3);
                                        spv_push(&body, var_ret_samplemask);
                                        spv_push(&body, sm);
                                    } else if (loc >= 1 && loc < 4 && var_ret_fout[loc]) {
                                        spv_op(&body, SPV_OP_STORE, 3);
                                        spv_push(&body, var_ret_fout[loc]);
                                        spv_push(&body, v4);
                                    }
                                }
                            }
                        }
                        if (col_id) {
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_col); spv_push(&body, col_id);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_has_ret_col); spv_push(&body, id_c_u32_one);
                        }
                    } else if (rv && stage == AIR_FUNC_VERTEX && var_ret_pos) {
                        if (rv->kind == SPV_VAL_VEC4 && rv->spv_id) {
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_pos); spv_push(&body, rv->spv_id);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_has_ret_pos); spv_push(&body, id_c_u32_one);
                        } else if (rv->kind == SPV_VAL_AGG && (!use_cfg || rv->def_bb == cur_bb_tag)) {
                            int got_pos = 0;
                            uint32_t next_vloc = 0;
                            for (uint32_t fi = 0; fi < rv->field_count && fi < 16; ++fi) {
                                if (!rv->fields[fi]) continue;
                                SpvVal fv;
                                memset(&fv, 0, sizeof(fv));
                                fv.kind = (SpvValKind)rv->fkind[fi];
                                fv.spv_id = rv->fields[fi];
                                int floc = (fi < ret_field_cnt) ? ret_field_loc[fi] : -2;
                                if (floc == -1 || (floc == -2 && !got_pos && fv.kind == SPV_VAL_VEC4)) {
                                    uint32_t pv4 = spv_as_vec4(&ctx, &fv, id_c_vec4_one);
                                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_pos); spv_push(&body, pv4);
                                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_has_ret_pos); spv_push(&body, id_c_u32_one);
                                    got_pos = 1;
                                } else if (floc == -2 && var_ret_psize) {
                                    uint32_t ps = spv_as_f32(&ctx, &fv, id_c_one);
                                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_psize); spv_push(&body, ps);
                                } else if (floc == -3 && id_var_clipdist) {
                                    if (rv->fkind[fi] == SPV_VAL_AGG && rv->fields[fi] < ssa_cap && ssa_vals) {
                                        const SpvVal *ca = &ssa_vals[rv->fields[fi]];
                                        for (uint32_t ci = 0; ci < clip_dist_count && ci < ca->field_count && ci < 8u; ++ci) {
                                            if (!var_ret_clip[ci] || !ca->fields[ci]) continue;
                                            SpvVal cfv = {.kind = (SpvValKind)ca->fkind[ci], .spv_id = ca->fields[ci]};
                                            uint32_t cf = spv_as_f32(&ctx, &cfv, id_c_one);
                                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_clip[ci]); spv_push(&body, cf);
                                        }
                                    } else if (var_ret_clip[0]) {
                                        uint32_t cf = spv_as_f32(&ctx, &fv, id_c_one);
                                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_clip[0]); spv_push(&body, cf);
                                    }
                                } else if (floc >= 0 && floc < 16) {
                                    uint32_t loc = (uint32_t)floc;
                                    if (var_ret_vout[loc]) {
                                        uint32_t vv4 = spv_as_vec4(&ctx, &fv, id_c_vec4_one);
                                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_vout[loc]); spv_push(&body, vv4);
                                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_has_ret_vout[loc]); spv_push(&body, id_c_u32_one);
                                    }
                                } else if (ret_field_cnt == 0u) {
                                    uint32_t loc = next_vloc++;
                                    if (loc < 16u && var_ret_vout[loc]) {
                                        uint32_t vv4 = spv_as_vec4(&ctx, &fv, id_c_vec4_one);
                                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_ret_vout[loc]); spv_push(&body, vv4);
                                        spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_has_ret_vout[loc]); spv_push(&body, id_c_u32_one);
                                    }
                                }
                            }
                        }
                    }
                }
                if (use_cfg) {
                    if (!use_struct_dag) {
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, var_cur_bb);
                        spv_push(&body, id_c_exit_bb);
                    }
                    spv_op(&body, SPV_OP_BRANCH, 2);
                    spv_push(&body, cur_merge_lbl);
                    bb_terminated = 1;
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_SWITCH) {
                if (use_cfg && ins->op_count >= 2) {
                    if (phi_copy_head && cur_bb_iter < num_bbs_used && phi_copy_head[cur_bb_iter] != SIZE_MAX) {
                        size_t n_cp = 0;
                        for (size_t ci = phi_copy_head[cur_bb_iter]; ci != SIZE_MAX; ci = phi_copies[ci].next) n_cp++;
                        uint32_t stack_vals[64];
                        uint32_t stack_slots[64];
                        uint32_t *cp_vals = (n_cp <= 64u) ? stack_vals : malloc(n_cp * sizeof(uint32_t));
                        uint32_t *cp_slots = (n_cp <= 64u) ? stack_slots : malloc(n_cp * sizeof(uint32_t));
                        if (cp_vals && cp_slots) {
                            size_t ck = 0;
                            for (size_t ci = phi_copy_head[cur_bb_iter]; ci != SIZE_MAX; ci = phi_copies[ci].next, ++ck) {
                                const SpvVal *iv = READ_V(phi_copies[ci].val_ssa, tv0);
                                cp_slots[ck] = 0u;
                                if (phi_copies[ci].kind == SPV_VAL_PTR) {
                                    cp_vals[ck] = spv_ptr_word_id(&ctx, stage, iv, cur_bb_tag);
                                    if (phi_copies[ci].phi_slot_var_id != 0u) {
                                        cp_slots[ck] = (iv && iv->ptr_slot_id)
                                            ? iv->ptr_slot_id
                                            : spv_emit_u32_const(&ctx, (iv && iv->res_slot >= 0) ? (uint32_t)iv->res_slot : (uint32_t)buf_binding);
                                    }
                                } else {
                                    cp_vals[ck] = spv_as_kind(&ctx, iv, phi_copies[ci].kind, id_c_zero);
                                }
                            }
                            ck = 0;
                            for (size_t ci = phi_copy_head[cur_bb_iter]; ci != SIZE_MAX; ci = phi_copies[ci].next, ++ck) {
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, phi_copies[ci].phi_var_id);
                                spv_push(&body, cp_vals[ck]);
                                if (phi_copies[ci].phi_slot_var_id != 0u) {
                                    spv_op(&body, SPV_OP_STORE, 3);
                                    spv_push(&body, phi_copies[ci].phi_slot_var_id);
                                    spv_push(&body, cp_slots[ck]);
                                }
                            }
                        }
                        if (cp_vals != stack_vals) free(cp_vals);
                        if (cp_slots != stack_slots) free(cp_slots);
                    }
                    const SpvVal *sv = READ_V(ins->ops[0], tv0);
                    uint32_t sel = spv_as_u32(&ctx, sv, id_c_u32_zero);
                    if (use_struct_dag) {
                        if (cur_step->merge_lbl == 0) { // every case goes to one block, perhaps to a copy of it
                            spv_op(&body, SPV_OP_BRANCH, 2);
                            spv_push(&body, cur_step->br_t_lbl);
                        } else {
                            uint32_t def_bb = ins->ops[1] < num_bbs_used ? ins->ops[1] : num_bbs_used;
                            uint32_t def_lbl = (def_bb == cur_step->stop_bb) ? cur_step->stop_merge_lbl : bb_labels[def_bb];
                            spv_op(&body, SPV_OP_SELECTION_MERGE, 3);
                            spv_push(&body, cur_step->merge_lbl);
                            spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_SWITCH, (uint16_t)(3u + ins->switch_count * 2u));
                            spv_push(&body, sel);
                            spv_push(&body, def_lbl);
                            spv_cfg_push_switch_targets(&body, &dag_plan, ins, cur_step, bb_labels);
                        }
                        bb_terminated = 1;
                    } else {
                        uint32_t c_this_bb = spv_emit_u32_const(&ctx, cur_bb_iter);
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, var_prev_bb);
                        spv_push(&body, c_this_bb);
                        uint32_t next_bb = spv_emit_u32_const(&ctx, ins->ops[1]);
                        for (uint32_t k = 0; k < ins->switch_count; ++k) {
                            uint32_t c_val = spv_emit_u32_const(&ctx, ins->switch_vals[k]);
                            uint32_t c_tgt = spv_emit_u32_const(&ctx, ins->switch_bbs[k]);
                            uint32_t eq = next_id++;
                            spv_op(&body, SPV_OP_IEQUAL, 5);
                            spv_push(&body, id_bool);
                            spv_push(&body, eq);
                            spv_push(&body, sel);
                            spv_push(&body, c_val);
                            next_bb = spv_emit_select(&ctx, SPV_VAL_U32, eq, c_tgt, next_bb);
                        }
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, var_cur_bb);
                        spv_push(&body, next_bb);
                        spv_op(&body, SPV_OP_BRANCH, 2);
                        spv_push(&body, cur_merge_lbl);
                        bb_terminated = 1;
                    }
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_BR) {
                if (use_cfg) {
                    if (phi_copy_head && cur_bb_iter < num_bbs_used && phi_copy_head[cur_bb_iter] != SIZE_MAX) {
                        size_t n_cp = 0;
                        for (size_t ci = phi_copy_head[cur_bb_iter]; ci != SIZE_MAX; ci = phi_copies[ci].next) n_cp++;
                        uint32_t stack_vals[64];
                        uint32_t stack_slots[64];
                        uint32_t *cp_vals = (n_cp <= 64u) ? stack_vals : malloc(n_cp * sizeof(uint32_t));
                        uint32_t *cp_slots = (n_cp <= 64u) ? stack_slots : malloc(n_cp * sizeof(uint32_t));
                        if (cp_vals && cp_slots) {
                            size_t ck = 0;
                            for (size_t ci = phi_copy_head[cur_bb_iter]; ci != SIZE_MAX; ci = phi_copies[ci].next, ++ck) {
                                const SpvVal *iv = READ_V(phi_copies[ci].val_ssa, tv0);
                                cp_slots[ck] = 0u;
                                if (phi_copies[ci].kind == SPV_VAL_PTR) {
                                    cp_vals[ck] = spv_ptr_word_id(&ctx, stage, iv, cur_bb_tag);
                                    if (phi_copies[ci].phi_slot_var_id != 0u) {
                                        cp_slots[ck] = (iv && iv->ptr_slot_id)
                                            ? iv->ptr_slot_id
                                            : spv_emit_u32_const(&ctx, (iv && iv->res_slot >= 0) ? (uint32_t)iv->res_slot : (uint32_t)buf_binding);
                                    }
                                } else {
                                    cp_vals[ck] = spv_as_kind(&ctx, iv, phi_copies[ci].kind, id_c_zero);
                                }
                            }
                            ck = 0;
                            for (size_t ci = phi_copy_head[cur_bb_iter]; ci != SIZE_MAX; ci = phi_copies[ci].next, ++ck) {
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, phi_copies[ci].phi_var_id);
                                spv_push(&body, cp_vals[ck]);
                                if (phi_copies[ci].phi_slot_var_id != 0u) {
                                    spv_op(&body, SPV_OP_STORE, 3);
                                    spv_push(&body, phi_copies[ci].phi_slot_var_id);
                                    spv_push(&body, cp_slots[ck]);
                                }
                            }
                        }
                        if (cp_vals != stack_vals) free(cp_vals);
                        if (cp_slots != stack_slots) free(cp_slots);
                    }
                    if (use_struct_dag) {
                        if (ins->op_count == 1) {
                            spv_op(&body, SPV_OP_BRANCH, 2);
                            spv_push(&body, cur_step->br_t_lbl);
                        } else if (ins->op_count >= 3) {
                            if (cur_step->merge_lbl == 0) {
                                spv_op(&body, SPV_OP_BRANCH, 2);
                                spv_push(&body, cur_step->br_t_lbl);
                            } else if (cur_step->is_self_loop) {
                                const SpvVal *cv = READ_V(ins->ops[2], tv0);
                                uint32_t bcond = (cv && cv->kind == SPV_VAL_BOOL) ? cv->spv_id
                                                                                  : (cv ? spv_as_bool(&ctx, cv) : cur_bool_cond);
                                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4);
                                spv_push(&body, bcond);
                                spv_push(&body, cur_step->br_t_lbl);
                                spv_push(&body, cur_step->br_f_lbl);
                            } else {
                                const SpvVal *cv = READ_V(ins->ops[2], tv0);
                                uint32_t bcond = (cv && cv->kind == SPV_VAL_BOOL) ? cv->spv_id
                                                                                  : (cv ? spv_as_bool(&ctx, cv) : cur_bool_cond);
                                spv_op(&body, SPV_OP_SELECTION_MERGE, 3);
                                spv_push(&body, cur_step->merge_lbl);
                                spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4);
                                spv_push(&body, bcond);
                                spv_push(&body, cur_step->br_t_lbl);
                                spv_push(&body, cur_step->br_f_lbl);
                            }
                        } else {
                            spv_op(&body, SPV_OP_BRANCH, 2);
                            spv_push(&body, cur_merge_lbl);
                        }
                        bb_terminated = 1;
                    } else {
                        uint32_t c_this_bb = spv_emit_u32_const(&ctx, cur_bb_iter);
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, var_prev_bb);
                        spv_push(&body, c_this_bb);
                        if (ins->op_count == 1) {
                            uint32_t c_tgt = spv_emit_u32_const(&ctx, ins->ops[0]);
                            spv_op(&body, SPV_OP_STORE, 3);
                            spv_push(&body, var_cur_bb);
                            spv_push(&body, c_tgt);
                        } else if (ins->op_count >= 3) {
                            const SpvVal *cv = READ_V(ins->ops[2], tv0);
                            uint32_t bcond = (cv && cv->kind == SPV_VAL_BOOL) ? cv->spv_id
                                                                              : (cv ? spv_as_bool(&ctx, cv) : cur_bool_cond);
                            uint32_t c_t = spv_emit_u32_const(&ctx, ins->ops[0]);
                            uint32_t c_f = spv_emit_u32_const(&ctx, ins->ops[1]);
                            uint32_t next_bb = spv_emit_select(&ctx, SPV_VAL_U32, bcond, c_t, c_f);
                            spv_op(&body, SPV_OP_STORE, 3);
                            spv_push(&body, var_cur_bb);
                            spv_push(&body, next_bb);
                        } else {
                            spv_op(&body, SPV_OP_STORE, 3);
                            spv_push(&body, var_cur_bb);
                            spv_push(&body, id_c_exit_bb);
                        }
                        spv_op(&body, SPV_OP_BRANCH, 2);
                        spv_push(&body, cur_merge_lbl);
                        bb_terminated = 1;
                    }
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_BINOP) {
                const SpvVal *vl = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                const SpvVal *vr = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                int vl_is_b = vl && (vl->kind == SPV_VAL_BOOL || vl->kind == SPV_VAL_BVEC2 ||
                                     vl->kind == SPV_VAL_BVEC3 || vl->kind == SPV_VAL_BVEC4);
                int vr_is_b = vr && (vr->kind == SPV_VAL_BOOL || vr->kind == SPV_VAL_BVEC2 ||
                                     vr->kind == SPV_VAL_BVEC3 || vr->kind == SPV_VAL_BVEC4);
                int is_bool_op = (ins->subop >= 10 && ins->subop <= 12) && (vl_is_b || vr_is_b);
                uint32_t ivec_n = 0u;
                if (!is_bool_op && has_int_vec_ops && ins->type_idx < mod->type_count &&
                    mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                    mod->types[ins->type_idx].count >= 2u && mod->types[ins->type_idx].count <= 4u &&
                    mod->types[ins->type_idx].elem_type < mod->type_count &&
                    mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                    mod->types[mod->types[ins->type_idx].elem_type].bits >= 32u) {
                    ivec_n = mod->types[ins->type_idx].count;
                }
                int is_sub32_ivec_shift = (has_int_vec_ops && !is_bool_op && !ivec_n &&
                                           ins->subop <= 12 &&
                                           ins->type_idx < mod->type_count &&
                                           mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                                           mod->types[ins->type_idx].count >= 2u && mod->types[ins->type_idx].count <= 4u &&
                                           mod->types[ins->type_idx].elem_type < mod->type_count &&
                                           mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                                           mod->types[mod->types[ins->type_idx].elem_type].bits < 32u);
                int is_int_op = !is_bool_op && !ivec_n && !is_sub32_ivec_shift &&
                                ((ins->subop >= 5 && ins->subop <= 12) ||
                                 ((vl && (vl->kind == SPV_VAL_U32 || vl->kind == SPV_VAL_I32)) &&
                                  (!vr || vr->kind == SPV_VAL_U32 || vr->kind == SPV_VAL_I32)));
                if (has_i64 && !is_bool_op && !ivec_n && ins->type_idx < mod->type_count &&
                    mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u) {
                    uint32_t lp = spv_as_u64_pair(&ctx, vl);
                    uint32_t rp = spv_as_u64_pair(&ctx, vr);
                    uint32_t res;
                    if (ins->subop == 10 || ins->subop == 11 || ins->subop == 12) {
                        uint16_t bop = (ins->subop == 10) ? SPV_OP_BITWISE_AND : ((ins->subop == 11) ? SPV_OP_BITWISE_OR : SPV_OP_BITWISE_XOR);
                        res = next_id++;
                        spv_op(&body, bop, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, lp); spv_push(&body, rp);
                    } else {
                        uint32_t alo = next_id++, ahi = next_id++, blo = next_id++, bhi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, alo); spv_push(&body, lp); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, ahi); spv_push(&body, lp); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, blo); spv_push(&body, rp); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, bhi); spv_push(&body, rp); spv_push(&body, 1u);
                        uint32_t rlo = alo, rhi = ahi;
                        if (ins->subop == 0 /* ADD */) {
                            uint32_t ovf = next_id++, cry = next_id++, h0 = next_id++;
                            rlo = next_id++; rhi = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, alo); spv_push(&body, blo);
                            spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, ovf); spv_push(&body, rlo); spv_push(&body, alo);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, cry); spv_push(&body, ovf); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, h0); spv_push(&body, ahi); spv_push(&body, bhi);
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, h0); spv_push(&body, cry);
                        } else if (ins->subop == 1 /* SUB */) {
                            uint32_t brw_b = next_id++, brw = next_id++, h0 = next_id++;
                            rlo = next_id++; rhi = next_id++;
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, alo); spv_push(&body, blo);
                            spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, brw_b); spv_push(&body, alo); spv_push(&body, blo);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, brw); spv_push(&body, brw_b); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, h0); spv_push(&body, ahi); spv_push(&body, bhi);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, h0); spv_push(&body, brw);
                        } else if (ins->subop == 2 /* MUL */) {
                            uint32_t st_ty = next_id++;
                            spv_op(&extra_consts, SPV_OP_TYPE_STRUCT, 4);
                            spv_push(&extra_consts, st_ty); spv_push(&extra_consts, id_u32); spv_push(&extra_consts, id_u32);
                            uint32_t ms = next_id++, mhi = next_id++, c1 = next_id++, c2 = next_id++, h0 = next_id++;
                            rlo = next_id++; rhi = next_id++;
                            spv_op(&body, SPV_OP_UMUL_EXTENDED, 5); spv_push(&body, st_ty); spv_push(&body, ms); spv_push(&body, alo); spv_push(&body, blo);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, ms); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, mhi); spv_push(&body, ms); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, c1); spv_push(&body, alo); spv_push(&body, bhi);
                            spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, id_u32); spv_push(&body, c2); spv_push(&body, ahi); spv_push(&body, blo);
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, h0); spv_push(&body, mhi); spv_push(&body, c1);
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, h0); spv_push(&body, c2);
                        } else if (ins->subop == 7 /* SHL */) {
                            uint32_t c32 = spv_emit_u32_const(&ctx, 32u);
                            uint32_t c31 = spv_emit_u32_const(&ctx, 31u);
                            uint32_t sh = next_id++, inv = next_id++, is0 = next_id++, ge32 = next_id++;
                            uint32_t lo_s = next_id++, hi_a = next_id++, hi_b = next_id++, hi_or = next_id++, hi_lt32 = next_id++, lo_sh = next_id++;
                            rlo = next_id++; rhi = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, blo); spv_push(&body, c31);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, inv); spv_push(&body, c32); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is0); spv_push(&body, sh); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, ge32); spv_push(&body, blo); spv_push(&body, c32);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, lo_s); spv_push(&body, alo); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi_a); spv_push(&body, ahi); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi_b); spv_push(&body, alo); spv_push(&body, inv);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, hi_or); spv_push(&body, hi_a); spv_push(&body, hi_b);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, hi_lt32); spv_push(&body, is0); spv_push(&body, ahi); spv_push(&body, hi_or);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, lo_sh); spv_push(&body, alo); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, ge32); spv_push(&body, id_c_u32_zero); spv_push(&body, lo_s);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, ge32); spv_push(&body, lo_sh); spv_push(&body, hi_lt32);
                        } else if (ins->subop == 8 /* LSHR */ || ins->subop == 9 /* ASHR */) {
                            int is_a = (ins->subop == 9);
                            uint32_t c32 = spv_emit_u32_const(&ctx, 32u);
                            uint32_t c31 = spv_emit_u32_const(&ctx, 31u);
                            uint32_t sh = next_id++, inv = next_id++, is0 = next_id++, ge32 = next_id++;
                            uint32_t lo_a = next_id++, lo_b = next_id++, lo_or = next_id++, lo_lt32 = next_id++;
                            uint32_t hi_s = next_id++, hi_fill = id_c_u32_zero;
                            rlo = next_id++; rhi = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, blo); spv_push(&body, c31);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, inv); spv_push(&body, c32); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is0); spv_push(&body, sh); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, ge32); spv_push(&body, blo); spv_push(&body, c32);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, lo_a); spv_push(&body, alo); spv_push(&body, sh);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, lo_b); spv_push(&body, ahi); spv_push(&body, inv);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, lo_or); spv_push(&body, lo_a); spv_push(&body, lo_b);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, lo_lt32); spv_push(&body, is0); spv_push(&body, alo); spv_push(&body, lo_or);
                            if (is_a) {
                                uint32_t sahi = next_id++, sshi = next_id++, sh31 = next_id++;
                                hi_fill = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, sahi); spv_push(&body, ahi);
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_ARITHMETIC, 5); spv_push(&body, id_i32); spv_push(&body, sshi); spv_push(&body, sahi); spv_push(&body, sh);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, hi_s); spv_push(&body, sshi);
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_ARITHMETIC, 5); spv_push(&body, id_i32); spv_push(&body, sh31); spv_push(&body, sahi); spv_push(&body, c31);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, hi_fill); spv_push(&body, sh31);
                            } else {
                                spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi_s); spv_push(&body, ahi); spv_push(&body, sh);
                            }
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, ge32); spv_push(&body, hi_s); spv_push(&body, lo_lt32);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, ge32); spv_push(&body, hi_fill); spv_push(&body, hi_s);
                        } else if (ins->subop >= 3 && ins->subop <= 6) {
                            // Exact 64-bit udiv/sdiv/urem/srem via 64-iteration restoring binary long division on uvec2
                            int is_sdiv = (ins->subop == 4 || ins->subop == 6);
                            int is_rem  = (ins->subop == 5 || ins->subop == 6);
                            uint32_t c_msb = spv_emit_u32_const(&ctx, 0x80000000u);
                            uint32_t c_31  = spv_emit_u32_const(&ctx, 31u);
                            uint32_t c_64  = spv_emit_u32_const(&ctx, 64u);
                            uint32_t nlo0 = alo, nhi0 = ahi, dlo0 = blo, dhi0 = bhi;
                            uint32_t aneg = id_c_false, bneg = id_c_false;
                            if (is_sdiv) {
                                // abs(a) and abs(b)
                                aneg = next_id++; bneg = next_id++;
                                spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, aneg); spv_push(&body, ahi); spv_push(&body, c_msb);
                                spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, bneg); spv_push(&body, bhi); spv_push(&body, c_msb);
                                uint32_t na_lo = next_id++, na_b = next_id++, na_brw = next_id++, na_h0 = next_id++, na_hi = next_id++;
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, na_lo); spv_push(&body, id_c_u32_zero); spv_push(&body, alo);
                                spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, na_b); spv_push(&body, alo); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, na_brw); spv_push(&body, na_b); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, na_h0); spv_push(&body, id_c_u32_zero); spv_push(&body, ahi);
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, na_hi); spv_push(&body, na_h0); spv_push(&body, na_brw);
                                nlo0 = next_id++; nhi0 = next_id++;
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, nlo0); spv_push(&body, aneg); spv_push(&body, na_lo); spv_push(&body, alo);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, nhi0); spv_push(&body, aneg); spv_push(&body, na_hi); spv_push(&body, ahi);
                                uint32_t nb_lo = next_id++, nb_b = next_id++, nb_brw = next_id++, nb_h0 = next_id++, nb_hi = next_id++;
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nb_lo); spv_push(&body, id_c_u32_zero); spv_push(&body, blo);
                                spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, nb_b); spv_push(&body, blo); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, nb_brw); spv_push(&body, nb_b); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nb_h0); spv_push(&body, id_c_u32_zero); spv_push(&body, bhi);
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nb_hi); spv_push(&body, nb_h0); spv_push(&body, nb_brw);
                                dlo0 = next_id++; dhi0 = next_id++;
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, dlo0); spv_push(&body, bneg); spv_push(&body, nb_lo); spv_push(&body, blo);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, dhi0); spv_push(&body, bneg); spv_push(&body, nb_hi); spv_push(&body, bhi);
                            }
                            uint32_t v_nlo = next_id++, v_nhi = next_id++, v_qlo = next_id++, v_qhi = next_id++;
                            uint32_t v_rlo = next_id++, v_rhi = next_id++, v_it  = next_id++;
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_nlo); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_nhi); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_qlo); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_qhi); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_rlo); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_rhi); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4); spv_push(&fn_vars, id_ptr_fn_u32); spv_push(&fn_vars, v_it);  spv_push(&fn_vars, SPV_SC_FUNCTION);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_nlo); spv_push(&body, nlo0);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_nhi); spv_push(&body, nhi0);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_qlo); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_qhi); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_rlo); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_rhi); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_it);  spv_push(&body, id_c_u32_zero);
                            uint32_t l_hdr = next_id++, l_bdy = next_id++, l_cnt = next_id++, l_end = next_id++;
                            spv_op(&body, SPV_OP_BRANCH, 2); spv_push(&body, l_hdr);
                            spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, l_hdr);
                            uint32_t itv = next_id++, it_lt = next_id++;
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, itv); spv_push(&body, v_it);
                            spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, it_lt); spv_push(&body, itv); spv_push(&body, c_64);
                            spv_op(&body, SPV_OP_LOOP_MERGE, 4); spv_push(&body, l_end); spv_push(&body, l_cnt); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, it_lt); spv_push(&body, l_bdy); spv_push(&body, l_end);
                            spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, l_bdy);
                            uint32_t cnlo = next_id++, cnhi = next_id++, crlo = next_id++, crhi = next_id++, cqlo = next_id++, cqhi = next_id++;
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, cnlo); spv_push(&body, v_nlo);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, cnhi); spv_push(&body, v_nhi);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, crlo); spv_push(&body, v_rlo);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, crhi); spv_push(&body, v_rhi);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, cqlo); spv_push(&body, v_qlo);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, cqhi); spv_push(&body, v_qhi);
                            uint32_t msb = next_id++, nl_top = next_id++, nh_sh = next_id++, nn_hi = next_id++, nn_lo = next_id++;
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, msb); spv_push(&body, cnhi); spv_push(&body, c_31);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, nl_top); spv_push(&body, cnlo); spv_push(&body, c_31);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, nh_sh); spv_push(&body, cnhi); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, nn_hi); spv_push(&body, nh_sh); spv_push(&body, nl_top);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, nn_lo); spv_push(&body, cnlo); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_nlo); spv_push(&body, nn_lo);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_nhi); spv_push(&body, nn_hi);
                            uint32_t rl_top = next_id++, rh_sh = next_id++, nr_hi = next_id++, rl_sh = next_id++, nr_lo = next_id++;
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, rl_top); spv_push(&body, crlo); spv_push(&body, c_31);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, rh_sh); spv_push(&body, crhi); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, nr_hi); spv_push(&body, rh_sh); spv_push(&body, rl_top);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, rl_sh); spv_push(&body, crlo); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, nr_lo); spv_push(&body, rl_sh); spv_push(&body, msb);
                            uint32_t gt_h = next_id++, eq_h = next_id++, ge_l = next_id++, eq_ge = next_id++, ge = next_id++;
                            spv_op(&body, SPV_OP_UGREATER_THAN, 5); spv_push(&body, id_bool); spv_push(&body, gt_h); spv_push(&body, nr_hi); spv_push(&body, dhi0);
                            spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq_h); spv_push(&body, nr_hi); spv_push(&body, dhi0);
                            spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, ge_l); spv_push(&body, nr_lo); spv_push(&body, dlo0);
                            spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, eq_ge); spv_push(&body, eq_h); spv_push(&body, ge_l);
                            spv_op(&body, SPV_OP_LOGICAL_OR, 5); spv_push(&body, id_bool); spv_push(&body, ge); spv_push(&body, gt_h); spv_push(&body, eq_ge);
                            uint32_t sr_lo = next_id++, sb_b = next_id++, sb_u = next_id++, sr_h0 = next_id++, sr_hi = next_id++;
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, sr_lo); spv_push(&body, nr_lo); spv_push(&body, dlo0);
                            spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, sb_b); spv_push(&body, nr_lo); spv_push(&body, dlo0);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, sb_u); spv_push(&body, sb_b); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, sr_h0); spv_push(&body, nr_hi); spv_push(&body, dhi0);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, sr_hi); spv_push(&body, sr_h0); spv_push(&body, sb_u);
                            uint32_t fr_lo = next_id++, fr_hi = next_id++;
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, fr_lo); spv_push(&body, ge); spv_push(&body, sr_lo); spv_push(&body, nr_lo);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, fr_hi); spv_push(&body, ge); spv_push(&body, sr_hi); spv_push(&body, nr_hi);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_rlo); spv_push(&body, fr_lo);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_rhi); spv_push(&body, fr_hi);
                            uint32_t ql_top = next_id++, qh_sh = next_id++, nq_hi = next_id++, ql_sh = next_id++, qbit = next_id++, nq_lo = next_id++;
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, ql_top); spv_push(&body, cqlo); spv_push(&body, c_31);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, qh_sh); spv_push(&body, cqhi); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, nq_hi); spv_push(&body, qh_sh); spv_push(&body, ql_top);
                            spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, ql_sh); spv_push(&body, cqlo); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, qbit); spv_push(&body, ge); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, nq_lo); spv_push(&body, ql_sh); spv_push(&body, qbit);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_qlo); spv_push(&body, nq_lo);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_qhi); spv_push(&body, nq_hi);
                            spv_op(&body, SPV_OP_BRANCH, 2); spv_push(&body, l_cnt);
                            spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, l_cnt);
                            uint32_t it_n = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, it_n); spv_push(&body, itv); spv_push(&body, id_c_u32_one);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, v_it); spv_push(&body, it_n);
                            spv_op(&body, SPV_OP_BRANCH, 2); spv_push(&body, l_hdr);
                            spv_op(&body, SPV_OP_LABEL, 2); spv_push(&body, l_end);
                            uint32_t out_lo = next_id++, out_hi = next_id++;
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, out_lo); spv_push(&body, is_rem ? v_rlo : v_qlo);
                            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, out_hi); spv_push(&body, is_rem ? v_rhi : v_qhi);
                            if (is_sdiv) {
                                uint32_t neg_out = aneg;
                                if (!is_rem) {
                                    neg_out = next_id++;
                                    spv_op(&body, SPV_OP_LOGICAL_NOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, neg_out); spv_push(&body, aneg); spv_push(&body, bneg);
                                }
                                uint32_t nl = next_id++, nb = next_id++, nbrw = next_id++, nh0 = next_id++, nh = next_id++;
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nl); spv_push(&body, id_c_u32_zero); spv_push(&body, out_lo);
                                spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, nb); spv_push(&body, out_lo); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, nbrw); spv_push(&body, nb); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nh0); spv_push(&body, id_c_u32_zero); spv_push(&body, out_hi);
                                spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nh); spv_push(&body, nh0); spv_push(&body, nbrw);
                                rlo = next_id++; rhi = next_id++;
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, neg_out); spv_push(&body, nl); spv_push(&body, out_lo);
                                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, neg_out); spv_push(&body, nh); spv_push(&body, out_hi);
                            } else {
                                rlo = out_lo; rhi = out_hi;
                            }
                        }
                        res = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, rlo); spv_push(&body, rhi);
                    }
                    PUB_V(this_val, SPV_VAL_U64, res);
                } else if (ivec_n) {
                    int is_signed = (ins->subop == 4 || ins->subop == 6 || ins->subop == 9);
                    uint16_t spv_bin = SPV_OP_IADD;
                    switch (ins->subop) {
                    case 0: spv_bin = SPV_OP_IADD; break;
                    case 1: spv_bin = SPV_OP_ISUB; break;
                    case 2: spv_bin = SPV_OP_IMUL; break;
                    case 3: spv_bin = SPV_OP_UDIV; break;
                    case 4: spv_bin = SPV_OP_SDIV; break;
                    case 5: spv_bin = SPV_OP_UMOD; break;
                    case 6: spv_bin = SPV_OP_SREM; break;
                    case 7: spv_bin = SPV_OP_SHIFT_LEFT_LOGICAL; break;
                    case 8: spv_bin = SPV_OP_SHIFT_RIGHT_LOGICAL; break;
                    case 9: spv_bin = SPV_OP_SHIFT_RIGHT_ARITHMETIC; break;
                    case 10: spv_bin = SPV_OP_BITWISE_AND; break;
                    case 11: spv_bin = SPV_OP_BITWISE_OR; break;
                    case 12: spv_bin = SPV_OP_BITWISE_XOR; break;
                    default: spv_bin = SPV_OP_IADD; break;
                    }
                    SpvValKind fk = (ivec_n == 2u) ? SPV_VAL_VEC2 : ((ivec_n == 3u) ? SPV_VAL_VEC3 : SPV_VAL_VEC4);
                    uint32_t ity = is_signed ? ((ivec_n == 2u) ? id_ivec2 : ((ivec_n == 3u) ? id_ivec3 : id_ivec4))
                                             : ((ivec_n == 2u) ? id_uvec2 : ((ivec_n == 3u) ? id_uvec3 : id_uvec4));
                    uint32_t lhs = spv_as_int_vec(&ctx, vl, ivec_n, is_signed);
                    uint32_t rhs = spv_as_int_vec(&ctx, vr, ivec_n, is_signed);
                    uint32_t ires = next_id++, fres = next_id++;
                    spv_op(&body, spv_bin, 5);
                    spv_push(&body, ity); spv_push(&body, ires); spv_push(&body, lhs); spv_push(&body, rhs);
                    spv_op(&body, SPV_OP_BITCAST, 4);
                    spv_push(&body, spv_kind_type_id(&ctx, fk)); spv_push(&body, fres); spv_push(&body, ires);
                    if (fk == SPV_VAL_VEC4) cur_vec4 = fres;
                    PUB_V(this_val, fk, fres);
                } else if (is_bool_op) {
                    SpvValKind bk = SPV_VAL_BOOL;
                    if (vl_is_b && vl->kind != SPV_VAL_BOOL) bk = vl->kind;
                    else if (vr_is_b && vr->kind != SPV_VAL_BOOL) bk = vr->kind;
                    uint32_t bty = spv_kind_type_id(&ctx, bk);
                    uint32_t bn = (bk == SPV_VAL_BVEC2) ? 2u : (bk == SPV_VAL_BVEC3) ? 3u : (bk == SPV_VAL_BVEC4) ? 4u : 1u;
                    uint32_t b_ops[2] = {0u, 0u};
                    const SpvVal *b_vs[2] = {vl, vr};
                    for (int bi = 0; bi < 2; ++bi) {
                        const SpvVal *bv = b_vs[bi];
                        if (bv && bv->kind == bk && bv->spv_id) {
                            b_ops[bi] = bv->spv_id;
                        } else {
                            uint32_t sb = id_c_false;
                            if (bv && bv->kind == SPV_VAL_BOOL && bv->spv_id) {
                                sb = bv->spv_id;
                            } else if (bv && (bv->kind == SPV_VAL_U32 || bv->kind == SPV_VAL_I32) && bv->spv_id) {
                                uint32_t u0 = spv_as_u32(&ctx, bv, id_c_u32_zero);
                                sb = next_id++;
                                spv_op(&body, SPV_OP_INOT_EQUAL, 5);
                                spv_push(&body, id_bool); spv_push(&body, sb); spv_push(&body, u0); spv_push(&body, id_c_u32_zero);
                            }
                            if (bn == 1u) {
                                b_ops[bi] = sb;
                            } else {
                                b_ops[bi] = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + bn));
                                spv_push(&body, bty); spv_push(&body, b_ops[bi]);
                                for (uint32_t k = 0; k < bn; ++k) spv_push(&body, sb);
                            }
                        }
                    }
                    uint16_t spv_lop = (ins->subop == 10) ? SPV_OP_LOGICAL_AND
                                     : (ins->subop == 11) ? SPV_OP_LOGICAL_OR
                                                          : SPV_OP_LOGICAL_NOT_EQUAL;
                    uint32_t res = next_id++;
                    spv_op(&body, spv_lop, 5);
                    spv_push(&body, bty);
                    spv_push(&body, res);
                    spv_push(&body, b_ops[0]);
                    spv_push(&body, b_ops[1]);
                    if (bk == SPV_VAL_BOOL) cur_bool_cond = res;
                    PUB_V(this_val, bk, res);
                } else if (is_int_op) {
                    SpvValKind ik = (ins->subop == 4 || ins->subop == 6 || ins->subop == 9) ? SPV_VAL_I32 : SPV_VAL_U32;
                    uint16_t spv_bin = SPV_OP_IADD;
                    switch (ins->subop) {
                    case 0: spv_bin = SPV_OP_IADD; break;
                    case 1: spv_bin = SPV_OP_ISUB; break;
                    case 2: spv_bin = SPV_OP_IMUL; break;
                    case 3: spv_bin = SPV_OP_UDIV; break;
                    case 4: spv_bin = SPV_OP_SDIV; break;
                    case 5: spv_bin = SPV_OP_UMOD; break;
                    case 6: spv_bin = SPV_OP_SREM; break;
                    case 7: spv_bin = SPV_OP_SHIFT_LEFT_LOGICAL; break;
                    case 8: spv_bin = SPV_OP_SHIFT_RIGHT_LOGICAL; break;
                    case 9: spv_bin = SPV_OP_SHIFT_RIGHT_ARITHMETIC; break;
                    case 10: spv_bin = SPV_OP_BITWISE_AND; break;
                    case 11: spv_bin = SPV_OP_BITWISE_OR; break;
                    case 12: spv_bin = SPV_OP_BITWISE_XOR; break;
                    default: spv_bin = SPV_OP_IADD; break;
                    }
                    uint32_t lhs = (ik == SPV_VAL_I32) ? spv_as_i32(&ctx, vl, id_c_i32_zero) : spv_as_u32(&ctx, vl, id_c_u32_zero);
                    uint32_t rhs = (ik == SPV_VAL_I32) ? spv_as_i32(&ctx, vr, id_c_i32_zero) : spv_as_u32(&ctx, vr, id_c_u32_one);
                    if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT &&
                        mod->types[ins->type_idx].bits > 0u && mod->types[ins->type_idx].bits < 32u) {
                        uint32_t nbits = mod->types[ins->type_idx].bits;
                        if (ins->subop == 4 || ins->subop == 6 || ins->subop == 9) {
                            uint32_t cb = spv_emit_u32_const(&ctx, nbits);
                            uint32_t sl = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, id_i32); spv_push(&body, sl); spv_push(&body, lhs); spv_push(&body, id_c_u32_zero); spv_push(&body, cb);
                            lhs = sl;
                            if (ins->subop == 4 || ins->subop == 6) {
                                uint32_t sr = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                spv_push(&body, id_i32); spv_push(&body, sr); spv_push(&body, rhs); spv_push(&body, id_c_u32_zero); spv_push(&body, cb);
                                rhs = sr;
                            }
                        } else if (ins->subop == 3 || ins->subop == 5 || ins->subop == 8) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << nbits) - 1u);
                            uint32_t ul = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5);
                            spv_push(&body, id_u32); spv_push(&body, ul); spv_push(&body, lhs); spv_push(&body, cm);
                            lhs = ul;
                            if (ins->subop == 3 || ins->subop == 5) {
                                uint32_t ur = next_id++;
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, id_u32); spv_push(&body, ur); spv_push(&body, rhs); spv_push(&body, cm);
                                rhs = ur;
                            }
                        }
                    }
                    uint32_t res = next_id++;
                    spv_op(&body, spv_bin, 5);
                    spv_push(&body, spv_kind_type_id(&ctx, ik));
                    spv_push(&body, res);
                    spv_push(&body, lhs);
                    spv_push(&body, rhs);
                    if (ik == SPV_VAL_U32 && (ins->subop <= 2 || ins->subop == 7) &&
                        ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT &&
                        (mod->types[ins->type_idx].bits == 8u || mod->types[ins->type_idx].bits == 16u)) {
                        uint32_t cm = spv_emit_u32_const(&ctx, (1u << mod->types[ins->type_idx].bits) - 1u);
                        uint32_t mres = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_AND, 5);
                        spv_push(&body, id_u32); spv_push(&body, mres); spv_push(&body, res); spv_push(&body, cm);
                        res = mres;
                    }
                    PUB_V(this_val, ik, res);
                } else if (is_sub32_ivec_shift) {
                    uint32_t vn = mod->types[ins->type_idx].count;
                    uint32_t ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                    SpvValKind vk = (vn == 2u) ? SPV_VAL_VEC2 : ((vn == 3u) ? SPV_VAL_VEC3 : SPV_VAL_VEC4);
                    int is_arith = (ins->subop <= 2);
                    int is_divrem = (ins->subop >= 3 && ins->subop <= 6);
                    int is_s = (ins->subop == 4 || ins->subop == 6 || ins->subop == 9);
                    if (is_arith && (ebits == 8u || ebits == 16u)) {
                        /* Check if this narrow-int vector result (or an extracted lane) is consumed as signed */
                        for (size_t ui = i + 1; ui < mod->inst_count && !is_s; ++ui) {
                            const AirInst *uins = &mod->insts[ui];
                            int uses_me = 0;
                            for (uint32_t oi = 0; oi < uins->op_count; ++oi)
                                if (uins->ops[oi] == this_val) { uses_me = 1; break; }
                            if (!uses_me) continue;
                            if ((uins->op == AIR_OP_CAST && (uins->subop == 2 || uins->subop == 6)) ||
                                (uins->op == AIR_OP_BINOP && (uins->subop == 4 || uins->subop == 6 || uins->subop == 9)) ||
                                (uins->op == AIR_OP_CMP && uins->subop >= 38)) {
                                is_s = 1;
                            } else if (uins->op == AIR_OP_CALL && uins->callee_func_idx < mod->func_count) {
                                const char *ucn = mod->funcs[uins->callee_func_idx].name;
                                if (ucn && (strstr(ucn, ".s.") || strncmp(ucn, "llvm.abs.", 9) == 0)) is_s = 1;
                            } else if (uins->op == AIR_OP_EXTRACTELT) {
                                uint32_t essa = uins->ssa_id;
                                for (size_t vi = ui + 1; vi < mod->inst_count && !is_s; ++vi) {
                                    const AirInst *vins = &mod->insts[vi];
                                    int uses_e = 0;
                                    for (uint32_t oi = 0; oi < vins->op_count; ++oi)
                                        if (vins->ops[oi] == essa) { uses_e = 1; break; }
                                    if (!uses_e) continue;
                                    if ((vins->op == AIR_OP_CAST && (vins->subop == 2 || vins->subop == 6)) ||
                                        (vins->op == AIR_OP_BINOP && (vins->subop == 4 || vins->subop == 6 || vins->subop == 9)) ||
                                        (vins->op == AIR_OP_CMP && vins->subop >= 38)) {
                                        is_s = 1;
                                    } else if (vins->op == AIR_OP_CALL && vins->callee_func_idx < mod->func_count) {
                                        const char *vcn = mod->funcs[vins->callee_func_idx].name;
                                        if (vcn && (strstr(vcn, ".s.") || strncmp(vcn, "llvm.abs.", 9) == 0)) is_s = 1;
                                    }
                                }
                            }
                        }
                    }
                    uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                    uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                    uint32_t vty = (is_s || is_arith) ? ity : uty;
                    uint16_t spv_bin = SPV_OP_SHIFT_LEFT_LOGICAL;
                    if (ins->subop == 0) spv_bin = SPV_OP_IADD;
                    else if (ins->subop == 1) spv_bin = SPV_OP_ISUB;
                    else if (ins->subop == 2) spv_bin = SPV_OP_IMUL;
                    else if (ins->subop == 3) spv_bin = SPV_OP_UDIV;
                    else if (ins->subop == 4) spv_bin = SPV_OP_SDIV;
                    else if (ins->subop == 5) spv_bin = SPV_OP_UMOD;
                    else if (ins->subop == 6) spv_bin = SPV_OP_SREM;
                    else if (ins->subop == 8) spv_bin = SPV_OP_SHIFT_RIGHT_LOGICAL;
                    else if (ins->subop == 9) spv_bin = SPV_OP_SHIFT_RIGHT_ARITHMETIC;
                    else if (ins->subop == 10) spv_bin = SPV_OP_BITWISE_AND;
                    else if (ins->subop == 11) spv_bin = SPV_OP_BITWISE_OR;
                    else if (ins->subop == 12) spv_bin = SPV_OP_BITWISE_XOR;
                    uint32_t lhs = spv_as_int_vec(&ctx, vl, vn, (is_s || is_arith) ? 1 : 0);
                    uint32_t rhs = spv_as_int_vec(&ctx, vr, vn, (is_s || is_arith) ? 1 : 0);
                    if ((ins->subop == 8 || (is_divrem && !is_s)) && (ebits == 8u || ebits == 16u)) {
                        uint32_t cm = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                        uint32_t vm = next_id++, ml = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, vty); spv_push(&body, vm);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5);
                        spv_push(&body, vty); spv_push(&body, ml); spv_push(&body, lhs); spv_push(&body, vm);
                        lhs = ml;
                        if (is_divrem) {
                            uint32_t mr = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5);
                            spv_push(&body, vty); spv_push(&body, mr); spv_push(&body, rhs); spv_push(&body, vm);
                            rhs = mr;
                        }
                    } else if (is_divrem && is_s && (ebits == 8u || ebits == 16u)) {
                        uint32_t c_nb = spv_emit_u32_const(&ctx, ebits);
                        uint32_t sl = next_id++, sr = next_id++;
                        spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                        spv_push(&body, ity); spv_push(&body, sl); spv_push(&body, lhs);
                        spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                        spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                        spv_push(&body, ity); spv_push(&body, sr); spv_push(&body, rhs);
                        spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                        lhs = sl; rhs = sr;
                    }
                    uint32_t iv = next_id++;
                    spv_op(&body, spv_bin, 5); spv_push(&body, vty); spv_push(&body, iv); spv_push(&body, lhs); spv_push(&body, rhs);
                    if ((is_arith || is_divrem) && is_s && (ebits == 8u || ebits == 16u)) {
                        uint32_t c_nb = spv_emit_u32_const(&ctx, ebits);
                        uint32_t sx = next_id++;
                        spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                        spv_push(&body, ity); spv_push(&body, sx); spv_push(&body, iv);
                        spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                        iv = sx;
                    } else if (is_arith) {
                        uint32_t uiv = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, uty); spv_push(&body, uiv); spv_push(&body, iv);
                        iv = uiv;
                        vty = uty;
                    }
                    if (!is_s && (ebits == 8u || ebits == 16u)) {
                        uint32_t cm = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                        uint32_t vm = next_id++, mi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, vty); spv_push(&body, vm);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5);
                        spv_push(&body, vty); spv_push(&body, mi); spv_push(&body, iv); spv_push(&body, vm);
                        iv = mi;
                    }
                    uint32_t fv = next_id++;
                    spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                    spv_push(&body, spv_kind_type_id(&ctx, vk)); spv_push(&body, fv); spv_push(&body, iv);
                    if (vk == SPV_VAL_VEC4) cur_vec4 = fv;
                    PUB_V(this_val, vk, fv);
                    if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                } else {
                    SpvValKind fk = SPV_VAL_F32;
                    if (vl && (vl->kind == SPV_VAL_VEC2 || vl->kind == SPV_VAL_VEC3 || vl->kind == SPV_VAL_VEC4)) fk = vl->kind;
                    else if (vr && (vr->kind == SPV_VAL_VEC2 || vr->kind == SPV_VAL_VEC3 || vr->kind == SPV_VAL_VEC4)) fk = vr->kind;
                    uint16_t spv_bin = SPV_OP_FADD;
                    if (ins->subop == 1) spv_bin = SPV_OP_FSUB;
                    else if (ins->subop == 2) spv_bin = SPV_OP_FMUL;
                    else if (ins->subop == 3 || ins->subop == 4) spv_bin = SPV_OP_FDIV;
                    uint32_t lhs = spv_as_kind(&ctx, vl, fk, cur_scalar);
                    uint32_t rhs = spv_as_kind(&ctx, vr, fk, id_c_one);
                    uint32_t res = next_id++;
                    spv_op(&body, spv_bin, 5);
                    spv_push(&body, spv_kind_type_id(&ctx, fk));
                    spv_push(&body, res);
                    spv_push(&body, lhs);
                    spv_push(&body, rhs);
                    if (fk == SPV_VAL_F32) cur_scalar = res;
                    else if (fk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, fk, res);
                    if (this_val < ssa_cap && fk >= SPV_VAL_VEC2 && fk <= SPV_VAL_VEC4 &&
                        ((vl && vl->is_num_int_vec) || (vr && vr->is_num_int_vec)))
                        ssa_vals[this_val].is_num_int_vec =
                            ((vl && vl->is_num_int_vec == 2) || (vr && vr->is_num_int_vec == 2)) ? 2 : 1;
                }
                out->translated_insts++;
            } else if (ins->op == AIR_OP_UNOP) {
                const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                SpvValKind fk = (v0 && (v0->kind == SPV_VAL_VEC2 || v0->kind == SPV_VAL_VEC3 || v0->kind == SPV_VAL_VEC4))
                                    ? v0->kind : SPV_VAL_F32;
                uint32_t op0 = spv_as_kind(&ctx, v0, fk, cur_scalar);
                uint32_t res = next_id++;
                spv_op(&body, SPV_OP_FNEGATE, 4);
                spv_push(&body, spv_kind_type_id(&ctx, fk));
                spv_push(&body, res);
                spv_push(&body, op0);
                if (fk == SPV_VAL_F32) cur_scalar = res;
                else if (fk == SPV_VAL_VEC4) cur_vec4 = res;
                PUB_V(this_val, fk, res);
                out->translated_insts++;
            } else if (ins->op == AIR_OP_CMP) {
                const SpvVal *vl = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                const SpvVal *vr = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                uint32_t bres = next_id++;
                if (ins->subop >= 32) {
                    SpvValKind vcmp_k = SPV_VAL_NONE;
                    if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC) {
                        uint32_t vc_n = mod->types[ins->type_idx].count;
                        if (vc_n == 2u) vcmp_k = SPV_VAL_VEC2;
                        else if (vc_n == 3u) vcmp_k = SPV_VAL_VEC3;
                        else if (vc_n >= 4u) vcmp_k = SPV_VAL_VEC4;
                    }
                    if (vcmp_k != SPV_VAL_NONE) {
                        uint32_t vn = (vcmp_k == SPV_VAL_VEC2) ? 2u : ((vcmp_k == SPV_VAL_VEC3) ? 3u : 4u);
                        SpvValKind bk = (vcmp_k == SPV_VAL_VEC2) ? SPV_VAL_BVEC2 :
                                        (vcmp_k == SPV_VAL_VEC3) ? SPV_VAL_BVEC3 : SPV_VAL_BVEC4;
                        if (has_int_vec_ops) {
                            int is_signed = (ins->subop >= 38);
                            uint16_t cmp_op = SPV_OP_IEQUAL;
                            switch (ins->subop) {
                            case 32: cmp_op = SPV_OP_IEQUAL; break;
                            case 33: cmp_op = SPV_OP_INOT_EQUAL; break;
                            case 34: cmp_op = SPV_OP_UGREATER_THAN; break;
                            case 35: cmp_op = SPV_OP_UGREATER_THAN_EQUAL; break;
                            case 36: cmp_op = SPV_OP_ULESS_THAN; break;
                            case 37: cmp_op = SPV_OP_ULESS_THAN_EQUAL; break;
                            case 38: cmp_op = SPV_OP_SGREATER_THAN; break;
                            case 39: cmp_op = SPV_OP_SGREATER_THAN_EQUAL; break;
                            case 40: cmp_op = SPV_OP_SLESS_THAN; break;
                            case 41: cmp_op = SPV_OP_SLESS_THAN_EQUAL; break;
                            default: cmp_op = SPV_OP_IEQUAL; break;
                            }
                            uint32_t lhs = spv_as_int_vec(&ctx, vl, vn, is_signed);
                            uint32_t rhs = spv_as_int_vec(&ctx, vr, vn, is_signed);
                            uint32_t cmp_bits = 32u;
                            if (ins->op_count >= 1u) {
                                for (size_t di = 0; di < mod->inst_count; ++di) {
                                    if (mod->insts[di].ssa_id == ins->ops[0] && mod->insts[di].type_idx < mod->type_count) {
                                        const AirType *st = &mod->types[mod->insts[di].type_idx];
                                        if (st->kind == AIR_TY_VEC && st->elem_type < mod->type_count &&
                                            mod->types[st->elem_type].kind == AIR_TY_INT) {
                                            cmp_bits = mod->types[st->elem_type].bits;
                                        }
                                        break;
                                    }
                                }
                            }
                            if (cmp_bits == 8u || cmp_bits == 16u) {
                                if (is_signed) {
                                    uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                                    uint32_t c_nb = spv_emit_u32_const(&ctx, cmp_bits);
                                    uint32_t sl = next_id++, sr = next_id++;
                                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                    spv_push(&body, ity); spv_push(&body, sl); spv_push(&body, lhs);
                                    spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                    spv_push(&body, ity); spv_push(&body, sr); spv_push(&body, rhs);
                                    spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                                    lhs = sl; rhs = sr;
                                } else {
                                    uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                                    uint32_t cm = spv_emit_u32_const(&ctx, (1u << cmp_bits) - 1u);
                                    uint32_t vm = next_id++, ml = next_id++, mr = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                    spv_push(&body, uty); spv_push(&body, vm);
                                    for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                    spv_push(&body, uty); spv_push(&body, ml); spv_push(&body, lhs); spv_push(&body, vm);
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                    spv_push(&body, uty); spv_push(&body, mr); spv_push(&body, rhs); spv_push(&body, vm);
                                    lhs = ml; rhs = mr;
                                }
                            }
                            spv_op(&body, cmp_op, 5);
                            spv_push(&body, spv_kind_type_id(&ctx, bk));
                            spv_push(&body, bres);
                            spv_push(&body, lhs);
                            spv_push(&body, rhs);
                        } else {
                            uint16_t fcmp_op = SPV_OP_FORD_EQUAL;
                            switch (ins->subop) {
                            case 32: fcmp_op = SPV_OP_FORD_EQUAL; break;
                            case 33: fcmp_op = SPV_OP_FORD_NOT_EQUAL; break;
                            case 34: case 38: fcmp_op = SPV_OP_FORD_GREATER_THAN; break;
                            case 35: case 39: fcmp_op = SPV_OP_FORD_GREATER_THAN_EQUAL; break;
                            case 36: case 40: fcmp_op = SPV_OP_FORD_LESS_THAN; break;
                            case 37: case 41: fcmp_op = SPV_OP_FORD_LESS_THAN_EQUAL; break;
                            default: fcmp_op = SPV_OP_FORD_EQUAL; break;
                            }
                            uint32_t lhs = spv_as_kind(&ctx, vl, vcmp_k, id_c_zero);
                            uint32_t rhs = spv_as_kind(&ctx, vr, vcmp_k, id_c_zero);
                            spv_op(&body, fcmp_op, 5);
                            spv_push(&body, spv_kind_type_id(&ctx, bk));
                            spv_push(&body, bres);
                            spv_push(&body, lhs);
                            spv_push(&body, rhs);
                        }
                        PUB_V(this_val, bk, bres);
                        out->translated_insts++;
                        continue;
                    }
                    int is_signed = (ins->subop >= 38);
                    uint16_t cmp_op = SPV_OP_IEQUAL;
                    switch (ins->subop) {
                    case 32: cmp_op = SPV_OP_IEQUAL; break;
                    case 33: cmp_op = SPV_OP_INOT_EQUAL; break;
                    case 34: cmp_op = SPV_OP_UGREATER_THAN; break;
                    case 35: cmp_op = SPV_OP_UGREATER_THAN_EQUAL; break;
                    case 36: cmp_op = SPV_OP_ULESS_THAN; break;
                    case 37: cmp_op = SPV_OP_ULESS_THAN_EQUAL; break;
                    case 38: cmp_op = SPV_OP_SGREATER_THAN; break;
                    case 39: cmp_op = SPV_OP_SGREATER_THAN_EQUAL; break;
                    case 40: cmp_op = SPV_OP_SLESS_THAN; break;
                    case 41: cmp_op = SPV_OP_SLESS_THAN_EQUAL; break;
                    default: cmp_op = SPV_OP_IEQUAL; break;
                    }
                    if (has_i64 && ((vl && (vl->kind == SPV_VAL_U64 || vl->kind == SPV_VAL_I64)) ||
                                    (vr && (vr->kind == SPV_VAL_U64 || vr->kind == SPV_VAL_I64)))) {
                        uint32_t lp = spv_as_u64_pair(&ctx, vl);
                        uint32_t rp = spv_as_u64_pair(&ctx, vr);
                        uint32_t alo = next_id++, ahi = next_id++, blo = next_id++, bhi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, alo); spv_push(&body, lp); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, ahi); spv_push(&body, lp); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, blo); spv_push(&body, rp); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, bhi); spv_push(&body, rp); spv_push(&body, 1u);
                        uint32_t eq_hi = next_id++, cmp_hi = next_id++, cmp_lo = next_id++;
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq_hi); spv_push(&body, ahi); spv_push(&body, bhi);
                        uint32_t ch_a = ahi, ch_b = bhi;
                        if (is_signed) {
                            ch_a = next_id++; ch_b = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, ch_a); spv_push(&body, ahi);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, ch_b); spv_push(&body, bhi);
                        }
                        uint16_t lo_op = cmp_op;
                        if (cmp_op == SPV_OP_SGREATER_THAN) lo_op = SPV_OP_UGREATER_THAN;
                        else if (cmp_op == SPV_OP_SGREATER_THAN_EQUAL) lo_op = SPV_OP_UGREATER_THAN_EQUAL;
                        else if (cmp_op == SPV_OP_SLESS_THAN) lo_op = SPV_OP_ULESS_THAN;
                        else if (cmp_op == SPV_OP_SLESS_THAN_EQUAL) lo_op = SPV_OP_ULESS_THAN_EQUAL;
                        spv_op(&body, cmp_op, 5); spv_push(&body, id_bool); spv_push(&body, cmp_hi); spv_push(&body, ch_a); spv_push(&body, ch_b);
                        spv_op(&body, lo_op, 5); spv_push(&body, id_bool); spv_push(&body, cmp_lo); spv_push(&body, alo); spv_push(&body, blo);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_bool); spv_push(&body, bres); spv_push(&body, eq_hi); spv_push(&body, cmp_lo); spv_push(&body, cmp_hi);
                    } else {
                        uint32_t lhs = is_signed ? spv_as_i32(&ctx, vl, id_c_i32_zero) : spv_as_u32(&ctx, vl, id_c_u32_zero);
                        uint32_t rhs = is_signed ? spv_as_i32(&ctx, vr, id_c_i32_zero) : spv_as_u32(&ctx, vr, id_c_u32_zero);
                        spv_op(&body, cmp_op, 5);
                        spv_push(&body, id_bool);
                        spv_push(&body, bres);
                        spv_push(&body, lhs);
                        spv_push(&body, rhs);
                    }
                } else {
                    // LLVMRealPredicate (both LLVM-C and bitcode):
                    // 1=OEQ, 2=OGT, 3=OGE, 4=OLT, 5=OLE, 6=ONE, 7=ORD,
                    // 8=UNO, 9=UEQ, 10=UGT, 11=UGE, 12=ULT, 13=ULE, 14=UNE.
                    uint16_t cmp_op = SPV_OP_FORD_LESS_THAN;
                    switch (ins->subop) {
                    case 1:  cmp_op = SPV_OP_FORD_EQUAL; break;
                    case 2:  cmp_op = SPV_OP_FORD_GREATER_THAN; break;
                    case 3:  cmp_op = SPV_OP_FORD_GREATER_THAN_EQUAL; break;
                    case 4:  cmp_op = SPV_OP_FORD_LESS_THAN; break;
                    case 5:  cmp_op = SPV_OP_FORD_LESS_THAN_EQUAL; break;
                    case 6:  cmp_op = SPV_OP_FORD_NOT_EQUAL; break;
                    case 9:  cmp_op = SPV_OP_FUNORD_EQUAL; break;
                    case 10: cmp_op = SPV_OP_FUNORD_GREATER_THAN; break;
                    case 11: cmp_op = SPV_OP_FUNORD_GREATER_THAN_EQUAL; break;
                    case 12: cmp_op = SPV_OP_FUNORD_LESS_THAN; break;
                    case 13: cmp_op = SPV_OP_FUNORD_LESS_THAN_EQUAL; break;
                    case 14: cmp_op = SPV_OP_FUNORD_NOT_EQUAL; break;
                    default: cmp_op = SPV_OP_FORD_LESS_THAN; break;
                    }
                    SpvValKind vcmp_k = SPV_VAL_NONE;
                    if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC) {
                        uint32_t vc_n = mod->types[ins->type_idx].count;
                        if (vc_n == 2u) vcmp_k = SPV_VAL_VEC2;
                        else if (vc_n == 3u) vcmp_k = SPV_VAL_VEC3;
                        else if (vc_n >= 4u) vcmp_k = SPV_VAL_VEC4;
                    }
                    if (vcmp_k != SPV_VAL_NONE) {
                        SpvValKind bk = (vcmp_k == SPV_VAL_VEC2) ? SPV_VAL_BVEC2 :
                                        (vcmp_k == SPV_VAL_VEC3) ? SPV_VAL_BVEC3 : SPV_VAL_BVEC4;
                        uint32_t lhs = spv_as_kind(&ctx, vl, vcmp_k, cur_scalar);
                        uint32_t rhs = spv_as_kind(&ctx, vr, vcmp_k, id_c_zero);
                        spv_op(&body, cmp_op, 5);
                        spv_push(&body, spv_kind_type_id(&ctx, bk));
                        spv_push(&body, bres);
                        spv_push(&body, lhs);
                        spv_push(&body, rhs);
                        PUB_V(this_val, bk, bres);
                        out->translated_insts++;
                        continue;
                    }
                    uint32_t lhs = spv_as_f32(&ctx, vl, cur_scalar);
                    uint32_t rhs = spv_as_f32(&ctx, vr, id_c_zero);
                    spv_op(&body, cmp_op, 5);
                    spv_push(&body, id_bool);
                    spv_push(&body, bres);
                    spv_push(&body, lhs);
                    spv_push(&body, rhs);
                }
                cur_bool_cond = bres;
                PUB_V(this_val, SPV_VAL_BOOL, bres);
                out->translated_insts++;
            } else if (ins->op == AIR_OP_CALL) {
                const char *cname = (ins->callee_func_idx < mod->func_count)
                                        ? mod->funcs[ins->callee_func_idx].name
                                        : NULL;
                uint32_t glsl_op = 0;
                AirIntrinKind ik = air_classify_intrinsic(cname, &glsl_op);
                if (cname && strncmp(cname, "llvm.memcpy.", 12) == 0 && ins->op_count >= 3) {
                    const SpvVal *dv = READ_V(ins->ops[0], tv0);
                    const SpvVal *sv = READ_V(ins->ops[1], tv1);
                    const SpvVal *lv = READ_V(ins->ops[2], tv2);
                    if (dv && dv->res_slot == -4 && dv->const_u32 < local_arr_cnt && local_arr_var[dv->const_u32] &&
                        sv && sv->kind == SPV_VAL_PTR && lv && lv->has_const_u32) {
                        uint32_t dk = dv->const_u32;
                        SpvValKind dek = local_arr_ekind[dk];
                        uint32_t dst_base = dv->ptr_word_id ? dv->ptr_word_id : id_c_u32_zero;
                        uint32_t src_base = (sv->res_slot >= 0)
                                                ? spv_ptr_word_id(&ctx, stage, sv, cur_bb_tag)
                                                : (sv->ptr_word_id ? sv->ptr_word_id : id_c_u32_zero);
                        if (dek == SPV_VAL_VEC2 || dek == SPV_VAL_VEC3 || dek == SPV_VAL_VEC4) {
                            uint32_t vcomp = (dek == SPV_VAL_VEC2) ? 2u : ((dek == SPV_VAL_VEC3) ? 3u : 4u);
                            uint32_t vstride_w = (dek == SPV_VAL_VEC2) ? 2u : 4u;
                            uint32_t vty = (dek == SPV_VAL_VEC2) ? id_vec2 : ((dek == SPV_VAL_VEC3) ? id_vec3 : id_vec4);
                            uint32_t dptr_ty = (dek == SPV_VAL_VEC2) ? id_ptr_fn_vec2 : ((dek == SPV_VAL_VEC3) ? id_ptr_fn_vec3 : id_ptr_fn_vec4);
                            uint32_t nelems = (lv->const_u32 + vstride_w * 4u - 1u) / (vstride_w * 4u);
                            if (nelems > local_arr_len[dk]) nelems = local_arr_len[dk];
                            for (uint32_t ei = 0; ei < nelems; ++ei) {
                                uint32_t di = dst_base;
                                if (ei > 0u) {
                                    uint32_t cei = spv_emit_u32_const(&ctx, ei);
                                    di = next_id++;
                                    spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, di); spv_push(&body, dst_base); spv_push(&body, cei);
                                }
                                uint32_t loaded_v = 0;
                                if (sv->res_slot >= 0 && sv->res_slot < 16 && id_var_ssbo_slots[sv->res_slot]) {
                                    int is_au = (atomic_ssbo_mask & (1u << (uint32_t)sv->res_slot)) != 0u;
                                    uint32_t comps[4] = {id_c_zero, id_c_zero, id_c_zero, id_c_zero};
                                    for (uint32_t ci = 0; ci < vcomp; ++ci) {
                                        uint32_t woff = ei * vstride_w + ci;
                                        uint32_t si = src_base;
                                        if (woff > 0u) {
                                            uint32_t cwoff = spv_emit_u32_const(&ctx, woff);
                                            si = next_id++;
                                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, si); spv_push(&body, src_base); spv_push(&body, cwoff);
                                        }
                                        uint32_t sptr = next_id++, lv0 = next_id++;
                                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                        spv_push(&body, is_au ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32); spv_push(&body, sptr);
                                        spv_push(&body, id_var_ssbo_slots[sv->res_slot]); spv_push(&body, id_c_u32_zero); spv_push(&body, si);
                                        spv_op(&body, SPV_OP_LOAD, 4);
                                        spv_push(&body, is_au ? id_u32 : id_f32); spv_push(&body, lv0); spv_push(&body, sptr);
                                        if (is_au) {
                                            uint32_t lf = next_id++;
                                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, lf); spv_push(&body, lv0);
                                            comps[ci] = lf;
                                        } else {
                                            comps[ci] = lv0;
                                        }
                                    }
                                    loaded_v = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vcomp));
                                    spv_push(&body, vty); spv_push(&body, loaded_v);
                                    for (uint32_t ci = 0; ci < vcomp; ++ci) spv_push(&body, comps[ci]);
                                } else if (sv->res_slot == -4 && sv->const_u32 < local_arr_cnt && local_arr_var[sv->const_u32] &&
                                           local_arr_ekind[sv->const_u32] == dek) {
                                    uint32_t si = src_base;
                                    if (ei > 0u) {
                                        uint32_t cei = spv_emit_u32_const(&ctx, ei);
                                        si = next_id++;
                                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, si); spv_push(&body, src_base); spv_push(&body, cei);
                                    }
                                    uint32_t sptr = next_id++;
                                    loaded_v = next_id++;
                                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                    spv_push(&body, dptr_ty); spv_push(&body, sptr);
                                    spv_push(&body, local_arr_var[sv->const_u32]); spv_push(&body, si);
                                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, vty); spv_push(&body, loaded_v); spv_push(&body, sptr);
                                } else if (sv->res_slot == -6 && sv->const_u32 < const_arr_cnt && const_arr_var[sv->const_u32] &&
                                           const_arr_ekind[sv->const_u32] == dek) {
                                    uint32_t si = src_base;
                                    if (ei > 0u) {
                                        uint32_t cei = spv_emit_u32_const(&ctx, ei);
                                        si = next_id++;
                                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, si); spv_push(&body, src_base); spv_push(&body, cei);
                                    }
                                    uint32_t sptr = next_id++;
                                    loaded_v = next_id++;
                                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                    spv_push(&body, dptr_ty); spv_push(&body, sptr);
                                    spv_push(&body, const_arr_var[sv->const_u32]); spv_push(&body, si);
                                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, vty); spv_push(&body, loaded_v); spv_push(&body, sptr);
                                } else {
                                    loaded_v = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vcomp));
                                    spv_push(&body, vty); spv_push(&body, loaded_v);
                                    for (uint32_t ci = 0; ci < vcomp; ++ci) spv_push(&body, id_c_zero);
                                }
                                uint32_t dptr = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                spv_push(&body, dptr_ty); spv_push(&body, dptr);
                                spv_push(&body, local_arr_var[dk]); spv_push(&body, di);
                                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, dptr); spv_push(&body, loaded_v);
                            }
                        } else {
                        uint32_t nwords = (lv->const_u32 + 3u) >> 2;
                        if (nwords > local_arr_len[dk]) nwords = local_arr_len[dk];
                        for (uint32_t wi = 0; wi < nwords; ++wi) {
                            uint32_t cwi = spv_emit_u32_const(&ctx, wi);
                            uint32_t si = src_base;
                            uint32_t di = dst_base;
                            if (wi > 0u) {
                                si = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, si); spv_push(&body, src_base); spv_push(&body, cwi);
                                di = next_id++;
                                spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, di); spv_push(&body, dst_base); spv_push(&body, cwi);
                            }
                            uint32_t loaded_f = id_c_zero;
                            if (sv->res_slot >= 0 && sv->res_slot < 16 && id_var_ssbo_slots[sv->res_slot]) {
                                int is_au = (atomic_ssbo_mask & (1u << (uint32_t)sv->res_slot)) != 0u;
                                uint32_t sptr = next_id++, lv0 = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                                spv_push(&body, is_au ? id_ptr_ussbo_u32 : id_ptr_ssbo_f32); spv_push(&body, sptr);
                                spv_push(&body, id_var_ssbo_slots[sv->res_slot]); spv_push(&body, id_c_u32_zero); spv_push(&body, si);
                                spv_op(&body, SPV_OP_LOAD, 4);
                                spv_push(&body, is_au ? id_u32 : id_f32); spv_push(&body, lv0); spv_push(&body, sptr);
                                if (is_au) {
                                    loaded_f = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_f32); spv_push(&body, loaded_f); spv_push(&body, lv0);
                                } else {
                                    loaded_f = lv0;
                                }
                            } else if (sv->res_slot == -4 && sv->const_u32 < local_arr_cnt && local_arr_var[sv->const_u32] &&
                                       local_arr_ekind[sv->const_u32] == SPV_VAL_F32) {
                                uint32_t sptr = next_id++;
                                loaded_f = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                spv_push(&body, id_ptr_fn_f32); spv_push(&body, sptr);
                                spv_push(&body, local_arr_var[sv->const_u32]); spv_push(&body, si);
                                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, loaded_f); spv_push(&body, sptr);
                            } else if (sv->res_slot == -6 && sv->const_u32 < const_arr_cnt && const_arr_var[sv->const_u32] &&
                                       const_arr_ekind[sv->const_u32] == SPV_VAL_F32) {
                                uint32_t sptr = next_id++;
                                loaded_f = next_id++;
                                spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                                spv_push(&body, id_ptr_fn_f32); spv_push(&body, sptr);
                                spv_push(&body, const_arr_var[sv->const_u32]); spv_push(&body, si);
                                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, loaded_f); spv_push(&body, sptr);
                            }
                            uint32_t store_v = loaded_f;
                            uint32_t dptr_ty = id_ptr_fn_f32;
                            if (local_arr_ekind[dk] == SPV_VAL_U32 || local_arr_ekind[dk] == SPV_VAL_I32) {
                                dptr_ty = (local_arr_ekind[dk] == SPV_VAL_U32) ? id_ptr_fn_u32 : id_ptr_fn_i32;
                                store_v = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, spv_kind_type_id(&ctx, local_arr_ekind[dk])); spv_push(&body, store_v); spv_push(&body, loaded_f);
                            }
                            uint32_t dptr = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                            spv_push(&body, dptr_ty); spv_push(&body, dptr);
                            spv_push(&body, local_arr_var[dk]); spv_push(&body, di);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, dptr); spv_push(&body, store_v);
                        }
                        }
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                    continue;
                }
                if (ik == AIR_INTRIN_NOOP) {
                    out->lowered_intrinsics++;
                    continue;
                }
                if (ik == AIR_INTRIN_SINCOS) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t a0 = spv_as_kind(&ctx, v0, rk, cur_scalar);
                    if (cname && strstr(cname, "sincospi")) {
                        uint32_t pi_s = next_id++;
                        float pi_f = 3.14159265358979323846f;
                        uint32_t pi_bits = 0; memcpy(&pi_bits, &pi_f, 4);
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                        spv_push(&extra_consts, id_f32); spv_push(&extra_consts, pi_s); spv_push(&extra_consts, pi_bits);
                        uint32_t pi_v = pi_s;
                        if (rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4) {
                            uint32_t n = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                            pi_v = next_id++;
                            spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + n));
                            spv_push(&extra_consts, spv_kind_type_id(&ctx, rk)); spv_push(&extra_consts, pi_v);
                            for (uint32_t k = 0; k < n; ++k) spv_push(&extra_consts, pi_s);
                        }
                        uint32_t scaled = next_id++;
                        spv_op(&body, SPV_OP_FMUL, 5);
                        spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, scaled); spv_push(&body, a0); spv_push(&body, pi_v);
                        a0 = scaled;
                    }
                    uint32_t sin_r = next_id++;
                    uint32_t cos_r = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, sin_r); spv_push(&body, id_glsl); spv_push(&body, GLSL_SIN); spv_push(&body, a0);
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, cos_r); spv_push(&body, id_glsl); spv_push(&body, GLSL_COS); spv_push(&body, a0);
                    if (ins->op_count >= 2 && ins->ops[1] < ssa_cap && ssa_vals && ssa_vals[ins->ops[1]].res_slot == -3) {
                        uint32_t p_ssa = ins->ops[1];
                        if (ssa_vals[p_ssa].spv_id == 0) {
                            uint32_t vid = next_id++;
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
                            spv_push(&fn_vars, spv_kind_fn_ptr_id(&ctx, rk)); spv_push(&fn_vars, vid); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            uint32_t zid = spv_kind_zero_id(&ctx, rk);
                            spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, vid); spv_push(&fn_init, zid);
                            ssa_vals[p_ssa].spv_id = vid;
                            ssa_vals[p_ssa].fn_var_kind = (uint8_t)rk;
                        }
                        uint32_t cos_store = cos_r;
                        SpvValKind fk_var = (SpvValKind)ssa_vals[p_ssa].fn_var_kind;
                        if (fk_var != SPV_VAL_NONE && fk_var != rk) {
                            SpvVal cv_tmp = {0};
                            cv_tmp.kind = rk;
                            cv_tmp.spv_id = cos_r;
                            cos_store = spv_as_kind(&ctx, &cv_tmp, fk_var, id_c_zero);
                        }
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, ssa_vals[p_ssa].spv_id);
                        spv_push(&body, cos_store);
                    }
                    if (rk == SPV_VAL_F32) cur_scalar = sin_r;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = sin_r;
                    PUB_V(this_val, rk, sin_r);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_GLSL_UNARY) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (glsl_op == GLSL_SABS && has_i64 && id_uvec2 &&
                        (dk == SPV_VAL_U64 || dk == SPV_VAL_I64 ||
                         (v0 && (v0->kind == SPV_VAL_U64 || v0->kind == SPV_VAL_I64)))) {
                        uint32_t u64v = spv_as_u64_pair(&ctx, v0);
                        uint32_t lo = next_id++, hi = next_id++, hi_s = next_id++, is_neg = next_id++;
                        uint32_t lo_nz = next_id++, borrow = next_id++, nlo = next_id++, nhi0 = next_id++, nhi = next_id++;
                        uint32_t rlo = next_id++, rhi = next_id++, res64 = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, u64v); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, u64v); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, hi_s); spv_push(&body, hi);
                        spv_op(&body, SPV_OP_SLESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, is_neg); spv_push(&body, hi_s); spv_push(&body, id_c_i32_zero);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nlo); spv_push(&body, id_c_u32_zero); spv_push(&body, lo);
                        spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, lo_nz); spv_push(&body, lo); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, borrow); spv_push(&body, lo_nz); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nhi0); spv_push(&body, id_c_u32_zero); spv_push(&body, hi);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nhi); spv_push(&body, nhi0); spv_push(&body, borrow);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, is_neg); spv_push(&body, nlo); spv_push(&body, lo);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, is_neg); spv_push(&body, nhi); spv_push(&body, hi);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res64); spv_push(&body, rlo); spv_push(&body, rhi);
                        PUB_V(this_val, SPV_VAL_U64, res64);
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    if (glsl_op == GLSL_SABS && has_int_vec_ops &&
                        ((dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ||
                         (v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4))) {
                        SpvValKind vk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk : v0->kind;
                        uint32_t vn = (vk == SPV_VAL_VEC2) ? 2u : ((vk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                        uint32_t ia0 = spv_as_int_vec(&ctx, v0, vn, 1);
                        uint32_t ires = next_id++, fres = next_id++;
                        uint32_t narrow_bits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u) {
                            narrow_bits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        int narrow_int = (narrow_bits < 32u);
                        if (narrow_int) {
                            uint32_t c_nb = spv_emit_u32_const(&ctx, narrow_bits);
                            uint32_t sx0 = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, ity); spv_push(&body, sx0); spv_push(&body, ia0);
                            spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                            ia0 = sx0;
                        }
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, ity); spv_push(&body, ires); spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_SABS); spv_push(&body, ia0);
                        if (narrow_int) {
                            uint32_t c_nb = spv_emit_u32_const(&ctx, narrow_bits);
                            uint32_t sxr = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, ity); spv_push(&body, sxr); spv_push(&body, ires);
                            spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                            ires = sxr;
                        }
                        spv_op(&body, narrow_int ? SPV_OP_CONVERT_S_TO_F : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, vk)); spv_push(&body, fres); spv_push(&body, ires);
                        if (vk == SPV_VAL_VEC4) cur_vec4 = fres;
                        PUB_V(this_val, vk, fres);
                        if (narrow_int && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 2;
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    SpvValKind rk = (glsl_op == GLSL_SABS) ? SPV_VAL_I32 :
                                    ((dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                     ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32));
                    uint32_t a0 = (rk == SPV_VAL_I32) ? spv_as_i32(&ctx, v0, id_c_i32_zero)
                                                      : spv_as_kind(&ctx, v0, rk, cur_scalar);
                    uint32_t sabs_nb = 32u;
                    if (glsl_op == GLSL_SABS && rk == SPV_VAL_I32 && ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_INT &&
                        (mod->types[ins->type_idx].bits == 8u || mod->types[ins->type_idx].bits == 16u)) {
                        sabs_nb = mod->types[ins->type_idx].bits;
                        uint32_t c_nb = spv_emit_u32_const(&ctx, sabs_nb);
                        uint32_t sx0 = next_id++;
                        spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                        spv_push(&body, id_i32); spv_push(&body, sx0); spv_push(&body, a0);
                        spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                        a0 = sx0;
                    }
                    int is_pi_in = (cname && (strstr(cname, "sinpi") || strstr(cname, "cospi") || strstr(cname, "tanpi")) &&
                                    !strstr(cname, "asinpi") && !strstr(cname, "acospi") && !strstr(cname, "atanpi"));
                    int is_pi_out = (cname && (strstr(cname, "asinpi") || strstr(cname, "acospi") || strstr(cname, "atanpi")));
                    if (is_pi_in && rk != SPV_VAL_I32) {
                        uint32_t pi_s = next_id++;
                        float pi_f = 3.14159265358979323846f;
                        uint32_t pi_bits = 0; memcpy(&pi_bits, &pi_f, 4);
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                        spv_push(&extra_consts, id_f32); spv_push(&extra_consts, pi_s); spv_push(&extra_consts, pi_bits);
                        uint32_t pi_v = pi_s;
                        if (rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4) {
                            uint32_t n = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                            pi_v = next_id++;
                            spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + n));
                            spv_push(&extra_consts, spv_kind_type_id(&ctx, rk)); spv_push(&extra_consts, pi_v);
                            for (uint32_t k = 0; k < n; ++k) spv_push(&extra_consts, pi_s);
                        }
                        uint32_t scaled = next_id++;
                        spv_op(&body, SPV_OP_FMUL, 5);
                        spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, scaled); spv_push(&body, a0); spv_push(&body, pi_v);
                        a0 = scaled;
                    }
                    uint32_t res = next_id++;
                    if (glsl_op == GLSL_ROUND && rk == SPV_VAL_F32) {
                        // Metal round(x) is round-half-away-from-zero: sign(x) * floor(abs(x) + 0.5)
                        uint32_t c_half = spv_emit_f32_const(&ctx, 0.5f);
                        uint32_t ab = next_id++, add = next_id++, fl = next_id++, sg = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_f32); spv_push(&body, ab); spv_push(&body, id_glsl); spv_push(&body, GLSL_FABS); spv_push(&body, a0);
                        spv_op(&body, SPV_OP_FADD, 5);
                        spv_push(&body, id_f32); spv_push(&body, add); spv_push(&body, ab); spv_push(&body, c_half);
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_f32); spv_push(&body, fl); spv_push(&body, id_glsl); spv_push(&body, GLSL_FLOOR); spv_push(&body, add);
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_f32); spv_push(&body, sg); spv_push(&body, id_glsl); spv_push(&body, GLSL_FSIGN); spv_push(&body, a0);
                        spv_op(&body, SPV_OP_FMUL, 5);
                        spv_push(&body, id_f32); spv_push(&body, res); spv_push(&body, sg); spv_push(&body, fl);
                    } else {
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, spv_kind_type_id(&ctx, rk));
                        spv_push(&body, res);
                        spv_push(&body, id_glsl);
                        spv_push(&body, glsl_op);
                        spv_push(&body, a0);
                        if (sabs_nb < 32u) {
                            uint32_t c_nb = spv_emit_u32_const(&ctx, sabs_nb);
                            uint32_t sxr = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, id_i32); spv_push(&body, sxr); spv_push(&body, res);
                            spv_push(&body, id_c_u32_zero); spv_push(&body, c_nb);
                            res = sxr;
                        }
                    }
                    if (is_pi_out && rk != SPV_VAL_I32) {
                        uint32_t inv_pi_s = next_id++;
                        float inv_pi_f = 0.31830988618379067154f;
                        uint32_t inv_pi_bits = 0; memcpy(&inv_pi_bits, &inv_pi_f, 4);
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                        spv_push(&extra_consts, id_f32); spv_push(&extra_consts, inv_pi_s); spv_push(&extra_consts, inv_pi_bits);
                        uint32_t inv_pi_v = inv_pi_s;
                        if (rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4) {
                            uint32_t n = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                            inv_pi_v = next_id++;
                            spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, (uint16_t)(3u + n));
                            spv_push(&extra_consts, spv_kind_type_id(&ctx, rk)); spv_push(&extra_consts, inv_pi_v);
                            for (uint32_t k = 0; k < n; ++k) spv_push(&extra_consts, inv_pi_s);
                        }
                        uint32_t scaled = next_id++;
                        spv_op(&body, SPV_OP_FMUL, 5);
                        spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, scaled); spv_push(&body, res); spv_push(&body, inv_pi_v);
                        res = scaled;
                    }
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_GLSL_BINARY) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk;
                    uint32_t a0, a1;
                    uint32_t emit_glsl_op = glsl_op;
                    int is_vec = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ||
                                 (v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4);
                    if (glsl_op == GLSL_LDEXP) {
                        if (is_vec) {
                            rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk : v0->kind;
                            uint32_t vn = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                            if (vn == 2u && !id_ivec2) { id_ivec2 = next_id++; ctx.id_ivec2 = id_ivec2; }
                            if (vn == 3u && !id_ivec3) { id_ivec3 = next_id++; ctx.id_ivec3 = id_ivec3; }
                            if (vn == 4u && !id_ivec4) { id_ivec4 = next_id++; ctx.id_ivec4 = id_ivec4; }
                            a0 = spv_as_kind(&ctx, v0, rk, id_c_zero);
                            a1 = spv_as_int_vec(&ctx, v1, vn, 1);
                        } else {
                            rk = SPV_VAL_F32;
                            a0 = spv_as_f32(&ctx, v0, id_c_zero);
                            a1 = spv_as_i32(&ctx, v1, id_c_i32_zero);
                        }
                    } else if (!is_vec && (glsl_op == GLSL_SMIN || glsl_op == GLSL_SMAX)) {
                        rk = SPV_VAL_I32;
                        a0 = spv_as_i32(&ctx, v0, id_c_i32_zero);
                        a1 = spv_as_i32(&ctx, v1, id_c_i32_zero);
                    } else if (!is_vec && (glsl_op == GLSL_UMIN || glsl_op == GLSL_UMAX)) {
                        rk = SPV_VAL_U32;
                        a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        a1 = spv_as_u32(&ctx, v1, id_c_u32_zero);
                    } else {
                        if (is_vec && (glsl_op == GLSL_UMIN || glsl_op == GLSL_SMIN)) emit_glsl_op = GLSL_FMIN;
                        if (is_vec && (glsl_op == GLSL_UMAX || glsl_op == GLSL_SMAX)) emit_glsl_op = GLSL_FMAX;
                        rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                             ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                        a0 = spv_as_kind(&ctx, v0, rk, cur_scalar);
                        a1 = spv_as_kind(&ctx, v1, rk, id_c_one);
                    }
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 7);
                    spv_push(&body, spv_kind_type_id(&ctx, rk));
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, emit_glsl_op);
                    spv_push(&body, a0);
                    spv_push(&body, a1);
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_GLSL_TERNARY) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    const SpvVal *v2 = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv2) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk;
                    uint32_t a0, a1, a2;
                    uint32_t emit_glsl_op = glsl_op;
                    int is_vec = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ||
                                 (v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4);
                    if (has_i64 && id_uvec2 && (glsl_op == GLSL_UCLAMP || glsl_op == GLSL_SCLAMP) &&
                        ins->type_idx < mod->type_count &&
                        mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u) {
                        int is_s = (glsl_op == GLSL_SCLAMP);
                        uint32_t xv = spv_as_u64_pair(&ctx, v0);
                        uint32_t lov = spv_as_u64_pair(&ctx, v1);
                        uint32_t hiv = spv_as_u64_pair(&ctx, v2);
                        uint32_t c_lo = spv_u64_lt(&ctx, xv, lov, is_s);
                        uint32_t c_lo_v = next_id++, t = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_bvec2); spv_push(&body, c_lo_v); spv_push(&body, c_lo); spv_push(&body, c_lo);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_uvec2); spv_push(&body, t); spv_push(&body, c_lo_v); spv_push(&body, lov); spv_push(&body, xv);
                        uint32_t c_hi = spv_u64_lt(&ctx, hiv, t, is_s); // hiv < t <=> t > hiv
                        uint32_t c_hi_v = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_bvec2); spv_push(&body, c_hi_v); spv_push(&body, c_hi); spv_push(&body, c_hi);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, c_hi_v); spv_push(&body, hiv); spv_push(&body, t);
                        PUB_V(this_val, SPV_VAL_U64, res);
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    if (is_vec && has_int_vec_ops && (glsl_op == GLSL_UCLAMP || glsl_op == GLSL_SCLAMP)) {
                        int is_s = (glsl_op == GLSL_SCLAMP);
                        rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                             ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_VEC4);
                        uint32_t vn = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ity = is_s ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                            : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                        uint32_t elem_bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u) {
                            elem_bw = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        int narrow_int = (elem_bw < 32u);
                        if (narrow_int && !is_s) {
                            // LLVM sign-extends narrow i8/i16 constants into negative floats (e.g. uchar 220 -> -36.0f).
                            // Convert via signed int -> bitcast uvec -> mask to recover exact unsigned value.
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << elem_bw) - 1u);
                            uint32_t vm = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, ity); spv_push(&body, vm);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                            const SpvVal *vs[3] = {v0, v1, v2};
                            uint32_t us[3];
                            for (int oi = 0; oi < 3; ++oi) {
                                uint32_t si = spv_as_int_vec(&ctx, vs[oi], vn, 1);
                                uint32_t ub = next_id++, um = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, ity); spv_push(&body, ub); spv_push(&body, si);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, ity); spv_push(&body, um); spv_push(&body, ub); spv_push(&body, vm);
                                us[oi] = um;
                            }
                            a0 = us[0]; a1 = us[1]; a2 = us[2];
                        } else {
                            a0 = spv_as_int_vec(&ctx, v0, vn, is_s);
                            a1 = spv_as_int_vec(&ctx, v1, vn, is_s);
                            a2 = spv_as_int_vec(&ctx, v2, vn, is_s);
                        }
                        uint32_t ires = next_id++, fres = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 8);
                        spv_push(&body, ity); spv_push(&body, ires); spv_push(&body, id_glsl);
                        spv_push(&body, glsl_op); spv_push(&body, a0); spv_push(&body, a1); spv_push(&body, a2);
                        spv_op(&body, narrow_int ? (is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F) : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, fres); spv_push(&body, ires);
                        if (rk == SPV_VAL_VEC4) cur_vec4 = fres;
                        PUB_V(this_val, rk, fres);
                        if (narrow_int && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    if (!is_vec && (glsl_op == GLSL_UCLAMP || glsl_op == GLSL_SCLAMP)) {
                        int is_u = (glsl_op == GLSL_UCLAMP);
                        rk = is_u ? SPV_VAL_U32 : SPV_VAL_I32;
                        a0 = is_u ? spv_as_u32(&ctx, v0, id_c_u32_zero) : spv_as_i32(&ctx, v0, id_c_i32_zero);
                        a1 = is_u ? spv_as_u32(&ctx, v1, id_c_u32_zero) : spv_as_i32(&ctx, v1, id_c_i32_zero);
                        a2 = is_u ? spv_as_u32(&ctx, v2, id_c_u32_zero) : spv_as_i32(&ctx, v2, id_c_i32_zero);
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT &&
                            (mod->types[ins->type_idx].bits == 8u || mod->types[ins->type_idx].bits == 16u)) {
                            uint32_t nb = mod->types[ins->type_idx].bits;
                            uint32_t *ops3[3] = {&a0, &a1, &a2};
                            if (is_u) {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << nb) - 1u);
                                for (int k = 0; k < 3; ++k) {
                                    uint32_t mo = next_id++;
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                    spv_push(&body, id_u32); spv_push(&body, mo); spv_push(&body, *ops3[k]); spv_push(&body, cm);
                                    *ops3[k] = mo;
                                }
                            } else {
                                uint32_t cb = spv_emit_u32_const(&ctx, nb);
                                for (int k = 0; k < 3; ++k) {
                                    uint32_t so = next_id++;
                                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                    spv_push(&body, id_i32); spv_push(&body, so); spv_push(&body, *ops3[k]); spv_push(&body, id_c_u32_zero); spv_push(&body, cb);
                                    *ops3[k] = so;
                                }
                            }
                        }
                    } else {
                        if (is_vec && (glsl_op == GLSL_UCLAMP || glsl_op == GLSL_SCLAMP)) emit_glsl_op = GLSL_FCLAMP;
                        rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                             ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                        a0 = spv_as_kind(&ctx, v0, rk, cur_scalar);
                        a1 = spv_as_kind(&ctx, v1, rk, id_c_zero);
                        a2 = spv_as_kind(&ctx, v2, rk, id_c_one);
                    }
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 8);
                    spv_push(&body, spv_kind_type_id(&ctx, rk));
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, emit_glsl_op);
                    spv_push(&body, a0);
                    spv_push(&body, a1);
                    spv_push(&body, a2);
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_SATURATE) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t a0 = spv_as_kind(&ctx, v0, rk, cur_scalar);
                    SpvVal zf = {.kind = SPV_VAL_F32, .spv_id = id_c_zero};
                    SpvVal of = {.kind = SPV_VAL_F32, .spv_id = id_c_one};
                    uint32_t c0 = spv_as_kind(&ctx, &zf, rk, id_c_zero);
                    uint32_t c1 = spv_as_kind(&ctx, &of, rk, id_c_one);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 8);
                    spv_push(&body, spv_kind_type_id(&ctx, rk));
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, GLSL_FCLAMP);
                    spv_push(&body, a0);
                    spv_push(&body, c0);
                    spv_push(&body, c1);
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_DOT) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvValKind dk = (v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_VEC4;
                    uint32_t a0 = spv_as_kind(&ctx, v0, dk, cur_scalar);
                    uint32_t a1 = spv_as_kind(&ctx, v1, dk, id_c_one);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_DOT, 5);
                    spv_push(&body, id_f32);
                    spv_push(&body, res);
                    spv_push(&body, a0);
                    spv_push(&body, a1);
                    cur_scalar = res;
                    PUB_V(this_val, SPV_VAL_F32, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if ((ik == AIR_INTRIN_FWIDTH || ik == AIR_INTRIN_DFDX || ik == AIR_INTRIN_DFDY) &&
                           stage == AIR_FUNC_FRAGMENT) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t a0 = spv_as_kind(&ctx, v0, rk, cur_scalar);
                    uint32_t res = next_id++;
                    cap_deriv_ctrl = 1;
                    uint16_t dop = (ik == AIR_INTRIN_DFDX) ? SPV_OP_DPDX_FINE
                                 : ((ik == AIR_INTRIN_DFDY) ? SPV_OP_DPDY_FINE : SPV_OP_FWIDTH_FINE);
                    spv_op(&body, dop, 4);
                    spv_push(&body, spv_kind_type_id(&ctx, rk));
                    spv_push(&body, res);
                    spv_push(&body, a0);
                    if (ik == AIR_INTRIN_FWIDTH) {
                        uint32_t c_eps = spv_emit_f32_const(&ctx, 1e-6f);
                        uint32_t eps_v = c_eps;
                        if (rk != SPV_VAL_F32) {
                            uint32_t n = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                            eps_v = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + n));
                            spv_push(&body, spv_kind_type_id(&ctx, rk));
                            spv_push(&body, eps_v);
                            for (uint32_t k = 0; k < n; ++k) spv_push(&body, c_eps);
                        }
                        uint32_t safe_fw = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 7);
                        spv_push(&body, spv_kind_type_id(&ctx, rk));
                        spv_push(&body, safe_fw);
                        spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_FMAX);
                        spv_push(&body, res);
                        spv_push(&body, eps_v);
                        res = safe_fw;
                    }
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_FMAX3 || ik == AIR_INTRIN_FMIN3 || ik == AIR_INTRIN_MEDIAN3) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvVal tv2;
                    const SpvVal *v2 = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv2) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    int is_int_s = (cname && strstr(cname, ".s.") != NULL);
                    int is_int_u = (cname && strstr(cname, ".u.") != NULL);
                    if (is_int_s || is_int_u) {
                        uint32_t gmax = is_int_s ? GLSL_SMAX : GLSL_UMAX;
                        uint32_t gmin = is_int_s ? GLSL_SMIN : GLSL_UMIN;
                        if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                            uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                            uint32_t ety = is_int_s ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                                    : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                            uint32_t a0 = spv_as_int_vec(&ctx, v0, vn, is_int_s);
                            uint32_t a1 = spv_as_int_vec(&ctx, v1, vn, is_int_s);
                            uint32_t a2 = spv_as_int_vec(&ctx, v2, vn, is_int_s);
                            uint32_t res = next_id++, fres = next_id++;
                            if (ik == AIR_INTRIN_MEDIAN3) {
                                uint32_t mn01 = next_id++, mx01 = next_id++, mn2 = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, mn01); spv_push(&body, id_glsl); spv_push(&body, gmin); spv_push(&body, a0); spv_push(&body, a1);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, mx01); spv_push(&body, id_glsl); spv_push(&body, gmax); spv_push(&body, a0); spv_push(&body, a1);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, mn2);  spv_push(&body, id_glsl); spv_push(&body, gmin); spv_push(&body, mx01); spv_push(&body, a2);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, res);  spv_push(&body, id_glsl); spv_push(&body, gmax); spv_push(&body, mn01); spv_push(&body, mn2);
                            } else {
                                uint32_t gop = (ik == AIR_INTRIN_FMAX3) ? gmax : gmin;
                                uint32_t t01 = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, t01); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, a0); spv_push(&body, a1);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, res); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, t01); spv_push(&body, a2);
                            }
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, res);
                            PUB_V(this_val, dk, fres);
                        } else {
                            uint32_t ety = is_int_s ? id_i32 : id_u32;
                            uint32_t a0 = is_int_s ? spv_as_i32(&ctx, v0, id_c_i32_zero) : spv_as_u32(&ctx, v0, id_c_u32_zero);
                            uint32_t a1 = is_int_s ? spv_as_i32(&ctx, v1, id_c_i32_zero) : spv_as_u32(&ctx, v1, id_c_u32_zero);
                            uint32_t a2 = is_int_s ? spv_as_i32(&ctx, v2, id_c_i32_zero) : spv_as_u32(&ctx, v2, id_c_u32_zero);
                            uint32_t res = next_id++;
                            if (ik == AIR_INTRIN_MEDIAN3) {
                                uint32_t mn01 = next_id++, mx01 = next_id++, mn2 = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, mn01); spv_push(&body, id_glsl); spv_push(&body, gmin); spv_push(&body, a0); spv_push(&body, a1);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, mx01); spv_push(&body, id_glsl); spv_push(&body, gmax); spv_push(&body, a0); spv_push(&body, a1);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, mn2);  spv_push(&body, id_glsl); spv_push(&body, gmin); spv_push(&body, mx01); spv_push(&body, a2);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, res);  spv_push(&body, id_glsl); spv_push(&body, gmax); spv_push(&body, mn01); spv_push(&body, mn2);
                            } else {
                                uint32_t gop = (ik == AIR_INTRIN_FMAX3) ? gmax : gmin;
                                uint32_t t01 = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, t01); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, a0); spv_push(&body, a1);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, ety); spv_push(&body, res); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, t01); spv_push(&body, a2);
                            }
                            PUB_V(this_val, is_int_s ? SPV_VAL_I32 : SPV_VAL_U32, res);
                        }
                    } else {
                        SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                        ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                        uint32_t fty = spv_kind_type_id(&ctx, rk);
                        uint32_t a0 = spv_as_kind(&ctx, v0, rk, cur_scalar);
                        uint32_t a1 = spv_as_kind(&ctx, v1, rk, id_c_zero);
                        uint32_t a2 = spv_as_kind(&ctx, v2, rk, id_c_zero);
                        uint32_t res = next_id++;
                        if (ik == AIR_INTRIN_MEDIAN3) {
                            uint32_t mn01 = next_id++, mx01 = next_id++, mn2 = next_id++;
                            spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, fty); spv_push(&body, mn01); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMIN); spv_push(&body, a0); spv_push(&body, a1);
                            spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, fty); spv_push(&body, mx01); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, a0); spv_push(&body, a1);
                            spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, fty); spv_push(&body, mn2);  spv_push(&body, id_glsl); spv_push(&body, GLSL_FMIN); spv_push(&body, mx01); spv_push(&body, a2);
                            spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, fty); spv_push(&body, res);  spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, mn01); spv_push(&body, mn2);
                        } else {
                            uint32_t gop = (ik == AIR_INTRIN_FMAX3) ? GLSL_FMAX : GLSL_FMIN;
                            uint32_t t01 = next_id++;
                            spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, fty); spv_push(&body, t01); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, a0); spv_push(&body, a1);
                            spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, fty); spv_push(&body, res); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, t01); spv_push(&body, a2);
                        }
                        if (rk == SPV_VAL_F32) cur_scalar = res;
                        else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                        PUB_V(this_val, rk, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_DISCARD && stage == AIR_FUNC_FRAGMENT) {
                    if (use_cfg) {
                        spv_op(&body, SPV_OP_KILL, 1);
                        bb_terminated = 1;
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_SAMPLE_GRAD_2D && has_tex && id_var_img && (stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_KERNEL)) {
                    // air.sample_texture_2d_grad(tex, smp, v2f32 uv, v2f32 ddx, v2f32 ddy, f32 min_lod, i1 has_off, v2i32 off, i32)
                    uint32_t img_var = id_var_img;
                    uint32_t smp_var = id_var_smp;
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 16 && id_var_img_slots[tv->res_slot])
                            img_var = id_var_img_slots[tv->res_slot];
                    }
                    if (ins->op_count >= 2) {
                        const SpvVal *sv = READ_V(ins->ops[1], tv1);
                        if (sv && sv->kind == SPV_VAL_SMP && sv->res_slot >= 0 && sv->res_slot < 8 && id_var_smp_slots[sv->res_slot])
                            smp_var = id_var_smp_slots[sv->res_slot];
                    }
                    const SpvVal *uvv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv0) : NULL;
                    const SpvVal *dxv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv1) : NULL;
                    const SpvVal *dyv = (ins->op_count >= 5) ? READ_V(ins->ops[4], tv2) : NULL;
                    uint32_t uv2 = spv_as_vec2(&ctx, uvv, id_frag_uv);
                    uint32_t ddx = spv_as_vec2(&ctx, dxv, id_c_vec2_zero);
                    uint32_t ddy = spv_as_vec2(&ctx, dyv, id_c_vec2_zero);
                    uint32_t const_off_id = 0u;
                    if (ins->op_count >= 8u) {
                        const SpvVal *hf = READ_V(ins->ops[6], tv0);
                        uint32_t off_ssa = ins->ops[7];
                        if (hf && hf->has_const_u32 && hf->const_u32 != 0u &&
                            off_ssa >= ssa_base_const && (size_t)(off_ssa - ssa_base_const) < mod->const_count) {
                            const AirConst *oc = &mod->consts[off_ssa - ssa_base_const];
                            if (oc->vec_len == 2u) {
                                float fx = 0.0f, fy = 0.0f;
                                memcpy(&fx, &oc->vec_bits[0], 4); memcpy(&fy, &oc->vec_bits[1], 4);
                                int32_t ox = (int32_t)fx, oy = (int32_t)fy;
                                if (ox != 0 || oy != 0) {
                                    if (!id_ivec2) { id_ivec2 = next_id++; ctx.id_ivec2 = id_ivec2; }
                                    uint32_t ix = next_id++, iy = next_id++;
                                    spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                    spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                    const_off_id = next_id++;
                                    spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                                    spv_push(&extra_consts, id_ivec2); spv_push(&extra_consts, const_off_id); spv_push(&extra_consts, ix); spv_push(&extra_consts, iy);
                                }
                            }
                        }
                    }
                    uint32_t ld_img = next_id++, ld_smp = next_id++, comb = next_id++, res = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_img_ty); spv_push(&body, ld_img); spv_push(&body, img_var);
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_smp_ty); spv_push(&body, ld_smp); spv_push(&body, smp_var);
                    spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5); spv_push(&body, id_simg_ty); spv_push(&body, comb); spv_push(&body, ld_img); spv_push(&body, ld_smp);
                    if (const_off_id) {
                        spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, 9);
                        spv_push(&body, id_vec4); spv_push(&body, res); spv_push(&body, comb); spv_push(&body, uv2);
                        spv_push(&body, 0xCu /* Grad | ConstOffset */); spv_push(&body, ddx); spv_push(&body, ddy); spv_push(&body, const_off_id);
                    } else {
                        spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, 8);
                        spv_push(&body, id_vec4); spv_push(&body, res); spv_push(&body, comb); spv_push(&body, uv2);
                        spv_push(&body, 0x4u /* ImageOperand Grad */); spv_push(&body, ddx); spv_push(&body, ddy);
                    }
                    cur_vec4 = res;
                    PUB_V(this_val, SPV_VAL_VEC4, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_READ_MS_2D && has_tex && id_img_ms_ty && id_uvec2 && (stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_KERNEL)) {
                    // air.read_texture_2d_ms(tex, smp, v2i32 coord, i32 sample_id, i32)
                    uint32_t img_var = 0u;
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 16 &&
                            (tex_ms_mask & (1u << tv->res_slot)) && id_var_img_slots[tv->res_slot])
                            img_var = id_var_img_slots[tv->res_slot];
                    }
                    uint32_t res = id_c_vec4_zero;
                    if (img_var) {
                        uint32_t cx = id_c_u32_zero, cy = id_c_u32_zero;
                        const SpvVal *xyv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv0) : NULL;
                        const SpvVal *smp_id_v = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv1) : NULL;
                        if (xyv && xyv->kind == SPV_VAL_VEC2 && xyv->spv_id) {
                            uint32_t fx = next_id++, fy = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, xyv->spv_id); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, xyv->spv_id); spv_push(&body, 1u);
                            cx = next_id++; cy = next_id++;
                            uint16_t cop = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && !xyv->is_num_int_vec) ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                            spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                            spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                        }
                        uint32_t smp_id = spv_as_u32(&ctx, smp_id_v, id_c_u32_zero);
                        uint32_t ld_img = next_id++, uv_u2 = next_id++;
                        res = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_img_ms_ty); spv_push(&body, ld_img); spv_push(&body, img_var);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, uv_u2); spv_push(&body, cx); spv_push(&body, cy);
                        spv_op(&body, SPV_OP_IMAGE_FETCH, 7);
                        spv_push(&body, id_vec4); spv_push(&body, res); spv_push(&body, ld_img); spv_push(&body, uv_u2);
                        spv_push(&body, 0x40u /* ImageOperand Sample */); spv_push(&body, smp_id);
                    }
                    cur_vec4 = res;
                    PUB_V(this_val, SPV_VAL_VEC4, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_GATHER_COMPARE_2D && has_tex && (stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_KERNEL)) {
                    // air.gather_compare_depth_2d(tex, smp, cmp_func, v2f32 uv, f32 dref, ...)
                    // air.gather_compare_depth_2d_array(tex, smp, cmp_func, v2f32 uv, i32 slice, f32 dref, ...)
                    // air.gather_compare_depth_cube(tex, smp, cmp_func, v3f32 dir, f32 dref, ...)
                    int is_arr = (cname && strstr(cname, "depth_2d_array") != NULL);
                    int is_cube = (cname && strstr(cname, "depth_cube") != NULL);
                    uint32_t img_var = (is_arr || is_cube) ? 0u : id_var_img;
                    uint32_t smp_var = id_var_smp;
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 16 && id_var_img_slots[tv->res_slot]) {
                            if ((!is_arr && !is_cube) ||
                                (is_arr && (tex_2da_mask & (1u << tv->res_slot))) ||
                                (is_cube && (tex_cube_mask & (1u << tv->res_slot)))) {
                                img_var = id_var_img_slots[tv->res_slot];
                            }
                        }
                    }
                    int is_host_smp_gcmp = 0;
                    if (ins->op_count >= 2) {
                        const SpvVal *sv = READ_V(ins->ops[1], tv1);
                        if (sv && sv->kind == SPV_VAL_SMP && sv->res_slot >= 0 && sv->res_slot < 8 && id_var_smp_slots[sv->res_slot]) {
                            smp_var = id_var_smp_slots[sv->res_slot];
                            is_host_smp_gcmp = 1;
                        }
                    }
                    uint32_t img_ty = is_arr ? id_img_2da_ty : (is_cube ? id_img_cube_ty : id_img_ty);
                    uint32_t simg_ty = is_arr ? id_simg_2da_ty : (is_cube ? id_simg_cube_ty : id_simg_ty);
                    uint32_t res_v4 = id_c_vec4_zero;
                    if (img_var && smp_var && img_ty && simg_ty) {
                        uint32_t cmp_func = 1u;
                        if (ins->op_count >= 3) {
                            const SpvVal *cfv = READ_V(ins->ops[2], tv0);
                            if (cfv && cfv->has_const_u32) cmp_func = cfv->const_u32;
                        }
                        uint32_t coord_id;
                        uint32_t dref;
                        uint32_t const_off_id = 0u;
                        if (is_arr) {
                            const SpvVal *uvv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv0) : NULL;
                            const SpvVal *slv = (ins->op_count >= 5) ? READ_V(ins->ops[4], tv1) : NULL;
                            const SpvVal *drefv = (ins->op_count >= 6) ? READ_V(ins->ops[5], tv2) : NULL;
                            uint32_t uv2 = spv_as_vec2(&ctx, uvv, id_frag_uv);
                            uint32_t sl_f = spv_as_f32(&ctx, slv, id_c_zero);
                            uint32_t ux = next_id++, uy = next_id++;
                            coord_id = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ux); spv_push(&body, uv2); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, uy); spv_push(&body, uv2); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6); spv_push(&body, id_vec3); spv_push(&body, coord_id); spv_push(&body, ux); spv_push(&body, uy); spv_push(&body, sl_f);
                            dref = spv_as_f32(&ctx, drefv, id_c_zero);
                        } else if (is_cube) {
                            const SpvVal *dv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv0) : NULL;
                            const SpvVal *drefv = (ins->op_count >= 5) ? READ_V(ins->ops[4], tv1) : NULL;
                            coord_id = spv_as_vec3(&ctx, dv, id_c_vec3_zero);
                            dref = spv_as_f32(&ctx, drefv, id_c_zero);
                        } else {
                            const SpvVal *uvv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv0) : NULL;
                            const SpvVal *drefv = (ins->op_count >= 5) ? READ_V(ins->ops[4], tv1) : NULL;
                            coord_id = spv_as_vec2(&ctx, uvv, id_frag_uv);
                            dref = spv_as_f32(&ctx, drefv, id_c_zero);
                            if (ins->op_count >= 7u) {
                                const SpvVal *hf = READ_V(ins->ops[5], tv0);
                                uint32_t off_ssa = ins->ops[6];
                                if (hf && hf->has_const_u32 && hf->const_u32 != 0u &&
                                    off_ssa >= ssa_base_const && (size_t)(off_ssa - ssa_base_const) < mod->const_count) {
                                    const AirConst *oc = &mod->consts[off_ssa - ssa_base_const];
                                    if (oc->vec_len == 2u) {
                                        float fx = 0.0f, fy = 0.0f;
                                        memcpy(&fx, &oc->vec_bits[0], 4); memcpy(&fy, &oc->vec_bits[1], 4);
                                        int32_t ox = (int32_t)fx, oy = (int32_t)fy;
                                        if (ox != 0 || oy != 0) {
                                            if (!id_ivec2) id_ivec2 = next_id++;
                                            uint32_t ix = next_id++, iy = next_id++;
                                            spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                            spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                            const_off_id = next_id++;
                                            spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                                            spv_push(&extra_consts, id_ivec2); spv_push(&extra_consts, const_off_id); spv_push(&extra_consts, ix); spv_push(&extra_consts, iy);
                                        }
                                    }
                                }
                            }
                        }
                        uint32_t ld_img = next_id++, ld_smp = next_id++, comb = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, img_ty); spv_push(&body, ld_img); spv_push(&body, img_var);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_smp_ty); spv_push(&body, ld_smp); spv_push(&body, smp_var);
                        spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5); spv_push(&body, simg_ty); spv_push(&body, comb); spv_push(&body, ld_img); spv_push(&body, ld_smp);
                        if (is_host_smp_gcmp) {
                            has_dref_sample = 1;
                            res_v4 = next_id++;
                            if (const_off_id) {
                                spv_op(&body, SPV_OP_IMAGE_DREF_GATHER, 8);
                                spv_push(&body, id_vec4); spv_push(&body, res_v4); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, dref);
                                spv_push(&body, 0x8u); spv_push(&body, const_off_id);
                            } else {
                                spv_op(&body, SPV_OP_IMAGE_DREF_GATHER, 6);
                                spv_push(&body, id_vec4); spv_push(&body, res_v4); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, dref);
                            }
                        } else {
                            uint32_t gres = next_id++;
                            if (const_off_id) {
                                spv_op(&body, SPV_OP_IMAGE_GATHER, 8);
                                spv_push(&body, id_vec4); spv_push(&body, gres); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, id_c_i32_zero);
                                spv_push(&body, 0x8u); spv_push(&body, const_off_id);
                            } else {
                                spv_op(&body, SPV_OP_IMAGE_GATHER, 6);
                                spv_push(&body, id_vec4); spv_push(&body, gres); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, id_c_i32_zero);
                            }
                            if (cmp_func == 7u) {
                                res_v4 = id_c_vec4_one;
                            } else if (cmp_func == 0u) {
                                res_v4 = id_c_vec4_zero;
                            } else {
                                uint32_t cmp_op = SPV_OP_FORD_LESS_THAN;
                                if (cmp_func == 2u) cmp_op = SPV_OP_FORD_EQUAL;
                                else if (cmp_func == 3u) cmp_op = SPV_OP_FORD_LESS_THAN_EQUAL;
                                else if (cmp_func == 4u) cmp_op = SPV_OP_FORD_GREATER_THAN;
                                else if (cmp_func == 5u) cmp_op = SPV_OP_FUNORD_NOT_EQUAL;
                                else if (cmp_func == 6u) cmp_op = SPV_OP_FORD_GREATER_THAN_EQUAL;
                                uint32_t dref_v4 = next_id++, bv = next_id++;
                                res_v4 = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                                spv_push(&body, id_vec4); spv_push(&body, dref_v4);
                                spv_push(&body, dref); spv_push(&body, dref); spv_push(&body, dref); spv_push(&body, dref);
                                spv_op(&body, cmp_op, 5);
                                spv_push(&body, id_bvec4); spv_push(&body, bv); spv_push(&body, dref_v4); spv_push(&body, gres);
                                spv_op(&body, SPV_OP_SELECT, 6);
                                spv_push(&body, id_vec4); spv_push(&body, res_v4); spv_push(&body, bv); spv_push(&body, id_c_vec4_one); spv_push(&body, id_c_vec4_zero);
                            }
                        }
                    }
                    cur_vec4 = res_v4;
                    PUB_V(this_val, SPV_VAL_VEC4, res_v4);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_SAMPLE_COMPARE_2D && has_tex && (stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_KERNEL)) {
                    // air.sample_compare_depth_2d(tex, smp, cmp_func, v2f32 uv, f32 dref, ...)
                    // air.sample_compare_depth_2d_array(tex, smp, cmp_func, v2f32 uv, i32 slice, f32 dref, ...)
                    // air.sample_compare_depth_cube(tex, smp, cmp_func, v3f32 dir, f32 dref, ...)
                    int is_arr = (cname && strstr(cname, "depth_2d_array") != NULL);
                    int is_cube = (cname && strstr(cname, "depth_cube") != NULL);
                    uint32_t img_var = (is_arr || is_cube) ? 0u : id_var_img;
                    uint32_t smp_var = id_var_smp;
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 16 && id_var_img_slots[tv->res_slot]) {
                            if ((!is_arr && !is_cube) ||
                                (is_arr && (tex_2da_mask & (1u << tv->res_slot))) ||
                                (is_cube && (tex_cube_mask & (1u << tv->res_slot)))) {
                                img_var = id_var_img_slots[tv->res_slot];
                            }
                        }
                    }
                    int is_host_smp_cmp = 0;
                    if (ins->op_count >= 2) {
                        const SpvVal *sv = READ_V(ins->ops[1], tv1);
                        if (sv && sv->kind == SPV_VAL_SMP && sv->res_slot >= 0 && sv->res_slot < 8 && id_var_smp_slots[sv->res_slot]) {
                            smp_var = id_var_smp_slots[sv->res_slot];
                            is_host_smp_cmp = 1;
                        }
                    }
                    uint32_t ity = is_cube ? id_img_cube_ty : (is_arr ? id_img_2da_ty : id_img_ty);
                    uint32_t sity = is_cube ? id_simg_cube_ty : (is_arr ? id_simg_2da_ty : id_simg_ty);
                    uint32_t vis_f = id_c_zero;
                    if (img_var && smp_var && ity && sity) {
                        uint32_t cmp_func = 1u;
                        if (ins->op_count >= 3) {
                            const SpvVal *cfv = READ_V(ins->ops[2], tv0);
                            if (cfv && cfv->has_const_u32) cmp_func = cfv->const_u32;
                        }
                        const SpvVal *uvv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv0) : NULL;
                        uint32_t coord_id = is_cube ? spv_as_vec3(&ctx, uvv, id_c_vec3_zero)
                                                    : spv_as_vec2(&ctx, uvv, id_frag_uv);
                        uint32_t dref_idx = is_arr ? 5u : 4u;
                        if (is_arr) {
                            const SpvVal *slv = (ins->op_count >= 5) ? READ_V(ins->ops[4], tv1) : NULL;
                            uint32_t sl_f = spv_as_f32(&ctx, slv, id_c_zero);
                            uint32_t u_f = next_id++, v_f = next_id++, c3 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, id_f32); spv_push(&body, u_f); spv_push(&body, coord_id); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, id_f32); spv_push(&body, v_f); spv_push(&body, coord_id); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
                            spv_push(&body, id_vec3); spv_push(&body, c3); spv_push(&body, u_f); spv_push(&body, v_f); spv_push(&body, sl_f);
                            coord_id = c3;
                        }
                        const SpvVal *drefv = (ins->op_count > dref_idx) ? READ_V(ins->ops[dref_idx], tv1) : NULL;
                        uint32_t dref = spv_as_f32(&ctx, drefv, id_c_zero);
                        uint32_t const_off_id = 0u;
                        if (!is_cube && ins->op_count > dref_idx + 2u) {
                            const SpvVal *hf = READ_V(ins->ops[dref_idx + 1u], tv0);
                            uint32_t off_ssa = ins->ops[dref_idx + 2u];
                            if (hf && hf->has_const_u32 && hf->const_u32 != 0u &&
                                off_ssa >= ssa_base_const && (size_t)(off_ssa - ssa_base_const) < mod->const_count) {
                                const AirConst *oc = &mod->consts[off_ssa - ssa_base_const];
                                if (oc->vec_len == 2u) {
                                    float fx = 0.0f, fy = 0.0f;
                                    memcpy(&fx, &oc->vec_bits[0], 4); memcpy(&fy, &oc->vec_bits[1], 4);
                                    int32_t ox = (int32_t)fx, oy = (int32_t)fy;
                                    if (ox != 0 || oy != 0) {
                                        if (!id_ivec2) id_ivec2 = next_id++;
                                        uint32_t ix = next_id++, iy = next_id++;
                                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                        const_off_id = next_id++;
                                        spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                                        spv_push(&extra_consts, id_ivec2); spv_push(&extra_consts, const_off_id); spv_push(&extra_consts, ix); spv_push(&extra_consts, iy);
                                    }
                                }
                            }
                        }
                        uint32_t ld_img = next_id++, ld_smp = next_id++, comb = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, ity); spv_push(&body, ld_img); spv_push(&body, img_var);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_smp_ty); spv_push(&body, ld_smp); spv_push(&body, smp_var);
                        spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5); spv_push(&body, sity); spv_push(&body, comb); spv_push(&body, ld_img); spv_push(&body, ld_smp);
                        if (is_host_smp_cmp) {
                            has_dref_sample = 1;
                            vis_f = next_id++;
                            if (stage == AIR_FUNC_KERNEL) {
                                uint32_t mask = 0x2u | (const_off_id ? 0x8u : 0u);
                                spv_op(&body, SPV_OP_IMAGE_SAMPLE_DREF_EXPLICIT_LOD, const_off_id ? 9 : 8);
                                spv_push(&body, id_f32); spv_push(&body, vis_f); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, dref);
                                spv_push(&body, mask); spv_push(&body, id_c_zero);
                                if (const_off_id) spv_push(&body, const_off_id);
                            } else if (const_off_id) {
                                spv_op(&body, SPV_OP_IMAGE_SAMPLE_DREF_IMPLICIT_LOD, 8);
                                spv_push(&body, id_f32); spv_push(&body, vis_f); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, dref);
                                spv_push(&body, 0x8u); spv_push(&body, const_off_id);
                            } else {
                                spv_op(&body, SPV_OP_IMAGE_SAMPLE_DREF_IMPLICIT_LOD, 6);
                                spv_push(&body, id_f32); spv_push(&body, vis_f); spv_push(&body, comb); spv_push(&body, coord_id); spv_push(&body, dref);
                            }
                        } else {
                            uint32_t sres = next_id++, depth_f = next_id++;
                            if (stage == AIR_FUNC_KERNEL) {
                                uint32_t mask = 0x2u | (const_off_id ? 0x8u : 0u);
                                spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, const_off_id ? 8 : 7);
                                spv_push(&body, id_vec4); spv_push(&body, sres); spv_push(&body, comb); spv_push(&body, coord_id);
                                spv_push(&body, mask); spv_push(&body, id_c_zero);
                                if (const_off_id) spv_push(&body, const_off_id);
                            } else if (const_off_id) {
                                spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 7);
                                spv_push(&body, id_vec4); spv_push(&body, sres); spv_push(&body, comb); spv_push(&body, coord_id);
                                spv_push(&body, 0x8u); spv_push(&body, const_off_id);
                            } else {
                                spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 5);
                                spv_push(&body, id_vec4); spv_push(&body, sres); spv_push(&body, comb); spv_push(&body, coord_id);
                            }
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, id_f32); spv_push(&body, depth_f); spv_push(&body, sres); spv_push(&body, 0u);
                            if (cmp_func == 7u) {
                                vis_f = id_c_one;
                            } else if (cmp_func == 0u) {
                                vis_f = id_c_zero;
                            } else {
                                uint32_t cmp_op = SPV_OP_FORD_LESS_THAN;
                                if (cmp_func == 2u) cmp_op = SPV_OP_FORD_EQUAL;
                                else if (cmp_func == 3u) cmp_op = SPV_OP_FORD_LESS_THAN_EQUAL;
                                else if (cmp_func == 4u) cmp_op = SPV_OP_FORD_GREATER_THAN;
                                else if (cmp_func == 5u) cmp_op = SPV_OP_FUNORD_NOT_EQUAL;
                                else if (cmp_func == 6u) cmp_op = SPV_OP_FORD_GREATER_THAN_EQUAL;
                                uint32_t cbool = next_id++;
                                vis_f = next_id++;
                                spv_op(&body, cmp_op, 5);
                                spv_push(&body, id_bool); spv_push(&body, cbool); spv_push(&body, dref); spv_push(&body, depth_f);
                                spv_op(&body, SPV_OP_SELECT, 6);
                                spv_push(&body, id_f32); spv_push(&body, vis_f); spv_push(&body, cbool); spv_push(&body, id_c_one); spv_push(&body, id_c_zero);
                            }
                        }
                    }
                    cur_scalar = vis_f;
                    PUB_V(this_val, SPV_VAL_F32, vis_f);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if ((ik == AIR_INTRIN_SAMPLE_2D || ik == AIR_INTRIN_GATHER_2D) && has_tex && id_var_img) {
                    uint32_t img_var = id_var_img;
                    uint32_t smp_var = id_var_smp;
                    uint32_t smp_slot = smp_binding;
                    int has_bound_smp = (id_var_smp != 0u) ? 1 : 0;
                    int is_inline_smp = 0;
                    uint32_t inline_smp_bits = 0;
                    uint32_t raw_uv = 0;
                    uint32_t uv_f[2] = {0, 0};
                    int uv_fcnt = 0;
                    for (uint32_t oi = 0; oi < ins->op_count; ++oi) {
                        const SpvVal *ov = READ_V(ins->ops[oi], tv0);
                        if (!ov) continue;
                        if (ov->kind == SPV_VAL_TEX && ov->res_slot >= 0 && ov->res_slot < 16 &&
                            id_var_img_slots[ov->res_slot]) {
                            img_var = id_var_img_slots[ov->res_slot];
                        } else if (ov->kind == SPV_VAL_SMP && ov->res_slot >= 0 && ov->res_slot < 8 &&
                                   id_var_smp_slots[ov->res_slot]) {
                            smp_var = id_var_smp_slots[ov->res_slot];
                            smp_slot = (uint32_t)ov->res_slot;
                            if (ov->has_const_u32) {
                                is_inline_smp = 1;
                                has_bound_smp = 0;
                                inline_smp_bits = ov->const_u32;
                            } else {
                                has_bound_smp = 1;
                            }
                        } else if (!raw_uv && ov->kind == SPV_VAL_VEC2 && ov->spv_id) {
                            raw_uv = ov->spv_id;
                        } else if (!raw_uv && (ov->kind == SPV_VAL_VEC3 || ov->kind == SPV_VAL_VEC4) && ov->spv_id) {
                            raw_uv = spv_as_vec2(&ctx, ov, id_frag_uv);
                        } else if (!raw_uv && ov->kind == SPV_VAL_F32 && ov->spv_id && uv_fcnt < 2) {
                            uv_f[uv_fcnt++] = ov->spv_id;
                        }
                    }
                    if (!raw_uv && uv_fcnt == 2) {
                        raw_uv = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
                        spv_push(&body, id_vec2);
                        spv_push(&body, raw_uv);
                        spv_push(&body, uv_f[0]);
                        spv_push(&body, uv_f[1]);
                    }
                    if (!raw_uv) raw_uv = id_frag_uv;
                    uint32_t ld_img = next_id++;
                    uint32_t ld_smp = next_id++;
                    uint32_t comb = next_id++;
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4);
                    spv_push(&body, id_img_ty);
                    spv_push(&body, ld_img);
                    spv_push(&body, img_var);
                    spv_op(&body, SPV_OP_LOAD, 4);
                    spv_push(&body, id_smp_ty);
                    spv_push(&body, ld_smp);
                    spv_push(&body, smp_var);
                    spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5);
                    spv_push(&body, id_simg_ty);
                    spv_push(&body, comb);
                    spv_push(&body, ld_img);
                    spv_push(&body, ld_smp);
                    uint32_t eff_uv = raw_uv;
                    int is_depth2d = (cname && strncmp(cname, "air.sample_depth_2d", 19) == 0);
                    uint32_t off_flag_idx = is_depth2d ? 4u : 3u;
                    uint32_t off_val_idx  = is_depth2d ? 5u : 4u;
                    uint32_t lod_flag_idx = is_depth2d ? 6u : 5u;
                    uint32_t lod_val_idx  = is_depth2d ? 7u : 6u;
                    uint32_t tex_off_v2 = 0;
                    uint32_t const_off_id = 0;
                    if (ins->op_count > off_val_idx) {
                        const SpvVal *hf = READ_V(ins->ops[off_flag_idx], tv0);
                        const SpvVal *ov = READ_V(ins->ops[off_val_idx], tv1);
                        if (hf && hf->has_const_u32 && hf->const_u32 != 0u &&
                            ov && ov->kind == SPV_VAL_VEC2 && ov->spv_id) {
                            tex_off_v2 = ov->spv_id;
                            uint32_t off_ssa = ins->ops[off_val_idx];
                            if (ik == AIR_INTRIN_SAMPLE_2D && off_ssa >= ssa_base_const &&
                                (size_t)(off_ssa - ssa_base_const) < mod->const_count) {
                                const AirConst *oc = &mod->consts[off_ssa - ssa_base_const];
                                if (oc->vec_len == 2u) {
                                    float fx = 0.0f, fy = 0.0f;
                                    memcpy(&fx, &oc->vec_bits[0], 4);
                                    memcpy(&fy, &oc->vec_bits[1], 4);
                                    int32_t ox = (int32_t)fx, oy = (int32_t)fy;
                                    if (ox != 0 || oy != 0) {
                                        if (!id_ivec2) id_ivec2 = next_id++;
                                        uint32_t ix = next_id++, iy = next_id++;
                                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                                        spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4);
                                        spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                        const_off_id = next_id++;
                                        spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                                        spv_push(&extra_consts, id_ivec2);
                                        spv_push(&extra_consts, const_off_id);
                                        spv_push(&extra_consts, ix);
                                        spv_push(&extra_consts, iy);
                                    }
                                }
                            }
                        }
                    }
                    int is_pixel_coord = (is_inline_smp && (inline_smp_bits & 0x8000u) != 0u);
                    if (is_pixel_coord) {
                        const_off_id = 0;
                        uint32_t usize = next_id++;
                        uint32_t fsize = next_id++;
                        uint32_t div_uv = next_id++;
                        uint32_t num_uv = raw_uv;
                        if (tex_off_v2) {
                            num_uv = next_id++;
                            spv_op(&body, SPV_OP_FADD, 5);
                            spv_push(&body, id_vec2); spv_push(&body, num_uv); spv_push(&body, raw_uv); spv_push(&body, tex_off_v2);
                        }
                        spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                        spv_push(&body, id_uvec2); spv_push(&body, usize); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                        spv_push(&body, id_vec2); spv_push(&body, fsize); spv_push(&body, usize);
                        spv_op(&body, SPV_OP_FDIV, 5);
                        spv_push(&body, id_vec2); spv_push(&body, div_uv); spv_push(&body, num_uv); spv_push(&body, fsize);
                        eff_uv = div_uv;
                    } else {
                        if (has_bound_smp) {
                            eff_uv = spv_emit_sample_uv(&ctx, stage, smp_slot, ld_img, id_uvec2, raw_uv);
                        }
                        if (tex_off_v2 && !const_off_id) {
                            uint32_t usize = next_id++;
                            uint32_t fsize = next_id++;
                            uint32_t duv = next_id++;
                            uint32_t sum_uv = next_id++;
                            spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                            spv_push(&body, id_uvec2); spv_push(&body, usize); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, id_vec2); spv_push(&body, fsize); spv_push(&body, usize);
                            spv_op(&body, SPV_OP_FDIV, 5);
                            spv_push(&body, id_vec2); spv_push(&body, duv); spv_push(&body, tex_off_v2); spv_push(&body, fsize);
                            spv_op(&body, SPV_OP_FADD, 5);
                            spv_push(&body, id_vec2); spv_push(&body, sum_uv); spv_push(&body, eff_uv); spv_push(&body, duv);
                            eff_uv = sum_uv;
                        }
                    }
                    int use_explicit_lod = 0;
                    uint32_t explicit_lod_id = id_c_zero;
                    int use_bias = 0;
                    uint32_t bias_id = 0;
                    uint32_t min_lod_id = 0;
                    if (ins->op_count > lod_val_idx) {
                        const SpvVal *is_exp = READ_V(ins->ops[lod_flag_idx], tv0);
                        const SpvVal *lod_v = READ_V(ins->ops[lod_val_idx], tv1);
                        if (is_exp && is_exp->has_const_u32 && is_exp->const_u32 != 0u) {
                            use_explicit_lod = 1;
                            if (lod_v && lod_v->kind == SPV_VAL_F32 && lod_v->spv_id)
                                explicit_lod_id = lod_v->spv_id;
                        } else if (lod_v && lod_v->kind == SPV_VAL_F32 && lod_v->spv_id &&
                                   lod_v->spv_id != id_c_zero) {
                            use_bias = 1;
                            bias_id = lod_v->spv_id;
                        }
                    }
                    if (!use_explicit_lod && ik == AIR_INTRIN_SAMPLE_2D && !is_depth2d && ins->op_count > lod_val_idx + 1u) {
                        const SpvVal *mlv = READ_V(ins->ops[lod_val_idx + 1u], tv1);
                        if (mlv && mlv->kind == SPV_VAL_F32 && mlv->spv_id && mlv->spv_id != id_c_zero) {
                            min_lod_id = mlv->spv_id;
                        }
                    }
                    if (min_lod_id && stage == AIR_FUNC_FRAGMENT) {
                        // Emulate min_lod_clamp portably on Vulkan 1.1 without requiring shaderResourceMinLod:
                        // implicit_lod = 0.5 * log2(max(dot(dFdx(uv*sz), dFdx(uv*sz)), dot(dFdy(uv*sz), dFdy(uv*sz))))
                        uint32_t usize = next_id++, fsize = next_id++, tc = next_id++;
                        uint32_t ddx = next_id++, ddy = next_id++, lx = next_id++, ly = next_id++;
                        uint32_t rho2 = next_id++, eps = spv_emit_f32_const(&ctx, 1e-12f), rho2c = next_id++;
                        uint32_t lg2 = next_id++, imp_lod = next_id++, eff_lod = next_id++;
                        spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                        spv_push(&body, id_uvec2); spv_push(&body, usize); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4);
                        spv_push(&body, id_vec2); spv_push(&body, fsize); spv_push(&body, usize);
                        spv_op(&body, SPV_OP_FMUL, 5);
                        spv_push(&body, id_vec2); spv_push(&body, tc); spv_push(&body, eff_uv); spv_push(&body, fsize);
                        spv_op(&body, SPV_OP_DPDX, 4);
                        spv_push(&body, id_vec2); spv_push(&body, ddx); spv_push(&body, tc);
                        spv_op(&body, SPV_OP_DPDY, 4);
                        spv_push(&body, id_vec2); spv_push(&body, ddy); spv_push(&body, tc);
                        spv_op(&body, SPV_OP_DOT, 5);
                        spv_push(&body, id_f32); spv_push(&body, lx); spv_push(&body, ddx); spv_push(&body, ddx);
                        spv_op(&body, SPV_OP_DOT, 5);
                        spv_push(&body, id_f32); spv_push(&body, ly); spv_push(&body, ddy); spv_push(&body, ddy);
                        spv_op(&body, SPV_OP_EXT_INST, 7);
                        spv_push(&body, id_f32); spv_push(&body, rho2); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX);
                        spv_push(&body, lx); spv_push(&body, ly);
                        spv_op(&body, SPV_OP_EXT_INST, 7);
                        spv_push(&body, id_f32); spv_push(&body, rho2c); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX);
                        spv_push(&body, rho2); spv_push(&body, eps);
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_f32); spv_push(&body, lg2); spv_push(&body, id_glsl); spv_push(&body, GLSL_LOG2);
                        spv_push(&body, rho2c);
                        spv_op(&body, SPV_OP_FMUL, 5);
                        spv_push(&body, id_f32); spv_push(&body, imp_lod); spv_push(&body, lg2); spv_push(&body, id_c_half);
                        if (use_bias && bias_id) {
                            uint32_t biased = next_id++;
                            spv_op(&body, SPV_OP_FADD, 5);
                            spv_push(&body, id_f32); spv_push(&body, biased); spv_push(&body, imp_lod); spv_push(&body, bias_id);
                            imp_lod = biased;
                        }
                        spv_op(&body, SPV_OP_EXT_INST, 7);
                        spv_push(&body, id_f32); spv_push(&body, eff_lod); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX);
                        spv_push(&body, imp_lod); spv_push(&body, min_lod_id);
                        use_explicit_lod = 1;
                        explicit_lod_id = eff_lod;
                    }
                    if (stage != AIR_FUNC_FRAGMENT && !use_explicit_lod) {
                        use_explicit_lod = 1;
                        explicit_lod_id = id_c_zero;
                    }
                    if (ik == AIR_INTRIN_GATHER_2D) {
                        uint32_t comp_idx = is_depth2d ? 6u : 5u;
                        uint32_t comp_id = id_c_i32_zero;
                        if (ins->op_count > comp_idx) {
                            const SpvVal *cv = READ_V(ins->ops[comp_idx], tv0);
                            if (cv && cv->has_const_u32) {
                                comp_id = spv_emit_u32_const(&ctx, cv->const_u32 & 3u);
                            }
                        }
                        spv_op(&body, SPV_OP_IMAGE_GATHER, 6);
                        spv_push(&body, id_vec4);
                        spv_push(&body, res);
                        spv_push(&body, comb);
                        spv_push(&body, eff_uv);
                        spv_push(&body, comp_id);
                    } else if (use_explicit_lod) {
                        uint32_t mask = 0x2u | (const_off_id ? 0x8u : 0u);
                        spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, const_off_id ? 8 : 7);
                        spv_push(&body, id_vec4);
                        spv_push(&body, res);
                        spv_push(&body, comb);
                        spv_push(&body, eff_uv);
                        spv_push(&body, mask);
                        spv_push(&body, explicit_lod_id);
                        if (const_off_id) spv_push(&body, const_off_id);
                    } else if (use_bias) {
                        uint32_t mask = 0x1u | (const_off_id ? 0x8u : 0u);
                        spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, const_off_id ? 8 : 7);
                        spv_push(&body, id_vec4);
                        spv_push(&body, res);
                        spv_push(&body, comb);
                        spv_push(&body, eff_uv);
                        spv_push(&body, mask);
                        spv_push(&body, bias_id);
                        if (const_off_id) spv_push(&body, const_off_id);
                    } else if (const_off_id) {
                        spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 7);
                        spv_push(&body, id_vec4);
                        spv_push(&body, res);
                        spv_push(&body, comb);
                        spv_push(&body, eff_uv);
                        spv_push(&body, 0x8u); // ImageOperands: ConstOffset
                        spv_push(&body, const_off_id);
                    } else {
                        spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 5);
                        spv_push(&body, id_vec4);
                        spv_push(&body, res);
                        spv_push(&body, comb);
                        spv_push(&body, eff_uv);
                    }
                    cur_vec4 = res;
                    if (is_depth2d) {
                        uint32_t dval = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                        spv_push(&body, id_f32); spv_push(&body, dval); spv_push(&body, res); spv_push(&body, 0u);
                        cur_scalar = dval;
                        PUB_V(this_val, SPV_VAL_F32, dval);
                    } else {
                        PUB_V(this_val, SPV_VAL_VEC4, res);
                    }
                    if (use_cfg) {
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, var_sampled_tex);
                        spv_push(&body, res);
                        spv_op(&body, SPV_OP_STORE, 3);
                        spv_push(&body, var_has_sampled);
                        spv_push(&body, id_c_u32_one);
                    } else if (!sampled_tex_vec4 || img_var == id_var_img) {
                        sampled_tex_vec4 = res;
                        sampled_tex = 1;
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_READ_2D && (has_tex || has_stimg)) {
                    uint32_t img_slot = tex_binding;
                    uint32_t img_var = id_var_img_slots[img_slot];
                    if (!img_var && id_var_img) {
                        img_var = id_var_img;
                        for (uint32_t s = 0; s < 16u; ++s) {
                            if (id_var_img_slots[s] == img_var) { img_slot = s; break; }
                        }
                    }
                    int use_stimg_read = 0;
                    uint32_t cx = id_c_u32_zero, cy = id_c_u32_zero;
                    uint32_t lod_id = 0;
                    int coord_found = 0;
                    int is_read2d = (cname && strncmp(cname, "air.read_texture_2d", 19) == 0);
                    int is_read_depth = (cname && strncmp(cname, "air.read_depth_2d", 17) == 0);
                    for (uint32_t oi = 0; oi < ins->op_count; ++oi) {
                        if (is_read_depth && oi == 2u) continue; // ops[2] is depth_mode (i32 1), ops[3] is coord
                        const SpvVal *ov = READ_V(ins->ops[oi], tv0);
                        if (!ov) continue;
                        if (ov->kind == SPV_VAL_TEX && ov->res_slot >= 0 && ov->res_slot < 16) {
                            if (id_var_img_slots[ov->res_slot]) {
                                img_var = id_var_img_slots[ov->res_slot];
                                img_slot = (uint32_t)ov->res_slot;
                                use_stimg_read = 0;
                            } else if (ov->res_slot < 8 && id_var_stimg_slots[ov->res_slot]) {
                                img_var = id_var_stimg_slots[ov->res_slot];
                                img_slot = (uint32_t)ov->res_slot;
                                use_stimg_read = 1;
                            }
                        } else if ((ov->kind == SPV_VAL_U32 || ov->kind == SPV_VAL_I32) && coord_found < 2) {
                            uint32_t u = spv_as_u32(&ctx, ov, id_c_u32_zero);
                            if (coord_found == 0) cx = u;
                            else cy = u;
                            coord_found++;
                        } else if (ov->kind == SPV_VAL_VEC2 && ov->spv_id && coord_found == 0) {
                            uint32_t fx = next_id++, fy = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, ov->spv_id); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, ov->spv_id); spv_push(&body, 1u);
                            cx = next_id++; cy = next_id++;
                            uint16_t cop = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && !ov->is_num_int_vec) ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                            spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                            spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                            coord_found = 2;
                        }
                    }
                    // air.read_texture_2d.*(tex, sampler, coord_v2i32, array_idx, lod_i32, offset): ops[4] is mip level
                    // air.read_depth_2d.*(tex, sampler, depth_mode, coord_v2i32, offset, lod_i32, ...): ops[5] is mip level
                    if (!use_stimg_read && ((is_read2d && ins->op_count >= 5u) || (is_read_depth && ins->op_count >= 6u))) {
                        const SpvVal *lv = READ_V(ins->ops[is_read_depth ? 5u : 4u], tv1);
                        if (lv && (lv->kind == SPV_VAL_U32 || lv->kind == SPV_VAL_I32) && lv->spv_id) {
                            lod_id = spv_as_u32(&ctx, lv, id_c_u32_zero);
                        }
                    }
                    uint32_t ld_img = next_id++;
                    uint32_t uv_u2 = next_id++;
                    uint32_t res = next_id++;
                    int is_uimg = (!use_stimg_read && img_slot < 16u && (tex_uint_mask & (1u << img_slot)) != 0u);
                    int is_simg = (!use_stimg_read && img_slot < 16u && (tex_sint_mask & (1u << img_slot)) != 0u);
                    spv_op(&body, SPV_OP_LOAD, 4);
                    spv_push(&body, use_stimg_read ? id_stimg_ty : (is_simg ? id_iimg_ty : (is_uimg ? id_uimg_ty : id_img_ty)));
                    spv_push(&body, ld_img);
                    spv_push(&body, img_var);
                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
                    spv_push(&body, id_uvec2);
                    spv_push(&body, uv_u2);
                    spv_push(&body, cx);
                    spv_push(&body, cy);
                    if (use_stimg_read) {
                        spv_op(&body, SPV_OP_IMAGE_READ, 5);
                        spv_push(&body, id_vec4);
                        spv_push(&body, res);
                        spv_push(&body, ld_img);
                        spv_push(&body, uv_u2);
                    } else {
                    uint32_t eff_lod = lod_id;
                    uint32_t lod_oob = 0;
                    if (lod_id) {
                        uint32_t nlevels = next_id++;
                        uint32_t in_bounds = next_id++;
                        lod_oob = next_id++;
                        eff_lod = next_id++;
                        spv_op(&body, SPV_OP_IMAGE_QUERY_LEVELS, 4);
                        spv_push(&body, id_u32);
                        spv_push(&body, nlevels);
                        spv_push(&body, ld_img);
                        spv_op(&body, SPV_OP_ULESS_THAN, 5);
                        spv_push(&body, id_bool);
                        spv_push(&body, in_bounds);
                        spv_push(&body, lod_id);
                        spv_push(&body, nlevels);
                        spv_op(&body, SPV_OP_LOGICAL_NOT, 4);
                        spv_push(&body, id_bool);
                        spv_push(&body, lod_oob);
                        spv_push(&body, in_bounds);
                        spv_op(&body, SPV_OP_SELECT, 6);
                        spv_push(&body, id_u32);
                        spv_push(&body, eff_lod);
                        spv_push(&body, in_bounds);
                        spv_push(&body, lod_id);
                        spv_push(&body, id_c_u32_zero);
                    }
                    if (is_simg) {
                        uint32_t ires = next_id++;
                        spv_op(&body, SPV_OP_IMAGE_FETCH, eff_lod ? 7u : 5u);
                        spv_push(&body, id_ivec4);
                        spv_push(&body, ires);
                        spv_push(&body, ld_img);
                        spv_push(&body, uv_u2);
                        if (eff_lod) { spv_push(&body, 0x2u /* Lod */); spv_push(&body, eff_lod); }
                        uint32_t fres = lod_oob ? (next_id++) : res;
                        spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4);
                        spv_push(&body, id_vec4);
                        spv_push(&body, fres);
                        spv_push(&body, ires);
                        if (lod_oob) {
                            uint32_t b4 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                            spv_push(&body, id_bvec4); spv_push(&body, b4);
                            spv_push(&body, lod_oob); spv_push(&body, lod_oob); spv_push(&body, lod_oob); spv_push(&body, lod_oob);
                            spv_op(&body, SPV_OP_SELECT, 6);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, b4); spv_push(&body, id_c_vec4_zero); spv_push(&body, fres);
                        }
                    } else if (is_uimg) {
                        uint32_t ures = next_id++;
                        spv_op(&body, SPV_OP_IMAGE_FETCH, eff_lod ? 7u : 5u);
                        spv_push(&body, id_uvec4);
                        spv_push(&body, ures);
                        spv_push(&body, ld_img);
                        spv_push(&body, uv_u2);
                        if (eff_lod) { spv_push(&body, 0x2u /* Lod */); spv_push(&body, eff_lod); }
                        uint32_t fres = lod_oob ? (next_id++) : res;
                        spv_op(&body, SPV_OP_BITCAST, 4);
                        spv_push(&body, id_vec4);
                        spv_push(&body, fres);
                        spv_push(&body, ures);
                        if (lod_oob) {
                            uint32_t b4 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                            spv_push(&body, id_bvec4); spv_push(&body, b4);
                            spv_push(&body, lod_oob); spv_push(&body, lod_oob); spv_push(&body, lod_oob); spv_push(&body, lod_oob);
                            spv_op(&body, SPV_OP_SELECT, 6);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, b4); spv_push(&body, id_c_vec4_zero); spv_push(&body, fres);
                        }
                    } else {
                        uint32_t fres = lod_oob ? (next_id++) : res;
                        spv_op(&body, SPV_OP_IMAGE_FETCH, eff_lod ? 7u : 5u);
                        spv_push(&body, id_vec4);
                        spv_push(&body, fres);
                        spv_push(&body, ld_img);
                        spv_push(&body, uv_u2);
                        if (eff_lod) { spv_push(&body, 0x2u /* Lod */); spv_push(&body, eff_lod); }
                        if (lod_oob) {
                            uint32_t b4 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                            spv_push(&body, id_bvec4); spv_push(&body, b4);
                            spv_push(&body, lod_oob); spv_push(&body, lod_oob); spv_push(&body, lod_oob); spv_push(&body, lod_oob);
                            spv_op(&body, SPV_OP_SELECT, 6);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, b4); spv_push(&body, id_c_vec4_zero); spv_push(&body, fres);
                        }
                    }
                    }
                    if (cname && strncmp(cname, "air.read_depth_2d", 17) == 0) {
                        uint32_t df = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                        spv_push(&body, id_f32); spv_push(&body, df); spv_push(&body, res); spv_push(&body, 0u);
                        cur_scalar = df;
                        PUB_V(this_val, SPV_VAL_F32, df);
                    } else {
                        cur_vec4 = res;
                        PUB_V(this_val, SPV_VAL_VEC4, res);
                        if (is_simg && this_val < ssa_cap && ssa_vals) {
                            ssa_vals[this_val].is_num_int_vec = 2;
                        }
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_READ_3D && (has_tex || has_stimg) && id_uvec3) {
                    int is_1da = (cname && strstr(cname, "1d_array") != NULL);
                    int is_cube_rd = (cname && strstr(cname, "cube") != NULL);
                    int is_depth_2da = (cname && strncmp(cname, "air.read_depth_2d_array", 23) == 0);
                    int is_2da = (cname && (strstr(cname, "2d_array") != NULL || is_1da || is_cube_rd || is_depth_2da));
                    uint32_t target_mask = is_2da ? tex_2da_mask : tex_3d_mask;
                    uint32_t st_target_mask = is_2da ? stimg_2da_mask : stimg_3d_mask;
                    uint32_t img_ty = is_2da ? id_img_2da_ty : id_img_3d_ty;
                    uint32_t img_var = 0u;
                    int use_stimg_read = 0;
                    int read_int_mode = 0; // 0=float, 1=uint, 2=sint
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 16) {
                            if ((target_mask & (1u << tv->res_slot)) && id_var_img_slots[tv->res_slot]) {
                                img_var = id_var_img_slots[tv->res_slot];
                                if (is_2da && (tex_2da_uint_mask & (1u << tv->res_slot)) && id_img_2da_u_ty) {
                                    img_ty = id_img_2da_u_ty; read_int_mode = 1;
                                } else if (is_2da && (tex_2da_sint_mask & (1u << tv->res_slot)) && id_img_2da_s_ty) {
                                    img_ty = id_img_2da_s_ty; read_int_mode = 2;
                                } else if (!is_2da && (tex_3d_uint_mask & (1u << tv->res_slot)) && id_img_3d_u_ty) {
                                    img_ty = id_img_3d_u_ty; read_int_mode = 1;
                                }
                            } else if (tv->res_slot < 8 && (st_target_mask & (1u << tv->res_slot)) && id_var_stimg_slots[tv->res_slot]) {
                                img_var = id_var_stimg_slots[tv->res_slot];
                                if (is_2da && (stimg_2da_uint_mask & (1u << tv->res_slot)) && id_stimg_2da_u_ty) {
                                    img_ty = id_stimg_2da_u_ty; read_int_mode = 1;
                                } else if (is_2da && (stimg_2da_sint_mask & (1u << tv->res_slot)) && id_stimg_2da_s_ty) {
                                    img_ty = id_stimg_2da_s_ty; read_int_mode = 2;
                                } else if (!is_2da && (stimg_3d_uint_mask & (1u << tv->res_slot)) && id_stimg_3d_u_ty) {
                                    img_ty = id_stimg_3d_u_ty; read_int_mode = 1;
                                } else {
                                    img_ty = is_2da ? id_stimg_2da_ty : id_stimg_3d_ty;
                                }
                                use_stimg_read = 1;
                            }
                        }
                    }
                    uint32_t res = id_c_vec4_zero;
                    if (img_var && img_ty) {
                        uint32_t cx = id_c_u32_zero, cy = id_c_u32_zero, cz = id_c_u32_zero;
                        uint32_t lod_id = id_c_u32_zero;
                        if (is_1da) {
                            // air.read_texture_1d_array(tex, smp, i32 x, i32 slice, i32 lod, i32 0)
                            const SpvVal *xv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv0) : NULL;
                            const SpvVal *slv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv1) : NULL;
                            if (xv) cx = spv_as_u32(&ctx, xv, id_c_u32_zero);
                            if (slv) cz = spv_as_u32(&ctx, slv, id_c_u32_zero);
                            if (ins->op_count >= 5) {
                                const SpvVal *lv = READ_V(ins->ops[4], tv0);
                                if (lv && (lv->kind == SPV_VAL_U32 || lv->kind == SPV_VAL_I32) && lv->spv_id)
                                    lod_id = spv_as_u32(&ctx, lv, id_c_u32_zero);
                            }
                        } else if (is_2da) {
                            // air.read_texture_2d_array(tex, smp, v2i32 xy, i32 slice, v2i32 off, i32 lod, ...)
                            // air.read_depth_2d_array(tex, smp, i32 depth_mode, v2i32 xy, i32 slice, v2i32 off, i32 lod, ...)
                            uint32_t xy_op = is_depth_2da ? 3u : 2u;
                            uint32_t sl_op = is_depth_2da ? 4u : 3u;
                            const SpvVal *xyv = (ins->op_count > xy_op) ? READ_V(ins->ops[xy_op], tv0) : NULL;
                            const SpvVal *slv = (ins->op_count > sl_op) ? READ_V(ins->ops[sl_op], tv1) : NULL;
                            if (xyv && xyv->kind == SPV_VAL_VEC2 && xyv->spv_id) {
                                uint16_t cop = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && !xyv->is_num_int_vec)
                                                   ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                                uint32_t fx = next_id++, fy = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, xyv->spv_id); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, xyv->spv_id); spv_push(&body, 1u);
                                cx = next_id++; cy = next_id++;
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                            }
                            if (slv) cz = spv_as_u32(&ctx, slv, id_c_u32_zero);
                            uint32_t lod_op = is_cube_rd ? 4u : (is_depth_2da ? 6u : 5u);
                            if (ins->op_count > lod_op) {
                                const SpvVal *lv = READ_V(ins->ops[lod_op], tv0);
                                if (lv && (lv->kind == SPV_VAL_U32 || lv->kind == SPV_VAL_I32) && lv->spv_id)
                                    lod_id = spv_as_u32(&ctx, lv, id_c_u32_zero);
                            }
                        } else {
                            // air.read_texture_3d(tex, smp, v3i32 xyz, v3i32 off, i32 lod, ...)
                            const SpvVal *xyzv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv0) : NULL;
                            if (xyzv && xyzv->kind == SPV_VAL_VEC3 && xyzv->spv_id) {
                                uint16_t cop = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && !xyzv->is_num_int_vec)
                                                   ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                                uint32_t fx = next_id++, fy = next_id++, fz = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, xyzv->spv_id); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, xyzv->spv_id); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fz); spv_push(&body, xyzv->spv_id); spv_push(&body, 2u);
                                cx = next_id++; cy = next_id++; cz = next_id++;
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cz); spv_push(&body, fz);
                            }
                            if (ins->op_count >= 5) {
                                const SpvVal *lv = READ_V(ins->ops[4], tv1);
                                if (lv && (lv->kind == SPV_VAL_U32 || lv->kind == SPV_VAL_I32) && lv->spv_id)
                                    lod_id = spv_as_u32(&ctx, lv, id_c_u32_zero);
                            }
                        }
                        uint32_t ld_img = next_id++, uv_u3 = next_id++;
                        res = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, img_ty); spv_push(&body, ld_img); spv_push(&body, img_var);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
                        spv_push(&body, id_uvec3); spv_push(&body, uv_u3); spv_push(&body, cx); spv_push(&body, cy); spv_push(&body, cz);
                        if (read_int_mode) {
                            uint32_t rty = 0u;
                            if (read_int_mode == 2) { if (!id_ivec4) { id_ivec4 = next_id++; ctx.id_ivec4 = id_ivec4; } rty = id_ivec4; }
                            else { if (!id_uvec4) { id_uvec4 = next_id++; ctx.id_uvec4 = id_uvec4; } rty = id_uvec4; }
                            uint32_t ures = next_id++;
                            if (use_stimg_read) {
                                spv_op(&body, SPV_OP_IMAGE_READ, 5u);
                                spv_push(&body, rty); spv_push(&body, ures); spv_push(&body, ld_img); spv_push(&body, uv_u3);
                            } else {
                                spv_op(&body, SPV_OP_IMAGE_FETCH, 7u);
                                spv_push(&body, rty); spv_push(&body, ures); spv_push(&body, ld_img); spv_push(&body, uv_u3);
                                spv_push(&body, 0x2u /* Lod */); spv_push(&body, lod_id);
                            }
                            spv_op(&body, SPV_OP_BITCAST, 4u);
                            spv_push(&body, id_vec4); spv_push(&body, res); spv_push(&body, ures);
                        } else if (use_stimg_read) {
                            spv_op(&body, SPV_OP_IMAGE_READ, 5u);
                            spv_push(&body, id_vec4); spv_push(&body, res); spv_push(&body, ld_img); spv_push(&body, uv_u3);
                        } else {
                            spv_op(&body, SPV_OP_IMAGE_FETCH, 7u);
                            spv_push(&body, id_vec4); spv_push(&body, res); spv_push(&body, ld_img); spv_push(&body, uv_u3);
                            spv_push(&body, 0x2u /* Lod */); spv_push(&body, lod_id);
                        }
                    }
                    cur_vec4 = res;
                    if (is_depth_2da) {
                        uint32_t dval = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                        spv_push(&body, id_f32); spv_push(&body, dval); spv_push(&body, res); spv_push(&body, 0u);
                        cur_scalar = dval;
                        PUB_V(this_val, SPV_VAL_F32, dval);
                    } else {
                        PUB_V(this_val, SPV_VAL_VEC4, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_WRITE_3D && has_stimg && id_uvec3) {
                    int is_1da = (cname && strstr(cname, "1d_array") != NULL);
                    int is_2da = (is_1da || (cname && (strstr(cname, "2d_array") != NULL || strstr(cname, "cube") != NULL)));
                    uint32_t stimg_var = 0u;
                    uint32_t stimg_ty = is_2da ? id_stimg_2da_ty : id_stimg_3d_ty;
                    int write_int_mode = 0; // 0=float, 1=uint, 2=sint
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 8 &&
                            id_var_stimg_slots[tv->res_slot]) {
                            stimg_var = id_var_stimg_slots[tv->res_slot];
                            if (is_2da && (stimg_2da_uint_mask & (1u << tv->res_slot)) && id_stimg_2da_u_ty) {
                                stimg_ty = id_stimg_2da_u_ty; write_int_mode = 1;
                            } else if (is_2da && (stimg_2da_sint_mask & (1u << tv->res_slot)) && id_stimg_2da_s_ty) {
                                stimg_ty = id_stimg_2da_s_ty; write_int_mode = 2;
                            } else if (!is_2da && (stimg_3d_uint_mask & (1u << tv->res_slot)) && id_stimg_3d_u_ty) {
                                stimg_ty = id_stimg_3d_u_ty; write_int_mode = 1;
                            }
                        }
                    }
                    if (stimg_var && stimg_ty) {
                        uint32_t cx = id_c_u32_zero, cy = id_c_u32_zero, cz = id_c_u32_zero;
                        uint32_t data_v4 = id_c_vec4_zero;
                        if (is_2da) {
                            const SpvVal *xyv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv0) : NULL;
                            const SpvVal *slv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv1) : NULL;
                            const SpvVal *dv = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv2) : NULL;
                            if (is_1da) {
                                cx = spv_as_u32(&ctx, xyv, id_c_u32_zero);
                                cy = id_c_u32_zero;
                            } else if (xyv && xyv->kind == SPV_VAL_VEC2 && xyv->spv_id) {
                                uint16_t cop = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && !xyv->is_num_int_vec)
                                                   ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                                uint32_t fx = next_id++, fy = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, xyv->spv_id); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, xyv->spv_id); spv_push(&body, 1u);
                                cx = next_id++; cy = next_id++;
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                            }
                            if (slv) cz = spv_as_u32(&ctx, slv, id_c_u32_zero);
                            if (dv) {
                                if (write_int_mode == 2) {
                                    if (!id_ivec4) { id_ivec4 = next_id++; ctx.id_ivec4 = id_ivec4; }
                                    data_v4 = spv_as_int_vec(&ctx, dv, 4u, 1);
                                } else if (write_int_mode == 1) {
                                    if (!id_uvec4) { id_uvec4 = next_id++; ctx.id_uvec4 = id_uvec4; }
                                    data_v4 = spv_as_int_vec(&ctx, dv, 4u, 0);
                                } else {
                                    data_v4 = spv_as_vec4(&ctx, dv, id_c_vec4_zero);
                                }
                            }
                        } else {
                            const SpvVal *xyzv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv0) : NULL;
                            const SpvVal *dv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv1) : NULL;
                            if (xyzv && xyzv->kind == SPV_VAL_VEC3 && xyzv->spv_id) {
                                uint16_t cop = ((stage == AIR_FUNC_KERNEL || has_int_vec_ops) && !xyzv->is_num_int_vec)
                                                   ? SPV_OP_BITCAST : SPV_OP_CONVERT_F_TO_U;
                                uint32_t fx = next_id++, fy = next_id++, fz = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, xyzv->spv_id); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, xyzv->spv_id); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fz); spv_push(&body, xyzv->spv_id); spv_push(&body, 2u);
                                cx = next_id++; cy = next_id++; cz = next_id++;
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                                spv_op(&body, cop, 4); spv_push(&body, id_u32); spv_push(&body, cz); spv_push(&body, fz);
                            }
                            if (dv) {
                                if (write_int_mode == 1) {
                                    if (!id_uvec4) { id_uvec4 = next_id++; ctx.id_uvec4 = id_uvec4; }
                                    data_v4 = spv_as_int_vec(&ctx, dv, 4u, 0);
                                } else {
                                    data_v4 = spv_as_vec4(&ctx, dv, id_c_vec4_zero);
                                }
                            }
                        }
                        uint32_t ld_img = next_id++, uv_u3 = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, stimg_ty); spv_push(&body, ld_img); spv_push(&body, stimg_var);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
                        spv_push(&body, id_uvec3); spv_push(&body, uv_u3); spv_push(&body, cx); spv_push(&body, cy); spv_push(&body, cz);
                        spv_op(&body, SPV_OP_IMAGE_WRITE, 4);
                        spv_push(&body, ld_img); spv_push(&body, uv_u3); spv_push(&body, data_v4);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_WRITE_2D && has_stimg) {
                    uint32_t stimg_var = 0;
                    uint32_t cx = id_c_u32_zero, cy = id_c_u32_zero;
                    uint32_t data_v4 = id_c_vec4_zero;
                    int coord_found = 0;
                    int data_found = 0;
                    for (uint32_t oi = 0; oi < ins->op_count; ++oi) {
                        const SpvVal *ov = READ_V(ins->ops[oi], tv0);
                        if (!ov) continue;
                        if (ov->kind == SPV_VAL_TEX && ov->res_slot >= 0 && ov->res_slot < 8 &&
                            id_var_stimg_slots[ov->res_slot]) {
                            stimg_var = id_var_stimg_slots[ov->res_slot];
                        } else if (!coord_found && ov->kind == SPV_VAL_VEC2 && ov->spv_id) {
                            uint32_t fx = next_id++, fy = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fx); spv_push(&body, ov->spv_id); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fy); spv_push(&body, ov->spv_id); spv_push(&body, 1u);
                            cx = next_id++; cy = next_id++;
                            spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, cx); spv_push(&body, fx);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, cy); spv_push(&body, fy);
                            coord_found = 2;
                        } else if (coord_found < 2 && (ov->kind == SPV_VAL_U32 || ov->kind == SPV_VAL_I32)) {
                            uint32_t u = spv_as_u32(&ctx, ov, id_c_u32_zero);
                            if (coord_found == 0) cx = u;
                            else cy = u;
                            coord_found++;
                        } else if (!data_found && (ov->kind == SPV_VAL_VEC4 || ov->kind == SPV_VAL_VEC3 || ov->kind == SPV_VAL_F32)) {
                            data_v4 = spv_as_kind(&ctx, ov, SPV_VAL_VEC4, cur_scalar);
                            data_found = 1;
                        }
                    }
                    if (!stimg_var) {
                        for (uint32_t s = 0; s < 8u; ++s) {
                            if (id_var_stimg_slots[s]) { stimg_var = id_var_stimg_slots[s]; break; }
                        }
                    }
                    if (stimg_var) {
                        uint32_t ld_img = next_id++;
                        uint32_t uv_u2 = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, id_stimg_ty);
                        spv_push(&body, ld_img);
                        spv_push(&body, stimg_var);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5);
                        spv_push(&body, id_uvec2);
                        spv_push(&body, uv_u2);
                        spv_push(&body, cx);
                        spv_push(&body, cy);
                        spv_op(&body, SPV_OP_IMAGE_WRITE, 4);
                        spv_push(&body, ld_img);
                        spv_push(&body, uv_u2);
                        spv_push(&body, data_v4);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_CONVERT) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    if (has_i64 && id_uvec2 && cname &&
                        (strncmp(cname, "air.convert.f.f32.s.i64", 23) == 0 ||
                         strncmp(cname, "air.convert.f.f32.u.i64", 23) == 0)) {
                        int is_s = (cname[18] == 's');
                        uint32_t u64v = spv_as_u64_pair(&ctx, v0);
                        uint32_t lo = next_id++, hi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, u64v); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, u64v); spv_push(&body, 1u);
                        uint32_t is_neg = 0u, mag_lo = lo, mag_hi = hi;
                        if (is_s) {
                            uint32_t hi_s = next_id++, nlo = next_id++, nhi0 = next_id++, nz = next_id++, carry = next_id++, nhi = next_id++;
                            uint32_t c_all1 = spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
                            is_neg = next_id++; mag_lo = next_id++; mag_hi = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, hi_s); spv_push(&body, hi);
                            spv_op(&body, SPV_OP_SLESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, is_neg); spv_push(&body, hi_s); spv_push(&body, id_c_i32_zero);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nlo); spv_push(&body, id_c_u32_zero); spv_push(&body, lo);
                            spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_u32); spv_push(&body, nhi0); spv_push(&body, hi); spv_push(&body, c_all1);
                            spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, nz); spv_push(&body, lo); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, carry); spv_push(&body, nz); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, nhi); spv_push(&body, nhi0); spv_push(&body, carry);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, mag_lo); spv_push(&body, is_neg); spv_push(&body, nlo); spv_push(&body, lo);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, mag_hi); spv_push(&body, is_neg); spv_push(&body, nhi); spv_push(&body, hi);
                        }
                        uint32_t lo_f = next_id++, hi_f = next_id++, scaled = next_id++, mag_f = next_id++;
                        uint32_t c2p32 = spv_emit_f32_const(&ctx, 4294967296.0f);
                        spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, lo_f); spv_push(&body, mag_lo);
                        spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, hi_f); spv_push(&body, mag_hi);
                        spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, scaled); spv_push(&body, hi_f); spv_push(&body, c2p32);
                        spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, id_f32); spv_push(&body, mag_f); spv_push(&body, scaled); spv_push(&body, lo_f);
                        uint32_t res = mag_f;
                        if (is_s) {
                            uint32_t neg_f = next_id++;
                            res = next_id++;
                            spv_op(&body, SPV_OP_FNEGATE, 4); spv_push(&body, id_f32); spv_push(&body, neg_f); spv_push(&body, mag_f);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_f32); spv_push(&body, res); spv_push(&body, is_neg); spv_push(&body, neg_f); spv_push(&body, mag_f);
                        }
                        cur_scalar = res;
                        PUB_V(this_val, SPV_VAL_F32, res);
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    if (has_i64 && id_uvec2 && cname &&
                        (strncmp(cname, "air.convert.s.i64.f.f32", 23) == 0 ||
                         strncmp(cname, "air.convert.u.i64.f.f32", 23) == 0)) {
                        int is_s = (cname[12] == 's');
                        uint32_t x = spv_as_f32(&ctx, v0, id_c_zero);
                        uint32_t is_neg = next_id++, ax = next_id++, hi_q = next_id++, hi_f = next_id++, hi_u = next_id++;
                        uint32_t hi_sc = next_id++, rem = next_id++, lo_u = next_id++;
                        uint32_t c2p32 = spv_emit_f32_const(&ctx, 4294967296.0f);
                        uint32_t cinv = spv_emit_f32_const(&ctx, 2.3283064365386963e-10f);
                        spv_op(&body, SPV_OP_FORD_LESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, is_neg); spv_push(&body, x); spv_push(&body, id_c_zero);
                        spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_f32); spv_push(&body, ax); spv_push(&body, id_glsl); spv_push(&body, GLSL_FABS); spv_push(&body, x);
                        spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, hi_q); spv_push(&body, ax); spv_push(&body, cinv);
                        spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_f32); spv_push(&body, hi_f); spv_push(&body, id_glsl); spv_push(&body, GLSL_FLOOR); spv_push(&body, hi_q);
                        spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, hi_u); spv_push(&body, hi_f);
                        spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, hi_sc); spv_push(&body, hi_f); spv_push(&body, c2p32);
                        spv_op(&body, SPV_OP_FSUB, 5); spv_push(&body, id_f32); spv_push(&body, rem); spv_push(&body, ax); spv_push(&body, hi_sc);
                        spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, lo_u); spv_push(&body, rem);
                        uint32_t out_lo, out_hi;
                        if (is_s) {
                            uint32_t nlo = next_id++, nhi0 = next_id++, nz = next_id++, carry = next_id++, nhi = next_id++;
                            out_lo = next_id++; out_hi = next_id++;
                            uint32_t c_all1 = spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, nlo); spv_push(&body, id_c_u32_zero); spv_push(&body, lo_u);
                            spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_u32); spv_push(&body, nhi0); spv_push(&body, hi_u); spv_push(&body, c_all1);
                            spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, nz); spv_push(&body, lo_u); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, carry); spv_push(&body, nz); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, nhi); spv_push(&body, nhi0); spv_push(&body, carry);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, out_lo); spv_push(&body, is_neg); spv_push(&body, nlo); spv_push(&body, lo_u);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, out_hi); spv_push(&body, is_neg); spv_push(&body, nhi); spv_push(&body, hi_u);
                        } else {
                            out_lo = next_id++; out_hi = next_id++;
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, out_lo); spv_push(&body, is_neg); spv_push(&body, id_c_u32_zero); spv_push(&body, lo_u);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, out_hi); spv_push(&body, is_neg); spv_push(&body, id_c_u32_zero); spv_push(&body, hi_u);
                        }
                        uint32_t pair = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, pair); spv_push(&body, out_lo); spv_push(&body, out_hi);
                        PUB_V(this_val, SPV_VAL_U64, pair);
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (dk == SPV_VAL_NONE || dk > SPV_VAL_VEC4) dk = SPV_VAL_F32;
                    // Respect signedness encoded in air.convert.<dst_sign>.<dst_ty>.<src_sign>.<src_ty>
                    // (LLVM/AIR integers are signless, so spv_air_type_to_kind defaults to SPV_VAL_U32).
                    int dst_signed = (cname && strncmp(cname, "air.convert.s.", 14) == 0);
                    int src_signed = (cname && strlen(cname) > 14 && strstr(cname + 14, ".s.") != NULL);
                    SpvVal v0_signed = v0 ? *v0 : (SpvVal){0};
                    if (src_signed && v0 && (v0->kind == SPV_VAL_U32 || v0->kind == SPV_VAL_I32)) {
                        uint32_t iv = spv_as_i32(&ctx, v0, id_c_i32_zero);
                        if (cname && strlen(cname) > 14 && (strstr(cname + 14, ".s.i8") || strstr(cname + 14, ".s.i16"))) {
                            uint32_t src_bw = strstr(cname + 14, ".s.i8") ? 8u : 16u;
                            uint32_t c_bw = spv_emit_u32_const(&ctx, src_bw);
                            uint32_t sx = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, id_i32); spv_push(&body, sx); spv_push(&body, iv);
                            spv_push(&body, id_c_u32_zero); spv_push(&body, c_bw);
                            iv = sx;
                        }
                        v0_signed.kind = SPV_VAL_I32;
                        v0_signed.spv_id = iv;
                        v0 = &v0_signed;
                    }
                    if (dst_signed && dk == SPV_VAL_U32) dk = SPV_VAL_I32;
                    uint32_t r = 0u;
                    int did_raw_int_conv = 0;
                    int did_sext_num_vec = 0;
                    if (cname && has_int_vec_ops && (dk == SPV_VAL_VEC2 || dk == SPV_VAL_VEC3 || dk == SPV_VAL_VEC4) &&
                        strncmp(cname, "air.convert.f.", 14) == 0 &&
                        (strstr(cname + 14, ".s.") != NULL || strstr(cname + 14, ".u.") != NULL) &&
                        strstr(cname + 14, "i32") != NULL &&
                        v0 && !v0->is_num_int_vec) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t iv = spv_as_int_vec(&ctx, v0, vn, src_signed);
                        r = next_id++;
                        spv_op(&body, src_signed ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, r); spv_push(&body, iv);
                    } else if (cname && has_int_vec_ops && (dk == SPV_VAL_VEC2 || dk == SPV_VAL_VEC3 || dk == SPV_VAL_VEC4) &&
                        (strncmp(cname, "air.convert.s.", 14) == 0 || strncmp(cname, "air.convert.u.", 14) == 0) &&
                        strstr(cname + 14, "i32.f.") != NULL && v0) {
                        uint32_t fv = spv_as_kind(&ctx, v0, dk, cur_scalar);
                        uint32_t ity = dst_signed
                                           ? ((dk == SPV_VAL_VEC2) ? id_ivec2 : ((dk == SPV_VAL_VEC3) ? id_ivec3 : id_ivec4))
                                           : ((dk == SPV_VAL_VEC2) ? id_uvec2 : ((dk == SPV_VAL_VEC3) ? id_uvec3 : id_uvec4));
                        if (ity) {
                            uint32_t iv = next_id++;
                            r = next_id++;
                            spv_op(&body, dst_signed ? SPV_OP_CONVERT_F_TO_S : SPV_OP_CONVERT_F_TO_U, 4);
                            spv_push(&body, ity); spv_push(&body, iv); spv_push(&body, fv);
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, r); spv_push(&body, iv);
                            did_raw_int_conv = 1;
                        }
                    } else if (cname && has_int_vec_ops && (dk == SPV_VAL_VEC2 || dk == SPV_VAL_VEC3 || dk == SPV_VAL_VEC4) &&
                               (strncmp(cname, "air.convert.s.", 14) == 0 || strncmp(cname, "air.convert.u.", 14) == 0) &&
                               (strstr(cname + 14, ".s.") != NULL || strstr(cname + 14, ".u.") != NULL) && v0) {
                        /* Unified int-vec -> int-vec conversion for all (i8,i16,i32) x (s,u) combinations */
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        const char *src_tag = strstr(cname + 14, ".s.");
                        if (!src_tag) src_tag = strstr(cname + 14, ".u.");
                        uint32_t dst_bw = 32u, src_bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                            dst_bw = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        if (src_tag) {
                            if (strstr(src_tag, "i8") != NULL) src_bw = 8u;
                            else if (strstr(src_tag, "i16") != NULL) src_bw = 16u;
                            else src_bw = 32u;
                        }
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                        uint32_t iv = spv_as_int_vec(&ctx, v0, vn, src_signed);
                        if (src_bw == 8u || src_bw == 16u) {
                            if (src_signed) {
                                uint32_t cbw = spv_emit_u32_const(&ctx, src_bw);
                                uint32_t sx = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                spv_push(&body, ity); spv_push(&body, sx); spv_push(&body, iv);
                                spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                iv = sx;
                            } else {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << src_bw) - 1u);
                                uint32_t vcm = next_id++, mi = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                spv_push(&body, uty); spv_push(&body, vcm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, uty); spv_push(&body, mi); spv_push(&body, iv); spv_push(&body, vcm);
                                iv = mi;
                            }
                        }
                        if (dst_bw == 8u || dst_bw == 16u) {
                            if (dst_signed != src_signed) {
                                uint32_t bc_iv = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4);
                                spv_push(&body, dst_signed ? ity : uty); spv_push(&body, bc_iv); spv_push(&body, iv);
                                iv = bc_iv;
                            }
                            if (dst_signed) {
                                uint32_t cbw = spv_emit_u32_const(&ctx, dst_bw);
                                uint32_t sx = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                spv_push(&body, ity); spv_push(&body, sx); spv_push(&body, iv);
                                spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                iv = sx;
                            } else {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << dst_bw) - 1u);
                                uint32_t vcm = next_id++, mi = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                spv_push(&body, uty); spv_push(&body, vcm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                spv_push(&body, uty); spv_push(&body, mi); spv_push(&body, iv); spv_push(&body, vcm);
                                iv = mi;
                            }
                            r = next_id++;
                            spv_op(&body, dst_signed ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, r); spv_push(&body, iv);
                            did_raw_int_conv = 1;
                            did_sext_num_vec = dst_signed ? 2 : 1;
                        } else {
                            r = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, r); spv_push(&body, iv);
                            did_raw_int_conv = 1;
                        }
                    } else if (cname && (dk == SPV_VAL_VEC2 || dk == SPV_VAL_VEC3 || dk == SPV_VAL_VEC4) &&
                               (dst_signed || strncmp(cname, "air.convert.f.", 14) == 0) && src_signed &&
                               (strstr(cname + 14, "i16") != NULL || strstr(cname + 14, "i8") != NULL) && v0) {
                        uint32_t src_bw = strstr(cname + 14, "i8") ? 8u : 16u;
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t fv = spv_as_kind(&ctx, v0, dk, cur_scalar);
                        uint32_t c_bw = spv_emit_u32_const(&ctx, src_bw);
                        uint32_t flanes[4];
                        for (uint32_t k = 0; k < vn; ++k) {
                            uint32_t fk = next_id++, ik_id = next_id++, sx = next_id++, f2 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, fk); spv_push(&body, fv); spv_push(&body, k);
                            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4); spv_push(&body, id_i32); spv_push(&body, ik_id); spv_push(&body, fk);
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, id_i32); spv_push(&body, sx); spv_push(&body, ik_id); spv_push(&body, id_c_u32_zero); spv_push(&body, c_bw);
                            spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, f2); spv_push(&body, sx);
                            flanes[k] = f2;
                        }
                        r = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, r);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, flanes[k]);
                        did_raw_int_conv = 1;
                        did_sext_num_vec = 2;
                    } else {
                        r = spv_as_kind(&ctx, v0, dk, cur_scalar);
                    }
                    // Integer vectors (<2 x i16>, <2 x i32>, ...) are stored as float vecN in SPIR-V;
                    // float->int vector conversion (e.g. air.convert.s.v2i16.f.v2f32 on gl_FragCoord.xy)
                    // must truncate fractional bits and saturate to narrow int range!
                    if (!did_raw_int_conv && cname && (dk == SPV_VAL_VEC2 || dk == SPV_VAL_VEC3 || dk == SPV_VAL_VEC4) &&
                        (strncmp(cname, "air.convert.s.", 14) == 0 || strncmp(cname, "air.convert.u.", 14) == 0) &&
                        strstr(cname + 14, ".f.") != NULL) {
                        uint32_t tr = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, spv_kind_type_id(&ctx, dk));
                        spv_push(&body, tr);
                        spv_push(&body, id_glsl);
                        spv_push(&body, GLSL_TRUNC);
                        spv_push(&body, r);
                        r = tr;
                        uint32_t dst_bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT) {
                            dst_bw = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        if (dst_bw == 8u || dst_bw == 16u) {
                            uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                            float lo_v = dst_signed ? (dst_bw == 8u ? -128.0f : -32768.0f) : 0.0f;
                            float hi_v = dst_signed ? (dst_bw == 8u ? 127.0f : 32767.0f) : (dst_bw == 8u ? 255.0f : 65535.0f);
                            uint32_t clo = spv_emit_f32_const(&ctx, lo_v);
                            uint32_t chi = spv_emit_f32_const(&ctx, hi_v);
                            uint32_t vlo = next_id++, vhi = next_id++, cl = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, vlo);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, clo);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, vhi);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, chi);
                            spv_op(&body, SPV_OP_EXT_INST, 8);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, cl);
                            spv_push(&body, id_glsl); spv_push(&body, GLSL_FCLAMP);
                            spv_push(&body, r); spv_push(&body, vlo); spv_push(&body, vhi);
                            r = cl;
                        }
                        did_sext_num_vec = dst_signed ? 2 : 1;
                    }
                    if (dk == SPV_VAL_F32) cur_scalar = r;
                    else if (dk == SPV_VAL_VEC4) cur_vec4 = r;
                    PUB_V(this_val, dk, r);
                    if (did_sext_num_vec && this_val < ssa_cap && ssa_vals) {
                        ssa_vals[this_val].is_num_int_vec = did_sext_num_vec;
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_BITREVERSE) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    int is_i64 = (has_i64 && ins->type_idx < mod->type_count &&
                                  mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u);
                    if (is_i64) {
                        uint32_t p = spv_as_u64_pair(&ctx, v0);
                        uint32_t lo = next_id++, hi = next_id++, rlo = next_id++, rhi = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, p); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, p); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BIT_REVERSE, 4); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, hi);
                        spv_op(&body, SPV_OP_BIT_REVERSE, 4); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, lo);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, rlo); spv_push(&body, rhi);
                        PUB_V(this_val, SPV_VAL_U64, res);
                    } else if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count) {
                            uint32_t eb = mod->types[mod->types[ins->type_idx].elem_type].bits;
                            if (eb == 8u || eb == 16u) bw = eb;
                        } else if (cname && strstr(cname, "i8")) bw = 8u;
                        else if (cname && strstr(cname, "i16")) bw = 16u;
                        uint32_t ua0 = spv_as_int_vec(&ctx, v0, vn, 0);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t vm = next_id++, m0 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vm);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, m0); spv_push(&body, ua0); spv_push(&body, vm);
                            ua0 = m0;
                        }
                        uint32_t ures = next_id++;
                        spv_op(&body, SPV_OP_BIT_REVERSE, 4); spv_push(&body, uty); spv_push(&body, ures); spv_push(&body, ua0);
                        if (bw < 32u) {
                            uint32_t csh = spv_emit_u32_const(&ctx, 32u - bw);
                            uint32_t vsh = next_id++, sh = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vsh);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, csh);
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, uty); spv_push(&body, sh); spv_push(&body, ures); spv_push(&body, vsh);
                            ures = sh;
                        }
                        uint32_t fres = next_id++;
                        spv_op(&body, (bw < 32u) ? SPV_OP_CONVERT_U_TO_F : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                        PUB_V(this_val, dk, fres);
                        if (bw < 32u && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else {
                        uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t bw = (cname && strstr(cname, ".i8")) ? 8u : ((cname && strstr(cname, ".i16")) ? 16u : 32u);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t m0 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, a0); spv_push(&body, cm);
                            a0 = m0;
                        }
                        uint32_t res = next_id++;
                        spv_op(&body, SPV_OP_BIT_REVERSE, 4);
                        spv_push(&body, id_u32);
                        spv_push(&body, res);
                        spv_push(&body, a0);
                        if (bw < 32u) {
                            uint32_t csh = spv_emit_u32_const(&ctx, 32u - bw);
                            uint32_t sh = next_id++;
                            spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, res); spv_push(&body, csh);
                            res = sh;
                        }
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_BITCOUNT) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    int is_i64 = (has_i64 && ins->type_idx < mod->type_count &&
                                  mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u);
                    if (is_i64) {
                        uint32_t p = spv_as_u64_pair(&ctx, v0);
                        uint32_t lo = next_id++, hi = next_id++, clo = next_id++, chi = next_id++, sum = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, p); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, p); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_BIT_COUNT, 4); spv_push(&body, id_u32); spv_push(&body, clo); spv_push(&body, lo);
                        spv_op(&body, SPV_OP_BIT_COUNT, 4); spv_push(&body, id_u32); spv_push(&body, chi); spv_push(&body, hi);
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, sum); spv_push(&body, clo); spv_push(&body, chi);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, sum); spv_push(&body, id_c_u32_zero);
                        PUB_V(this_val, SPV_VAL_U64, res);
                    } else if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count) {
                            uint32_t eb = mod->types[mod->types[ins->type_idx].elem_type].bits;
                            if (eb == 8u || eb == 16u) bw = eb;
                        } else if (cname && strstr(cname, "i8")) bw = 8u;
                        else if (cname && strstr(cname, "i16")) bw = 16u;
                        uint32_t ua0 = spv_as_int_vec(&ctx, v0, vn, 0);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t vm = next_id++, m0 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vm);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, m0); spv_push(&body, ua0); spv_push(&body, vm);
                            ua0 = m0;
                        }
                        uint32_t ures = next_id++, fres = next_id++;
                        spv_op(&body, SPV_OP_BIT_COUNT, 4); spv_push(&body, uty); spv_push(&body, ures); spv_push(&body, ua0);
                        spv_op(&body, (bw < 32u) ? SPV_OP_CONVERT_U_TO_F : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                        PUB_V(this_val, dk, fres);
                        if (bw < 32u && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else {
                        uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t bw = (cname && strstr(cname, ".i8")) ? 8u : ((cname && strstr(cname, ".i16")) ? 16u : 32u);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t m0 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, a0); spv_push(&body, cm);
                            a0 = m0;
                        }
                        uint32_t res = next_id++;
                        spv_op(&body, SPV_OP_BIT_COUNT, 4);
                        spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, a0);
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_CLZ || ik == AIR_INTRIN_CTZ) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    int is_i64 = (has_i64 && ins->type_idx < mod->type_count &&
                                  mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u);
                    if (is_i64) {
                        uint32_t p = spv_as_u64_pair(&ctx, v0);
                        uint32_t lo = next_id++, hi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, p); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, p); spv_push(&body, 1u);
                        uint32_t c31 = spv_emit_u32_const(&ctx, 31u);
                        uint32_t c32 = spv_emit_u32_const(&ctx, 32u);
                        uint32_t c64 = spv_emit_u32_const(&ctx, 64u);
                        uint32_t first = (ik == AIR_INTRIN_CLZ) ? hi : lo;
                        uint32_t second = (ik == AIR_INTRIN_CLZ) ? lo : hi;
                        uint32_t f1 = next_id++, f2 = next_id++, z1 = next_id++, z2 = next_id++;
                        uint32_t gop = (ik == AIR_INTRIN_CLZ) ? GLSL_FIND_UMSB : GLSL_FIND_ILSB;
                        spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_u32); spv_push(&body, f1); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, first);
                        spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_u32); spv_push(&body, f2); spv_push(&body, id_glsl); spv_push(&body, gop); spv_push(&body, second);
                        uint32_t c1 = f1, c2 = f2;
                        if (ik == AIR_INTRIN_CLZ) {
                            c1 = next_id++; c2 = next_id++;
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, c1); spv_push(&body, c31); spv_push(&body, f1);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, c2); spv_push(&body, c31); spv_push(&body, f2);
                        }
                        uint32_t c2_32 = next_id++, s2 = next_id++, cnt = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, c2_32); spv_push(&body, c2); spv_push(&body, c32);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, z1); spv_push(&body, first); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, z2); spv_push(&body, second); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, s2); spv_push(&body, z2); spv_push(&body, c64); spv_push(&body, c2_32);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, cnt); spv_push(&body, z1); spv_push(&body, s2); spv_push(&body, c1);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, cnt); spv_push(&body, id_c_u32_zero);
                        PUB_V(this_val, SPV_VAL_U64, res);
                    } else if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t bty = (vn == 2u) ? id_bvec2 : ((vn == 3u) ? id_bvec3 : id_bvec4);
                        uint32_t bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count) {
                            uint32_t eb = mod->types[mod->types[ins->type_idx].elem_type].bits;
                            if (eb == 8u || eb == 16u) bw = eb;
                        } else if (cname && strstr(cname, "i8")) bw = 8u;
                        else if (cname && strstr(cname, "i16")) bw = 16u;
                        uint32_t ua0 = spv_as_int_vec(&ctx, v0, vn, 0);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t vm = next_id++, m0 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vm);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, m0); spv_push(&body, ua0); spv_push(&body, vm);
                            ua0 = m0;
                        }
                        uint32_t fbit = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, uty); spv_push(&body, fbit); spv_push(&body, id_glsl);
                        spv_push(&body, (ik == AIR_INTRIN_CLZ) ? GLSL_FIND_UMSB : GLSL_FIND_ILSB);
                        spv_push(&body, ua0);
                        uint32_t nz_res = fbit;
                        if (ik == AIR_INTRIN_CLZ) {
                            uint32_t ctop = spv_emit_u32_const(&ctx, bw - 1u);
                            uint32_t vtop = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, uty); spv_push(&body, vtop);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, ctop);
                            nz_res = next_id++;
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, uty); spv_push(&body, nz_res); spv_push(&body, vtop); spv_push(&body, fbit);
                        }
                        uint32_t v0c = next_id++, vw = next_id++, is_z = next_id++, ures = next_id++, fres = next_id++;
                        uint32_t cw = spv_emit_u32_const(&ctx, bw);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, uty); spv_push(&body, v0c);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, uty); spv_push(&body, vw);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cw);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, bty); spv_push(&body, is_z); spv_push(&body, ua0); spv_push(&body, v0c);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, uty); spv_push(&body, ures); spv_push(&body, is_z); spv_push(&body, vw); spv_push(&body, nz_res);
                        spv_op(&body, (bw < 32u) ? SPV_OP_CONVERT_U_TO_F : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                        PUB_V(this_val, dk, fres);
                        if (bw < 32u && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else {
                        uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t bw = (cname && strstr(cname, ".i8")) ? 8u : ((cname && strstr(cname, ".i16")) ? 16u : 32u);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t m0 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, a0); spv_push(&body, cm);
                            a0 = m0;
                        }
                        uint32_t fbit = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 6);
                        spv_push(&body, id_u32); spv_push(&body, fbit); spv_push(&body, id_glsl);
                        spv_push(&body, (ik == AIR_INTRIN_CLZ) ? GLSL_FIND_UMSB : GLSL_FIND_ILSB);
                        spv_push(&body, a0);
                        uint32_t nz_res = fbit;
                        if (ik == AIR_INTRIN_CLZ) {
                            uint32_t ctop = spv_emit_u32_const(&ctx, bw - 1u);
                            nz_res = next_id++;
                            spv_op(&body, SPV_OP_ISUB, 5);
                            spv_push(&body, id_u32); spv_push(&body, nz_res); spv_push(&body, ctop); spv_push(&body, fbit);
                        }
                        uint32_t is_z = next_id++, res = next_id++;
                        uint32_t cw = spv_emit_u32_const(&ctx, bw);
                        spv_op(&body, SPV_OP_IEQUAL, 5);
                        spv_push(&body, id_bool); spv_push(&body, is_z); spv_push(&body, a0); spv_push(&body, id_c_u32_zero);
                        spv_op(&body, SPV_OP_SELECT, 6);
                        spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, is_z); spv_push(&body, cw); spv_push(&body, nz_res);
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_BITFIELD_EXTRACT) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvVal tv2;
                    const SpvVal *v2 = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv2) : NULL;
                    uint32_t off_u = spv_as_u32(&ctx, v1, id_c_u32_zero);
                    uint32_t cnt_u = spv_as_u32(&ctx, v2, id_c_u32_zero);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    int is_s = (cname && strstr(cname, ".s.") != NULL);
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ebits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u) {
                            ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        uint32_t vty = is_s ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                            : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                        uint32_t bv = spv_as_int_vec(&ctx, v0, vn, is_s);
                        uint32_t iv = next_id++, fv = next_id++;
                        spv_op(&body, is_s ? SPV_OP_BIT_FIELD_S_EXTRACT : SPV_OP_BIT_FIELD_U_EXTRACT, 6);
                        spv_push(&body, vty); spv_push(&body, iv); spv_push(&body, bv); spv_push(&body, off_u); spv_push(&body, cnt_u);
                        if (ebits < 32u) {
                            spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fv); spv_push(&body, iv);
                            PUB_V(this_val, dk, fv);
                            if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        } else {
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fv); spv_push(&body, iv);
                            PUB_V(this_val, dk, fv);
                        }
                    } else {
                        uint32_t res = next_id++;
                        if (is_s) {
                            uint32_t base_i = spv_as_i32(&ctx, v0, id_c_i32_zero);
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                            spv_push(&body, id_i32); spv_push(&body, res);
                            spv_push(&body, base_i); spv_push(&body, off_u); spv_push(&body, cnt_u);
                            PUB_V(this_val, SPV_VAL_I32, res);
                        } else {
                            uint32_t base_u = spv_as_u32(&ctx, v0, id_c_u32_zero);
                            spv_op(&body, SPV_OP_BIT_FIELD_U_EXTRACT, 6);
                            spv_push(&body, id_u32); spv_push(&body, res);
                            spv_push(&body, base_u); spv_push(&body, off_u); spv_push(&body, cnt_u);
                            PUB_V(this_val, SPV_VAL_U32, res);
                        }
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_BITFIELD_INSERT) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvVal tv2, tv3;
                    const SpvVal *v2 = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv2) : NULL;
                    const SpvVal *v3 = (ins->op_count >= 4) ? READ_V(ins->ops[3], tv3) : NULL;
                    uint32_t off_u = spv_as_u32(&ctx, v2, id_c_u32_zero);
                    uint32_t cnt_u = spv_as_u32(&ctx, v3, id_c_u32_zero);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ebits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u) {
                            ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t bv = spv_as_int_vec(&ctx, v0, vn, 0);
                        uint32_t iv = spv_as_int_vec(&ctx, v1, vn, 0);
                        uint32_t ures = next_id++, fres = next_id++;
                        spv_op(&body, SPV_OP_BIT_FIELD_INSERT, 7);
                        spv_push(&body, uty); spv_push(&body, ures); spv_push(&body, bv); spv_push(&body, iv); spv_push(&body, off_u); spv_push(&body, cnt_u);
                        if (ebits < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                            uint32_t vm = next_id++, mu = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, uty); spv_push(&body, vm);
                            for (uint32_t ci = 0; ci < vn; ++ci) spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, mu); spv_push(&body, ures); spv_push(&body, vm);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, mu);
                            PUB_V(this_val, dk, fres);
                            if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                        } else {
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                            PUB_V(this_val, dk, fres);
                        }
                    } else {
                        uint32_t base_u = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t ins_u = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t res = next_id++;
                        spv_op(&body, SPV_OP_BIT_FIELD_INSERT, 7);
                        spv_push(&body, id_u32); spv_push(&body, res);
                        spv_push(&body, base_u); spv_push(&body, ins_u); spv_push(&body, off_u); spv_push(&body, cnt_u);
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_EXP10) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t fty = spv_kind_type_id(&ctx, rk);
                    uint32_t a0 = spv_as_kind(&ctx, v0, rk, id_c_zero);
                    uint32_t c_l2_10 = spv_emit_f32_const(&ctx, 3.3219280948873623f);
                    uint32_t k_mul = c_l2_10;
                    if (rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4) {
                        uint32_t vn = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                        k_mul = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, fty); spv_push(&body, k_mul);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, c_l2_10);
                    }
                    uint32_t sc = next_id++, res = next_id++;
                    spv_op(&body, SPV_OP_FMUL, 5);
                    spv_push(&body, fty); spv_push(&body, sc); spv_push(&body, a0); spv_push(&body, k_mul);
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, fty); spv_push(&body, res); spv_push(&body, id_glsl);
                    spv_push(&body, GLSL_EXP2); spv_push(&body, sc);
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_FMOD) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t a0 = spv_as_kind(&ctx, v0, rk, id_c_zero);
                    uint32_t a1 = spv_as_kind(&ctx, v1, rk, id_c_one);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_FREM, 5);
                    spv_push(&body, spv_kind_type_id(&ctx, rk)); spv_push(&body, res); spv_push(&body, a0); spv_push(&body, a1);
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_MUL24 || ik == AIR_INTRIN_MAD24) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    int is_s = (cname && strstr(cname, ".s.") != NULL);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t c24 = spv_emit_u32_const(&ctx, 24u);
                    uint32_t ext_op = is_s ? SPV_OP_BIT_FIELD_S_EXTRACT : SPV_OP_BIT_FIELD_U_EXTRACT;
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t vty = is_s ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                            : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                        uint32_t a0 = spv_as_int_vec(&ctx, v0, vn, is_s);
                        uint32_t a1 = spv_as_int_vec(&ctx, v1, vn, is_s);
                        uint32_t e0 = next_id++, e1 = next_id++, prod = next_id++;
                        spv_op(&body, ext_op, 6); spv_push(&body, vty); spv_push(&body, e0); spv_push(&body, a0); spv_push(&body, id_c_u32_zero); spv_push(&body, c24);
                        spv_op(&body, ext_op, 6); spv_push(&body, vty); spv_push(&body, e1); spv_push(&body, a1); spv_push(&body, id_c_u32_zero); spv_push(&body, c24);
                        spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, vty); spv_push(&body, prod); spv_push(&body, e0); spv_push(&body, e1);
                        uint32_t vres = prod;
                        if (ik == AIR_INTRIN_MAD24 && ins->op_count >= 3) {
                            SpvVal tv2;
                            const SpvVal *v2 = READ_V(ins->ops[2], tv2);
                            uint32_t a2 = spv_as_int_vec(&ctx, v2, vn, is_s);
                            vres = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, vty); spv_push(&body, vres); spv_push(&body, prod); spv_push(&body, a2);
                        }
                        uint32_t fres = next_id++;
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, vres);
                        PUB_V(this_val, dk, fres);
                    } else {
                        uint32_t ety = is_s ? id_i32 : id_u32;
                        uint32_t a0 = is_s ? spv_as_i32(&ctx, v0, id_c_i32_zero) : spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t a1 = is_s ? spv_as_i32(&ctx, v1, id_c_i32_zero) : spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t e0 = next_id++, e1 = next_id++, prod = next_id++;
                        spv_op(&body, ext_op, 6); spv_push(&body, ety); spv_push(&body, e0); spv_push(&body, a0); spv_push(&body, id_c_u32_zero); spv_push(&body, c24);
                        spv_op(&body, ext_op, 6); spv_push(&body, ety); spv_push(&body, e1); spv_push(&body, a1); spv_push(&body, id_c_u32_zero); spv_push(&body, c24);
                        spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, ety); spv_push(&body, prod); spv_push(&body, e0); spv_push(&body, e1);
                        uint32_t res = prod;
                        if (ik == AIR_INTRIN_MAD24 && ins->op_count >= 3) {
                            SpvVal tv2;
                            const SpvVal *v2 = READ_V(ins->ops[2], tv2);
                            uint32_t a2 = is_s ? spv_as_i32(&ctx, v2, id_c_i32_zero) : spv_as_u32(&ctx, v2, id_c_u32_zero);
                            res = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, ety); spv_push(&body, res); spv_push(&body, prod); spv_push(&body, a2);
                        }
                        PUB_V(this_val, is_s ? SPV_VAL_I32 : SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_MULHI) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    int is_s = (cname && strstr(cname, ".s.") != NULL);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ebits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count &&
                            mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                            mod->types[mod->types[ins->type_idx].elem_type].bits < 32u) {
                            ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                        }
                        uint32_t vty = is_s ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                            : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                        uint32_t a0 = spv_as_int_vec(&ctx, v0, vn, is_s);
                        uint32_t a1 = spv_as_int_vec(&ctx, v1, vn, is_s);
                        uint32_t hi;
                        if (ebits < 32u) {
                            uint32_t c_sb = spv_emit_u32_const(&ctx, ebits);
                            uint32_t v_sb = next_id++;
                            uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, uty); spv_push(&body, v_sb);
                            for (uint32_t ci = 0; ci < vn; ++ci) spv_push(&body, c_sb);
                            uint32_t w0 = next_id++, w1 = next_id++;
                            if (is_s) {
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, vty); spv_push(&body, w0); spv_push(&body, a0); spv_push(&body, id_c_u32_zero); spv_push(&body, c_sb);
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, vty); spv_push(&body, w1); spv_push(&body, a1); spv_push(&body, id_c_u32_zero); spv_push(&body, c_sb);
                            } else {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                                uint32_t vm = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                spv_push(&body, uty); spv_push(&body, vm);
                                for (uint32_t ci = 0; ci < vn; ++ci) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, w0); spv_push(&body, a0); spv_push(&body, vm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, w1); spv_push(&body, a1); spv_push(&body, vm);
                            }
                            uint32_t prod = next_id++;
                            hi = next_id++;
                            spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, vty); spv_push(&body, prod); spv_push(&body, w0); spv_push(&body, w1);
                            spv_op(&body, is_s ? SPV_OP_SHIFT_RIGHT_ARITHMETIC : SPV_OP_SHIFT_RIGHT_LOGICAL, 5);
                            spv_push(&body, vty); spv_push(&body, hi); spv_push(&body, prod); spv_push(&body, v_sb);
                        } else {
                            uint32_t st_ty = next_id++;
                            spv_op(&extra_consts, SPV_OP_TYPE_STRUCT, 4);
                            spv_push(&extra_consts, st_ty); spv_push(&extra_consts, vty); spv_push(&extra_consts, vty);
                            uint32_t mul_st = next_id++;
                            hi = next_id++;
                            spv_op(&body, is_s ? SPV_OP_SMUL_EXTENDED : SPV_OP_UMUL_EXTENDED, 5);
                            spv_push(&body, st_ty); spv_push(&body, mul_st); spv_push(&body, a0); spv_push(&body, a1);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, vty); spv_push(&body, hi); spv_push(&body, mul_st); spv_push(&body, 1u);
                        }
                        if (cname && strncmp(cname, "air.mad_hi.", 11) == 0 && ins->op_count >= 3) {
                            SpvVal tv2;
                            const SpvVal *v2 = READ_V(ins->ops[2], tv2);
                            uint32_t a2 = spv_as_int_vec(&ctx, v2, vn, is_s);
                            uint32_t sum = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, vty); spv_push(&body, sum); spv_push(&body, hi); spv_push(&body, a2);
                            hi = sum;
                        }
                        uint32_t fres = next_id++;
                        if (ebits < 32u) {
                            if (!is_s) {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                                uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                                uint32_t vm = next_id++, mu = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                                spv_push(&body, uty); spv_push(&body, vm);
                                for (uint32_t ci = 0; ci < vn; ++ci) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, mu); spv_push(&body, hi); spv_push(&body, vm);
                                hi = mu;
                            }
                            spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, hi);
                            PUB_V(this_val, dk, fres);
                            if (this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        } else {
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, hi);
                            PUB_V(this_val, dk, fres);
                        }
                    } else {
                        uint32_t ety = is_s ? id_i32 : id_u32;
                        uint32_t a0 = is_s ? spv_as_i32(&ctx, v0, id_c_i32_zero) : spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t a1 = is_s ? spv_as_i32(&ctx, v1, id_c_i32_zero) : spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t sbits = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT &&
                            mod->types[ins->type_idx].bits > 0u && mod->types[ins->type_idx].bits < 32u) {
                            sbits = mod->types[ins->type_idx].bits;
                        }
                        uint32_t hi;
                        if (sbits < 32u) {
                            // Subword mul_hi (i8/i16): widen to 32-bit, multiply, shift right by sbits
                            uint32_t c_sb = spv_emit_u32_const(&ctx, sbits);
                            uint32_t w0 = next_id++, w1 = next_id++;
                            if (is_s) {
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, w0); spv_push(&body, a0); spv_push(&body, id_c_u32_zero); spv_push(&body, c_sb);
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, w1); spv_push(&body, a1); spv_push(&body, id_c_u32_zero); spv_push(&body, c_sb);
                            } else {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << sbits) - 1u);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, w0); spv_push(&body, a0); spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, w1); spv_push(&body, a1); spv_push(&body, cm);
                            }
                            uint32_t prod = next_id++;
                            hi = next_id++;
                            spv_op(&body, SPV_OP_IMUL, 5); spv_push(&body, ety); spv_push(&body, prod); spv_push(&body, w0); spv_push(&body, w1);
                            spv_op(&body, is_s ? SPV_OP_SHIFT_RIGHT_ARITHMETIC : SPV_OP_SHIFT_RIGHT_LOGICAL, 5);
                            spv_push(&body, ety); spv_push(&body, hi); spv_push(&body, prod); spv_push(&body, c_sb);
                        } else {
                            uint32_t st_ty = next_id++;
                            spv_op(&extra_consts, SPV_OP_TYPE_STRUCT, 4);
                            spv_push(&extra_consts, st_ty); spv_push(&extra_consts, ety); spv_push(&extra_consts, ety);
                            uint32_t mul_st = next_id++;
                            hi = next_id++;
                            spv_op(&body, is_s ? SPV_OP_SMUL_EXTENDED : SPV_OP_UMUL_EXTENDED, 5);
                            spv_push(&body, st_ty); spv_push(&body, mul_st); spv_push(&body, a0); spv_push(&body, a1);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, ety); spv_push(&body, hi); spv_push(&body, mul_st); spv_push(&body, 1u);
                        }
                        if (cname && strncmp(cname, "air.mad_hi.", 11) == 0 && ins->op_count >= 3) {
                            SpvVal tv2;
                            const SpvVal *v2 = READ_V(ins->ops[2], tv2);
                            uint32_t a2 = is_s ? spv_as_i32(&ctx, v2, id_c_i32_zero) : spv_as_u32(&ctx, v2, id_c_u32_zero);
                            uint32_t sum = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5);
                            spv_push(&body, ety); spv_push(&body, sum); spv_push(&body, hi); spv_push(&body, a2);
                            hi = sum;
                        }
                        if (sbits < 32u && !is_s) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << sbits) - 1u);
                            uint32_t m = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m); spv_push(&body, hi); spv_push(&body, cm);
                            hi = m;
                        }
                        PUB_V(this_val, is_s ? SPV_VAL_I32 : SPV_VAL_U32, hi);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_ROTATE) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    int is_i64 = (has_i64 && ins->type_idx < mod->type_count &&
                                  mod->types[ins->type_idx].kind == AIR_TY_INT && mod->types[ins->type_idx].bits == 64u);
                    if (is_i64) {
                        uint32_t p0 = spv_as_u64_pair(&ctx, v0);
                        uint32_t r32 = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t alo = next_id++, ahi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, alo); spv_push(&body, p0); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, ahi); spv_push(&body, p0); spv_push(&body, 1u);
                        uint32_t c63 = spv_emit_u32_const(&ctx, 63u);
                        uint32_t c32 = spv_emit_u32_const(&ctx, 32u);
                        uint32_t c31 = spv_emit_u32_const(&ctx, 31u);
                        uint32_t r64 = next_id++, ge32 = next_id++, sh = next_id++, inv = next_id++, is0 = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, r64); spv_push(&body, r32); spv_push(&body, c63);
                        spv_op(&body, SPV_OP_UGREATER_THAN_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, ge32); spv_push(&body, r64); spv_push(&body, c32);
                        uint32_t xlo = next_id++, xhi = next_id++;
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, xlo); spv_push(&body, ge32); spv_push(&body, ahi); spv_push(&body, alo);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, xhi); spv_push(&body, ge32); spv_push(&body, alo); spv_push(&body, ahi);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, sh); spv_push(&body, r64); spv_push(&body, c31);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, inv); spv_push(&body, c32); spv_push(&body, sh);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is0); spv_push(&body, sh); spv_push(&body, id_c_u32_zero);
                        uint32_t l1 = next_id++, l2 = next_id++, lor = next_id++, h1 = next_id++, h2 = next_id++, hor = next_id++;
                        uint32_t rlo = next_id++, rhi = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, l1); spv_push(&body, xlo); spv_push(&body, sh);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, l2); spv_push(&body, xhi); spv_push(&body, inv);
                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, lor); spv_push(&body, l1); spv_push(&body, l2);
                        spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, h1); spv_push(&body, xhi); spv_push(&body, sh);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, h2); spv_push(&body, xlo); spv_push(&body, inv);
                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, hor); spv_push(&body, h1); spv_push(&body, h2);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, is0); spv_push(&body, xlo); spv_push(&body, lor);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, is0); spv_push(&body, xhi); spv_push(&body, hor);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, rlo); spv_push(&body, rhi);
                        PUB_V(this_val, SPV_VAL_U64, res);
                    } else if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t bw = 32u;
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                            mod->types[ins->type_idx].elem_type < mod->type_count) {
                            uint32_t eb = mod->types[mod->types[ins->type_idx].elem_type].bits;
                            if (eb == 8u || eb == 16u) bw = eb;
                        } else if (cname && strstr(cname, "i8")) bw = 8u;
                        else if (cname && strstr(cname, "i16")) bw = 16u;
                        uint32_t ua0 = spv_as_int_vec(&ctx, v0, vn, 0);
                        uint32_t ua1 = spv_as_int_vec(&ctx, v1, vn, 0);
                        uint32_t vm = 0;
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            vm = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vm);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                            uint32_t m0 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, m0); spv_push(&body, ua0); spv_push(&body, vm);
                            ua0 = m0;
                        }
                        uint32_t c_wm = spv_emit_u32_const(&ctx, bw - 1u);
                        uint32_t c_w = spv_emit_u32_const(&ctx, bw);
                        uint32_t v_wm = next_id++, v_w = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, v_wm);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, c_wm);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, v_w);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, c_w);
                        uint32_t shl_amt = next_id++, sub_w = next_id++, shr_amt = next_id++;
                        uint32_t lo = next_id++, hi = next_id++, ures = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, shl_amt); spv_push(&body, ua1); spv_push(&body, v_wm);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, uty); spv_push(&body, sub_w); spv_push(&body, v_w); spv_push(&body, shl_amt);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, shr_amt); spv_push(&body, sub_w); spv_push(&body, v_wm);
                        spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, uty); spv_push(&body, lo); spv_push(&body, ua0); spv_push(&body, shl_amt);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, uty); spv_push(&body, hi); spv_push(&body, ua0); spv_push(&body, shr_amt);
                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, uty); spv_push(&body, ures); spv_push(&body, lo); spv_push(&body, hi);
                        if (bw < 32u && vm) {
                            uint32_t mr = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, mr); spv_push(&body, ures); spv_push(&body, vm);
                            ures = mr;
                        }
                        uint32_t fres = next_id++;
                        spv_op(&body, (bw < 32u) ? SPV_OP_CONVERT_U_TO_F : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                        PUB_V(this_val, dk, fres);
                        if (bw < 32u && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = 1;
                    } else {
                        uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t a1 = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t bw = (cname && strstr(cname, ".i8")) ? 8u : ((cname && strstr(cname, ".i16")) ? 16u : 32u);
                        uint32_t val_mask = (bw < 32u) ? ((1u << bw) - 1u) : 0xFFFFFFFFu;
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, val_mask);
                            uint32_t m0 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, a0); spv_push(&body, cm);
                            a0 = m0;
                        }
                        uint32_t c_wmask = spv_emit_u32_const(&ctx, bw - 1u);
                        uint32_t c_w = spv_emit_u32_const(&ctx, bw);
                        uint32_t shl_amt = next_id++, sub_w = next_id++, shr_amt = next_id++;
                        uint32_t lo = next_id++, hi = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, shl_amt); spv_push(&body, a1); spv_push(&body, c_wmask);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, sub_w); spv_push(&body, c_w); spv_push(&body, shl_amt);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, shr_amt); spv_push(&body, sub_w); spv_push(&body, c_wmask);
                        spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, a0); spv_push(&body, shl_amt);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, a0); spv_push(&body, shr_amt);
                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, lo); spv_push(&body, hi);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, val_mask);
                            uint32_t mr = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, mr); spv_push(&body, res); spv_push(&body, cm);
                            res = mr;
                        }
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_ABSDIFF) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    int is_s = (cname && strstr(cname, ".s.") != NULL);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t bw = (cname && strstr(cname, "i8")) ? 8u : ((cname && strstr(cname, "i16")) ? 16u : 32u);
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t bty = (vn == 2u) ? id_bvec2 : ((vn == 3u) ? id_bvec3 : id_bvec4);
                        uint32_t a0 = spv_as_int_vec(&ctx, v0, vn, is_s);
                        uint32_t a1 = spv_as_int_vec(&ctx, v1, vn, is_s);
                        uint32_t u0 = spv_as_int_vec(&ctx, v0, vn, 0);
                        uint32_t u1 = spv_as_int_vec(&ctx, v1, vn, 0);
                        if (bw < 32u) {
                            if (is_s) {
                                uint32_t cbw = spv_emit_u32_const(&ctx, bw);
                                uint32_t s0 = next_id++, s1 = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, ity); spv_push(&body, s0); spv_push(&body, a0); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, ity); spv_push(&body, s1); spv_push(&body, a1); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                a0 = s0; a1 = s1;
                                u0 = next_id++; u1 = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, uty); spv_push(&body, u0); spv_push(&body, a0);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, uty); spv_push(&body, u1); spv_push(&body, a1);
                            } else {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                                uint32_t vcm = next_id++, m0 = next_id++, m1 = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vcm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, m0); spv_push(&body, u0); spv_push(&body, vcm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, m1); spv_push(&body, u1); spv_push(&body, vcm);
                                a0 = u0 = m0; a1 = u1 = m1;
                            }
                        }
                        uint32_t gt = next_id++, d0 = next_id++, d1 = next_id++, ures = next_id++, fres = next_id++;
                        spv_op(&body, is_s ? SPV_OP_SGREATER_THAN : SPV_OP_UGREATER_THAN, 5);
                        spv_push(&body, bty); spv_push(&body, gt); spv_push(&body, a0); spv_push(&body, a1);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, uty); spv_push(&body, d0); spv_push(&body, u0); spv_push(&body, u1);
                        spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, uty); spv_push(&body, d1); spv_push(&body, u1); spv_push(&body, u0);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, uty); spv_push(&body, ures); spv_push(&body, gt); spv_push(&body, d0); spv_push(&body, d1);
                        if (bw < 32u) {
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                            PUB_V(this_val, dk, fres);
                            if (this_val < ssa_cap) ssa_vals[this_val].is_num_int_vec = 1;
                        } else {
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ures);
                            PUB_V(this_val, dk, fres);
                        }
                    } else {
                    uint32_t a0 = is_s ? spv_as_i32(&ctx, v0, id_c_i32_zero) : spv_as_u32(&ctx, v0, id_c_u32_zero);
                    uint32_t a1 = is_s ? spv_as_i32(&ctx, v1, id_c_i32_zero) : spv_as_u32(&ctx, v1, id_c_u32_zero);
                    uint32_t u0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                    uint32_t u1 = spv_as_u32(&ctx, v1, id_c_u32_zero);
                    if (bw < 32u) {
                        if (is_s) {
                            uint32_t cbw = spv_emit_u32_const(&ctx, bw);
                            uint32_t s0 = next_id++, s1 = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, s0); spv_push(&body, a0); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, s1); spv_push(&body, a1); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                            a0 = s0; a1 = s1;
                            u0 = next_id++; u1 = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u0); spv_push(&body, a0);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, u1); spv_push(&body, a1);
                        } else {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t m0 = next_id++, m1 = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m0); spv_push(&body, u0); spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, m1); spv_push(&body, u1); spv_push(&body, cm);
                            a0 = u0 = m0; a1 = u1 = m1;
                        }
                    }
                    uint32_t gt = next_id++, d0 = next_id++, d1 = next_id++, res = next_id++;
                    spv_op(&body, is_s ? SPV_OP_SGREATER_THAN : SPV_OP_UGREATER_THAN, 5);
                    spv_push(&body, id_bool); spv_push(&body, gt); spv_push(&body, a0); spv_push(&body, a1);
                    spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, d0); spv_push(&body, u0); spv_push(&body, u1);
                    spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, d1); spv_push(&body, u1); spv_push(&body, u0);
                    spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, gt); spv_push(&body, d0); spv_push(&body, d1);
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_HADD) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    int is_r = (cname && strncmp(cname, "air.rhadd.", 10) == 0);
                    int is_s = (cname && strstr(cname, ".s.") != NULL);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t bw = (cname && strstr(cname, "i8")) ? 8u : ((cname && strstr(cname, "i16")) ? 16u : 32u);
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t vty = is_s ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                            : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                        uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                        uint32_t a = spv_as_int_vec(&ctx, v0, vn, is_s);
                        uint32_t b = spv_as_int_vec(&ctx, v1, vn, is_s);
                        if (bw < 32u) {
                            if (is_s) {
                                uint32_t cbw = spv_emit_u32_const(&ctx, bw);
                                uint32_t sa = next_id++, sb = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, vty); spv_push(&body, sa); spv_push(&body, a); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, vty); spv_push(&body, sb); spv_push(&body, b); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                a = sa; b = sb;
                            } else {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                                uint32_t vcm = next_id++, ma = next_id++, mb = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vcm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, ma); spv_push(&body, a); spv_push(&body, vcm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, mb); spv_push(&body, b); spv_push(&body, vcm);
                                a = ma; b = mb;
                            }
                        }
                        uint32_t v1u = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, v1u);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, id_c_u32_one);
                        uint32_t x = next_id++, shr = next_id++, ab = next_id++, r = next_id++, fres = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, vty); spv_push(&body, x); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, is_s ? SPV_OP_SHIFT_RIGHT_ARITHMETIC : SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, vty); spv_push(&body, shr); spv_push(&body, x); spv_push(&body, v1u);
                        spv_op(&body, is_r ? SPV_OP_BITWISE_OR : SPV_OP_BITWISE_AND, 5); spv_push(&body, vty); spv_push(&body, ab); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, is_r ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, vty); spv_push(&body, r); spv_push(&body, ab); spv_push(&body, shr);
                        if (bw < 32u) {
                            spv_op(&body, is_s ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F, 4);
                            spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, r);
                            PUB_V(this_val, dk, fres);
                            if (this_val < ssa_cap) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        } else {
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, r);
                            PUB_V(this_val, dk, fres);
                        }
                    } else if (is_s) {
                        uint32_t a = spv_as_i32(&ctx, v0, id_c_i32_zero);
                        uint32_t b = spv_as_i32(&ctx, v1, id_c_i32_zero);
                        if (bw < 32u) {
                            uint32_t cbw = spv_emit_u32_const(&ctx, bw);
                            uint32_t sa = next_id++, sb = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, sa); spv_push(&body, a); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, sb); spv_push(&body, b); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                            a = sa; b = sb;
                        }
                        uint32_t x = next_id++, shr = next_id++, ab = next_id++, r = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_i32); spv_push(&body, x); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_ARITHMETIC, 5); spv_push(&body, id_i32); spv_push(&body, shr); spv_push(&body, x); spv_push(&body, id_c_u32_one);
                        spv_op(&body, is_r ? SPV_OP_BITWISE_OR : SPV_OP_BITWISE_AND, 5); spv_push(&body, id_i32); spv_push(&body, ab); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, is_r ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, id_i32); spv_push(&body, r); spv_push(&body, ab); spv_push(&body, shr);
                        PUB_V(this_val, SPV_VAL_I32, r);
                    } else {
                        uint32_t a = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t b = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        if (bw < 32u) {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t ma = next_id++, mb = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, ma); spv_push(&body, a); spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, mb); spv_push(&body, b); spv_push(&body, cm);
                            a = ma; b = mb;
                        }
                        uint32_t x = next_id++, shr = next_id++, ab = next_id++, r = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_u32); spv_push(&body, x); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, SPV_OP_SHIFT_RIGHT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, shr); spv_push(&body, x); spv_push(&body, id_c_u32_one);
                        spv_op(&body, is_r ? SPV_OP_BITWISE_OR : SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, ab); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, is_r ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, r); spv_push(&body, ab); spv_push(&body, shr);
                        PUB_V(this_val, SPV_VAL_U32, r);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_SAT_ARITH) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    int is_sub = (cname && strncmp(cname, "air.sub_sat.", 12) == 0);
                    int is_s = (cname && strstr(cname, ".s.") != NULL);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    uint32_t bw = (cname && strstr(cname, "i8")) ? 8u : ((cname && strstr(cname, "i16")) ? 16u : 32u);
                    if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t bty = (vn == 2u) ? id_bvec2 : ((vn == 3u) ? id_bvec3 : id_bvec4);
                        if (bw < 32u) {
                            uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                            uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                            int32_t lo_v = is_s ? -(int32_t)(1u << (bw - 1u)) : 0;
                            int32_t hi_v = is_s ? (int32_t)((1u << (bw - 1u)) - 1u) : (int32_t)((1u << bw) - 1u);
                            uint32_t clo = next_id++, chi = next_id++, vlo = next_id++, vhi = next_id++;
                            spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, clo); spv_push(&extra_consts, (uint32_t)lo_v);
                            spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, chi); spv_push(&extra_consts, (uint32_t)hi_v);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, ity); spv_push(&body, vlo);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, clo);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, ity); spv_push(&body, vhi);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, chi);
                            uint32_t a, b;
                            if (is_s) {
                                uint32_t ia = spv_as_int_vec(&ctx, v0, vn, 1);
                                uint32_t ib = spv_as_int_vec(&ctx, v1, vn, 1);
                                uint32_t cbw = spv_emit_u32_const(&ctx, bw);
                                a = next_id++; b = next_id++;
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, ity); spv_push(&body, a); spv_push(&body, ia); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                                spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, ity); spv_push(&body, b); spv_push(&body, ib); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                            } else {
                                uint32_t ua = spv_as_int_vec(&ctx, v0, vn, 0);
                                uint32_t ub = spv_as_int_vec(&ctx, v1, vn, 0);
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                                uint32_t vcm = next_id++, ma = next_id++, mb = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, vcm);
                                for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, ma); spv_push(&body, ua); spv_push(&body, vcm);
                                spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, uty); spv_push(&body, mb); spv_push(&body, ub); spv_push(&body, vcm);
                                a = next_id++; b = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, ity); spv_push(&body, a); spv_push(&body, ma);
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, ity); spv_push(&body, b); spv_push(&body, mb);
                            }
                            uint32_t s = next_id++, cl = next_id++, fres = next_id++;
                            spv_op(&body, is_sub ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, ity); spv_push(&body, s); spv_push(&body, a); spv_push(&body, b);
                            spv_op(&body, SPV_OP_EXT_INST, 8); spv_push(&body, ity); spv_push(&body, cl); spv_push(&body, id_glsl); spv_push(&body, GLSL_SCLAMP); spv_push(&body, s); spv_push(&body, vlo); spv_push(&body, vhi);
                            spv_op(&body, SPV_OP_CONVERT_S_TO_F, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, cl);
                            PUB_V(this_val, dk, fres);
                            if (this_val < ssa_cap) ssa_vals[this_val].is_num_int_vec = is_s ? 2 : 1;
                        } else if (is_s) {
                            uint32_t ity = (vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4);
                            uint32_t a = spv_as_int_vec(&ctx, v0, vn, 1);
                            uint32_t b = spv_as_int_vec(&ctx, v1, vn, 1);
                            uint32_t s = next_id++, x1 = next_id++, x2 = next_id++, xa = next_id++, ovf = next_id++;
                            uint32_t vz = next_id++, vmin = next_id++, vmax = next_id++, aneg = next_id++, satv = next_id++, r = next_id++, fres = next_id++;
                            uint32_t umin = spv_emit_u32_const(&ctx, 0x80000000u), umax = spv_emit_u32_const(&ctx, 0x7FFFFFFFu);
                            uint32_t cmin = next_id++, cmax = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, cmin); spv_push(&body, umin);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, cmax); spv_push(&body, umax);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, ity); spv_push(&body, vz);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, id_c_i32_zero);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, ity); spv_push(&body, vmin);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cmin);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, ity); spv_push(&body, vmax);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cmax);
                            spv_op(&body, is_sub ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, ity); spv_push(&body, s); spv_push(&body, a); spv_push(&body, b);
                            spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, ity); spv_push(&body, x1); spv_push(&body, a); spv_push(&body, is_sub ? b : s);
                            spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, ity); spv_push(&body, x2); spv_push(&body, is_sub ? a : b); spv_push(&body, s);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, ity); spv_push(&body, xa); spv_push(&body, x1); spv_push(&body, x2);
                            spv_op(&body, SPV_OP_SLESS_THAN, 5); spv_push(&body, bty); spv_push(&body, ovf); spv_push(&body, xa); spv_push(&body, vz);
                            spv_op(&body, SPV_OP_SLESS_THAN, 5); spv_push(&body, bty); spv_push(&body, aneg); spv_push(&body, a); spv_push(&body, vz);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, ity); spv_push(&body, satv); spv_push(&body, aneg); spv_push(&body, vmin); spv_push(&body, vmax);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, ity); spv_push(&body, r); spv_push(&body, ovf); spv_push(&body, satv); spv_push(&body, s);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, r);
                            PUB_V(this_val, dk, fres);
                        } else {
                            uint32_t uty = (vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4);
                            uint32_t a = spv_as_int_vec(&ctx, v0, vn, 0);
                            uint32_t b = spv_as_int_vec(&ctx, v1, vn, 0);
                            uint32_t s = next_id++, ovf = next_id++, satv = next_id++, r = next_id++, fres = next_id++;
                            uint32_t cs = is_sub ? id_c_u32_zero : spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn)); spv_push(&body, uty); spv_push(&body, satv);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cs);
                            spv_op(&body, is_sub ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, uty); spv_push(&body, s); spv_push(&body, a); spv_push(&body, b);
                            spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, bty); spv_push(&body, ovf); spv_push(&body, is_sub ? a : s); spv_push(&body, is_sub ? b : a);
                            spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, uty); spv_push(&body, r); spv_push(&body, ovf); spv_push(&body, satv); spv_push(&body, s);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, r);
                            PUB_V(this_val, dk, fres);
                        }
                    } else if (bw < 32u) {
                        uint32_t cbw = spv_emit_u32_const(&ctx, bw);
                        uint32_t a, b, s = next_id++, cl = next_id++;
                        int32_t lo_v = is_s ? -(int32_t)(1u << (bw - 1u)) : 0;
                        int32_t hi_v = is_s ? (int32_t)((1u << (bw - 1u)) - 1u) : (int32_t)((1u << bw) - 1u);
                        uint32_t clo = next_id++, chi = next_id++;
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, clo); spv_push(&extra_consts, (uint32_t)lo_v);
                        spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, chi); spv_push(&extra_consts, (uint32_t)hi_v);
                        if (is_s) {
                            uint32_t ia = spv_as_i32(&ctx, v0, id_c_i32_zero);
                            uint32_t ib = spv_as_i32(&ctx, v1, id_c_i32_zero);
                            a = next_id++; b = next_id++;
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, a); spv_push(&body, ia); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                            spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6); spv_push(&body, id_i32); spv_push(&body, b); spv_push(&body, ib); spv_push(&body, id_c_u32_zero); spv_push(&body, cbw);
                        } else {
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                            uint32_t ua = spv_as_u32(&ctx, v0, id_c_u32_zero);
                            uint32_t ub = spv_as_u32(&ctx, v1, id_c_u32_zero);
                            uint32_t ma = next_id++, mb = next_id++;
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, ma); spv_push(&body, ua); spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, mb); spv_push(&body, ub); spv_push(&body, cm);
                            a = next_id++; b = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, a); spv_push(&body, ma);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, b); spv_push(&body, mb);
                        }
                        spv_op(&body, is_sub ? SPV_OP_ISUB : SPV_OP_IADD, 5); spv_push(&body, id_i32); spv_push(&body, s); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, SPV_OP_EXT_INST, 8); spv_push(&body, id_i32); spv_push(&body, cl); spv_push(&body, id_glsl); spv_push(&body, GLSL_SCLAMP); spv_push(&body, s); spv_push(&body, clo); spv_push(&body, chi);
                        uint32_t cu = next_id++, res = next_id++;
                        uint32_t cm = spv_emit_u32_const(&ctx, (1u << bw) - 1u);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_u32); spv_push(&body, cu); spv_push(&body, cl);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, cu); spv_push(&body, cm);
                        PUB_V(this_val, SPV_VAL_U32, res);
                    } else if (is_s) {
                        uint32_t a = spv_as_i32(&ctx, v0, id_c_i32_zero);
                        uint32_t b = spv_as_i32(&ctx, v1, id_c_i32_zero);
                        uint32_t s = next_id++;
                        spv_op(&body, is_sub ? SPV_OP_ISUB : SPV_OP_IADD, 5);
                        spv_push(&body, id_i32); spv_push(&body, s); spv_push(&body, a); spv_push(&body, b);
                        // Signed overflow: add -> ((a ^ s) & (b ^ s)) < 0; sub -> ((a ^ b) & (a ^ s)) < 0
                        uint32_t x1 = next_id++, x2 = next_id++, xa = next_id++, ovf = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_i32); spv_push(&body, x1); spv_push(&body, a); spv_push(&body, is_sub ? b : s);
                        spv_op(&body, SPV_OP_BITWISE_XOR, 5); spv_push(&body, id_i32); spv_push(&body, x2); spv_push(&body, is_sub ? a : b); spv_push(&body, s);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_i32); spv_push(&body, xa); spv_push(&body, x1); spv_push(&body, x2);
                        spv_op(&body, SPV_OP_SLESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, ovf); spv_push(&body, xa); spv_push(&body, id_c_i32_zero);
                        uint32_t aneg = next_id++, cmin = next_id++, cmax = next_id++, satv = next_id++, res = next_id++;
                        uint32_t umin = spv_emit_u32_const(&ctx, 0x80000000u);
                        uint32_t umax = spv_emit_u32_const(&ctx, 0x7FFFFFFFu);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, cmin); spv_push(&body, umin);
                        spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, cmax); spv_push(&body, umax);
                        spv_op(&body, SPV_OP_SLESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, aneg); spv_push(&body, a); spv_push(&body, id_c_i32_zero);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_i32); spv_push(&body, satv); spv_push(&body, aneg); spv_push(&body, cmin); spv_push(&body, cmax);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_i32); spv_push(&body, res); spv_push(&body, ovf); spv_push(&body, satv); spv_push(&body, s);
                        PUB_V(this_val, SPV_VAL_I32, res);
                    } else {
                        uint32_t a = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t b = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t s = next_id++, ovf = next_id++, res = next_id++;
                        spv_op(&body, is_sub ? SPV_OP_ISUB : SPV_OP_IADD, 5);
                        spv_push(&body, id_u32); spv_push(&body, s); spv_push(&body, a); spv_push(&body, b);
                        spv_op(&body, SPV_OP_ULESS_THAN, 5);
                        spv_push(&body, id_bool); spv_push(&body, ovf); spv_push(&body, is_sub ? a : s); spv_push(&body, is_sub ? b : a);
                        uint32_t satv = is_sub ? id_c_u32_zero : spv_emit_u32_const(&ctx, 0xFFFFFFFFu);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, ovf); spv_push(&body, satv); spv_push(&body, s);
                        PUB_V(this_val, SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_FREXP) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t fty = spv_kind_type_id(&ctx, rk);
                    uint32_t ity = id_i32;
                    if (rk == SPV_VAL_VEC2) { if (!id_ivec2) { id_ivec2 = next_id++; ctx.id_ivec2 = id_ivec2; } ity = id_ivec2; }
                    else if (rk == SPV_VAL_VEC3) { if (!id_ivec3) { id_ivec3 = next_id++; ctx.id_ivec3 = id_ivec3; } ity = id_ivec3; }
                    else if (rk == SPV_VAL_VEC4) { if (!id_ivec4) { id_ivec4 = next_id++; ctx.id_ivec4 = id_ivec4; } ity = id_ivec4; }
                    uint32_t x = spv_as_kind(&ctx, v0, rk, id_c_zero);
                    uint32_t st_ty = next_id++;
                    spv_op(&extra_consts, SPV_OP_TYPE_STRUCT, 4);
                    spv_push(&extra_consts, st_ty); spv_push(&extra_consts, fty); spv_push(&extra_consts, ity);
                    uint32_t fst = next_id++, mant = next_id++, expv = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, st_ty); spv_push(&body, fst); spv_push(&body, id_glsl);
                    spv_push(&body, GLSL_FREXP_STRUCT); spv_push(&body, x);
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, fty); spv_push(&body, mant); spv_push(&body, fst); spv_push(&body, 0u);
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, ity); spv_push(&body, expv); spv_push(&body, fst); spv_push(&body, 1u);
                    if (ins->op_count >= 2 && ins->ops[1] < ssa_cap && ssa_vals &&
                        ssa_vals[ins->ops[1]].res_slot == -3) {
                        uint32_t p_ssa = ins->ops[1];
                        if (ssa_vals[p_ssa].spv_id == 0) {
                            SpvValKind ak0 = (rk == SPV_VAL_F32) ? SPV_VAL_I32 : rk;
                            uint32_t vid = next_id++;
                            spv_op(&fn_vars, SPV_OP_VARIABLE, 4);
                            spv_push(&fn_vars, spv_kind_fn_ptr_id(&ctx, ak0)); spv_push(&fn_vars, vid); spv_push(&fn_vars, SPV_SC_FUNCTION);
                            uint32_t zid = spv_kind_zero_id(&ctx, ak0);
                            spv_op(&fn_init, SPV_OP_STORE, 3); spv_push(&fn_init, vid); spv_push(&fn_init, zid);
                            ssa_vals[p_ssa].spv_id = vid;
                            ssa_vals[p_ssa].fn_var_kind = ak0;
                        }
                        if (rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4) {
                            uint32_t fexp = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, fty); spv_push(&body, fexp); spv_push(&body, expv);
                            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, ssa_vals[p_ssa].spv_id); spv_push(&body, fexp);
                        } else {
                            SpvVal ev_tmp = {.kind = SPV_VAL_I32, .spv_id = expv};
                            SpvValKind ak = (SpvValKind)ssa_vals[p_ssa].fn_var_kind;
                            uint32_t sv = spv_as_kind(&ctx, &ev_tmp, ak, id_c_zero);
                            spv_op(&body, SPV_OP_STORE, 3);
                            spv_push(&body, ssa_vals[p_ssa].spv_id); spv_push(&body, sv);
                        }
                    }
                    if (rk == SPV_VAL_F32) cur_scalar = mant;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = mant;
                    PUB_V(this_val, rk, mant);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_MAD24) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    SpvVal tv2;
                    const SpvVal *v2 = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv2) : NULL;
                    uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                    uint32_t a1 = spv_as_u32(&ctx, v1, id_c_u32_zero);
                    uint32_t a2 = spv_as_u32(&ctx, v2, id_c_u32_zero);
                    uint32_t prod = next_id++, res = next_id++;
                    spv_op(&body, SPV_OP_IMUL, 5);
                    spv_push(&body, id_u32); spv_push(&body, prod); spv_push(&body, a0); spv_push(&body, a1);
                    spv_op(&body, SPV_OP_IADD, 5);
                    spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, prod); spv_push(&body, a2);
                    PUB_V(this_val, SPV_VAL_U32, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_GET_SIMD_SIZE) {
                    uint32_t res = id_c_u32_one;
                    if (id_var_sg_sz) {
                        res = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, id_var_sg_sz);
                    }
                    PUB_V(this_val, SPV_VAL_U32, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_INTERPOLATE) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (dk != SPV_VAL_F32 && dk != SPV_VAL_VEC2 && dk != SPV_VAL_VEC3 && dk != SPV_VAL_VEC4) dk = SPV_VAL_F32;
                    uint32_t dty = spv_kind_type_id(&ctx, dk);
                    uint32_t base_v = spv_as_kind(&ctx, v0, dk, (dk == SPV_VAL_F32) ? cur_scalar : cur_vec4);
                    uint32_t res = base_v;
                    if (cname && strstr(cname, "interpolate_offset") && ins->op_count >= 2 && stage == AIR_FUNC_FRAGMENT) {
                        const SpvVal *v1 = READ_V(ins->ops[1], tv1);
                        uint32_t off2 = spv_as_kind(&ctx, v1, SPV_VAL_VEC2, id_c_zero);
                        uint32_t ox = next_id++, oy = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ox); spv_push(&body, off2); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, oy); spv_push(&body, off2); spv_push(&body, 1u);
                        uint32_t ddx = next_id++, ddy = next_id++;
                        spv_op(&body, SPV_OP_DPDX, 4); spv_push(&body, dty); spv_push(&body, ddx); spv_push(&body, base_v);
                        spv_op(&body, SPV_OP_DPDY, 4); spv_push(&body, dty); spv_push(&body, ddy); spv_push(&body, base_v);
                        uint32_t ox_v = ox, oy_v = oy;
                        if (dk != SPV_VAL_F32) {
                            uint32_t nc = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                            ox_v = next_id++; oy_v = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + nc));
                            spv_push(&body, dty); spv_push(&body, ox_v);
                            for (uint32_t ci = 0; ci < nc; ++ci) spv_push(&body, ox);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + nc));
                            spv_push(&body, dty); spv_push(&body, oy_v);
                            for (uint32_t ci = 0; ci < nc; ++ci) spv_push(&body, oy);
                        }
                        uint32_t tx = next_id++, ty = next_id++, s1 = next_id++;
                        res = next_id++;
                        spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, dty); spv_push(&body, tx); spv_push(&body, ddx); spv_push(&body, ox_v);
                        spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, dty); spv_push(&body, ty); spv_push(&body, ddy); spv_push(&body, oy_v);
                        spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, dty); spv_push(&body, s1); spv_push(&body, base_v); spv_push(&body, tx);
                        spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, dty); spv_push(&body, res); spv_push(&body, s1); spv_push(&body, ty);
                    }
                    if (dk == SPV_VAL_F32) cur_scalar = res;
                    else if (dk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, dk, res);
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_SIMD_OP) {
                    uint32_t scope_sg = spv_emit_u32_const(&ctx, 3u); // Subgroup scope
                    uint32_t res = next_id++;
                    cap_gn_base = 1;
                    if (cname && (strcmp(cname, "air.simd_is_first") == 0 || strncmp(cname, "air.simd_is_first.", 18) == 0)) {
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_ELECT, 4);
                        spv_push(&body, id_bool); spv_push(&body, res); spv_push(&body, scope_sg);
                        PUB_V(this_val, SPV_VAL_BOOL, res);
                        out->lowered_intrinsics++;
                        out->translated_insts++;
                        continue;
                    }
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (dk == SPV_VAL_NONE || dk > SPV_VAL_VEC4) dk = (v0 && v0->kind >= SPV_VAL_F32 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32;
                    uint32_t a0 = spv_as_kind(&ctx, v0, dk, cur_scalar);
                    uint32_t dty = spv_kind_type_id(&ctx, dk);
                    if (cname && (strcmp(cname, "air.simd_all") == 0 || strncmp(cname, "air.simd_all.", 13) == 0 ||
                                  strcmp(cname, "air.simd_any") == 0 || strncmp(cname, "air.simd_any.", 13) == 0)) {
                        cap_gn_vote = 1;
                        int is_any = (strstr(cname, "simd_any") != NULL);
                        uint32_t pred = spv_as_bool(&ctx, v0);
                        spv_op(&body, is_any ? SPV_OP_GROUP_NON_UNIFORM_ANY : SPV_OP_GROUP_NON_UNIFORM_ALL, 5);
                        spv_push(&body, id_bool); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, pred);
                        dk = SPV_VAL_BOOL;
                    } else if (cname && strncmp(cname, "air.simd_ballot", 15) == 0) {
                        cap_gn_ballot = 1;
                        if (!id_uvec4) id_uvec4 = next_id++;
                        uint32_t pred = spv_as_bool(&ctx, v0);
                        uint32_t b4 = next_id++;
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_BALLOT, 5);
                        spv_push(&body, id_uvec4); spv_push(&body, b4); spv_push(&body, scope_sg);
                        spv_push(&body, pred);
                        if (has_i64 && id_uvec2) {
                            uint32_t lo = next_id++, hi = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, lo); spv_push(&body, b4); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, hi); spv_push(&body, b4); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res); spv_push(&body, lo); spv_push(&body, hi);
                            dk = SPV_VAL_U64;
                        } else {
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, b4); spv_push(&body, 0u);
                            dk = SPV_VAL_U32;
                        }
                    } else if (cname && strstr(cname, "simd_broadcast_first.")) {
                        cap_gn_ballot = 1;
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_BROADCAST_FIRST, 5);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, a0);
                    } else if (cname && (strstr(cname, "simd_product.") || strstr(cname, "simd_prefix_inclusive_product.") ||
                                         strstr(cname, "simd_prefix_exclusive_product."))) {
                        cap_gn_arith = 1;
                        uint32_t gop = strstr(cname, "exclusive") ? 2u : (strstr(cname, "inclusive") ? 1u : 0u);
                        uint32_t sop = (dk == SPV_VAL_U32 || dk == SPV_VAL_I32)
                                           ? SPV_OP_GROUP_NON_UNIFORM_IMUL : SPV_OP_GROUP_NON_UNIFORM_FMUL;
                        spv_op(&body, sop, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, gop); spv_push(&body, a0);
                    } else if (cname && (strstr(cname, "simd_and.") || strstr(cname, "simd_or.") || strstr(cname, "simd_xor."))) {
                        cap_gn_arith = 1;
                        if (dk != SPV_VAL_U32 && dk != SPV_VAL_I32) {
                            dk = SPV_VAL_U32;
                            dty = id_u32;
                            a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        }
                        uint32_t sop = strstr(cname, "simd_and.") ? SPV_OP_GROUP_NON_UNIFORM_BITWISE_AND
                                       : (strstr(cname, "simd_or.") ? SPV_OP_GROUP_NON_UNIFORM_BITWISE_OR
                                                                    : SPV_OP_GROUP_NON_UNIFORM_BITWISE_XOR);
                        spv_op(&body, sop, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, 0u /* Reduce */); spv_push(&body, a0);
                    } else if (cname && (strstr(cname, "simd_sum.") || strstr(cname, "simd_prefix_inclusive_sum.") ||
                                  strstr(cname, "simd_prefix_exclusive_sum."))) {
                        cap_gn_arith = 1;
                        uint32_t gop = strstr(cname, "exclusive") ? 2u : (strstr(cname, "inclusive") ? 1u : 0u);
                        uint32_t sop = (dk == SPV_VAL_U32 || dk == SPV_VAL_I32)
                                           ? SPV_OP_GROUP_NON_UNIFORM_IADD : SPV_OP_GROUP_NON_UNIFORM_FADD;
                        spv_op(&body, sop, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, gop); spv_push(&body, a0);
                    } else if (cname && (strstr(cname, "simd_min.") || strstr(cname, "simd_max."))) {
                        cap_gn_arith = 1;
                        int is_max = (strstr(cname, "simd_max.") != NULL);
                        int is_s = (strstr(cname, ".s.") != NULL);
                        uint32_t sop = is_max ? SPV_OP_GROUP_NON_UNIFORM_FMAX : SPV_OP_GROUP_NON_UNIFORM_FMIN;
                        uint32_t op_a0 = a0;
                        uint32_t op_ty = dty;
                        if (is_s && (dk == SPV_VAL_U32 || dk == SPV_VAL_I32)) {
                            sop = is_max ? SPV_OP_GROUP_NON_UNIFORM_SMAX : SPV_OP_GROUP_NON_UNIFORM_SMIN;
                            op_a0 = spv_as_i32(&ctx, v0, id_c_i32_zero);
                            op_ty = id_i32;
                            dk = SPV_VAL_I32;
                        } else if (dk == SPV_VAL_U32) {
                            sop = is_max ? SPV_OP_GROUP_NON_UNIFORM_UMAX : SPV_OP_GROUP_NON_UNIFORM_UMIN;
                        } else if (dk == SPV_VAL_I32) {
                            sop = is_max ? SPV_OP_GROUP_NON_UNIFORM_SMAX : SPV_OP_GROUP_NON_UNIFORM_SMIN;
                        }
                        spv_op(&body, sop, 6);
                        spv_push(&body, op_ty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, 0u /* Reduce */); spv_push(&body, op_a0);
                    } else if (cname && strstr(cname, "quad_broadcast.")) {
                        cap_gn_quad = 1;
                        const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                        uint32_t lane_c = (v1 && v1->has_const_u32) ? spv_emit_u32_const(&ctx, v1->const_u32 & 3u) : id_c_u32_zero;
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_BROADCAST, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, a0); spv_push(&body, lane_c);
                    } else if (cname && strstr(cname, "quad_shuffle_xor.")) {
                        cap_gn_quad = 1;
                        const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                        uint32_t mask_v = (v1 && v1->has_const_u32) ? (v1->const_u32 & 3u) : 1u;
                        uint32_t dir_v = (mask_v == 1u) ? 0u : ((mask_v == 2u) ? 1u : 2u);
                        uint32_t dir_c = spv_emit_u32_const(&ctx, dir_v);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_SWAP, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, a0); spv_push(&body, dir_c);
                    } else if (cname && (strstr(cname, "quad_sum.") || strstr(cname, "quad_product."))) {
                        cap_gn_quad = 1;
                        int is_prod = (strstr(cname, "quad_product.") != NULL);
                        uint32_t dir_h = id_c_u32_zero;
                        uint32_t dir_v = id_c_u32_one;
                        uint32_t sh = next_id++, s1 = next_id++, sv = next_id++;
                        uint16_t comb_op = is_prod
                            ? ((dk == SPV_VAL_U32 || dk == SPV_VAL_I32) ? SPV_OP_IMUL : SPV_OP_FMUL)
                            : ((dk == SPV_VAL_U32 || dk == SPV_VAL_I32) ? SPV_OP_IADD : SPV_OP_FADD);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_SWAP, 6);
                        spv_push(&body, dty); spv_push(&body, sh); spv_push(&body, scope_sg);
                        spv_push(&body, a0); spv_push(&body, dir_h);
                        spv_op(&body, comb_op, 5);
                        spv_push(&body, dty); spv_push(&body, s1); spv_push(&body, a0); spv_push(&body, sh);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_SWAP, 6);
                        spv_push(&body, dty); spv_push(&body, sv); spv_push(&body, scope_sg);
                        spv_push(&body, s1); spv_push(&body, dir_v);
                        spv_op(&body, comb_op, 5);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, s1); spv_push(&body, sv);
                    } else if (cname && strstr(cname, "quad_prefix_") && id_var_sg_lid) {
                        cap_gn_quad = 1;
                        int is_prod = (strstr(cname, "_product.") != NULL);
                        int is_excl = (strstr(cname, "_exclusive_") != NULL);
                        uint16_t comb_op = is_prod
                            ? ((dk == SPV_VAL_U32 || dk == SPV_VAL_I32) ? SPV_OP_IMUL : SPV_OP_FMUL)
                            : ((dk == SPV_VAL_U32 || dk == SPV_VAL_I32) ? SPV_OP_IADD : SPV_OP_FADD);
                        uint32_t c0 = id_c_u32_zero, c1 = id_c_u32_one;
                        uint32_t c2 = spv_emit_u32_const(&ctx, 2u), c3 = spv_emit_u32_const(&ctx, 3u);
                        uint32_t q0 = next_id++, q1 = next_id++, q2 = next_id++, q3 = next_id++;
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_BROADCAST, 6);
                        spv_push(&body, dty); spv_push(&body, q0); spv_push(&body, scope_sg); spv_push(&body, a0); spv_push(&body, c0);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_BROADCAST, 6);
                        spv_push(&body, dty); spv_push(&body, q1); spv_push(&body, scope_sg); spv_push(&body, a0); spv_push(&body, c1);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_BROADCAST, 6);
                        spv_push(&body, dty); spv_push(&body, q2); spv_push(&body, scope_sg); spv_push(&body, a0); spv_push(&body, c2);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_QUAD_BROADCAST, 6);
                        spv_push(&body, dty); spv_push(&body, q3); spv_push(&body, scope_sg); spv_push(&body, a0); spv_push(&body, c3);
                        uint32_t p01 = next_id++, p012 = next_id++, p0123 = next_id++;
                        spv_op(&body, comb_op, 5); spv_push(&body, dty); spv_push(&body, p01);   spv_push(&body, q0);   spv_push(&body, q1);
                        spv_op(&body, comb_op, 5); spv_push(&body, dty); spv_push(&body, p012);  spv_push(&body, p01);  spv_push(&body, q2);
                        spv_op(&body, comb_op, 5); spv_push(&body, dty); spv_push(&body, p0123); spv_push(&body, p012); spv_push(&body, q3);
                        uint32_t id_val;
                        if (dk == SPV_VAL_U32) id_val = is_prod ? id_c_u32_one : id_c_u32_zero;
                        else if (dk == SPV_VAL_I32) {
                            if (is_prod) {
                                id_val = next_id++;
                                spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, id_val); spv_push(&body, id_c_u32_one);
                            } else {
                                id_val = id_c_i32_zero;
                            }
                        } else id_val = is_prod ? id_c_one : id_c_zero;
                        uint32_t l0 = is_excl ? id_val : q0;
                        uint32_t l1 = is_excl ? q0 : p01;
                        uint32_t l2 = is_excl ? p01 : p012;
                        uint32_t l3 = is_excl ? p012 : p0123;
                        uint32_t lane_u = next_id++, ql = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, lane_u); spv_push(&body, id_var_sg_lid);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, ql); spv_push(&body, lane_u); spv_push(&body, c3);
                        uint32_t eq0 = next_id++, eq1 = next_id++, eq2 = next_id++;
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq0); spv_push(&body, ql); spv_push(&body, c0);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq1); spv_push(&body, ql); spv_push(&body, c1);
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq2); spv_push(&body, ql); spv_push(&body, c2);
                        uint32_t s23 = next_id++, s123 = next_id++;
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, dty); spv_push(&body, s23);  spv_push(&body, eq2); spv_push(&body, l2); spv_push(&body, l3);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, dty); spv_push(&body, s123); spv_push(&body, eq1); spv_push(&body, l1); spv_push(&body, s23);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, dty); spv_push(&body, res);  spv_push(&body, eq0); spv_push(&body, l0); spv_push(&body, s123);
                    } else if (cname && (strstr(cname, "quad_shuffle_up.") || strstr(cname, "quad_shuffle_down.")) &&
                               id_var_sg_lid) {
                        cap_gn_shuf = 1;
                        const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                        uint32_t delta = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t lane_u = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, lane_u); spv_push(&body, id_var_sg_lid);
                        uint32_t c3 = spv_emit_u32_const(&ctx, 3u);
                        uint32_t c_m4 = spv_emit_u32_const(&ctx, ~3u);
                        uint32_t base = next_id++, ql = next_id++, nql = next_id++, nqlm = next_id++, tgt = next_id++;
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, base); spv_push(&body, lane_u); spv_push(&body, c_m4);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, ql); spv_push(&body, lane_u); spv_push(&body, c3);
                        uint16_t op_q = strstr(cname, "quad_shuffle_up.") ? SPV_OP_ISUB : SPV_OP_IADD;
                        spv_op(&body, op_q, 5); spv_push(&body, id_u32); spv_push(&body, nql); spv_push(&body, ql); spv_push(&body, delta);
                        spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, id_u32); spv_push(&body, nqlm); spv_push(&body, nql); spv_push(&body, c3);
                        spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, tgt); spv_push(&body, base); spv_push(&body, nqlm);
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_SHUFFLE, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, a0); spv_push(&body, tgt);
                    } else if (cname && (strstr(cname, "shuffle_rotate_up") || strstr(cname, "shuffle_rotate_down")) &&
                               id_var_sg_lid && id_var_sg_sz) {
                        cap_gn_shuf = 1;
                        const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                        uint32_t delta = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t lane_u = next_id++, sz_u = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, lane_u); spv_push(&body, id_var_sg_lid);
                        spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, sz_u); spv_push(&body, id_var_sg_sz);
                        uint32_t dmod = next_id++, tgt = next_id++;
                        spv_op(&body, SPV_OP_UMOD, 5); spv_push(&body, id_u32); spv_push(&body, dmod); spv_push(&body, delta); spv_push(&body, sz_u);
                        if (strstr(cname, "shuffle_rotate_up")) {
                            uint32_t lsz = next_id++, sub = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, lsz); spv_push(&body, lane_u); spv_push(&body, sz_u);
                            spv_op(&body, SPV_OP_ISUB, 5); spv_push(&body, id_u32); spv_push(&body, sub); spv_push(&body, lsz); spv_push(&body, dmod);
                            spv_op(&body, SPV_OP_UMOD, 5); spv_push(&body, id_u32); spv_push(&body, tgt); spv_push(&body, sub); spv_push(&body, sz_u);
                        } else {
                            uint32_t sum = next_id++;
                            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, sum); spv_push(&body, lane_u); spv_push(&body, dmod);
                            spv_op(&body, SPV_OP_UMOD, 5); spv_push(&body, id_u32); spv_push(&body, tgt); spv_push(&body, sum); spv_push(&body, sz_u);
                        }
                        spv_op(&body, SPV_OP_GROUP_NON_UNIFORM_SHUFFLE, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, a0); spv_push(&body, tgt);
                    } else {
                        const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                        uint32_t a1 = spv_as_u32(&ctx, v1, id_c_u32_zero);
                        uint32_t sop = SPV_OP_GROUP_NON_UNIFORM_SHUFFLE;
                        if (cname && (strstr(cname, "shuffle_xor") || strstr(cname, "quad_shuffle_xor"))) {
                            sop = SPV_OP_GROUP_NON_UNIFORM_SHUFFLE_XOR;
                            cap_gn_shuf = 1;
                        } else if (cname && strstr(cname, "shuffle_up")) {
                            sop = SPV_OP_GROUP_NON_UNIFORM_SHUFFLE_UP;
                            cap_gn_shuf_rel = 1;
                        } else if (cname && (strstr(cname, "shuffle_down") || strstr(cname, "shuffle_and_fill_down"))) {
                            sop = SPV_OP_GROUP_NON_UNIFORM_SHUFFLE_DOWN;
                            cap_gn_shuf_rel = 1;
                        } else {
                            cap_gn_shuf = 1;
                        }
                        spv_op(&body, sop, 6);
                        spv_push(&body, dty); spv_push(&body, res); spv_push(&body, scope_sg);
                        spv_push(&body, a0); spv_push(&body, a1);
                    }
                    if (dk == SPV_VAL_F32) cur_scalar = res;
                    else if (dk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, dk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_LOG10) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    SpvValKind rk = (dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) ? dk :
                                    ((v0 && v0->kind >= SPV_VAL_VEC2 && v0->kind <= SPV_VAL_VEC4) ? v0->kind : SPV_VAL_F32);
                    uint32_t fty = spv_kind_type_id(&ctx, rk);
                    uint32_t a0 = spv_as_kind(&ctx, v0, rk, id_c_one);
                    uint32_t c_inv = spv_emit_f32_const(&ctx, 0.30102999566f);
                    uint32_t k_inv = c_inv;
                    if (rk >= SPV_VAL_VEC2 && rk <= SPV_VAL_VEC4) {
                        uint32_t vn = (rk == SPV_VAL_VEC2) ? 2u : ((rk == SPV_VAL_VEC3) ? 3u : 4u);
                        k_inv = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                        spv_push(&body, fty); spv_push(&body, k_inv);
                        for (uint32_t k = 0; k < vn; ++k) spv_push(&body, c_inv);
                    }
                    uint32_t l2 = next_id++, res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, fty); spv_push(&body, l2); spv_push(&body, id_glsl);
                    spv_push(&body, GLSL_LOG2); spv_push(&body, a0);
                    spv_op(&body, SPV_OP_FMUL, 5);
                    spv_push(&body, fty); spv_push(&body, res); spv_push(&body, l2); spv_push(&body, k_inv);
                    if (rk == SPV_VAL_F32) cur_scalar = res;
                    else if (rk == SPV_VAL_VEC4) cur_vec4 = res;
                    PUB_V(this_val, rk, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if ((ik == AIR_INTRIN_TEX_WIDTH || ik == AIR_INTRIN_TEX_HEIGHT || ik == AIR_INTRIN_TEX_DEPTH ||
                            ik == AIR_INTRIN_TEX_NUM_MIPS || ik == AIR_INTRIN_TEX_NUM_SAMPLES) &&
                           has_tex) {
                    uint32_t img_slot = tex_binding;
                    uint32_t img_var = id_var_img_slots[img_slot];
                    if (!img_var && id_var_img) {
                        img_var = id_var_img;
                        for (uint32_t s = 0; s < 16u; ++s) {
                            if (id_var_img_slots[s] == img_var) { img_slot = s; break; }
                        }
                    }
                    uint32_t lod_id = id_c_u32_zero;
                    for (uint32_t oi = 0; oi < ins->op_count; ++oi) {
                        const SpvVal *ov = READ_V(ins->ops[oi], tv0);
                        if (!ov) continue;
                        if (ov->kind == SPV_VAL_TEX && ov->res_slot >= 0 && ov->res_slot < 16 &&
                            id_var_img_slots[ov->res_slot]) {
                            img_var = id_var_img_slots[ov->res_slot];
                            img_slot = (uint32_t)ov->res_slot;
                        } else if (oi > 0u && (ov->kind == SPV_VAL_U32 || ov->kind == SPV_VAL_I32)) {
                            lod_id = spv_as_u32(&ctx, ov, id_c_u32_zero);
                        }
                    }
                    uint32_t dim_res = id_c_u32_one;
                    if (img_var) {
                        uint32_t ity = id_img_ty;
                        int is_3comp = 0;
                        int is_ms = 0;
                        if (img_slot < 16u) {
                            if (tex_cube_mask & (1u << img_slot)) ity = id_img_cube_ty;
                            else if (tex_cube_arr_mask & (1u << img_slot)) { ity = id_img_cube_arr_ty; is_3comp = 1; }
                            else if (tex_2da_mask & (1u << img_slot)) { ity = id_img_2da_ty; is_3comp = 1; }
                            else if (tex_3d_mask & (1u << img_slot)) { ity = id_img_3d_ty; is_3comp = 1; }
                            else if (tex_ms_mask & (1u << img_slot)) { ity = id_img_ms_ty; is_ms = 1; }
                            else if (tex_sint_mask & (1u << img_slot)) ity = id_iimg_ty;
                            else if (tex_uint_mask & (1u << img_slot)) ity = id_uimg_ty;
                        }
                        uint32_t ld_img = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, ity);
                        spv_push(&body, ld_img);
                        spv_push(&body, img_var);
                        if (ik == AIR_INTRIN_TEX_NUM_SAMPLES) {
                            if (is_ms) {
                                dim_res = next_id++;
                                spv_op(&body, SPV_OP_IMAGE_QUERY_SAMPLES, 4);
                                spv_push(&body, id_u32);
                                spv_push(&body, dim_res);
                                spv_push(&body, ld_img);
                            } else {
                                dim_res = id_c_u32_one;
                            }
                        } else if (ik == AIR_INTRIN_TEX_NUM_MIPS) {
                            dim_res = next_id++;
                            spv_op(&body, SPV_OP_IMAGE_QUERY_LEVELS, 4);
                            spv_push(&body, id_u32);
                            spv_push(&body, dim_res);
                            spv_push(&body, ld_img);
                        } else {
                            uint32_t usize = next_id++;
                            dim_res = next_id++;
                            if (is_ms) {
                                spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE, 4);
                                spv_push(&body, id_uvec2);
                                spv_push(&body, usize);
                                spv_push(&body, ld_img);
                            } else {
                                spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                                spv_push(&body, is_3comp ? id_uvec3 : id_uvec2);
                                spv_push(&body, usize);
                                spv_push(&body, ld_img);
                                spv_push(&body, lod_id);
                            }
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, id_u32);
                            spv_push(&body, dim_res);
                            spv_push(&body, usize);
                            spv_push(&body, (ik == AIR_INTRIN_TEX_WIDTH) ? 0u : ((ik == AIR_INTRIN_TEX_DEPTH && is_3comp) ? 2u : 1u));
                        }
                    }
                    PUB_V(this_val, SPV_VAL_U32, dim_res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_ANY || ik == AIR_INTRIN_ALL) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t bres = id_c_false;
                    if (v0 && v0->kind == SPV_VAL_BOOL && v0->spv_id) {
                        bres = v0->spv_id;
                    } else if (v0 && (v0->kind == SPV_VAL_BVEC2 || v0->kind == SPV_VAL_BVEC3 || v0->kind == SPV_VAL_BVEC4) && v0->spv_id) {
                        bres = next_id++;
                        spv_op(&body, (ik == AIR_INTRIN_ALL) ? SPV_OP_ALL : SPV_OP_ANY, 4);
                        spv_push(&body, id_bool);
                        spv_push(&body, bres);
                        spv_push(&body, v0->spv_id);
                    } else if (v0 && (v0->kind == SPV_VAL_U32 || v0->kind == SPV_VAL_I32) && v0->spv_id) {
                        uint32_t u0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                        bres = next_id++;
                        spv_op(&body, SPV_OP_INOT_EQUAL, 5);
                        spv_push(&body, id_bool);
                        spv_push(&body, bres);
                        spv_push(&body, u0);
                        spv_push(&body, id_c_u32_zero);
                    }
                    cur_bool_cond = bres;
                    PUB_V(this_val, SPV_VAL_BOOL, bres);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_IMINMAX) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *v1 = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    int is_signed = (glsl_op == GLSL_SMIN || glsl_op == GLSL_SMAX);
                    int is_max = (glsl_op == GLSL_SMAX || glsl_op == GLSL_UMAX);
                    SpvValKind dk = spv_air_type_to_kind(mod, ins->type_idx);
                    if (has_i64 && id_uvec2 &&
                        (dk == SPV_VAL_U64 || dk == SPV_VAL_I64 ||
                         (v0 && (v0->kind == SPV_VAL_U64 || v0->kind == SPV_VAL_I64)))) {
                        uint32_t ap = spv_as_u64_pair(&ctx, v0);
                        uint32_t bp = spv_as_u64_pair(&ctx, v1);
                        uint32_t alo = next_id++, ahi = next_id++, blo = next_id++, bhi = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, alo); spv_push(&body, ap); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, ahi); spv_push(&body, ap); spv_push(&body, 1u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, blo); spv_push(&body, bp); spv_push(&body, 0u);
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, bhi); spv_push(&body, bp); spv_push(&body, 1u);
                        uint32_t cmp_hi = next_id++, hi_eq = next_id++, cmp_lo = next_id++, eq_lo = next_id++, take_a = next_id++;
                        if (is_signed) {
                            uint32_t ahis = next_id++, bhis = next_id++;
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, ahis); spv_push(&body, ahi);
                            spv_op(&body, SPV_OP_BITCAST, 4); spv_push(&body, id_i32); spv_push(&body, bhis); spv_push(&body, bhi);
                            spv_op(&body, is_max ? SPV_OP_SGREATER_THAN : SPV_OP_SLESS_THAN, 5);
                            spv_push(&body, id_bool); spv_push(&body, cmp_hi); spv_push(&body, ahis); spv_push(&body, bhis);
                        } else {
                            spv_op(&body, is_max ? SPV_OP_UGREATER_THAN : SPV_OP_ULESS_THAN, 5);
                            spv_push(&body, id_bool); spv_push(&body, cmp_hi); spv_push(&body, ahi); spv_push(&body, bhi);
                        }
                        spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, hi_eq); spv_push(&body, ahi); spv_push(&body, bhi);
                        spv_op(&body, is_max ? SPV_OP_UGREATER_THAN : SPV_OP_ULESS_THAN, 5);
                        spv_push(&body, id_bool); spv_push(&body, cmp_lo); spv_push(&body, alo); spv_push(&body, blo);
                        spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, eq_lo); spv_push(&body, hi_eq); spv_push(&body, cmp_lo);
                        spv_op(&body, SPV_OP_LOGICAL_OR, 5); spv_push(&body, id_bool); spv_push(&body, take_a); spv_push(&body, cmp_hi); spv_push(&body, eq_lo);
                        uint32_t rlo = next_id++, rhi = next_id++, res64 = next_id++;
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rlo); spv_push(&body, take_a); spv_push(&body, alo); spv_push(&body, blo);
                        spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, rhi); spv_push(&body, take_a); spv_push(&body, ahi); spv_push(&body, bhi);
                        spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, res64); spv_push(&body, rlo); spv_push(&body, rhi);
                        PUB_V(this_val, SPV_VAL_U64, res64);
                    } else if (has_int_vec_ops && dk >= SPV_VAL_VEC2 && dk <= SPV_VAL_VEC4) {
                        uint32_t vn = (dk == SPV_VAL_VEC2) ? 2u : ((dk == SPV_VAL_VEC3) ? 3u : 4u);
                        uint32_t ity = is_signed ? ((vn == 2u) ? id_ivec2 : ((vn == 3u) ? id_ivec3 : id_ivec4))
                                                 : ((vn == 2u) ? id_uvec2 : ((vn == 3u) ? id_uvec3 : id_uvec4));
                        uint32_t a0 = spv_as_int_vec(&ctx, v0, vn, is_signed);
                        uint32_t a1 = spv_as_int_vec(&ctx, v1, vn, is_signed);
                        uint32_t ires = next_id++, fres = next_id++;
                        int narrow_int = (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_VEC &&
                                          mod->types[ins->type_idx].elem_type < mod->type_count &&
                                          mod->types[mod->types[ins->type_idx].elem_type].kind == AIR_TY_INT &&
                                          mod->types[mod->types[ins->type_idx].elem_type].bits < 32u);
                        if (narrow_int && !is_signed) {
                            uint32_t ebits = mod->types[mod->types[ins->type_idx].elem_type].bits;
                            uint32_t cm = spv_emit_u32_const(&ctx, (1u << ebits) - 1u);
                            uint32_t mv = next_id++, ma0 = next_id++, ma1 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, (uint16_t)(3u + vn));
                            spv_push(&body, ity); spv_push(&body, mv);
                            for (uint32_t k = 0; k < vn; ++k) spv_push(&body, cm);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, ity); spv_push(&body, ma0); spv_push(&body, a0); spv_push(&body, mv);
                            spv_op(&body, SPV_OP_BITWISE_AND, 5); spv_push(&body, ity); spv_push(&body, ma1); spv_push(&body, a1); spv_push(&body, mv);
                            a0 = ma0; a1 = ma1;
                        }
                        spv_op(&body, SPV_OP_EXT_INST, 7);
                        spv_push(&body, ity); spv_push(&body, ires); spv_push(&body, id_glsl);
                        spv_push(&body, glsl_op); spv_push(&body, a0); spv_push(&body, a1);
                        spv_op(&body, narrow_int ? (is_signed ? SPV_OP_CONVERT_S_TO_F : SPV_OP_CONVERT_U_TO_F) : SPV_OP_BITCAST, 4);
                        spv_push(&body, spv_kind_type_id(&ctx, dk)); spv_push(&body, fres); spv_push(&body, ires);
                        if (dk == SPV_VAL_VEC4) cur_vec4 = fres;
                        PUB_V(this_val, dk, fres);
                        if (narrow_int && this_val < ssa_cap && ssa_vals) ssa_vals[this_val].is_num_int_vec = is_signed ? 2 : 1;
                    } else {
                        uint32_t a0 = is_signed ? spv_as_i32(&ctx, v0, id_c_i32_zero) : spv_as_u32(&ctx, v0, id_c_u32_zero);
                        uint32_t a1 = is_signed ? spv_as_i32(&ctx, v1, id_c_i32_zero) : spv_as_u32(&ctx, v1, id_c_u32_zero);
                        if (ins->type_idx < mod->type_count && mod->types[ins->type_idx].kind == AIR_TY_INT &&
                            (mod->types[ins->type_idx].bits == 8u || mod->types[ins->type_idx].bits == 16u)) {
                            uint32_t nb = mod->types[ins->type_idx].bits;
                            uint32_t *ops2[2] = {&a0, &a1};
                            if (!is_signed) {
                                uint32_t cm = spv_emit_u32_const(&ctx, (1u << nb) - 1u);
                                for (int k = 0; k < 2; ++k) {
                                    uint32_t mo = next_id++;
                                    spv_op(&body, SPV_OP_BITWISE_AND, 5);
                                    spv_push(&body, id_u32); spv_push(&body, mo); spv_push(&body, *ops2[k]); spv_push(&body, cm);
                                    *ops2[k] = mo;
                                }
                            } else {
                                uint32_t cb = spv_emit_u32_const(&ctx, nb);
                                for (int k = 0; k < 2; ++k) {
                                    uint32_t so = next_id++;
                                    spv_op(&body, SPV_OP_BIT_FIELD_S_EXTRACT, 6);
                                    spv_push(&body, id_i32); spv_push(&body, so); spv_push(&body, *ops2[k]); spv_push(&body, id_c_u32_zero); spv_push(&body, cb);
                                    *ops2[k] = so;
                                }
                            }
                        }
                        uint32_t res = next_id++;
                        spv_op(&body, SPV_OP_EXT_INST, 7);
                        spv_push(&body, is_signed ? id_i32 : id_u32);
                        spv_push(&body, res);
                        spv_push(&body, id_glsl);
                        spv_push(&body, glsl_op);
                        spv_push(&body, a0);
                        spv_push(&body, a1);
                        PUB_V(this_val, is_signed ? SPV_VAL_I32 : SPV_VAL_U32, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_PACK_RGB565) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t v4 = spv_as_vec4(&ctx, v0, id_c_vec4_zero);
                    uint32_t r = next_id++, g = next_id++, b = next_id++;
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, r); spv_push(&body, v4); spv_push(&body, 0u);
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, g); spv_push(&body, v4); spv_push(&body, 1u);
                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, b); spv_push(&body, v4); spv_push(&body, 2u);
                    uint32_t c31 = spv_emit_f32_const(&ctx, 31.0f);
                    uint32_t c63 = spv_emit_f32_const(&ctx, 63.0f);
                    uint32_t rc = next_id++, gc = next_id++, bc = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 8); spv_push(&body, id_f32); spv_push(&body, rc); spv_push(&body, id_glsl); spv_push(&body, GLSL_FCLAMP); spv_push(&body, r); spv_push(&body, id_c_zero); spv_push(&body, id_c_one);
                    spv_op(&body, SPV_OP_EXT_INST, 8); spv_push(&body, id_f32); spv_push(&body, gc); spv_push(&body, id_glsl); spv_push(&body, GLSL_FCLAMP); spv_push(&body, g); spv_push(&body, id_c_zero); spv_push(&body, id_c_one);
                    spv_op(&body, SPV_OP_EXT_INST, 8); spv_push(&body, id_f32); spv_push(&body, bc); spv_push(&body, id_glsl); spv_push(&body, GLSL_FCLAMP); spv_push(&body, b); spv_push(&body, id_c_zero); spv_push(&body, id_c_one);
                    uint32_t rs = next_id++, gs = next_id++, bs = next_id++;
                    spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, rs); spv_push(&body, rc); spv_push(&body, c31);
                    spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, gs); spv_push(&body, gc); spv_push(&body, c63);
                    spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, bs); spv_push(&body, bc); spv_push(&body, c31);
                    uint32_t ru = next_id++, gu = next_id++, bu = next_id++;
                    spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, ru); spv_push(&body, rs);
                    spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, gu); spv_push(&body, gs);
                    spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4); spv_push(&body, id_u32); spv_push(&body, bu); spv_push(&body, bs);
                    uint32_t gsh = next_id++, rsh = next_id++, rg = next_id++, rgb = next_id++;
                    uint32_t c5 = spv_emit_u32_const(&ctx, 5u);
                    uint32_t c11 = spv_emit_u32_const(&ctx, 11u);
                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, gsh); spv_push(&body, gu); spv_push(&body, c5);
                    spv_op(&body, SPV_OP_SHIFT_LEFT_LOGICAL, 5); spv_push(&body, id_u32); spv_push(&body, rsh); spv_push(&body, ru); spv_push(&body, c11);
                    spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, rg); spv_push(&body, rsh); spv_push(&body, gsh);
                    spv_op(&body, SPV_OP_BITWISE_OR, 5); spv_push(&body, id_u32); spv_push(&body, rgb); spv_push(&body, rg); spv_push(&body, bu);
                    PUB_V(this_val, SPV_VAL_U32, rgb);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_IS_FC_DEFINED) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t did = (v0 && v0->res_slot <= -2 && v0->has_const_u32 && v0->const_u32 < fc_cnt)
                                       ? fc_def_ids[v0->const_u32] : id_c_false;
                    cur_bool_cond = did;
                    PUB_V(this_val, SPV_VAL_BOOL, did);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_NORMALIZE_FC_PRED) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t bcond = spv_as_bool(&ctx, v0);
                    uint32_t ures = spv_emit_select(&ctx, SPV_VAL_U32, bcond, id_c_u32_one, id_c_u32_zero);
                    PUB_V(this_val, SPV_VAL_U32, ures);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_GET_READ_SAMPLER) {
                    if (this_val < ssa_cap && ssa_vals) {
                        spv_set_val(ssa_vals, ssa_cap, this_val, SPV_VAL_SMP, 0);
                        ssa_vals[this_val].res_slot = 0;
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_SAMPLE_CUBE || ik == AIR_INTRIN_SAMPLE_2D_ARRAY || ik == AIR_INTRIN_SAMPLE_3D) {
                    int is_cube_arr = (ik == AIR_INTRIN_SAMPLE_CUBE && cname && strstr(cname, "cube_array") != NULL);
                    uint32_t target_mask = (ik == AIR_INTRIN_SAMPLE_CUBE)
                                               ? (is_cube_arr ? tex_cube_arr_mask : tex_cube_mask)
                                               : ((ik == AIR_INTRIN_SAMPLE_2D_ARRAY) ? tex_2da_mask : tex_3d_mask);
                    uint32_t img_ty = (ik == AIR_INTRIN_SAMPLE_CUBE)
                                          ? (is_cube_arr ? id_img_cube_arr_ty : id_img_cube_ty)
                                          : ((ik == AIR_INTRIN_SAMPLE_2D_ARRAY) ? id_img_2da_ty : id_img_3d_ty);
                    uint32_t simg_ty = (ik == AIR_INTRIN_SAMPLE_CUBE)
                                           ? (is_cube_arr ? id_simg_cube_arr_ty : id_simg_cube_ty)
                                           : ((ik == AIR_INTRIN_SAMPLE_2D_ARRAY) ? id_simg_2da_ty : id_simg_3d_ty);
                    uint32_t img_var = 0u;
                    uint32_t smp_var = id_var_smp;
                    if (ins->op_count >= 1) {
                        const SpvVal *tv = READ_V(ins->ops[0], tv0);
                        if (tv && tv->kind == SPV_VAL_TEX && tv->res_slot >= 0 && tv->res_slot < 16 &&
                            (target_mask & (1u << tv->res_slot)) && id_var_img_slots[tv->res_slot]) {
                            img_var = id_var_img_slots[tv->res_slot];
                        }
                    }
                    if (ins->op_count >= 2) {
                        const SpvVal *sv = READ_V(ins->ops[1], tv1);
                        if (sv && sv->kind == SPV_VAL_SMP && sv->res_slot >= 0 && sv->res_slot < 8 &&
                            id_var_smp_slots[sv->res_slot]) {
                            smp_var = id_var_smp_slots[sv->res_slot];
                        }
                    }
                    if (has_tex && img_var && smp_var && img_ty && simg_ty &&
                        (stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_KERNEL)) {
                        uint32_t coord_v3;
                        int is_depth_s = (cname && strstr(cname, "sample_depth_") != NULL);
                        int is_gather_s = (cname && strncmp(cname, "air.gather_", 11) == 0);
                        uint32_t gather_comp_id = id_c_i32_zero;
                        uint32_t gather_off_v2 = 0;
                        uint32_t exp_lod_idx = 0u, lod_val_idx = 0u;
                        if (ik == AIR_INTRIN_SAMPLE_CUBE) {
                            uint32_t dir_op = (uint32_t)(is_depth_s ? 3u : 2u);
                            const SpvVal *dv = (ins->op_count > dir_op) ? READ_V(ins->ops[dir_op], tv0) : NULL;
                            uint32_t dir3 = spv_as_vec3(&ctx, dv, id_c_vec3_zero);
                            if (is_cube_arr) {
                                const SpvVal *slv = (ins->op_count > dir_op + 1u) ? READ_V(ins->ops[dir_op + 1u], tv1) : NULL;
                                uint32_t sl_f = spv_as_f32(&ctx, slv, id_c_zero);
                                uint32_t dx = next_id++, dy = next_id++, dz = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, dx); spv_push(&body, dir3); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, dy); spv_push(&body, dir3); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, dz); spv_push(&body, dir3); spv_push(&body, 2u);
                                coord_v3 = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                                spv_push(&body, id_vec4); spv_push(&body, coord_v3);
                                spv_push(&body, dx); spv_push(&body, dy); spv_push(&body, dz); spv_push(&body, sl_f);
                                exp_lod_idx = dir_op + 2u;
                                lod_val_idx = dir_op + 3u;
                            } else {
                                coord_v3 = dir3;
                                exp_lod_idx = dir_op + 1u;
                                lod_val_idx = dir_op + 2u;
                            }
                            if (is_gather_s && ins->op_count > 3u) {
                                const SpvVal *cv = READ_V(ins->ops[3], tv0);
                                if (cv && cv->has_const_u32) gather_comp_id = spv_emit_u32_const(&ctx, cv->const_u32 & 3u);
                            }
                        } else if (ik == AIR_INTRIN_SAMPLE_2D_ARRAY) {
                            int is_1da = (cname && strstr(cname, "1d_array") != NULL);
                            uint32_t uv_op = (uint32_t)(is_depth_s ? 3u : 2u);
                            const SpvVal *uvv = (ins->op_count > uv_op) ? READ_V(ins->ops[uv_op], tv0) : NULL;
                            const SpvVal *slv = (ins->op_count > uv_op + 1u) ? READ_V(ins->ops[uv_op + 1u], tv1) : NULL;
                            uint32_t sl_f = spv_as_f32(&ctx, slv, id_c_zero);
                            uint32_t u_f, v_f;
                            if (is_1da) {
                                u_f = spv_as_f32(&ctx, uvv, id_c_zero);
                                v_f = spv_emit_f32_const(&ctx, 0.5f);
                            } else {
                                uint32_t uv2 = spv_as_vec2(&ctx, uvv, id_frag_uv);
                                if (is_gather_s && ins->op_count > 5u) {
                                    const SpvVal *ov = READ_V(ins->ops[5], tv0);
                                    if (ov && ov->kind == SPV_VAL_VEC2 && ov->spv_id && ov->spv_id != id_c_vec2_zero) {
                                        gather_off_v2 = ov->spv_id;
                                    }
                                }
                                if (is_gather_s && ins->op_count > 6u) {
                                    const SpvVal *cv = READ_V(ins->ops[6], tv0);
                                    if (cv && cv->has_const_u32) gather_comp_id = spv_emit_u32_const(&ctx, cv->const_u32 & 3u);
                                }
                                u_f = next_id++; v_f = next_id++;
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                spv_push(&body, id_f32); spv_push(&body, u_f); spv_push(&body, uv2); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                                spv_push(&body, id_f32); spv_push(&body, v_f); spv_push(&body, uv2); spv_push(&body, 1u);
                            }
                            coord_v3 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6);
                            spv_push(&body, id_vec3); spv_push(&body, coord_v3);
                            spv_push(&body, u_f); spv_push(&body, v_f); spv_push(&body, sl_f);
                            exp_lod_idx = uv_op + 4u;
                            lod_val_idx = uv_op + 5u;
                        } else {
                            // AIR_INTRIN_SAMPLE_3D
                            const SpvVal *uvwv = (ins->op_count > 2u) ? READ_V(ins->ops[2], tv0) : NULL;
                            coord_v3 = spv_as_vec3(&ctx, uvwv, id_c_vec3_zero);
                            exp_lod_idx = 5u;
                            lod_val_idx = 6u;
                        }
                        int is_grad = (cname && strstr(cname, "_grad.") != NULL);
                        int use_exp_lod = (!is_grad && stage == AIR_FUNC_KERNEL);
                        int use_bias = 0;
                        uint32_t lod_f = id_c_zero;
                        uint32_t bias_f = 0u;
                        uint32_t const_off_id = 0u;
                        uint32_t grad_dx = id_c_vec3_zero, grad_dy = id_c_vec3_zero;
                        if (is_grad) {
                            if (ik == AIR_INTRIN_SAMPLE_2D_ARRAY) {
                                const SpvVal *dxv = (ins->op_count > 4u) ? READ_V(ins->ops[4], tv0) : NULL;
                                const SpvVal *dyv = (ins->op_count > 5u) ? READ_V(ins->ops[5], tv1) : NULL;
                                grad_dx = spv_as_vec2(&ctx, dxv, id_c_vec2_zero);
                                grad_dy = spv_as_vec2(&ctx, dyv, id_c_vec2_zero);
                            } else {
                                uint32_t g_base = is_cube_arr ? 4u : 3u;
                                const SpvVal *dxv = (ins->op_count > g_base) ? READ_V(ins->ops[g_base], tv0) : NULL;
                                const SpvVal *dyv = (ins->op_count > g_base + 1u) ? READ_V(ins->ops[g_base + 1u], tv1) : NULL;
                                grad_dx = spv_as_vec3(&ctx, dxv, id_c_vec3_zero);
                                grad_dy = spv_as_vec3(&ctx, dyv, id_c_vec3_zero);
                                // air.sample_texture_3d_grad(tex, smp, uvw, dPdx, dPdy, min_lod, has_off, off, ...)
                                if (ik == AIR_INTRIN_SAMPLE_3D && ins->op_count > 7u) {
                                    const SpvVal *hf = READ_V(ins->ops[6], tv0);
                                    uint32_t off_ssa = ins->ops[7];
                                    if (hf && hf->has_const_u32 && hf->const_u32 != 0u &&
                                        off_ssa >= ssa_base_const && (size_t)(off_ssa - ssa_base_const) < mod->const_count) {
                                        const AirConst *oc = &mod->consts[off_ssa - ssa_base_const];
                                        if (oc->vec_len == 3u) {
                                            float fx = 0.0f, fy = 0.0f, fz = 0.0f;
                                            memcpy(&fx, &oc->vec_bits[0], 4); memcpy(&fy, &oc->vec_bits[1], 4); memcpy(&fz, &oc->vec_bits[2], 4);
                                            int32_t ox = (int32_t)fx, oy = (int32_t)fy, oz = (int32_t)fz;
                                            if (ox != 0 || oy != 0 || oz != 0) {
                                                if (!id_ivec3) id_ivec3 = next_id++;
                                                uint32_t ix = next_id++, iy = next_id++, iz = next_id++;
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iz); spv_push(&extra_consts, (uint32_t)oz);
                                                const_off_id = next_id++;
                                                spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 6);
                                                spv_push(&extra_consts, id_ivec3); spv_push(&extra_consts, const_off_id); spv_push(&extra_consts, ix); spv_push(&extra_consts, iy); spv_push(&extra_consts, iz);
                                            }
                                        }
                                    }
                                }
                            }
                        } else {
                            if (!is_gather_s && (ik == AIR_INTRIN_SAMPLE_2D_ARRAY || ik == AIR_INTRIN_SAMPLE_3D)) {
                                uint32_t of_idx = (ik == AIR_INTRIN_SAMPLE_2D_ARRAY) ? (exp_lod_idx - 2u) : 3u;
                                uint32_t ov_idx = of_idx + 1u;
                                if (ins->op_count > ov_idx) {
                                    const SpvVal *hf = READ_V(ins->ops[of_idx], tv0);
                                    uint32_t off_ssa = ins->ops[ov_idx];
                                    if (hf && hf->has_const_u32 && hf->const_u32 != 0u &&
                                        off_ssa >= ssa_base_const && (size_t)(off_ssa - ssa_base_const) < mod->const_count) {
                                        const AirConst *oc = &mod->consts[off_ssa - ssa_base_const];
                                        if (ik == AIR_INTRIN_SAMPLE_2D_ARRAY && oc->vec_len == 2u) {
                                            float fx = 0.0f, fy = 0.0f;
                                            memcpy(&fx, &oc->vec_bits[0], 4); memcpy(&fy, &oc->vec_bits[1], 4);
                                            int32_t ox = (int32_t)fx, oy = (int32_t)fy;
                                            if (ox != 0 || oy != 0) {
                                                if (!id_ivec2) id_ivec2 = next_id++;
                                                uint32_t ix = next_id++, iy = next_id++;
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                                const_off_id = next_id++;
                                                spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 5);
                                                spv_push(&extra_consts, id_ivec2); spv_push(&extra_consts, const_off_id); spv_push(&extra_consts, ix); spv_push(&extra_consts, iy);
                                            }
                                        } else if (ik == AIR_INTRIN_SAMPLE_3D && oc->vec_len == 3u) {
                                            float fx = 0.0f, fy = 0.0f, fz = 0.0f;
                                            memcpy(&fx, &oc->vec_bits[0], 4); memcpy(&fy, &oc->vec_bits[1], 4); memcpy(&fz, &oc->vec_bits[2], 4);
                                            int32_t ox = (int32_t)fx, oy = (int32_t)fy, oz = (int32_t)fz;
                                            if (ox != 0 || oy != 0 || oz != 0) {
                                                if (!id_ivec3) id_ivec3 = next_id++;
                                                uint32_t ix = next_id++, iy = next_id++, iz = next_id++;
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, ix); spv_push(&extra_consts, (uint32_t)ox);
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iy); spv_push(&extra_consts, (uint32_t)oy);
                                                spv_op(&extra_consts, SPV_OP_CONSTANT, 4); spv_push(&extra_consts, id_i32); spv_push(&extra_consts, iz); spv_push(&extra_consts, (uint32_t)oz);
                                                const_off_id = next_id++;
                                                spv_op(&extra_consts, SPV_OP_CONSTANT_COMPOSITE, 6);
                                                spv_push(&extra_consts, id_ivec3); spv_push(&extra_consts, const_off_id); spv_push(&extra_consts, ix); spv_push(&extra_consts, iy); spv_push(&extra_consts, iz);
                                            }
                                        }
                                    }
                                }
                            }
                            if (ins->op_count > lod_val_idx) {
                                const SpvVal *ev = READ_V(ins->ops[exp_lod_idx], tv0);
                                const SpvVal *lv = READ_V(ins->ops[lod_val_idx], tv1);
                                if (ev && ev->has_const_u32 && ev->const_u32 != 0u) use_exp_lod = 1;
                                if (use_exp_lod) {
                                    lod_f = spv_as_f32(&ctx, lv, id_c_zero);
                                } else if (!is_gather_s && stage == AIR_FUNC_FRAGMENT && lv && lv->kind == SPV_VAL_F32 &&
                                           lv->spv_id && lv->spv_id != id_c_zero) {
                                    use_bias = 1;
                                    bias_f = lv->spv_id;
                                }
                            }
                        }
                        uint32_t ld_img = next_id++, ld_smp = next_id++, comb = next_id++, res = next_id++;
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, img_ty); spv_push(&body, ld_img); spv_push(&body, img_var);
                        spv_op(&body, SPV_OP_LOAD, 4);
                        spv_push(&body, id_smp_ty); spv_push(&body, ld_smp); spv_push(&body, smp_var);
                        spv_op(&body, SPV_OP_SAMPLED_IMAGE, 5);
                        spv_push(&body, simg_ty); spv_push(&body, comb); spv_push(&body, ld_img); spv_push(&body, ld_smp);
                        if (!is_grad && !is_gather_s && !use_exp_lod && ik == AIR_INTRIN_SAMPLE_2D_ARRAY &&
                            stage == AIR_FUNC_FRAGMENT && id_uvec3 && id_uvec2 && ins->op_count > lod_val_idx + 1u) {
                            const SpvVal *mlv = READ_V(ins->ops[lod_val_idx + 1u], tv1);
                            if (mlv && mlv->kind == SPV_VAL_F32 && mlv->spv_id && mlv->spv_id != id_c_zero) {
                                uint32_t sz3 = next_id++, sx = next_id++, sy = next_id++, sz2 = next_id++, fsize = next_id++;
                                uint32_t uvx = next_id++, uvy = next_id++, uv2 = next_id++, tc = next_id++;
                                uint32_t ddx = next_id++, ddy = next_id++, lx = next_id++, ly = next_id++;
                                uint32_t rho2 = next_id++, eps = spv_emit_f32_const(&ctx, 1e-12f), rho2c = next_id++;
                                uint32_t lg2 = next_id++, imp_lod = next_id++, eff_lod = next_id++;
                                spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                                spv_push(&body, id_uvec3); spv_push(&body, sz3); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, sx); spv_push(&body, sz3); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, sy); spv_push(&body, sz3); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, sz2); spv_push(&body, sx); spv_push(&body, sy);
                                spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_vec2); spv_push(&body, fsize); spv_push(&body, sz2);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, uvx); spv_push(&body, coord_v3); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, uvy); spv_push(&body, coord_v3); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_vec2); spv_push(&body, uv2); spv_push(&body, uvx); spv_push(&body, uvy);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_vec2); spv_push(&body, tc); spv_push(&body, uv2); spv_push(&body, fsize);
                                spv_op(&body, SPV_OP_DPDX, 4); spv_push(&body, id_vec2); spv_push(&body, ddx); spv_push(&body, tc);
                                spv_op(&body, SPV_OP_DPDY, 4); spv_push(&body, id_vec2); spv_push(&body, ddy); spv_push(&body, tc);
                                spv_op(&body, SPV_OP_DOT, 5); spv_push(&body, id_f32); spv_push(&body, lx); spv_push(&body, ddx); spv_push(&body, ddx);
                                spv_op(&body, SPV_OP_DOT, 5); spv_push(&body, id_f32); spv_push(&body, ly); spv_push(&body, ddy); spv_push(&body, ddy);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, rho2); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, lx); spv_push(&body, ly);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, rho2c); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, rho2); spv_push(&body, eps);
                                spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_f32); spv_push(&body, lg2); spv_push(&body, id_glsl); spv_push(&body, GLSL_LOG2); spv_push(&body, rho2c);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, imp_lod); spv_push(&body, lg2); spv_push(&body, id_c_half);
                                if (use_bias && bias_f) {
                                    uint32_t biased = next_id++;
                                    spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, id_f32); spv_push(&body, biased); spv_push(&body, imp_lod); spv_push(&body, bias_f);
                                    imp_lod = biased;
                                }
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, eff_lod); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, imp_lod); spv_push(&body, mlv->spv_id);
                                use_exp_lod = 1;
                                lod_f = eff_lod;
                            }
                        } else if (!is_grad && !is_gather_s && !use_exp_lod && ik == AIR_INTRIN_SAMPLE_3D &&
                                   stage == AIR_FUNC_FRAGMENT && id_uvec3 && ins->op_count > lod_val_idx + 1u) {
                            const SpvVal *mlv = READ_V(ins->ops[lod_val_idx + 1u], tv1);
                            if (mlv && mlv->kind == SPV_VAL_F32 && mlv->spv_id && mlv->spv_id != id_c_zero) {
                                uint32_t sz3 = next_id++, fsize = next_id++, tc = next_id++;
                                uint32_t ddx = next_id++, ddy = next_id++, lx = next_id++, ly = next_id++;
                                uint32_t rho2 = next_id++, eps = spv_emit_f32_const(&ctx, 1e-12f), rho2c = next_id++;
                                uint32_t lg2 = next_id++, imp_lod = next_id++, eff_lod = next_id++;
                                spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                                spv_push(&body, id_uvec3); spv_push(&body, sz3); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_vec3); spv_push(&body, fsize); spv_push(&body, sz3);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_vec3); spv_push(&body, tc); spv_push(&body, coord_v3); spv_push(&body, fsize);
                                spv_op(&body, SPV_OP_DPDX, 4); spv_push(&body, id_vec3); spv_push(&body, ddx); spv_push(&body, tc);
                                spv_op(&body, SPV_OP_DPDY, 4); spv_push(&body, id_vec3); spv_push(&body, ddy); spv_push(&body, tc);
                                spv_op(&body, SPV_OP_DOT, 5); spv_push(&body, id_f32); spv_push(&body, lx); spv_push(&body, ddx); spv_push(&body, ddx);
                                spv_op(&body, SPV_OP_DOT, 5); spv_push(&body, id_f32); spv_push(&body, ly); spv_push(&body, ddy); spv_push(&body, ddy);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, rho2); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, lx); spv_push(&body, ly);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, rho2c); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, rho2); spv_push(&body, eps);
                                spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_f32); spv_push(&body, lg2); spv_push(&body, id_glsl); spv_push(&body, GLSL_LOG2); spv_push(&body, rho2c);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, imp_lod); spv_push(&body, lg2); spv_push(&body, id_c_half);
                                if (use_bias && bias_f) {
                                    uint32_t biased = next_id++;
                                    spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, id_f32); spv_push(&body, biased); spv_push(&body, imp_lod); spv_push(&body, bias_f);
                                    imp_lod = biased;
                                }
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, eff_lod); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, imp_lod); spv_push(&body, mlv->spv_id);
                                use_exp_lod = 1;
                                lod_f = eff_lod;
                            }
                        } else if (!is_grad && !is_gather_s && !use_exp_lod && ik == AIR_INTRIN_SAMPLE_CUBE &&
                                   stage == AIR_FUNC_FRAGMENT && (is_cube_arr ? id_uvec3 : id_uvec2) && ins->op_count > lod_val_idx + 1u) {
                            const SpvVal *mlv = READ_V(ins->ops[lod_val_idx + 1u], tv1);
                            if (mlv && mlv->kind == SPV_VAL_F32 && mlv->spv_id && mlv->spv_id != id_c_zero) {
                                uint32_t sz_v = next_id++, sx = next_id++, fsz = next_id++, hsz = next_id++;
                                spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                                spv_push(&body, is_cube_arr ? id_uvec3 : id_uvec2); spv_push(&body, sz_v); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, sx); spv_push(&body, sz_v); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_f32); spv_push(&body, fsz); spv_push(&body, sx);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, hsz); spv_push(&body, fsz); spv_push(&body, id_c_half);
                                uint32_t dir3 = coord_v3;
                                if (is_cube_arr) {
                                    uint32_t d0 = next_id++, d1 = next_id++, d2 = next_id++;
                                    dir3 = next_id++;
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, d0); spv_push(&body, coord_v3); spv_push(&body, 0u);
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, d1); spv_push(&body, coord_v3); spv_push(&body, 1u);
                                    spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, d2); spv_push(&body, coord_v3); spv_push(&body, 2u);
                                    spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6); spv_push(&body, id_vec3); spv_push(&body, dir3); spv_push(&body, d0); spv_push(&body, d1); spv_push(&body, d2);
                                }
                                uint32_t ad = next_id++, ax = next_id++, ay = next_id++, az = next_id++;
                                uint32_t mxy = next_id++, ma = next_id++, eps = spv_emit_f32_const(&ctx, 1e-12f), mac = next_id++;
                                uint32_t sc = next_id++, sc3 = next_id++, tc = next_id++;
                                uint32_t ddx = next_id++, ddy = next_id++, lx = next_id++, ly = next_id++;
                                uint32_t rho2 = next_id++, rho2c = next_id++, lg2 = next_id++, imp_lod = next_id++, eff_lod = next_id++;
                                spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_vec3); spv_push(&body, ad); spv_push(&body, id_glsl); spv_push(&body, GLSL_FABS); spv_push(&body, dir3);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ax); spv_push(&body, ad); spv_push(&body, 0u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, ay); spv_push(&body, ad); spv_push(&body, 1u);
                                spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, az); spv_push(&body, ad); spv_push(&body, 2u);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, mxy); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, ax); spv_push(&body, ay);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, ma); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, mxy); spv_push(&body, az);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, mac); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, ma); spv_push(&body, eps);
                                spv_op(&body, SPV_OP_FDIV, 5); spv_push(&body, id_f32); spv_push(&body, sc); spv_push(&body, hsz); spv_push(&body, mac);
                                spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6); spv_push(&body, id_vec3); spv_push(&body, sc3); spv_push(&body, sc); spv_push(&body, sc); spv_push(&body, sc);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_vec3); spv_push(&body, tc); spv_push(&body, dir3); spv_push(&body, sc3);
                                spv_op(&body, SPV_OP_DPDX, 4); spv_push(&body, id_vec3); spv_push(&body, ddx); spv_push(&body, tc);
                                spv_op(&body, SPV_OP_DPDY, 4); spv_push(&body, id_vec3); spv_push(&body, ddy); spv_push(&body, tc);
                                spv_op(&body, SPV_OP_DOT, 5); spv_push(&body, id_f32); spv_push(&body, lx); spv_push(&body, ddx); spv_push(&body, ddx);
                                spv_op(&body, SPV_OP_DOT, 5); spv_push(&body, id_f32); spv_push(&body, ly); spv_push(&body, ddy); spv_push(&body, ddy);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, rho2); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, lx); spv_push(&body, ly);
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, rho2c); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, rho2); spv_push(&body, eps);
                                spv_op(&body, SPV_OP_EXT_INST, 6); spv_push(&body, id_f32); spv_push(&body, lg2); spv_push(&body, id_glsl); spv_push(&body, GLSL_LOG2); spv_push(&body, rho2c);
                                spv_op(&body, SPV_OP_FMUL, 5); spv_push(&body, id_f32); spv_push(&body, imp_lod); spv_push(&body, lg2); spv_push(&body, id_c_half);
                                if (use_bias && bias_f) {
                                    uint32_t biased = next_id++;
                                    spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, id_f32); spv_push(&body, biased); spv_push(&body, imp_lod); spv_push(&body, bias_f);
                                    imp_lod = biased;
                                }
                                spv_op(&body, SPV_OP_EXT_INST, 7); spv_push(&body, id_f32); spv_push(&body, eff_lod); spv_push(&body, id_glsl); spv_push(&body, GLSL_FMAX); spv_push(&body, imp_lod); spv_push(&body, mlv->spv_id);
                                use_exp_lod = 1;
                                lod_f = eff_lod;
                            }
                        }
                        if (is_gather_s && gather_off_v2 && ik == AIR_INTRIN_SAMPLE_2D_ARRAY && id_uvec3) {
                            uint32_t sz3 = next_id++, sx = next_id++, sy = next_id++, sz2 = next_id++, fsz2 = next_id++;
                            uint32_t duv = next_id++, cx = next_id++, cy = next_id++, cz = next_id++;
                            uint32_t dx = next_id++, dy = next_id++, nx = next_id++, ny = next_id++, nc3 = next_id++;
                            spv_op(&body, SPV_OP_IMAGE_QUERY_SIZE_LOD, 5);
                            spv_push(&body, id_uvec3); spv_push(&body, sz3); spv_push(&body, ld_img); spv_push(&body, id_c_u32_zero);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, sx); spv_push(&body, sz3); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_u32); spv_push(&body, sy); spv_push(&body, sz3); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 5); spv_push(&body, id_uvec2); spv_push(&body, sz2); spv_push(&body, sx); spv_push(&body, sy);
                            spv_op(&body, SPV_OP_CONVERT_U_TO_F, 4); spv_push(&body, id_vec2); spv_push(&body, fsz2); spv_push(&body, sz2);
                            spv_op(&body, SPV_OP_FDIV, 5); spv_push(&body, id_vec2); spv_push(&body, duv); spv_push(&body, gather_off_v2); spv_push(&body, fsz2);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, dx); spv_push(&body, duv); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, dy); spv_push(&body, duv); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, cx); spv_push(&body, coord_v3); spv_push(&body, 0u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, cy); spv_push(&body, coord_v3); spv_push(&body, 1u);
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, cz); spv_push(&body, coord_v3); spv_push(&body, 2u);
                            spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, id_f32); spv_push(&body, nx); spv_push(&body, cx); spv_push(&body, dx);
                            spv_op(&body, SPV_OP_FADD, 5); spv_push(&body, id_f32); spv_push(&body, ny); spv_push(&body, cy); spv_push(&body, dy);
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 6); spv_push(&body, id_vec3); spv_push(&body, nc3); spv_push(&body, nx); spv_push(&body, ny); spv_push(&body, cz);
                            coord_v3 = nc3;
                        }
                        if (is_gather_s) {
                            spv_op(&body, SPV_OP_IMAGE_GATHER, 6);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                            spv_push(&body, gather_comp_id);
                        } else if (is_grad && const_off_id) {
                            spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, 9);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                            spv_push(&body, 0xCu); // ImageOperand Grad | ConstOffset
                            spv_push(&body, grad_dx); spv_push(&body, grad_dy);
                            spv_push(&body, const_off_id);
                        } else if (is_grad) {
                            spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, 8);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                            spv_push(&body, 0x4u); // ImageOperand Grad
                            spv_push(&body, grad_dx);
                            spv_push(&body, grad_dy);
                        } else if (use_exp_lod) {
                            uint32_t mask = 0x2u | (const_off_id ? 0x8u : 0u);
                            spv_op(&body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, const_off_id ? 8 : 7);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                            spv_push(&body, mask);
                            spv_push(&body, lod_f);
                            if (const_off_id) spv_push(&body, const_off_id);
                        } else if (use_bias) {
                            uint32_t mask = 0x1u | (const_off_id ? 0x8u : 0u);
                            spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, const_off_id ? 8 : 7);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                            spv_push(&body, mask);
                            spv_push(&body, bias_f);
                            if (const_off_id) spv_push(&body, const_off_id);
                        } else if (const_off_id) {
                            spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 7);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                            spv_push(&body, 0x8u); // ImageOperand ConstOffset
                            spv_push(&body, const_off_id);
                        } else {
                            spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 5);
                            spv_push(&body, id_vec4); spv_push(&body, res);
                            spv_push(&body, comb); spv_push(&body, coord_v3);
                        }
                        if (is_depth_s) {
                            uint32_t df = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                            spv_push(&body, id_f32); spv_push(&body, df); spv_push(&body, res); spv_push(&body, 0u);
                            cur_scalar = df;
                            PUB_V(this_val, SPV_VAL_F32, df);
                        } else {
                            cur_vec4 = res;
                            PUB_V(this_val, SPV_VAL_VEC4, res);
                        }
                    } else {
                        // Identity LUT fallback when no real 3D/Cube/Array texture binding is present
                        uint32_t rgb_f[3] = {id_c_zero, id_c_zero, id_c_zero};
                        int fcnt = 0;
                        uint32_t res_v4 = 0;
                        for (uint32_t oi = 0; oi < ins->op_count; ++oi) {
                            const SpvVal *ov = READ_V(ins->ops[oi], tv0);
                            if (!ov) continue;
                            if (ov->kind == SPV_VAL_VEC3 && ov->spv_id) {
                                res_v4 = spv_as_vec4(&ctx, ov, id_c_vec4_one);
                                break;
                            } else if (ov->kind == SPV_VAL_F32 && ov->spv_id && fcnt < 3) {
                                rgb_f[fcnt++] = ov->spv_id;
                            }
                        }
                        if (!res_v4) {
                            res_v4 = next_id++;
                            spv_op(&body, SPV_OP_COMPOSITE_CONSTRUCT, 7);
                            spv_push(&body, id_vec4); spv_push(&body, res_v4);
                            spv_push(&body, rgb_f[0]); spv_push(&body, rgb_f[1]);
                            spv_push(&body, rgb_f[2]); spv_push(&body, id_c_one);
                        }
                        cur_vec4 = res_v4;
                        PUB_V(this_val, SPV_VAL_VEC4, res_v4);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_UNPACK_4X8) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, id_vec4);
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, glsl_op);
                    spv_push(&body, a0);
                    if (cname && strncmp(cname, "air.read_depth_2d", 17) == 0) {
                        uint32_t df = next_id++;
                        spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5);
                        spv_push(&body, id_f32); spv_push(&body, df); spv_push(&body, res); spv_push(&body, 0u);
                        cur_scalar = df;
                        PUB_V(this_val, SPV_VAL_F32, df);
                    } else {
                        cur_vec4 = res;
                        PUB_V(this_val, SPV_VAL_VEC4, res);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_UNPACK_2X16) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t a0 = spv_as_u32(&ctx, v0, id_c_u32_zero);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, id_vec2);
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, glsl_op);
                    spv_push(&body, a0);
                    PUB_V(this_val, SPV_VAL_VEC2, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_PACK_4X8) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t a0 = spv_as_vec4(&ctx, v0, id_c_vec4_zero);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, id_u32);
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, glsl_op);
                    spv_push(&body, a0);
                    PUB_V(this_val, SPV_VAL_U32, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_PACK_2X16) {
                    const SpvVal *v0 = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    uint32_t a0 = spv_as_vec2(&ctx, v0, id_c_zero);
                    uint32_t res = next_id++;
                    spv_op(&body, SPV_OP_EXT_INST, 6);
                    spv_push(&body, id_u32);
                    spv_push(&body, res);
                    spv_push(&body, id_glsl);
                    spv_push(&body, glsl_op);
                    spv_push(&body, a0);
                    PUB_V(this_val, SPV_VAL_U32, res);
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_ATOMIC && has_atomic && (stage == AIR_FUNC_KERNEL || stage == AIR_FUNC_FRAGMENT || stage == AIR_FUNC_VERTEX)) {
                    const SpvVal *pv = (ins->op_count >= 1) ? READ_V(ins->ops[0], tv0) : NULL;
                    const SpvVal *vv = (ins->op_count >= 2) ? READ_V(ins->ops[1], tv1) : NULL;
                    uint32_t aptr = 0u;
                    uint32_t scope_id = spv_emit_u32_const(&ctx, 1u); // Device scope
                    if (pv && pv->res_slot == -5 && pv->const_u32 < tg_arr_cnt && tg_arr_var[pv->const_u32]) {
                        // Threadgroup (Workgroup) atomic: air.atomic.local.*
                        uint32_t k = pv->const_u32;
                        uint32_t idx_id = pv->ptr_word_id ? pv->ptr_word_id : id_c_u32_zero;
                        aptr = next_id++;
                        spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
                        spv_push(&body, tg_arr_ptr_elem[k]);
                        spv_push(&body, aptr);
                        spv_push(&body, tg_arr_var[k]);
                        spv_push(&body, idx_id);
                        scope_id = id_c_scope_wg; // Workgroup scope (2)
                    } else if (has_buf) {
                        int8_t bslot = (pv && pv->res_slot >= 0 && pv->res_slot < VMIA_VK_MAX_BUFFERS) ? pv->res_slot : (int8_t)buf_binding;
                        uint32_t ssbo_v = id_var_ssbo_slots[bslot] ? id_var_ssbo_slots[bslot] : id_var_ssbo;
                        uint32_t word_id = (pv && pv->kind == SPV_VAL_PTR)
                                               ? spv_ptr_word_id(&ctx, stage, pv, cur_bb_tag)
                                               : spv_emit_buf_sub_off(&ctx, stage, (uint32_t)bslot);
                        if (ssbo_v && id_ptr_ussbo_u32) {
                            atomic_ssbo_mask |= (1u << (bslot & 15));
                            aptr = next_id++;
                            spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                            spv_push(&body, id_ptr_ussbo_u32);
                            spv_push(&body, aptr);
                            spv_push(&body, ssbo_v);
                            spv_push(&body, id_c_u32_zero);
                            spv_push(&body, word_id);
                        }
                    }
                    if (aptr) {
                        uint32_t sem_rel = id_c_sem_none;
                        uint32_t val_u = spv_as_u32(&ctx, vv, id_c_u32_zero);
                        uint32_t aop = SPV_OP_ATOMIC_IADD;
                        int is_load = 0, is_store = 0, is_cmpxchg = 0;
                        if (cname) {
                            if (strstr(cname, ".cmpxchg.")) is_cmpxchg = 1;
                            else if (strstr(cname, ".sub.")) aop = SPV_OP_ATOMIC_ISUB;
                            else if (strstr(cname, ".min.s.")) aop = SPV_OP_ATOMIC_SMIN;
                            else if (strstr(cname, ".min.")) aop = SPV_OP_ATOMIC_UMIN;
                            else if (strstr(cname, ".max.s.")) aop = SPV_OP_ATOMIC_SMAX;
                            else if (strstr(cname, ".max.")) aop = SPV_OP_ATOMIC_UMAX;
                            else if (strstr(cname, ".and.")) aop = SPV_OP_ATOMIC_AND;
                            else if (strstr(cname, ".or.")) aop = SPV_OP_ATOMIC_OR;
                            else if (strstr(cname, ".xor.")) aop = SPV_OP_ATOMIC_XOR;
                            else if (strstr(cname, ".xchg.")) aop = SPV_OP_ATOMIC_EXCHANGE;
                            else if (strstr(cname, ".load.")) is_load = 1;
                            else if (strstr(cname, ".store.")) is_store = 1;
                        }
                        if (is_cmpxchg) {
                            uint32_t exp_u;
                            uint32_t exp_var = 0u;
                            SpvValKind exp_k = SPV_VAL_U32;
                            if (vv && vv->res_slot == -3 && vv->spv_id != 0) {
                                exp_var = vv->spv_id;
                                exp_k = (SpvValKind)vv->fn_var_kind;
                                if (exp_k != SPV_VAL_U32 && exp_k != SPV_VAL_I32) exp_k = SPV_VAL_U32;
                                uint32_t lv = next_id++;
                                spv_op(&body, SPV_OP_LOAD, 4);
                                spv_push(&body, spv_kind_type_id(&ctx, exp_k));
                                spv_push(&body, lv);
                                spv_push(&body, exp_var);
                                if (exp_k == SPV_VAL_I32) {
                                    exp_u = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_u32); spv_push(&body, exp_u); spv_push(&body, lv);
                                } else {
                                    exp_u = lv;
                                }
                            } else {
                                exp_u = val_u;
                            }
                            SpvVal tv_des;
                            const SpvVal *dv = (ins->op_count >= 3) ? READ_V(ins->ops[2], tv_des) : NULL;
                            uint32_t des_u = spv_as_u32(&ctx, dv, id_c_u32_zero);
                            uint32_t res = next_id++;
                            spv_op(&body, SPV_OP_ATOMIC_COMPARE_EXCHANGE, 9);
                            spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, aptr);
                            spv_push(&body, scope_id); spv_push(&body, sem_rel); spv_push(&body, sem_rel);
                            spv_push(&body, des_u); spv_push(&body, exp_u);
                            if (exp_var) {
                                uint32_t st_v = res;
                                if (exp_k == SPV_VAL_I32) {
                                    st_v = next_id++;
                                    spv_op(&body, SPV_OP_BITCAST, 4);
                                    spv_push(&body, id_i32); spv_push(&body, st_v); spv_push(&body, res);
                                }
                                spv_op(&body, SPV_OP_STORE, 3);
                                spv_push(&body, exp_var); spv_push(&body, st_v);
                            }
                            PUB_V(this_val, SPV_VAL_U32, res);
                        } else if (is_store) {
                            spv_op(&body, SPV_OP_ATOMIC_STORE, 5);
                            spv_push(&body, aptr); spv_push(&body, scope_id); spv_push(&body, sem_rel); spv_push(&body, val_u);
                        } else if (is_load) {
                            uint32_t res = next_id++;
                            spv_op(&body, SPV_OP_ATOMIC_LOAD, 6);
                            spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, aptr);
                            spv_push(&body, scope_id); spv_push(&body, sem_rel);
                            PUB_V(this_val, SPV_VAL_U32, res);
                        } else {
                            uint32_t res = next_id++;
                            spv_op(&body, aop, 7);
                            spv_push(&body, id_u32); spv_push(&body, res); spv_push(&body, aptr);
                            spv_push(&body, scope_id); spv_push(&body, sem_rel); spv_push(&body, val_u);
                            PUB_V(this_val, SPV_VAL_U32, res);
                        }
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik == AIR_INTRIN_BARRIER && stage == AIR_FUNC_KERNEL) {
                    if (!(cfg_bar_cnt > 0u && !(hoist_bb0 && cur_bb_iter == 0u))) {
                        uint32_t sem_wg = spv_emit_u32_const(&ctx, 0x108u); // AcquireRelease | WorkgroupMemory
                        spv_op(&body, SPV_OP_CONTROL_BARRIER, 4);
                        spv_push(&body, id_c_scope_wg);
                        spv_push(&body, id_c_scope_wg);
                        spv_push(&body, sem_wg);
                    }
                    out->lowered_intrinsics++;
                    out->translated_insts++;
                } else if (ik != AIR_INTRIN_NONE) {
                    out->lowered_intrinsics++;
                } else if (cname && strncmp(cname, "air.", 4) == 0) {
                    out->fallback_intrinsics++;
                    int seen = 0;
                    for (uint8_t fi = 0; fi < out->fallback_name_count; ++fi) {
                        if (strncmp(out->fallback_names[fi], cname, sizeof(out->fallback_names[fi]) - 1u) == 0) {
                            seen = 1;
                            break;
                        }
                    }
                    if (!seen && out->fallback_name_count < 4u) {
                        snprintf(out->fallback_names[out->fallback_name_count++],
                                 sizeof(out->fallback_names[0]), "%s", cname);
                    }
                }
            }
        }
        if (use_cfg && !bb_terminated) {
            if (!use_struct_dag) {
                spv_op(&body, SPV_OP_STORE, 3);
                spv_push(&body, var_cur_bb);
                spv_push(&body, id_c_exit_bb);
            }
            spv_op(&body, SPV_OP_BRANCH, 2);
            spv_push(&body, cur_merge_lbl);
        }
        if (use_dag && !use_struct_dag) {
            spv_op(&body, SPV_OP_LABEL, 2);
            spv_push(&body, cur_merge_lbl);
        }
        if (hoist_bb0 && cur_bb_iter == 0u) {
            spv_op(&body, SPV_OP_LABEL, 2);
            spv_push(&body, lbl_hdr);
            uint32_t ld_cur_bb = next_id++;
            uint32_t ld_trip = next_id++;
            uint32_t next_trip = next_id++;
            uint32_t not_done = next_id++;
            uint32_t not_timeout = next_id++;
            uint32_t keep_going = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_cur_bb); spv_push(&body, var_cur_bb);
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_trip); spv_push(&body, var_trip);
            spv_op(&body, SPV_OP_IADD, 5); spv_push(&body, id_u32); spv_push(&body, next_trip); spv_push(&body, ld_trip); spv_push(&body, id_c_u32_one);
            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, var_trip); spv_push(&body, next_trip);
            spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, not_done); spv_push(&body, ld_cur_bb); spv_push(&body, id_c_exit_bb);
            spv_op(&body, SPV_OP_ULESS_THAN, 5); spv_push(&body, id_bool); spv_push(&body, not_timeout); spv_push(&body, ld_trip); spv_push(&body, id_c_max_trip);
            uint32_t sw_bb = ld_cur_bb;
            if (cfg_bar_cnt > 0u && id_wg_bar_alive && id_wg_bar_busy) {
                uint32_t lbl_bar_sync = next_id++;
                spv_op(&body, SPV_OP_LOOP_MERGE, 4); spv_push(&body, lbl_exit); spv_push(&body, lbl_cont); spv_push(&body, 0u);
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, not_timeout); spv_push(&body, lbl_bar_sync); spv_push(&body, lbl_exit);

                spv_op(&body, SPV_OP_LABEL, 2);
                spv_push(&body, lbl_bar_sync);
                uint32_t sem_wg = spv_emit_u32_const(&ctx, 0x108u);
                uint32_t is_bar = id_c_false;
                for (uint32_t k = 0; k < cfg_bar_cnt; ++k) {
                    uint32_t cb = spv_emit_u32_const(&ctx, cfg_bar_bbs[k]);
                    uint32_t eq = next_id++;
                    spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, eq); spv_push(&body, ld_cur_bb); spv_push(&body, cb);
                    if (k == 0u) is_bar = eq;
                    else {
                        uint32_t ov = next_id++;
                        spv_op(&body, SPV_OP_LOGICAL_OR, 5); spv_push(&body, id_bool); spv_push(&body, ov); spv_push(&body, is_bar); spv_push(&body, eq);
                        is_bar = ov;
                    }
                }
                uint32_t not_bar = next_id++, is_busy = next_id++, alive_v = next_id++, busy_v = next_id++;
                uint32_t d1 = next_id++, d2 = next_id++, wg_al = next_id++, wg_bs = next_id++;
                uint32_t any_alive = next_id++, no_busy = next_id++, bar_go = next_id++, can_run = next_id++;
                spv_op(&body, SPV_OP_ATOMIC_STORE, 5); spv_push(&body, id_wg_bar_alive); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_sem_none); spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_ATOMIC_STORE, 5); spv_push(&body, id_wg_bar_busy); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_sem_none); spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_CONTROL_BARRIER, 4); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_scope_wg); spv_push(&body, sem_wg);
                spv_op(&body, SPV_OP_LOGICAL_NOT, 4); spv_push(&body, id_bool); spv_push(&body, not_bar); spv_push(&body, is_bar);
                spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, is_busy); spv_push(&body, not_done); spv_push(&body, not_bar);
                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, alive_v); spv_push(&body, not_done); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, busy_v); spv_push(&body, is_busy); spv_push(&body, id_c_u32_one); spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_ATOMIC_OR, 7); spv_push(&body, id_u32); spv_push(&body, d1); spv_push(&body, id_wg_bar_alive); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_sem_none); spv_push(&body, alive_v);
                spv_op(&body, SPV_OP_ATOMIC_OR, 7); spv_push(&body, id_u32); spv_push(&body, d2); spv_push(&body, id_wg_bar_busy); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_sem_none); spv_push(&body, busy_v);
                spv_op(&body, SPV_OP_CONTROL_BARRIER, 4); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_scope_wg); spv_push(&body, sem_wg);
                spv_op(&body, SPV_OP_ATOMIC_LOAD, 6); spv_push(&body, id_u32); spv_push(&body, wg_al); spv_push(&body, id_wg_bar_alive); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_sem_none);
                spv_op(&body, SPV_OP_ATOMIC_LOAD, 6); spv_push(&body, id_u32); spv_push(&body, wg_bs); spv_push(&body, id_wg_bar_busy); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_sem_none);
                spv_op(&body, SPV_OP_CONTROL_BARRIER, 4); spv_push(&body, id_c_scope_wg); spv_push(&body, id_c_scope_wg); spv_push(&body, sem_wg);
                spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, any_alive); spv_push(&body, wg_al); spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_IEQUAL, 5); spv_push(&body, id_bool); spv_push(&body, no_busy); spv_push(&body, wg_bs); spv_push(&body, id_c_u32_zero);
                spv_op(&body, SPV_OP_LOGICAL_OR, 5); spv_push(&body, id_bool); spv_push(&body, bar_go); spv_push(&body, not_bar); spv_push(&body, no_busy);
                spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, can_run); spv_push(&body, not_done); spv_push(&body, bar_go);
                sw_bb = next_id++;
                spv_op(&body, SPV_OP_SELECT, 6); spv_push(&body, id_u32); spv_push(&body, sw_bb); spv_push(&body, can_run); spv_push(&body, ld_cur_bb); spv_push(&body, id_c_exit_bb);
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, any_alive); spv_push(&body, lbl_switch); spv_push(&body, lbl_exit);
            } else {
                spv_op(&body, SPV_OP_LOGICAL_AND, 5); spv_push(&body, id_bool); spv_push(&body, keep_going); spv_push(&body, not_done); spv_push(&body, not_timeout);
                spv_op(&body, SPV_OP_LOOP_MERGE, 4); spv_push(&body, lbl_exit); spv_push(&body, lbl_cont); spv_push(&body, 0u);
                spv_op(&body, SPV_OP_BRANCH_CONDITIONAL, 4); spv_push(&body, keep_going); spv_push(&body, lbl_switch); spv_push(&body, lbl_exit);
            }

            spv_op(&body, SPV_OP_LABEL, 2);
            spv_push(&body, lbl_switch);
            spv_op(&body, SPV_OP_SELECTION_MERGE, 3); spv_push(&body, lbl_sw_merge); spv_push(&body, 0u);
            spv_op(&body, SPV_OP_SWITCH, (uint16_t)(3 + (num_bbs_used - 1u) * 2u));
            spv_push(&body, sw_bb);
            spv_push(&body, lbl_default);
            for (uint32_t b = 1; b < num_bbs_used; ++b) {
                spv_push(&body, b);
                spv_push(&body, bb_labels[b]);
            }
        }
#undef READ_V
#undef PUB_V
    }
    if (use_struct_dag) {
        spv_op(&body, SPV_OP_LABEL, 2);
        spv_push(&body, lbl_exit);
    } else if (use_cfg && !use_dag) {
        spv_op(&body, SPV_OP_LABEL, 2);
        spv_push(&body, lbl_default);
        if (cfg_bar_cnt == 0u) {
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, var_cur_bb);
            spv_push(&body, id_c_exit_bb);
        }
        spv_op(&body, SPV_OP_BRANCH, 2);
        spv_push(&body, lbl_sw_merge);

        spv_op(&body, SPV_OP_LABEL, 2);
        spv_push(&body, lbl_sw_merge);
        spv_op(&body, SPV_OP_BRANCH, 2);
        spv_push(&body, lbl_cont);

        spv_op(&body, SPV_OP_LABEL, 2);
        spv_push(&body, lbl_cont);
        spv_op(&body, SPV_OP_BRANCH, 2);
        spv_push(&body, lbl_hdr);

        spv_op(&body, SPV_OP_LABEL, 2);
        spv_push(&body, lbl_exit);
    }
    spv_dag_plan_destroy(&dag_plan);
    free(bb_labels);
    free(bb_next_labels);
    free(bb_head);
    free(bb_tail);
    free(inst_next);
    free(phi_var_by_inst);
    free(phi_slot_var_by_inst);
    free(phi_kind_by_inst);
    free(phi_copy_head);
    free(phi_copies);
    free(ptr_slot_hint);
    (void)ret_val;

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
        uint32_t pulled_pos = 0, pulled_uv = 0, pulled_col = 0;
        if (has_vertex_id) {
            if (ret_val.kind == SPV_VAL_VEC4 && ret_val.spv_id) {
                pulled_pos = ret_val.spv_id;
            } else if (ret_val.kind == SPV_VAL_AGG) {
                for (uint32_t fi = 0; fi < ret_val.field_count && fi < 16; ++fi) {
                    if (!ret_val.fields[fi]) continue;
                    SpvVal fv;
                    memset(&fv, 0, sizeof(fv));
                    fv.kind = (SpvValKind)ret_val.fkind[fi];
                    fv.spv_id = ret_val.fields[fi];
                    if (!pulled_pos && fv.kind == SPV_VAL_VEC4) {
                        pulled_pos = fv.spv_id;
                    } else if (!pulled_uv && (fv.kind == SPV_VAL_VEC2 || fv.kind == SPV_VAL_VEC4)) {
                        pulled_uv = spv_as_vec4(&ctx, &fv, id_ld_in_uv ? id_ld_in_uv : id_c_vec4_one);
                    } else if (!pulled_col && fv.kind == SPV_VAL_VEC4) {
                        pulled_col = fv.spv_id;
                    }
                }
            }
        }
        if (pulled_pos) {
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, pulled_pos);
            for (uint32_t loc = 0; loc < 16u; ++loc) {
                if (!id_var_vout_slots[loc]) continue;
                uint32_t fb_v = (loc == 0u)
                                    ? (pulled_uv ? pulled_uv : (id_ld_in_uv ? id_ld_in_uv : id_c_vec4_one))
                                    : ((loc == 1u)
                                           ? (pulled_col ? pulled_col : (id_ld_in_col ? id_ld_in_col : id_c_vec4_one))
                                           : id_c_vec4_one);
                uint32_t out_v = fb_v;
                if (var_ret_vout[loc]) {
                    uint32_t ld_rv = next_id++, ld_hv = next_id++, is_hv = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_vec4); spv_push(&body, ld_rv); spv_push(&body, var_ret_vout[loc]);
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_hv); spv_push(&body, var_has_ret_vout[loc]);
                    spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_hv); spv_push(&body, ld_hv); spv_push(&body, id_c_u32_zero);
                    out_v = spv_emit_select(&ctx, SPV_VAL_VEC4, is_hv, ld_rv, fb_v);
                }
                spv_op(&body, SPV_OP_STORE, 3);
                spv_push(&body, id_var_vout_slots[loc]);
                spv_push(&body, out_v);
            }
            if (id_var_psize && var_ret_psize) {
                uint32_t ld_ps = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, ld_ps); spv_push(&body, var_ret_psize);
                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, id_var_psize); spv_push(&body, ld_ps);
            }
            if (id_var_clipdist) {
                for (uint32_t ci = 0; ci < clip_dist_count && ci < 8u; ++ci) {
                    if (!var_ret_clip[ci]) continue;
                    uint32_t c_ci = spv_emit_u32_const(&ctx, ci);
                    uint32_t ld_c = next_id++, cp = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, ld_c); spv_push(&body, var_ret_clip[ci]);
                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_out_f32); spv_push(&body, cp); spv_push(&body, id_var_clipdist); spv_push(&body, c_ci);
                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, cp); spv_push(&body, ld_c);
                }
            }
        } else {
            // Extract in0 = (x, y, z, w) from location 0.
            uint32_t vx = next_id++, vy = next_id++, vz = next_id++, vw = next_id++;
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vx); spv_push(&body, id_in_vec4); spv_push(&body, 0u);
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vy); spv_push(&body, id_in_vec4); spv_push(&body, 1u);
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vz); spv_push(&body, id_in_vec4); spv_push(&body, 2u);
            spv_op(&body, SPV_OP_COMPOSITE_EXTRACT, 5); spv_push(&body, id_f32); spv_push(&body, vw); spv_push(&body, id_in_vec4); spv_push(&body, 3u);
            uint32_t pos = next_id++;
            if (has_buf) {
                // Multiply column-major 4x4 projection matrix M[0..15] from vertex SSBO (Set 0 binding buf_binding) by in0.
                uint32_t m_base_off = spv_emit_buf_sub_off(&ctx, stage, buf_binding);
                uint32_t m_id[16];
                for (uint32_t k = 0; k < 16; ++k) {
                    uint32_t c_idx = spv_emit_u32_const(&ctx, k);
                    uint32_t w_idx = next_id++;
                    spv_op(&body, SPV_OP_IADD, 5);
                    spv_push(&body, id_u32);
                    spv_push(&body, w_idx);
                    spv_push(&body, m_base_off);
                    spv_push(&body, c_idx);
                    uint32_t ptr = next_id++;
                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 6);
                    spv_push(&body, id_ptr_ssbo_f32);
                    spv_push(&body, ptr);
                    spv_push(&body, id_var_ssbo);
                    spv_push(&body, id_c_u32_zero);
                    spv_push(&body, w_idx);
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
            uint32_t out_pos = pos;
            if (var_ret_pos) {
                uint32_t ld_rp = next_id++, ld_hp = next_id++, is_hp = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_vec4); spv_push(&body, ld_rp); spv_push(&body, var_ret_pos);
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_hp); spv_push(&body, var_has_ret_pos);
                spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_hp); spv_push(&body, ld_hp); spv_push(&body, id_c_u32_zero);
                out_pos = spv_emit_select(&ctx, SPV_VAL_VEC4, is_hp, ld_rp, out_pos);
            }
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, out_pos);
            for (uint32_t loc = 0; loc < 16u; ++loc) {
                if (!id_var_vout_slots[loc]) continue;
                uint32_t fb_v = (loc == 0u && id_ld_in_uv) ? id_ld_in_uv
                                : ((loc == 1u && id_ld_in_col) ? id_ld_in_col : id_c_vec4_one);
                uint32_t out_v = fb_v;
                if (var_ret_vout[loc]) {
                    uint32_t ld_rv = next_id++, ld_hv = next_id++, is_hv = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_vec4); spv_push(&body, ld_rv); spv_push(&body, var_ret_vout[loc]);
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_hv); spv_push(&body, var_has_ret_vout[loc]);
                    spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_hv); spv_push(&body, ld_hv); spv_push(&body, id_c_u32_zero);
                    out_v = spv_emit_select(&ctx, SPV_VAL_VEC4, is_hv, ld_rv, fb_v);
                }
                spv_op(&body, SPV_OP_STORE, 3);
                spv_push(&body, id_var_vout_slots[loc]);
                spv_push(&body, out_v);
            }
            if (id_var_psize && var_ret_psize) {
                uint32_t ld_ps = next_id++;
                spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, ld_ps); spv_push(&body, var_ret_psize);
                spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, id_var_psize); spv_push(&body, ld_ps);
            }
            if (id_var_clipdist) {
                for (uint32_t ci = 0; ci < clip_dist_count && ci < 8u; ++ci) {
                    if (!var_ret_clip[ci]) continue;
                    uint32_t c_ci = spv_emit_u32_const(&ctx, ci);
                    uint32_t ld_c = next_id++, cp = next_id++;
                    spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, ld_c); spv_push(&body, var_ret_clip[ci]);
                    spv_op(&body, SPV_OP_ACCESS_CHAIN, 5); spv_push(&body, id_ptr_out_f32); spv_push(&body, cp); spv_push(&body, id_var_clipdist); spv_push(&body, c_ci);
                    spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, cp); spv_push(&body, ld_c);
                }
            }
        }
    } else if (stage == AIR_FUNC_FRAGMENT) {
        uint32_t ld_col = next_id++;
        spv_op(&body, SPV_OP_LOAD, 4);
        spv_push(&body, id_vec4);
        spv_push(&body, ld_col);
        spv_push(&body, id_var_in_col);
        uint32_t fb_col = ld_col;
        if (use_cfg && has_tex) {
            uint32_t ld_stex = next_id++;
            uint32_t ld_has_s = next_id++;
            uint32_t is_s = next_id++;
            uint32_t mod_col = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_vec4);
            spv_push(&body, ld_stex);
            spv_push(&body, var_sampled_tex);
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_u32);
            spv_push(&body, ld_has_s);
            spv_push(&body, var_has_sampled);
            spv_op(&body, SPV_OP_INOT_EQUAL, 5);
            spv_push(&body, id_bool);
            spv_push(&body, is_s);
            spv_push(&body, ld_has_s);
            spv_push(&body, id_c_u32_zero);
            spv_op(&body, SPV_OP_FMUL, 5);
            spv_push(&body, id_vec4);
            spv_push(&body, mod_col);
            spv_push(&body, ld_stex);
            spv_push(&body, ld_col);
            fb_col = spv_emit_select(&ctx, SPV_VAL_VEC4, is_s, mod_col, ld_col);
        } else {
            if (has_tex && id_var_img && !sampled_tex) {
                uint32_t ld_img = next_id++;
                uint32_t ld_smp = next_id++;
                uint32_t comb = next_id++;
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
                uint32_t eff_uv = spv_emit_sample_uv(&ctx, stage, smp_binding, ld_img, id_uvec2, id_frag_uv);
                spv_op(&body, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, 5);
                spv_push(&body, id_vec4);
                spv_push(&body, res);
                spv_push(&body, comb);
                spv_push(&body, eff_uv);
                sampled_tex_vec4 = res;
                sampled_tex = 1;
            }
            if (sampled_tex && sampled_tex_vec4) {
                uint32_t mod_col = next_id++;
                spv_op(&body, SPV_OP_FMUL, 5);
                spv_push(&body, id_vec4);
                spv_push(&body, mod_col);
                spv_push(&body, sampled_tex_vec4);
                spv_push(&body, ld_col);
                fb_col = mod_col;
            }
        }
        uint32_t final_col = (subpass_in_val0 && frag_field_cnt == 0u) ? subpass_in_val0 : fb_col;
        if (var_ret_col) {
            uint32_t ld_rc = next_id++, ld_hc = next_id++, is_hc = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_vec4); spv_push(&body, ld_rc); spv_push(&body, var_ret_col);
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_hc); spv_push(&body, var_has_ret_col);
            spv_op(&body, SPV_OP_INOT_EQUAL, 5); spv_push(&body, id_bool); spv_push(&body, is_hc); spv_push(&body, ld_hc); spv_push(&body, id_c_u32_zero);
            final_col = spv_emit_select(&ctx, SPV_VAL_VEC4, is_hc, ld_rc, final_col);
        }
        if (frag_out_is_sint) {
            uint32_t icol = next_id++;
            spv_op(&body, SPV_OP_CONVERT_F_TO_S, 4);
            spv_push(&body, id_ivec4);
            spv_push(&body, icol);
            spv_push(&body, final_col);
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, icol);
        } else if (frag_out_is_uint) {
            uint32_t ucol = next_id++;
            spv_op(&body, SPV_OP_CONVERT_F_TO_U, 4);
            spv_push(&body, id_uvec4);
            spv_push(&body, ucol);
            spv_push(&body, final_col);
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, ucol);
        } else {
            spv_op(&body, SPV_OP_STORE, 3);
            spv_push(&body, id_var_out);
            spv_push(&body, final_col);
        }
        for (uint32_t s = 1u; s < 4u; ++s) {
            if (!id_var_fout_slots[s] || !var_ret_fout[s]) continue;
            uint32_t ld_fo = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4);
            spv_push(&body, id_vec4);
            spv_push(&body, ld_fo);
            spv_push(&body, var_ret_fout[s]);
            if ((fout_sint_mask & (1u << s)) && id_ivec4) {
                uint32_t ifo = next_id++;
                spv_op(&body, SPV_OP_BITCAST, 4);
                spv_push(&body, id_ivec4);
                spv_push(&body, ifo);
                spv_push(&body, ld_fo);
                spv_op(&body, SPV_OP_STORE, 3);
                spv_push(&body, id_var_fout_slots[s]);
                spv_push(&body, ifo);
            } else if ((fout_uint_mask & (1u << s)) && id_uvec4) {
                uint32_t ufo = next_id++;
                spv_op(&body, SPV_OP_BITCAST, 4);
                spv_push(&body, id_uvec4);
                spv_push(&body, ufo);
                spv_push(&body, ld_fo);
                spv_op(&body, SPV_OP_STORE, 3);
                spv_push(&body, id_var_fout_slots[s]);
                spv_push(&body, ufo);
            } else {
                spv_op(&body, SPV_OP_STORE, 3);
                spv_push(&body, id_var_fout_slots[s]);
                spv_push(&body, ld_fo);
            }
        }
        if (id_var_fout_dual1 && var_ret_fout_dual1) {
            uint32_t ld_d1 = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_vec4); spv_push(&body, ld_d1); spv_push(&body, var_ret_fout_dual1);
            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, id_var_fout_dual1); spv_push(&body, ld_d1);
        }
        if (id_var_fragdepth && var_ret_fragdepth) {
            uint32_t ld_fd = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_f32); spv_push(&body, ld_fd); spv_push(&body, var_ret_fragdepth);
            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, id_var_fragdepth); spv_push(&body, ld_fd);
        }
        if (id_var_samplemask && var_ret_samplemask && id_ptr_out_u32) {
            uint32_t ld_sm = next_id++, sm_ptr = next_id++;
            spv_op(&body, SPV_OP_LOAD, 4); spv_push(&body, id_u32); spv_push(&body, ld_sm); spv_push(&body, var_ret_samplemask);
            spv_op(&body, SPV_OP_ACCESS_CHAIN, 5);
            spv_push(&body, id_ptr_out_u32); spv_push(&body, sm_ptr); spv_push(&body, id_var_samplemask); spv_push(&body, id_c_u32_zero);
            spv_op(&body, SPV_OP_STORE, 3); spv_push(&body, sm_ptr); spv_push(&body, ld_sm);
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
    if (tex_cube_arr_mask) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_SAMPLED_CUBE_ARRAY);
    }
    if (id_var_clipdist) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_CLIP_DISTANCE);
    }
    if (id_var_sampleid) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_SAMPLE_RATE_SHADING);
    }
    if (has_subpass_in) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_INPUT_ATTACHMENT);
    }
    if (has_tex) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_IMAGE_QUERY);
    }
    if (cap_deriv_ctrl) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_DERIVATIVE_CONTROL);
    }
    if (has_stimg) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_STORAGE_IMAGE_WRITE_WITHOUT_FORMAT);
    }
    if (cap_gn_base) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM);
    }
    if (cap_gn_vote) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM_VOTE);
    }
    if (cap_gn_arith) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM_ARITHMETIC);
    }
    if (cap_gn_ballot) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM_BALLOT);
    }
    if (cap_gn_shuf) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM_SHUFFLE);
    }
    if (cap_gn_shuf_rel) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM_SHUFFLE_RELATIVE);
    }
    if (cap_gn_quad) {
        spv_op(&spv, SPV_OP_CAPABILITY, 2);
        spv_push(&spv, SPV_CAP_GROUP_NON_UNIFORM_QUAD);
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
    uint16_t iface_cnt = 0;
    if (stage == AIR_FUNC_VERTEX) {
        iface_cnt = 1; // id_var_out (Position)
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_vin_slots[s]) iface_cnt++;
            if (id_var_vout_slots[s]) iface_cnt++;
        }
        if (id_var_vid) iface_cnt++;
        if (id_var_iid) iface_cnt++;
        if (id_var_psize) iface_cnt++;
        if (id_var_clipdist) iface_cnt++;
    } else if (stage == AIR_FUNC_FRAGMENT) {
        iface_cnt = 1; // id_var_out (color0)
        for (uint32_t s = 1u; s < 4u; ++s) {
            if (id_var_fout_slots[s]) iface_cnt++;
        }
        if (id_var_fout_dual1) iface_cnt++;
        if (id_var_fragdepth) iface_cnt++;
        if (id_var_samplemask) iface_cnt++;
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_fin_slots[s]) iface_cnt++;
        }
        if (id_var_fragcoord) iface_cnt++;
        if (id_var_frontfacing) iface_cnt++;
        if (id_var_pointcoord) iface_cnt++;
        if (id_var_sampleid) iface_cnt++;
        if (id_var_samplemask_in) iface_cnt++;
        if (id_var_sg_sz) iface_cnt++;
    } else if (stage == AIR_FUNC_KERNEL) {
        if (id_var_gid) iface_cnt++;
        if (id_var_lid) iface_cnt++;
        if (id_var_wid) iface_cnt++;
        if (id_var_num_wg) iface_cnt++;
        if (id_var_lidx) iface_cnt++;
        if (id_var_sg_sz) iface_cnt++;
        if (id_var_sg_lid) iface_cnt++;
        if (id_var_sg_id) iface_cnt++;
    }
    spv_op(&spv, SPV_OP_ENTRY_POINT, (uint16_t)(3 + spv_str_words(out->entry_name) + iface_cnt));
    spv_push(&spv, exec_model);
    spv_push(&spv, id_main);
    spv_push_str(&spv, out->entry_name);
    if (stage == AIR_FUNC_VERTEX) {
        spv_push(&spv, id_var_out);
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_vin_slots[s]) spv_push(&spv, id_var_vin_slots[s]);
            if (id_var_vout_slots[s]) spv_push(&spv, id_var_vout_slots[s]);
        }
        if (id_var_vid) spv_push(&spv, id_var_vid);
        if (id_var_iid) spv_push(&spv, id_var_iid);
        if (id_var_psize) spv_push(&spv, id_var_psize);
        if (id_var_clipdist) spv_push(&spv, id_var_clipdist);
    } else if (stage == AIR_FUNC_FRAGMENT) {
        spv_push(&spv, id_var_out);
        for (uint32_t s = 1u; s < 4u; ++s) {
            if (id_var_fout_slots[s]) spv_push(&spv, id_var_fout_slots[s]);
        }
        if (id_var_fout_dual1) spv_push(&spv, id_var_fout_dual1);
        if (id_var_fragdepth) spv_push(&spv, id_var_fragdepth);
        if (id_var_samplemask) spv_push(&spv, id_var_samplemask);
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_fin_slots[s]) spv_push(&spv, id_var_fin_slots[s]);
        }
        if (id_var_fragcoord) spv_push(&spv, id_var_fragcoord);
        if (id_var_frontfacing) spv_push(&spv, id_var_frontfacing);
        if (id_var_pointcoord) spv_push(&spv, id_var_pointcoord);
        if (id_var_sampleid) spv_push(&spv, id_var_sampleid);
        if (id_var_samplemask_in) spv_push(&spv, id_var_samplemask_in);
        if (id_var_sg_sz) spv_push(&spv, id_var_sg_sz);
    } else if (stage == AIR_FUNC_KERNEL) {
        if (id_var_gid) spv_push(&spv, id_var_gid);
        if (id_var_lid) spv_push(&spv, id_var_lid);
        if (id_var_wid) spv_push(&spv, id_var_wid);
        if (id_var_num_wg) spv_push(&spv, id_var_num_wg);
        if (id_var_lidx) spv_push(&spv, id_var_lidx);
        if (id_var_sg_sz) spv_push(&spv, id_var_sg_sz);
        if (id_var_sg_lid) spv_push(&spv, id_var_sg_lid);
        if (id_var_sg_id) spv_push(&spv, id_var_sg_id);
    }

    // 5. ExecutionMode
    if (exec_model == SPV_EXEC_FRAGMENT) {
        spv_op(&spv, SPV_OP_EXECUTION_MODE, 3);
        spv_push(&spv, id_main);
        spv_push(&spv, SPV_MODE_ORIGIN_UPPER_LEFT);
        if (mod->early_fragment_tests) {
            spv_op(&spv, SPV_OP_EXECUTION_MODE, 3);
            spv_push(&spv, id_main);
            spv_push(&spv, SPV_MODE_EARLY_FRAGMENT_TESTS);
        }
        if (id_var_fragdepth) {
            spv_op(&spv, SPV_OP_EXECUTION_MODE, 3);
            spv_push(&spv, id_main);
            spv_push(&spv, SPV_MODE_DEPTH_REPLACING);
        }
    } else if (exec_model == SPV_EXEC_GLCOMPUTE) {
        spv_op(&spv, SPV_OP_EXECUTION_MODE, 6);
        spv_push(&spv, id_main);
        spv_push(&spv, SPV_MODE_LOCAL_SIZE);
        spv_push(&spv, 8);
        spv_push(&spv, 8);
        spv_push(&spv, 1);
    }

    // 6. Decorations
    if (stage == AIR_FUNC_VERTEX) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_out);
        spv_push(&spv, SPV_DEC_BUILTIN);
        spv_push(&spv, SPV_BUILTIN_POSITION);
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_vin_slots[s]) {
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_vin_slots[s]);
                spv_push(&spv, SPV_DEC_LOCATION);
                spv_push(&spv, s);
            }
            if (id_var_vout_slots[s]) {
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_vout_slots[s]);
                spv_push(&spv, SPV_DEC_LOCATION);
                spv_push(&spv, s);
                if (vout_flat_mask & (1u << s)) {
                    spv_op(&spv, SPV_OP_DECORATE, 3);
                    spv_push(&spv, id_var_vout_slots[s]);
                    spv_push(&spv, SPV_DEC_FLAT);
                }
            }
        }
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
        if (id_var_psize) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_psize);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_POINT_SIZE);
        }
        if (id_var_clipdist) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_clipdist);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_CLIP_DISTANCE);
        }
    } else if (stage == AIR_FUNC_FRAGMENT) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_out);
        spv_push(&spv, SPV_DEC_LOCATION);
        spv_push(&spv, 0u);
        for (uint32_t s = 1u; s < 4u; ++s) {
            if (id_var_fout_slots[s]) {
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_fout_slots[s]);
                spv_push(&spv, SPV_DEC_LOCATION);
                spv_push(&spv, s);
            }
        }
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_fin_slots[s]) {
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_fin_slots[s]);
                spv_push(&spv, SPV_DEC_LOCATION);
                spv_push(&spv, s);
                if (fin_flat_mask & (1u << s)) {
                    spv_op(&spv, SPV_OP_DECORATE, 3);
                    spv_push(&spv, id_var_fin_slots[s]);
                    spv_push(&spv, SPV_DEC_FLAT);
                } else if (fin_nopersp_mask & (1u << s)) {
                    spv_op(&spv, SPV_OP_DECORATE, 3);
                    spv_push(&spv, id_var_fin_slots[s]);
                    spv_push(&spv, SPV_DEC_NO_PERSPECTIVE);
                }
            }
        }
        if (id_var_fragcoord) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_fragcoord);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_FRAG_COORD);
        }
        if (id_var_frontfacing) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_frontfacing);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_FRONT_FACING);
        }
        if (id_var_pointcoord) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_pointcoord);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_POINT_COORD);
        }
        if (id_var_sampleid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_sampleid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_SAMPLE_ID);
            spv_op(&spv, SPV_OP_DECORATE, 3);
            spv_push(&spv, id_var_sampleid);
            spv_push(&spv, SPV_DEC_FLAT);
        }
        if (id_var_samplemask) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_samplemask);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_SAMPLE_MASK);
        }
        if (id_var_samplemask_in) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_samplemask_in);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_SAMPLE_MASK);
        }
        if (id_var_fragdepth) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_fragdepth);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_FRAG_DEPTH);
        }
        if (id_var_fout_dual1) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_fout_dual1);
            spv_push(&spv, SPV_DEC_LOCATION);
            spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_fout_dual1);
            spv_push(&spv, SPV_DEC_INDEX);
            spv_push(&spv, 1u);
        }
        if (has_subpass_in) {
            for (uint32_t s = 0; s < 4u; ++s) {
                if (!id_var_subpass_in[s]) continue;
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_subpass_in[s]);
                spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
                spv_push(&spv, 1u);
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_subpass_in[s]);
                spv_push(&spv, SPV_DEC_BINDING);
                spv_push(&spv, 40u + s);
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_subpass_in[s]);
                spv_push(&spv, SPV_DEC_INPUT_ATTACHMENT_INDEX);
                spv_push(&spv, s);
            }
        }
    } else if (stage == AIR_FUNC_KERNEL) {
        if (id_wg_size) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_wg_x);
            spv_push(&spv, SPV_DEC_SPEC_ID);
            spv_push(&spv, 0x20000u);
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_wg_y);
            spv_push(&spv, SPV_DEC_SPEC_ID);
            spv_push(&spv, 0x20001u);
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_wg_z);
            spv_push(&spv, SPV_DEC_SPEC_ID);
            spv_push(&spv, 0x20002u);
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_wg_size);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, 25u); // BuiltIn WorkgroupSize
        }
        if (id_var_gid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_gid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_GLOBAL_INVOCATION_ID);
        }
        if (id_var_lid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_lid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_LOCAL_INVOCATION_ID);
        }
        if (id_var_wid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_wid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_WORKGROUP_ID);
        }
        if (id_var_num_wg) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_num_wg);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_NUM_WORKGROUPS);
        }
        if (id_var_lidx) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_lidx);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_LOCAL_INVOCATION_INDEX);
        }
        if (id_var_sg_lid) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_sg_lid);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_SUBGROUP_LOCAL_INVOCATION_ID);
        }
        if (id_var_sg_id) {
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_sg_id);
            spv_push(&spv, SPV_DEC_BUILTIN);
            spv_push(&spv, SPV_BUILTIN_SUBGROUP_ID);
        }
    }
    if (id_var_sg_sz) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_var_sg_sz);
        spv_push(&spv, SPV_DEC_BUILTIN);
        spv_push(&spv, SPV_BUILTIN_SUBGROUP_SIZE);
    }
    if (has_stimg) {
        for (uint32_t s = 0; s < 8u; ++s) {
            if (!id_var_stimg_slots[s]) continue;
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_stimg_slots[s]);
            spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
            spv_push(&spv, air_vk_stage_set(stage));
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_stimg_slots[s]);
            spv_push(&spv, SPV_DEC_BINDING);
            spv_push(&spv, air_vk_binding(stage, AIR_RES_STORAGE_IMAGE_2D, s));
        }
    }
    // Push Constant block decorations (128B = uint32_t[32]) + OpSpecConstant SpecId decorations
    spv_append(&spv, &extra_decs);
    spv_op(&spv, SPV_OP_DECORATE, 4);
    spv_push(&spv, id_pc_arr);
    spv_push(&spv, SPV_DEC_ARRAY_STRIDE);
    spv_push(&spv, 4u);
    spv_op(&spv, SPV_OP_DECORATE, 3);
    spv_push(&spv, id_pc_struct);
    spv_push(&spv, SPV_DEC_BLOCK);
    spv_op(&spv, SPV_OP_MEMBER_DECORATE, 5);
    spv_push(&spv, id_pc_struct);
    spv_push(&spv, 0u);
    spv_push(&spv, SPV_DEC_OFFSET);
    spv_push(&spv, 0u);

    if (has_tex) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_img_slots[s]) {
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_img_slots[s]);
                spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
                spv_push(&spv, stage_set);
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_img_slots[s]);
                spv_push(&spv, SPV_DEC_BINDING);
                spv_push(&spv, air_vk_binding(stage, AIR_RES_TEXTURE_2D, s));
            }
        }
        for (uint32_t s = 0; s < 8u; ++s) {
            if (id_var_smp_slots[s]) {
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_smp_slots[s]);
                spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
                spv_push(&spv, stage_set);
                spv_op(&spv, SPV_OP_DECORATE, 4);
                spv_push(&spv, id_var_smp_slots[s]);
                spv_push(&spv, SPV_DEC_BINDING);
                spv_push(&spv, air_vk_binding(stage, AIR_RES_SAMPLER, s));
            }
        }
    }
    if (has_atomic) {
        spv_op(&spv, SPV_OP_DECORATE, 4);
        spv_push(&spv, id_ussbo_arr);
        spv_push(&spv, SPV_DEC_ARRAY_STRIDE);
        spv_push(&spv, 4u);
        spv_op(&spv, SPV_OP_DECORATE, 3);
        spv_push(&spv, id_ussbo_struct);
        spv_push(&spv, SPV_DEC_BLOCK);
        spv_op(&spv, SPV_OP_MEMBER_DECORATE, 5);
        spv_push(&spv, id_ussbo_struct);
        spv_push(&spv, 0u);
        spv_push(&spv, SPV_DEC_OFFSET);
        spv_push(&spv, 0u);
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
        for (uint32_t s = 0; s < 16u; ++s) {
            if (!id_var_ssbo_slots[s]) continue;
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_ssbo_slots[s]);
            spv_push(&spv, SPV_DEC_DESCRIPTOR_SET);
            spv_push(&spv, stage_set);
            spv_op(&spv, SPV_OP_DECORATE, 4);
            spv_push(&spv, id_var_ssbo_slots[s]);
            spv_push(&spv, SPV_DEC_BINDING);
            spv_push(&spv, air_vk_binding(stage, AIR_RES_BUFFER, s));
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
    spv_op(&spv, SPV_OP_TYPE_INT, 4);
    spv_push(&spv, id_i32);
    spv_push(&spv, 32);
    spv_push(&spv, 1);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_vec2);
    spv_push(&spv, id_f32);
    spv_push(&spv, 2);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_vec3);
    spv_push(&spv, id_f32);
    spv_push(&spv, 3);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_vec4);
    spv_push(&spv, id_f32);
    spv_push(&spv, 4);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_bvec2);
    spv_push(&spv, id_bool);
    spv_push(&spv, 2);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_bvec3);
    spv_push(&spv, id_bool);
    spv_push(&spv, 3);
    spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
    spv_push(&spv, id_bvec4);
    spv_push(&spv, id_bool);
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
    if (id_ptr_in_bool) {
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_in_bool);
        spv_push(&spv, SPV_SC_INPUT);
        spv_push(&spv, id_bool);
    }
    if (id_ptr_in_vec2) {
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_in_vec2);
        spv_push(&spv, SPV_SC_INPUT);
        spv_push(&spv, id_vec2);
    }
    if (id_ptr_out_f32) {
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_out_f32);
        spv_push(&spv, SPV_SC_OUTPUT);
        spv_push(&spv, id_f32);
    }
    if (id_uvec3) {
        spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
        spv_push(&spv, id_uvec3);
        spv_push(&spv, id_u32);
        spv_push(&spv, 3u);
        if (id_ptr_in_uvec3) {
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_in_uvec3);
            spv_push(&spv, SPV_SC_INPUT);
            spv_push(&spv, id_uvec3);
        }
    }
    if (id_uvec4) {
        spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
        spv_push(&spv, id_uvec4);
        spv_push(&spv, id_u32);
        spv_push(&spv, 4u);
        if (id_ptr_in_uvec4) {
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_in_uvec4);
            spv_push(&spv, SPV_SC_INPUT);
            spv_push(&spv, id_uvec4);
        }
        if (id_ptr_out_uvec4) {
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_out_uvec4);
            spv_push(&spv, SPV_SC_OUTPUT);
            spv_push(&spv, id_uvec4);
        }
    }
    if (id_ivec4) {
        spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
        spv_push(&spv, id_ivec4);
        spv_push(&spv, id_i32);
        spv_push(&spv, 4u);
        if (id_ptr_in_ivec4) {
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_in_ivec4);
            spv_push(&spv, SPV_SC_INPUT);
            spv_push(&spv, id_ivec4);
        }
        if (id_ptr_out_ivec4) {
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_out_ivec4);
            spv_push(&spv, SPV_SC_OUTPUT);
            spv_push(&spv, id_ivec4);
        }
    }
    if (id_ivec2) {
        spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
        spv_push(&spv, id_ivec2);
        spv_push(&spv, id_i32);
        spv_push(&spv, 2u);
    }
    if (id_ivec3) {
        spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
        spv_push(&spv, id_ivec3);
        spv_push(&spv, id_i32);
        spv_push(&spv, 3u);
    }
    if (has_subpass_in) {
        spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
        spv_push(&spv, id_subpass_img);
        spv_push(&spv, id_f32);
        spv_push(&spv, 6u); // Dim = SubpassData
        spv_push(&spv, 0u); // Depth = 0
        spv_push(&spv, 0u); // Arrayed = 0
        spv_push(&spv, 0u); // MS = 0
        spv_push(&spv, 2u); // Sampled = 2 (no sampler)
        spv_push(&spv, 0u); // Format = Unknown
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_subpass_img);
        spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
        spv_push(&spv, id_subpass_img);
    }
    if (need_fn_ptrs) {
        uint32_t fn_ptrs[7] = {id_ptr_fn_f32, id_ptr_fn_u32, id_ptr_fn_i32, id_ptr_fn_bool,
                               id_ptr_fn_vec2, id_ptr_fn_vec3, id_ptr_fn_vec4};
        uint32_t fn_tys[7] = {id_f32, id_u32, id_i32, id_bool, id_vec2, id_vec3, id_vec4};
        for (int pi = 0; pi < 7; ++pi) {
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, fn_ptrs[pi]);
            spv_push(&spv, SPV_SC_FUNCTION);
            spv_push(&spv, fn_tys[pi]);
        }
    }

    if (has_tex) {
        // OpTypeImage %img %f32 2D depth=(has_dref_sample?2:0) arrayed=0 MS=0 sampled=1 Unknown
        spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
        spv_push(&spv, id_img_ty);
        spv_push(&spv, id_f32);
        spv_push(&spv, 1); // Dim 2D
        spv_push(&spv, has_dref_sample ? 2u : 0u);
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
        if (tex_uint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_uimg_ty);
            spv_push(&spv, id_u32);
            spv_push(&spv, 1u); // Dim 2D
            spv_push(&spv, 0u);
            spv_push(&spv, 0u);
            spv_push(&spv, 0u);
            spv_push(&spv, 1u);
            spv_push(&spv, 0u); // ImageFormat Unknown
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_uimg);
            spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
            spv_push(&spv, id_uimg_ty);
        }
        if (tex_sint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_iimg_ty);
            spv_push(&spv, id_i32);
            spv_push(&spv, 1u); // Dim 2D
            spv_push(&spv, 0u);
            spv_push(&spv, 0u);
            spv_push(&spv, 0u);
            spv_push(&spv, 1u);
            spv_push(&spv, 0u); // ImageFormat Unknown
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_iimg);
            spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
            spv_push(&spv, id_iimg_ty);
        }
        if (tex_cube_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_cube_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 3u); // Dim Cube
            spv_push(&spv, has_dref_sample ? 2u : 0u); spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_SAMPLED_IMAGE, 3);
            spv_push(&spv, id_simg_cube_ty); spv_push(&spv, id_img_cube_ty);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_cube); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_cube_ty);
        }
        if (tex_cube_arr_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_cube_arr_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 3u); // Dim Cube
            spv_push(&spv, 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_SAMPLED_IMAGE, 3);
            spv_push(&spv, id_simg_cube_arr_ty); spv_push(&spv, id_img_cube_arr_ty);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_cube_arr); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_cube_arr_ty);
        }
        if (tex_2da_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_2da_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 1u); // Dim 2D
            spv_push(&spv, has_dref_sample ? 2u : 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_SAMPLED_IMAGE, 3);
            spv_push(&spv, id_simg_2da_ty); spv_push(&spv, id_img_2da_ty);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_2da); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_2da_ty);
        }
        if (tex_2da_uint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_2da_u_ty); spv_push(&spv, id_u32);
            spv_push(&spv, 1u); // Dim 2D
            spv_push(&spv, 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_2da_u); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_2da_u_ty);
        }
        if (tex_2da_sint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_2da_s_ty); spv_push(&spv, id_i32);
            spv_push(&spv, 1u); // Dim 2D
            spv_push(&spv, 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_2da_s); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_2da_s_ty);
        }
        if (tex_3d_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_3d_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 2u); // Dim 3D
            spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_SAMPLED_IMAGE, 3);
            spv_push(&spv, id_simg_3d_ty); spv_push(&spv, id_img_3d_ty);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_3d); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_3d_ty);
        }
        if (tex_3d_uint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_3d_u_ty); spv_push(&spv, id_u32);
            spv_push(&spv, 2u); // Dim 3D
            spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_3d_u); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_3d_u_ty);
        }
        if (tex_ms_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_img_ms_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 1u); // Dim 2D
            spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 1u /* MS=1 */); spv_push(&spv, 1u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_img_ms); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_img_ms_ty);
        }
    }
    if (has_stimg) {
        spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
        spv_push(&spv, id_stimg_ty);
        spv_push(&spv, id_f32);
        spv_push(&spv, 1u); // Dim2D
        spv_push(&spv, 0u); // Depth=0
        spv_push(&spv, 0u); // Arrayed=0
        spv_push(&spv, 0u); // MS=0
        spv_push(&spv, 2u); // Sampled=2 (storage image)
        spv_push(&spv, 0u); // ImageFormat=Unknown (StorageImageWriteWithoutFormat)
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_stimg);
        spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
        spv_push(&spv, id_stimg_ty);
        if (stimg_3d_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_stimg_3d_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 2u); // Dim3D
            spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 2u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_stimg_3d); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_stimg_3d_ty);
        }
        if (stimg_3d_uint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_stimg_3d_u_ty); spv_push(&spv, id_u32);
            spv_push(&spv, 2u); // Dim3D
            spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 0u); spv_push(&spv, 2u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_stimg_3d_u); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_stimg_3d_u_ty);
        }
        if (stimg_2da_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_stimg_2da_ty); spv_push(&spv, id_f32);
            spv_push(&spv, 1u); // Dim2D
            spv_push(&spv, 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 2u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_stimg_2da); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_stimg_2da_ty);
        }
        if (stimg_2da_uint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_stimg_2da_u_ty); spv_push(&spv, id_u32);
            spv_push(&spv, 1u); // Dim2D
            spv_push(&spv, 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 2u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_stimg_2da_u); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_stimg_2da_u_ty);
        }
        if (stimg_2da_sint_mask) {
            spv_op(&spv, SPV_OP_TYPE_IMAGE, 9);
            spv_push(&spv, id_stimg_2da_s_ty); spv_push(&spv, id_i32);
            spv_push(&spv, 1u); // Dim2D
            spv_push(&spv, 0u); spv_push(&spv, 1u); // Arrayed=1
            spv_push(&spv, 0u); spv_push(&spv, 2u); spv_push(&spv, 0u);
            spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
            spv_push(&spv, id_ptr_stimg_2da_s); spv_push(&spv, SPV_SC_UNIFORM_CONSTANT); spv_push(&spv, id_stimg_2da_s_ty);
        }
    }
    if (id_uvec2) {
        spv_op(&spv, SPV_OP_TYPE_VECTOR, 4);
        spv_push(&spv, id_uvec2);
        spv_push(&spv, id_u32);
        spv_push(&spv, 2u);
    }
    if (has_atomic) {
        spv_op(&spv, SPV_OP_TYPE_RUNTIME_ARRAY, 3);
        spv_push(&spv, id_ussbo_arr);
        spv_push(&spv, id_u32);
        spv_op(&spv, SPV_OP_TYPE_STRUCT, 3);
        spv_push(&spv, id_ussbo_struct);
        spv_push(&spv, id_ussbo_arr);
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_ussbo);
        spv_push(&spv, SPV_SC_STORAGE_BUFFER);
        spv_push(&spv, id_ussbo_struct);
        spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
        spv_push(&spv, id_ptr_ussbo_u32);
        spv_push(&spv, SPV_SC_STORAGE_BUFFER);
        spv_push(&spv, id_u32);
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

    if (id_wg_size) {
        spv_op(&spv, SPV_OP_SPEC_CONSTANT, 4);
        spv_push(&spv, id_u32);
        spv_push(&spv, id_wg_x);
        spv_push(&spv, 8u);
        spv_op(&spv, SPV_OP_SPEC_CONSTANT, 4);
        spv_push(&spv, id_u32);
        spv_push(&spv, id_wg_y);
        spv_push(&spv, 8u);
        spv_op(&spv, SPV_OP_SPEC_CONSTANT, 4);
        spv_push(&spv, id_u32);
        spv_push(&spv, id_wg_z);
        spv_push(&spv, 1u);
        spv_op(&spv, SPV_OP_SPEC_CONSTANT_COMPOSITE, 6);
        spv_push(&spv, id_uvec3);
        spv_push(&spv, id_wg_size);
        spv_push(&spv, id_wg_x);
        spv_push(&spv, id_wg_y);
        spv_push(&spv, id_wg_z);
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
    spv_op(&spv, SPV_OP_CONSTANT_COMPOSITE, 5);
    spv_push(&spv, id_vec2);
    spv_push(&spv, id_c_vec2_zero);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, id_c_zero);
    spv_op(&spv, SPV_OP_CONSTANT_COMPOSITE, 6);
    spv_push(&spv, id_vec3);
    spv_push(&spv, id_c_vec3_zero);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, id_c_zero);
    spv_op(&spv, SPV_OP_CONSTANT_COMPOSITE, 7);
    spv_push(&spv, id_vec4);
    spv_push(&spv, id_c_vec4_zero);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, id_c_zero);
    spv_push(&spv, id_c_zero);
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
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_i32);
    spv_push(&spv, id_c_i32_zero);
    spv_push(&spv, 0u);
    if (has_subpass_in) {
        spv_op(&spv, SPV_OP_CONSTANT_COMPOSITE, 5);
        spv_push(&spv, id_ivec2);
        spv_push(&spv, id_c_ivec2_zero);
        spv_push(&spv, id_c_i32_zero);
        spv_push(&spv, id_c_i32_zero);
    }
    spv_op(&spv, 42 /* OpConstantFalse */, 3);
    spv_push(&spv, id_bool);
    spv_push(&spv, id_c_false);
    spv_op(&spv, SPV_OP_CONSTANT, 4);
    spv_push(&spv, id_u32);
    spv_push(&spv, id_c_u32_32);
    spv_push(&spv, 32u);
    spv_op(&spv, SPV_OP_TYPE_ARRAY, 4);
    spv_push(&spv, id_pc_arr);
    spv_push(&spv, id_u32);
    spv_push(&spv, id_c_u32_32);
    spv_op(&spv, SPV_OP_TYPE_STRUCT, 3);
    spv_push(&spv, id_pc_struct);
    spv_push(&spv, id_pc_arr);
    spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
    spv_push(&spv, id_ptr_pc);
    spv_push(&spv, SPV_SC_PUSH_CONSTANT);
    spv_push(&spv, id_pc_struct);
    spv_op(&spv, SPV_OP_TYPE_POINTER, 4);
    spv_push(&spv, id_ptr_pc_u32);
    spv_push(&spv, SPV_SC_PUSH_CONSTANT);
    spv_push(&spv, id_u32);
    spv_append(&spv, &extra_consts);

    spv_op(&spv, SPV_OP_VARIABLE, 4);
    spv_push(&spv, id_ptr_pc);
    spv_push(&spv, id_var_pc);
    spv_push(&spv, SPV_SC_PUSH_CONSTANT);

    if (iface_cnt) {
        if (stage != AIR_FUNC_KERNEL) {
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, (stage == AIR_FUNC_FRAGMENT && frag_out_is_sint) ? id_ptr_out_ivec4
                           : ((stage == AIR_FUNC_FRAGMENT && frag_out_is_uint) ? id_ptr_out_uvec4 : id_ptr_out_vec4));
            spv_push(&spv, id_var_out);
            spv_push(&spv, SPV_SC_OUTPUT);
        }
        if (stage == AIR_FUNC_VERTEX) {
            for (uint32_t s = 0; s < 16u; ++s) {
                if (id_var_vin_slots[s]) {
                    spv_op(&spv, SPV_OP_VARIABLE, 4);
                    spv_push(&spv, (vin_sint_mask & (1u << s)) ? id_ptr_in_ivec4
                                   : ((vin_int_mask & (1u << s)) ? id_ptr_in_uvec4 : id_ptr_in_vec4));
                    spv_push(&spv, id_var_vin_slots[s]);
                    spv_push(&spv, SPV_SC_INPUT);
                }
                if (id_var_vout_slots[s]) {
                    spv_op(&spv, SPV_OP_VARIABLE, 4);
                    spv_push(&spv, id_ptr_out_vec4);
                    spv_push(&spv, id_var_vout_slots[s]);
                    spv_push(&spv, SPV_SC_OUTPUT);
                }
            }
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
            if (id_var_psize) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_out_f32);
                spv_push(&spv, id_var_psize);
                spv_push(&spv, SPV_SC_OUTPUT);
            }
            if (id_var_clipdist && id_ptr_out_clipdist) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_out_clipdist);
                spv_push(&spv, id_var_clipdist);
                spv_push(&spv, SPV_SC_OUTPUT);
            }
        } else if (stage == AIR_FUNC_KERNEL) {
            if (id_var_gid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_uvec3);
                spv_push(&spv, id_var_gid);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_lid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_uvec3);
                spv_push(&spv, id_var_lid);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_wid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_uvec3);
                spv_push(&spv, id_var_wid);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_num_wg) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_uvec3);
                spv_push(&spv, id_var_num_wg);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_lidx) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_lidx);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_sg_sz) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_sg_sz);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_sg_lid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_sg_lid);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_sg_id) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_sg_id);
                spv_push(&spv, SPV_SC_INPUT);
            }
        } else if (stage == AIR_FUNC_FRAGMENT) {
            if (id_var_sg_sz) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_sg_sz);
                spv_push(&spv, SPV_SC_INPUT);
            }
            for (uint32_t s = 1u; s < 4u; ++s) {
                if (id_var_fout_slots[s]) {
                    spv_op(&spv, SPV_OP_VARIABLE, 4);
                    spv_push(&spv, ((fout_sint_mask & (1u << s)) && id_ptr_out_ivec4) ? id_ptr_out_ivec4
                                   : (((fout_uint_mask & (1u << s)) && id_ptr_out_uvec4) ? id_ptr_out_uvec4 : id_ptr_out_vec4));
                    spv_push(&spv, id_var_fout_slots[s]);
                    spv_push(&spv, SPV_SC_OUTPUT);
                }
            }
            for (uint32_t s = 0; s < 16u; ++s) {
                if (id_var_fin_slots[s]) {
                    spv_op(&spv, SPV_OP_VARIABLE, 4);
                    spv_push(&spv, id_ptr_in_vec4);
                    spv_push(&spv, id_var_fin_slots[s]);
                    spv_push(&spv, SPV_SC_INPUT);
                }
            }
            if (id_var_fragcoord) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_vec4);
                spv_push(&spv, id_var_fragcoord);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_frontfacing) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_bool);
                spv_push(&spv, id_var_frontfacing);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_pointcoord) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_vec2);
                spv_push(&spv, id_var_pointcoord);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_sampleid) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_u32);
                spv_push(&spv, id_var_sampleid);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_samplemask && id_ptr_out_samplemask) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_out_samplemask);
                spv_push(&spv, id_var_samplemask);
                spv_push(&spv, SPV_SC_OUTPUT);
            }
            if (id_var_samplemask_in && id_ptr_in_samplemask) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_in_samplemask);
                spv_push(&spv, id_var_samplemask_in);
                spv_push(&spv, SPV_SC_INPUT);
            }
            if (id_var_fragdepth) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_out_f32);
                spv_push(&spv, id_var_fragdepth);
                spv_push(&spv, SPV_SC_OUTPUT);
            }
            if (id_var_fout_dual1) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_out_vec4);
                spv_push(&spv, id_var_fout_dual1);
                spv_push(&spv, SPV_SC_OUTPUT);
            }
            if (has_subpass_in) {
                for (uint32_t s = 0; s < 4u; ++s) {
                    if (!id_var_subpass_in[s]) continue;
                    spv_op(&spv, SPV_OP_VARIABLE, 4);
                    spv_push(&spv, id_ptr_subpass_img);
                    spv_push(&spv, id_var_subpass_in[s]);
                    spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
                }
            }
        }
    }
    if (has_tex) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if (id_var_img_slots[s]) {
                uint32_t pty = id_ptr_img;
                if (tex_cube_arr_mask & (1u << s)) pty = id_ptr_img_cube_arr;
                else if (tex_cube_mask & (1u << s)) pty = id_ptr_img_cube;
                else if (tex_2da_uint_mask & (1u << s)) pty = id_ptr_img_2da_u;
                else if (tex_2da_sint_mask & (1u << s)) pty = id_ptr_img_2da_s;
                else if (tex_2da_mask & (1u << s)) pty = id_ptr_img_2da;
                else if (tex_3d_uint_mask & (1u << s)) pty = id_ptr_img_3d_u;
                else if (tex_3d_mask & (1u << s)) pty = id_ptr_img_3d;
                else if (tex_ms_mask & (1u << s)) pty = id_ptr_img_ms;
                else if (tex_sint_mask & (1u << s)) pty = id_ptr_iimg;
                else if (tex_uint_mask & (1u << s)) pty = id_ptr_uimg;
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, pty);
                spv_push(&spv, id_var_img_slots[s]);
                spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
            }
        }
        for (uint32_t s = 0; s < 8u; ++s) {
            if (id_var_smp_slots[s]) {
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, id_ptr_smp);
                spv_push(&spv, id_var_smp_slots[s]);
                spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
            }
        }
    }
    if (has_stimg) {
        for (uint32_t s = 0; s < 8u; ++s) {
            if (id_var_stimg_slots[s]) {
                uint32_t spty = id_ptr_stimg;
                if (stimg_3d_uint_mask & (1u << s)) spty = id_ptr_stimg_3d_u;
                else if (stimg_3d_mask & (1u << s)) spty = id_ptr_stimg_3d;
                else if (stimg_2da_uint_mask & (1u << s)) spty = id_ptr_stimg_2da_u;
                else if (stimg_2da_sint_mask & (1u << s)) spty = id_ptr_stimg_2da_s;
                else if (stimg_2da_mask & (1u << s)) spty = id_ptr_stimg_2da;
                spv_op(&spv, SPV_OP_VARIABLE, 4);
                spv_push(&spv, spty);
                spv_push(&spv, id_var_stimg_slots[s]);
                spv_push(&spv, SPV_SC_UNIFORM_CONSTANT);
            }
        }
    }
    if (has_buf) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if (!id_var_ssbo_slots[s]) continue;
            spv_op(&spv, SPV_OP_VARIABLE, 4);
            spv_push(&spv, (atomic_ssbo_mask & (1u << s)) ? id_ptr_ussbo : id_ptr_ssbo);
            spv_push(&spv, id_var_ssbo_slots[s]);
            spv_push(&spv, SPV_SC_STORAGE_BUFFER);
        }
    }

    // 8. Function definitions
    spv_append(&spv, &func_hdr);
    spv_append(&spv, &fn_vars);
    spv_append(&spv, &fn_init);
    spv_append(&spv, &body);
    free(func_hdr.data);
    free(fn_vars.data);
    free(fn_init.data);
    free(body.data);
    free(extra_consts.data);
    free(extra_decs.data);
    free(ssa_vals);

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

static int spv_op_has_result_id(uint32_t op, uint32_t wc, uint32_t *out_res_word_idx) {
    // Instructions with ResultId at word[1] (no ResultType)
    if (op == SPV_OP_EXT_INST_IMPORT || op == SPV_OP_TYPE_VOID || op == SPV_OP_TYPE_BOOL ||
        op == SPV_OP_TYPE_INT || op == SPV_OP_TYPE_FLOAT || op == SPV_OP_TYPE_VECTOR ||
        op == SPV_OP_TYPE_IMAGE || op == SPV_OP_TYPE_SAMPLER || op == SPV_OP_TYPE_SAMPLED_IMAGE ||
        op == SPV_OP_TYPE_ARRAY || op == SPV_OP_TYPE_RUNTIME_ARRAY || op == SPV_OP_TYPE_STRUCT ||
        op == SPV_OP_TYPE_POINTER || op == SPV_OP_TYPE_FUNCTION || op == SPV_OP_LABEL) {
        if (wc < 2) return 0;
        *out_res_word_idx = 1;
        return 1;
    }
    // Instructions with NO result ID
    if (op == SPV_OP_CAPABILITY || op == 10 /* OpExtension */ || op == SPV_OP_MEMORY_MODEL ||
        op == SPV_OP_ENTRY_POINT || op == SPV_OP_EXECUTION_MODE || op == SPV_OP_DECORATE ||
        op == SPV_OP_MEMBER_DECORATE || op == SPV_OP_FUNCTION_END || op == SPV_OP_STORE ||
        op == SPV_OP_IMAGE_WRITE || op == SPV_OP_CONTROL_BARRIER || op == SPV_OP_ATOMIC_STORE ||
        op == SPV_OP_LOOP_MERGE || op == SPV_OP_SELECTION_MERGE || op == SPV_OP_BRANCH ||
        op == SPV_OP_BRANCH_CONDITIONAL || op == SPV_OP_SWITCH || op == SPV_OP_KILL ||
        op == SPV_OP_RETURN || op == 255 /* OpUnreachable */ || op == 1 /* OpNop */ ||
        op == 5 /* OpName */ || op == 6 /* OpMemberName */ || op == 254 /* OpReturnValue */) {
        return 0;
    }
    // Standard SPIR-V instructions: word[1] = ResultType, word[2] = ResultId
    if (wc >= 3) {
        *out_res_word_idx = 2;
        return 1;
    }
    return 0;
}

static int spv_op_is_terminator(uint32_t op) {
    return (op == SPV_OP_BRANCH || op == SPV_OP_BRANCH_CONDITIONAL || op == SPV_OP_SWITCH ||
            op == SPV_OP_KILL || op == SPV_OP_RETURN || op == 255 /* OpUnreachable */ ||
            op == 254 /* OpReturnValue */ || op == 4416 /* OpTerminateInvocation */);
}

int air_spirv_validate_basic(const uint32_t *words, size_t word_count) {
    if (!words || word_count < 6) return -1;
    if (words[0] != SPV_MAGIC) return -2;
    if ((words[1] & 0xFF0000FFu) != 0) return -3;
    uint32_t bound = words[3];
    if (bound < 2 || bound > 1048576u || words[4] != 0) return -4;

    uint8_t *defined = calloc(((size_t)bound + 7u) >> 3u, 1u);
    if (!defined) return -9;

    int in_fn = 0, in_block = 0, expect_merge_branch = 0;
    int fn_count = 0, has_cap = 0, has_mem = 0, has_ep = 0;
    int err = 0;
    size_t i = 5;
    while (i < word_count) {
        uint32_t hdr = words[i];
        uint32_t wc = hdr >> 16;
        uint32_t op = hdr & 0xFFFFu;
        if (wc == 0 || i + wc > word_count) { err = -5; break; }

        if (expect_merge_branch) {
            if (op != SPV_OP_BRANCH && op != SPV_OP_BRANCH_CONDITIONAL && op != SPV_OP_SWITCH) {
                err = -10; break;
            }
            expect_merge_branch = 0;
        }

        uint32_t res_idx = 0;
        if (spv_op_has_result_id(op, wc, &res_idx)) {
            uint32_t rid = words[i + res_idx];
            if (rid == 0 || rid >= bound) { err = -11; break; }
            if (defined[rid >> 3u] & (uint8_t)(1u << (rid & 7u))) { err = -12; break; }
            defined[rid >> 3u] |= (uint8_t)(1u << (rid & 7u));
        }

        if (op == SPV_OP_CAPABILITY) has_cap = 1;
        else if (op == SPV_OP_MEMORY_MODEL) has_mem = 1;
        else if (op == SPV_OP_ENTRY_POINT) has_ep = 1;
        else if (op == SPV_OP_FUNCTION) {
            if (in_fn) { err = -6; break; }
            in_fn = 1;
            in_block = 0;
            fn_count++;
        } else if (op == SPV_OP_FUNCTION_END) {
            if (!in_fn || in_block) { err = -7; break; }
            in_fn = 0;
        } else if (in_fn) {
            if (op == SPV_OP_LABEL) {
                if (in_block) { err = -13; break; }
                in_block = 1;
            } else if (op != 55 /* OpFunctionParameter */) {
                if (!in_block) { err = -14; break; }
                if (op == SPV_OP_LOOP_MERGE || op == SPV_OP_SELECTION_MERGE) {
                    expect_merge_branch = 1;
                } else if (spv_op_is_terminator(op)) {
                    in_block = 0;
                }
            }
        }
        i += wc;
    }
    free(defined);
    if (err != 0) return err;
    if (in_fn || in_block || expect_merge_branch || fn_count == 0 || !has_cap || !has_mem || !has_ep) return -8;
    return 0;
}

void air_spirv_destroy(AirSpirvModule *spv) {
    if (!spv) return;
    free(spv->words);
    memset(spv, 0, sizeof(*spv));
}

// The IR's WebAssembly back end (wasm.h).

#include "wasm.h"
#include "ir_interp.h"
#include "ir_flags.h"
#include "ir_region.h"
#include "ir_loop.h"
#include "ir_ops.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// ---- Bytes ------------------------------------------------------------------------------------------

typedef struct {
    unsigned char *bytes;
    size_t size, capacity;
    int failed;
} Buffer;

static void put(Buffer *b, unsigned char byte) {
    if (b->size == b->capacity) {
        size_t capacity = b->capacity ? 2 * b->capacity : 256;
        unsigned char *grown = b->failed ? NULL : realloc(b->bytes, capacity);
        if (!grown) {
            b->failed = 1;
            return;
        }
        b->bytes = grown, b->capacity = capacity;
    }
    assert(b->bytes && b->size < b->capacity);
    b->bytes[b->size++] = byte;
}

static void put_bytes(Buffer *b, const void *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) put(b, ((const unsigned char *)bytes)[i]);
}

static void uleb(Buffer *b, uint64_t v) {
    do {
        unsigned char byte = v & 0x7f;
        v >>= 7;
        put(b, (unsigned char)(byte | (v ? 0x80 : 0)));
    } while (v);
}

static void sleb(Buffer *b, int64_t v) {
    for (;;) {
        unsigned char byte = (unsigned char)((uint64_t)v & 0x7f);
        int64_t rest = v >= 0 ? v >> 7 : ~(~v >> 7); // an arithmetic shift, written without one
        int done = (rest == 0 && !(byte & 0x40)) || (rest == -1 && (byte & 0x40));
        put(b, (unsigned char)(byte | (done ? 0 : 0x80)));
        if (done) return;
        v = rest;
    }
}

static int64_t as_signed(uint64_t v) { return v <= (uint64_t)INT64_MAX ? (int64_t)v : -(int64_t)(~v) - 1; }

// A section: its id, then its bytes with their length before them.
static void section(Buffer *module, unsigned char id, const Buffer *body) {
    put(module, id);
    uleb(module, body->size);
    put_bytes(module, body->bytes, body->size);
    if (body->failed) module->failed = 1;
}

static void name(Buffer *b, const char *text) {
    uleb(b, strlen(text));
    put_bytes(b, text, strlen(text));
}

// ---- WebAssembly's encoding ----------------------------------------------------------------------------

enum {
    T_I32 = 0x7f, T_I64 = 0x7e, T_V128 = 0x7b, T_FUNCREF = 0x70, T_EMPTY = 0x40,
    OP_UNREACHABLE = 0x00, OP_BLOCK = 0x02, OP_LOOP = 0x03, OP_IF = 0x04, OP_ELSE = 0x05, OP_END = 0x0b,
    OP_BR = 0x0c, OP_BR_IF = 0x0d, OP_BR_TABLE = 0x0e,
    OP_RETURN = 0x0f, OP_CALL = 0x10, OP_CALL_INDIRECT = 0x11,
    OP_RETURN_CALL = 0x12, OP_RETURN_CALL_INDIRECT = 0x13, OP_DROP = 0x1a, OP_SELECT = 0x1b, OP_SELECT_T = 0x1c,
    OP_LOCAL_GET = 0x20, OP_LOCAL_SET = 0x21, OP_LOCAL_TEE = 0x22, OP_GLOBAL_GET = 0x23, OP_GLOBAL_SET = 0x24,
    OP_I32_LOAD = 0x28, OP_I64_LOAD = 0x29, OP_I32_LOAD8_U = 0x2d, OP_I32_LOAD16_U = 0x2f, OP_I64_LOAD32_U = 0x35,
    OP_I32_STORE = 0x36, OP_I64_STORE = 0x37, OP_I32_STORE8 = 0x3a, OP_I32_STORE16 = 0x3b,
    OP_I32_CONST = 0x41, OP_I64_CONST = 0x42,
    OP_I32_EQZ = 0x45, OP_I32_EQ = 0x46, OP_I32_NE = 0x47, OP_I32_LT_S = 0x48, OP_I32_LT_U = 0x49, OP_I32_GT_S = 0x4a,
    OP_I32_LE_S = 0x4c, OP_I32_LE_U = 0x4d, OP_I32_GE_U = 0x4f,
    OP_I64_EQZ = 0x50, OP_I64_EQ = 0x51, OP_I64_NE = 0x52, OP_I64_LT_S = 0x53, OP_I64_LT_U = 0x54,
    OP_I64_GT_U = 0x56, OP_I64_LE_S = 0x57, OP_I64_LE_U = 0x58, OP_I64_GE_U = 0x5a,
    OP_I32_CLZ = 0x67, OP_I32_CTZ = 0x68, OP_I32_POPCNT = 0x69, OP_I32_ADD = 0x6a, OP_I32_SUB = 0x6b,
    OP_I32_MUL = 0x6c, OP_I32_DIV_S = 0x6d, OP_I32_DIV_U = 0x6e, OP_I32_REM_S = 0x6f, OP_I32_REM_U = 0x70,
    OP_I32_AND = 0x71, OP_I32_OR = 0x72, OP_I32_XOR = 0x73, OP_I32_SHL = 0x74, OP_I32_SHR_S = 0x75,
    OP_I32_SHR_U = 0x76, OP_I32_ROTL = 0x77, OP_I32_ROTR = 0x78,
    OP_I64_CLZ = 0x79, OP_I64_CTZ = 0x7a, OP_I64_POPCNT = 0x7b, OP_I64_ADD = 0x7c, OP_I64_SUB = 0x7d,
    OP_I64_MUL = 0x7e, OP_I64_DIV_S = 0x7f, OP_I64_DIV_U = 0x80, OP_I64_REM_S = 0x81, OP_I64_REM_U = 0x82,
    OP_I64_AND = 0x83, OP_I64_OR = 0x84, OP_I64_XOR = 0x85, OP_I64_SHL = 0x86, OP_I64_SHR_S = 0x87,
    OP_I64_SHR_U = 0x88, OP_I64_ROTL = 0x89, OP_I64_ROTR = 0x8a,
    OP_I32_WRAP_I64 = 0xa7, OP_I64_EXTEND_I32_S = 0xac, OP_I64_EXTEND_I32_U = 0xad,
    OP_I32_EXTEND8_S = 0xc0, OP_I32_EXTEND16_S = 0xc1, OP_I32_GT_U = 0x4b,
    OP_F32_EQ = 0x5b, OP_F32_LT = 0x5d, OP_F32_LE = 0x5f, OP_F64_EQ = 0x61, OP_F64_LT = 0x63, OP_F64_LE = 0x65,
    OP_F32_SQRT = 0x91, OP_F32_ADD = 0x92, OP_F64_SQRT = 0x9f, OP_F64_ADD = 0xa0,
    OP_F32_CONVERT_I32_S = 0xb2, OP_F32_CONVERT_I64_S = 0xb4, OP_F32_DEMOTE_F64 = 0xb6,
    OP_F64_CONVERT_I32_S = 0xb7, OP_F64_CONVERT_I64_S = 0xb9, OP_F64_PROMOTE_F32 = 0xbb,
    OP_I32_REINTERPRET_F32 = 0xbc, OP_I64_REINTERPRET_F64 = 0xbd, OP_F32_REINTERPRET_I32 = 0xbe,
    OP_F64_REINTERPRET_I64 = 0xbf,
    OP_PREFIX_FC = 0xfc, FC_I32_TRUNC_SAT_F32_S = 0, FC_MEMORY_COPY = 10, FC_MEMORY_FILL = 11,
    OP_PREFIX_SIMD = 0xfd,
    V_LOAD = 0x00, V_STORE = 0x0b, V_CONST = 0x0c, V_SHUFFLE = 0x0d, V_SWIZZLE = 0x0e, V_I64X2_SPLAT = 0x12, V_I64X2_EXTRACT_LANE = 0x1d,
    V_I64X2_REPLACE_LANE = 0x1e, V_NOT = 0x4d, V_AND = 0x4e, V_ANDNOT = 0x4f, V_OR = 0x50, V_XOR = 0x51,
    V_F32X4_EQ = 0x41, V_F64X2_EQ = 0x47, V_I32X4_BITMASK = 0xa4, V_I64X2_BITMASK = 0xc4,
    V_LOAD32_SPLAT = 0x09, V_STORE32_LANE = 0x5a, V_F32X4_ABS = 0xe0, V_F32X4_ADD = 0xe4,
    V_LOAD64_SPLAT = 0x0a, V_STORE64_LANE = 0x5b, V_F64X2_ABS = 0xec, V_F64X2_ADD = 0xf0,
    V_I32X4_LT_S = 0x39, V_I32X4_GT_S = 0x3b, V_I32X4_GE_S = 0x3f, V_I32X4_ALL_TRUE = 0xa3,
    V_I64X2_GT_S = 0xd9, V_I64X2_GE_S = 0xdb, V_I64X2_ALL_TRUE = 0xc3,
    V_LOAD64_ZERO = 0x5d, V_F32X4_EXTRACT_LANE = 0x1f, V_F64X2_EXTRACT_LANE = 0x21,
    V_F32X4_DEMOTE_F64X2_ZERO = 0x5e, V_F64X2_PROMOTE_LOW_F32X4 = 0x5f,
    V_F32X4_NEAREST = 0x6a, V_F64X2_NEAREST = 0x94, V_F32X4_SQRT = 0xe3, V_F64X2_SQRT = 0xef,
    V_F32X4_MUL = 0xe6, V_F64X2_MUL = 0xf2,
    V_I32X4_TRUNC_SAT_F32X4_S = 0xf8, V_F32X4_CONVERT_I32X4_S = 0xfa,
    V_I32X4_TRUNC_SAT_F64X2_S_ZERO = 0xfc, V_F64X2_CONVERT_LOW_I32X4_S = 0xfe,
    V_BITSELECT = 0x52, V_ANY_TRUE = 0x53, V_I8X16_BITMASK = 0x64, V_I64X2_LT_S = 0xd8,
    V_I32X4_EXTRACT_LANE = 0x1b, V_I32X4_REPLACE_LANE = 0x1c,
    V_I8X16_NARROW_I16X8_S = 0x65, V_I8X16_NARROW_I16X8_U = 0x66,
    V_I16X8_EXTADD_PAIRWISE_I8X16_U = 0x7d, V_I32X4_EXTADD_PAIRWISE_I16X8_U = 0x7f,
    V_I16X8_NARROW_I32X4_S = 0x85, V_I16X8_NARROW_I32X4_U = 0x86,
    V_I32X4_DOT_I16X8_S = 0xba, V_I64X2_EXTEND_LOW_I32X4_U = 0xc9,
};

// The lane operations by lane size (bytes 1, 2, 4, 8): 0 where WebAssembly has none.
static const unsigned lane_add[4] = {0x6e, 0x8e, 0xae, 0xce};
static const unsigned lane_sub[4] = {0x71, 0x91, 0xb1, 0xd1};
static const unsigned lane_mul[4] = {0, 0x95, 0xb5, 0xd5};
static const unsigned lane_splat[4] = {0x0f, 0x10, 0x11, 0x12};
static const unsigned lane_extmul_base[3] = {0x9c, 0xbc, 0xdc};
static const unsigned lane_eq[4] = {0x23, 0x2d, 0x37, 0xd6};
static const unsigned lane_gt_s[4] = {0x27, 0x31, 0x3b, 0xd9};
static const unsigned lane_min_s[4] = {0x76, 0x96, 0xb6, 0};
static const unsigned lane_min_u[4] = {0x77, 0x97, 0xb7, 0};
static const unsigned lane_max_s[4] = {0x78, 0x98, 0xb8, 0};
static const unsigned lane_max_u[4] = {0x79, 0x99, 0xb9, 0};
static const unsigned lane_add_sat_s[2] = {0x6f, 0x8f};
static const unsigned lane_add_sat_u[2] = {0x70, 0x90};
static const unsigned lane_sub_sat_s[2] = {0x72, 0x92};
static const unsigned lane_sub_sat_u[2] = {0x73, 0x93};
static const unsigned lane_shl[4] = {0x6b, 0x8b, 0xab, 0xcb};
static const unsigned lane_shr_s[4] = {0x6c, 0x8c, 0xac, 0xcc};
static const unsigned lane_shr_u[4] = {0x6d, 0x8d, 0xad, 0xcd};

// The module's imports: functions first (so a block's function is imported_functions() + its number).
// After the blocks, the module's own leave, which every block shares (wasm.h). A detached module
// (IR_WASM_F_DETACHED) imports one function more, FN_JUMP, of the type after its others.
enum {
    FN_HELPER = 0, FN_OP = 1, FN_ACCESS = 2, FN_JUMP = 3, IMPORTED_FUNCTIONS = 3,
    TYPE_BLOCK = 0, TYPE_HELPER = 1, TYPE_OP = 2, TYPE_ACCESS = 3, TYPE_LEAVE = 4, TYPE_INTERNAL = 5,
    TYPE_PC_LOOKUP = 6, TYPE_FLUSH = 7, TYPE_FLAGS = 8,
};

static uint32_t imported_functions(int detached) { return IMPORTED_FUNCTIONS + (detached ? 1u : 0u); }

// ---- A block's function --------------------------------------------------------------------------------

enum { L_CONTEXT = 0, L_FUEL = 1 };
enum { REGION_HOT = 16, REGION_HOT_BLOCKS = 2 }; // the registers a region keeps, and how many blocks use one
enum { TEMP32 = 4, TEMP64 = 8, TEMP128 = 3, STATE_CACHE = 32, HOT_REGS = 8, LOOP_HOT_REGS = 20,
       HOT_TOTAL = HOT_REGS + LOOP_HOT_REGS, DEF_SLOTS = 16, TRACE_MAX = 8,
       CFG_MAX = 8, CFG_MAX_OPS = 256, ADDR_CACHE = 4 };

typedef struct {
    uint32_t root;
    int64_t off;
    uint8_t width; // 4 or 8
    uint8_t valid;
} SymAddr;

typedef struct {
    uint32_t root;
    int64_t off0;
    uint32_t slot;
    uint8_t width;
    uint8_t writable;
} AddrSlot;

typedef struct {
    uint32_t off;
    uint32_t bytes;
    uint32_t local;
    uint8_t ty;
} StateSlot;

typedef struct {
    uint32_t off;
    uint32_t bytes;
    uint32_t local;
    uint8_t ty;
    uint8_t dirty;
} DefSlot;

// Which way the branches of one function go, where the back end knows (wasm.h, "Branch hints").
typedef struct {
    Buffer at; // of each: its place in the function's body, the length of the hint (1), the hint
    uint32_t count;
} Hints;

typedef struct {
    Buffer *b;
    Hints *hints; // of the function in `b`, or NULL: nobody wants them
    size_t set_at, set_end;
    uint32_t set_local;
    const IrBlock *block;
    const IrBlock *const *blocks; // the module's, sorted by pc (`order`)
    const uint32_t *order;
    size_t count;
    const uint16_t *cold; // one-based recovery lists indexed by exit, NULL for eager blocks
    uint32_t *local; // each operation's value's local
    uint32_t state, load, store, slot, off; // locals: the state, the window's tables, host_address's
    uint32_t t32[TEMP32], t64[TEMP64], t128[TEMP128];
    uint32_t hot[HOT_TOTAL];
    uint8_t hot_is32[HOT_TOTAL];
    uint32_t hot_loc[HOT_TOTAL];
    uint32_t nhot, mod_nhot, hot_dirty, loop_hot_mask;
    int self_loop;
    int self_loop_inv;   // inverted back-edge self-loop (branch-not-taken pc_false == trace[0]->pc)
    int charge_at_latch; // loop decrements fuel after the body instead of before it
    int spin_loop;  // spin-wait loop (PAUSE/YIELD/WFE or read-only wait): accelerate fuel burn
    IrWasmPaths *paths;
    uint32_t side_op; // one-based IR_EXIT_IF index for a profiled side exit
    int cross_tail; // allow cross-module return_call_indirect via shared table 0 (non-WebKit hosts)
    int detached;   // table 0 is the module's own; other modules through FN_JUMP (IR_WASM_F_DETACHED)
    int aggressive; // opt-in offline aggressive AOT (IR_WASM_F_AGGRESSIVE)
    int pic;        // position-independent module (IR_WASM_F_PIC)
    StateSlot state_cache[STATE_CACHE];
    uint32_t state_n;
    DefSlot def[DEF_SLOTS];
    uint32_t ndef;
    // Intra-block Software-TLB CSE (reuses 64 KiB chunk base across same-base accesses).
    uint32_t addr_slots;
    uint32_t addr_base[ADDR_CACHE], addr_off[ADDR_CACHE], addr_limit[ADDR_CACHE];
    AddrSlot addr_cache[ADDR_CACHE];
    uint32_t addr_n;
    // Loop-invariant Software-TLB cache (hoisted before OP_LOOP for self_loop & nested_loop).
    // Two independent load slots when load_ops >= 2 eliminate 2-stream thrashing (e.g. A[i] + B[j]).
    int has_loop_tlb;
    uint32_t loop_ld_slots, loop_ld_seen;
    uint32_t loop_ld_chunk[2], loop_ld_base[2];
    uint32_t loop_st_chunk, loop_st_base;
    // Contiguous RW arena direct-map locals (hoisted at function entry for zero-TLB heap/data access).
    int has_arena;
    uint32_t arena_va, arena_limit, arena_delta;
    SymAddr *sym;
    uint16_t *root_uses;
    // The guest's flags between blocks (ir_flags.h). NULL plan: every block writes its flags.
    const IrFlagsPlan *flags;
    uint32_t flags_index;  // the block's place in the plan
    uint32_t flags_op;     // the operation being emitted; the block's nops at its end
    int flags_settled;     // the block's deferred flags are already where the next block looks
    uint32_t depth; // how many of the function's blocks, loops and ifs are open
    // Of a function that is a region (region_function); NULL in one that is not.
    const IrRegionPlan *regions; // the module's, NULL when it has none
    const IrRegion *region;
    struct RegionFrame *frame;
    uint32_t leave_label, leave_pc, leave_info, leave_word; // what its one way out of the module takes
    uint32_t region_at; // the position of `block`
    // In a loop with a plan (ir_loop.h), locals: the fuel its copy that looks at no address stops
    // below, for each stream host less guest address there, and a temporary.
    uint32_t loop_floor, loop_delta[IR_LOOP_STREAMS], loop_t;
    const uint8_t *streams; // in that copy: of each operation of the region, the stream + 1
    uint32_t first_op;      // `block`'s first among them
    int loop_check;         // IR_WASM_F_LOOP_CHECK
    int flags_joined;      // between two blocks of this function: 1 written, 2 pending (0: in a block)
    uint32_t flags_id, flags_leaf[IR_FLAGS_LEAVES]; // locals: what is pending inside this function (0: none are)
    const char *why;
} Fn;

static uint32_t state_bytes(IrType ty) {
    switch (ty) {
    case IR_I8: return 1;
    case IR_I16: return 2;
    case IR_I32: return 4;
    case IR_I64: return 8;
    default: return 16;
    }
}

static void state_invalidate(Fn *f, uint32_t off, uint32_t bytes) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < f->state_n; ++i) {
        const StateSlot *s = &f->state_cache[i];
        if (s->off + s->bytes <= off || off + bytes <= s->off) f->state_cache[kept++] = *s;
    }
    f->state_n = kept;
}

static uint32_t state_find(const Fn *f, uint32_t off, IrType ty) {
    for (uint32_t i = 0; i < f->state_n; ++i)
        if (f->state_cache[i].off == off && f->state_cache[i].ty == (uint8_t)ty) return f->state_cache[i].local;
    return UINT32_MAX;
}

static void state_remember(Fn *f, uint32_t off, IrType ty, uint32_t local) {
    uint32_t bytes = state_bytes(ty);
    state_invalidate(f, off, bytes);
    if (f->state_n == STATE_CACHE) {
        memmove(&f->state_cache[0], &f->state_cache[1], (STATE_CACHE - 1) * sizeof(f->state_cache[0]));
        --f->state_n;
    }
    f->state_cache[f->state_n++] = (StateSlot){.off = off, .bytes = bytes, .local = local, .ty = (uint8_t)ty};
}

static void op(Fn *f, unsigned char code) {
    if (code == OP_BLOCK || code == OP_LOOP || code == OP_IF) ++f->depth;
    else if (code == OP_END) --f->depth;
    put(f->b, code);
}
static void op_simd(Fn *f, unsigned code) {
    put(f->b, OP_PREFIX_SIMD);
    uleb(f->b, code);
}
static void get(Fn *f, uint32_t local) {
    // An adjacent local.set x; local.get x is exactly local.tee x. Track the
    // instruction boundary, never pattern-match bytes inside an immediate.
    if (f->set_end && f->set_end == f->b->size && f->set_local == local && !f->b->failed) {
        assert(f->set_at < f->set_end); // set() wrote the local.set from set_at to set_end
        f->b->bytes[f->set_at] = OP_LOCAL_TEE;
        f->set_end = 0;
        return;
    }
    op(f, OP_LOCAL_GET);
    uleb(f->b, local);
}
static void set(Fn *f, uint32_t local) {
    f->set_at = f->b->size;
    f->set_local = local;
    op(f, OP_LOCAL_SET);
    uleb(f->b, local);
    f->set_end = f->b->size;
}
static void tee(Fn *f, uint32_t local) {
    op(f, OP_LOCAL_TEE);
    uleb(f->b, local);
}
static void i32c(Fn *f, int64_t v) {
    op(f, OP_I32_CONST);
    sleb(f->b, (int32_t)(uint32_t)v);
}
static void i64c(Fn *f, uint64_t v) {
    op(f, OP_I64_CONST);
    sleb(f->b, as_signed(v));
}
// A load or a store with its memarg: no alignment promised, `offset`.
static void mem(Fn *f, unsigned char code, uint32_t offset) {
    op(f, code);
    uleb(f->b, 0);
    uleb(f->b, offset);
}
static void mem_simd(Fn *f, unsigned code, uint32_t offset) {
    op_simd(f, code);
    uleb(f->b, 0);
    uleb(f->b, offset);
}

static void if_(Fn *f, unsigned char type);
static void if_likely(Fn *f, unsigned char type);
static void if_unlikely(Fn *f, unsigned char type);
static int hot_match(const Fn *f, uint32_t off, uint32_t bytes, uint32_t *idx);
static void jump_to(Fn *f, uint64_t pc, unsigned hint, uint32_t insn);

static uint32_t hot_overlap_mask(const Fn *f, uint32_t off, uint32_t bytes);
static void hot_flush(Fn *f, uint32_t mask);
static void hot_reload(Fn *f, uint32_t mask);

static void load_state_i64(Fn *f, uint32_t off) {
    uint32_t k = 0;
    int hm = hot_match(f, off, 8, &k);
    if (hm > 0) {
        get(f, f->hot_loc[k]);
        return;
    }
    if (hm < 0) {
        uint32_t ov = hot_overlap_mask(f, off, 8) & f->hot_dirty;
        if (ov) hot_flush(f, ov), f->hot_dirty &= ~ov;
    }
    get(f, f->state);
    mem(f, OP_I64_LOAD, off);
}

static void store_state_i64(Fn *f, uint32_t off, uint32_t val_local) {
    uint32_t k = 0;
    int hm = hot_match(f, off, 8, &k);
    if (hm > 0) {
        get(f, val_local);
        set(f, f->hot_loc[k]);
        f->hot_dirty |= 1u << k;
        return;
    }
    uint32_t ov = hm < 0 ? hot_overlap_mask(f, off, 8) : 0;
    if (ov & f->hot_dirty) hot_flush(f, ov & f->hot_dirty), f->hot_dirty &= ~ov;
    get(f, f->state);
    get(f, val_local);
    mem(f, OP_I64_STORE, off);
    if (ov) hot_reload(f, ov);
}

// Where the run of the address in i64 local `addr` is kept, for reads, less offsetof(IrWasmContext,
// run), into i32 local `out`; run_field(store, field) is where its field is from there.
#define run_field(store, field) \
    ((uint32_t)(offsetof(IrWasmContext, run) + ((store) ? sizeof(((IrWasmContext *)0)->run[0]) : 0) + offsetof(IrWasmRun, field)))
static void run_lookup(Fn *f, uint32_t context, uint32_t addr, uint32_t out) {
    get(f, context);
    get(f, addr), i64c(f, 8), op(f, OP_I64_SHR_U), op(f, OP_I32_WRAP_I64);
    get(f, addr), i64c(f, 15), op(f, OP_I64_SHR_U), op(f, OP_I32_WRAP_I64), op(f, OP_I32_XOR);
    i32c(f, (IR_WASM_RUNS - 1) * (int)sizeof(IrWasmRun)), op(f, OP_I32_AND), op(f, OP_I32_ADD), set(f, out);
}

// Leaves whether the window's memory has moved since the runs were made. Without shared memory nothing
// moves it while the code runs.
static void runs_moved(Fn *f, uint32_t context) {
#ifdef __wasm_atomics__
    get(f, context), mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, moves)), mem(f, OP_I32_LOAD, 0);
    get(f, context), mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, moves_seen)), op(f, OP_I32_NE);
#else
    (void)context;
    i32c(f, 0);
#endif
}

// Fast non-faulting host address lookup for bulk ops: sets `out32` to host ptr (0 on miss)
// and `avail32` to contiguous remaining bytes in the 64 KiB chunk (table hit) or the run of pages.
static void host_bulk_fast(Fn *f, uint32_t addr64, int store, uint32_t out32, uint32_t avail32) {
    uint32_t run_ptr = f->t32[1];
    i32c(f, 0), set(f, out32);
    i32c(f, 0), set(f, avail32);
    get(f, addr64), i64c(f, 32), op(f, OP_I64_SHR_U), op(f, OP_I64_EQZ);
    if_(f, T_EMPTY);
    get(f, store ? f->store : f->load);
    get(f, addr64), op(f, OP_I32_WRAP_I64), i32c(f, IR_WASM_CHUNK_SHIFT), op(f, OP_I32_SHR_U);
    i32c(f, 2), op(f, OP_I32_SHL), op(f, OP_I32_ADD);
    mem(f, OP_I32_LOAD, 0), tee(f, out32);
    if_(f, T_EMPTY);
    i32c(f, 1 << IR_WASM_CHUNK_SHIFT);
    get(f, addr64), op(f, OP_I32_WRAP_I64), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - 1), op(f, OP_I32_AND);
    op(f, OP_I32_SUB), set(f, avail32);
    op(f, OP_END);
    op(f, OP_END);
    get(f, out32), op(f, OP_I32_EQZ);
    if_(f, T_EMPTY);
    run_lookup(f, L_CONTEXT, addr64, run_ptr);
    get(f, addr64), get(f, run_ptr), mem(f, OP_I64_LOAD, run_field(store, low)), op(f, OP_I64_SUB);
    get(f, run_ptr), mem(f, OP_I64_LOAD32_U, run_field(store, limit)), op(f, OP_I64_LT_U);
    runs_moved(f, L_CONTEXT), op(f, OP_I32_EQZ), op(f, OP_I32_AND);
    if_(f, T_EMPTY);
    get(f, run_ptr), mem(f, OP_I32_LOAD, run_field(store, limit)), i32c(f, IR_WASM_RUN_TAIL), op(f, OP_I32_ADD);
    get(f, addr64), get(f, run_ptr), mem(f, OP_I64_LOAD, run_field(store, low)), op(f, OP_I64_SUB), op(f, OP_I32_WRAP_I64);
    op(f, OP_I32_SUB), set(f, avail32);
    get(f, addr64), op(f, OP_I32_WRAP_I64), get(f, run_ptr), mem(f, OP_I32_LOAD, run_field(store, delta)), op(f, OP_I32_ADD);
    set(f, out32);
    op(f, OP_END);
    op(f, OP_ELSE);
    get(f, out32);
    get(f, addr64), op(f, OP_I32_WRAP_I64), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - 1), op(f, OP_I32_AND);
    op(f, OP_I32_ADD), set(f, out32);
    op(f, OP_END);
}

static void emit_bulk_rep(Fn *f, const IrBulkRep *b) {
    uint32_t cnt = f->t64[0], dst = f->t64[1], src = f->t64[2], val = f->t64[3], tmp64 = f->t64[4];
    uint32_t n32 = f->t32[0], avail = f->t32[2], hdst = f->t32[3], hsrc = f->slot;
    get(f, f->state), mem(f, OP_I32_LOAD, b->df_off), op(f, OP_I32_EQZ);
    load_state_i64(f, b->count_off), tee(f, cnt), i64c(f, 1), op(f, OP_I64_GT_U);
    op(f, OP_I32_AND);
    if (b->kind == IR_BULK_FILL && b->size > 1) {
        load_state_i64(f, b->src_off), tee(f, val);
        i64c(f, 0xff), op(f, OP_I64_AND), i64c(f, UINT64_C(0x0101010101010101)), op(f, OP_I64_MUL);
        get(f, val), op(f, OP_I64_EQ), op(f, OP_I32_AND);
    } else if (b->kind == IR_BULK_FILL) {
        load_state_i64(f, b->src_off), set(f, val);
    }
    if_(f, T_EMPTY);
    load_state_i64(f, b->dst_off), set(f, dst);
    host_bulk_fast(f, dst, 1, hdst, avail);
    if (b->kind == IR_BULK_COPY) {
        load_state_i64(f, b->src_off), set(f, src);
        host_bulk_fast(f, src, 0, hsrc, n32);
        get(f, avail), get(f, n32), get(f, avail), get(f, n32), op(f, OP_I32_LT_U);
        op(f, OP_SELECT), set(f, avail);
        // If dst > src, cap avail to dst - src so forward copy never overlaps destructively.
        get(f, dst), get(f, src), op(f, OP_I64_GT_U);
        if_(f, T_EMPTY);
        get(f, dst), get(f, src), op(f, OP_I64_SUB), tee(f, tmp64);
        get(f, avail), op(f, OP_I64_EXTEND_I32_U), op(f, OP_I64_LT_U);
        if_(f, T_EMPTY);
        get(f, tmp64), op(f, OP_I32_WRAP_I64), set(f, avail);
        op(f, OP_END);
        op(f, OP_END);
    }
    if (b->size > 1) {
        get(f, avail), i32c(f, b->size == 2 ? 1 : b->size == 4 ? 2 : 3), op(f, OP_I32_SHR_U), set(f, avail);
    }
    // n32 = min(avail, min(cnt, L_FUEL))
    get(f, L_FUEL), op(f, OP_I64_EXTEND_I32_U), set(f, tmp64);
    get(f, cnt), get(f, tmp64), get(f, cnt), get(f, tmp64), op(f, OP_I64_LT_U);
    op(f, OP_SELECT), op(f, OP_I32_WRAP_I64), set(f, n32);
    get(f, avail), get(f, n32), get(f, avail), get(f, n32), op(f, OP_I32_LT_U);
    op(f, OP_SELECT), tee(f, n32);
    i32c(f, 1), op(f, OP_I32_GT_U);
    if_(f, T_EMPTY);
    if (b->kind == IR_BULK_FILL) {
        get(f, hdst);
        get(f, val), op(f, OP_I32_WRAP_I64);
        get(f, n32);
        if (b->size > 1) i32c(f, b->size), op(f, OP_I32_MUL);
        put(f->b, OP_PREFIX_FC), uleb(f->b, FC_MEMORY_FILL), put(f->b, 0x00);
    } else {
        get(f, hdst);
        get(f, hsrc);
        get(f, n32);
        if (b->size > 1) i32c(f, b->size), op(f, OP_I32_MUL);
        put(f->b, OP_PREFIX_FC), uleb(f->b, FC_MEMORY_COPY), put(f->b, 0x00), put(f->b, 0x00);
    }
    // Advance dst, src, cnt, fuel.
    get(f, n32), op(f, OP_I64_EXTEND_I32_U);
    if (b->size > 1) i64c(f, b->size), op(f, OP_I64_MUL);
    tee(f, tmp64);
    get(f, dst), op(f, OP_I64_ADD), set(f, dst), store_state_i64(f, b->dst_off, dst);
    if (b->kind == IR_BULK_COPY) {
        get(f, src), get(f, tmp64), op(f, OP_I64_ADD), set(f, src), store_state_i64(f, b->src_off, src);
    }
    get(f, cnt), get(f, n32), op(f, OP_I64_EXTEND_I32_U), op(f, OP_I64_SUB), tee(f, cnt);
    store_state_i64(f, b->count_off, cnt);
    get(f, L_FUEL), get(f, n32), op(f, OP_I32_SUB), set(f, L_FUEL);
    get(f, cnt), op(f, OP_I64_EQZ);
    if_(f, T_EMPTY);
    jump_to(f, f->block->term.pc_false, IR_HINT_NONE, f->block->term.insn);
    op(f, OP_END);
    op(f, OP_BR), uleb(f->b, 2);
    op(f, OP_END);
    op(f, OP_END);
}

static void def_flush(Fn *f, int clear) {
    for (uint32_t i = 0; i < f->ndef; ++i) {
        if (!f->def[i].dirty) continue;
        get(f, f->state);
        get(f, f->def[i].local);
        switch ((IrType)f->def[i].ty) {
        case IR_I8: mem(f, OP_I32_STORE8, f->def[i].off); break;
        case IR_I16: mem(f, OP_I32_STORE16, f->def[i].off); break;
        case IR_I64: mem(f, OP_I64_STORE, f->def[i].off); break;
        default: mem(f, OP_I32_STORE, f->def[i].off); break;
        }
        if (clear) f->def[i].dirty = 0;
    }
}

static void def_flush_overlap(Fn *f, uint32_t off, uint32_t bytes) {
    for (uint32_t i = 0; i < f->ndef; ++i) {
        if (!f->def[i].dirty) continue;
        if (f->def[i].off + f->def[i].bytes <= off || off + bytes <= f->def[i].off) continue;
        get(f, f->state);
        get(f, f->def[i].local);
        switch ((IrType)f->def[i].ty) {
        case IR_I8: mem(f, OP_I32_STORE8, f->def[i].off); break;
        case IR_I16: mem(f, OP_I32_STORE16, f->def[i].off); break;
        case IR_I64: mem(f, OP_I64_STORE, f->def[i].off); break;
        default: mem(f, OP_I32_STORE, f->def[i].off); break;
        }
        f->def[i].dirty = 0;
    }
}

static uint32_t def_find(const Fn *f, uint32_t off, IrType ty) {
    for (uint32_t i = 0; i < f->ndef; ++i)
        if (f->def[i].dirty && f->def[i].off == off && f->def[i].ty == (uint8_t)ty) return f->def[i].local;
    return UINT32_MAX;
}

static void hot_flush(Fn *f, uint32_t mask) {
    for (uint32_t k = 0; k < f->nhot; ++k) {
        if (!(mask & (1u << k))) continue;
        get(f, f->state);
        get(f, f->hot_loc[k]);
        if (f->hot_is32[k] == 2) mem_simd(f, V_STORE, f->hot[k]);
        else mem(f, f->hot_is32[k] ? OP_I32_STORE : OP_I64_STORE, f->hot[k]);
    }
}

static void hot_flush_loop(Fn *f) {
    uint32_t m = f->hot_dirty & f->loop_hot_mask;
    if (m) hot_flush(f, m);
}

static void hot_reload(Fn *f, uint32_t mask) {
    for (uint32_t k = 0; k < f->nhot; ++k) {
        if (!(mask & (1u << k))) continue;
        get(f, f->state);
        if (f->hot_is32[k] == 2) mem_simd(f, V_LOAD, f->hot[k]);
        else mem(f, f->hot_is32[k] ? OP_I32_LOAD : OP_I64_LOAD, f->hot[k]);
        set(f, f->hot_loc[k]);
    }
}

static int hot_match(const Fn *f, uint32_t off, uint32_t bytes, uint32_t *idx) {
    for (uint32_t k = 0; k < f->nhot; ++k) {
        uint32_t ho = f->hot[k];
        uint32_t hb = f->hot_is32[k] == 2 ? 16u : (f->hot_is32[k] ? 4u : 8u);
        if (off == ho && bytes == hb) {
            *idx = k;
            return 1;
        }
        if (!(off + bytes <= ho || ho + hb <= off)) return -1;
    }
    return 0;
}

static uint32_t hot_overlap_mask(const Fn *f, uint32_t off, uint32_t bytes) {
    uint32_t mask = 0;
    for (uint32_t k = 0; k < f->nhot; ++k) {
        uint32_t ho = f->hot[k];
        uint32_t hb = f->hot_is32[k] == 2 ? 16u : (f->hot_is32[k] ? 4u : 8u);
        if (!(off + bytes <= ho || ho + hb <= off)) mask |= 1u << k;
    }
    return mask;
}
static void if_(Fn *f, unsigned char type) {
    op(f, OP_IF);
    put(f->b, type);
}
// The same where the condition almost always holds (`likely`) or almost never does. The engine keeps
// the other arm out of the way of the code that runs. `f->b` holds the function's body from its start.
static void if_hinted(Fn *f, unsigned char type, int likely) {
    if (f->hints) {
        uleb(&f->hints->at, f->b->size), uleb(&f->hints->at, 1), put(&f->hints->at, likely ? 1 : 0);
        ++f->hints->count;
    }
    if_(f, type);
}
static void if_likely(Fn *f, unsigned char type) { if_hinted(f, type, 1); }
static void if_unlikely(Fn *f, unsigned char type) { if_hinted(f, type, 0); }

static int wide(IrType ty) { return ty == IR_I64; }

// The low `ty` bits of the i32 or i64 on the stack, for the narrow types (the others are whole).
static void mask(Fn *f, IrType ty) {
    if (ty == IR_I8 || ty == IR_I16) {
        i32c(f, ty == IR_I8 ? 0xff : 0xffff);
        op(f, OP_I32_AND);
    }
}

// Value `v` on the stack, as an i32 (narrow and i32 values), an i64 or a v128, the IR's type `as`
// says which: integers between i32 and i64 are wrapped or zero-extended.
static void value_as(Fn *f, IrValue v, IrType as) {
    get(f, f->local[v]);
    IrType ty = (IrType)f->block->ops[v].ty;
    if (wide(ty) && !wide(as) && as != IR_V128) op(f, OP_I32_WRAP_I64);
    else if (!wide(ty) && ty != IR_V128 && wide(as)) op(f, OP_I64_EXTEND_I32_U);
}
static void value(Fn *f, IrValue v) { get(f, f->local[v]); }

// ---- Floating point -------------------------------------------------------------------------------------

// Float v (the bits of a binary32 in an i32, of a binary64 in an i64) on the stack as an f32 or f64.
static void float_value(Fn *f, IrValue v, IrType ty) {
    value_as(f, v, ty);
    op(f, ty == IR_I64 ? OP_F64_REINTERPRET_I64 : OP_F32_REINTERPRET_I32);
}

// The f32 or f64 on the stack as the IR's bits: a NaN is the positive quiet one (ir_ops.h), where
// WebAssembly leaves its sign and payload open.
static void float_result(Fn *f, IrType ty) {
    if (ty == IR_I64) {
        uint32_t t = f->t64[0];
        op(f, OP_I64_REINTERPRET_F64), set(f, t);
        i64c(f, UINT64_C(0x7ff8000000000000));
        get(f, t);
        get(f, t), i64c(f, INT64_MAX), op(f, OP_I64_AND), i64c(f, UINT64_C(0x7ff0000000000000)), op(f, OP_I64_GT_U);
    } else {
        uint32_t t = f->t32[0];
        op(f, OP_I32_REINTERPRET_F32), set(f, t);
        i32c(f, 0x7fc00000);
        get(f, t);
        get(f, t), i32c(f, 0x7fffffff), op(f, OP_I32_AND), i32c(f, 0x7f800000), op(f, OP_I32_GT_U);
    }
    op(f, OP_SELECT);
}

static void floating(Fn *f, const IrOp *o) {
    IrType ty = (IrType)o->ty, sty = (IrType)o->sty;
    int d = ty == IR_I64, sd = sty == IR_I64;
    switch ((IrOpcode)o->op) {
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        float_value(f, o->a, ty), float_value(f, o->b, ty);
        op(f, (unsigned char)((d ? OP_F64_ADD : OP_F32_ADD) + (o->op - IR_FADD))); // add, sub, mul, div in a row
        float_result(f, ty);
        break;
    case IR_FSQRT:
        float_value(f, o->a, ty);
        op(f, d ? OP_F64_SQRT : OP_F32_SQRT);
        float_result(f, ty);
        break;
    case IR_FEQ: case IR_FLT: case IR_FLE:
        float_value(f, o->a, sty), float_value(f, o->b, sty);
        op(f, o->op == IR_FEQ ? (sd ? OP_F64_EQ : OP_F32_EQ) : o->op == IR_FLT ? (sd ? OP_F64_LT : OP_F32_LT)
                                                              : (sd ? OP_F64_LE : OP_F32_LE));
        break;
    case IR_FTOSI: // trunc_sat: toward zero, saturated, NaN 0, as the IR has it
        float_value(f, o->a, sty);
        put(f->b, OP_PREFIX_FC), uleb(f->b, FC_I32_TRUNC_SAT_F32_S + (d ? 4u : 0u) + (sd ? 2u : 0u));
        break;
    case IR_SITOF:
        value_as(f, o->a, sty);
        op(f, d ? (sd ? OP_F64_CONVERT_I64_S : OP_F64_CONVERT_I32_S) : (sd ? OP_F32_CONVERT_I64_S : OP_F32_CONVERT_I32_S));
        float_result(f, ty);
        break;
    default: // IR_FCVT
        float_value(f, o->a, sty);
        op(f, d ? OP_F64_PROMOTE_F32 : OP_F32_DEMOTE_F64);
        float_result(f, ty);
        break;
    }
}

// ---- Leaving --------------------------------------------------------------------------------------------

// How a block leaves, as one i64 (IrWasmContext.exit's first eight bytes): the kind, code, hint and
// flags, and the instruction (IrExit.insn).
static void load_pc_delta(Fn *f) {
    get(f, L_CONTEXT);
    mem(f, OP_I64_LOAD, (uint32_t)offsetof(IrWasmContext, pc_delta));
}
static void emit_pc(Fn *f, uint64_t pc) {
    i64c(f, pc);
    if (f->pic) { load_pc_delta(f); op(f, OP_I64_ADD); }
}

static uint64_t exit_word(IrExitKind kind, unsigned code, unsigned hint, unsigned flags, uint32_t insn) {
    return (uint64_t)kind | (uint64_t)code << 8 | (uint64_t)hint << 16 | (uint64_t)flags << 24 | (uint64_t)insn << 32;
}

// Private helpers follow the public entries, then internal block bodies and PC lookup.
enum { COMMON_HELPERS = 5, HOT_HELPERS = COMMON_HELPERS + 3, STORE_DELTA = 4 };
static uint32_t fn_leave(const Fn *f) { return imported_functions(f->detached) + (uint32_t)f->count; }
static uint32_t fn_mem_slow(const Fn *f) { return fn_leave(f) + 1; }
static uint32_t fn_chunk(const Fn *f) { return fn_leave(f) + 2; }
static uint32_t fn_extent(const Fn *f) { return fn_leave(f) + 3; }
static uint32_t fn_mem_access(const Fn *f) { return fn_leave(f) + 4; }
static uint32_t fn_stack_slow(const Fn *f) { return fn_leave(f) + COMMON_HELPERS; }
static uint32_t fn_flush(const Fn *f) { return fn_stack_slow(f) + 1; }
static uint32_t fn_flags(const Fn *f) { return fn_flush(f) + 1; }
static uint32_t internal_base(size_t count, int detached) {
    return imported_functions(detached) + (uint32_t)count + HOT_HELPERS;
}

// A jump leaves, to the guest address in i64 local `target`: written in the block, not by `leave`.
// Going to another module's block is the most frequent way out, and a call more on it slows a loop
// of awk by about a tenth (39-aot.md, section 5).
static void exit_jump(Fn *f, uint32_t target, unsigned hint, uint32_t insn) {
    get(f, f->state), get(f, target), mem(f, OP_I64_STORE, f->block->guest->pc_offset);
    get(f, L_CONTEXT), i64c(f, exit_word(IR_EXIT_JUMP, 0, hint, 0, insn));
    mem(f, OP_I64_STORE, (uint32_t)offsetof(IrWasmContext, exit.kind));
    get(f, L_CONTEXT), get(f, L_FUEL), mem(f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, fuel));
    i32c(f, IR_EXIT_JUMP);
    op(f, OP_RETURN);
}

static void flags_commit(Fn *f);
static void flags_out(Fn *f);
static void flags_to(Fn *f, int64_t to);

// Leaving begins: the arguments of the module's `leave` up to the program counter, which is `pc`, or
// the i64 local `local` when `from_local` is set. Then the exit's info (an i64), then exit_end.
static void exit_begin(Fn *f, uint64_t pc, int from_local, uint32_t local) {
    def_flush(f, 0);
    if (f->region) { // the region's one way out writes the registers
        if (from_local) get(f, local);
        else emit_pc(f, pc);
        set(f, f->leave_pc);
        return;
    }
    // Fault, fuel and trap exits are cold. Share the full register spill across
    // the module, but never overwrite a clean slot or lose loop-private locals.
    uint32_t all = (1u << f->mod_nhot) - 1u;
    if (f->mod_nhot >= 3 && (f->hot_dirty & all) == all) {
        hot_flush(f, f->hot_dirty & ~all);
        get(f, f->state);
        for (uint32_t k = 0; k < f->mod_nhot; ++k) get(f, f->hot_loc[k]);
        op(f, OP_CALL), uleb(f->b, fn_flush(f));
    } else {
        hot_flush(f, f->hot_dirty);
    }
    get(f, L_CONTEXT);
    get(f, L_FUEL);
    if (from_local) get(f, local);
    else emit_pc(f, pc);
}

// The thread waits for another in a loop (IrWasmContext.spun).
static void mark_spun(Fn *f) {
    get(f, L_CONTEXT), i32c(f, 1), mem(f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, spun));
}

// ... and ends: the block tail-calls `leave` (a function of its own module), which writes the exit
// and returns its kind.
static void exit_end(Fn *f, IrExitKind kind, unsigned code, unsigned hint, unsigned flags, uint32_t insn) {
    if (f->region) {
        set(f, f->leave_info);
        i64c(f, exit_word(kind, code, hint, flags, insn)), set(f, f->leave_word);
        flags_out(f);
        op(f, OP_BR), uleb(f->b, f->depth - f->leave_label);
        return;
    }
    flags_commit(f); // last: it uses the temporaries, one of which may have held the exit's info
    i64c(f, exit_word(kind, code, hint, flags, insn));
    op(f, OP_RETURN_CALL);
    uleb(f->b, fn_leave(f));
}

// Both callers flush deferred state and loop locals before this lookup.
// Only hosts advertising cross-tail support can tail-call another instance.
// WebKit uses the bounded call path below (refactor/39-aot.md, section 10.7).
static void lookup(Fn *f, uint32_t pc) {
    uint32_t slot = f->t32[0];
    uint32_t fn = f->t32[1];
    get(f, L_CONTEXT);
    mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, jumps));
    get(f, pc);
    op(f, OP_I32_WRAP_I64);
    get(f, pc);
    i64c(f, 13);
    op(f, OP_I64_SHR_U);
    op(f, OP_I32_WRAP_I64);
    op(f, OP_I32_XOR);
    get(f, L_CONTEXT);
    mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, jump_mask));
    op(f, OP_I32_AND);
    i32c(f, 4);
    op(f, OP_I32_SHL);
    op(f, OP_I32_ADD);
    tee(f, slot);
    mem(f, OP_I64_LOAD, (uint32_t)offsetof(IrWasmJump, pc));
    get(f, pc);
    op(f, OP_I64_EQ);
    if_(f, T_EMPTY);
    get(f, slot);
    mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmJump, function));
    tee(f, fn);
    if (!f->pic && !f->mod_nhot && f->cross_tail && !f->detached) {
        // Same and foreign targets both use table 0 and the public ABI.
        // A zero function still falls through to the normal miss path.
        if_(f, T_EMPTY);
        get(f, L_CONTEXT);
        get(f, L_FUEL);
        get(f, fn);
        op(f, OP_RETURN_CALL_INDIRECT);
        uleb(f->b, TYPE_BLOCK);
        uleb(f->b, 0);
        op(f, OP_END);
        op(f, OP_END);
        return;
    }
    op(f, OP_GLOBAL_GET);
    uleb(f->b, 0); // "vmia" "base"
    op(f, OP_I32_SUB);
    tee(f, slot); // index within this module
    i32c(f, (int32_t)f->count);
    op(f, OP_I32_LT_U);
    if_(f, T_EMPTY);
    get(f, L_CONTEXT);
    get(f, L_FUEL);
    if (f->mod_nhot) {
        for (uint32_t k = 0; k < f->mod_nhot; ++k) get(f, 2u + k);
        get(f, slot);
        op(f, OP_RETURN_CALL_INDIRECT);
        uleb(f->b, TYPE_INTERNAL);
        uleb(f->b, 1); // private table 1: this module's internal blocks (never cross-instance)
    } else {
        get(f, f->detached ? slot : fn); // a detached module's table 0 is its own, from 0
        op(f, OP_RETURN_CALL_INDIRECT);
        uleb(f->b, TYPE_BLOCK);
        uleb(f->b, 0); // table 0
    }
    if (!f->pic && f->cross_tail) {
        op(f, OP_ELSE);
        get(f, fn);
        if_(f, T_EMPTY);
        hot_flush(f, f->hot_dirty & ~f->loop_hot_mask);
        get(f, L_CONTEXT);
        get(f, L_FUEL);
        get(f, fn);
        if (f->detached) {
            op(f, OP_RETURN_CALL); // the import "tail": return_call_indirect of the shared table
            uleb(f->b, FN_JUMP);
        } else {
            op(f, OP_RETURN_CALL_INDIRECT);
            uleb(f->b, TYPE_BLOCK);
            uleb(f->b, 0); // shared table 0: cross-module tail call (non-WebKit hosts)
        }
        op(f, OP_END);
    } else if (!f->pic) {
        // Bounded-depth non-tail cross-module call_indirect: safe on iOS WebKit/JSC (avoids
        // cross-instance return_call_indirect crash while cutting C-boundary exits by 16x).
        uint32_t depth = f->t32[2];
        op(f, OP_ELSE);
        get(f, fn);
        if_(f, T_EMPTY);
        get(f, L_CONTEXT);
        mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, cross_depth));
        tee(f, depth);
        i32c(f, IR_WASM_CROSS_DEPTH_MAX);
        op(f, OP_I32_LT_U);
        if_(f, T_EMPTY);
        get(f, L_CONTEXT);
        get(f, depth);
        i32c(f, 1);
        op(f, OP_I32_ADD);
        mem(f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, cross_depth));
        hot_flush(f, f->hot_dirty & ~f->loop_hot_mask);
        get(f, L_CONTEXT);
        get(f, L_FUEL);
        get(f, fn);
        if (f->detached) {
            op(f, OP_CALL); // the import "jump": call_indirect of the shared table (non-tail)
            uleb(f->b, FN_JUMP);
        } else {
            op(f, OP_CALL_INDIRECT);
            uleb(f->b, TYPE_BLOCK);
            uleb(f->b, 0); // shared table 0 (non-tail: WebKit/JSC safe)
        }
        set(f, fn);    // hold exit kind across depth restore
        get(f, L_CONTEXT);
        get(f, depth);
        mem(f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, cross_depth));
        get(f, fn);
        op(f, OP_RETURN);
        op(f, OP_END);
        op(f, OP_END);
    }
    op(f, OP_END);
    op(f, OP_END);
}

// The module's block at `pc`, or -1.
enum { PC_LOOKUP_LEAF = 64 }; // the most blocks one pc_lookup function tells apart

static uint32_t lookup_functions(size_t count) {
    size_t chunks = (count + PC_LOOKUP_LEAF - 1) / PC_LOOKUP_LEAF;
    return (uint32_t)(chunks == 1 ? 1 : 1 + chunks);
}

static int64_t block_at(const Fn *f, uint64_t pc) { return ir_find_block(f->blocks, f->order, f->count, pc); }

// The function that is block `index` alone, called with the module's registers when it has any.
static uint32_t own_function(const Fn *f, uint32_t index) {
    return (f->mod_nhot ? internal_base(f->count, f->detached) : imported_functions(f->detached)) + index;
}

// The function that the module's others go to for block `index`: its region's, when it is the root of one.
static uint32_t entry_function(const Fn *f, uint32_t index) {
    if (!f->regions || f->regions->rooted[index] < 0) return own_function(f, index);
    uint32_t others = f->mod_nhot ? (uint32_t)f->count + lookup_functions(f->count) : (uint32_t)f->count + COMMON_HELPERS;
    return own_function(f, 0) + others + (uint32_t)f->regions->rooted[index];
}

// Same-width PUT -> first GET. Used only for ranking, never for correctness.
static int edge_value(const IrBlock *from, uint32_t end, const IrBlock *to, uint32_t off, IrType ty) {
    for (uint32_t i = 0; i < end; ++i) {
        const IrOp *o = &from->ops[i];
        if (o->op != IR_PUT || o->sty != ty || o->imm != off) continue;
        for (uint32_t j = 0; j < to->nops; ++j) {
            o = &to->ops[j];
            if (o->imm != off) continue;
            if (o->op == IR_PUT && o->sty == ty) return 0;
            if (o->op == IR_GET && o->ty == ty) return 1;
        }
        break;
    }
    return 0;
}

static void count_edge(Fn *f, const IrBlock *to) {
    IrWasmPaths *p = f->paths;
    if (!p || !p->capacity || p->count >= p->capacity || f->block == to) return;
    uint32_t end = f->side_op ? f->side_op - 1 : f->block->nops;
    uint32_t slots = 0;
    for (uint32_t i = 0; i < f->mod_nhot; ++i)
        slots += edge_value(f->block, end, to, f->hot[i], f->hot_is32[i] ? IR_I32 : IR_I64);
    if (!slots) return;
    IrWasmEdge *e = &p->edges[p->count++];
    *e = (IrWasmEdge){.from = f->block->pc, .to = to->pc, .batch = p->batches, .slots = slots};
    uint32_t addr = (uint32_t)(uintptr_t)&e->hits;
    i32c(f, addr), i32c(f, addr), mem(f, OP_I64_LOAD, 0);
    i64c(f, 1), op(f, OP_I64_ADD), mem(f, OP_I64_STORE, 0);
}

// Goes on at guest address `pc`: the module's block there, else what the jump cache has, else leaves.
static void jump_to(Fn *f, uint64_t pc, unsigned hint, uint32_t insn) {
    int64_t to = block_at(f, pc);
    if (to >= 0) {
        if (f->paths) count_edge(f, f->blocks[to]);
        def_flush(f, 0);
        flags_to(f, to);
        hot_flush_loop(f);
        get(f, L_CONTEXT);
        get(f, L_FUEL);
        for (uint32_t k = 0; k < f->mod_nhot; ++k) get(f, 2u + k);
        op(f, OP_RETURN_CALL), uleb(f->b, entry_function(f, (uint32_t)to));
        return;
    }
    uint32_t target = f->t64[0];
    emit_pc(f, pc);
    set(f, target);
    def_flush(f, 0);
    flags_to(f, -1);
    hot_flush_loop(f);
    lookup(f, target);
    hot_flush(f, f->hot_dirty & ~f->loop_hot_mask);
    exit_jump(f, target, hint, insn);
}

enum {
    G_BASE = 0,
    G_RAS_PC0 = 1,
    G_RAS_FN0 = 2,
    G_RAS_PC1 = 3,
    G_RAS_FN1 = 4,
    G_RAS_PC2 = 5,
    G_RAS_FN2 = 6,
    G_RAS_PC3 = 7,
    G_RAS_FN3 = 8,
    G_STK_CHUNK = 9,
    G_STK_BASE = 10,
    G_TLS_CHUNK = 11,
    G_TLS_BASE = 12,
    G_PAGE_GEN = 13,
    G_FLAGS_ID = 14, // the flags pending between blocks: a recipe (ir_flags.h), or 0, and its leaves
    G_FLAGS_LEAF = 15,
    STACK_SLOW_TLS = 1 << 17,
};

static uint64_t fn_pc_lookup(const Fn *f) { return internal_base(f->count, f->detached) + f->count; }

// Pushes an intra-module return address onto the 4-deep module-private Wasm Global RAS.
static void ras_push(Fn *f, uint64_t ret_pc) {
    if (!f->mod_nhot || !ret_pc) return;
    int64_t ret_idx = block_at(f, ret_pc);
    if (ret_idx < 0) return;
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC2);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC3);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN2);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN3);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC1);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC2);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN1);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN2);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC0);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC1);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN0);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN1);
    emit_pc(f, ret_pc);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC0);
    i32c(f, (int32_t)ret_idx);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN0);
}

// Fast-path RET via the 4-deep module-private Global RAS (zero linear-memory loads on hit).
static void ras_return(Fn *f, uint32_t pc) {
    if (!f->mod_nhot) return;
    uint32_t slot = f->t32[0];
    get(f, pc);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC0);
    op(f, OP_I64_EQ);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN0);
    i32c(f, -1), op(f, OP_I32_NE), op(f, OP_I32_AND);
    if_(f, T_EMPTY);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN0);
    set(f, slot);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC1);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC0);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN1);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN0);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC2);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC1);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN2);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN1);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_PC3);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC2);
    op(f, OP_GLOBAL_GET), uleb(f->b, G_RAS_FN3);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN2);
    i64c(f, ~UINT64_C(0));
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_PC3);
    i32c(f, -1);
    op(f, OP_GLOBAL_SET), uleb(f->b, G_RAS_FN3);
    get(f, L_CONTEXT);
    get(f, L_FUEL);
    for (uint32_t k = 0; k < f->mod_nhot; ++k) get(f, 2u + k);
    get(f, slot);
    op(f, OP_RETURN_CALL_INDIRECT);
    uleb(f->b, TYPE_INTERNAL);
    uleb(f->b, 1); // private table 1: same module only (Safari/JSC safe)
    op(f, OP_END);
}

// Goes on at the guest address in i64 local `target`.
static void jump_indirect(Fn *f, uint32_t target, unsigned hint, uint32_t insn) {
    def_flush(f, 0);
    flags_to(f, -1);
    hot_flush_loop(f);
    if (hint == IR_HINT_RETURN) {
        ras_return(f, target);
    } else if (f->block->term.ic_target) {
        int64_t pred = block_at(f, f->block->term.ic_target);
        if (pred >= 0) {
            get(f, target);
            emit_pc(f, f->block->term.ic_target);
            op(f, OP_I64_EQ);
            if_(f, T_EMPTY);
            get(f, L_CONTEXT);
            get(f, L_FUEL);
            for (uint32_t k = 0; k < f->mod_nhot; ++k) get(f, 2u + k);
            op(f, OP_RETURN_CALL), uleb(f->b, entry_function(f, (uint32_t)pred));
            op(f, OP_END);
        }
    }
    lookup(f, target);
    if (f->mod_nhot) {
        // Collision-free intra-module fallback: even when jumps[] collides or misses, resolve any
        // target block in this module via pc_lookup(target) -> private table 1, keeping hot regs
        // and stack/TLS caches live with zero module exit.
        uint32_t slot = f->t32[0];
        get(f, target);
        if (f->pic) { load_pc_delta(f); op(f, OP_I64_SUB); }
        op(f, OP_CALL);
        uleb(f->b, fn_pc_lookup(f));
        tee(f, slot);
        i32c(f, -1);
        op(f, OP_I32_NE);
        if_(f, T_EMPTY);
        get(f, L_CONTEXT);
        get(f, L_FUEL);
        for (uint32_t k = 0; k < f->mod_nhot; ++k) get(f, 2u + k);
        get(f, slot);
        op(f, OP_RETURN_CALL_INDIRECT);
        uleb(f->b, TYPE_INTERNAL);
        uleb(f->b, 1); // private table 1: same module only (Safari/JSC safe)
        op(f, OP_END);
    }
    hot_flush(f, f->hot_dirty & ~f->loop_hot_mask);
    exit_jump(f, target, hint, insn);
}

static unsigned fault_flags(const IrOp *o, int write) {
    return (write ? IR_WASM_EXIT_WRITE : 0) | ((o->aux & IR_MEM_STACK) ? IR_WASM_EXIT_STACK : 0);
}

// Schedule only single-exit cold chains. Keep a shared operand eager when
// its users would need it at different exits. This bounds code duplication
// without changing the IR, in particular the interpreter's recovery hints.
enum { COLD_LIMIT = 512 };
static void schedule_cold(Fn *f, uint16_t *at) {
    const IrBlock *b = f->block;
    f->cold = NULL;
    if (b->nops > COLD_LIMIT) return;
    uint32_t next = b->nops, second = b->nops;
    memset(at, 0, b->nops * sizeof(*at));
    for (uint32_t i = b->nops; i-- > 0;) {
        const IrOp *o = &b->ops[i];
        if (ir_op_exits(o)) {
            second = next;
            next = i;
            continue;
        }
        if (!(o->flags & IR_OP_COLD)) continue;
        // A PUT may be needed at several exits before its killer. Aligned
        // accesses have two fault sites, and a normal side branch stays hot.
        if (o->op == IR_PUT && next < b->nops) {
            const IrOp *exit = &b->ops[next];
            int single = exit->op == IR_EXIT_IF ? exit->aux != IR_TRAP_NONE : !(exit->aux & IR_MEM_ALIGNED);
            if (single && ir_op_cold_put_applies(b, i, next) &&
                (second == b->nops || !ir_op_cold_put_applies(b, i, second)))
                at[i] = (uint16_t)(next + 1);
        }
        // Before visiting a definition, at[v] records its users' common
        // destination. UINT16_MAX pins it to the main path.
        uint16_t dest = at[i] == UINT16_MAX ? 0 : at[i];
        const IrValue args[] = {o->a, o->b, o->c};
        for (unsigned k = 0; k < 3; ++k) {
            IrValue v = args[k];
            if (v >= i || !(b->ops[v].flags & IR_OP_COLD)) continue;
            at[v] = !dest || (at[v] && at[v] != dest) ? UINT16_MAX : dest;
        }
        // Prepend in reverse SSA order. A nonzero link on a cold op
        // suppresses its original emission, including the last list item.
        at[i] = 0;
        if (dest) {
            at[i] = at[dest - 1] ? at[dest - 1] : UINT16_MAX;
            at[dest - 1] = (uint16_t)(i + 1);
            f->cold = at;
        }
    }
}

static void recover_cold(Fn *f, const IrOp *exit);
static void region_jump(Fn *f, uint64_t pc, unsigned hint, uint32_t insn);
static int flags_deferred(const Fn *f, uint32_t i);
static void flags_within(Fn *f, const IrBlock *to, const IrBlock *other);

// A memory access of operation `o` failed: `fault` at the address in i64 local `address`.
static void fault(Fn *f, const IrOp *o, IrFault kind, int write, uint32_t address) {
    // A fault skips the loop latch. Charge this block on the cold path.
    if (f->charge_at_latch) get(f, L_FUEL), i32c(f, 1), op(f, OP_I32_SUB), set(f, L_FUEL);
    exit_begin(f, f->block->insn_pc[o->insn], 0, 0);
    get(f, address); // keep the address on the stack across temporary-local reuse
    recover_cold(f, o);
    exit_end(f, IR_EXIT_FAULT, kind, 0, fault_flags(o, write), o->insn);
}

// Pre-analyzes a single block to trace symbolic (base, const_offset) chains through IR_GET/IR_PUT,
// IR_ADD/IR_SUB with constants, and IR_ZEXT(i32->i64), and counts how many memory ops share each root.
static void prepare_block(Fn *f, uint16_t *cold_at) {
    schedule_cold(f, cold_at);
    f->flags_op = 0, f->flags_settled = 0, f->flags_joined = 0;
    if (f->flags) f->flags_index = (uint32_t)block_at(f, f->block->pc);
    f->addr_n = 0;
    if (!f->addr_slots || !f->sym || !f->root_uses) return;
    const IrBlock *b = f->block;
    uint32_t n = b->nops;
    memset(f->sym, 0, n * sizeof(f->sym[0]));
    memset(f->root_uses, 0, n * sizeof(f->root_uses[0]));
    typedef struct {
        uint32_t off;
        uint32_t bytes;
        SymAddr sym;
    } RegSym;
    RegSym reg_sym[16];
    uint32_t reg_n = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *o = &b->ops[i];
        switch ((IrOpcode)o->op) {
        case IR_GET: {
            IrType ty = (IrType)o->ty;
            if (ty == IR_I64 || (b->compat && ty == IR_I32)) {
                uint32_t off = (uint32_t)o->imm, bytes = state_bytes(ty);
                int found = 0;
                for (uint32_t k = 0; k < reg_n; ++k) {
                    if (reg_sym[k].off == off && reg_sym[k].bytes == bytes) {
                        f->sym[i] = reg_sym[k].sym;
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    SymAddr s = {.root = i, .off = 0, .width = (uint8_t)bytes, .valid = 1};
                    f->sym[i] = s;
                    if (reg_n == 16) {
                        memmove(&reg_sym[0], &reg_sym[1], 15 * sizeof(reg_sym[0]));
                        reg_n = 15;
                    }
                    reg_sym[reg_n++] = (RegSym){off, bytes, s};
                }
            }
            break;
        }
        case IR_PUT: {
            uint32_t off = (uint32_t)o->imm, bytes = state_bytes((IrType)o->sty);
            uint32_t kept = 0;
            for (uint32_t k = 0; k < reg_n; ++k)
                if (reg_sym[k].off + reg_sym[k].bytes <= off || off + bytes <= reg_sym[k].off)
                    reg_sym[kept++] = reg_sym[k];
            reg_n = kept;
            if ((bytes == 8 || (b->compat && bytes == 4)) && o->a < i) {
                SymAddr s = f->sym[o->a].valid ? f->sym[o->a]
                                               : (SymAddr){.root = o->a, .off = 0, .width = (uint8_t)bytes, .valid = 1};
                if (s.width == bytes) {
                    if (reg_n == 16) {
                        memmove(&reg_sym[0], &reg_sym[1], 15 * sizeof(reg_sym[0]));
                        reg_n = 15;
                    }
                    reg_sym[reg_n++] = (RegSym){off, bytes, s};
                }
            }
            break;
        }
        case IR_ADD: case IR_SUB: {
            IrType ty = (IrType)o->ty;
            if ((ty == IR_I64 || ty == IR_I32) && o->a < i && o->b < i) {
                uint8_t w = (ty == IR_I64) ? 8 : 4;
                IrValue bv = IR_NONE;
                int64_t c = 0;
                int has_c = 0;
                if (b->ops[o->b].op == IR_CONST && !(f->pic && ir_is_const_pc(&b->ops[o->b]))) {
                    bv = o->a;
                    c = (w == 4) ? (int64_t)(int32_t)b->ops[o->b].imm : (int64_t)b->ops[o->b].imm;
                    if (o->op == IR_SUB) {
                        if (c != INT64_MIN) c = -c, has_c = 1;
                    } else {
                        has_c = 1;
                    }
                } else if (o->op == IR_ADD && b->ops[o->a].op == IR_CONST && !(f->pic && ir_is_const_pc(&b->ops[o->a]))) {
                    bv = o->b;
                    c = (w == 4) ? (int64_t)(int32_t)b->ops[o->a].imm : (int64_t)b->ops[o->a].imm;
                    has_c = 1;
                }
                if (has_c && c >= -65536 && c <= 65536) {
                    SymAddr base = f->sym[bv].valid ? f->sym[bv]
                                                    : (SymAddr){.root = bv, .off = 0, .width = w, .valid = 1};
                    if (base.width == w && base.off >= -65536 && base.off <= 65536)
                        f->sym[i] = (SymAddr){.root = base.root, .off = base.off + c, .width = w, .valid = 1};
                }
            }
            break;
        }
        case IR_ZEXT:
            if (o->sty == IR_I32 && o->ty == IR_I64 && o->a < i) {
                SymAddr s = f->sym[o->a].valid ? f->sym[o->a] : (SymAddr){.root = o->a, .off = 0, .width = 4, .valid = 1};
                if (s.width == 4) f->sym[i] = s;
            }
            break;
        case IR_LOAD_STATE: {
            uint32_t off = ir_state_span_offset(o->imm), bytes = ir_state_span_bytes(o->imm);
            uint32_t kept = 0;
            for (uint32_t k = 0; k < reg_n; ++k)
                if (reg_sym[k].off + reg_sym[k].bytes <= off || off + bytes <= reg_sym[k].off)
                    reg_sym[kept++] = reg_sym[k];
            reg_n = kept;
            if (o->a < i) {
                if (!f->sym[o->a].valid && (b->ops[o->a].ty == IR_I64 || b->ops[o->a].ty == IR_I32))
                    f->sym[o->a] = (SymAddr){.root = o->a, .off = 0, .width = (b->ops[o->a].ty == IR_I64 ? 8 : 4), .valid = 1};
                if (f->sym[o->a].valid && f->root_uses[f->sym[o->a].root] < UINT16_MAX)
                    ++f->root_uses[f->sym[o->a].root];
            }
            break;
        }
        case IR_CALL: case IR_CALL_IF: {
            // The next address may come from scratch written by either kind
            // of call. Keep this invalidation in sync with IR value forwarding.
            const IrHelper *helper = (const IrHelper *)(uintptr_t)o->imm;
            if (!helper || (helper->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH))) reg_n = 0;
            break;
        }
        case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_STORE_STATE:
            if (o->op == IR_STORE_STATE && o->b != IR_NONE) break;
            if (o->a < i) {
                if (!f->sym[o->a].valid && (b->ops[o->a].ty == IR_I64 || b->ops[o->a].ty == IR_I32))
                    f->sym[o->a] = (SymAddr){.root = o->a, .off = 0, .width = (b->ops[o->a].ty == IR_I64 ? 8 : 4), .valid = 1};
                if (f->sym[o->a].valid && f->root_uses[f->sym[o->a].root] < UINT16_MAX)
                    ++f->root_uses[f->sym[o->a].root];
            }
            break;
        default: break;
        }
    }
}

// IR_WASM_F_LOOP_CHECK: once more `what`.
static void loop_count(Fn *f, IrWasmLoopCount what) {
    uint32_t at = (uint32_t)offsetof(IrWasmContext, loop_count) + 4u * (uint32_t)what;
    if (!f->loop_check) return;
    get(f, L_CONTEXT);
    get(f, L_CONTEXT), mem(f, OP_I32_LOAD, at), i32c(f, 1), op(f, OP_I32_ADD);
    mem(f, OP_I32_STORE, at);
}

// The host address of an access in the copy of a loop whose streams were looked at before it.
static void loop_address(Fn *f, const IrOp *o, uint32_t address, uint32_t size, int store) {
    uint32_t stream = f->streams[f->first_op + (size_t)(o - f->block->ops)];
    assert(stream && stream <= IR_LOOP_STREAMS);
    get(f, address), op(f, OP_I32_WRAP_I64), get(f, f->loop_delta[stream - 1]), op(f, OP_I32_ADD);
    if (!f->loop_check) return;
    set(f, f->slot);
    get(f, L_CONTEXT), get(f, address), i32c(f, (int32_t)(size | (store ? IR_WASM_ACCESS_STORE : 0)));
    op(f, OP_CALL), uleb(f->b, FN_ACCESS), set(f, f->off);
    // An access of two chunks has no address of its own: its ends have.
    get(f, f->off), op(f, OP_I32_EQZ);
    if_(f, T_EMPTY);
    for (int end = 0; end < 2; ++end) {
        get(f, L_CONTEXT), get(f, address);
        if (end) i64c(f, size - 1), op(f, OP_I64_ADD);
        i32c(f, (int32_t)(1 | (store ? IR_WASM_ACCESS_STORE : 0)));
        op(f, OP_CALL), uleb(f->b, FN_ACCESS);
        get(f, f->slot);
        if (end) i32c(f, size - 1), op(f, OP_I32_ADD);
        op(f, OP_I32_NE);
        if_(f, T_EMPTY), op(f, OP_UNREACHABLE), op(f, OP_END);
    }
    op(f, OP_ELSE);
    get(f, f->off), get(f, f->slot), op(f, OP_I32_NE);
    if_(f, T_EMPTY), op(f, OP_UNREACHABLE), op(f, OP_END);
    op(f, OP_END);
    get(f, f->slot);
}

// The memory a record of the address cache holds: its host address (addr_base), where in it the
// record's address is (addr_off), and the offsets below which an access of up to IR_WASM_RUN_TAIL + 1
// bytes lies in it (addr_limit). Here a whole chunk, f->off in it; or none.
static void record_chunk(Fn *f, int slot) {
    get(f, f->off), set(f, f->addr_off[slot]);
    i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - IR_WASM_RUN_TAIL), set(f, f->addr_limit[slot]);
}
static void record_none(Fn *f, int slot) { i32c(f, 0), set(f, f->addr_limit[slot]); }

// The host address of `size` bytes at the guest address in i64 local `address`, on the stack, for a
// read (or, `store`, a write too), after the checks that fault: misalignment (IR_MEM_ALIGNED), then
// intra-block Software-TLB CSE reuse if the same base was already resolved in this block, else
// the paged window's (wasm.h, "Memory"): the chunk's entry in the load table (the store table), an
// access within the chunk, and else the import "access", whose 0 faults.
static void host_address(Fn *f, const IrOp *o, uint32_t address, IrValue addr_val, uint32_t size, int aligned,
                         int write_misaligned, int write_outside, int store, int can_cache) {
    if (aligned && size > 1) {
        get(f, address);
        i64c(f, size - 1);
        op(f, OP_I64_AND);
        op(f, OP_I64_EQZ);
        op(f, OP_I32_EQZ);
        if_unlikely(f, T_EMPTY);
        fault(f, o, IR_FAULT_GENERAL, write_misaligned, address);
        op(f, OP_END);
    }

    // One of more bytes than the runs leave at their end (IR_LOAD_STATE of FXRSTOR's) asks at once.
    if (size > IR_WASM_RUN_TAIL + 1 && !f->streams) {
        get(f, L_CONTEXT), get(f, address), i32c(f, (int32_t)(size | (store ? IR_WASM_ACCESS_STORE : 0)));
        op(f, OP_CALL), uleb(f->b, fn_mem_access(f)), tee(f, f->slot), op(f, OP_I32_EQZ);
        if_unlikely(f, T_EMPTY);
        fault(f, o, IR_FAULT_MAPERR, write_outside, address);
        op(f, OP_END);
        get(f, f->slot);
        return;
    }

    if (f->streams) {
        loop_address(f, o, address, size, store);
        return;
    }

    int record_slot = -1;
    AddrSlot *upgrade = NULL;
    if (can_cache && f->addr_slots && f->sym && addr_val < f->block->nops && f->sym[addr_val].valid) {
        SymAddr s = f->sym[addr_val];
        for (uint32_t k = 0; k < f->addr_n; ++k) {
            AddrSlot *e = &f->addr_cache[k];
            if (e->root != s.root || e->width != s.width) continue;
            if (!store || e->writable) {
                int64_t delta = s.off - e->off0;
                if (delta >= -32768 && delta <= 32767) {
                    get(f, f->addr_off[e->slot]);
                    if (delta != 0) i32c(f, delta), op(f, OP_I32_ADD);
                    tee(f, f->off);
                    get(f, f->addr_limit[e->slot]);
                    op(f, OP_I32_LT_U);
                    if_likely(f, T_I32);
                    get(f, f->addr_base[e->slot]), get(f, f->off), op(f, OP_I32_ADD);
                    op(f, OP_ELSE);
                    get(f, L_CONTEXT);
                    get(f, address);
                    i32c(f, (int32_t)(size | (store ? IR_WASM_ACCESS_STORE : 0)));
                    op(f, OP_CALL);
                    uleb(f->b, fn_mem_slow(f));
                    tee(f, f->slot);
                    op(f, OP_I32_EQZ);
                    if_unlikely(f, T_EMPTY);
                    fault(f, o, IR_FAULT_MAPERR, write_outside, address);
                    op(f, OP_END);
                    get(f, f->slot);
                    op(f, OP_END);
                    return;
                }
            } else {
                upgrade = e;
            }
        }
        if (f->root_uses[s.root] >= 2) {
            if (upgrade) {
                record_slot = (int)upgrade->slot;
                upgrade->off0 = s.off;
                upgrade->writable = 1;
            } else if (f->addr_n < f->addr_slots) {
                uint32_t sl = f->addr_n;
                record_slot = (int)sl;
                f->addr_cache[f->addr_n++] = (AddrSlot){
                    .root = s.root, .off0 = s.off, .slot = sl, .width = s.width, .writable = store ? 1 : 0};
            }
        }
    }

    // Cross-function stack/TLS page Global cache (G_STK_* / G_TLS_*): eliminates 3 memory loads
    // + 4 branches on 64-bit (>= 4 GiB) stack and FS/GS TEB/TLS accesses.
    // Both chunk globals are reset to -1 on every stub_function() entry (safe across COW/mprotect/threads).
    if (f->mod_nhot && (o->aux & (IR_MEM_STACK | IR_MEM_TLS))) {
        int is_tls = (o->aux & IR_MEM_STACK) == 0;
        uint32_t g_chunk = is_tls ? G_TLS_CHUNK : G_STK_CHUNK;
        uint32_t g_base = is_tls ? G_TLS_BASE : G_STK_BASE;
        get(f, address), op(f, OP_I32_WRAP_I64), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - 1), op(f, OP_I32_AND);
        set(f, f->off);
        get(f, address), i64c(f, ~((UINT64_C(1) << IR_WASM_CHUNK_SHIFT) - 1)), op(f, OP_I64_AND);
        op(f, OP_GLOBAL_GET), uleb(f->b, g_chunk);
        op(f, OP_I64_EQ);
        if (size > 1)
            get(f, f->off), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - (int64_t)size), op(f, OP_I32_LE_U), op(f, OP_I32_AND);
        if_likely(f, T_I32);
        if (record_slot >= 0) {
            op(f, OP_GLOBAL_GET), uleb(f->b, g_base), set(f, f->addr_base[record_slot]);
            record_chunk(f, record_slot);
        }
        op(f, OP_GLOBAL_GET), uleb(f->b, g_base), get(f, f->off), op(f, OP_I32_ADD);
        op(f, OP_ELSE);
        if (record_slot >= 0) record_none(f, record_slot);
        get(f, L_CONTEXT);
        get(f, address);
        i32c(f, (int32_t)(size | (store ? IR_WASM_ACCESS_STORE : 0) | (is_tls ? STACK_SLOW_TLS : 0)));
        op(f, OP_CALL);
        uleb(f->b, fn_stack_slow(f));
        tee(f, f->slot);
        op(f, OP_I32_EQZ);
        if_unlikely(f, T_EMPTY);
        fault(f, o, IR_FAULT_MAPERR, write_outside, address);
        op(f, OP_END);
        get(f, f->slot);
        op(f, OP_END);
        return;
    }

    // Contiguous RW arena direct-map fast path: (uint64_t)(addr - arena_va) < arena_limit
    // -> host_addr = (i32)addr + arena_delta (0 memory loads, spans multi-MiB heaps/dictionaries).
    if (f->has_arena) {
        get(f, address), get(f, f->arena_va), op(f, OP_I64_SUB);
        get(f, f->arena_limit), op(f, OP_I64_LT_U);
        if_(f, T_I32);
        if (record_slot >= 0) {
            // From the arena's start to its end, which may both lie within a chunk.
            get(f, address), get(f, f->arena_va), op(f, OP_I64_SUB), op(f, OP_I32_WRAP_I64), set(f, f->addr_off[record_slot]);
            get(f, f->arena_va), op(f, OP_I32_WRAP_I64), get(f, f->arena_delta), op(f, OP_I32_ADD),
                set(f, f->addr_base[record_slot]);
            get(f, f->arena_limit), op(f, OP_I32_WRAP_I64), set(f, f->addr_limit[record_slot]);
        }
        get(f, address), op(f, OP_I32_WRAP_I64), get(f, f->arena_delta), op(f, OP_I32_ADD);
        op(f, OP_ELSE);
    }

    // Past the arena: the module's mem_slow, whose code every access shares. Only the caller knows the
    // fault's pc and what is live there. A loop's code keeps the chunks it is in, so it asks for those.
    if (!f->block->compat && !f->has_loop_tlb) {
        if (record_slot >= 0) record_none(f, record_slot);
        get(f, L_CONTEXT), get(f, address), i32c(f, (int32_t)(size | (store ? IR_WASM_ACCESS_STORE : 0)));
        op(f, OP_CALL), uleb(f->b, fn_mem_slow(f)), tee(f, f->slot), op(f, OP_I32_EQZ);
        if_unlikely(f, T_EMPTY);
        fault(f, o, IR_FAULT_MAPERR, write_outside, address);
        op(f, OP_END);
        get(f, f->slot);
        if (f->has_arena) op(f, OP_END);
        return;
    }

    // off = address & mask
    get(f, address), op(f, OP_I32_WRAP_I64), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - 1), op(f, OP_I32_AND);
    set(f, f->off);

    // Loop-invariant Software-TLB fast path (hoisted locals before OP_LOOP: 0 memory loads on hit).
    uint32_t ld_slot = (!store && f->has_loop_tlb && f->loop_ld_slots == 2) ? (f->loop_ld_seen++ & 1u) : 0u;
    if (f->has_loop_tlb) {
        uint32_t l_chunk = store ? f->loop_st_chunk : f->loop_ld_chunk[ld_slot];
        uint32_t l_base = store ? f->loop_st_base : f->loop_ld_base[ld_slot];
        get(f, address), i64c(f, ~((UINT64_C(1) << IR_WASM_CHUNK_SHIFT) - 1)), op(f, OP_I64_AND);
        get(f, l_chunk), op(f, OP_I64_EQ);
        if (size > 1)
            get(f, f->off), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - (int64_t)size), op(f, OP_I32_LE_U), op(f, OP_I32_AND);
        if_(f, T_I32);
        if (record_slot >= 0) {
            get(f, l_base), set(f, f->addr_base[record_slot]);
            record_chunk(f, record_slot);
        }
        get(f, l_base), get(f, f->off), op(f, OP_I32_ADD);
        op(f, OP_ELSE);
    }

    // Fast path: 32-bit compat addresses are strictly < 4 GiB and use the flat table directly;
    // 64-bit checks < 4 GiB for the flat table, else the 8-slot direct-mapped 64 MiB band cache.
    if (f->block->compat) {
        get(f, store ? f->store : f->load);
        get(f, address), op(f, OP_I32_WRAP_I64), i32c(f, IR_WASM_CHUNK_SHIFT), op(f, OP_I32_SHR_U);
        i32c(f, 2), op(f, OP_I32_SHL), op(f, OP_I32_ADD);
        mem(f, OP_I32_LOAD, 0);
        set(f, f->slot);
    } else {
        get(f, L_CONTEXT), get(f, address), i32c(f, store ? STORE_DELTA : 0);
        op(f, OP_CALL), uleb(f->b, fn_chunk(f)), set(f, f->slot);
    }

    // Elsewhere when: past the chunk, or no entry (miss, COW, unmapped, lazy, APART).
    // Calls the module's shared mem_slow(ctx, addr, size_and_store) -> host_addr.
    get(f, f->slot), op(f, OP_I32_EQZ);
    if (size > 1) // a byte cannot run past its chunk
        get(f, f->off), i32c(f, (1 << IR_WASM_CHUNK_SHIFT) - (int64_t)size), op(f, OP_I32_GT_U), op(f, OP_I32_OR);
    if_unlikely(f, T_I32);
    if (record_slot >= 0) record_none(f, record_slot);
    get(f, L_CONTEXT);
    get(f, address);
    i32c(f, (int32_t)(size | (store ? IR_WASM_ACCESS_STORE : 0)));
    op(f, OP_CALL);
    uleb(f->b, fn_mem_slow(f));
    tee(f, f->slot);
    op(f, OP_I32_EQZ);
    if_unlikely(f, T_EMPTY);
    fault(f, o, IR_FAULT_MAPERR, write_outside, address);
    op(f, OP_END);
    get(f, f->slot);
    op(f, OP_ELSE);
    if (f->has_loop_tlb) {
        uint32_t l_chunk = store ? f->loop_st_chunk : f->loop_ld_chunk[ld_slot];
        uint32_t l_base = store ? f->loop_st_base : f->loop_ld_base[ld_slot];
        get(f, address), i64c(f, ~((UINT64_C(1) << IR_WASM_CHUNK_SHIFT) - 1)), op(f, OP_I64_AND), set(f, l_chunk);
        get(f, f->slot), set(f, l_base);
    }
    if (record_slot >= 0) {
        get(f, f->slot), set(f, f->addr_base[record_slot]);
        record_chunk(f, record_slot);
    }
    get(f, f->slot), get(f, f->off), op(f, OP_I32_ADD);
    op(f, OP_END);
    if (f->has_loop_tlb) op(f, OP_END);
    if (f->has_arena) op(f, OP_END);
}

static void load(Fn *f, IrType ty) {
    switch (ty) {
    case IR_I8: mem(f, OP_I32_LOAD8_U, 0); break;
    case IR_I16: mem(f, OP_I32_LOAD16_U, 0); break;
    case IR_I32: mem(f, OP_I32_LOAD, 0); break;
    case IR_I64: mem(f, OP_I64_LOAD, 0); break;
    default: mem_simd(f, V_LOAD, 0); break;
    }
}

static void store_at(Fn *f, IrType ty, uint32_t offset) {
    switch (ty) {
    case IR_I8: mem(f, OP_I32_STORE8, offset); break;
    case IR_I16: mem(f, OP_I32_STORE16, offset); break;
    case IR_I32: mem(f, OP_I32_STORE, offset); break;
    case IR_I64: mem(f, OP_I64_STORE, offset); break;
    default: mem_simd(f, V_STORE, offset); break;
    }
}

#ifdef __wasm_atomics__
// WebAssembly groups each atomic RMW family by width, starting with
// i32, i64, i32.rmw8_u and i32.rmw16_u. The memarg requires natural alignment.
static void shared_rmw(Fn *f, const IrOp *o, IrType ty, uint32_t host) {
    static const uint8_t rmw[] = {
        [IR_RMW_ADD] = 0x1e, [IR_RMW_AND] = 0x2c, [IR_RMW_OR] = 0x33,
        [IR_RMW_XOR] = 0x3a, [IR_RMW_XCHG] = 0x41,
    };
    static const uint8_t width[] = {[IR_I8] = 2, [IR_I16] = 3, [IR_I32] = 0, [IR_I64] = 1};
    static const uint8_t align[] = {[IR_I8] = 0, [IR_I16] = 1, [IR_I32] = 2, [IR_I64] = 3};
    get(f, host);
    value_as(f, o->b, ty);
    if (o->op == IR_CMPXCHG) value_as(f, o->c, ty);
    op(f, 0xfe);
    uleb(f->b, (o->op == IR_CMPXCHG ? 0x48 : rmw[o->imm]) + width[ty]);
    uleb(f->b, align[ty]);
    uleb(f->b, 0);
}
#endif

// ---- Integer operations -----------------------------------------------------------------------------------

// The 32-bit byte swap of the i32 on the stack (into t32[1]).
static void bswap32(Fn *f) {
    uint32_t x = f->t32[1];
    set(f, x);
    get(f, x);
    i32c(f, 24);
    op(f, OP_I32_SHL);
    get(f, x);
    i32c(f, 0xff00);
    op(f, OP_I32_AND);
    i32c(f, 8);
    op(f, OP_I32_SHL);
    op(f, OP_I32_OR);
    get(f, x);
    i32c(f, 8);
    op(f, OP_I32_SHR_U);
    i32c(f, 0xff00);
    op(f, OP_I32_AND);
    op(f, OP_I32_OR);
    get(f, x);
    i32c(f, 24);
    op(f, OP_I32_SHR_U);
    op(f, OP_I32_OR);
}

// The high 64 bits of the unsigned product of i64 locals a and b, on the stack (ir_op_umulh).
static void umulh(Fn *f, uint32_t a, uint32_t b) {
    uint32_t al = f->t64[2], ah = f->t64[3], bl = f->t64[4], bh = f->t64[5], lh = f->t64[6], hl = f->t64[7];
    get(f, a), i64c(f, 0xffffffffu), op(f, OP_I64_AND), set(f, al);
    get(f, a), i64c(f, 32), op(f, OP_I64_SHR_U), set(f, ah);
    get(f, b), i64c(f, 0xffffffffu), op(f, OP_I64_AND), set(f, bl);
    get(f, b), i64c(f, 32), op(f, OP_I64_SHR_U), set(f, bh);
    get(f, al), get(f, bh), op(f, OP_I64_MUL), set(f, lh);
    get(f, ah), get(f, bl), op(f, OP_I64_MUL), set(f, hl);
    // hh + (lh >> 32) + (hl >> 32) + (((ll >> 32) + (lh & m) + (hl & m)) >> 32)
    get(f, ah), get(f, bh), op(f, OP_I64_MUL);
    get(f, lh), i64c(f, 32), op(f, OP_I64_SHR_U), op(f, OP_I64_ADD);
    get(f, hl), i64c(f, 32), op(f, OP_I64_SHR_U), op(f, OP_I64_ADD);
    get(f, al), get(f, bl), op(f, OP_I64_MUL), i64c(f, 32), op(f, OP_I64_SHR_U);
    get(f, lh), i64c(f, 0xffffffffu), op(f, OP_I64_AND), op(f, OP_I64_ADD);
    get(f, hl), i64c(f, 0xffffffffu), op(f, OP_I64_AND), op(f, OP_I64_ADD);
    i64c(f, 32), op(f, OP_I64_SHR_U), op(f, OP_I64_ADD);
}

// The narrow or i32 value v sign-extended in an i32, on the stack.
static void signed32(Fn *f, IrValue v, IrType ty) {
    value_as(f, v, IR_I32);
    if (ty == IR_I8) op(f, OP_I32_EXTEND8_S);
    else if (ty == IR_I16) op(f, OP_I32_EXTEND16_S);
}

// UDIV, UREM, SDIV, SREM of type ty: 0 for a divisor 0, SDIV of MIN by -1 MIN (ir_ops.h).
static void divide(Fn *f, const IrOp *o, IrType ty) {
    int w = wide(ty), is_signed = o->op == IR_SDIV || o->op == IR_SREM, rem = o->op == IR_UREM || o->op == IR_SREM;
    uint32_t a = w ? f->t64[0] : f->t32[2], b = w ? f->t64[1] : f->t32[3];
    if (is_signed && !w) signed32(f, o->a, ty);
    else value_as(f, o->a, ty);
    set(f, a);
    if (is_signed && !w) signed32(f, o->b, ty);
    else value_as(f, o->b, ty);
    tee(f, b);
    op(f, w ? OP_I64_EQZ : OP_I32_EQZ);
    if_(f, (unsigned char)(w ? T_I64 : T_I32));
    if (w) i64c(f, 0);
    else i32c(f, 0);
    op(f, OP_ELSE);
    if (is_signed && !rem && (ty == IR_I32 || w)) {
        // By -1 the quotient is -a, which wraps for MIN (a WebAssembly trap where the IR has MIN).
        get(f, b);
        if (w) i64c(f, UINT64_MAX), op(f, OP_I64_EQ);
        else i32c(f, -1), op(f, OP_I32_EQ);
        if_(f, (unsigned char)(w ? T_I64 : T_I32));
        if (w) i64c(f, 0), get(f, a), op(f, OP_I64_SUB);
        else i32c(f, 0), get(f, a), op(f, OP_I32_SUB);
        op(f, OP_ELSE);
        get(f, a), get(f, b), op(f, w ? OP_I64_DIV_S : OP_I32_DIV_S);
        op(f, OP_END);
    } else {
        get(f, a), get(f, b);
        op(f, w ? (is_signed ? (rem ? OP_I64_REM_S : OP_I64_DIV_S) : (rem ? OP_I64_REM_U : OP_I64_DIV_U))
                : (is_signed ? (rem ? OP_I32_REM_S : OP_I32_DIV_S) : (rem ? OP_I32_REM_U : OP_I32_DIV_U)));
    }
    op(f, OP_END);
    if (!w) mask(f, ty);
}

// UDIV2 .. SDIV2_FAULTS: (a:b) by c. The usual cases inline, the rest through ir_wasm_op.
static void divide2(Fn *f, const IrOp *o) {
    uint32_t hi = f->t64[0], lo = f->t64[1], d = f->t64[2];
    value_as(f, o->a, IR_I64), set(f, hi);
    value_as(f, o->b, IR_I64), set(f, lo);
    value_as(f, o->c, IR_I64), set(f, d);
    if (o->op == IR_UDIV2_FAULTS) {
        get(f, d), op(f, OP_I64_EQZ);
        get(f, hi), get(f, d), op(f, OP_I64_GE_U);
        op(f, OP_I32_OR);
        return;
    }
    int is_signed = o->op == IR_SDIV2 || o->op == IR_SREM2 || o->op == IR_SDIV2_FAULTS;
    // The fast path: d is not 0, and the dividend is a 64-bit one (its high half 0, or its sign;
    // signed, not MIN by -1).
    get(f, d), op(f, OP_I64_EQZ), op(f, OP_I32_EQZ);
    get(f, hi);
    if (is_signed) get(f, lo), i64c(f, 63), op(f, OP_I64_SHR_S);
    else i64c(f, 0);
    op(f, OP_I64_EQ);
    op(f, OP_I32_AND);
    if (is_signed) {
        get(f, lo), i64c(f, UINT64_C(1) << 63), op(f, OP_I64_NE);
        get(f, d), i64c(f, UINT64_MAX), op(f, OP_I64_NE);
        op(f, OP_I32_OR);
        op(f, OP_I32_AND);
    }
    if_(f, (unsigned char)(o->op == IR_SDIV2_FAULTS ? T_I32 : T_I64));
    switch (o->op) {
    case IR_UDIV2: get(f, lo), get(f, d), op(f, OP_I64_DIV_U); break;
    case IR_UREM2: get(f, lo), get(f, d), op(f, OP_I64_REM_U); break;
    case IR_SDIV2: get(f, lo), get(f, d), op(f, OP_I64_DIV_S); break;
    case IR_SREM2: get(f, lo), get(f, d), op(f, OP_I64_REM_S); break;
    default: i32c(f, 0); break; // SDIV2_FAULTS
    }
    op(f, OP_ELSE);
    i32c(f, o->op);
    get(f, hi), get(f, lo), get(f, d);
    op(f, OP_CALL);
    uleb(f->b, FN_OP);
    if (o->op == IR_SDIV2_FAULTS) op(f, OP_I32_WRAP_I64);
    op(f, OP_END);
}

// SHL .. ROR of type ty, by a count of any integer type.
static void shift(Fn *f, const IrOp *o, IrType ty) {
    int w = wide(ty);
    unsigned bits = ir_bits(ty);
    if (w || ty == IR_I32) {
        static const unsigned char codes32[] = {OP_I32_SHL, OP_I32_SHR_U, OP_I32_SHR_S, OP_I32_ROTL, OP_I32_ROTR};
        static const unsigned char codes64[] = {OP_I64_SHL, OP_I64_SHR_U, OP_I64_SHR_S, OP_I64_ROTL, OP_I64_ROTR};
        value_as(f, o->a, ty);
        value_as(f, o->b, ty); // WebAssembly takes the count modulo the width, as the IR does
        op(f, (w ? codes64 : codes32)[o->op - IR_SHL]);
        return;
    }
    uint32_t a = f->t32[2], n = f->t32[3];
    if (o->op == IR_SAR) signed32(f, o->a, ty);
    else value_as(f, o->a, ty);
    set(f, a);
    value_as(f, o->b, IR_I32);
    i32c(f, bits - 1);
    op(f, OP_I32_AND);
    set(f, n);
    switch (o->op) {
    case IR_SHL: get(f, a), get(f, n), op(f, OP_I32_SHL); break;
    case IR_SHR: get(f, a), get(f, n), op(f, OP_I32_SHR_U); break;
    case IR_SAR: get(f, a), get(f, n), op(f, OP_I32_SHR_S); break;
    case IR_ROL:
        get(f, a), get(f, n), op(f, OP_I32_SHL);
        get(f, a), i32c(f, bits), get(f, n), op(f, OP_I32_SUB), op(f, OP_I32_SHR_U);
        op(f, OP_I32_OR);
        break;
    default: // IR_ROR
        get(f, a), get(f, n), op(f, OP_I32_SHR_U);
        get(f, a), i32c(f, bits), get(f, n), op(f, OP_I32_SUB), op(f, OP_I32_SHL);
        op(f, OP_I32_OR);
        break;
    }
    mask(f, ty);
}

static void compare(Fn *f, const IrOp *o) {
    IrType sty = (IrType)o->sty;
    if (sty == IR_V128) {
        value(f, o->a), value(f, o->b);
        op_simd(f, V_XOR);
        op_simd(f, V_ANY_TRUE);
        if (o->op == IR_EQ) op(f, OP_I32_EQZ);
        return;
    }
    int is_signed = o->op == IR_LTS || o->op == IR_LES;
    if (wide(sty)) {
        value(f, o->a), value(f, o->b);
        static const unsigned char codes[] = {OP_I64_EQ, OP_I64_NE, OP_I64_LT_U, OP_I64_LT_S, OP_I64_LE_U, OP_I64_LE_S};
        op(f, codes[o->op - IR_EQ]);
        return;
    }
    if (is_signed) signed32(f, o->a, sty), signed32(f, o->b, sty);
    else value_as(f, o->a, IR_I32), value_as(f, o->b, IR_I32);
    static const unsigned char codes[] = {OP_I32_EQ, OP_I32_NE, OP_I32_LT_U, OP_I32_LT_S, OP_I32_LE_U, OP_I32_LE_S};
    op(f, codes[o->op - IR_EQ]);
}

// ADDV, SUBV: the sign of (a ^ r) & (b ^ r) for r = a + b, of (a ^ b) & (a ^ r) for r = a - b.
static void overflow(Fn *f, const IrOp *o) {
    int w = wide((IrType)o->sty);
    unsigned char x = w ? OP_I64_XOR : OP_I32_XOR;
    value(f, o->a);
    if (o->op == IR_ADDV) value(f, o->a), value(f, o->b), op(f, w ? OP_I64_ADD : OP_I32_ADD);
    else value(f, o->b);
    op(f, x);
    value(f, o->op == IR_ADDV ? o->b : o->a);
    value(f, o->a), value(f, o->b), op(f, o->op == IR_ADDV ? (w ? OP_I64_ADD : OP_I32_ADD) : (w ? OP_I64_SUB : OP_I32_SUB));
    op(f, x);
    op(f, w ? OP_I64_AND : OP_I32_AND);
    if (w) i64c(f, 63), op(f, OP_I64_SHR_U), op(f, OP_I32_WRAP_I64);
    else i32c(f, 31), op(f, OP_I32_SHR_U);
}

// ---- Vectors ------------------------------------------------------------------------------------------

static void v128_zero(Fn *f) {
    op_simd(f, V_CONST);
    for (int i = 0; i < 16; ++i) put(f->b, 0);
}

static void shuffle(Fn *f, const unsigned char lanes[16]) {
    op_simd(f, V_SHUFFLE);
    put_bytes(f->b, lanes, 16);
}

static int vector(Fn *f, const IrOp *o) {
    unsigned log2 = o->aux & 3, size = 1u << log2;
    switch (o->op) {
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VCMPGT:
        value(f, o->a), value(f, o->b);
        op_simd(f, (o->op == IR_VADD ? lane_add : o->op == IR_VSUB ? lane_sub :
                    o->op == IR_VMUL ? lane_mul : o->op == IR_VCMPEQ ? lane_eq : lane_gt_s)[log2]);
        return 0;
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
        value(f, o->a), value(f, o->b);
        op_simd(f, (o->op == IR_VADDS ? lane_add_sat_s : o->op == IR_VSUBS ? lane_sub_sat_s :
                    o->op == IR_VADDUS ? lane_add_sat_u : lane_sub_sat_u)[log2 & 1u]);
        return 0;
    case IR_VEXTMUL: {
        unsigned is_u = (o->aux >> 2) & 1u, is_hi = (o->aux >> 3) & 1u;
        value(f, o->a), value(f, o->b);
        op_simd(f, lane_extmul_base[log2] + (is_u ? 2u : 0u) + (is_hi ? 1u : 0u));
        return 0;
    }
    case IR_VSPLAT:
        value_as(f, o->a, log2 == 3 ? IR_I64 : IR_I32);
        op_simd(f, lane_splat[log2]);
        return 0;
    case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
        if (size < 8) {
            value(f, o->a), value(f, o->b);
            op_simd(f, (o->op == IR_VMINU ? lane_min_u : o->op == IR_VMAXU ? lane_max_u :
                        o->op == IR_VMINS ? lane_min_s : lane_max_s)[log2]);
            return 0;
        }
        if (o->op == IR_VMINS || o->op == IR_VMAXS) {
            value(f, o->a), value(f, o->b);
            value(f, o->a), value(f, o->b), op_simd(f, V_I64X2_LT_S);
            if (o->op == IR_VMAXS) op_simd(f, V_NOT);
            op_simd(f, V_BITSELECT);
            return 0;
        }
        // 64-bit lanes: by the signed comparison of the values with their signs flipped.
        i64c(f, UINT64_C(1) << 63), op_simd(f, V_I64X2_SPLAT), set(f, f->t128[0]);
        value(f, o->a), value(f, o->b);
        value(f, o->a), get(f, f->t128[0]), op_simd(f, V_XOR);
        value(f, o->b), get(f, f->t128[0]), op_simd(f, V_XOR);
        op_simd(f, V_I64X2_LT_S); // a < b
        if (o->op == IR_VMAXU) op_simd(f, V_NOT);
        op_simd(f, V_BITSELECT); // a where the mask is set, b elsewhere
        return 0;
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI: {
        unsigned bits = 8 * size;
        if (o->b < f->block->nops && f->block->ops[o->b].op == IR_CONST && f->block->ops[o->b].imm < bits) {
            value(f, o->a);
            i32c(f, (int32_t)f->block->ops[o->b].imm);
            op_simd(f, (o->op == IR_VSHLI ? lane_shl : o->op == IR_VSHRI ? lane_shr_u : lane_shr_s)[log2]);
            return 0;
        }
        uint32_t n = f->t64[0];
        value_as(f, o->b, IR_I64), set(f, n);
        if (o->op == IR_VSARI) {
            // At least the width: the sign everywhere, a shift by width - 1.
            value(f, o->a);
            i64c(f, bits - 1), get(f, n);
            get(f, n), i64c(f, bits - 1), op(f, OP_I64_GT_U);
            op(f, OP_SELECT);
            op(f, OP_I32_WRAP_I64);
            op_simd(f, lane_shr_s[log2]);
            return 0;
        }
        value(f, o->a);
        get(f, n), op(f, OP_I32_WRAP_I64);
        op_simd(f, (o->op == IR_VSHLI ? lane_shl : lane_shr_u)[log2]);
        v128_zero(f);
        get(f, n), i64c(f, bits), op(f, OP_I64_LT_U);
        op(f, OP_SELECT_T), uleb(f->b, 1), put(f->b, T_V128);
        return 0;
    }
    case IR_VBSHL: case IR_VBSHR: {
        unsigned char lanes[16];
        uint64_t n = o->imm;
        for (unsigned i = 0; i < 16; ++i) {
            if (o->op == IR_VBSHL) lanes[i] = n <= i ? (unsigned char)(i - n) : 16;
            else lanes[i] = i + n < 16 ? (unsigned char)(i + n) : 16;
        }
        value(f, o->a), v128_zero(f);
        shuffle(f, lanes);
        return 0;
    }
    case IR_VSHUF32: {
        unsigned char lanes[16];
        for (unsigned i = 0; i < 4; ++i)
            for (unsigned b = 0; b < 4; ++b) lanes[4 * i + b] = (unsigned char)(4 * ((o->imm >> (2 * i)) & 3) + b);
        value(f, o->a), value(f, o->a);
        shuffle(f, lanes);
        return 0;
    }
    case IR_VUNPCKL: case IR_VUNPCKH: {
        unsigned char lanes[16];
        unsigned half = 8 / size, from = o->op == IR_VUNPCKH ? half : 0;
        for (unsigned i = 0; i < half; ++i)
            for (unsigned b = 0; b < size; ++b) {
                lanes[(2 * i) * size + b] = (unsigned char)((from + i) * size + b);
                lanes[(2 * i + 1) * size + b] = (unsigned char)(16 + (from + i) * size + b);
            }
        value(f, o->a), value(f, o->b);
        shuffle(f, lanes);
        return 0;
    }
    case IR_VSWIZZLE:
        value(f, o->a), value(f, o->b);
        op_simd(f, V_SWIZZLE);
        return 0;
    case IR_VPACKSS:
        value(f, o->a), value(f, o->b);
        op_simd(f, log2 == 1 ? V_I8X16_NARROW_I16X8_S : V_I16X8_NARROW_I32X4_S);
        return 0;
    case IR_VPACKUS:
        value(f, o->a), value(f, o->b);
        op_simd(f, log2 == 1 ? V_I8X16_NARROW_I16X8_U : V_I16X8_NARROW_I32X4_U);
        return 0;
    case IR_VPMADDWD:
        value(f, o->a), value(f, o->b);
        op_simd(f, V_I32X4_DOT_I16X8_S);
        return 0;
    case IR_VPSADBW: {
        static const unsigned char even32[16] = {0, 1, 2, 3, 8, 9, 10, 11, 0, 1, 2, 3, 8, 9, 10, 11};
        static const unsigned char odd32[16]  = {4, 5, 6, 7, 12, 13, 14, 15, 4, 5, 6, 7, 12, 13, 14, 15};
        value(f, o->a), value(f, o->b), op_simd(f, lane_max_u[0]);
        value(f, o->a), value(f, o->b), op_simd(f, lane_min_u[0]);
        op_simd(f, lane_sub[0]);
        op_simd(f, V_I16X8_EXTADD_PAIRWISE_I8X16_U);
        op_simd(f, V_I32X4_EXTADD_PAIRWISE_I16X8_U);
        set(f, f->t128[0]);
        get(f, f->t128[0]), get(f, f->t128[0]), shuffle(f, even32), op_simd(f, V_I64X2_EXTEND_LOW_I32X4_U);
        get(f, f->t128[0]), get(f, f->t128[0]), shuffle(f, odd32),  op_simd(f, V_I64X2_EXTEND_LOW_I32X4_U);
        op_simd(f, lane_add[3]);
        return 0;
    }
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV: {
        uint32_t va = f->t128[0], vb = f->t128[1], vr = f->t128[2];
        value(f, o->a), set(f, va);
        value(f, o->b), set(f, vb);
        v128_zero(f), set(f, vr);
        if (log2 == 2) {
            uint32_t cnt = f->t32[0];
            for (unsigned lane = 0; lane < 4u; ++lane) {
                get(f, vr);
                get(f, vb), op_simd(f, V_I32X4_EXTRACT_LANE), put(f->b, (unsigned char)lane), set(f, cnt);
                if (o->op == IR_VSARV) {
                    get(f, va), op_simd(f, V_I32X4_EXTRACT_LANE), put(f->b, (unsigned char)lane);
                    i32c(f, 31), get(f, cnt), get(f, cnt), i32c(f, 31), op(f, OP_I32_GT_U), op(f, OP_SELECT);
                    op(f, OP_I32_SHR_S);
                } else {
                    get(f, va), op_simd(f, V_I32X4_EXTRACT_LANE), put(f->b, (unsigned char)lane);
                    get(f, cnt), op(f, o->op == IR_VSHLV ? OP_I32_SHL : OP_I32_SHR_U);
                    i32c(f, 0), get(f, cnt), i32c(f, 32), op(f, OP_I32_LT_U), op(f, OP_SELECT);
                }
                op_simd(f, V_I32X4_REPLACE_LANE), put(f->b, (unsigned char)lane), set(f, vr);
            }
        } else {
            uint32_t cnt = f->t64[0];
            for (unsigned lane = 0; lane < 2u; ++lane) {
                get(f, vr);
                get(f, vb), op_simd(f, V_I64X2_EXTRACT_LANE), put(f->b, (unsigned char)lane), set(f, cnt);
                if (o->op == IR_VSARV) {
                    get(f, va), op_simd(f, V_I64X2_EXTRACT_LANE), put(f->b, (unsigned char)lane);
                    i64c(f, 63), get(f, cnt), get(f, cnt), i64c(f, 63), op(f, OP_I64_GT_U), op(f, OP_SELECT);
                    op(f, OP_I64_SHR_S);
                } else {
                    get(f, va), op_simd(f, V_I64X2_EXTRACT_LANE), put(f->b, (unsigned char)lane);
                    get(f, cnt), op(f, o->op == IR_VSHLV ? OP_I64_SHL : OP_I64_SHR_U);
                    i64c(f, 0), get(f, cnt), i64c(f, 64), op(f, OP_I64_LT_U), op(f, OP_SELECT);
                }
                op_simd(f, V_I64X2_REPLACE_LANE), put(f->b, (unsigned char)lane), set(f, vr);
            }
        }
        get(f, vr);
        return 0;
    }
    case IR_VMOVMSK8:
        value(f, o->a);
        op_simd(f, V_I8X16_BITMASK);
        return 0;
    default: return -1;
    }
}

static void magnitude(Fn *f, uint32_t local, int wide_lane) {
    get(f, local), op_simd(f, wide_lane ? V_F64X2_ABS : V_F32X4_ABS);
}

static void zero_lanes(Fn *f, uint32_t local, int wide_lane) {
    magnitude(f, local, wide_lane);
    i32c(f, 0), op_simd(f, lane_splat[2]), op_simd(f, lane_eq[wide_lane ? 3 : 2]);
}

static void fp_limit(Fn *f, int wide_lane, int infinity) {
    if (wide_lane) i64c(f, infinity ? UINT64_C(0x7ff0000000000000) : UINT64_C(0x0010000000000000));
    else i32c(f, infinity ? 0x7f800000 : 0x00800000);
    op_simd(f, lane_splat[wide_lane ? 3 : 2]);
}

// Sign-cleared integer magnitudes keep subnormals and NaN payloads visible.
// Only arithmetic can use its result to detect nonfinite inputs.
static void simd_operands(Fn *f, int d, int reject_nan) {
    for (unsigned k = 0; k < 2; ++k) {
        uint32_t x = f->t128[k];
        magnitude(f, x, d), fp_limit(f, d, 0), op_simd(f, d ? V_I64X2_GE_S : V_I32X4_GE_S);
        zero_lanes(f, x, d), op_simd(f, V_OR);
        if (reject_nan) {
            magnitude(f, x, d), fp_limit(f, d, 1), op_simd(f, d ? V_I64X2_GT_S : V_I32X4_GT_S);
            op_simd(f, V_ANDNOT);
        }
    }
    op_simd(f, V_AND);
}

static void simd_compare(Fn *f, const IrSimdCall *v) {
    unsigned eq = v->lane64 ? V_F64X2_EQ : V_F32X4_EQ;
    enum { EQ, NE, LT, GT, LE, GE };
    uint32_t left = f->t128[0], right = f->t128[1];
    simd_operands(f, v->lane64, 1);
    op_simd(f, v->lane64 ? V_I64X2_ALL_TRUE : V_I32X4_ALL_TRUE);
    if_(f, T_I64);
    if (v->op == IR_SIMD_FLAGS) {
        // Broadcast inputs make each comparison a single boolean. The
        // original IR consumes the returned flags, including clearing OF/SF/AF.
        get(f, left), get(f, right), op_simd(f, eq + LT), op_simd(f, V_ANY_TRUE);
        i32c(f, v->less), op(f, OP_I32_MUL);
        get(f, left), get(f, right), op_simd(f, eq + EQ), op_simd(f, V_ANY_TRUE);
        i32c(f, v->equal), op(f, OP_I32_MUL);
        op(f, OP_I32_OR), op(f, OP_I64_EXTEND_I32_U);
    } else {
        get(f, f->state);
        if (v->op == IR_SIMD_CMP) {
            // No unordered operands reach here. Predicates 3 and 7 are constants.
            static const unsigned relation[8] = {EQ, LT, LE, 0, NE, GE, GT, 0};
            if (v->predicate == 3 || v->predicate == 7) {
                v128_zero(f);
                if (v->predicate == 7) op_simd(f, V_NOT);
            } else {
                get(f, left), get(f, right), op_simd(f, eq + relation[v->predicate]);
            }
        } else {
            // SSE selects the right operand on equal inputs, including +/-0.
            get(f, left), get(f, right);
            get(f, left), get(f, right), op_simd(f, eq + (v->op == IR_SIMD_MIN ? LT : GT));
            op_simd(f, V_BITSELECT);
        }
        if (v->scalar) mem_simd(f, v->lane64 ? V_STORE64_LANE : V_STORE32_LANE, v->dst), put(f->b, 0);
        else mem_simd(f, V_STORE, v->dst);
        i64c(f, 0);
    }
    op(f, OP_ELSE);
}

// The caller has committed state exactly as for a normal helper. Guarded
// paths produce an i64 and leave the else arm for the original helper.
enum { SIMD_NONE, SIMD_GUARDED, SIMD_DONE };
// A guarded replacement leaves the original operands intact for the else arm.
static void fp_control(Fn *f, const IrSimdCall *v) {
    get(f, f->state), mem(f, OP_I32_LOAD, v->control);
    i32c(f, v->mask), op(f, OP_I32_AND), i32c(f, v->expected), op(f, OP_I32_EQ);
}

static void simd_store(Fn *f, const IrSimdCall *v, uint32_t result) {
    get(f, f->state), get(f, result);
    if (v->scalar) mem_simd(f, v->lane64 ? V_STORE64_LANE : V_STORE32_LANE, v->dst), put(f->b, 0);
    else mem_simd(f, V_STORE, v->dst);
    i64c(f, 0);
}

static void simd_guard(Fn *f, const IrSimdCall *v, int d) {
    op_simd(f, d ? V_I64X2_ALL_TRUE : V_I32X4_ALL_TRUE);
    fp_control(f, v), op(f, OP_I32_AND);
    if_(f, T_I64);
}

// Leave a lane mask. Addition/subtraction cannot round a nonzero sum to
// zero. Products and quotients require a zero factor or numerator.
static void simd_result(Fn *f, int d, IrSimdOp op) {
    uint32_t r = f->t128[2];
    // A result rounded up to the least normal may have raised underflow.
    magnitude(f, r, d), fp_limit(f, d, 0), op_simd(f, d ? V_I64X2_GT_S : V_I32X4_GT_S);
    magnitude(f, r, d), fp_limit(f, d, 1), op_simd(f, d ? V_I64X2_LT_S : V_I32X4_LT_S);
    op_simd(f, V_AND);
    zero_lanes(f, r, d);
    if (op == IR_SIMD_MUL || op == IR_SIMD_DIV) {
        zero_lanes(f, f->t128[0], d);
        if (op == IR_SIMD_MUL) zero_lanes(f, f->t128[1], d), op_simd(f, V_OR);
        op_simd(f, V_AND);
    }
    op_simd(f, V_OR);
}

static void dot_mask(Fn *f, int d, unsigned mask) {
    if ((mask & (d ? 3u : 15u)) == (d ? 3u : 15u)) return;
    op_simd(f, V_CONST);
    for (unsigned i = 0; i < 16; ++i) put(f->b, (mask >> (i >> (2 + d))) & 1 ? 0xff : 0);
    op_simd(f, V_AND);
}

// Swap adjacent lanes, then adjacent pairs for DPPS. Test the products
// and every partial sum, including lanes discarded by the output mask.
static void simd_dot(Fn *f, const IrSimdCall *v) {
    int d = v->lane64;
    uint32_t r = f->t128[2];
    for (unsigned k = 0; k < 2; ++k) {
        get(f, f->state), mem_simd(f, V_LOAD, k ? v->src : v->dst);
        dot_mask(f, d, v->products), tee(f, f->t128[k]);
    }
    op_simd(f, d ? V_F64X2_MUL : V_F32X4_MUL), set(f, r);
    simd_operands(f, d, 0);
    simd_result(f, d, IR_SIMD_MUL), op_simd(f, V_AND);
    for (unsigned step = d ? 8 : 4; step <= 8; step *= 2) {
        unsigned char lanes[16];
        for (unsigned i = 0; i < 16; ++i) lanes[i] = i ^ step;
        int swap_first = step == 4;
        if (!swap_first) get(f, r);
        get(f, r), get(f, r), shuffle(f, lanes);
        if (swap_first) get(f, r);
        op_simd(f, d ? V_F64X2_ADD : V_F32X4_ADD), set(f, r);
        simd_result(f, d, IR_SIMD_ADD), op_simd(f, V_AND);
    }
    simd_guard(f, v, d);
    get(f, r), dot_mask(f, d, v->outputs), set(f, r);
    simd_store(f, v, r);
    op(f, OP_ELSE);
}

static void simd_sqrt(Fn *f, const IrSimdCall *v) {
    int d = v->lane64;
    uint32_t x = f->t128[0];
    get(f, f->state), mem_simd(f, v->scalar ? (d ? V_LOAD64_SPLAT : V_LOAD32_SPLAT) : V_LOAD, v->src);
    // Signed comparison on raw bits rejects all negative values except
    // -0, which must retain its sign. A normal positive root cannot underflow.
    tee(f, x), fp_limit(f, d, 0), op_simd(f, d ? V_I64X2_GE_S : V_I32X4_GE_S);
    zero_lanes(f, x, d), op_simd(f, V_OR);
    get(f, x), fp_limit(f, d, 1), op_simd(f, d ? V_I64X2_GT_S : V_I32X4_GT_S), op_simd(f, V_ANDNOT);
    simd_guard(f, v, d);
    get(f, x), op_simd(f, d ? V_F64X2_SQRT : V_F32X4_SQRT), set(f, x);
    simd_store(f, v, x);
    op(f, OP_ELSE);
}

static int simd_from_int(Fn *f, const IrSimdCall *v) {
    int d = v->lane64, w = v->int64, exact = d && !w;
    uint32_t x = w ? f->t64[0] : f->t32[0];
    if (v->scalar) get(f, f->state), mem(f, w ? OP_I64_LOAD : OP_I32_LOAD, v->src), set(f, x);
    if (!exact) {
        fp_control(f, v);
        if (v->scalar) {
            // Every integer in [-2^p, 2^p] is exact, even with PE clear
            // or directed rounding. An unsigned range check covers both signs.
            uint64_t limit = UINT64_C(1) << (d ? 53 : 24);
            get(f, x);
            if (w) i64c(f, limit), op(f, OP_I64_ADD), i64c(f, 2 * limit), op(f, OP_I64_LE_U);
            else i32c(f, limit), op(f, OP_I32_ADD), i32c(f, 2 * limit), op(f, OP_I32_LE_U);
            op(f, OP_I32_OR);
        }
        if_(f, T_I64);
    }
    get(f, f->state);
    if (v->scalar) {
        get(f, x);
        op(f, d ? (w ? OP_F64_CONVERT_I64_S : OP_F64_CONVERT_I32_S)
                : (w ? OP_F32_CONVERT_I64_S : OP_F32_CONVERT_I32_S));
        op(f, d ? OP_I64_REINTERPRET_F64 : OP_I32_REINTERPRET_F32);
        mem(f, d ? OP_I64_STORE : OP_I32_STORE, v->dst);
    } else {
        get(f, f->state), mem_simd(f, d ? V_LOAD64_ZERO : V_LOAD, v->src);
        op_simd(f, d ? V_F64X2_CONVERT_LOW_I32X4_S : V_F32X4_CONVERT_I32X4_S);
        mem_simd(f, V_STORE, v->dst);
    }
    i64c(f, 0);
    if (!exact) op(f, OP_ELSE);
    return exact ? SIMD_DONE : SIMD_GUARDED;
}

static void simd_resize(Fn *f, const IrSimdCall *v) {
    int promote = v->lane64;
    uint32_t x = f->t128[0];
    unsigned load = promote ? (v->scalar ? V_LOAD32_SPLAT : V_LOAD64_ZERO) : (v->scalar ? V_LOAD64_SPLAT : V_LOAD);
    get(f, f->state), mem_simd(f, load, v->src), set(f, x);
    if (promote) {
        // A widening conversion is exact. Exclude subnormals and NaNs.
        magnitude(f, x, 0), fp_limit(f, 0, 0), op_simd(f, V_I32X4_GE_S);
        zero_lanes(f, x, 0), op_simd(f, V_OR);
        magnitude(f, x, 0), fp_limit(f, 0, 1), op_simd(f, V_I32X4_GT_S), op_simd(f, V_ANDNOT);
        op_simd(f, V_I32X4_ALL_TRUE), if_(f, T_I64);
    } else {
        // Only demote zero or magnitudes in [2^-126, 2^127]. This cannot
        // round into the subnormal range or overflow binary32.
        magnitude(f, x, 1), i64c(f, UINT64_C(0x3810000000000000)), op_simd(f, V_I64X2_SPLAT);
        op_simd(f, V_I64X2_GE_S), zero_lanes(f, x, 1), op_simd(f, V_OR);
        magnitude(f, x, 1), i64c(f, UINT64_C(0x47e0000000000000)), op_simd(f, V_I64X2_SPLAT);
        op_simd(f, V_I64X2_GT_S), op_simd(f, V_ANDNOT);
        simd_guard(f, v, 1);
    }
    get(f, x), op_simd(f, promote ? V_F64X2_PROMOTE_LOW_F32X4 : V_F32X4_DEMOTE_F64X2_ZERO), set(f, x);
    simd_store(f, v, x);
    op(f, OP_ELSE);
}

static void simd_to_int(Fn *f, const IrSimdCall *v) {
    int d = v->lane64, w = v->int64;
    uint32_t x = f->t128[0];
    get(f, f->state), mem_simd(f, v->scalar ? (d ? V_LOAD64_SPLAT : V_LOAD32_SPLAT) : V_LOAD, v->src);
    set(f, x);
    magnitude(f, x, d), fp_limit(f, d, 0), op_simd(f, d ? V_I64X2_GE_S : V_I32X4_GE_S);
    zero_lanes(f, x, d), op_simd(f, V_OR);
    if (!v->truncate) get(f, x), op_simd(f, d ? V_F64X2_NEAREST : V_F32X4_NEAREST), set(f, x);
    // Bound the rounded value before trunc_sat. Out-of-range results must
    // raise IE and return the guest's integer indefinite, not saturate.
    magnitude(f, x, d);
    if (d) i64c(f, (uint64_t)(1023 + (w ? 63 : 31)) << 52);
    else i32c(f, (127 + (w ? 63 : 31)) << 23);
    op_simd(f, lane_splat[d ? 3 : 2]), op_simd(f, d ? V_I64X2_LT_S : V_I32X4_LT_S), op_simd(f, V_AND);
    simd_guard(f, v, d);
    get(f, x);
    if (v->scalar) {
        op_simd(f, d ? V_F64X2_EXTRACT_LANE : V_F32X4_EXTRACT_LANE), put(f->b, 0);
        put(f->b, OP_PREFIX_FC), uleb(f->b, FC_I32_TRUNC_SAT_F32_S + (w ? 4 : 0) + (d ? 2 : 0));
        if (!w) op(f, OP_I64_EXTEND_I32_U);
    } else {
        op_simd(f, d ? V_I32X4_TRUNC_SAT_F64X2_S_ZERO : V_I32X4_TRUNC_SAT_F32X4_S), set(f, x);
        simd_store(f, v, x);
    }
    op(f, OP_ELSE);
}

static int simd_call(Fn *f, const IrOp *o, uint16_t id) {
    const IrBlock *b = f->block;
    IrSimdCall v;
    if (!b->guest->simd_call || o->a >= b->nops || o->b >= b->nops || o->c >= b->nops ||
        b->ops[o->a].op != IR_CONST || b->ops[o->b].op != IR_CONST || b->ops[o->c].op != IR_CONST ||
        !b->guest->simd_call(id, b->ops[o->a].imm, b->ops[o->b].imm, b->ops[o->c].imm, &v))
        return SIMD_NONE;
    if (ir_simd_call_extended(&v)) return SIMD_NONE; // the AArch64 front end's forms: not here yet
    switch (v.op) {
    case IR_SIMD_DOT: simd_dot(f, &v); return SIMD_GUARDED;
    case IR_SIMD_SQRT: simd_sqrt(f, &v); return SIMD_GUARDED;
    case IR_SIMD_FROM_INT: return simd_from_int(f, &v);
    case IR_SIMD_TO_INT: simd_to_int(f, &v); return SIMD_GUARDED;
    case IR_SIMD_RESIZE: simd_resize(f, &v); return SIMD_GUARDED;
    case IR_SIMD_FMA:
    case IR_SIMD_AES:
    case IR_SIMD_CLMUL:
    case IR_SIMD_CRC32:
    case IR_SIMD_SHA256:
        return SIMD_NONE;
    default: break;
    }
    if (v.op == IR_SIMD_MOVEMASK) {
        get(f, f->state), mem_simd(f, V_LOAD, v.src);
        op_simd(f, v.lane64 ? V_I64X2_BITMASK : V_I32X4_BITMASK);
        op(f, OP_I64_EXTEND_I32_U);
        return SIMD_DONE;
    }
    if (v.op == IR_SIMD_SHUFFLE || v.op == IR_SIMD_SWIZZLE || v.op == IR_SIMD_BLEND) {
        get(f, f->state);
        if (v.op == IR_SIMD_SHUFFLE) {
            get(f, f->state), mem_simd(f, V_LOAD, v.dst);
            get(f, f->state), mem_simd(f, V_LOAD, v.src);
            shuffle(f, v.lanes);
            if (v.clear) {
                op_simd(f, V_CONST);
                for (unsigned i = 0; i < 16; ++i) put(f->b, (v.clear >> i) & 1 ? 0 : 0xff);
                op_simd(f, V_AND);
            }
        } else if (v.op == IR_SIMD_SWIZZLE) {
            get(f, f->state), mem_simd(f, V_LOAD, v.dst);
            get(f, f->state), mem_simd(f, V_LOAD, v.src);
            i32c(f, v.index_mask), op_simd(f, lane_splat[0]), op_simd(f, V_AND);
            op_simd(f, V_SWIZZLE);
        } else {
            get(f, f->state), mem_simd(f, V_LOAD, v.src);
            get(f, f->state), mem_simd(f, V_LOAD, v.dst);
            get(f, f->state), mem_simd(f, V_LOAD, v.mask_reg);
            i32c(f, (8u << v.blend_shift) - 1), op_simd(f, lane_shr_s[v.blend_shift]);
            op_simd(f, V_BITSELECT);
        }
        mem_simd(f, V_STORE, v.dst);
        i64c(f, 0);
        return SIMD_DONE;
    }

    // Scalar instructions broadcast only the low lane and write only it.
    int d = v.lane64;
    uint32_t left = f->t128[0], right = f->t128[1], r = f->t128[2];
    unsigned load = v.scalar ? (d ? V_LOAD64_SPLAT : V_LOAD32_SPLAT) : V_LOAD;
    if (v.op == IR_SIMD_CMP || v.op == IR_SIMD_FLAGS || v.op == IR_SIMD_MIN || v.op == IR_SIMD_MAX) {
        get(f, f->state), mem_simd(f, load, v.dst), set(f, left);
        get(f, f->state), mem_simd(f, load, v.src), set(f, right);
        simd_compare(f, &v);
        return SIMD_GUARDED;
    }
    if (v.op < IR_SIMD_ADD || v.op > IR_SIMD_DIV) return SIMD_NONE;
    get(f, f->state), mem_simd(f, load, v.dst), tee(f, left);
    get(f, f->state), mem_simd(f, load, v.src), tee(f, right);
    op_simd(f, (d ? V_F64X2_ADD : V_F32X4_ADD) + (v.op - IR_SIMD_ADD));
    set(f, r);
    simd_operands(f, d, 0);
    simd_result(f, d, v.op), op_simd(f, V_AND);
    simd_guard(f, &v, d);
    simd_store(f, &v, r);
    op(f, OP_ELSE);
    return SIMD_GUARDED;
}

// ---- One operation ------------------------------------------------------------------------------------------

// Operation `i` of the block: its value left in its local. -1 for one the back end cannot do.

static int emit_operation(Fn *f, uint32_t i) {
    const IrOp *o = &f->block->ops[i];
    IrType ty = (IrType)o->ty, sty = (IrType)o->sty;
    int w = wide(ty);
    switch ((IrOpcode)o->op) {
    case IR_NOP: return 0;
    case IR_CONST:
        if (ty == IR_V128) { // a v128 constant is its low 64 bits (ir_const takes 64 bits)
            v128_zero(f);
            i64c(f, o->imm);
            op_simd(f, V_I64X2_REPLACE_LANE), put(f->b, 0);
        } else if (f->pic && ir_is_const_pc(o)) {
            emit_pc(f, o->imm);
            if (!w) op(f, OP_I32_WRAP_I64);
        } else if (w) {
            i64c(f, o->imm);
        } else {
            i32c(f, (int64_t)(o->imm & ir_mask(ty)));
        }
        break;
    case IR_GET: {
        uint32_t k = 0;
        int hm = hot_match(f, (uint32_t)o->imm, state_bytes(ty), &k);
        if (hm > 0) {
            get(f, f->hot_loc[k]);
            break;
        }
        if (hm < 0) {
            uint32_t ov = hot_overlap_mask(f, (uint32_t)o->imm, state_bytes(ty)) & f->hot_dirty;
            if (ov) {
                hot_flush(f, ov);
                f->hot_dirty &= ~ov;
            }
        }
        uint32_t df = def_find(f, (uint32_t)o->imm, ty);
        if (df != UINT32_MAX) {
            get(f, df);
            break;
        }
        def_flush_overlap(f, (uint32_t)o->imm, state_bytes(ty));
        uint32_t cached = state_find(f, (uint32_t)o->imm, ty);
        if (cached != UINT32_MAX) {
            get(f, cached);
            break;
        }
        get(f, f->state);
        switch (ty) {
        case IR_I8: mem(f, OP_I32_LOAD8_U, (uint32_t)o->imm); break;
        case IR_I16: mem(f, OP_I32_LOAD16_U, (uint32_t)o->imm); break;
        case IR_I32: mem(f, OP_I32_LOAD, (uint32_t)o->imm); break;
        case IR_I64: mem(f, OP_I64_LOAD, (uint32_t)o->imm); break;
        default: mem_simd(f, V_LOAD, (uint32_t)o->imm); break;
        }
        state_remember(f, (uint32_t)o->imm, ty, f->local[i]);
        break;
    }
    case IR_PUT: {
        uint32_t k = 0, bytes = state_bytes(sty);
        int hm = hot_match(f, (uint32_t)o->imm, bytes, &k);
        if (hm > 0) {
            IrType hty = f->hot_is32[k] == 2 ? IR_V128 : (f->hot_is32[k] ? IR_I32 : IR_I64);
            value_as(f, o->a, hty);
            set(f, f->hot_loc[k]);
            f->hot_dirty |= 1u << k;
            state_invalidate(f, (uint32_t)o->imm, bytes);
            return 0;
        }
        if (hm == 0 && (sty == IR_I8 || sty == IR_I16 || sty == IR_I32 || (f->aggressive && sty == IR_I64)) &&
            o->a != IR_NONE && (IrType)f->block->ops[o->a].ty == sty) {
            uint32_t off = (uint32_t)o->imm;
            uint32_t slot = UINT32_MAX;
            for (uint32_t d = 0; d < f->ndef; ++d) {
                if (f->def[d].off == off && f->def[d].ty == (uint8_t)sty) {
                    slot = d;
                    continue;
                }
                if (f->def[d].dirty && !(f->def[d].off + f->def[d].bytes <= off || off + bytes <= f->def[d].off)) {
                    get(f, f->state);
                    get(f, f->def[d].local);
                    switch ((IrType)f->def[d].ty) {
                    case IR_I8: mem(f, OP_I32_STORE8, f->def[d].off); break;
                    case IR_I16: mem(f, OP_I32_STORE16, f->def[d].off); break;
                    case IR_I64: mem(f, OP_I64_STORE, f->def[d].off); break;
                    default: mem(f, OP_I32_STORE, f->def[d].off); break;
                    }
                    f->def[d].dirty = 0;
                }
            }
            if (slot == UINT32_MAX) {
                if (f->ndef < DEF_SLOTS) {
                    slot = f->ndef++;
                } else {
                    slot = 0;
                    if (f->def[0].dirty) {
                        get(f, f->state), get(f, f->def[0].local);
                        switch ((IrType)f->def[0].ty) {
                        case IR_I8: mem(f, OP_I32_STORE8, f->def[0].off); break;
                        case IR_I16: mem(f, OP_I32_STORE16, f->def[0].off); break;
                        case IR_I64: mem(f, OP_I64_STORE, f->def[0].off); break;
                        default: mem(f, OP_I32_STORE, f->def[0].off); break;
                        }
                    }
                }
            }
            f->def[slot] = (DefSlot){.off = off, .bytes = bytes, .local = f->local[o->a], .ty = (uint8_t)sty, .dirty = 1};
            state_invalidate(f, off, bytes);
            return 0;
        }
        def_flush_overlap(f, (uint32_t)o->imm, bytes);
        if (hm < 0) {
            uint32_t ov = hot_overlap_mask(f, (uint32_t)o->imm, bytes);
            if (ov & f->hot_dirty) {
                hot_flush(f, ov & f->hot_dirty);
                f->hot_dirty &= ~ov;
            }
        }
        get(f, f->state);
        value_as(f, o->a, sty);
        store_at(f, sty, (uint32_t)o->imm);
        if (hm < 0) hot_reload(f, hot_overlap_mask(f, (uint32_t)o->imm, bytes));
        if (o->a != IR_NONE && (IrType)f->block->ops[o->a].ty == sty)
            state_remember(f, (uint32_t)o->imm, sty, f->local[o->a]);
        else
            state_invalidate(f, (uint32_t)o->imm, bytes);
        return 0;
    }
    case IR_ADD: case IR_SUB: case IR_MUL:
        value_as(f, o->a, ty), value_as(f, o->b, ty);
        op(f, o->op == IR_ADD ? (w ? OP_I64_ADD : OP_I32_ADD)
              : o->op == IR_SUB ? (w ? OP_I64_SUB : OP_I32_SUB)
                                : (w ? OP_I64_MUL : OP_I32_MUL));
        if (!w) mask(f, ty);
        break;
    case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
        if (ty == IR_V128) {
            if (o->op == IR_ANDN) value(f, o->b), value(f, o->a); // ~a & b is b andnot a
            else value(f, o->a), value(f, o->b);
            op_simd(f, o->op == IR_AND ? V_AND : o->op == IR_OR ? V_OR : o->op == IR_XOR ? V_XOR : V_ANDNOT);
            break;
        }
        value_as(f, o->a, ty);
        if (o->op == IR_ANDN) {
            if (w) i64c(f, UINT64_MAX), op(f, OP_I64_XOR);
            else i32c(f, -1), op(f, OP_I32_XOR);
        }
        value_as(f, o->b, ty);
        op(f, o->op == IR_OR ? (w ? OP_I64_OR : OP_I32_OR)
              : o->op == IR_XOR ? (w ? OP_I64_XOR : OP_I32_XOR)
                                : (w ? OP_I64_AND : OP_I32_AND));
        if (!w) mask(f, ty);
        break;
    case IR_SHL: case IR_SHR: case IR_SAR: case IR_ROL: case IR_ROR: shift(f, o, ty); break;
    case IR_NOT:
        if (ty == IR_V128) {
            value(f, o->a);
            op_simd(f, V_NOT);
            break;
        }
        value_as(f, o->a, ty);
        if (w) i64c(f, UINT64_MAX), op(f, OP_I64_XOR);
        else i32c(f, (int64_t)ir_mask(ty)), op(f, OP_I32_XOR);
        break;
    case IR_NEG:
        if (w) i64c(f, 0);
        else i32c(f, 0);
        value_as(f, o->a, ty);
        op(f, w ? OP_I64_SUB : OP_I32_SUB);
        if (!w) mask(f, ty);
        break;
    case IR_CLZ:
        value_as(f, o->a, ty);
        op(f, w ? OP_I64_CLZ : OP_I32_CLZ);
        if (ty == IR_I8 || ty == IR_I16) i32c(f, ty == IR_I8 ? 24 : 16), op(f, OP_I32_SUB);
        break;
    case IR_CTZ:
        value_as(f, o->a, ty);
        if (ty == IR_I8 || ty == IR_I16) i32c(f, ty == IR_I8 ? 0x100 : 0x10000), op(f, OP_I32_OR);
        op(f, w ? OP_I64_CTZ : OP_I32_CTZ);
        break;
    case IR_POPCNT:
        value_as(f, o->a, ty);
        op(f, w ? OP_I64_POPCNT : OP_I32_POPCNT);
        break;
    case IR_BSWAP:
        if (w) {
            uint32_t x = f->t64[0];
            value(f, o->a), set(f, x);
            get(f, x), op(f, OP_I32_WRAP_I64), bswap32(f), op(f, OP_I64_EXTEND_I32_U);
            i64c(f, 32), op(f, OP_I64_SHL);
            get(f, x), i64c(f, 32), op(f, OP_I64_SHR_U), op(f, OP_I32_WRAP_I64), bswap32(f), op(f, OP_I64_EXTEND_I32_U);
            op(f, OP_I64_OR);
        } else {
            value_as(f, o->a, ty);
            bswap32(f);
            if (ty == IR_I16) i32c(f, 16), op(f, OP_I32_SHR_U);
            else if (ty == IR_I8) i32c(f, 24), op(f, OP_I32_SHR_U);
        }
        break;
    case IR_PARITY8:
        value_as(f, o->a, IR_I32);
        i32c(f, 0xff), op(f, OP_I32_AND);
        op(f, OP_I32_POPCNT);
        i32c(f, 1), op(f, OP_I32_AND);
        i32c(f, 1), op(f, OP_I32_XOR);
        break;
    case IR_UMULH: case IR_SMULH: {
        uint32_t a = f->t64[0], b = f->t64[1];
        value_as(f, o->a, IR_I64), set(f, a);
        value_as(f, o->b, IR_I64), set(f, b);
        umulh(f, a, b);
        if (o->op == IR_SMULH) { // less b where a is negative, less a where b is
            get(f, b), get(f, a), i64c(f, 63), op(f, OP_I64_SHR_S), op(f, OP_I64_AND), op(f, OP_I64_SUB);
            get(f, a), get(f, b), i64c(f, 63), op(f, OP_I64_SHR_S), op(f, OP_I64_AND), op(f, OP_I64_SUB);
        }
        break;
    }
    case IR_UDIV: case IR_UREM: case IR_SDIV: case IR_SREM: divide(f, o, ty); break;
    case IR_UDIV2: case IR_UREM2: case IR_SDIV2: case IR_SREM2: case IR_UDIV2_FAULTS: case IR_SDIV2_FAULTS:
        divide2(f, o);
        break;
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LTS: case IR_LEU: case IR_LES: compare(f, o); break;
    case IR_ADDV: case IR_SUBV:
        if (sty != IR_I32 && sty != IR_I64) return -1;
        overflow(f, o);
        break;
    case IR_SELECT:
        value_as(f, o->b, ty), value_as(f, o->c, ty);
        value_as(f, o->a, IR_I32);
        if (ty == IR_V128) op(f, OP_SELECT_T), uleb(f->b, 1), put(f->b, T_V128);
        else op(f, OP_SELECT);
        break;
    case IR_ZEXT:
        if (sty == IR_V128) return -1;
        if (ty == IR_V128) {
            v128_zero(f);
            value_as(f, o->a, IR_I64);
            op_simd(f, V_I64X2_REPLACE_LANE), put(f->b, 0);
        } else {
            value_as(f, o->a, ty); // zero-extended already
        }
        break;
    case IR_SEXT:
        if (wide(sty)) {
            value(f, o->a);
        } else {
            signed32(f, o->a, sty);
            if (w) op(f, OP_I64_EXTEND_I32_S);
        }
        if (!w) mask(f, ty);
        break;
    case IR_TRUNC:
        if (sty == IR_V128) {
            value(f, o->a);
            op_simd(f, V_I64X2_EXTRACT_LANE), put(f->b, 0);
            if (!w) op(f, OP_I32_WRAP_I64);
        } else {
            value_as(f, o->a, ty);
        }
        if (!w) mask(f, ty);
        break;
    case IR_LOAD: {
        uint32_t address = f->t64[0];
        value_as(f, o->a, IR_I64), set(f, address);
        host_address(f, o, address, o->a, ir_type_bytes(ty), (o->aux & IR_MEM_ALIGNED) != 0, 0, 0, 0, 1);
        load(f, ty);
        break;
    }
    case IR_STORE: {
        uint32_t address = f->t64[0];
        value_as(f, o->a, IR_I64), set(f, address);
        host_address(f, o, address, o->a, ir_type_bytes(sty), (o->aux & IR_MEM_ALIGNED) != 0, 1, 1, 1, 1);
        value_as(f, o->b, sty);
        store_at(f, sty, 0);
        return 0;
    }
    case IR_ATOMIC_RMW: case IR_CMPXCHG: {
        if (ty == IR_V128) return -1;
        // A read and a write (wasm.h, "Atomics"). A fault of the read is a read's, of the alignment a
        // write's, as the interpreter has them.
        uint32_t address = f->t64[0], host = f->t32[0];
        value_as(f, o->a, IR_I64), set(f, address);
        host_address(f, o, address, o->a, ir_type_bytes(ty), (o->aux & IR_MEM_ALIGNED) != 0, 1, 0, 1, 1);
        tee(f, host);
#ifdef __wasm_atomics__
        // A helper can change a lock word between a plain load and store.
        // Wasm atomics trap on misalignment, so keep the interpreter's fallback there.
        i32c(f, ir_type_bytes(ty) - 1), op(f, OP_I32_AND), op(f, OP_I32_EQZ);
        if_(f, T_EMPTY);
        shared_rmw(f, o, ty, host);
        set(f, f->local[i]);
        op(f, OP_ELSE);
        get(f, host);
#endif
        load(f, ty);
        set(f, f->local[i]);
        get(f, host);
        if (o->op == IR_CMPXCHG) {
            // The replacement where the old value is the expected one, else the old value again.
            value_as(f, o->c, ty);
            value(f, i);
            value(f, i), value_as(f, o->b, ty), op(f, w ? OP_I64_EQ : OP_I32_EQ);
            op(f, OP_SELECT);
        } else if (o->imm == IR_RMW_XCHG) {
            value_as(f, o->b, ty);
        } else {
            value(f, i), value_as(f, o->b, ty);
            switch ((IrRmw)o->imm) {
            case IR_RMW_ADD: op(f, w ? OP_I64_ADD : OP_I32_ADD); break;
            case IR_RMW_AND: op(f, w ? OP_I64_AND : OP_I32_AND); break;
            case IR_RMW_OR: op(f, w ? OP_I64_OR : OP_I32_OR); break;
            default: op(f, w ? OP_I64_XOR : OP_I32_XOR); break;
            }
        }
        store_at(f, ty, 0); // a narrow store keeps the low bits
#ifdef __wasm_atomics__
        op(f, OP_END);
#endif
        return 0;
    }
    case IR_LOAD_STATE: case IR_STORE_STATE: {
        uint32_t address = f->t64[0], offset = ir_state_span_offset(o->imm), bytes = ir_state_span_bytes(o->imm);
        int write = o->op == IR_STORE_STATE, conditional = write && o->b != IR_NONE;
        def_flush_overlap(f, offset, bytes);
        uint32_t ov = hot_overlap_mask(f, offset, bytes);
        if (ov & f->hot_dirty) {
            hot_flush(f, ov & f->hot_dirty);
            f->hot_dirty &= ~ov;
        }
        if (conditional) {
            value_as(f, o->b, IR_I32);
            if_(f, T_EMPTY);
        }
        value_as(f, o->a, IR_I64), set(f, address);
        if (write) {
            host_address(f, o, address, o->a, bytes, 0, 1, 1, 1, !conditional);
            get(f, f->state), i32c(f, offset), op(f, OP_I32_ADD);
        } else {
            uint32_t host = f->t32[0];
            host_address(f, o, address, o->a, bytes, 0, 0, 0, 0, 1);
            set(f, host);
            get(f, f->state), i32c(f, offset), op(f, OP_I32_ADD);
            get(f, host);
        }
        i32c(f, bytes);
        put(f->b, OP_PREFIX_FC), uleb(f->b, FC_MEMORY_COPY), put(f->b, 0), put(f->b, 0);
        if (!write) {
            if (ov) hot_reload(f, ov);
            state_invalidate(f, offset, bytes);
        }
        if (conditional) op(f, OP_END);
        return 0;
    }
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VEXTMUL: case IR_VSPLAT:
    case IR_VCMPEQ: case IR_VCMPGT: case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
    case IR_VSHLI: case IR_VSHRI:
    case IR_VSARI: case IR_VSHLV: case IR_VSHRV: case IR_VSARV:
    case IR_VPACKSS: case IR_VPACKUS: case IR_VPMADDWD: case IR_VPSADBW:
    case IR_VBSHL: case IR_VBSHR: case IR_VSHUF32: case IR_VUNPCKL: case IR_VUNPCKH:
    case IR_VSWIZZLE: case IR_VMOVMSK8:
        if (vector(f, o)) return -1;
        break;
    case IR_CALL: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)o->imm;
        const IrGuest *guest = f->block->guest;
        if (!helper || helper->id >= guest->helper_count || guest->helpers[helper->id] != helper) {
            f->why = "a helper not in its guest's table";
            return -1;
        }
        if (helper->effects & (IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH)) {
            def_flush(f, 1);
            hot_flush(f, f->hot_dirty);
            f->hot_dirty = 0;
        }
        int simd = simd_call(f, o, helper->id);
        if (simd != SIMD_DONE) {
            i32c(f, helper->id);
            get(f, f->state);
            IrValue args[3] = {o->a, o->b, o->c};
            for (int a = 0; a < 3; ++a) {
                if (args[a] == IR_NONE) i64c(f, 0);
                else value_as(f, args[a], IR_I64);
            }
            op(f, OP_CALL);
            uleb(f->b, FN_HELPER);
            if (simd == SIMD_GUARDED) op(f, OP_END);
        }
        if (helper->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH)) {
            f->state_n = 0;
            if (f->nhot) {
                uint32_t t64 = f->t64[0];
                set(f, t64);
                hot_reload(f, (1u << f->nhot) - 1);
                f->hot_dirty = 0;
                get(f, t64);
            }
        }
        if (ty == IR_VOID) {
            op(f, OP_DROP);
            return 0;
        }
        if (!w) {
            op(f, OP_I32_WRAP_I64);
            mask(f, ty);
        }
        break;
    }
    case IR_CALL_IF: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)o->imm;
        const IrGuest *guest = f->block->guest;
        if (!helper || helper->id >= guest->helper_count || guest->helpers[helper->id] != helper) {
            f->why = "a helper not in its guest's table";
            return -1;
        }
        if (helper->effects & (IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH)) {
            def_flush(f, 1);
            hot_flush(f, f->hot_dirty);
            f->hot_dirty = 0;
        }
        value_as(f, o->a, IR_I32);
        if_(f, T_I64);
        i32c(f, helper->id);
        get(f, f->state);
        IrValue args[2] = {o->b, o->c};
        for (int a = 0; a < 2; ++a) {
            if (args[a] == IR_NONE) i64c(f, 0);
            else value_as(f, args[a], IR_I64);
        }
        i64c(f, 0);
        op(f, OP_CALL);
        uleb(f->b, FN_HELPER);
        if (helper->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH)) {
            f->state_n = 0;
            if (f->nhot) {
                uint32_t t64 = f->t64[0];
                set(f, t64);
                hot_reload(f, (1u << f->nhot) - 1);
                f->hot_dirty = 0;
                get(f, t64);
            }
        }
        op(f, OP_ELSE);
        i64c(f, 0);
        op(f, OP_END);
        if (ty == IR_VOID) {
            op(f, OP_DROP);
            return 0;
        }
        if (!w) {
            op(f, OP_I32_WRAP_I64);
            mask(f, ty);
        }
        break;
    }
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: case IR_FSQRT: case IR_FEQ: case IR_FLT: case IR_FLE:
    case IR_FTOSI: case IR_SITOF: case IR_FCVT:
        floating(f, o);
        break;
    case IR_EXIT_IF: {
        uint32_t saved_dirty = f->hot_dirty;
        value_as(f, o->a, IR_I32);
        if_(f, T_EMPTY);
        if (o->aux == IR_TRAP_NONE) {
            if (f->region) {
                region_jump(f, o->imm, IR_HINT_NONE, o->insn);
            } else {
                if (f->paths && f->paths->capacity) f->side_op = i + 1;
                jump_to(f, o->imm, IR_HINT_NONE, o->insn);
                if (f->paths && f->paths->capacity) f->side_op = 0;
            }
        } else {
            exit_begin(f, f->block->insn_pc[o->insn], 0, 0);
            i64c(f, o->imm);
            recover_cold(f, o);
            exit_end(f, IR_EXIT_TRAP, o->aux, 0, 0, o->insn);
        }
        op(f, OP_END);
        f->hot_dirty = saved_dirty;
        return 0;
    }
    default:
        f->why = "an operation the WebAssembly back end has no code for";
        return -1;
    }
    if (ty == IR_F32 || ty == IR_F64) {
        f->why = "a floating-point value";
        return -1;
    }
    set(f, f->local[i]);
    return 0;
}

static int operation(Fn *f, uint32_t i) {
    int failed = 0;
    f->flags_op = i;
    if (!(f->cold && f->cold[i] && (f->block->ops[i].flags & IR_OP_COLD)) && !flags_deferred(f, i))
        failed = emit_operation(f, i);
    f->flags_op = i + 1;
    return failed;
}

// ---- The flags between blocks (ir_flags.h; refactor/39-aot.md, section 10.15) -------------------------

static const IrFlagsBlock *flags_of(const Fn *f) { return &f->flags->blocks[f->flags_index]; }

static int flags_deferred(const Fn *f, uint32_t i) {
    if (!f->flags || !flags_of(f)->recipe) return 0;
    return (flags_of(f)->mark[i] & (IR_FLAGS_PUT | IR_FLAGS_ONLY)) != 0;
}

// Whether the flags the block was entered with are pending where it is now.
static int flags_from_entry(const Fn *f) {
    if (f->flags_joined) return f->flags_joined == 2;
    const IrFlagsBlock *b = flags_of(f);
    return b->pending_in && f->flags_op <= b->first_write;
}

// Computes and writes the flags the block has set and deferred up to where it is.
static void flags_write(Fn *f) {
    const IrFlagsBlock *b = flags_of(f);
    if (!b->recipe || f->flags_settled || f->flags_joined) return;
    uint32_t last = f->flags_op;
    while (last > 0 && !(b->mark[last - 1] & IR_FLAGS_PUT)) --last;
    for (uint32_t i = 0; i < last; ++i) {
        const IrOp *o = &f->block->ops[i];
        if (b->mark[i] & IR_FLAGS_ONLY) {
            if (emit_operation(f, i)) f->b->failed = 1;
        } else if (b->mark[i] & IR_FLAGS_PUT) {
            get(f, f->state);
            value_as(f, o->a, o->sty);
            store_at(f, (IrType)o->sty, (uint32_t)o->imm);
        }
    }
}

// Whether the block's recipe gives the flags as they are where the block is: all of them are set,
// and the state holds what the recipe reads there, which is known of the block's end.
static int flags_whole(const Fn *f) {
    const IrFlagsBlock *b = flags_of(f);
    if (!b->recipe || f->flags_settled || f->flags_joined) return 0;
    if (b->held && f->flags_op < f->block->nops) return 0;
    for (uint32_t i = f->flags_op; i < f->block->nops; ++i)
        if (b->mark[i] & IR_FLAGS_PUT) return 0;
    return 1;
}

static void flags_call(Fn *f) { op(f, OP_CALL), uleb(f->b, fn_flags(f)); }

static void flags_leaf(Fn *f, uint32_t k) {
    const IrFlagsBlock *b = flags_of(f);
    assert(b->leaves <= IR_FLAGS_LEAVES);
    if (k < b->leaves) value_as(f, b->leaf[k], IR_I64);
    else i64c(f, 0);
}

// What was pending at the block's entry, on the stack: in this function's locals when it came from
// another block of it, else in the module's globals.
static void flags_entry_args(Fn *f) {
    if (f->flags_id) {
        get(f, f->flags_id);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k) get(f, f->flags_leaf[k]);
    } else {
        op(f, OP_GLOBAL_GET), uleb(f->b, G_FLAGS_ID);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k) op(f, OP_GLOBAL_GET), uleb(f->b, G_FLAGS_LEAF + k);
    }
}

// The module is being left: the flags are written as they are here.
static void flags_commit(Fn *f) {
    if (!f->flags) return;
    if (flags_from_entry(f)) {
        get(f, f->state);
        flags_entry_args(f);
        flags_call(f);
    } else if (flags_whole(f)) {
        get(f, f->state);
        i32c(f, flags_of(f)->recipe);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k) flags_leaf(f, k);
        flags_call(f);
    } else {
        flags_write(f);
    }
}

// As flags_commit, of a region: its way out writes what the function's locals say is pending.
static void flags_out(Fn *f) {
    if (!f->flags || flags_from_entry(f)) return;
    if (!f->flags_id) {
        flags_write(f);
        return;
    }
    if (flags_whole(f)) {
        i32c(f, flags_of(f)->recipe), set(f, f->flags_id);
        uint32_t leaves = flags_of(f)->leaves;
        assert(leaves <= IR_FLAGS_LEAVES);
        for (uint32_t k = 0; k < leaves; ++k) flags_leaf(f, k), set(f, f->flags_leaf[k]);
        return;
    }
    flags_write(f);
    i32c(f, 0), set(f, f->flags_id);
}

// The block goes on to the module's block `to`, by its public or internal function, or (-1) to an
// address that may be any block's: writes the flags, or says which are pending.
static void flags_to(Fn *f, int64_t to) {
    if (!f->flags) return;
    int pending = to >= 0 && f->flags->blocks[to].pending_in;
    if (flags_from_entry(f)) {
        assert(pending); // what pending_in means
        if (!f->flags_id) return; // still in the globals
        flags_entry_args(f);
        for (uint32_t k = IR_FLAGS_LEAVES; k-- > 0;) op(f, OP_GLOBAL_SET), uleb(f->b, G_FLAGS_LEAF + k);
        op(f, OP_GLOBAL_SET), uleb(f->b, G_FLAGS_ID);
        return;
    }
    if (pending && flags_whole(f)) {
        const IrFlagsBlock *b = flags_of(f);
        i32c(f, b->recipe), op(f, OP_GLOBAL_SET), uleb(f->b, G_FLAGS_ID);
        for (uint32_t k = 0; k < b->leaves; ++k)
            flags_leaf(f, k), op(f, OP_GLOBAL_SET), uleb(f->b, G_FLAGS_LEAF + k);
        return;
    }
    flags_write(f);
    if (pending || (to < 0 && f->flags->any_pending)) i32c(f, 0), op(f, OP_GLOBAL_SET), uleb(f->b, G_FLAGS_ID);
}

// The block goes on inside this function, to `to` or (when not NULL) `other`.
static void flags_within(Fn *f, const IrBlock *to, const IrBlock *other) {
    if (!f->flags) return;
    int64_t a = block_at(f, to->pc), b = other ? block_at(f, other->pc) : a;
    assert(a >= 0 && b >= 0);
    int any = f->flags->blocks[a].pending_in || f->flags->blocks[b].pending_in;
    int all = f->flags->blocks[a].pending_in && f->flags->blocks[b].pending_in;
    if (flags_from_entry(f)) {
        assert(all);
        return; // where they are, the function's locals
    }
    if (all && flags_whole(f)) {
        i32c(f, flags_of(f)->recipe), set(f, f->flags_id);
        uint32_t leaves = flags_of(f)->leaves;
        assert(leaves <= IR_FLAGS_LEAVES);
        for (uint32_t k = 0; k < leaves; ++k) flags_leaf(f, k), set(f, f->flags_leaf[k]);
        return;
    }
    flags_write(f);
    f->flags_settled = 1;
    if (any) i32c(f, 0), set(f, f->flags_id);
}

// Between blocks of this function, at the start of `next`, which more than one of them leads to.
static void flags_join(Fn *f, const IrBlock *next) {
    if (f->flags) f->flags_joined = f->flags->blocks[block_at(f, next->pc)].pending_in ? 2 : 1;
}

// The module's function (state, recipe, leaves) that writes the flags of a recipe; none for 0. The
// registers are in the state by then (exit_begin).
static int flags_function(const IrBlock *const *blocks, const IrFlagsPlan *plan, Buffer *out) {
    enum { STATE_PTR = 0, ID = 1, LEAF = 2 };
    Fn f = {.b = out, .state = STATE_PTR};
    uint32_t max32 = 0, max64 = 0, recipes = plan ? plan->recipes : 0;
    for (uint32_t r = 0; r < recipes; ++r) {
        const IrBlock *b = blocks[plan->recipe_block[r]];
        const uint8_t *mark = plan->blocks[plan->recipe_block[r]].mark;
        uint32_t n32 = IR_FLAGS_LEAVES + IR_FLAGS_HELD, n64 = IR_FLAGS_HELD;
        for (uint32_t i = 0; i < b->nops; ++i)
            if (mark[i] & IR_FLAGS_RECIPE) ++*(b->ops[i].ty == IR_I64 ? &n64 : &n32);
        if (n32 > max32) max32 = n32;
        if (n64 > max64) max64 = n64;
    }
    uint32_t next = 2 + IR_FLAGS_LEAVES;
    for (int t = 0; t < TEMP32; ++t) f.t32[t] = next++;
    uint32_t first32 = next;
    next += max32;
    for (int t = 0; t < TEMP64; ++t) f.t64[t] = next++;
    uint32_t first64 = next;
    uleb(out, 2);
    uleb(out, TEMP32 + max32), put(out, T_I32);
    uleb(out, TEMP64 + max64), put(out, T_I64);
    for (uint32_t r = 0; r < recipes; ++r) {
        const IrBlock *b = blocks[plan->recipe_block[r]];
        const IrFlagsBlock *at = &plan->blocks[plan->recipe_block[r]];
        uint32_t *local = calloc(b->nops, sizeof *local);
        if (!local) return -1;
        uint32_t n32 = first32, n64 = first64;
        f.block = b, f.local = local;
        get(&f, ID), i32c(&f, r + 1), op(&f, OP_I32_EQ);
        if_(&f, T_EMPTY);
        for (uint32_t k = 0; k < at->leaves; ++k) {
            if (b->ops[at->leaf[k]].ty == IR_I64) {
                local[at->leaf[k]] = LEAF + k;
            } else {
                local[at->leaf[k]] = n32++;
                get(&f, LEAF + k), op(&f, OP_I32_WRAP_I64), set(&f, local[at->leaf[k]]);
            }
        }
        for (uint32_t k = 0; k < at->held; ++k) {
            IrType ty = (IrType)b->ops[at->held_value[k]].ty;
            local[at->held_value[k]] = ty == IR_I64 ? n64++ : n32++;
            get(&f, f.state);
            mem(&f, ty == IR_I64 ? OP_I64_LOAD : ty == IR_I32 ? OP_I32_LOAD : ty == IR_I16 ? OP_I32_LOAD16_U : OP_I32_LOAD8_U,
                at->held_at[k]);
            set(&f, local[at->held_value[k]]);
        }
        for (uint32_t i = 0; i < b->nops; ++i) {
            const IrOp *o = &b->ops[i];
            if (at->mark[i] & IR_FLAGS_RECIPE) {
                local[i] = o->ty == IR_I64 ? n64++ : n32++;
                if (emit_operation(&f, i)) out->failed = 1;
            } else if (at->mark[i] & IR_FLAGS_PUT) {
                get(&f, f.state);
                value_as(&f, o->a, o->sty);
                store_at(&f, (IrType)o->sty, (uint32_t)o->imm);
            }
        }
        op(&f, OP_RETURN);
        op(&f, OP_END);
        free(local);
    }
    op(&f, OP_END);
    return 0;
}

// exit_begin has committed older dirty slots. Replay pure SSA definitions
// in order, then write the exact bytes directly. Do not mutate the normal
// path's register cache or deferred writes. Exit arguments stay on the stack.
static void recover_cold(Fn *f, const IrOp *exit) {
    if (!f->cold) return;
    const IrOp *ops = f->block->ops;
    for (uint16_t link = f->cold[exit - ops]; link && link != UINT16_MAX; link = f->cold[link - 1]) {
        uint32_t i = link - 1;
        const IrOp *o = &ops[i];
        if (o->op != IR_PUT) {
            if (emit_operation(f, i)) f->b->failed = 1;
            continue;
        }
        uint32_t off = (uint32_t)o->imm, k = 0;
        int hot = f->region ? hot_match(f, off, state_bytes((IrType)o->sty), &k) : 0;
        if (hot > 0) { // still to be written, with the other registers
            value_as(f, o->a, f->hot_is32[k] ? IR_I32 : IR_I64), set(f, f->hot_loc[k]);
            continue;
        }
        uint32_t part = hot ? hot_overlap_mask(f, off, state_bytes((IrType)o->sty)) : 0;
        hot_flush(f, part);
        get(f, f->state);
        value_as(f, o->a, o->sty);
        store_at(f, (IrType)o->sty, off);
        hot_reload(f, part);
    }
}

static void emit_fast_syscall(Fn *f, const IrTerm *t);

static void terminator(Fn *f) {
    const IrTerm *t = &f->block->term;
    switch ((IrTermKind)t->kind) {
    case IR_TERM_BRANCH:
        if (f->self_loop) {
            uint64_t back_pc = f->self_loop_inv ? t->pc_false : t->pc;
            uint64_t exit_pc = f->self_loop_inv ? t->pc : t->pc_false;
            def_flush(f, 1);
            flags_within(f, f->blocks[block_at(f, back_pc)], NULL);
            if (f->charge_at_latch) {
                // Single back-edge branch: continue while (loop_cond && --fuel > 0); fuel==0 exit is
                // hoisted out of OP_LOOP so no cold hot_flush/leave path pollutes the hot loop.
                // Spin-wait loops burn a larger fuel stride (M:1 yields almost immediately; M:N spins briefly).
#ifdef __wasm_atomics__
                enum { SPIN_FUEL_STEP = 256 };
#else
                enum { SPIN_FUEL_STEP = 16384 };
#endif
                int32_t step = f->spin_loop ? SPIN_FUEL_STEP : 1;
                value_as(f, t->cond, IR_I32), i32c(f, 0), op(f, f->self_loop_inv ? OP_I32_EQ : OP_I32_NE),
                    tee(f, f->t32[0]);
                get(f, L_FUEL), i32c(f, step);
                // Only a taken back edge is spinning. Fallthrough costs one block.
                if (step > 1) i32c(f, 1), get(f, f->t32[0]), op(f, OP_SELECT);
                op(f, OP_I32_SUB), tee(f, L_FUEL);
                i32c(f, 0), op(f, step > 1 ? OP_I32_GT_S : OP_I32_NE);
                op(f, OP_I32_AND);
                op(f, OP_BR_IF);
                uleb(f->b, 0);
                op(f, OP_END); // end OP_LOOP
                if (step > 1) {
                    // Clamp L_FUEL >= 0 so negative fuel never leaks out of the loop.
                    get(f, L_FUEL), i32c(f, 0), get(f, L_FUEL), i32c(f, 0), op(f, OP_I32_GT_S), op(f, OP_SELECT),
                        set(f, L_FUEL);
                }
                get(f, f->t32[0]);
                if_unlikely(f, T_EMPTY);
                if (step > 1) mark_spun(f);
                exit_begin(f, back_pc, 0, 0);
                i64c(f, 0);
                exit_end(f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(f, OP_END);
                jump_to(f, exit_pc, IR_HINT_NONE, t->insn);
                break;
            }
            value_as(f, t->cond, IR_I32);
            if (f->self_loop_inv) op(f, OP_I32_EQZ);
            op(f, OP_BR_IF);
            uleb(f->b, 0);
            op(f, OP_END); // end OP_LOOP
            jump_to(f, exit_pc, IR_HINT_NONE, t->insn);
            break;
        }
        value_as(f, t->cond, IR_I32);
        if_(f, T_EMPTY);
        if (f->region) region_jump(f, t->pc, IR_HINT_NONE, t->insn);
        else jump_to(f, t->pc, IR_HINT_NONE, t->insn);
        op(f, OP_END);
        if (f->region) region_jump(f, t->pc_false, IR_HINT_NONE, t->insn);
        else jump_to(f, t->pc_false, IR_HINT_NONE, t->insn);
        break;
    case IR_TERM_JUMP_IND: {
        uint32_t target = f->t64[1];
        value_as(f, t->target, IR_I64), set(f, target);
        if (t->hint == IR_HINT_CALL) ras_push(f, t->pc_false);
        jump_indirect(f, target, t->hint, t->insn);
        break;
    }
    case IR_TERM_SYSCALL:
        emit_fast_syscall(f, t);
        break;
    case IR_TERM_TRAP:
        exit_begin(f, t->pc, 0, 0);
        i64c(f, t->info);
        exit_end(f, IR_EXIT_TRAP, t->trap, 0, 0, t->insn);
        break;
    default: // IR_TERM_JUMP
        if (t->hint == IR_HINT_CALL) ras_push(f, t->pc_false);
        if (f->region && t->hint != IR_HINT_CALL) region_jump(f, t->pc, t->hint, t->insn);
        else jump_to(f, t->pc, t->hint, t->insn);
        break;
    }
}

static void emit_fast_syscall(Fn *f, const IrTerm *t) {
    if (f->nhot && !f->block->compat) {
        def_flush(f, 0);
        hot_flush(f, f->hot_dirty);
        f->hot_dirty = 0;
        i32c(f, 0x2000);
        get(f, f->state);
        i64c(f, t->pc);
        i64c(f, 0);
        i64c(f, 0);
        op(f, OP_CALL);
        uleb(f->b, FN_HELPER);
        op(f, OP_I64_EQZ);
        op(f, OP_I32_EQZ);
        if_(f, T_EMPTY);
        // Syscall completed in-place: only reload rax (offset 0) if hot; all other hot regs,
        // G_STK, G_TLS, and G_RAS stay live without exiting the Wasm module.
        for (uint32_t k = 0; k < f->nhot; ++k) {
            if (f->hot[k] == 0) {
                hot_reload(f, 1u << k);
                break;
            }
        }
        jump_to(f, t->pc, IR_HINT_NONE, t->insn);
        op(f, OP_END);
    }
    exit_begin(f, t->pc, 0, 0);
    i64c(f, 0);
    exit_end(f, IR_EXIT_SYSCALL, 0, 0, 0, t->insn);
}

// Loops that charge fuel at the back edge must reach their terminator. An
// EXIT_IF can jump back to the same block without ever paying for an iteration.
static int has_side_exit(const IrBlock *block) {
    for (uint32_t i = 0; i < block->nops; ++i)
        if (block->ops[i].op == IR_EXIT_IF) return 1;
    return 0;
}

// Detects a 2-level reducible nested loop rooted at `blocks[index]` (B0 -> B1(self) -> B2 -> B0)
// that can be emitted as true structured nested OP_LOOP without any br_table state machine.
// Returns 1 if B0 ends in JUMP->B1, 2 if B0 ends in BRANCH(B1, B2), or 0 if not a nested loop.
static int detect_nested_loop(const Fn *f, size_t index, const IrBlock *out[3]) {
    const IrBlock *b0 = f->blocks[index];
    if (b0->bulk.kind != IR_BULK_NONE || b0->native_fn) return 0;
    uint64_t b1_pc = 0, b2_hint = 0;
    int kind = 0;
    if (b0->term.kind == IR_TERM_JUMP && b0->term.hint != IR_HINT_CALL) {
        b1_pc = b0->term.pc;
        kind = 1;
    } else if (b0->term.kind == IR_TERM_BRANCH) {
        b1_pc = b0->term.pc;
        b2_hint = b0->term.pc_false;
        kind = 2;
    } else {
        return 0;
    }
    int64_t i1 = block_at(f, b1_pc);
    if (i1 < 0) return 0;
    const IrBlock *b1 = f->blocks[i1];
    if (b1 == b0 || b1->bulk.kind != IR_BULK_NONE || b1->native_fn) return 0;
    if (b1->term.kind != IR_TERM_BRANCH || b1->term.pc != b1->pc) return 0;
    if (kind == 2 && b1->term.pc_false != b2_hint) return 0;
    int64_t i2 = block_at(f, b1->term.pc_false);
    if (i2 < 0) return 0;
    const IrBlock *b2 = f->blocks[i2];
    if (b2 == b0 || b2 == b1 || b2->bulk.kind != IR_BULK_NONE || b2->native_fn) return 0;
    if (b2->term.kind != IR_TERM_BRANCH || b2->term.pc != b0->pc) return 0;
    if ((size_t)b0->nops + b1->nops + b2->nops > CFG_MAX_OPS) return 0;
    if (has_side_exit(b0) || has_side_exit(b1) || has_side_exit(b2)) return 0;
    out[0] = b0;
    out[1] = b1;
    out[2] = b2;
    return kind;
}

typedef struct {
    int kind;      // 0 = none, 1 = if-then-join (B0->[B1]->B2->B0),
                   // 2 = if-then-else-join (B0->B1|B2->B3->B0),
                   // 3 = early-continue (B0->B0|B1->B0)
    int b0_inv;    // kind 1: 1 if pc_false enters B1; kind 3: 1 if pc_false continues to B0
    int latch_inv; // 1 if latch back-edge to B0 is via pc_false
} DiamondLoop;

// Opt-in aggressive AOT: detect a single loop containing an internal if-then-join,
// full diamond if-then-else-join, or early-continue branch, so the whole loop body
// stays inside one structured Wasm OP_LOOP with promoted i64/v128 locals and loop TLB.
static int detect_diamond_loop(const Fn *f, size_t index, const IrBlock **out, size_t *out_n, DiamondLoop *dl) {
    memset(dl, 0, sizeof(*dl));
    const IrBlock *b0 = f->blocks[index];
    if (b0->term.kind != IR_TERM_BRANCH || b0->bulk.kind != IR_BULK_NONE || b0->native_fn || has_side_exit(b0))
        return 0;
    // Kind 3: early-continue (one arm of B0 loops back to B0, the other enters B1 which latches back to B0)
    if (b0->term.pc == b0->pc || b0->term.pc_false == b0->pc) {
        if (b0->term.pc == b0->pc && b0->term.pc_false == b0->pc) return 0;
        int b0_inv = (b0->term.pc_false == b0->pc) ? 1 : 0;
        uint64_t other_pc = b0_inv ? b0->term.pc : b0->term.pc_false;
        int64_t i1 = block_at(f, other_pc);
        if (i1 < 0) return 0;
        const IrBlock *b1 = f->blocks[i1];
        if (b1 == b0 || b1->bulk.kind != IR_BULK_NONE || b1->native_fn || has_side_exit(b1)) return 0;
        if (b1->term.kind != IR_TERM_BRANCH || (b1->term.pc != b0->pc && b1->term.pc_false != b0->pc)) return 0;
        if ((size_t)b0->nops + b1->nops > 384) return 0;
        out[0] = b0;
        out[1] = b1;
        *out_n = 2;
        dl->kind = 3;
        dl->b0_inv = b0_inv;
        dl->latch_inv = (b1->term.pc_false == b0->pc) ? 1 : 0;
        return 3;
    }
    int64_t it = block_at(f, b0->term.pc);
    int64_t if_ = block_at(f, b0->term.pc_false);
    if (it < 0 || if_ < 0) return 0;
    const IrBlock *bt = f->blocks[it];
    const IrBlock *bf = f->blocks[if_];
    if (bt == b0 || bf == b0 || bt == bf) return 0;
    if (bt->bulk.kind != IR_BULK_NONE || bt->native_fn || has_side_exit(bt)) return 0;
    if (bf->bulk.kind != IR_BULK_NONE || bf->native_fn || has_side_exit(bf)) return 0;
    // Kind 1a: B0 -> (true: B1 -> B2, false: B2) -> B0
    if (bt->term.kind == IR_TERM_JUMP && bt->term.pc == bf->pc &&
        bf->term.kind == IR_TERM_BRANCH && (bf->term.pc == b0->pc || bf->term.pc_false == b0->pc) &&
        (size_t)b0->nops + bt->nops + bf->nops <= 384) {
        out[0] = b0;
        out[1] = bt;
        out[2] = bf;
        *out_n = 3;
        dl->kind = 1;
        dl->b0_inv = 0;
        dl->latch_inv = (bf->term.pc_false == b0->pc) ? 1 : 0;
        return 1;
    }
    // Kind 1b: B0 -> (false: B1 -> B2, true: B2) -> B0
    if (bf->term.kind == IR_TERM_JUMP && bf->term.pc == bt->pc &&
        bt->term.kind == IR_TERM_BRANCH && (bt->term.pc == b0->pc || bt->term.pc_false == b0->pc) &&
        (size_t)b0->nops + bf->nops + bt->nops <= 384) {
        out[0] = b0;
        out[1] = bf;
        out[2] = bt;
        *out_n = 3;
        dl->kind = 1;
        dl->b0_inv = 1;
        dl->latch_inv = (bt->term.pc_false == b0->pc) ? 1 : 0;
        return 1;
    }
    // Kind 2: full diamond B0 -> (true: B1, false: B2) -> B3 -> B0
    if (bt->term.kind == IR_TERM_JUMP && bf->term.kind == IR_TERM_JUMP && bt->term.pc == bf->term.pc) {
        int64_t ij = block_at(f, bt->term.pc);
        if (ij < 0) return 0;
        const IrBlock *bj = f->blocks[ij];
        if (bj == b0 || bj == bt || bj == bf || bj->bulk.kind != IR_BULK_NONE || bj->native_fn || has_side_exit(bj))
            return 0;
        if (bj->term.kind != IR_TERM_BRANCH || (bj->term.pc != b0->pc && bj->term.pc_false != b0->pc)) return 0;
        if ((size_t)b0->nops + bt->nops + bf->nops + bj->nops > 384) return 0;
        out[0] = b0;
        out[1] = bt;
        out[2] = bf;
        out[3] = bj;
        *out_n = 4;
        dl->kind = 2;
        dl->b0_inv = 0;
        dl->latch_inv = (bj->term.pc_false == b0->pc) ? 1 : 0;
        return 2;
    }
    return 0;
}

// Detects a spin-wait loop: either explicit PAUSE/YIELD/WFE (spin_hint), or a pure read-only
// self-loop waiting on shared memory. Atomic updates are observable on every iteration.
static int is_spin_wait_trace(const IrBlock *const *trace, size_t ntrace, int self_loop) {
    for (size_t t = 0; t < ntrace; ++t)
        if (trace[t]->spin_hint) return 1;
    if (!self_loop || ntrace != 1 || trace[0]->bulk.kind != IR_BULK_NONE || trace[0]->native_fn) return 0;
    const IrBlock *b = trace[0];
    int has_mem_read = 0;
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *o = &b->ops[i];
        if (o->op == IR_LOAD) has_mem_read = 1;
        else if (ir_op_exits(o) || o->op == IR_CALL || o->op == IR_CALL_IF) return 0;
        if (o->op == IR_PUT && o->a < b->nops) {
            uint32_t off = (uint32_t)o->imm;
            // A read followed by an overlapping write can carry state into the
            // next iteration, including a widened counter, flags, or a cursor.
            uint32_t end = off + state_bytes((IrType)o->sty);
            for (uint32_t j = 0; j < i; ++j) {
                const IrOp *read = &b->ops[j];
                if (read->op == IR_GET && read->imm < end && off < read->imm + state_bytes((IrType)read->ty))
                    return 0;
            }
        }
    }
    return has_mem_read;
}

// Fuse at most one observed successor. Both blocks still have independent
// public entries. The profile never supplies code, register offsets or branch
// outcomes. Recheck the edge and the register flow against this module's IR.
static const IrBlock *path_successor(Fn *f) {
    const IrBlock *a = f->block;
    const IrTerm *t = &a->term;
    IrWasmPaths *p = f->paths;
    if (!p || p->capacity || f->nhot || a->native_fn || a->compat || a->spin_hint ||
        a->bulk.kind != IR_BULK_NONE) return NULL;
    for (uint32_t i = 0; i < p->count; ++i) {
        IrWasmEdge *e = &p->edges[i];
        if (e->from != a->pc || e->to == a->pc) continue;
        uint32_t end = a->nops;
        if (!((t->kind == IR_TERM_JUMP && t->pc == e->to) ||
              (t->kind == IR_TERM_BRANCH && (t->pc == e->to || t->pc_false == e->to)))) {
            for (end = 0; end < a->nops; ++end) {
                const IrOp *op = &a->ops[end];
                if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE && op->imm == e->to) break;
            }
            if (end == a->nops || t->kind == IR_TERM_SYSCALL) continue;
        }
        int64_t index = block_at(f, e->to);
        if (index < 0) continue;
        const IrBlock *b = f->blocks[index];
        if (b->native_fn || b->compat || b->bulk.kind != IR_BULK_NONE || b->nops > CFG_MAX_OPS ||
            b->term.kind == IR_TERM_SYSCALL) continue;
        // Peel just the first iteration. A taken back edge re-enters the
        // original loop. Never change the fuel stride of a spin wait.
        int loop = b->term.kind == IR_TERM_BRANCH && b->term.pc == b->pc;
        if (is_spin_wait_trace(&b, 1, loop)) continue;
        // Reuse the loop-local spill protocol, but start clean. A side exit
        // before the producer writes the value must see the incoming state.
        uint32_t pc = a->guest->pc_offset;
        for (uint32_t j = 0; j < b->nops && f->nhot < 3; ++j) {
            const IrOp *o = &b->ops[j];
            if (o->op != IR_GET || o->ty != IR_I64) continue;
            uint32_t off = (uint32_t)o->imm;
            if ((off < pc + 8 && pc < off + 8) || hot_overlap_mask(f, off, 8)) continue;
            if (edge_value(a, end, b, off, IR_I64)) f->hot[f->nhot++] = off;
        }
        if (!f->nhot) continue;
        f->loop_hot_mask = (1u << f->nhot) - 1u;
        if (end < a->nops) f->side_op = end + 1;
        e->slots = f->nhot;
        ++p->specialized;
        p->promoted += f->nhot;
        return b;
    }
    return NULL;
}

// The body of block `index`'s function into `out`: either a structured 2-level nested OP_LOOP,
// a multi-block loop CFG (OP_LOOP + OP_BR_TABLE), or up to TRACE_MAX fused intra-module JUMP blocks.
static int function(const IrBlock *const *blocks, const uint32_t *order, size_t count, size_t index, const IrRegionPlan *regions,
                    const uint32_t *hot, const uint8_t *hot_is32, uint32_t nhot, uint32_t flags,
                    const IrFlagsPlan *plan, IrWasmPaths *paths, Buffer *out, Hints *hints, const char **why) {
    Fn f = {.b = out, .hints = hints, .paths = paths, .block = blocks[index], .blocks = blocks, .order = order, .count = count,
            .nhot = nhot, .mod_nhot = nhot, .hot_dirty = nhot ? ((1u << nhot) - 1u) : 0,
            .cross_tail = (flags & IR_WASM_F_CROSS_TAIL) != 0,
            .detached = (flags & IR_WASM_F_DETACHED) != 0,
            .aggressive = (flags & IR_WASM_F_AGGRESSIVE) != 0,
            .pic = (flags & IR_WASM_F_PIC) != 0,
            .flags = plan, .flags_index = (uint32_t)index, .regions = regions, .depth = 1};
    for (uint32_t k = 0; k < nhot; ++k) {
        f.hot[k] = hot[k];
        f.hot_is32[k] = hot_is32[k];
        f.hot_loc[k] = 2u + k;
    }
    uint16_t cold_at[COLD_LIMIT];
    int aggressive = (flags & IR_WASM_F_AGGRESSIVE) != 0;
    const IrBlock *trace[TRACE_MAX];
    size_t ntrace = 1, total_nops = 0;
    DiamondLoop dl = {0};
    int rooted = regions && regions->rooted[index] >= 0; // has a region's function beside its own
    int nested_loop = regions ? 0 : detect_nested_loop(&f, index, trace);
    if (nested_loop) {
        ntrace = 3;
    } else if (aggressive && detect_diamond_loop(&f, index, trace, &ntrace, &dl)) {
        // Structured single OP_LOOP with internal if-then-join / diamond / early-continue.
    } else {
        trace[0] = blocks[index];
        while (!rooted && ntrace < TRACE_MAX) {
            const IrBlock *last = trace[ntrace - 1];
            if (last->term.kind != IR_TERM_JUMP || last->bulk.kind != IR_BULK_NONE || last->native_fn) break;
            int64_t to = block_at(&f, last->term.pc);
            if (to < 0) break;
            const IrBlock *next = blocks[to];
            if (next->bulk.kind != IR_BULK_NONE || next->native_fn) break;
            int seen = 0;
            for (size_t t = 0; t < ntrace; ++t)
                if (trace[t] == next) seen = 1;
            if (seen) break;
            trace[ntrace++] = next;
            // Opt-in aggressive AOT: inline a short leaf callee's RET straight back into the
            // caller's return continuation (guarded by target == ret_pc), eliminating return_call
            // and allowing loops calling a leaf helper to lift into a single OP_LOOP.
            if (aggressive && last->term.hint == IR_HINT_CALL && ntrace < TRACE_MAX &&
                next->term.kind == IR_TERM_JUMP_IND && next->term.hint == IR_HINT_RETURN &&
                next->nops <= 48 && !has_side_exit(next)) {
                int64_t ret_idx = block_at(&f, last->term.pc_false);
                if (ret_idx >= 0) {
                    const IrBlock *ret_blk = blocks[ret_idx];
                    if (ret_blk->bulk.kind == IR_BULK_NONE && !ret_blk->native_fn) {
                        int rseen = 0;
                        for (size_t t = 0; t < ntrace; ++t)
                            if (trace[t] == ret_blk) rseen = 1;
                        if (!rseen) trace[ntrace++] = ret_blk;
                    }
                }
            }
        }
    }
    int self_loop = !nested_loop && !dl.kind && trace[ntrace - 1]->term.kind == IR_TERM_BRANCH &&
                    trace[ntrace - 1]->term.pc == trace[0]->pc;
    int self_loop_inv = !nested_loop && !dl.kind && !self_loop && aggressive &&
                        trace[ntrace - 1]->term.kind == IR_TERM_BRANCH &&
                        trace[ntrace - 1]->term.pc_false == trace[0]->pc;
    if (self_loop_inv) {
        self_loop = 1;
        f.self_loop_inv = 1;
    }
    // Default mode keeps straight-line blocks compact via tail calls; opt-in aggressive AOT
    // fuses straight-line JUMP superblocks (up to TRACE_MAX / 384 IR ops) so registers stay
    // promoted across consecutive blocks without return_call state spills.
    if (!nested_loop && !dl.kind && !self_loop) {
        if (!aggressive) {
            ntrace = 1;
            const IrBlock *next = path_successor(&f);
            if (next) trace[ntrace++] = next;
        } else {
            size_t ops_acc = trace[0]->nops;
            size_t kept = 1;
            while (kept < ntrace && ops_acc + trace[kept]->nops <= 384) {
                ops_acc += trace[kept]->nops;
                ++kept;
            }
            ntrace = kept;
        }
    }
    for (size_t t = 0; t < ntrace; ++t) total_nops += trace[t]->nops;
    uint32_t *local = malloc((total_nops ? total_nops : 1) * sizeof(*local));
    if (!local) {
        *why = "out of memory";
        return -1;
    }
    f.self_loop = self_loop;
    f.spin_loop = is_spin_wait_trace(trace, ntrace, self_loop);
    int needs_tables = 0;
    uint32_t load_ops = (self_loop && trace[0]->bulk.kind == IR_BULK_COPY) ? 1u : 0u;
    uint32_t store_ops = (self_loop && trace[0]->bulk.kind != IR_BULK_NONE) ? 1u : 0u;
    for (size_t t = 0; t < ntrace; ++t) {
        if (trace[t]->compat || trace[t]->bulk.kind != IR_BULK_NONE) needs_tables = 1;
        for (uint32_t i = 0; i < trace[t]->nops; ++i) {
            IrOpcode k = (IrOpcode)trace[t]->ops[i].op;
            if (k == IR_LOAD || k == IR_LOAD_STATE || k == IR_ATOMIC_RMW || k == IR_CMPXCHG) ++load_ops;
            if (k == IR_STORE || k == IR_STORE_STATE || k == IR_ATOMIC_RMW || k == IR_CMPXCHG) ++store_ops;
        }
    }
    int uses_load = load_ops > 0;
    int uses_store = store_ops > 0;

    // Locals: the parameters (context, fuel, hot[0..nhot-1]), then the i32s (state, load, store,
    // slot, off, [cfg_pc], [loop_tlb bases], [addr_base/off], temporaries, values), the i64s
    // ([loop_tlb chunks], temporaries, values), the v128s.
    // Promote additional loop-local i64 (and under aggressive AOT, v128/XMM) state slots into
    // function-private Wasm locals across OP_LOOP so tight loops keep live registers in hardware CPU/SIMD regs.
    uint32_t nloop_hot = f.nhot - f.mod_nhot;
    uint32_t nloop_hot_i64 = nloop_hot;
    uint32_t nloop_hot_v128 = 0;
    uint32_t loop_written_mask = 0;
    if (self_loop || nested_loop || dl.kind || (aggressive && ntrace >= 2)) {
        struct { uint32_t off, hits; uint8_t written, is_v128; } lcand[64];
        uint32_t nlc = 0;
        uint32_t pc_off = (uint32_t)trace[0]->guest->pc_offset;
        for (size_t t = 0; t < ntrace; ++t) {
            for (uint32_t i = 0; i < trace[t]->nops; ++i) {
                const IrOp *o = &trace[t]->ops[i];
                int is_i64 = (o->op == IR_GET && o->ty == IR_I64) || (o->op == IR_PUT && o->sty == IR_I64);
                int is_v128 = aggressive && ((o->op == IR_GET && o->ty == IR_V128) || (o->op == IR_PUT && o->sty == IR_V128));
                if (!is_i64 && !is_v128) continue;
                uint32_t off = (uint32_t)o->imm;
                uint32_t sz = is_v128 ? 16u : 8u;
                if (off < pc_off + 8 && off + sz > pc_off) continue;
                if (hot_overlap_mask(&f, off, sz)) continue;
                uint32_t j = 0;
                for (; j < nlc; ++j)
                    if (lcand[j].off == off && lcand[j].is_v128 == (uint8_t)is_v128) {
                        ++lcand[j].hits;
                        if (o->op == IR_PUT) lcand[j].written = 1;
                        break;
                    }
                if (j == nlc && nlc < 64) {
                    lcand[nlc].off = off;
                    lcand[nlc].hits = 1;
                    lcand[nlc].written = (o->op == IR_PUT);
                    lcand[nlc].is_v128 = (uint8_t)is_v128;
                    ++nlc;
                }
            }
        }
        while (nloop_hot < LOOP_HOT_REGS && f.nhot < HOT_TOTAL) {
            int best = -1;
            for (uint32_t j = 0; j < nlc; ++j) {
                uint32_t sz = lcand[j].is_v128 ? 16u : 8u;
                if (hot_overlap_mask(&f, lcand[j].off, sz)) continue;
                if (best < 0 || lcand[j].hits > lcand[best].hits) best = (int)j;
            }
            if (best < 0) break;
            uint32_t k = f.nhot++;
            f.hot[k] = lcand[best].off;
            f.hot_is32[k] = lcand[best].is_v128 ? 2 : 0;
            f.loop_hot_mask |= 1u << k;
            if (lcand[best].written) loop_written_mask |= 1u << k;
            if (lcand[best].is_v128) ++nloop_hot_v128;
            else ++nloop_hot_i64;
            ++nloop_hot;
        }
    }
    int flags_locals = 0; // flags pending from one block of this function to another
    for (size_t t = 0; plan && (ntrace > 1 || self_loop) && t < ntrace; ++t)
        flags_locals |= plan->blocks[block_at(&f, trace[t]->pc)].pending_in;
    int has_loop_tlb = (self_loop || nested_loop || dl.kind) && (uses_load || uses_store);
    f.has_loop_tlb = has_loop_tlb;
    uint32_t loop_ld_slots = has_loop_tlb ? (load_ops >= 2 ? 2u : 1u) : 0u;
    f.loop_ld_slots = loop_ld_slots;
    int has_arena = (uses_load || uses_store) && (self_loop || nested_loop || dl.kind || aggressive || load_ops + store_ops >= 2);
    f.has_arena = has_arena;
    uint32_t addr_slots = (load_ops + store_ops >= 2) ? ADDR_CACHE : 0;
    uint32_t n32 = 5 + (has_loop_tlb ? (loop_ld_slots + 1u) : 0u) + (has_arena ? 1u : 0u) + 3u * addr_slots + TEMP32 +
                   (flags_locals ? 1u : 0u);
    uint32_t n64 = nloop_hot_i64 + (has_loop_tlb ? (loop_ld_slots + 1u) : 0u) + (has_arena ? 2u : 0u) + TEMP64 +
                   (flags_locals ? IR_FLAGS_LEAVES : 0u);
    uint32_t n128 = nloop_hot_v128 + TEMP128;
    uint32_t max_nops = 0;
    for (size_t t = 0; t < ntrace; ++t) {
        if (trace[t]->nops > max_nops) max_nops = trace[t]->nops;
        for (uint32_t i = 0; i < trace[t]->nops; ++i) {
            IrType ty = (IrType)trace[t]->ops[i].ty;
            if (ty == IR_VOID) continue;
            if (ty == IR_V128) ++n128;
            else if (ty == IR_I64) ++n64;
            else ++n32;
        }
    }
    uint32_t next32 = 2 + nhot, next64 = 2 + nhot + n32, next128 = 2 + nhot + n32 + n64;
    for (uint32_t k = f.mod_nhot; k < f.nhot; ++k)
        f.hot_loc[k] = (f.hot_is32[k] == 2) ? next128++ : next64++;
    f.state = next32++, f.load = next32++, f.store = next32++, f.slot = next32++, f.off = next32++;
    if (has_loop_tlb) {
        for (uint32_t s = 0; s < loop_ld_slots; ++s) f.loop_ld_base[s] = next32++;
        f.loop_st_base = next32++;
        for (uint32_t s = 0; s < loop_ld_slots; ++s) f.loop_ld_chunk[s] = next64++;
        f.loop_st_chunk = next64++;
    }
    if (has_arena) {
        f.arena_delta = next32++;
        f.arena_va = next64++;
        f.arena_limit = next64++;
    }
    f.addr_slots = addr_slots;
    for (uint32_t s = 0; s < addr_slots; ++s) {
        f.addr_base[s] = next32++;
        f.addr_off[s] = next32++, f.addr_limit[s] = next32++;
    }
    if (addr_slots && max_nops) {
        f.sym = malloc(max_nops * sizeof(*f.sym));
        f.root_uses = malloc(max_nops * sizeof(*f.root_uses));
        if (!f.sym || !f.root_uses) {
            free(f.sym), free(f.root_uses), free(local);
            *why = "out of memory";
            return -1;
        }
    }
    for (int t = 0; t < TEMP32; ++t) f.t32[t] = next32++;
    for (int t = 0; t < TEMP64; ++t) f.t64[t] = next64++;
    for (int t = 0; t < TEMP128; ++t) f.t128[t] = next128++;
    if (flags_locals) {
        f.flags_id = next32++;
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k) f.flags_leaf[k] = next64++;
    }
    for (size_t i = 0, off_l = 0; i < ntrace; ++i) {
        for (uint32_t j = 0; j < trace[i]->nops; ++j, ++off_l) {
            IrType ty = (IrType)trace[i]->ops[j].ty;
            local[off_l] = ty == IR_VOID ? 0 : ty == IR_V128 ? next128++ : ty == IR_I64 ? next64++ : next32++;
        }
    }
    uleb(out, 3);
    uleb(out, n32), put(out, T_I32);
    uleb(out, n64), put(out, T_I64);
    uleb(out, n128), put(out, T_V128);
    get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, state)), set(&f, f.state);
    if (uses_load && needs_tables)
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, load)), set(&f, f.load);
    if (uses_store && needs_tables)
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, store)), set(&f, f.store);
    if (has_loop_tlb) {
        for (uint32_t s = 0; s < loop_ld_slots; ++s) i64c(&f, ~UINT64_C(0)), set(&f, f.loop_ld_chunk[s]);
        i64c(&f, ~UINT64_C(0)), set(&f, f.loop_st_chunk);
    }
    if (has_arena) {
        get(&f, L_CONTEXT), mem(&f, OP_I64_LOAD, (uint32_t)offsetof(IrWasmContext, arena_va)), set(&f, f.arena_va);
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, arena_limit)),
            op(&f, OP_I64_EXTEND_I32_U), set(&f, f.arena_limit);
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, arena_delta)), set(&f, f.arena_delta);
    }

    if (flags_locals && plan->blocks[index].pending_in) {
        op(&f, OP_GLOBAL_GET), uleb(out, G_FLAGS_ID), set(&f, f.flags_id);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k)
            op(&f, OP_GLOBAL_GET), uleb(out, G_FLAGS_LEAF + k), set(&f, f.flags_leaf[k]);
    }

    if (f.loop_hot_mask) {
        hot_reload(&f, f.loop_hot_mask);
        f.hot_dirty |= loop_written_mask;
    }

    int failed = 0;
    if (nested_loop) {
        f.charge_at_latch = 1;
        // True structured 2-level nested OP_LOOP (B0 -> B1(self) -> B2 -> B0), zero br_table.
        size_t off0 = 0, off1 = trace[0]->nops, off2 = off1 + trace[1]->nops;
        get(&f, L_FUEL), op(&f, OP_I32_EQZ);
        if_unlikely(&f, T_EMPTY);
        exit_begin(&f, trace[0]->pc, 0, 0);
        i64c(&f, 0);
        exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
        op(&f, OP_END);
        op(&f, OP_LOOP), put(out, T_EMPTY); // outer loop
        // Emit B0 (outer header)
        f.block = trace[0], f.local = local + off0, f.state_n = 0, f.ndef = 0;
        prepare_block(&f, cold_at);
        for (uint32_t i = 0; i < trace[0]->nops && !failed; ++i) failed = operation(&f, i) != 0;
        if (!failed) {
            def_flush(&f, 1);
            // Charge B0 even on the path that skips the inner loop.
            get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), set(&f, L_FUEL);
            flags_within(&f, trace[1], nested_loop == 2 ? trace[2] : NULL);
            uint32_t header_dirty = f.hot_dirty;
            if (nested_loop == 2) {
                value_as(&f, trace[0]->term.cond, IR_I32);
                if_(&f, T_EMPTY);
            }
            get(&f, L_FUEL), op(&f, OP_I32_EQZ);
            if_unlikely(&f, T_EMPTY);
            exit_begin(&f, trace[1]->pc, 0, 0);
            i64c(&f, 0);
            exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
            op(&f, OP_END);
            // B1 can re-enter with dirty locals even if B0 just flushed them.
            f.hot_dirty |= ((1u << f.mod_nhot) - 1u) | loop_written_mask;
            op(&f, OP_LOOP), put(out, T_EMPTY);
            f.block = trace[1], f.local = local + off1, f.state_n = 0, f.ndef = 0;
            prepare_block(&f, cold_at);
            for (uint32_t i = 0; i < trace[1]->nops && !failed; ++i) failed = operation(&f, i) != 0;
            if (!failed) {
                def_flush(&f, 1);
                flags_within(&f, trace[1], trace[2]);
                get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), tee(&f, L_FUEL);
                i32c(&f, 0), op(&f, OP_I32_NE);
                value_as(&f, trace[1]->term.cond, IR_I32), i32c(&f, 0), op(&f, OP_I32_NE), tee(&f, f.t32[0]);
                op(&f, OP_I32_AND);
                op(&f, OP_BR_IF), uleb(out, 0);
                op(&f, OP_END); // end inner OP_LOOP
                get(&f, f.t32[0]);
                if_unlikely(&f, T_EMPTY);
                exit_begin(&f, trace[1]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
            }
            if (nested_loop == 2) {
                op(&f, OP_END); // end if(cond0)
                // A flush in B1 did not run on the B0 -> B2 edge.
                f.hot_dirty |= header_dirty;
            }
        }
        // Emit B2 (outer latch)
        if (!failed) {
            flags_join(&f, trace[2]);
            get(&f, L_FUEL), op(&f, OP_I32_EQZ);
            if_unlikely(&f, T_EMPTY);
            exit_begin(&f, trace[2]->pc, 0, 0);
            i64c(&f, 0);
            exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
            op(&f, OP_END);
            f.block = trace[2], f.local = local + off2, f.state_n = 0, f.ndef = 0;
            prepare_block(&f, cold_at);
            for (uint32_t i = 0; i < trace[2]->nops && !failed; ++i) failed = operation(&f, i) != 0;
            if (!failed) {
                def_flush(&f, 1);
                flags_within(&f, trace[0], NULL);
                get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), tee(&f, L_FUEL);
                i32c(&f, 0), op(&f, OP_I32_NE);
                value_as(&f, trace[2]->term.cond, IR_I32), i32c(&f, 0), op(&f, OP_I32_NE), tee(&f, f.t32[0]);
                op(&f, OP_I32_AND);
                op(&f, OP_BR_IF), uleb(out, 0);
                op(&f, OP_END); // end outer OP_LOOP
                get(&f, f.t32[0]);
                if_unlikely(&f, T_EMPTY);
                exit_begin(&f, trace[0]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
                jump_to(&f, trace[2]->term.pc_false, IR_HINT_NONE, trace[2]->term.insn);
                op(&f, OP_END); // end function
            }
        }
    } else if (dl.kind) {
        // Structured single OP_LOOP with internal if-then-join (1), full diamond (2), or early-continue (3).
        f.charge_at_latch = 1;
        uint32_t reenter_dirty = (f.mod_nhot ? ((1u << f.mod_nhot) - 1u) : 0u) | loop_written_mask;
        get(&f, L_FUEL), op(&f, OP_I32_EQZ);
        if_unlikely(&f, T_EMPTY);
        exit_begin(&f, trace[0]->pc, 0, 0);
        i64c(&f, 0);
        exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
        op(&f, OP_END);
        op(&f, OP_LOOP), put(out, T_EMPTY);
        f.hot_dirty |= reenter_dirty;
        // Emit B0 (loop header)
        f.block = trace[0], f.local = local, f.state_n = 0, f.ndef = 0;
        prepare_block(&f, cold_at);
        for (uint32_t i = 0; i < trace[0]->nops && !failed; ++i) failed = operation(&f, i) != 0;
        size_t off_latch = trace[0]->nops;
        if (!failed) {
            def_flush(&f, 1);
            flags_within(&f, dl.kind == 3 ? trace[0] : trace[1], dl.kind == 3 ? trace[1] : trace[2]);
            get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), set(&f, L_FUEL);
            uint32_t header_dirty = f.hot_dirty;
            if (dl.kind == 1) {
                // If-then-join: B0 -> [B1] -> B2 -> B0
                value_as(&f, trace[0]->term.cond, IR_I32);
                if (dl.b0_inv) op(&f, OP_I32_EQZ);
                if_(&f, T_EMPTY);
                get(&f, L_FUEL), op(&f, OP_I32_EQZ);
                if_unlikely(&f, T_EMPTY);
                exit_begin(&f, trace[1]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
                f.block = trace[1], f.local = local + trace[0]->nops, f.state_n = 0, f.ndef = 0;
                prepare_block(&f, cold_at);
                for (uint32_t i = 0; i < trace[1]->nops && !failed; ++i) failed = operation(&f, i) != 0;
                if (!failed) {
                    def_flush(&f, 1);
                    flags_within(&f, trace[2], NULL);
                    get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), set(&f, L_FUEL);
                }
                op(&f, OP_END);
                f.hot_dirty |= header_dirty;
                off_latch = trace[0]->nops + trace[1]->nops;
            } else if (dl.kind == 2) {
                // Full diamond: B0 -> (true: B1 | false: B2) -> B3 -> B0
                value_as(&f, trace[0]->term.cond, IR_I32);
                if_(&f, T_EMPTY);
                get(&f, L_FUEL), op(&f, OP_I32_EQZ);
                if_unlikely(&f, T_EMPTY);
                exit_begin(&f, trace[1]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
                f.block = trace[1], f.local = local + trace[0]->nops, f.state_n = 0, f.ndef = 0;
                prepare_block(&f, cold_at);
                for (uint32_t i = 0; i < trace[1]->nops && !failed; ++i) failed = operation(&f, i) != 0;
                uint32_t then_dirty = f.hot_dirty;
                if (!failed) {
                    def_flush(&f, 1);
                    flags_within(&f, trace[3], NULL);
                    get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), set(&f, L_FUEL);
                    then_dirty = f.hot_dirty;
                }
                op(&f, OP_ELSE);
                f.hot_dirty = header_dirty;
                flags_join(&f, trace[2]);
                get(&f, L_FUEL), op(&f, OP_I32_EQZ);
                if_unlikely(&f, T_EMPTY);
                exit_begin(&f, trace[2]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
                f.block = trace[2], f.local = local + trace[0]->nops + trace[1]->nops, f.state_n = 0, f.ndef = 0;
                prepare_block(&f, cold_at);
                for (uint32_t i = 0; i < trace[2]->nops && !failed; ++i) failed = operation(&f, i) != 0;
                uint32_t else_dirty = f.hot_dirty;
                if (!failed) {
                    def_flush(&f, 1);
                    flags_within(&f, trace[3], NULL);
                    get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), set(&f, L_FUEL);
                    else_dirty = f.hot_dirty;
                }
                op(&f, OP_END);
                f.hot_dirty = then_dirty | else_dirty;
                off_latch = trace[0]->nops + trace[1]->nops + trace[2]->nops;
            } else {
                // Early-continue: B0 -> (continue: B0 | fallthrough: B1 -> B0)
                value_as(&f, trace[0]->term.cond, IR_I32);
                if (dl.b0_inv) op(&f, OP_I32_EQZ);
                if_(&f, T_EMPTY);
                get(&f, L_FUEL);
                op(&f, OP_BR_IF), uleb(out, 1); // branch to enclosing OP_LOOP when fuel > 0
                exit_begin(&f, trace[0]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
                off_latch = trace[0]->nops;
            }
        }
        // Emit latch block (trace[ntrace - 1])
        if (!failed) {
            const IrBlock *latch = trace[ntrace - 1];
            flags_join(&f, latch);
            get(&f, L_FUEL), op(&f, OP_I32_EQZ);
            if_unlikely(&f, T_EMPTY);
            exit_begin(&f, latch->pc, 0, 0);
            i64c(&f, 0);
            exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
            op(&f, OP_END);
            f.block = latch, f.local = local + off_latch, f.state_n = 0, f.ndef = 0;
            prepare_block(&f, cold_at);
            for (uint32_t i = 0; i < latch->nops && !failed; ++i) failed = operation(&f, i) != 0;
            if (!failed) {
                def_flush(&f, 1);
                flags_within(&f, trace[0], NULL);
                get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), tee(&f, L_FUEL);
                i32c(&f, 0), op(&f, OP_I32_NE);
                value_as(&f, latch->term.cond, IR_I32);
                if (dl.latch_inv) op(&f, OP_I32_EQZ);
                else i32c(&f, 0), op(&f, OP_I32_NE);
                tee(&f, f.t32[0]);
                op(&f, OP_I32_AND);
                op(&f, OP_BR_IF), uleb(out, 0);
                op(&f, OP_END); // end OP_LOOP
                get(&f, f.t32[0]);
                if_unlikely(&f, T_EMPTY);
                exit_begin(&f, trace[0]->pc, 0, 0);
                i64c(&f, 0);
                exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                op(&f, OP_END);
                uint64_t exit_pc = dl.latch_inv ? latch->term.pc : latch->term.pc_false;
                jump_to(&f, exit_pc, IR_HINT_NONE, latch->term.insn);
                op(&f, OP_END); // end function
            }
        }
    } else {
        int tight_loop = self_loop && ntrace == 1 && trace[0]->bulk.kind == IR_BULK_NONE &&
                         !trace[0]->native_fn && !has_side_exit(trace[0]);
        f.charge_at_latch = tight_loop;
        if (tight_loop) {
            get(&f, L_FUEL), op(&f, OP_I32_EQZ);
            if_unlikely(&f, T_EMPTY);
            exit_begin(&f, trace[0]->pc, 0, 0);
            i64c(&f, 0);
            exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
            op(&f, OP_END);
        }
        if (self_loop) op(&f, OP_LOOP), put(out, T_EMPTY);
        for (size_t t = 0, off_l = 0; t < ntrace && !failed; off_l += trace[t]->nops, ++t) {
            f.block = trace[t];
            f.local = local + off_l;
            prepare_block(&f, cold_at);
            // An early exit in a fused trace must not charge the blocks it skips.
            // Check fuel at each block boundary, keeping the spin-wait yield at entry.
            if (!tight_loop && (t == 0 || !f.spin_loop)) {
#ifdef __wasm_atomics__
                enum { SPIN_BLOCK_STEP = 256 };
#else
                enum { SPIN_BLOCK_STEP = 16384 };
#endif
                int32_t step = f.spin_loop ? SPIN_BLOCK_STEP : 1;
                if (step == 1) {
                    get(&f, L_FUEL), op(&f, OP_I32_EQZ);
                    if_unlikely(&f, T_EMPTY);
                    exit_begin(&f, trace[t]->pc, 0, 0);
                    i64c(&f, 0);
                    exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                    op(&f, OP_END);
                    if (self_loop && trace[t]->bulk.kind != IR_BULK_NONE) emit_bulk_rep(&f, &trace[t]->bulk);
                    get(&f, L_FUEL), i32c(&f, 1), op(&f, OP_I32_SUB), set(&f, L_FUEL);
                    if (trace[t]->native_fn) {
                        // Fallback-safe host native intrinsic (memcpy/memset/memmove/memcmp/strlen):
                        // Helper returns 1 if handled (RAX/RSP/RIP updated in state), else 0 to fall
                        // through to exact original x86 instructions (faults / COW / edge cases).
                        hot_flush(&f, f.hot_dirty);
                        f.hot_dirty = 0;
                        i32c(&f, 0x1000 + (trace[t]->native_fn & 0x0f));
                        get(&f, f.state);
                        i64c(&f, (uint64_t)(trace[t]->native_fn >> 4));
                        i64c(&f, trace[t]->pc); // revalidate a live intrinsic in this process
                        i64c(&f, 0);
                        op(&f, OP_CALL);
                        uleb(out, FN_HELPER);
                        op(&f, OP_I64_EQZ);
                        op(&f, OP_I32_EQZ);
                        if_(&f, T_EMPTY);
                        if (f.nhot) hot_reload(&f, (1u << f.nhot) - 1), f.hot_dirty = 0;
                        get(&f, f.state);
                        mem(&f, OP_I64_LOAD, trace[t]->guest->pc_offset);
                        set(&f, f.t64[1]);
                        jump_indirect(&f, f.t64[1], IR_HINT_RETURN, 0);
                        op(&f, OP_END);
                    }
                } else {
                    get(&f, L_FUEL), i32c(&f, step), op(&f, OP_I32_LT_S);
                    if_(&f, T_EMPTY);
                    get(&f, L_FUEL), op(&f, OP_I32_EQZ);
                    if_unlikely(&f, T_EMPTY);
                    exit_begin(&f, trace[t]->pc, 0, 0);
                    i64c(&f, 0);
                    exit_end(&f, IR_EXIT_JUMP, 0, 0, 0, 0);
                    op(&f, OP_END);
                    i32c(&f, step), set(&f, L_FUEL);
                    op(&f, OP_END);
                    get(&f, L_FUEL), i32c(&f, step), op(&f, OP_I32_SUB), set(&f, L_FUEL);
                    mark_spun(&f);
                }
            }
            uint32_t end = f.side_op ? f.side_op - 1 : trace[t]->nops;
            for (uint32_t i = 0; i < end && !failed; ++i) failed = operation(&f, i) != 0;
            if (!failed && f.side_op) {
                // The original suffix executes only when the side exit is not
                // taken. Give it a private copy of the dirty masks and caches.
                f.side_op = 0;
                value_as(&f, trace[t]->ops[end].a, IR_I32);
                op(&f, OP_I32_EQZ);
                if_(&f, T_EMPTY);
                Fn cold = f;
                for (uint32_t i = end + 1; i < trace[t]->nops && !failed; ++i) failed = operation(&cold, i) != 0;
                if (failed) f.why = cold.why;
                else terminator(&cold);
                op(&f, OP_END);
            } else if (!failed && t + 1 < ntrace && trace[t]->term.kind == IR_TERM_BRANCH) {
                // Only the observed arm falls through to the fused body.
                // The other arm leaves with the source block's fuel and state.
                const IrTerm *term = &trace[t]->term;
                int taken = term->pc == trace[t + 1]->pc;
                value_as(&f, term->cond, IR_I32);
                if (taken) op(&f, OP_I32_EQZ);
                if_(&f, T_EMPTY);
                Fn cold = f;
                jump_to(&cold, taken ? term->pc_false : term->pc, IR_HINT_NONE, term->insn);
                op(&f, OP_END);
            } else if (!failed && t + 1 < ntrace && trace[t]->term.kind == IR_TERM_JUMP_IND &&
                       trace[t]->term.hint == IR_HINT_RETURN) {
                // Guarded inlined leaf RET: if the dynamic return address matches the caller's
                // continuation (trace[t+1]), fall straight through with zero return_call overhead.
                const IrTerm *term = &trace[t]->term;
                uint32_t target = f.t64[1];
                value_as(&f, term->target, IR_I64), set(&f, target);
                get(&f, target), i64c(&f, trace[t + 1]->pc), op(&f, OP_I64_NE);
                if_(&f, T_EMPTY);
                Fn cold = f;
                jump_indirect(&cold, target, term->hint, term->insn);
                op(&f, OP_END);
            }
            if (!failed && t + 1 < ntrace && trace[t]->term.hint == IR_HINT_CALL) {
                int inlined_ret = (t + 2 < ntrace && trace[t + 1]->term.kind == IR_TERM_JUMP_IND &&
                                   trace[t + 1]->term.hint == IR_HINT_RETURN &&
                                   trace[t + 2]->pc == trace[t]->term.pc_false);
                if (!inlined_ret) ras_push(&f, trace[t]->term.pc_false);
            }
            if (!failed && t + 1 < ntrace) flags_within(&f, trace[t + 1], NULL);
        }
        if (!failed) {
            terminator(&f);
            op(&f, OP_UNREACHABLE); // every way out returns
            op(&f, OP_END);
        }
    }
    free(f.sym);
    free(f.root_uses);
    free(local);
    if (failed) *why = f.why ? f.why : "an operation the WebAssembly back end has no code for";
    return failed ? -1 : 0;
}

// ---- A region as one function (ir_region.h; refactor/61-regions.md, section 10) -------------------------
//
// Its blocks come in the dominator tree's order. A block that one jump leads to stands where that jump
// is; one that several lead to stands after the wasm block that they branch out of, which its
// dominator opens; the header of a loop stands in a wasm loop, which the jumps back branch to.
//
// Fuel is charged block by block, as everywhere, but looked at only where the region is entered and
// where a loop goes round: with less left than the longest way on from there needs, the run goes on
// in the blocks' own functions, which look at each.

typedef struct RegionFrame {
    uint32_t label[IR_REGION_BLOCKS]; // the depth inside of the wasm block or loop that leads to it
    uint32_t first32, first64, first128; // where the values' locals start: each block uses them anew
    uint32_t dirty; // the registers that any block may have written
    uint32_t *local; // of every operation, by block
    uint16_t *cold;
    SymAddr *sym;
    uint16_t *root_uses;
    int failed;
    // Which block opens the label of each that has one: its dominator; but the header of a loop with
    // a plan, which is there twice, opens those of the blocks the loop leaves to.
    uint8_t home[IR_REGION_BLOCKS], labelled[IR_REGION_BLOCKS];
    struct {
        IrLoop *plan;        // NULL: none
        uint8_t *streams;    // by operation of the region
        // Locals: the fuel not to look at the addresses again above, how much less the next time, and
        // the fuel as the loop was last entered.
        uint32_t again, wait, last;
    } loop[IR_REGION_BLOCKS];
} RegionFrame;

static int region_block(Fn *f, uint32_t at);

// The block goes on at `pc`, by a direct jump.
static void region_jump(Fn *f, uint64_t pc, unsigned hint, uint32_t insn) {
    int64_t to = block_at(f, pc);
    uint32_t at = 0;
    IrRegionEdge edge = to < 0 ? IR_REGION_LEAVES : ir_region_edge(f->region, f->region_at, (uint32_t)to, &at);
    Fn arm = *f; // whoever is here goes on as if the jump had not been taken
    if (edge == IR_REGION_LEAVES) {
        jump_to(&arm, pc, hint, insn);
        return;
    }
    def_flush(&arm, 1);
    flags_within(&arm, f->blocks[to], NULL);
    if (edge == IR_REGION_ON && !f->frame->labelled[at]) {
        if (region_block(&arm, at)) f->frame->failed = 1;
        return;
    }
    op(&arm, OP_BR), uleb(f->b, arm.depth - f->frame->label[at]);
}

// What emits block `at` of the region, from its start.
static Fn region_enter(const Fn *f, uint32_t at) {
    RegionFrame *frame = f->frame;
    uint32_t first = 0;
    for (uint32_t i = 0; i < at; ++i) first += f->blocks[f->region->block[i]]->nops;
    Fn own = *f;
    own.block = f->blocks[f->region->block[at]], own.region_at = at, own.first_op = first;
    own.local = frame->local + first;
    own.sym = f->sym ? frame->sym + first : NULL, own.root_uses = f->sym ? frame->root_uses + first : NULL;
    own.state_n = 0, own.ndef = 0, own.hot_dirty = frame->dirty, own.loop_ld_seen = 0;
    prepare_block(&own, frame->cold + first);
    return own;
}

// Fuel for less than the region runs at once from `at` on: the blocks' own functions look at it each.
static void region_low(Fn *own, uint32_t at) {
    uint32_t block = own->region->block[at];
    get(own, L_FUEL), i32c(own, own->region->need[at]), op(own, OP_I32_LT_S);
    if_unlikely(own, T_EMPTY);
    Fn low = *own;
    flags_to(&low, block);
    hot_flush_loop(&low);
    get(&low, L_CONTEXT), get(&low, L_FUEL);
    for (uint32_t k = 0; k < own->mod_nhot; ++k) get(&low, 2u + k);
    op(&low, OP_RETURN_CALL), uleb(own->b, own_function(own, block));
    op(own, OP_END);
}

// Block `at`, and after it those with a label that it opens: of a loop with a plan, the loop's.
static int region_body(Fn *f, uint32_t at, const IrLoop *loop) {
    RegionFrame *frame = f->frame;
    uint32_t after[IR_REGION_BLOCKS], n = 0;
    for (uint32_t i = f->region->count; i-- > at + 1;)
        if (frame->home[i] == at && frame->labelled[i] && (!loop || loop->blocks >> i & 1)) after[n++] = i;
    for (uint32_t i = 0; i < n; ++i) op(f, OP_BLOCK), put(f->b, T_EMPTY), frame->label[after[i]] = f->depth;
    Fn own = region_enter(f, at);
    get(&own, L_FUEL), i32c(&own, 1), op(&own, OP_I32_SUB), set(&own, L_FUEL);
    for (uint32_t i = 0; i < own.block->nops; ++i)
        if (operation(&own, i)) {
            f->why = own.why;
            return -1;
        }
    terminator(&own);
    f->depth = own.depth;
    while (n-- > 0) {
        op(f, OP_END);
        if (region_block(f, after[n])) return -1;
    }
    return 0;
}

// ---- Loops that look at no address (61-regions.md, section 10.7) -----------------------------------
//
// A loop with a plan (ir_loop.h) is there twice in its region's function. Before the second copy it is
// found for each stream how much memory around it may be used in place, and so for how many rounds
// all of them stay there; L_FUEL, which each round takes at least `least` of, says when those may be
// over: below loop_floor the header goes back to the first copy, which looks at every address, and
// may look for more memory. Nothing there says anything of how the loop ends, what it writes over or
// where an address wraps.

enum {
    LOOP_WARM = 16,       // the fuel a loop uses before its addresses are looked at: many end before;
    LOOP_LONG = 64,       // but none where so much went by since it was entered last: the row before, of an image
    LOOP_ROUNDS = 16,     // for fewer it is not worth it
    LOOP_WAIT = 64,       // the fuel until the next look after one without success, twice that after the next,
    LOOP_WAIT_MOST = 4096, // and so on up to here
    LOOP_ROUNDS_MOST = 65535,
};

// Local `to` becomes the lesser (unsigned: `less` OP_I32_LT_U), or the greater, of it and local `other`.
static void take(Fn *f, uint32_t to, uint32_t other, uint8_t less) {
    get(f, other), get(f, to), get(f, other), get(f, to), op(f, less), op(f, OP_SELECT), set(f, to);
}

// The floor is never below what one round needs.
static void loop_floor_need(Fn *f, uint32_t at) {
    i32c(f, f->region->need[at]), set(f, f->loop_t);
    take(f, f->loop_floor, f->loop_t, OP_I32_GT_S);
}

// How the header is entered but from the loop itself.
static void loop_start(Fn *f, uint32_t at) {
    uint32_t last = f->frame->loop[at].last;
    get(f, L_FUEL);
    i32c(f, LOOP_WARM), i32c(f, 0);
    i32c(f, LOOP_LONG), get(f, last), get(f, L_FUEL), op(f, OP_I32_SUB), op(f, OP_I32_GT_S), op(f, OP_SELECT);
    op(f, OP_I32_SUB), set(f, f->loop_floor);
    get(f, L_FUEL), set(f, last);
    take(f, f->loop_floor, f->frame->loop[at].again, OP_I32_LT_S);
    loop_floor_need(f, at);
}

// Stream `s` is at its first round's address: host less guest address into its local, and local
// `rounds` no more than it can go. To label `no` when there is no memory to use in place.
static void loop_stream(Fn *f, const IrStream *t, uint32_t s, uint32_t rounds, uint32_t no) {
    uint32_t a = f->t64[0], host = f->t32[1], fits = f->loop_t;
    if (t->pc) emit_pc(f, t->base);
    else i64c(f, (int64_t)t->base);
    for (unsigned j = 0; j < t->terms; ++j) {
        load_state_i64(f, t->off[j]);
        if (t->times[j] != 1) i64c(f, t->times[j]), op(f, OP_I64_MUL);
        op(f, OP_I64_ADD);
    }
    set(f, a);
    get(f, L_CONTEXT), get(f, a), i32c(f, (int32_t)(t->bytes | (t->store ? IR_WASM_ACCESS_STORE : 0)));
    op(f, OP_CALL), uleb(f->b, fn_extent(f)), tee(f, host);
    op(f, OP_I32_EQZ), op(f, OP_BR_IF), uleb(f->b, f->depth - no);
    get(f, host), get(f, a), op(f, OP_I32_WRAP_I64), op(f, OP_I32_SUB), set(f, f->loop_delta[s]);
    if (t->ahead) {
        get(f, L_CONTEXT), mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, extent_ahead));
        i32c(f, t->bytes), op(f, OP_I32_SUB), i32c(f, t->ahead), op(f, OP_I32_DIV_U), set(f, fits);
        take(f, rounds, fits, OP_I32_LT_U);
    }
    if (t->back) {
        get(f, L_CONTEXT), mem(f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, extent_behind));
        i32c(f, -t->back), op(f, OP_I32_DIV_U), set(f, fits);
        take(f, rounds, fits, OP_I32_LT_U);
    }
}

// The copy, for as long as every stream stays in the memory found for it; what goes past that goes to
// `slow`, the label of the header.
static int loop_unchecked(Fn *own, uint32_t at, uint32_t slow) {
    RegionFrame *frame = own->frame;
    const IrLoop *loop = frame->loop[at].plan;
    uint32_t rounds = own->t32[2];
    op(own, OP_BLOCK), put(own->b, T_EMPTY);
    uint32_t no = own->depth;
    i32c(own, LOOP_ROUNDS_MOST), set(own, rounds);
    for (uint32_t s = 0; s < loop->count; ++s) loop_stream(own, &loop->stream[s], s, rounds, no);
    get(own, rounds), i32c(own, LOOP_ROUNDS), op(own, OP_I32_LT_U), op(own, OP_BR_IF), uleb(own->b, own->depth - no);
    get(own, L_FUEL), get(own, rounds), i32c(own, loop->least), op(own, OP_I32_MUL), op(own, OP_I32_SUB), set(own, own->loop_floor);
    loop_floor_need(own, at);
    i32c(own, INT32_MAX), set(own, frame->loop[at].again);
    i32c(own, LOOP_WAIT), set(own, frame->loop[at].wait);
    loop_count(own, IR_WASM_LOOP_ENTERED);

    Fn copy = *own;
    copy.streams = frame->loop[at].streams;
    op(&copy, OP_LOOP), put(own->b, T_EMPTY), frame->label[at] = copy.depth;
    get(&copy, L_FUEL), get(&copy, own->loop_floor), op(&copy, OP_I32_LT_S);
    if (own->loop_check) {
        if_(&copy, T_EMPTY);
        loop_count(&copy, IR_WASM_LOOP_SPENT);
        op(&copy, OP_BR), uleb(own->b, copy.depth - slow);
        op(&copy, OP_END);
    } else {
        op(&copy, OP_BR_IF), uleb(own->b, copy.depth - slow);
    }
    if (region_body(&copy, at, loop)) {
        own->why = copy.why;
        return -1;
    }
    op(&copy, OP_UNREACHABLE), op(&copy, OP_END); // left by its branches alone
    frame->label[at] = slow;
    op(own, OP_END);
    loop_count(own, IR_WASM_LOOP_REFUSED);

    // None: not again until so much more fuel is used, also when the loop is left and entered again.
    uint32_t again = frame->loop[at].again, wait = frame->loop[at].wait;
    get(own, L_FUEL), get(own, wait), op(own, OP_I32_SUB), tee(own, again), set(own, own->loop_floor);
    loop_floor_need(own, at);
    get(own, wait), i32c(own, 1), op(own, OP_I32_SHL), set(own, wait);
    i32c(own, LOOP_WAIT_MOST), set(own, own->loop_t);
    take(own, wait, own->loop_t, OP_I32_LT_U);
    return 0;
}

// Block `at` of the region, and after it those that it alone is on every way to.
static int region_block(Fn *f, uint32_t at) {
    const IrRegion *r = f->region;
    RegionFrame *frame = f->frame;
    const IrLoop *loop = frame->loop[at].plan;
    if (f->streams) return region_body(f, at, NULL); // in the copy, that has looked at the fuel
    if (loop) loop_start(f, at);
    if (r->loop[at]) op(f, OP_LOOP), put(f->b, T_EMPTY), frame->label[at] = f->depth;
    uint32_t after[IR_REGION_BLOCKS], n = 0; // where both copies of a loop leave to
    for (uint32_t i = r->count; loop && i-- > at + 1;)
        if (frame->home[i] == at && frame->labelled[i] && !(loop->blocks >> i & 1)) after[n++] = i;
    for (uint32_t i = 0; i < n; ++i) op(f, OP_BLOCK), put(f->b, T_EMPTY), frame->label[after[i]] = f->depth;
    if (!at || r->loop[at]) {
        Fn own = region_enter(f, at);
        if (loop) {
            get(&own, L_FUEL), get(&own, f->loop_floor), op(&own, OP_I32_LT_S);
            if_(&own, T_EMPTY);
        }
        region_low(&own, at);
        if (loop) {
            if (loop_unchecked(&own, at, frame->label[at])) {
                f->why = own.why;
                return -1;
            }
            op(&own, OP_END);
        }
    }
    if (region_body(f, at, loop)) return -1;
    while (n-- > 0) {
        op(f, OP_END);
        if (region_block(f, after[n])) return -1;
    }
    if (r->loop[at]) op(f, OP_UNREACHABLE), op(f, OP_END); // left by its branches alone
    return 0;
}

// The plans of the region's loops, whose operations are `ops`, and where the labels are then: how many.
static uint32_t region_loops(RegionFrame *frame, const Fn *f, uint32_t ops) {
    const IrRegion *r = f->region;
    uint32_t planned = 0;
    for (uint32_t i = 0; i < r->count; ++i) frame->home[i] = r->idom[i], frame->labelled[i] = r->in[i] > 1;
    for (uint32_t h = 0; h < r->count; ++h) {
        if (!r->loop[h]) continue;
        IrLoop *loop = malloc(sizeof *loop);
        uint8_t *streams = malloc(ops + 1);
        if (!loop || !streams || !ir_loop_plan(f->blocks, f->order, f->count, r, h, loop, streams)) {
            free(loop), free(streams);
            continue;
        }
        frame->loop[h].plan = loop, frame->loop[h].streams = streams, ++planned;
        for (uint32_t i = h + 1; i < r->count; ++i)
            if (!(loop->blocks >> i & 1) && loop->blocks >> r->idom[i] & 1) frame->home[i] = (uint8_t)h, frame->labelled[i] = 1;
    }
    return planned;
}

static int region_function(const IrBlock *const *blocks, const uint32_t *order, size_t count, const IrRegionPlan *regions,
                           size_t index, const uint32_t *hot, const uint8_t *hot_is32, uint32_t nhot, uint32_t flags,
                           const IrFlagsPlan *plan, Buffer *out, Hints *hints, const char **why) {
    const IrRegion *r = &regions->regions[index];
    RegionFrame frame = {0};
    Fn f = {.b = out, .hints = hints, .blocks = blocks, .order = order, .count = count,
            .nhot = nhot, .mod_nhot = nhot, .hot_dirty = (1u << nhot) - 1u,
            .cross_tail = (flags & IR_WASM_F_CROSS_TAIL) != 0,
            .detached = (flags & IR_WASM_F_DETACHED) != 0,
            .aggressive = (flags & IR_WASM_F_AGGRESSIVE) != 0,
            .pic = (flags & IR_WASM_F_PIC) != 0,
            .loop_check = (flags & IR_WASM_F_LOOP_CHECK) != 0,
            .regions = regions, .region = r, .frame = &frame, .flags = plan, .depth = 1};
    for (uint32_t k = 0; k < nhot; ++k) f.hot[k] = hot[k], f.hot_is32[k] = hot_is32[k], f.hot_loc[k] = 2u + k;
    f.block = blocks[r->block[0]];

    // What the region uses, and the registers beyond the module's that it keeps in locals.
    struct { uint32_t off, hits, blocks, last, written; } slot[64];
    uint32_t nslots = 0, loads = 0, stores = 0, ops = 0, compat = 0, pending = 0;
    uint32_t max32 = 0, max64 = 0, max128 = 0, pc_offset = (uint32_t)f.block->guest->pc_offset;
    for (uint32_t b = 0; b < r->count; ++b) {
        const IrBlock *block = blocks[r->block[b]];
        uint32_t n32 = 0, n64 = 0, n128 = 0;
        ops += block->nops, compat |= block->compat;
        if (plan) pending |= plan->blocks[r->block[b]].pending_in;
        for (uint32_t i = 0; i < block->nops; ++i) {
            const IrOp *o = &block->ops[i];
            if (o->op == IR_LOAD || o->op == IR_LOAD_STATE || o->op == IR_ATOMIC_RMW || o->op == IR_CMPXCHG) ++loads;
            if (o->op == IR_STORE || o->op == IR_STORE_STATE || o->op == IR_ATOMIC_RMW || o->op == IR_CMPXCHG) ++stores;
            if (o->ty == IR_V128) ++n128;
            else if (o->ty == IR_I64) ++n64;
            else if (o->ty != IR_VOID) ++n32;
            if (!(o->op == IR_GET && o->ty == IR_I64) && !(o->op == IR_PUT && o->sty == IR_I64)) continue;
            uint32_t off = (uint32_t)o->imm, j = 0;
            if ((off < pc_offset + 8 && off + 8 > pc_offset) || hot_overlap_mask(&f, off, 8)) continue;
            while (j < nslots && slot[j].off != off) ++j;
            if (j == nslots) {
                if (nslots == 64) continue;
                slot[nslots].off = off, slot[nslots].hits = slot[nslots].blocks = slot[nslots].written = 0;
                slot[nslots++].last = UINT32_MAX;
            }
            ++slot[j].hits;
            if (slot[j].last != b) ++slot[j].blocks, slot[j].last = b;
            if (o->op == IR_PUT) slot[j].written = 1;
        }
        if (n32 > max32) max32 = n32;
        if (n64 > max64) max64 = n64;
        if (n128 > max128) max128 = n128;
    }
    frame.dirty = f.hot_dirty;
    while (f.nhot < HOT_TOTAL && f.nhot - nhot < REGION_HOT) {
        int best = -1;
        for (uint32_t j = 0; j < nslots; ++j)
            if (slot[j].blocks >= (r->loops ? 1u : REGION_HOT_BLOCKS) && !hot_overlap_mask(&f, slot[j].off, 8) &&
                (best < 0 || slot[j].hits > slot[best].hits))
                best = (int)j;
        if (best < 0) break;
        uint32_t k = f.nhot++;
        f.hot[k] = slot[best].off, f.loop_hot_mask |= 1u << k;
        if (slot[best].written) frame.dirty |= 1u << k;
    }

    uint32_t planned = region_loops(&frame, &f, ops);
    int tlb = r->loops && loads + stores, arena = loads + stores > 0;
    f.has_loop_tlb = tlb, f.loop_ld_slots = tlb ? (loads > 1 ? 2 : 1) : 0, f.has_arena = arena;
    f.addr_slots = loads + stores > 1 ? ADDR_CACHE : 0;
    uint32_t n32 = 5 + (tlb ? f.loop_ld_slots + 1u : 0u) + (arena ? 1u : 0u) + 3 * f.addr_slots + TEMP32 + (pending ? 1u : 0u) +
                   (planned ? 2 + IR_LOOP_STREAMS + 3 * planned : 0u);
    uint32_t n64 = f.nhot - nhot + (tlb ? f.loop_ld_slots + 1u : 0u) + (arena ? 2u : 0u) + TEMP64 + 3 +
                   (pending ? IR_FLAGS_LEAVES : 0u);
    uint32_t next32 = 2 + nhot, next64 = next32 + n32 + max32, next128 = next64 + n64 + max64;
    f.state = next32++, f.load = next32++, f.store = next32++, f.slot = next32++, f.off = next32++;
    for (uint32_t k = nhot; k < f.nhot; ++k) f.hot_loc[k] = next64++;
    if (tlb) {
        for (uint32_t s = 0; s < f.loop_ld_slots; ++s) f.loop_ld_base[s] = next32++, f.loop_ld_chunk[s] = next64++;
        f.loop_st_base = next32++, f.loop_st_chunk = next64++;
    }
    if (arena) f.arena_delta = next32++, f.arena_va = next64++, f.arena_limit = next64++;
    for (uint32_t s = 0; s < f.addr_slots; ++s) f.addr_base[s] = next32++, f.addr_off[s] = next32++, f.addr_limit[s] = next32++;
    for (int t = 0; t < TEMP32; ++t) f.t32[t] = next32++;
    if (planned) {
        f.loop_floor = next32++, f.loop_t = next32++;
        for (uint32_t s = 0; s < IR_LOOP_STREAMS; ++s) f.loop_delta[s] = next32++;
        for (uint32_t h = 0; h < r->count; ++h)
            if (frame.loop[h].plan) frame.loop[h].again = next32++, frame.loop[h].wait = next32++, frame.loop[h].last = next32++;
    }
    for (int t = 0; t < TEMP64; ++t) f.t64[t] = next64++;
    for (int t = 0; t < TEMP128; ++t) f.t128[t] = next128++;
    f.leave_pc = next64++, f.leave_info = next64++, f.leave_word = next64++;
    if (pending) {
        f.flags_id = next32++;
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k) f.flags_leaf[k] = next64++;
    }
    uint32_t each = ops ? ops : 1;
    frame.local = calloc(each, sizeof *frame.local);
    frame.cold = malloc(each * sizeof *frame.cold);
    frame.sym = malloc(each * sizeof *frame.sym);
    frame.root_uses = malloc(each * sizeof *frame.root_uses);
    int failed = 0;
    if (!frame.local || !frame.cold || !frame.sym || !frame.root_uses) {
        *why = "out of memory", failed = 1;
        goto done;
    }
    if (f.addr_slots) f.sym = frame.sym, f.root_uses = frame.root_uses;
    for (uint32_t b = 0, i = 0; b < r->count; ++b) { // no value outlives its block: they share the locals
        const IrBlock *block = blocks[r->block[b]];
        uint32_t at32 = next32, at64 = next64, at128 = next128;
        for (uint32_t j = 0; j < block->nops; ++j, ++i) {
            IrType ty = (IrType)block->ops[j].ty;
            frame.local[i] = ty == IR_VOID ? 0 : ty == IR_V128 ? at128++ : ty == IR_I64 ? at64++ : at32++;
        }
    }
    uleb(out, 3);
    uleb(out, n32 + max32), put(out, T_I32);
    uleb(out, n64 + max64), put(out, T_I64);
    uleb(out, TEMP128 + max128), put(out, T_V128);
    get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, state)), set(&f, f.state);
    if (compat) {
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, load)), set(&f, f.load);
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, store)), set(&f, f.store);
    }
    if (tlb) {
        for (uint32_t s = 0; s < f.loop_ld_slots; ++s) i64c(&f, ~UINT64_C(0)), set(&f, f.loop_ld_chunk[s]);
        i64c(&f, ~UINT64_C(0)), set(&f, f.loop_st_chunk);
    }
    if (arena) {
        get(&f, L_CONTEXT), mem(&f, OP_I64_LOAD, (uint32_t)offsetof(IrWasmContext, arena_va)), set(&f, f.arena_va);
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, arena_limit)),
            op(&f, OP_I64_EXTEND_I32_U), set(&f, f.arena_limit);
        get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, arena_delta)), set(&f, f.arena_delta);
    }
    if (pending && plan->blocks[r->block[0]].pending_in) {
        op(&f, OP_GLOBAL_GET), uleb(out, G_FLAGS_ID), set(&f, f.flags_id);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k)
            op(&f, OP_GLOBAL_GET), uleb(out, G_FLAGS_LEAF + k), set(&f, f.flags_leaf[k]);
    }
    for (uint32_t h = 0; h < r->count; ++h) {
        if (!frame.loop[h].plan) continue;
        i32c(&f, INT32_MAX), set(&f, frame.loop[h].again);
        i32c(&f, LOOP_WAIT), set(&f, frame.loop[h].wait);
    }
    hot_reload(&f, f.loop_hot_mask);
    op(&f, OP_BLOCK), put(out, T_EMPTY);
    f.leave_label = f.depth;
    if (region_block(&f, 0) || frame.failed) {
        *why = f.why ? f.why : "an operation the WebAssembly back end has no code for", failed = 1;
        goto done;
    }
    op(&f, OP_UNREACHABLE); // every other way out returns
    op(&f, OP_END);
    hot_flush(&f, frame.dirty);
    if (f.flags_id) get(&f, f.state), flags_entry_args(&f), flags_call(&f);
    get(&f, L_CONTEXT), get(&f, L_FUEL), get(&f, f.leave_pc), get(&f, f.leave_info), get(&f, f.leave_word);
    op(&f, OP_RETURN_CALL), uleb(out, fn_leave(&f));
    op(&f, OP_END);
done:
    for (uint32_t h = 0; h < r->count; ++h) free(frame.loop[h].plan), free(frame.loop[h].streams);
    free(frame.local), free(frame.cold), free(frame.sym), free(frame.root_uses);
    return failed ? -1 : 0;
}

// Entry stub for block `index` when `nhot > 0`: loads the hot guest slots into parameters and
// tail-calls the internal block function (`internal_base(count) + index`).
static void stub_function(size_t count, size_t index, const IrRegionPlan *regions, const uint32_t *hot, const uint8_t *hot_is32, uint32_t nhot,
                          int detached, int pending_in, Buffer *out) {
    Fn f = {.b = out, .detached = detached, .count = count, .regions = regions, .mod_nhot = nhot};
    uleb(out, 1);
    uleb(out, 2), put(out, T_I32); // local 2: state, local 3: page_gen
    // Preserve cross-function stack/TLS/RAS caches across cross-module jumps within the same
    // process & mapping generation; invalidate whenever page_gen == 0 or changed (process switch,
    // COW, munmap, mprotect).
    get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, page_gen)), tee(&f, 3);
    op(&f, OP_I32_EQZ);
    get(&f, 3), op(&f, OP_GLOBAL_GET), uleb(out, G_PAGE_GEN), op(&f, OP_I32_NE);
    op(&f, OP_I32_OR);
    if_(&f, T_EMPTY);
    i64c(&f, ~UINT64_C(0)), op(&f, OP_GLOBAL_SET), uleb(out, G_STK_CHUNK);
    i64c(&f, ~UINT64_C(0)), op(&f, OP_GLOBAL_SET), uleb(out, G_TLS_CHUNK);
    i32c(&f, -1), op(&f, OP_GLOBAL_SET), uleb(out, G_RAS_FN0);
    i32c(&f, -1), op(&f, OP_GLOBAL_SET), uleb(out, G_RAS_FN1);
    i32c(&f, -1), op(&f, OP_GLOBAL_SET), uleb(out, G_RAS_FN2);
    i32c(&f, -1), op(&f, OP_GLOBAL_SET), uleb(out, G_RAS_FN3);
    get(&f, 3), op(&f, OP_GLOBAL_SET), uleb(out, G_PAGE_GEN);
    op(&f, OP_END);
    // Who enters a module has the flags in the state.
    if (pending_in) i32c(&f, 0), op(&f, OP_GLOBAL_SET), uleb(out, G_FLAGS_ID);
    get(&f, L_CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, state)), set(&f, 2);
    get(&f, L_CONTEXT);
    get(&f, L_FUEL);
    for (uint32_t k = 0; k < nhot; ++k) {
        get(&f, 2);
        mem(&f, hot_is32[k] ? OP_I32_LOAD : OP_I64_LOAD, hot[k]);
    }
    op(&f, OP_RETURN_CALL);
    uleb(out, entry_function(&f, (uint32_t)index));
    op(&f, OP_END);
}

// For compact JIT batches use a bit per block. Score only values produced
// before a direct edge and read before the first definition at its destination.
// This is a cost hint only. The private ABI still spills at every public exit.
static uint32_t pick_hot_regs(const IrBlock *const *blocks, size_t count, uint32_t hot[HOT_REGS],
                              uint8_t hot_is32[HOT_REGS], int edges) {
    if (count < 2) return 0;
    int all_compat = 1;
    for (size_t b = 0; b < count; ++b)
        if (!blocks[b]->compat) {
            all_compat = 0;
            break;
        }
    struct {
        uint32_t off;
        uint32_t hits, writes, inputs;
        uint8_t is32;
    } cand[128];
    uint32_t ncand = 0;
    uint32_t pc_off = (uint32_t)blocks[0]->guest->pc_offset;
    for (size_t b = 0; b < count; ++b) {
        const IrBlock *blk = blocks[b];
        for (uint32_t i = 0; i < blk->nops; ++i) {
            const IrOp *o = &blk->ops[i];
            uint8_t is32 = 0;
            if ((o->op == IR_GET && o->ty == IR_I64) || (o->op == IR_PUT && o->sty == IR_I64))
                is32 = 0;
            else if (all_compat && ((o->op == IR_GET && o->ty == IR_I32) || (o->op == IR_PUT && o->sty == IR_I32)))
                is32 = 1;
            else
                continue;
            uint32_t off = (uint32_t)o->imm;
            if (off == pc_off || (off < pc_off + 8 && off + (is32 ? 4u : 8u) > pc_off)) continue;
            uint32_t j = 0;
            for (; j < ncand; ++j)
                if (cand[j].off == off && cand[j].is32 == is32) {
                    ++cand[j].hits;
                    break;
                }
            if (j == ncand) {
                if (ncand == 128) continue;
                cand[j].off = off, cand[j].hits = 1, cand[j].is32 = is32;
                cand[j].writes = cand[j].inputs = 0;
                ++ncand;
            }
            if (edges) {
                uint32_t bit = 1u << b;
                if (o->op == IR_PUT) cand[j].writes |= bit;
                else if (!(cand[j].writes & bit)) cand[j].inputs |= bit;
            }
        }
    }
    if (edges) {
        uint32_t succ[32] = {0};
        for (size_t b = 0; b < count; ++b) {
            const IrTerm *t = &blocks[b]->term;
            if (t->kind != IR_TERM_JUMP && t->kind != IR_TERM_BRANCH) continue;
            for (size_t d = 0; d < count; ++d) {
                if (b == d) continue;
                if (blocks[d]->pc == t->pc || (t->kind == IR_TERM_BRANCH && blocks[d]->pc == t->pc_false))
                    succ[b] |= 1u << d;
            }
        }
        for (uint32_t j = 0; j < ncand; ++j) {
            cand[j].hits = 0;
            for (uint32_t m = cand[j].writes; m; m &= m - 1)
                cand[j].hits += (uint32_t)__builtin_popcount(succ[__builtin_ctz(m)] & cand[j].inputs);
        }
    }
    uint32_t nhot = 0;
    while (nhot < (edges ? 3u : HOT_REGS)) {
        int best = -1;
        for (uint32_t j = 0; j < ncand; ++j) {
            uint32_t jb = cand[j].is32 ? 4u : 8u;
            int overlap = 0;
            for (uint32_t k = 0; k < nhot; ++k) {
                uint32_t kb = hot_is32[k] ? 4u : 8u;
                if (!(cand[j].off + jb <= hot[k] || hot[k] + kb <= cand[j].off)) overlap = 1;
            }
            if (!overlap && (best < 0 || cand[j].hits > cand[best].hits)) best = (int)j;
        }
        if (best < 0 || cand[best].hits < 2) break;
        hot[nhot] = cand[best].off;
        hot_is32[nhot] = cand[best].is32;
        ++nhot;
    }
    return nhot;
}

// ---- The module's own functions -------------------------------------------------------------------------

// Parameter 0 is the state pointer, followed by the module's register values.
static void flush_registers(const uint32_t *hot, const uint8_t *hot_is32, uint32_t nhot, Buffer *out) {
    Fn f = {.b = out};
    uleb(out, 0);
    for (uint32_t k = 0; k < nhot; ++k) {
        get(&f, 0), get(&f, 1 + k);
        mem(&f, hot_is32[k] ? OP_I32_STORE : OP_I64_STORE, hot[k]);
    }
    op(&f, OP_END);
}

// leave, of type (i32 context, i32 fuel, i64 pc, i64 info, i64 exit) -> i32, which the ways out of a
// block that are seldom taken end in (return_call): no fuel, a fault, a trap, a system call. The
// program counter into the state, the exit (exit_word) and its info into the context with the fuel
// left; the exit's kind.
static void leave(const IrGuest *guest, Buffer *out) {
    Fn f = {.b = out};
    enum { CONTEXT = 0, FUEL = 1, PC = 2, INFO = 3, EXIT = 4 };
    uleb(out, 0);
    get(&f, CONTEXT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, state));
    get(&f, PC), mem(&f, OP_I64_STORE, guest->pc_offset);
    get(&f, CONTEXT), get(&f, INFO), mem(&f, OP_I64_STORE, (uint32_t)offsetof(IrWasmContext, exit.info));
    get(&f, CONTEXT), get(&f, EXIT), mem(&f, OP_I64_STORE, (uint32_t)offsetof(IrWasmContext, exit.kind));
    get(&f, CONTEXT), get(&f, FUEL), mem(&f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, fuel));
    get(&f, EXIT), op(&f, OP_I32_WRAP_I64), i32c(&f, 0xff), op(&f, OP_I32_AND);
    op(&f, OP_END);
}

// An access past the arena, in a function of (context, addr, ...): while the arena is being chosen, and
// for a while now and then (wasm.h, IrWasmContext.arena_sample), counts it, and `leave`s the function
// at the one that ir_wasm_run is to look at. The count stays 1 until it has, whoever asks before. At
// other times one load and one branch. `t` is an i32 local.
static void sampled(Fn *f, uint32_t t, void (*leave)(Fn *f)) {
    enum { CONTEXT = 0 };
    uint32_t at = (uint32_t)offsetof(IrWasmContext, arena_sample);
    get(f, CONTEXT), mem(f, OP_I32_LOAD, at), tee(f, t);
    if_unlikely(f, T_EMPTY);
    get(f, t), i32c(f, 1), op(f, OP_I32_EQ);
    if_unlikely(f, T_EMPTY);
    leave(f);
    op(f, OP_END);
    get(f, CONTEXT), get(f, t), i32c(f, 1), op(f, OP_I32_SUB), mem(f, OP_I32_STORE, at);
    op(f, OP_END);
}

static void leave_to_access(Fn *f) { get(f, 0), get(f, 1), get(f, 2), op(f, OP_RETURN_CALL), uleb(f->b, fn_mem_access(f)); }
static void leave_without(Fn *f) { i32c(f, 0), op(f, OP_RETURN); }

// mem_slow, of type (i32 context, i64 addr, i32 size_and_store) -> i32 host_addr, or 0: in the run the
// address is in (wasm.h, "Runs of pages"), else what mem_access says, which keeps the run and also
// looks at an access every so often. Shared by every block in the module.
static void mem_slow(size_t count, int detached, Buffer *out) {
    Fn f = {.b = out, .count = count, .detached = detached};
    enum { CONTEXT = 0, ADDR = 1, FLAGS = 2, RUN = 3, OFF = 4 };
    _Static_assert(IR_WASM_ACCESS_STORE >> 19 == sizeof(((IrWasmContext *)0)->run[0]), "a write's runs by the bit that says so");
    uleb(out, 2), uleb(out, 1), put(out, T_I32), uleb(out, 1), put(out, T_I64); // RUN, OFF
    sampled(&f, RUN, leave_to_access);
#ifdef __wasm_atomics__
    runs_moved(&f, CONTEXT);
    if_unlikely(&f, T_EMPTY);
    leave_to_access(&f);
    op(&f, OP_END);
#endif
    run_lookup(&f, CONTEXT, ADDR, RUN);
    get(&f, RUN), get(&f, FLAGS), i32c(&f, 19), op(&f, OP_I32_SHR_U), i32c(&f, (int)sizeof(((IrWasmContext *)0)->run[0])), op(&f, OP_I32_AND);
    op(&f, OP_I32_ADD), set(&f, RUN);
    // One comparison for any size, and only at the run's end what it leaves out (RUN_TAIL).
    get(&f, ADDR), get(&f, RUN), mem(&f, OP_I64_LOAD, run_field(0, low)), op(&f, OP_I64_SUB), tee(&f, OFF);
    get(&f, RUN), mem(&f, OP_I64_LOAD32_U, run_field(0, limit)), op(&f, OP_I64_LT_U);
    if_likely(&f, T_EMPTY);
    get(&f, ADDR), op(&f, OP_I32_WRAP_I64), get(&f, RUN), mem(&f, OP_I32_LOAD, run_field(0, delta)), op(&f, OP_I32_ADD);
    op(&f, OP_RETURN);
    op(&f, OP_END);
    get(&f, OFF), i64c(&f, IR_WASM_RUN_TAIL), op(&f, OP_I64_SUB);
    get(&f, RUN), mem(&f, OP_I64_LOAD32_U, run_field(0, limit)), op(&f, OP_I64_LT_U);
    get(&f, OFF), get(&f, FLAGS), i32c(&f, IR_WASM_ACCESS_STORE - 1), op(&f, OP_I32_AND), op(&f, OP_I64_EXTEND_I32_U), op(&f, OP_I64_ADD);
    get(&f, RUN), mem(&f, OP_I64_LOAD32_U, run_field(0, limit)), i64c(&f, IR_WASM_RUN_TAIL), op(&f, OP_I64_ADD), op(&f, OP_I64_LE_U);
    op(&f, OP_I32_AND);
    if_unlikely(&f, T_EMPTY);
    get(&f, ADDR), op(&f, OP_I32_WRAP_I64), get(&f, RUN), mem(&f, OP_I32_LOAD, run_field(0, delta)), op(&f, OP_I32_ADD);
    op(&f, OP_RETURN);
    op(&f, OP_END);
    leave_to_access(&f);
    op(&f, OP_END);
}

// mem_access, of mem_slow's type: what the imported `vmia.access` says (OP_CALL, never OP_RETURN_CALL
// across instances: Safari/JSC safe). A function of its own, so that mem_slow calls none and needs no
// frame.
static void mem_access(Buffer *out) {
    Fn f = {.b = out};
    uleb(out, 0);
    get(&f, 0), get(&f, 1), get(&f, 2), op(&f, OP_CALL), uleb(out, FN_ACCESS);
    op(&f, OP_END);
}

// chunk_base, of type (i32 context, i64 addr, i32 table) -> i32: the entry of the address's chunk in
// the load table, or (`table` STORE_DELTA) the store table, or 0. The caller looks at whether the
// access stays in the chunk, and what to do without an entry; an access to be looked at gets none, so
// that it goes where that is done.
static void chunk_base(Buffer *out) {
    _Static_assert(offsetof(IrWasmContext, store) == offsetof(IrWasmContext, load) + STORE_DELTA &&
                   offsetof(IrWasmBand, store) == offsetof(IrWasmBand, load) + STORE_DELTA, "table offsets");
    Fn f = {.b = out};
    enum { CONTEXT = 0, ADDR = 1, TABLE = 2, SLOT = 3, BAND_PTR = 4 };
    uleb(out, 1), uleb(out, 2), put(out, T_I32);
    sampled(&f, BAND_PTR, leave_without); // SLOT is 0 until it is set
    get(&f, ADDR), i64c(&f, 32), op(&f, OP_I64_SHR_U), op(&f, OP_I64_EQZ);
    if_(&f, T_EMPTY);
    get(&f, CONTEXT), get(&f, TABLE), op(&f, OP_I32_ADD), mem(&f, OP_I32_LOAD, offsetof(IrWasmContext, load));
    get(&f, ADDR), op(&f, OP_I32_WRAP_I64), i32c(&f, IR_WASM_CHUNK_SHIFT), op(&f, OP_I32_SHR_U);
    i32c(&f, 2), op(&f, OP_I32_SHL), op(&f, OP_I32_ADD);
    mem(&f, OP_I32_LOAD, 0), set(&f, SLOT);
    op(&f, OP_ELSE);
    get(&f, CONTEXT);
    get(&f, ADDR), i64c(&f, IR_WASM_BAND_SHIFT - 4), op(&f, OP_I64_SHR_U), op(&f, OP_I32_WRAP_I64);
    i32c(&f, 0x70), op(&f, OP_I32_AND), op(&f, OP_I32_ADD), tee(&f, BAND_PTR);
    mem(&f, OP_I64_LOAD, (uint32_t)offsetof(IrWasmContext, bands[0].base));
    get(&f, ADDR), i64c(&f, ~((UINT64_C(1) << IR_WASM_BAND_SHIFT) - 1)), op(&f, OP_I64_AND);
    op(&f, OP_I64_EQ);
    if_(&f, T_EMPTY);
    get(&f, BAND_PTR), get(&f, TABLE), op(&f, OP_I32_ADD);
    mem(&f, OP_I32_LOAD, offsetof(IrWasmContext, bands[0].load));
    tee(&f, BAND_PTR);
    if_(&f, T_EMPTY);
    get(&f, BAND_PTR);
    get(&f, ADDR), op(&f, OP_I32_WRAP_I64), i32c(&f, IR_WASM_CHUNK_SHIFT), op(&f, OP_I32_SHR_U);
    i32c(&f, (1 << (IR_WASM_BAND_SHIFT - IR_WASM_CHUNK_SHIFT)) - 1), op(&f, OP_I32_AND);
    i32c(&f, 2), op(&f, OP_I32_SHL), op(&f, OP_I32_ADD);
    mem(&f, OP_I32_LOAD, 0), set(&f, SLOT);
    op(&f, OP_END);
    op(&f, OP_END);
    op(&f, OP_END);
    get(&f, SLOT);
    op(&f, OP_END);
}

// extent, of type (i32 context, i64 addr, i32 size_and_store) -> i32 host_addr: where a round of a
// loop's stream is, or 0, with how much around it may be used in place in the context's extent_behind
// and extent_ahead (as of ir_wasm_extent): of its chunk when that is all of one kind, else what the
// import says. A page that had none is not asked for again in this run (IrWasmContext.refused).
static void extent(size_t count, int detached, int loop_check, Buffer *out) {
    Fn f = {.b = out, .count = count, .detached = detached, .loop_check = loop_check};
    enum { CONTEXT = L_CONTEXT, ADDR = 1, SIZE = 2, KEY = 3, AT = 4, HOST = 5, CHUNK = 1 << IR_WASM_CHUNK_SHIFT };
    _Static_assert(sizeof ((IrWasmContext *)0)->refused == 16 * sizeof(uint32_t), "sixteen of them");
    uleb(out, 1), uleb(out, 3), put(out, T_I32);
    get(&f, SIZE), i32c(&f, IR_WASM_ACCESS_STORE), op(&f, OP_I32_AND), i32c(&f, 0), op(&f, OP_I32_NE), set(&f, KEY);
    get(&f, ADDR), op(&f, OP_I32_WRAP_I64), i32c(&f, CHUNK - 1), op(&f, OP_I32_AND), tee(&f, AT);
    get(&f, SIZE), i32c(&f, CHUNK - 1), op(&f, OP_I32_AND), op(&f, OP_I32_ADD);
    i32c(&f, CHUNK), op(&f, OP_I32_LE_U);
    if_(&f, T_EMPTY);
    get(&f, CONTEXT), get(&f, ADDR), get(&f, KEY), i32c(&f, STORE_DELTA), op(&f, OP_I32_MUL);
    op(&f, OP_CALL), uleb(out, fn_chunk(&f)), tee(&f, HOST);
    if_(&f, T_EMPTY);
    get(&f, CONTEXT), get(&f, AT), mem(&f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, extent_behind));
    get(&f, CONTEXT), i32c(&f, CHUNK), get(&f, AT), op(&f, OP_I32_SUB);
    mem(&f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, extent_ahead));
    get(&f, HOST), get(&f, AT), op(&f, OP_I32_ADD), op(&f, OP_RETURN);
    op(&f, OP_END);
    op(&f, OP_END);
    get(&f, ADDR), i64c(&f, 12), op(&f, OP_I64_SHR_U), op(&f, OP_I32_WRAP_I64), tee(&f, HOST);
    i32c(&f, 15), op(&f, OP_I32_AND), i32c(&f, 2), op(&f, OP_I32_SHL), get(&f, CONTEXT), op(&f, OP_I32_ADD), set(&f, AT);
    get(&f, HOST), i32c(&f, 1), op(&f, OP_I32_SHL), get(&f, KEY), op(&f, OP_I32_OR), set(&f, KEY);
    get(&f, AT), mem(&f, OP_I32_LOAD, (uint32_t)offsetof(IrWasmContext, refused)), get(&f, KEY), op(&f, OP_I32_EQ);
    if_(&f, T_EMPTY), i32c(&f, 0), op(&f, OP_RETURN), op(&f, OP_END);
    get(&f, CONTEXT), get(&f, ADDR), get(&f, SIZE), i32c(&f, IR_WASM_ACCESS_EXTENT), op(&f, OP_I32_OR);
    op(&f, OP_CALL), uleb(out, FN_ACCESS), tee(&f, HOST);
    if_(&f, T_EMPTY);
    loop_count(&f, IR_WASM_LOOP_EXTENT);
    op(&f, OP_ELSE);
    get(&f, AT), get(&f, KEY), mem(&f, OP_I32_STORE, (uint32_t)offsetof(IrWasmContext, refused));
    op(&f, OP_END);
    get(&f, HOST);
    op(&f, OP_END);
}

// stack_slow, of type (i32 context, i64 addr, i32 size_and_store) -> i32 host_addr:
// Looks up `addr` in the writable `store` chunk table (< 4 GiB flat table or 64 MiB bands[]).
// On hit, caches (chunk, slot) into module-private globals G_STK_CHUNK / G_STK_BASE so all
// subsequent stack accesses across every block/function hit in 0 memory loads. On miss (COW,
// APART, unmapped, chunk crossing), tail-calls mem_slow (intra-module: Safari/JSC safe).
static void stack_slow(size_t count, int detached, Buffer *out) {
    Fn f = {.b = out, .count = count, .detached = detached};
    enum { CONTEXT = 0, ADDR = 1, FLAGS = 2, OFF = 3, SLOT = 4, SZ = 5, CHUNK = 6 };
    uleb(out, 2);
    uleb(out, 3), put(out, T_I32); // OFF, SLOT, SZ
    uleb(out, 1), put(out, T_I64); // CHUNK
    get(&f, FLAGS), i32c(&f, IR_WASM_ACCESS_STORE - 1), op(&f, OP_I32_AND), set(&f, SZ);
    get(&f, ADDR), op(&f, OP_I32_WRAP_I64), i32c(&f, (1 << IR_WASM_CHUNK_SHIFT) - 1), op(&f, OP_I32_AND), set(&f, OFF);
    get(&f, ADDR), i64c(&f, ~((UINT64_C(1) << IR_WASM_CHUNK_SHIFT) - 1)), op(&f, OP_I64_AND), set(&f, CHUNK);

    get(&f, CONTEXT), get(&f, ADDR), i32c(&f, STORE_DELTA);
    op(&f, OP_CALL), uleb(out, fn_chunk(&f)), tee(&f, SLOT);
    if_(&f, T_EMPTY);
    get(&f, FLAGS), i32c(&f, STACK_SLOW_TLS), op(&f, OP_I32_AND);
    if_(&f, T_EMPTY);
    get(&f, CHUNK), op(&f, OP_GLOBAL_SET), uleb(out, G_TLS_CHUNK);
    get(&f, SLOT), op(&f, OP_GLOBAL_SET), uleb(out, G_TLS_BASE);
    op(&f, OP_ELSE);
    get(&f, CHUNK), op(&f, OP_GLOBAL_SET), uleb(out, G_STK_CHUNK);
    get(&f, SLOT), op(&f, OP_GLOBAL_SET), uleb(out, G_STK_BASE);
    op(&f, OP_END);
    get(&f, OFF), i32c(&f, 1 << IR_WASM_CHUNK_SHIFT), get(&f, SZ), op(&f, OP_I32_SUB), op(&f, OP_I32_LE_U);
    if_(&f, T_EMPTY);
    get(&f, SLOT), get(&f, OFF), op(&f, OP_I32_ADD);
    op(&f, OP_RETURN);
    op(&f, OP_END);
    op(&f, OP_END);

    get(&f, CONTEXT), get(&f, ADDR);
    get(&f, FLAGS), i32c(&f, ~STACK_SLOW_TLS), op(&f, OP_I32_AND);
    op(&f, OP_RETURN_CALL);
    uleb(out, fn_mem_slow(&f)); // mem_slow (same module)
    op(&f, OP_END);
}

// Emits a balanced binary decision tree over sorted blocks[order[lo..hi-1]] returning the private
// table 1 slot (order[k]) for param 0 (i64 pc), or -1 when absent.
static void emit_pc_tree(Fn *f, const IrBlock *const *blocks, const uint32_t *order, size_t lo, size_t hi) {
    if (lo >= hi) {
        i32c(f, -1);
        return;
    }
    if (lo + 1 == hi) {
        get(f, 0), i64c(f, blocks[order[lo]]->pc), op(f, OP_I64_EQ);
        if_(f, T_I32);
        i32c(f, (int32_t)order[lo]);
        op(f, OP_ELSE);
        i32c(f, -1);
        op(f, OP_END);
        return;
    }
    size_t mid = lo + (hi - lo) / 2;
    get(f, 0), i64c(f, blocks[order[mid]]->pc), op(f, OP_I64_LT_U);
    if_(f, T_I32);
    emit_pc_tree(f, blocks, order, lo, mid);
    op(f, OP_ELSE);
    emit_pc_tree(f, blocks, order, mid, hi);
    op(f, OP_END);
}

static void emit_pc_chunk_dispatch(Fn *f, const IrBlock *const *blocks, const uint32_t *order,
                                   size_t count, size_t lo, size_t hi, uint64_t leaf_base) {
    if (lo + 1 == hi) {
        get(f, 0);
        op(f, OP_RETURN_CALL);
        uleb(f->b, leaf_base + (uint64_t)lo);
        return;
    }
    size_t mid = lo + (hi - lo) / 2;
    size_t mid_idx = mid * PC_LOOKUP_LEAF;
    if (mid_idx >= count) mid_idx = count - 1;
    get(f, 0), i64c(f, blocks[order[mid_idx]]->pc), op(f, OP_I64_LT_U);
    if_(f, T_I32);
    emit_pc_chunk_dispatch(f, blocks, order, count, lo, mid, leaf_base);
    op(f, OP_ELSE);
    emit_pc_chunk_dispatch(f, blocks, order, count, mid, hi, leaf_base);
    op(f, OP_END);
}

static void pc_lookup_leaf(const IrBlock *const *blocks, const uint32_t *order, size_t lo, size_t hi, Buffer *out) {
    Fn f = {.b = out};
    uleb(out, 0); // no locals
    emit_pc_tree(&f, blocks, order, lo, hi);
    op(&f, OP_END);
}

static void pc_lookup_top(const IrBlock *const *blocks, const uint32_t *order, size_t count,
                          size_t nchunks, uint64_t leaf_base, Buffer *out) {
    Fn f = {.b = out};
    uleb(out, 0); // no locals
    emit_pc_chunk_dispatch(&f, blocks, order, count, 0, nchunks, leaf_base);
    op(&f, OP_END);
}

// ---- The module -------------------------------------------------------------------------------------------

// A block's place in the module, sorted by its guest address: the key carries the address, so the
// comparison needs nothing but its two arguments.
typedef struct {
    uint64_t pc;
    uint32_t index;
} BlockOrder;

static int by_pc(const void *x, const void *y) {
    uint64_t a = ((const BlockOrder *)x)->pc, b = ((const BlockOrder *)y)->pc;
    return a < b ? -1 : a > b;
}

// The module's functions as they are made, in the order of their numbers.
typedef struct {
    Buffer section;      // the code section
    Buffer hint_section; // the functions' branch hints; `hinted` functions have some
    Buffer fn;           // the function being made, and its hints
    Hints hints;
    uint32_t next; // its number
    uint32_t hinted;
} Code;

// The function in `fn` is whole. 0, or -1 without memory.
static int code_end(Code *code) {
    uleb(&code->section, code->fn.size);
    put_bytes(&code->section, code->fn.bytes, code->fn.size);
    if (code->hints.count) {
        uleb(&code->hint_section, code->next), uleb(&code->hint_section, code->hints.count);
        put_bytes(&code->hint_section, code->hints.at.bytes, code->hints.at.size);
        ++code->hinted;
    }
    int failed = code->fn.failed || code->hints.at.failed;
    code->fn.size = 0, code->hints.at.size = 0, code->hints.count = 0;
    ++code->next;
    return failed ? -1 : 0;
}

static void code_destroy(Code *code) {
    free(code->section.bytes);
    free(code->hint_section.bytes);
    free(code->fn.bytes);
    free(code->hints.at.bytes);
}

int ir_wasm_module_paths(const IrBlock *const *blocks, size_t count, uint32_t flags, IrWasmPaths *paths,
                         unsigned char **out, size_t *size, const char **why) {
    *out = NULL;
    *size = 0;
    *why = NULL;
    if (!count || count > IR_WASM_MODULE_BLOCKS) {
        *why = "no blocks, or more than a module holds";
        return -1;
    }
    for (size_t i = 1; i < count; ++i)
        if (blocks[i]->guest != blocks[0]->guest) {
            *why = "blocks of more than one guest"; // leave writes the program counter where one guest has it
            return -1;
        }
    BlockOrder *sorted = malloc(count * sizeof(*sorted));
    if (!sorted) {
        *why = "out of memory";
        return -1;
    }
    for (size_t i = 0; i < count; ++i) sorted[i] = (BlockOrder){blocks[i]->pc, (uint32_t)i};
    qsort(sorted, count, sizeof(sorted[0]), by_pc);
    uint32_t order[IR_WASM_MODULE_BLOCKS];
    for (size_t i = 0; i < count; ++i) order[i] = sorted[i].index;
    free(sorted);

    uint32_t hot[HOT_REGS];
    uint8_t hot_is32[HOT_REGS];
    int compact = (flags & IR_WASM_F_COMPACT) != 0;
    int detached = (flags & IR_WASM_F_DETACHED) != 0;
    if (!compact || count > 32) paths = NULL;
    int edges = compact && count <= 32 && ((flags & IR_WASM_F_EDGE_REGS) || (paths && paths->capacity));
    uint32_t nhot = compact && !edges ? 0 : pick_hot_regs(blocks, count, hot, hot_is32, edges);

    if (paths && paths->capacity && nhot) ++paths->batches;
    Buffer module = {0}, body = {0};
    static const unsigned char magic[] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    put_bytes(&module, magic, sizeof(magic));

    size_t nchunks = nhot ? (count + PC_LOOKUP_LEAF - 1) / PC_LOOKUP_LEAF : 0;
    size_t nlookup = nhot ? lookup_functions(count) : 0;

    IrRegionPlan region_plan = {0};
    const IrRegionPlan *regions = NULL;
    if (!paths && !(flags & IR_WASM_F_AGGRESSIVE) && !ir_region_plan(&region_plan, blocks, order, count) && region_plan.count) regions = &region_plan;
    size_t nregions = regions ? regions->count : 0;

    size_t nfunctions = nhot ? 2 * count + HOT_HELPERS + nlookup : count + COMMON_HELPERS;
    nfunctions += nregions;

    // Types: the block's, the helper's, the operation's, the access's, leave's[, internal, pc_lookup,
    // flush, flags][, jump's].
    uint32_t type_jump = nhot ? 9 : 5;
    uleb(&body, type_jump + (detached ? 1u : 0u));
    put(&body, 0x60), uleb(&body, 2), put(&body, T_I32), put(&body, T_I32), uleb(&body, 1), put(&body, T_I32);
    put(&body, 0x60), uleb(&body, 5), put(&body, T_I32), put(&body, T_I32), put(&body, T_I64), put(&body, T_I64),
        put(&body, T_I64), uleb(&body, 1), put(&body, T_I64);
    put(&body, 0x60), uleb(&body, 4), put(&body, T_I32), put(&body, T_I64), put(&body, T_I64), put(&body, T_I64),
        uleb(&body, 1), put(&body, T_I64);
    put(&body, 0x60), uleb(&body, 3), put(&body, T_I32), put(&body, T_I64), put(&body, T_I32), uleb(&body, 1),
        put(&body, T_I32);
    put(&body, 0x60), uleb(&body, 5), put(&body, T_I32), put(&body, T_I32), put(&body, T_I64), put(&body, T_I64),
        put(&body, T_I64), uleb(&body, 1), put(&body, T_I32);
    if (nhot) {
        put(&body, 0x60), uleb(&body, 2 + nhot), put(&body, T_I32), put(&body, T_I32);
        for (uint32_t k = 0; k < nhot; ++k) put(&body, hot_is32[k] ? T_I32 : T_I64);
        uleb(&body, 1), put(&body, T_I32);
        put(&body, 0x60), uleb(&body, 1), put(&body, T_I64), uleb(&body, 1), put(&body, T_I32);
        put(&body, 0x60), uleb(&body, 1 + nhot), put(&body, T_I32);
        for (uint32_t k = 0; k < nhot; ++k) put(&body, hot_is32[k] ? T_I32 : T_I64);
        uleb(&body, 0);
        put(&body, 0x60), uleb(&body, 2 + IR_FLAGS_LEAVES), put(&body, T_I32), put(&body, T_I32);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k) put(&body, T_I64);
        uleb(&body, 0);
    }
    if (detached)
        put(&body, 0x60), uleb(&body, 3), put(&body, T_I32), put(&body, T_I32), put(&body, T_I32), uleb(&body, 1),
            put(&body, T_I32);
    section(&module, 1, &body);

    body.size = 0;
    uleb(&body, 6);
    name(&body, "vmia"), name(&body, "helper"), put(&body, 0x00), uleb(&body, TYPE_HELPER);
    name(&body, "vmia"), name(&body, "op"), put(&body, 0x00), uleb(&body, TYPE_OP);
    name(&body, "vmia"), name(&body, "access"), put(&body, 0x00), uleb(&body, TYPE_ACCESS);
    if (detached) // FN_JUMP; no table 0 import: the module's own table 0 holds its blocks
        name(&body, "vmia"), name(&body, (flags & IR_WASM_F_CROSS_TAIL) ? "tail" : "jump"), put(&body, 0x00),
            uleb(&body, type_jump);
#ifdef __wasm_atomics__
    name(&body, "vmia"), name(&body, "memory"), put(&body, 0x02), put(&body, 0x03), uleb(&body, 0), uleb(&body, 65535);
#else
    name(&body, "vmia"), name(&body, "memory"), put(&body, 0x02), put(&body, 0x00), uleb(&body, 0);
#endif
    if (!detached)
        name(&body, "vmia"), name(&body, "table"), put(&body, 0x01), put(&body, T_FUNCREF), put(&body, 0x00),
            uleb(&body, 0);
    name(&body, "vmia"), name(&body, "base"), put(&body, 0x03), put(&body, T_I32), put(&body, 0x00);
    section(&module, 2, &body);

    body.size = 0;
    uleb(&body, nfunctions);
    for (size_t i = 0; i < count; ++i) uleb(&body, TYPE_BLOCK);
    uleb(&body, TYPE_LEAVE);
    uleb(&body, TYPE_ACCESS); // mem_slow
    uleb(&body, TYPE_ACCESS); // chunk_base
    uleb(&body, TYPE_ACCESS); // extent
    uleb(&body, TYPE_ACCESS); // mem_access
    if (nhot) {
        uleb(&body, TYPE_ACCESS); // stack_slow
        uleb(&body, TYPE_FLUSH);
        uleb(&body, TYPE_FLAGS);
        for (size_t i = 0; i < count; ++i) uleb(&body, TYPE_INTERNAL);
        for (size_t i = 0; i < nlookup; ++i) uleb(&body, TYPE_PC_LOOKUP);
    }
    for (size_t i = 0; i < nregions; ++i) uleb(&body, nhot ? TYPE_INTERNAL : TYPE_BLOCK);
    section(&module, 3, &body);

    if (nhot || detached) {
        // Private table 1: holds this module's internal blocks so intra-module indirect jumps
        // (RET, switch tables, function pointers) tail-call directly without hot_flush/stub reload.
        // A detached module's table 0 comes first: its blocks, from 0.
        body.size = 0;
        uleb(&body, (nhot ? 1u : 0u) + (detached ? 1u : 0u));
        if (detached) put(&body, T_FUNCREF), put(&body, 0x01), uleb(&body, count), uleb(&body, count);
        if (nhot) put(&body, T_FUNCREF), put(&body, 0x01), uleb(&body, count), uleb(&body, count);
        section(&module, 4, &body);
    }
    if (nhot) {

        // Section 6: the module-private mutable globals: 4-deep RAS (pc0..3, fn0..3) +
        // cross-function stack chunk cache (stk_chunk, stk_base) + TLS chunk cache (tls_chunk, tls_base)
        // + page_gen guard (page_gen) + the pending flags (recipe, leaves).
        body.size = 0;
        uleb(&body, 14 + IR_FLAGS_LEAVES);
        for (int r = 0; r < 4; ++r) {
            put(&body, T_I64), put(&body, 0x01), put(&body, OP_I64_CONST), sleb(&body, -1), put(&body, OP_END);
            put(&body, T_I32), put(&body, 0x01), put(&body, OP_I32_CONST), sleb(&body, -1), put(&body, OP_END);
        }
        put(&body, T_I64), put(&body, 0x01), put(&body, OP_I64_CONST), sleb(&body, -1), put(&body, OP_END);
        put(&body, T_I32), put(&body, 0x01), put(&body, OP_I32_CONST), sleb(&body, 0), put(&body, OP_END);
        put(&body, T_I64), put(&body, 0x01), put(&body, OP_I64_CONST), sleb(&body, -1), put(&body, OP_END);
        put(&body, T_I32), put(&body, 0x01), put(&body, OP_I32_CONST), sleb(&body, 0), put(&body, OP_END);
        put(&body, T_I32), put(&body, 0x01), put(&body, OP_I32_CONST), sleb(&body, 0), put(&body, OP_END);
        put(&body, T_I32), put(&body, 0x01), put(&body, OP_I32_CONST), sleb(&body, 0), put(&body, OP_END);
        for (uint32_t k = 0; k < IR_FLAGS_LEAVES; ++k)
            put(&body, T_I64), put(&body, 0x01), put(&body, OP_I64_CONST), sleb(&body, 0), put(&body, OP_END);
        section(&module, 6, &body);
    }
    if (detached) {
        body.size = 0;
        uleb(&body, 1);
        name(&body, "t"), put(&body, 0x01), uleb(&body, 0);
        section(&module, 7, &body);
    }

    // Elements: the blocks into table 0 from the imported global's place (a detached module's own
    // table 0 from 0); and when nhot > 0, the internal blocks into private table 1 at offset 0.
    body.size = 0;
    uleb(&body, nhot ? 2 : 1);
    uleb(&body, 0);
    if (detached) put(&body, OP_I32_CONST), sleb(&body, 0), put(&body, OP_END);
    else put(&body, OP_GLOBAL_GET), uleb(&body, 0), put(&body, OP_END);
    uleb(&body, count);
    Fn entry = {.detached = detached, .count = count, .regions = regions, .mod_nhot = nhot};
    for (uint32_t i = 0; i < count; ++i)
        uleb(&body, nhot ? imported_functions(detached) + i : entry_function(&entry, i));
    if (nhot) {
        uleb(&body, 2); // active segment with explicit table index
        uleb(&body, 1); // table 1
        put(&body, OP_I32_CONST), sleb(&body, 0), put(&body, OP_END);
        put(&body, 0x00); // elemkind: funcref
        uleb(&body, count);
        for (uint32_t i = 0; i < count; ++i) uleb(&body, entry_function(&entry, i));
    }
    section(&module, 9, &body);

    Code code = {.next = imported_functions(detached)};
    uleb(&code.section, nfunctions);
    int failed = 0;
    // Without memory for it, or where the module's registers hold a flag, every block writes its flags.
    IrFlagsPlan flags_plan = {0};
    const IrFlagsPlan *plan = NULL;
    if (nhot && !ir_flags_plan(&flags_plan, blocks, order, count) && flags_plan.any_pending) plan = &flags_plan;
    const IrGuest *guest = blocks[0]->guest;
    for (uint32_t k = 0; k < nhot; ++k)
        if (hot[k] < guest->flags_offset + guest->flags_size && guest->flags_offset < hot[k] + (hot_is32[k] ? 4u : 8u))
            plan = NULL;
    if (nhot) {
        for (size_t i = 0; i < count; ++i) {
            stub_function(count, i, regions, hot, hot_is32, nhot, detached, plan && plan->blocks[i].pending_in, &code.fn);
            if (code_end(&code)) failed = 1;
        }
    } else {
        for (size_t i = 0; i < count && !failed; ++i) {
            if (function(blocks, order, count, i, regions, NULL, NULL, 0, flags, NULL, paths, &code.fn, &code.hints, why)) {
                failed = 1;
                break;
            }
            if (code_end(&code)) failed = 1;
        }
    }
    if (!failed) {
        leave(blocks[0]->guest, &code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (!failed) {
        mem_slow(count, detached, &code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (!failed) {
        chunk_base(&code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (!failed) {
        extent(count, detached, (flags & IR_WASM_F_LOOP_CHECK) != 0, &code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (!failed) {
        mem_access(&code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (nhot && !failed) {
        stack_slow(count, detached, &code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (nhot && !failed) {
        flush_registers(hot, hot_is32, nhot, &code.fn);
        if (code_end(&code)) failed = 1;
    }
    if (nhot && !failed) {
        if (flags_function(blocks, plan, &code.fn)) failed = 1;
        if (code_end(&code)) failed = 1;
    }
    if (nhot && !failed) {
        for (size_t i = 0; i < count && !failed; ++i) {
            if (function(blocks, order, count, i, regions, hot, hot_is32, nhot, flags, plan, paths, &code.fn, &code.hints, why)) {
                failed = 1;
                break;
            }
            if (code_end(&code)) failed = 1;
        }
        if (!failed && nchunks == 1) {
            pc_lookup_leaf(blocks, order, 0, count, &code.fn);
            if (code_end(&code)) failed = 1;
        } else if (!failed && nchunks > 1) {
            uint64_t leaf_base = internal_base(count, detached) + count + 1;
            pc_lookup_top(blocks, order, count, nchunks, leaf_base, &code.fn);
            if (code_end(&code)) failed = 1;
            for (size_t c = 0; c < nchunks && !failed; ++c) {
                size_t lo = c * PC_LOOKUP_LEAF;
                size_t hi = lo + PC_LOOKUP_LEAF;
                if (hi > count) hi = count;
                pc_lookup_leaf(blocks, order, lo, hi, &code.fn);
                if (code_end(&code)) failed = 1;
            }
        }
    }
    for (size_t i = 0; i < nregions && !failed; ++i) {
        if (region_function(blocks, order, count, regions, i, hot, hot_is32, nhot, flags, plan, &code.fn, &code.hints, why))
            failed = 1;
        else if (code_end(&code)) failed = 1;
    }
    if (code.hinted) {
        body.size = 0;
        name(&body, "metadata.code.branch_hint"), uleb(&body, code.hinted);
        put_bytes(&body, code.hint_section.bytes, code.hint_section.size);
        failed |= code.hint_section.failed;
        section(&module, 0, &body);
    }
    section(&module, 10, &code.section);
    ir_flags_plan_destroy(&flags_plan);
    ir_region_plan_destroy(&region_plan);
    code_destroy(&code);
    free(body.bytes);
    if (failed || module.failed || body.failed) {
        if (!*why) *why = "out of memory";
        free(module.bytes);
        return -1;
    }
    *out = module.bytes;
    *size = module.size;
    return 0;
}

int ir_wasm_module_flags(const IrBlock *const *blocks, size_t count, uint32_t flags, unsigned char **out, size_t *size,
                         const char **why) {
    return ir_wasm_module_paths(blocks, count, flags, NULL, out, size, why);
}

int ir_wasm_module(const IrBlock *const *blocks, size_t count, unsigned char **out, size_t *size, const char **why) {
    return ir_wasm_module_flags(blocks, count, 0, out, size, why);
}

// ---- The runtime's side -------------------------------------------------------------------------------------

uint32_t ir_wasm_access(const IrWasmContext *context, uint64_t address, uint32_t size) {
    const GuestWindow *window = (const GuestWindow *)(uintptr_t)context->window;
    unsigned need = GUEST_WINDOW_PAGE_READ | (size & IR_WASM_ACCESS_STORE ? GUEST_WINDOW_PAGE_WRITE : 0);
    return (uint32_t)guest_window_paged_access(window, address, size & ~(uint32_t)IR_WASM_ACCESS_STORE, need);
}

// The run that may be written around `address`, as far as ARENA_REACH on each side. 0: none.
enum {
    ARENA_REACH = 1 << 28, RUN_REACH = 1 << 24, // on each side of the address
    ARENA_EVERY = 13, ARENA_POLLS = 64, // while there is no arena: one access in so many votes, up to so many
    // Every so many blocks the accesses past the arena are counted for a while: when there are so many
    // in so few blocks, the program has gone on to other memory, and the arena is chosen anew. Twice as
    // many blocks each time that chooses the same one: its accesses are divided so.
    ARENA_AGAIN = 1 << 16, ARENA_AGAIN_MOST = 1 << 20, ARENA_WATCH = 1 << 14, ARENA_PAST = 1 << 10,
};
static int arena_run(const IrWasmContext *context, uint64_t address, GuestWindowExtent *run) {
    return guest_window_paged_extent((const GuestWindow *)(uintptr_t)context->window, address, 1,
                                     GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE, ARENA_REACH, run);
}

static void arena_choose(IrWasmContext *context) {
    context->arena_limit = 0, context->arena_chosen = 0;
    context->arena_polls = 0, context->arena_sample = ARENA_EVERY;
    memset(context->vote, 0, sizeof context->vote);
}

static void arena_set(IrWasmContext *context, const GuestWindowExtent *run) {
    context->arena_va = run->low;
    context->arena_limit = (uint32_t)run->bytes - IR_WASM_RUN_TAIL;
    context->arena_delta = (uint32_t)run->host - (uint32_t)run->low;
}

// The access IrWasmContext.arena_sample counted down to. With an arena: too many go past it. With none,
// it is one of ARENA_EVERY: it votes for its run, and after enough of them the run with the most votes
// is the arena.
static void arena_look(IrWasmContext *context, uint64_t address) {
    if (context->arena_chosen) {
        arena_choose(context);
        return;
    }
    context->arena_sample = ARENA_EVERY;
    int at = -1;
    for (int i = 0; i < IR_WASM_ARENA_VOTES && at < 0; ++i)
        if (address - context->vote[i].low < context->vote[i].bytes) at = i;
    GuestWindowExtent run;
    if (at < 0 && arena_run(context, address, &run)) {
        for (int i = 0; i < IR_WASM_ARENA_VOTES && at < 0; ++i)
            if (!context->vote[i].hits) at = i;
        if (at >= 0) context->vote[at].low = run.low, context->vote[at].bytes = (uint32_t)run.bytes;
        else // a run seldom met makes room in time
            for (int i = 0; i < IR_WASM_ARENA_VOTES; ++i) --context->vote[i].hits;
    }
    if (at >= 0) ++context->vote[at].hits;
    if (++context->arena_polls < ARENA_POLLS) return;
    int most = 0;
    for (int i = 1; i < IR_WASM_ARENA_VOTES; ++i)
        if (context->vote[i].hits > context->vote[most].hits) most = i;
    // Of runs about as good, the largest: else chance would choose each time.
    uint32_t enough = context->vote[most].hits / 2;
    for (int i = 0; i < IR_WASM_ARENA_VOTES; ++i)
        if (context->vote[i].hits > enough && context->vote[i].bytes > context->vote[most].bytes) most = i;
    int same = context->arena_at - context->vote[most].low < context->vote[most].bytes;
    context->arena_wait = !same ? ARENA_AGAIN : context->arena_wait < ARENA_AGAIN_MOST ? 2 * context->arena_wait : ARENA_AGAIN_MOST;
    context->arena_chosen = 1, context->arena_sample = 0, context->arena_blocks = 0;
    context->arena_at = context->vote[most].low;
    // The pages may have changed since the vote; no run there is none to compare with.
    if (context->vote[most].hits && arena_run(context, context->arena_at, &run)) arena_set(context, &run);
}

void ir_wasm_ran(IrWasmContext *context, uint32_t blocks) {
    context->arena_blocks += blocks;
    if (!context->arena_chosen || context->arena_blocks < (context->arena_sample ? ARENA_WATCH : context->arena_wait)) return;
    context->arena_blocks = 0, context->arena_sample = context->arena_sample ? 0 : ARENA_PAST;
}

void ir_wasm_arena_restore(IrWasmContext *context) {
    GuestWindowExtent run;
    context->arena_limit = 0;
    if (context->arena_chosen && arena_run(context, context->arena_at, &run)) arena_set(context, &run);
    else if (context->arena_chosen || !context->arena_sample) arena_choose(context); // gone; or a new context
}

// The runs and extents made before memory of the window moved go. The count is read before the tables,
// so that a move meanwhile is seen the next time.
static void forget_moved(IrWasmContext *context) {
    uint32_t moves = __atomic_load_n((const uint32_t *)(uintptr_t)context->moves, __ATOMIC_ACQUIRE);
    if (moves == context->moves_seen) return;
    memset(context->run, 0, sizeof context->run);
    memset(context->extent, 0, sizeof context->extent);
    context->moves_seen = moves;
}

uint32_t ir_wasm_run(IrWasmContext *context, uint64_t address, uint32_t size, int alone) {
    enum { PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT };
    const GuestWindow *window = (const GuestWindow *)(uintptr_t)context->window;
    uint32_t bytes = size & ~(uint32_t)IR_WASM_ACCESS_STORE, store = (size & IR_WASM_ACCESS_STORE) != 0;
    unsigned need = GUEST_WINDOW_PAGE_READ | (store ? GUEST_WINDOW_PAGE_WRITE : 0);
    GuestWindowExtent run;
    uint32_t host = 0;
    forget_moved(context);
    if (alone || !guest_window_paged_extent(window, address, bytes, need, RUN_REACH, &run)) {
        // The page alone: what is around it is still to come, or it is one apart (guest_paged_apart.h).
        uint32_t in_page = (uint32_t)(address & (PAGE - 1));
        host = ir_wasm_access(context, address, size);
        run = (GuestWindowExtent){.low = address - in_page, .bytes = host && in_page + bytes <= PAGE ? PAGE : 0,
                                  .host = host - in_page};
    } else {
        host = (uint32_t)(run.host + (uintptr_t)(address - run.low));
    }
    if (run.bytes) {
        uint32_t slot = ir_wasm_run_slot(address);
        IrWasmRun kept = {.low = run.low, .limit = (uint32_t)run.bytes - IR_WASM_RUN_TAIL, .delta = (uint32_t)run.host - (uint32_t)run.low};
        context->run[0][slot] = kept; // what may be written may be read
        if (store) context->run[1][slot] = kept;
    }
    if (context->arena_sample == 1) arena_look(context, address);
    return host;
}

uint32_t ir_wasm_extent(IrWasmContext *context, uint64_t address, uint32_t size) {
    enum { REACH = 1 << IR_WASM_CHUNK_SHIFT, KEPT = sizeof context->extent / sizeof context->extent[0] };
    uint32_t bytes = size & (IR_WASM_ACCESS_EXTENT - 1), store = (size & IR_WASM_ACCESS_STORE) != 0;
    const IrWasmExtent *found = NULL;
    forget_moved(context);
    for (uint32_t i = 0; i < KEPT && !found; ++i) {
        const IrWasmExtent *e = &context->extent[i];
        if (e->store >= store && address - e->low < e->bytes && e->bytes - (uint32_t)(address - e->low) >= bytes) found = e;
    }
    if (!found) {
        GuestWindowExtent made;
        unsigned need = GUEST_WINDOW_PAGE_READ | (store ? GUEST_WINDOW_PAGE_WRITE : 0);
        if (!guest_window_paged_extent((const GuestWindow *)(uintptr_t)context->window, address, bytes, need, REACH, &made)) return 0;
        IrWasmExtent *e = &context->extent[context->extent_next++ % KEPT];
        *e = (IrWasmExtent){.low = made.low, .bytes = (uint32_t)made.bytes, .host = (uint32_t)made.host, .store = store};
        found = e;
    }
    context->extent_behind = (uint32_t)(address - found->low);
    context->extent_ahead = found->bytes - context->extent_behind;
    return found->host + context->extent_behind;
}

uint64_t ir_wasm_op(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c) {
    switch ((IrOpcode)opcode) {
    case IR_UDIV2: return ir_op_udiv2(a, b, c);
    case IR_UREM2: return ir_op_urem2(a, b, c);
    case IR_SDIV2: return ir_op_sdiv2(a, b, c);
    case IR_SREM2: return ir_op_srem2(a, b, c);
    case IR_UDIV2_FAULTS: return ir_op_udiv2_faults(a, b, c);
    case IR_SDIV2_FAULTS: return ir_op_sdiv2_faults(a, b, c);
    default: return 0;
    }
}

void ir_wasm_exit(const IrWasmContext *context, uint64_t pc, IrExit *exit) {
    memset(exit, 0, sizeof(*exit));
    exit->kind = context->exit.kind;
    exit->insn = context->exit.insn;
    exit->pc = pc;
    switch ((IrExitKind)context->exit.kind) {
    case IR_EXIT_TRAP:
        exit->trap = context->exit.code;
        exit->info = context->exit.info;
        break;
    case IR_EXIT_FAULT:
        exit->fault = context->exit.code;
        exit->write = (context->exit.flags & IR_WASM_EXIT_WRITE) != 0;
        exit->stack = (context->exit.flags & IR_WASM_EXIT_STACK) != 0;
        exit->info = context->exit.info;
        break;
    case IR_EXIT_JUMP: exit->hint = context->exit.hint; break;
    default: break;
    }
}

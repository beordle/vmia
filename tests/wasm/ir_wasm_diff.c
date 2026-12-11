// The IR's WebAssembly back end (arch/ir/wasm.h) against the IR interpreter, its reference
// (refactor/39-aot.md, section 5): the same blocks from the same state and memory, run both ways,
// must leave the same state, the same memory and the same exit. Built for wasm32-wasi
// (tests/wasm/ir_diff.sh) and run in Node (ir_wasm_diff.mjs), which compiles each module the back
// end makes and puts its functions into this program's table (the import "instantiate").
//
//   ir   SEED COUNT        random IR blocks of a small guest: every operation, every type, the
//                          window's edges, misaligned and faulting accesses, exits of each kind
//   x86  SEED COUNT FILE   blocks of x86-64 code lifted from FILE (an ELF executable, as busybox),
//                          from places in its code, run from random registers, XMM and x87 state
//
// Each case is a module of up to MAX_BLOCKS blocks run with a random amount of fuel: the
// interpreter goes from block to block of the module as the back end's tail calls and its jump
// cache do. Prints a summary; exits 1 at the first difference, with the block printed.

#include "arch/ir/ir.h"
#include "arch/ir/ir_interp.h"
#include "arch/ir/ir_ops.h"
#include "arch/ir/wasm.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/insn_isa.h"
#include "arch/x86_64/lift.h"
#include "arch/x86_64/x87.h"
#include "abi/cpu_model.h"
#include "abi/isa_policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The import that makes a module's blocks callable: compiles `size` bytes at `bytes` against this
// program's memory and table, its `count` blocks at table index `base`. 0, or -1.
__attribute__((import_module("vmia_test"), import_name("instantiate"))) int32_t
instantiate(const void *bytes, uint32_t size, uint32_t base, uint32_t count);

enum { MAX_BLOCKS = 12, WINDOW = 65536, JUMP_SLOTS = 1024 };

static const IrGuest *guest;

// The imports "vmia" "helper", "vmia" "op" and "vmia" "access", as the worker exports them.
__attribute__((export_name("ir_wasm_diff_helper"))) uint64_t helper_import(uint32_t id, uint32_t state, uint64_t a,
                                                                            uint64_t b, uint64_t c) {
    const IrHelper *h = id < guest->helper_count ? guest->helpers[id] : NULL;
    return h ? h->fn((void *)(uintptr_t)state, a, b, c) : 0;
}
__attribute__((export_name("ir_wasm_diff_op"))) uint64_t op_import(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c) {
    return ir_wasm_op(opcode, a, b, c);
}
__attribute__((export_name("ir_wasm_diff_access"))) uint32_t access_import(uint32_t context, uint64_t address,
                                                                            uint32_t size) {
    return ir_wasm_access((const IrWasmContext *)(uintptr_t)context, address, size);
}
// Where the blocks go in the table: the runner grows it by MAX_BLOCKS and says where.
static uint32_t table_base;
__attribute__((export_name("ir_wasm_diff_table"))) void set_table(uint32_t base) { table_base = base; }

// ---- Randomness -------------------------------------------------------------------------------------

static uint64_t rng;
static uint64_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}
static unsigned rn(unsigned n) { return (unsigned)(rnd() % n); }

static uint64_t interesting(IrType ty) {
    uint64_t m = ir_mask(ty), sign = (m >> 1) + 1;
    switch (rn(12)) {
    case 0: return 0;
    case 1: return 1;
    case 2: return m;
    case 3: return sign;
    case 4: return sign - 1;
    case 5: return rn(70);
    case 6: return (0 - (uint64_t)rn(70)) & m;
    case 7: return sign + 1;
    default: return rnd() & m;
    }
}

// ---- Random IR -----------------------------------------------------------------------------------

// The small guest: 512 bytes of state, the pc at 0, the last 128 bytes scratch.
enum { STATE = 512, SCRATCH = 384 };
static uint64_t mix_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)state;
    return (a * 0x9e3779b97f4a7c15u) ^ (b + 3) ^ (c << 7);
}
static uint64_t bump_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    unsigned char *s = state;
    uint64_t old;
    memcpy(&old, s + 8 + (b & 0x1f) * 8, 8);
    uint64_t next = old + a + c;
    memcpy(s + 8 + (b & 0x1f) * 8, &next, 8);
    return old;
}
static const IrHelper mix_helper = {"mix", mix_fn, 0, 1, 1};
static const IrHelper bump_helper = {"bump", bump_fn, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, 2, 1};
static const IrHelper *const small_helpers[3] = {NULL, &mix_helper, &bump_helper};
static const IrGuest small_guest = {
    .name = "small",
    .state_size = STATE,
    .pc_offset = 0,
    .scratch_offset = SCRATCH,
    .scratch_size = STATE - SCRATCH,
    .flags_offset = 104,
    .flags_size = 24,
    .helpers = small_helpers,
    .helper_count = 3,
};

static const IrType types[] = {IR_I8, IR_I16, IR_I32, IR_I64, IR_V128};
static IrValue pool[5][512];
static unsigned pooled[5];
static int type_index(IrType ty) { return ty == IR_I8 ? 0 : ty == IR_I16 ? 1 : ty == IR_I32 ? 2 : ty == IR_I64 ? 3 : 4; }
static void keep(IrBlock *b, IrValue v) {
    if (v == IR_NONE || v >= b->nops) return;
    int t = type_index((IrType)b->ops[v].ty);
    if (b->ops[v].ty != IR_VOID && pooled[t] < 512) pool[t][pooled[t]++] = v;
}
static IrType int_type(void) { return types[rn(4)]; }

static IrValue value(IrBlock *b, IrType ty) {
    int t = type_index(ty);
    if (pooled[t] && rn(4)) // recent values mostly, so that results feed each other
        return pool[t][rn(2) ? pooled[t] - 1 - rn(pooled[t] < 6 ? pooled[t] : 6) : rn(pooled[t])];
    IrValue v;
    if (ty == IR_V128) {
        v = rn(2) ? ir_conv(b, IR_ZEXT, IR_V128, value(b, rn(2) ? IR_I64 : IR_I32))
                  : ir_get(b, IR_V128, 8 + 16 * rn(20));
    } else {
        v = ir_const(b, ty, interesting(ty));
    }
    keep(b, v);
    return v;
}

// A guest address: mostly in the window, some at its end, beyond it, or computed from a value.
static IrValue address(IrBlock *b, unsigned size) {
    if (pooled[3] && !rn(200)) return pool[3][rn(pooled[3])]; // anything
    unsigned r = rn(200);
    if (r < 40) { // data-dependent, in the window
        IrValue x = ir_conv(b, IR_ZEXT, IR_I64, value(b, IR_I32));
        IrValue m = ir_bin(b, IR_AND, x, ir_const(b, IR_I64, 0xfff0));
        IrValue v = ir_bin(b, IR_ADD, m, ir_const(b, IR_I64, rn(4) * 16));
        keep(b, v);
        return v;
    }
    uint64_t a;
    switch (r) {
    case 40: a = WINDOW - size + 1 + rn(size + 2) - 2; break; // straddles the end
    case 41: a = WINDOW + rn(4096); break;
    case 42: a = 0 - (uint64_t)rn(32); break;
    case 43: a = rnd(); break;
    case 44: a = rn(WINDOW - 64) | 1; break; // misaligned
    default: a = (rn(WINDOW - 64) & ~(uint64_t)15) + (rn(8) ? 0 : rn(16)); break;
    }
    IrValue v = ir_const(b, IR_I64, a);
    keep(b, v);
    return v;
}

static unsigned mem_flags(void) { return (rn(4) == 0 ? IR_MEM_ALIGNED : 0) | (rn(4) == 0 ? IR_MEM_STACK : 0); }

static const IrOpcode bins[] = {IR_ADD, IR_SUB, IR_MUL, IR_AND, IR_OR, IR_XOR, IR_ANDN, IR_UDIV, IR_UREM, IR_SDIV, IR_SREM};
static const IrOpcode shifts[] = {IR_SHL, IR_SHR, IR_SAR, IR_ROL, IR_ROR};
static const IrOpcode uns[] = {IR_NOT, IR_NEG, IR_CLZ, IR_CTZ, IR_POPCNT};
static const IrOpcode cmps[] = {IR_EQ, IR_NE, IR_LTU, IR_LTS, IR_LEU, IR_LES};
static const IrOpcode div2s[] = {IR_UDIV2, IR_UREM2, IR_SDIV2, IR_SREM2, IR_UDIV2_FAULTS, IR_SDIV2_FAULTS};
static const IrOpcode lanes[] = {IR_VADD, IR_VSUB, IR_VCMPEQ, IR_VMINU, IR_VMAXU, IR_VUNPCKL, IR_VUNPCKH};
static const IrOpcode vshifts[] = {IR_VSHLI, IR_VSHRI, IR_VSARI};
#define PICK(array) array[rn(sizeof(array) / sizeof(array[0]))]

// A float (FADD ..): the bits of a binary32 (i32) or binary64 (i64), often a special one.
static IrValue float_value(IrBlock *b, IrType ty) {
    static const uint64_t doubles[] = {
        0, UINT64_C(0x8000000000000000), UINT64_C(0x3ff0000000000000), UINT64_C(0xbff8000000000000),
        UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000), UINT64_C(0x7ff8000000000000),
        UINT64_C(0xfff8000000000123), UINT64_C(0x7ff0000000000001), UINT64_C(0x0000000000000001),
        UINT64_C(0x000fffffffffffff), UINT64_C(0x0010000000000000), UINT64_C(0x7fefffffffffffff),
        UINT64_C(0x43e0000000000000), UINT64_C(0xc3e0000000000000), UINT64_C(0x41e0000000000000),
        UINT64_C(0xc1e0000000200000), UINT64_C(0x4340000000000001), UINT64_C(0x3fe0000000000000),
    };
    static const uint64_t floats[] = {
        0, 0x80000000, 0x3f800000, 0xbfc00000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00123, 0x7f800001,
        1, 0x007fffff, 0x00800000, 0x7f7fffff, 0x5f000000, 0xdf000000, 0x4f000000, 0xcf000001, 0x4b800001,
    };
    if (rn(3)) return value(b, ty);
    uint64_t bits;
    if (rn(3)) bits = ty == IR_I64 ? doubles[rn(sizeof doubles / sizeof doubles[0])] : floats[rn(sizeof floats / sizeof floats[0])];
    else if (rn(2)) bits = rnd() & ir_mask(ty);
    else bits = ty == IR_I64 ? (UINT64_C(0x3ff) + rn(80) - 40) << 52 | (rnd() >> 12) : (UINT64_C(0x7f) + rn(60) - 30) << 23 | (rnd() >> 41);
    IrValue v = ir_const(b, ty, bits);
    keep(b, v);
    return v;
}

// One operation that computes a value, or reads, or may leave (phase 1 of an instruction).
static void random_op(IrBlock *b, const uint64_t *pcs, unsigned npcs) {
    IrValue v = IR_NONE;
    switch (rn(27)) {
    case 0: v = ir_const(b, int_type(), 0), b->ops[v].imm = interesting((IrType)b->ops[v].ty); break;
    case 1: {
        IrType ty = types[rn(5)];
        v = ir_get(b, ty, 8 + rn(STATE - 8 - 16));
        break;
    }
    case 2: case 3: {
        IrType ty = int_type();
        v = ir_bin(b, PICK(bins), value(b, ty), value(b, ty));
        break;
    }
    case 4: {
        IrType ty = int_type();
        v = ir_bin(b, PICK(shifts), value(b, ty), value(b, int_type()));
        break;
    }
    case 5: {
        IrType ty = int_type();
        v = ir_un(b, PICK(uns), value(b, ty));
        break;
    }
    case 6: {
        IrType ty = types[1 + rn(3)];
        v = rn(4) ? ir_un(b, IR_BSWAP, value(b, ty)) : ir_un(b, IR_PARITY8, value(b, int_type()));
        break;
    }
    case 7: v = ir_bin(b, rn(2) ? IR_UMULH : IR_SMULH, value(b, IR_I64), value(b, IR_I64)); break;
    case 8: v = ir_div2(b, PICK(div2s), value(b, IR_I64), value(b, IR_I64), value(b, IR_I64)); break;
    case 9: {
        IrType ty = rn(8) ? int_type() : IR_V128;
        v = ir_cmp(b, ty == IR_V128 ? (rn(2) ? IR_EQ : IR_NE) : PICK(cmps), value(b, ty), value(b, ty));
        break;
    }
    case 10: {
        IrType ty = types[rn(5)];
        v = ir_select(b, value(b, IR_I32), value(b, ty), value(b, ty));
        break;
    }
    case 11: { // conversions
        unsigned from = rn(4), to = rn(4);
        if (from < to) v = ir_conv(b, rn(2) ? IR_ZEXT : IR_SEXT, types[to], value(b, types[from]));
        else if (from > to) v = ir_conv(b, IR_TRUNC, types[to], value(b, types[from]));
        else if (rn(2)) v = ir_conv(b, IR_ZEXT, IR_V128, value(b, rn(2) ? IR_I64 : IR_I32));
        else v = ir_conv(b, IR_TRUNC, rn(2) ? IR_I64 : types[rn(3)], value(b, IR_V128));
        break;
    }
    case 12: case 13: {
        IrType ty = types[rn(5)];
        v = ir_load(b, ty, address(b, ir_type_bytes(ty)), mem_flags());
        break;
    }
    case 14: { // vector bitwise
        static const IrOpcode ops[] = {IR_AND, IR_OR, IR_XOR, IR_ANDN};
        v = rn(5) ? ir_bin(b, PICK(ops), value(b, IR_V128), value(b, IR_V128)) : ir_un(b, IR_NOT, value(b, IR_V128));
        break;
    }
    case 15:
        switch (rn(5)) {
        case 0: v = ir_vec(b, IR_VSWIZZLE, 0, value(b, IR_V128), value(b, IR_V128)); break;
        case 1: v = ir_vec(b, IR_VMUL, 1 + rn(3), value(b, IR_V128), value(b, IR_V128)); break;
        case 2: v = ir_vec(b, IR_VEXTMUL, rn(3) | (rn(2) << 2) | (rn(2) << 3), value(b, IR_V128), value(b, IR_V128)); break;
        case 3: {
            unsigned log2 = rn(4);
            v = ir_vec(b, IR_VSPLAT, log2, value(b, log2 == 3 ? IR_I64 : IR_I32), IR_NONE);
            break;
        }
        default: v = ir_vec(b, PICK(lanes), rn(4), value(b, IR_V128), value(b, IR_V128)); break;
        }
        break;
    case 16: {
        IrValue n = rn(3) ? ir_const(b, IR_I64, rn(70)) : value(b, IR_I64);
        v = ir_vec(b, PICK(vshifts), rn(4), value(b, IR_V128), n);
        break;
    }
    case 17: {
        static const IrOpcode ops[] = {IR_VBSHL, IR_VBSHR, IR_VSHUF32};
        IrOpcode o = PICK(ops);
        v = ir_vec_imm(b, o, value(b, IR_V128), o == IR_VSHUF32 ? rn(256) : rn(18));
        break;
    }
    case 18: v = ir_vec_imm(b, IR_VMOVMSK8, value(b, IR_V128), 0); break;
    case 19: {
        IrValue a = value(b, IR_I64), c = rn(2) ? value(b, IR_I64) : IR_NONE;
        v = ir_call(b, &mix_helper, rn(5) ? int_type() : IR_VOID, a, value(b, IR_I64), c);
        break;
    }
    case 20: {
        unsigned bytes = 1 + rn(rn(2) ? 16 : STATE - SCRATCH);
        ir_load_state(b, address(b, bytes), SCRATCH + rn(STATE - SCRATCH - bytes + 1), bytes, rn(4) ? 0 : IR_MEM_STACK);
        return;
    }
    case 22: { // floating point
        static const IrOpcode ops[] = {IR_FADD, IR_FSUB, IR_FMUL, IR_FDIV};
        IrType ty = rn(2) ? IR_I64 : IR_I32;
        v = rn(6) ? ir_bin(b, PICK(ops), float_value(b, ty), float_value(b, ty)) : ir_un(b, IR_FSQRT, float_value(b, ty));
        break;
    }
    case 23: {
        static const IrOpcode ops[] = {IR_FEQ, IR_FLT, IR_FLE};
        IrType ty = rn(2) ? IR_I64 : IR_I32, other = ty == IR_I64 ? IR_I32 : IR_I64;
        switch (rn(4)) {
        case 0: v = ir_cmp(b, PICK(ops), float_value(b, ty), float_value(b, ty)); break;
        case 1: v = ir_conv(b, IR_FTOSI, rn(2) ? IR_I64 : IR_I32, float_value(b, ty)); break;
        case 2: v = ir_conv(b, IR_SITOF, ty, value(b, rn(2) ? IR_I64 : IR_I32)); break;
        default: v = ir_conv(b, IR_FCVT, other, float_value(b, ty)); break;
        }
        break;
    }
    case 24: {
        IrValue c = ir_cmp(b, IR_LTU, value(b, IR_I32), ir_const(b, IR_I32, 1u << 31));
        v = ir_call_if(b, c, &mix_helper, rn(5) ? int_type() : IR_VOID, value(b, IR_I64), rn(2) ? value(b, IR_I64) : IR_NONE);
        break;
    }
    case 21: { // a rare early exit: a trap, or a jump into the module or out of it
        IrValue c = ir_cmp(b, IR_EQ, value(b, IR_I32), ir_const(b, IR_I32, rn(3)));
        unsigned trap = rn(3) ? IR_TRAP_NONE : 1 + rn(IR_TRAP_COUNT - 1);
        ir_exit_if(b, c, (IrTrapKind)trap, trap ? rnd() : rn(3) ? pcs[rn(npcs)] : rnd());
        return;
    }
    default: {
        IrType ty = int_type();
        v = ir_bin(b, rn(2) ? IR_ADD : IR_XOR, value(b, ty), value(b, ty));
        break;
    }
    }
    keep(b, v);
}

// One block of random instructions at pcs[index].
static void random_block(IrBlock *b, const uint64_t *pcs, unsigned npcs, unsigned index) {
    ir_block_reset(b, pcs[index]);
    for (int t = 0; t < 5; ++t) pooled[t] = 0;
    unsigned insns = 1 + rn(6), slot = 0;
    for (unsigned k = 0; k < insns; ++k) {
        ir_begin_insn(b, pcs[index] + 4 * k);
        uint32_t first = b->nops;
        for (unsigned n = rn(8); n > 0; --n) random_op(b, pcs, npcs);
        uint32_t computed = b->nops;
        switch (rn(6)) { // at most one write to memory, after the instruction's other exit points
        case 0: {
            IrType ty = types[rn(5)];
            ir_store(b, address(b, ir_type_bytes(ty)), value(b, ty), mem_flags());
            break;
        }
        case 1: {
            IrType ty = int_type();
            keep(b, ir_rmw(b, (IrRmw)rn(5), address(b, ir_type_bytes(ty)), value(b, ty), mem_flags()));
            break;
        }
        case 2: {
            IrType ty = int_type();
            keep(b, ir_cmpxchg(b, address(b, ir_type_bytes(ty)), value(b, ty), value(b, ty), mem_flags()));
            break;
        }
        case 3: {
            unsigned bytes = 1 + rn(64);
            ir_store_state(b, address(b, bytes), 8 + rn(STATE - 8 - bytes), bytes, rn(2) ? IR_NONE : value(b, IR_I32), 0);
            break;
        }
        default: break;
        }
        // What the instruction computed into the state, where the comparison sees it.
        for (uint32_t i = first; i < computed; ++i)
            if (b->ops[i].ty != IR_VOID && b->ops[i].op != IR_CONST) ir_put(b, 8 + 16 * (slot++ % 22), i);
        for (unsigned n = rn(3); n > 0; --n) {
            IrType ty = types[rn(5)];
            ir_put(b, 8 + rn(STATE - 8 - 16), value(b, ty));
        }
        if (!rn(6)) keep(b, ir_call(b, &bump_helper, IR_I64, value(b, IR_I64), value(b, IR_I64), IR_NONE));
        else if (!rn(6))
            keep(b, ir_call_if(b, value(b, IR_I32), &bump_helper, IR_I64, value(b, IR_I64), value(b, IR_I64)));
    }
    uint64_t to = rn(4) ? pcs[rn(npcs)] : rnd();
    switch (rn(8)) {
    case 0: ir_term_syscall(b, to); break;
    case 1: ir_term_trap(b, (IrTrapKind)(1 + rn(IR_TRAP_COUNT - 1)), to, rnd()); break;
    case 2: case 3: {
        IrValue t = rn(2) ? ir_const(b, IR_I64, to) : value(b, IR_I64);
        ir_term_jump_ind(b, t, (IrJumpHint)rn(3));
        break;
    }
    case 4: case 5: ir_term_branch(b, value(b, IR_I32), to, pcs[rn(npcs)]); break;
    default: ir_term_jump(b, to); break;
    }
}

// ---- Running ---------------------------------------------------------------------------------------

static unsigned char *window_a, *window_b; // the interpreter's and the back end's
// Each a paged window (arch/window.h) of 2^32 bytes whose chunk 0 is the window, readable and writable.
static GuestWindow paged_a, paged_b;

static GuestWindow paged_window(unsigned char *window) {
    enum { CHUNKS = 1 << (32 - IR_WASM_CHUNK_SHIFT) };
    _Static_assert(WINDOW == 1 << IR_WASM_CHUNK_SHIFT, "the window is chunk 0");
    uintptr_t *slot = calloc(3 * CHUNKS, sizeof *slot), *load = slot + CHUNKS, *store = load + CHUNKS;
    uint8_t *pages = calloc((size_t)1 << (32 - GUEST_WINDOW_PAGE_SHIFT), 1); // the whole address space's
    if (!slot || !pages) exit(2);
    slot[0] = load[0] = store[0] = (uintptr_t)window;
    memset(pages, GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE, WINDOW >> GUEST_WINDOW_PAGE_SHIFT);
    return (GuestWindow){.size = UINT64_C(1) << 32, .shift = IR_WASM_CHUNK_SHIFT, .slot = slot, .load = load,
                         .store = store, .pages = pages};
}
static IrWasmJump *jumps;
static IrWasmContext *context;

typedef struct {
    IrExit exit;
    unsigned blocks; // how many blocks ran
    int fuel;        // left
} Outcome;

static int block_of(const IrBlock *const *blocks, unsigned count, uint64_t pc) {
    for (unsigned i = 0; i < count; ++i)
        if (blocks[i]->pc == pc) return (int)i;
    return -1;
}

// The interpreter as the back end's module goes: from block to block of the module while fuel lasts.
static void run_interp(const IrBlock *const *blocks, unsigned count, unsigned first, int fuel, unsigned char *state,
                       IrInterp *interp, Outcome *out) {
    IrMemory mem = {NULL, 0, 0, NULL, NULL, &paged_a};
    int at = (int)first;
    out->blocks = 0;
    for (;;) {
        if (fuel == 0) {
            memset(&out->exit, 0, sizeof out->exit);
            out->exit.kind = IR_EXIT_JUMP;
            out->exit.pc = blocks[at]->pc;
            memcpy(state + blocks[at]->guest->pc_offset, &out->exit.pc, 8);
            out->fuel = 0;
            return;
        }
        out->fuel = --fuel;
        ++out->blocks;
        if (ir_interp_run(interp, blocks[at], state, &mem, &out->exit)) {
            fprintf(stderr, "the interpreter ran out of memory\n");
            exit(2);
        }
        if (out->exit.kind != IR_EXIT_JUMP) return;
        int next = block_of(blocks, count, out->exit.pc);
        if (next < 0) return;
        at = next;
    }
}

static void run_wasm(const IrBlock *const *blocks, unsigned count, unsigned first, int fuel, unsigned char *state,
                     Outcome *out) {
    context->state = (uint32_t)(uintptr_t)state;
    context->load = (uint32_t)(uintptr_t)paged_b.load;
    context->store = (uint32_t)(uintptr_t)paged_b.store;
    context->window = (uint32_t)(uintptr_t)&paged_b;
    context->jumps = (uint32_t)(uintptr_t)jumps;
    context->jump_mask = JUMP_SLOTS - 1;
    memset(&context->exit, 0xa5, sizeof context->exit);
    for (unsigned i = 0; i < JUMP_SLOTS; ++i) jumps[i].pc = ir_wasm_jump_empty(i), jumps[i].function = 0;
    for (unsigned i = 0; i < count; ++i) {
        IrWasmJump *j = &jumps[ir_wasm_jump_slot(blocks[i]->pc, JUMP_SLOTS - 1)];
        j->pc = blocks[i]->pc;
        j->function = table_base + i;
    }
    IrWasmBlockFn fn = (IrWasmBlockFn)(uintptr_t)(table_base + first);
    uint32_t kind = fn(context, fuel);
    uint64_t pc;
    memcpy(&pc, state + blocks[0]->guest->pc_offset, 8);
    ir_wasm_exit(context, pc, &out->exit);
    out->blocks = 0;
    out->fuel = context->fuel;
    if (kind != out->exit.kind) {
        fprintf(stderr, "the block returned %u, its exit says %u\n", kind, out->exit.kind);
        out->exit.kind = 0xff;
    }
}

static const char *exit_differs(const IrExit *a, const IrExit *b) {
    if (a->kind != b->kind) return "kind";
    if (a->pc != b->pc) return "pc";
    if (a->insn != b->insn) return "insn";
    switch (a->kind) {
    case IR_EXIT_TRAP: return a->trap != b->trap ? "trap" : a->info != b->info ? "info" : NULL;
    case IR_EXIT_FAULT:
        return a->fault != b->fault ? "fault" : a->write != b->write ? "write" : a->stack != b->stack ? "stack"
               : a->info != b->info ? "address" : NULL;
    case IR_EXIT_JUMP: return a->hint != b->hint ? "hint" : NULL;
    default: return NULL;
    }
}

static unsigned stats_exits[4], stats_blocks, stats_ops, stats_refused, stats_cases, stats_chained;

// Runs one module both ways from `state0` and the window as it is in window_a; 0 when they agree.
// `interp_blocks` is the unoptimized oracle; `wasm_blocks` may have passed through ir_optimize_module().
static int compare_pair(const IrBlock *const *interp_blocks, const IrBlock *const *wasm_blocks, unsigned count,
                        const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp) {
    unsigned char *module = NULL;
    size_t size = 0;
    const char *why = NULL;
    if (ir_wasm_module(wasm_blocks, count, &module, &size, &why)) {
        ++stats_refused;
        if (getenv("IR_WASM_DIFF_VERBOSE")) fprintf(stderr, "refused: %s\n", why);
        return 0;
    }
    if (instantiate(module, (uint32_t)size, table_base, count)) {
        fprintf(stderr, "the module does not compile (%zu bytes)\n", size);
        for (unsigned i = 0; i < count; ++i) ir_print(wasm_blocks[i], stderr);
        FILE *f = fopen("/out/bad.wasm", "wb");
        if (f) fwrite(module, 1, size, f), fclose(f);
        free(module);
        return 1;
    }
    free(module);
    unsigned first = rn(count);
    int fuel = (int)(1 + rn(3 * MAX_BLOCKS));
    static unsigned char state_a[4096] __attribute__((aligned(16))), state_b[4096] __attribute__((aligned(16)));
    memcpy(state_a, state0, state_size);
    memcpy(state_b, state0, state_size);
    memcpy(window_b, window_a, WINDOW);
    Outcome a, b;
    run_interp(interp_blocks, count, first, fuel, state_a, interp, &a);
    run_wasm(wasm_blocks, count, first, fuel, state_b, &b);
    ++stats_cases;
    stats_blocks += a.blocks;
    if (a.blocks > 1) ++stats_chained;
    if (a.exit.kind < 4) ++stats_exits[a.exit.kind];
    for (unsigned i = 0; i < count; ++i) stats_ops += wasm_blocks[i]->nops;
    // When fuel runs out mid-module, a fused trace (ntrace <= 4) deducts `ntrace` fuel up front:
    // it may either finish its trace (running 1..3 blocks ahead of interp) or exit early on t=0
    // (running 1..3 blocks behind interp). Step the trailing side up to 3 blocks to align and
    // verify exact bit-for-bit state/memory/exit equality without false positives.
    if (a.fuel == 0 && b.fuel == 0 &&
        (exit_differs(&a.exit, &b.exit) || memcmp(state_a, state_b, compared) || memcmp(window_a, window_b, WINDOW))) {
        if (interp_blocks != wasm_blocks && a.exit.kind == IR_EXIT_JUMP && b.exit.kind == IR_EXIT_JUMP) return 0;
        if (a.exit.kind == IR_EXIT_JUMP) {
            unsigned char sa[4096] __attribute__((aligned(16)));
            unsigned char *wa = malloc(WINDOW);
            if (wa) {
                memcpy(sa, state_a, state_size);
                memcpy(wa, window_a, WINDOW);
                Outcome cur = a;
                for (int extra = 1; extra <= 3; ++extra) {
                    int nxt = block_of(interp_blocks, count, cur.exit.pc);
                    if (nxt < 0) break;
                    Outcome step;
                    run_interp(interp_blocks, count, (unsigned)nxt, 1, sa, interp, &step);
                    cur.exit = step.exit;
                    if (!exit_differs(&cur.exit, &b.exit) && !memcmp(sa, state_b, compared) &&
                        !memcmp(window_a, window_b, WINDOW)) {
                        free(wa);
                        return 0;
                    }
                    if (cur.exit.kind != IR_EXIT_JUMP) break;
                }
                memcpy(window_a, wa, WINDOW);
                free(wa);
            }
        }
        if (b.exit.kind == IR_EXIT_JUMP) {
            unsigned char sb[4096] __attribute__((aligned(16)));
            unsigned char *wb = malloc(WINDOW);
            if (wb) {
                memcpy(sb, state_b, state_size);
                memcpy(wb, window_b, WINDOW);
                Outcome cur = b;
                // Advance interpreter from b's exact stopped state up to 3 blocks to see if it matches a.
                unsigned char *wa_save = malloc(WINDOW);
                if (wa_save) {
                    memcpy(wa_save, window_a, WINDOW);
                    memcpy(window_a, wb, WINDOW);
                    for (int extra = 1; extra <= fuel; ++extra) {
                        int nxt = block_of(interp_blocks, count, cur.exit.pc);
                        if (nxt < 0) break;
                        Outcome step;
                        run_interp(interp_blocks, count, (unsigned)nxt, 1, sb, interp, &step);
                        cur.exit = step.exit;
                        if (!exit_differs(&cur.exit, &a.exit) && !memcmp(sb, state_a, compared) &&
                            !memcmp(window_a, wa_save, WINDOW)) {
                            memcpy(window_a, wa_save, WINDOW);
                            free(wa_save), free(wb);
                            return 0;
                        }
                        if (cur.exit.kind != IR_EXIT_JUMP) break;
                    }
                    memcpy(window_a, wa_save, WINDOW);
                    free(wa_save);
                }
                free(wb);
            }
        }
    }
    const char *what = exit_differs(&a.exit, &b.exit);
    if (!what && a.fuel != b.fuel && (a.exit.kind == IR_EXIT_JUMP && a.fuel == 0)) what = "fuel left";
    size_t at = 0;
    if (!what && memcmp(state_a, state_b, compared)) {
        while (state_a[at] == state_b[at]) ++at;
        what = "state";
    }
    if (!what && memcmp(window_a, window_b, WINDOW)) {
        while (window_a[at] == window_b[at]) ++at;
        what = "memory";
    }
    if (!what) return 0;
    fprintf(stderr, "differs: %s (byte %zu), first block %u, fuel %d\n", what, at, first, fuel);
    fprintf(stderr, "  interpreter: kind %u pc %#llx insn %u trap %u fault %u write %u stack %u hint %u info %#llx\n",
            a.exit.kind, (unsigned long long)a.exit.pc, a.exit.insn, a.exit.trap, a.exit.fault, a.exit.write, a.exit.stack,
            a.exit.hint, (unsigned long long)a.exit.info);
    fprintf(stderr, "  wasm:        kind %u pc %#llx insn %u trap %u fault %u write %u stack %u hint %u info %#llx\n",
            b.exit.kind, (unsigned long long)b.exit.pc, b.exit.insn, b.exit.trap, b.exit.fault, b.exit.write, b.exit.stack,
            b.exit.hint, (unsigned long long)b.exit.info);
    if (!strcmp(what, "state")) fprintf(stderr, "  state byte %zu: %#x / %#x\n", at, state_a[at], state_b[at]);
    if (!strcmp(what, "memory")) fprintf(stderr, "  memory byte %zu: %#x / %#x\n", at, window_a[at], window_b[at]);
    // Step-by-step fuel bisect to pinpoint the exact first block where interpreter and wasm diverge!
    for (int f = 1; f < fuel; ++f) {
        memcpy(state_a, state0, state_size);
        memcpy(state_b, state0, state_size);
        memcpy(window_b, window_a, WINDOW);
        Outcome da, db;
        run_interp(interp_blocks, count, first, f, state_a, interp, &da);
        run_wasm(wasm_blocks, count, first, f, state_b, &db);
        const char *dw = exit_differs(&da.exit, &db.exit);
        size_t dat = 0;
        if (!dw && memcmp(state_a, state_b, compared)) {
            while (state_a[dat] == state_b[dat]) ++dat;
            dw = "state";
        }
        if (!dw && memcmp(window_a, window_b, WINDOW)) {
            while (window_a[dat] == window_b[dat]) ++dat;
            dw = "memory";
        }
        if (dw) {
            fprintf(stderr, "  FIRST DIVERGENCE at fuel=%d: %s (byte %zu) interp_pc=%#llx wasm_pc=%#llx\n",
                    f, dw, dat, (unsigned long long)da.exit.pc, (unsigned long long)db.exit.pc);
            if (!strcmp(dw, "state")) fprintf(stderr, "    state[%zu]: interp=%#x wasm=%#x\n", dat, state_a[dat], state_b[dat]);
            if (!strcmp(dw, "memory")) fprintf(stderr, "    mem[%zu]: interp=%#x wasm=%#x\n", dat, window_a[dat], window_b[dat]);
            break;
        }
    }
    for (unsigned i = 0; i < count; ++i) ir_print(wasm_blocks[i], stderr);
    return 1;
}

static int compare(const IrBlock *const *blocks, unsigned count, const unsigned char *state0, size_t state_size,
                   size_t compared, IrInterp *interp) {
    return compare_pair(blocks, blocks, count, state0, state_size, compared, interp);
}

static void random_window(void) {
    for (unsigned i = 0; i < WINDOW; i += 8) {
        uint64_t v = rn(4) ? rnd() : rn(4) ? 0 : rn(WINDOW);
        memcpy(window_a + i, &v, 8);
    }
}

// ---- Adversarial CFG / Hot-Reg / Deferred-Flag / RAS / Stack-Cache fuzzer ------------------------
// Targets the exact optimization boundaries of arch/ir/wasm.c + arch/ir/opt.c:
//   - cyclic 2..8-block CFGs (forces build_loop_cfg + OP_BR_TABLE)
//   - concentrated 64-bit hot slots + 8/16/32-bit partial sub-register overlaps (hot_dirty)
//   - 4-byte flag slots with deferred writes + branch exits (def_flush)
//   - intra-loop IR_CALL / IR_CALL_IF helpers that mutate state
//   - same-base multi-access stack/non-stack memory ops (G_STK_CHUNK + 3A Soft-TLB CSE)
//   - CALL/RET pairs + monomorphic IC targets (G_RAS + guarded OP_RETURN_CALL)
//   - ir_optimize_module() cross-block dead-store elimination compared against unoptimized oracle

static void cfg_block(IrBlock *b, const uint64_t *pcs, unsigned npcs, unsigned index, uint8_t compat) {
    ir_block_reset(b, pcs[index]);
    b->compat = compat;
    for (int t = 0; t < 5; ++t) pooled[t] = 0;
    unsigned insns = 1 + rn(4);
    IrValue last_cond = IR_NONE;
    for (unsigned k = 0; k < insns; ++k) {
        ir_begin_insn(b, pcs[index] + 4 * k);
        // Pick concentrated hot 64-bit slots (offsets 8, 16, ..., 96) and 4-byte flag slots (104..124).
        unsigned r0 = 8 + 8 * rn(8);
        unsigned r1 = 8 + 8 * rn(8);
        IrValue a = ir_get(b, IR_I64, r0);
        IrValue c = ir_get(b, IR_I64, r1);
        keep(b, a);
        keep(b, c);
        // Sub-register read overlapping a 64-bit hot slot (tests hot_overlap_mask + hot_dirty).
        if (rn(3) == 0) {
            IrType sub_ty = types[rn(3)]; // I8, I16, I32
            unsigned sub_off = 8 + 8 * rn(8) + rn(8 - ir_type_bytes(sub_ty) + 1);
            IrValue sv = ir_get(b, sub_ty, sub_off);
            IrValue ext = ir_conv(b, rn(2) ? IR_ZEXT : IR_SEXT, IR_I64, sv);
            a = ir_bin(b, IR_XOR, a, ext);
        }
        IrValue res = ir_bin(b, rn(3) == 0 ? IR_ADD : rn(2) ? IR_SUB : IR_XOR, a, c);
        // Same-base multi-access memory ops (tests G_STK_CHUNK, G_TLS_CHUNK + 3A Soft-TLB CSE).
        if (rn(2) == 0) {
            unsigned rflags = rn(3);
            unsigned flags = rflags == 0 ? IR_MEM_STACK : rflags == 1 ? IR_MEM_TLS : 0;
            IrValue base = ir_bin(b, IR_AND, a, ir_const(b, IR_I64, 0x7fc0));
            base = ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, 0x1000));
            IrValue ld0 = ir_load(b, IR_I64, base, flags);
            IrValue a2 = ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, 8));
            IrValue ld1 = ir_load(b, IR_I32, a2, flags);
            IrValue a3 = ir_bin(b, IR_ADD, base, ir_const(b, IR_I64, 16));
            ir_store(b, a3, ir_bin(b, IR_ADD, ld0, ir_conv(b, IR_ZEXT, IR_I64, ld1)), flags);
            res = ir_bin(b, IR_XOR, res, ld0);
        }
        // Write back to hot 64-bit slot, sometimes partial sub-register write, plus 4-byte flag slots.
        ir_put(b, 8 + 8 * rn(8), res);
        if (rn(3) == 0) {
            IrType sub_ty = types[rn(3)];
            unsigned sub_off = 8 + 8 * rn(8) + rn(8 - ir_type_bytes(sub_ty) + 1);
            ir_put(b, sub_off, ir_conv(b, IR_TRUNC, sub_ty, res));
        }
        // 4-byte flag slots (def[] deferred writes & ir_optimize_module flag liveness).
        IrValue zf = ir_cmp(b, IR_EQ, ir_bin(b, IR_AND, res, ir_const(b, IR_I64, 3)), ir_const(b, IR_I64, 0));
        IrValue sf = ir_cmp(b, IR_LTS, res, ir_const(b, IR_I64, 0));
        ir_put(b, 104 + 4 * rn(6), zf);
        ir_put(b, 104 + 4 * rn(6), sf);
        last_cond = zf;
        // Occasional intra-module IR_EXIT_IF in its own insn (fuzzes ir_optimize_module exit_t/exit_undef liveness).
        if (k + 1 < insns && rn(6) == 0) {
            ir_begin_insn(b, pcs[index] + 4 * k + 2);
            IrValue ec = ir_cmp(b, IR_EQ, ir_bin(b, IR_AND, res, ir_const(b, IR_I64, 7)), ir_const(b, IR_I64, 5));
            ir_exit_if(b, ec, IR_TRAP_NONE, pcs[rn(npcs)]);
        }
        // Intra-block state-mutating helper calls (clears hot_dirty and flushes def[]).
        if (rn(5) == 0) {
            IrValue hv = ir_call(b, &bump_helper, IR_I64, res, ir_const(b, IR_I64, rn(8)), IR_NONE);
            ir_put(b, 8 + 8 * rn(8), hv);
        } else if (rn(5) == 0) {
            IrValue hv = ir_call_if(b, zf, &bump_helper, IR_I64, res, ir_const(b, IR_I64, rn(8)));
            ir_put(b, 8 + 8 * rn(8), hv);
        }
    }
    if (last_cond == IR_NONE) last_cond = ir_const(b, IR_I32, rn(2));
    // Construct rich cyclic CFGs (strongly connected 2..npcs blocks) with occasional CALL/RET/IC exits.
    unsigned next_in_cycle = (index + 1) % npcs;
    unsigned other = rn(npcs);
    uint64_t ext_pc = 0x9000 + 0x10 * rn(4);
    switch (rn(10)) {
    case 0: case 1: case 2: case 3: // branch: stay in cycle vs jump to another block or exit
        ir_term_branch(b, last_cond, pcs[next_in_cycle], rn(3) ? pcs[other] : ext_pc);
        break;
    case 4: case 5: // branch: exit vs stay in cycle (tests not-taken branch inside build_loop_cfg!)
        ir_term_branch(b, last_cond, rn(2) ? pcs[other] : ext_pc, pcs[next_in_cycle]);
        break;
    case 6: // direct CALL with return continuation (tests G_RAS push)
        ir_term_jump(b, pcs[other]);
        b->term.hint = IR_HINT_CALL;
        b->term.pc_false = pcs[next_in_cycle];
        break;
    case 7: { // indirect RET or monomorphic IC jump (tests G_RAS pop & IC guard)
        uint64_t tgt = rn(3) ? pcs[other] : ext_pc;
        IrValue tv = rn(2) ? ir_const(b, IR_I64, tgt) : ir_select(b, last_cond, ir_const(b, IR_I64, pcs[other]), ir_const(b, IR_I64, pcs[next_in_cycle]));
        ir_term_jump_ind(b, tv, rn(2) ? IR_HINT_RETURN : IR_HINT_CALL);
        if (b->term.hint != IR_HINT_RETURN && rn(2)) b->term.ic_target = pcs[other];
        if (b->term.hint == IR_HINT_CALL) b->term.pc_false = pcs[next_in_cycle];
        break;
    }
    default:
        ir_term_jump(b, pcs[next_in_cycle]);
        break;
    }
}

static int run_cfg_cases(unsigned count) {
    guest = &small_guest;
    IrBlock orig[MAX_BLOCKS], opt[MAX_BLOCKS];
    const IrBlock *orig_list[MAX_BLOCKS], *opt_list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) {
        ir_block_init(&orig[i], &small_guest), orig_list[i] = &orig[i];
        ir_block_init(&opt[i], &small_guest), opt_list[i] = &opt[i];
    }
    IrInterp interp;
    ir_interp_init(&interp);
    for (unsigned c = 0; c < count; ++c) {
        unsigned n = 2 + rn(MAX_BLOCKS - 1);
        uint64_t pcs[MAX_BLOCKS];
        for (unsigned i = 0; i < n; ++i) pcs[i] = 0x1000 + 0x20 * i;
        uint8_t compat = rn(3) == 0 ? 1 : 0;
        uint64_t saved_rng = rng;
        for (unsigned i = 0; i < n; ++i) {
            cfg_block(&orig[i], pcs, n, i, compat);
            char why[200];
            if (ir_check(&orig[i], why, sizeof why)) {
                fprintf(stderr, "cfg block malformed: %s\n", why);
                ir_print(&orig[i], stderr);
                return 1;
            }
        }
        // Rebuild identical blocks into `opt[]` and optionally run ir_optimize_module() on them.
        rng = saved_rng;
        for (unsigned i = 0; i < n; ++i) cfg_block(&opt[i], pcs, n, i, compat);
        if (rn(2) == 0) ir_optimize_module(opt, n);
        unsigned char state[STATE];
        for (unsigned i = 0; i < STATE; ++i) state[i] = (unsigned char)rnd();
        random_window();
        if (compare_pair(orig_list, opt_list, n, state, STATE, STATE, &interp)) return 1;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&orig[i]), ir_block_destroy(&opt[i]);
    ir_interp_destroy(&interp);
    return 0;
}

// ---- Random IR blocks ----------------------------------------------------------------------------

static int run_ir_cases(unsigned count) {
    guest = &small_guest;
    IrBlock blocks[MAX_BLOCKS];
    const IrBlock *list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_init(&blocks[i], &small_guest), list[i] = &blocks[i];
    IrInterp interp;
    ir_interp_init(&interp);
    unsigned bad_blocks = 0;
    for (unsigned c = 0; c < count; ++c) {
        unsigned n = 1 + rn(MAX_BLOCKS);
        uint64_t pcs[MAX_BLOCKS];
        for (unsigned i = 0; i < n; ++i) pcs[i] = 0x1000 + 0x18 * i;
        int ok = 1;
        for (unsigned i = 0; i < n && ok; ++i) {
            random_block(&blocks[i], pcs, n, i);
            char why[200];
            if (ir_check(&blocks[i], why, sizeof why)) {
                if (++bad_blocks < 5) {
                    fprintf(stderr, "a random block is not well formed: %s\n", why);
                    ir_print(&blocks[i], stderr);
                }
                ok = 0;
            }
        }
        if (!ok) continue;
        unsigned char state[STATE];
        for (unsigned i = 0; i < STATE; ++i) state[i] = (unsigned char)rnd();
        random_window();
        if (compare(list, n, state, STATE, STATE, &interp)) return 1;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&blocks[i]);
    ir_interp_destroy(&interp);
    if (bad_blocks) {
        fprintf(stderr, "%u random blocks were not well formed\n", bad_blocks);
        return 1;
    }
    return 0;
}

// ---- x86-64 blocks of a real program -------------------------------------------------------------

static unsigned char *text;
static uint64_t text_addr, text_size;

static size_t fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    (void)ctx;
    if (pc < text_addr || pc >= text_addr + text_size) return 0;
    size_t n = text_addr + text_size - pc < max ? (size_t)(text_addr + text_size - pc) : max;
    memcpy(buf, text + (pc - text_addr), n);
    return n;
}

static int load_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *file = malloc((size_t)size);
    if (!file || fread(file, 1, (size_t)size, f) != (size_t)size) return -1;
    fclose(f);
    uint64_t phoff, phnum;
    uint16_t phentsize, n;
    memcpy(&phoff, file + 32, 8);
    memcpy(&phentsize, file + 54, 2);
    memcpy(&n, file + 56, 2);
    phnum = n;
    for (uint64_t i = 0; i < phnum; ++i) {
        const unsigned char *ph = file + phoff + i * phentsize;
        uint32_t type, flags;
        uint64_t offset, vaddr, filesz;
        memcpy(&type, ph, 4), memcpy(&flags, ph + 4, 4), memcpy(&offset, ph + 8, 8);
        memcpy(&vaddr, ph + 16, 8), memcpy(&filesz, ph + 32, 8);
        if (type == 1 && (flags & 1)) {
            text = file + offset, text_addr = vaddr, text_size = filesz;
            return 0;
        }
    }
    return -1;
}

// A place code likely starts at: after a RET or an INT3 pad, at an ENDBR64, or anywhere.
static uint64_t code_place(void) {
    for (int tries = 0; tries < 64; ++tries) {
        uint64_t at = rnd() % (text_size - 16);
        int r = rn(4);
        if (r == 3) return text_addr + at;
        if ((text[at] == 0xc3 || text[at] == 0xcc) && text[at + 1] != 0xcc && text[at + 1] != 0) return text_addr + at + 1;
        if (text[at] == 0xf3 && text[at + 1] == 0x0f && text[at + 2] == 0x1e && text[at + 3] == 0xfa) return text_addr + at;
    }
    return text_addr + rnd() % (text_size - 16);
}

static uint64_t x86_value(void) {
    switch (rn(8)) {
    case 0: case 1: case 2: case 3: return 0x100 + rn(WINDOW - 0x200); // a pointer into the window
    case 4: return rn(64);
    case 5: return 0 - (uint64_t)rn(64);
    default: return rnd();
    }
}

static int run_x86_cases(unsigned count, const char *path) {
    if (load_text(path)) {
        fprintf(stderr, "cannot read the code of %s\n", path);
        return 1;
    }
    guest = &x86_ir_guest;
    static GuestCpuModel model, host;
    static GuestIsaPolicy policy;
    static X86CpuEnv env;
    if (guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V2, NULL, NULL)) return 1;
    host = model;
    guest_isa_policy_init(&policy, &model, &host, &x86_isa_translator);
    env.cpu = &model;
    X86LiftSource src = {NULL, fetch};
    X86LiftOptions options = {.policy = &policy, .inline_float = 1}; // as vmia-aot-build lifts
    IrBlock blocks[MAX_BLOCKS];
    const IrBlock *list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_init(&blocks[i], &x86_ir_guest), list[i] = &blocks[i];
    IrInterp interp;
    ir_interp_init(&interp);
    for (unsigned c = 0; c < count; ++c) {
        // The blocks from one place on, as its branches go.
        uint64_t todo[4 * MAX_BLOCKS];
        unsigned ntodo = 0, n = 0;
        todo[ntodo++] = code_place();
        options.superblock = rn(2); // half the cases in superblocks, as the interpreting engines lift
        while (ntodo && n < (unsigned)(1 + rn(MAX_BLOCKS))) {
            uint64_t pc = todo[--ntodo];
            if (block_of(list, n, pc) >= 0 || pc < text_addr || pc >= text_addr + text_size) continue;
            char why[200];
            if (x86_lift_block(&blocks[n], pc, &src, &options) || ir_check(&blocks[n], why, sizeof why)) {
                ++stats_refused;
                continue;
            }
            const IrTerm *t = &blocks[n].term;
            ++n;
            if (t->kind == IR_TERM_BRANCH && ntodo + 2 <= 4 * MAX_BLOCKS) todo[ntodo++] = t->pc_false, todo[ntodo++] = t->pc;
            if ((t->kind == IR_TERM_JUMP || t->kind == IR_TERM_SYSCALL) && ntodo < 4 * MAX_BLOCKS) todo[ntodo++] = t->pc;
        }
        if (!n) continue;
        static X86CpuState s;
        x86_cpu_state_init(&s, &env);
        for (int r = 0; r < 16; ++r) s.gpr[r] = x86_value();
        s.gpr[4] = 0x1000 + rn(WINDOW - 0x2000); // rsp
        x86_cpu_state_set_rflags(&s, rnd() & 0x8d5);
        for (int i = 0; i < 16 * 16; ++i) s.fx[X86_FX_XMM + i] = (unsigned char)rnd();
        if (rn(2)) { // some x87 registers in use
            unsigned char *st = s.fx + X86_FX_ST;
            for (int i = 0; i < 8 * 16; ++i) st[i] = (unsigned char)rnd();
            s.fx[4] = (unsigned char)rnd(); // the abridged tag word
            uint16_t top = (uint16_t)(rn(8) << 11);
            memcpy(s.fx + X86_FX_FSW, &top, 2);
            x86_x87_normalize(s.fx);
        }
        s.fs_base = rn(WINDOW), s.gs_base = rn(WINDOW); // thread pointers into the window
        s.rip = blocks[0].pc;
        random_window();
        if (compare(list, n, (const unsigned char *)&s, sizeof s, offsetof(X86CpuState, xtmp), &interp)) return 1;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&blocks[i]);
    ir_interp_destroy(&interp);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4 || (strcmp(argv[1], "ir") && strcmp(argv[1], "cfg") && strcmp(argv[1], "x86")) ||
        (!strcmp(argv[1], "x86") && argc < 5)) {
        fprintf(stderr, "usage: ir_wasm_diff ir|cfg SEED COUNT | x86 SEED COUNT FILE\n");
        return 2;
    }
    rng = strtoull(argv[2], NULL, 0) * 0x9e3779b97f4a7c15u + 1;
    unsigned count = (unsigned)strtoul(argv[3], NULL, 0);
    window_a = aligned_alloc(16, WINDOW);
    window_b = aligned_alloc(16, WINDOW);
    jumps = aligned_alloc(16, JUMP_SLOTS * sizeof *jumps);
    context = aligned_alloc(16, (sizeof(*context) + 15u) & ~15u);
    if (!window_a || !window_b || !jumps || !context) return 2;
    memset(context, 0, sizeof(*context));
    paged_a = paged_window(window_a);
    paged_b = paged_window(window_b);
    int failed = !strcmp(argv[1], "ir") ? run_ir_cases(count)
               : !strcmp(argv[1], "cfg") ? run_cfg_cases(count)
                                         : run_x86_cases(count, argv[4]);
    printf("ir_wasm_diff %s seed %s: %u cases, %u blocks run (%u cases ran more than one), %u operations; "
           "exits: %u jump, %u system call, %u trap, %u fault; %u modules refused\n",
           argv[1], argv[2], stats_cases, stats_blocks, stats_chained, stats_ops, stats_exits[0], stats_exits[1],
           stats_exits[2], stats_exits[3], stats_refused);
    return failed;
}

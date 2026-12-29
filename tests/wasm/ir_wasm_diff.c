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
//   x87  SEED COUNT        blocks of random x87 instructions, half of the states with doubles and
//                          the precision of a Windows thread or of Direct3D
//   vex  SEED COUNT        blocks of random x86-64-v3-crypto instructions (VEX: AVX, AVX2, FMA3,
//                          F16C, BMI, AES-NI, gathers, masked moves; LZCNT, MOVBE, XSAVE and the
//                          rest), the guest's CPU x86-64-v3-crypto, from random YMM state too
//
// Each case is a module of up to MAX_BLOCKS blocks run with a random amount of fuel: the
// interpreter goes from block to block of the module as the back end's tail calls and its jump
// cache do. Prints a summary; exits 1 at the first difference, with the block printed.

#include "arch/ir/ir.h"
#include "arch/ir/ir_interp.h"
#include "arch/ir/ir_ops.h"
#include "arch/ir/wasm.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/decode.h"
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
static unsigned sse_calls;

// The imports "vmia" "helper", "vmia" "op" and "vmia" "access", as the worker exports them.
__attribute__((export_name("ir_wasm_diff_helper"))) uint64_t helper_import(uint32_t id, uint32_t state, uint64_t a,
                                                                            uint64_t b, uint64_t c) {
    if (guest == &x86_ir_guest && id == X86_HELPER_SSE) ++sse_calls;
    const IrHelper *h = id < guest->helper_count ? guest->helpers[id] : NULL;
    return h ? h->fn((void *)(uintptr_t)state, a, b, c) : 0;
}
__attribute__((export_name("ir_wasm_diff_op"))) uint64_t op_import(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c) {
    return ir_wasm_op(opcode, a, b, c);
}
__attribute__((export_name("ir_wasm_diff_access"))) uint32_t access_import(uint32_t context, uint64_t address,
                                                                            uint32_t size) {
    IrWasmContext *of = (IrWasmContext *)(uintptr_t)context;
    uint32_t host = ir_wasm_access(of, address, size);
    if (host) ir_wasm_tlb_fill(of, address, host);
    return host;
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
static uint64_t scratch_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    memcpy((unsigned char *)state + SCRATCH, &a, sizeof a);
    return 0;
}
static const IrHelper scratch_helper = {"scratch", scratch_fn, IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH, 3, 1};
// Of the state it touches the scratch alone.
static uint64_t note_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    uint64_t v[2] = {a ^ c, b + c};
    memcpy((unsigned char *)state + SCRATCH + 16, v, sizeof v);
    return a + b;
}
static const IrHelper note_helper = {"note", note_fn, IR_HELPER_WRITES_SCRATCH, 4, 1};
static const IrHelper *const small_helpers[] = {NULL, &mix_helper, &bump_helper, &scratch_helper, &note_helper};
static const IrGuest small_guest = {
    .name = "small",
    .state_size = STATE,
    .pc_offset = 0,
    .scratch_offset = SCRATCH,
    .scratch_size = STATE - SCRATCH,
    .flags_offset = 104,
    .flags_size = 24,
    .helpers = small_helpers,
    .helper_count = sizeof small_helpers / sizeof small_helpers[0],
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
        IrOpcode k = ty == IR_V128 ? (rn(2) ? IR_EQ : IR_NE) : PICK(cmps);
        if ((ty == IR_I32 || ty == IR_I64) && rn(4) == 0) k = rn(2) ? IR_ADDV : IR_SUBV; // signed overflow: these widths only
        v = ir_cmp(b, k, value(b, ty), value(b, ty));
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
        switch (rn(9)) {
        case 0: v = ir_vec(b, IR_VSWIZZLE, 0, value(b, IR_V128), value(b, IR_V128)); break;
        case 1: v = ir_vec(b, IR_VMUL, 1 + rn(3), value(b, IR_V128), value(b, IR_V128)); break;
        case 2: v = ir_vec(b, IR_VEXTMUL, rn(3) | (rn(2) << 2) | (rn(2) << 3), value(b, IR_V128), value(b, IR_V128)); break;
        case 3: {
            unsigned log2 = rn(4);
            v = ir_vec(b, IR_VSPLAT, log2, value(b, log2 == 3 ? IR_I64 : IR_I32), IR_NONE);
            break;
        }
        case 4: v = ir_vec(b, rn(2) ? IR_VPACKSS : IR_VPACKUS, 1 + rn(2), value(b, IR_V128), value(b, IR_V128)); break;
        case 5: v = ir_vec(b, IR_VPMADDWD, 1, value(b, IR_V128), value(b, IR_V128)); break;
        case 6: v = ir_vec(b, IR_VPSADBW, 0, value(b, IR_V128), value(b, IR_V128)); break;
        case 7: {
            static const IrOpcode vshv[] = {IR_VSHLV, IR_VSHRV, IR_VSARV};
            v = ir_vec(b, PICK(vshv), 2 + rn(2), value(b, IR_V128), value(b, IR_V128));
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
        if (rn(3) == 0) { // and a result in the scratch
            if (rn(2)) c = ir_select(b, c, value(b, IR_I64), ir_const(b, IR_I64, 0));
            keep(b, ir_get(b, IR_I64, SCRATCH + 24));
            v = ir_call_if(b, c, &note_helper, IR_I64, value(b, IR_I64), value(b, IR_I64));
            keep(b, ir_get(b, IR_I64, SCRATCH + 16 + 8 * rn(2)));
            break;
        }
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
            keep(b, ir_call_if(b, value(b, rn(2) ? IR_I32 : IR_I64), &bump_helper, IR_I64, value(b, IR_I64), value(b, IR_I64)));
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

// The pages of both windows for the next case: all readable and writable, or at times some that allow
// less, in a chunk whose other pages the guest writes or not (guest_paged.h's settle): what the page
// table may keep (ir_wasm_tlb_fill), and faults in the middle of a chunk.
static void give_pages(int mixed) {
    enum { PAGES = WINDOW >> GUEST_WINDOW_PAGE_SHIFT, R = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ,
           RW = R | GUEST_WINDOW_PAGE_WRITE };
    unsigned copy = mixed && rn(3) == 0 ? GUEST_WINDOW_PAGE_COPY : 0, all = RW, any = 0;
    for (unsigned i = 0; i < PAGES; ++i) {
        unsigned bits = !mixed ? RW : rn(4) ? RW : rn(3) ? R : 0;
        if (copy && rn(2)) bits &= ~(unsigned)GUEST_WINDOW_PAGE_WRITE;
        if (bits) bits |= copy;
        ((uint8_t *)(uintptr_t)paged_a.pages)[i] = ((uint8_t *)(uintptr_t)paged_b.pages)[i] = (uint8_t)bits;
        all &= bits, any |= bits;
    }
    GuestWindow *const both[] = {&paged_a, &paged_b};
    for (unsigned i = 0; i < 2; ++i) {
        ((uintptr_t *)(uintptr_t)both[i]->load)[0] = all & GUEST_WINDOW_PAGE_READ ? both[i]->slot[0] : 0;
        ((uintptr_t *)(uintptr_t)both[i]->store)[0] = (all & RW) == RW && !(any & GUEST_WINDOW_PAGE_COPY) ? both[i]->slot[0] : 0;
    }
}

static IrWasmJump *jumps[2]; // by IrBlock.compat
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

// How far from where its module was made for block i runs (IrWasmJump.pc_delta): 0 but in compare_apart.
static uint64_t moved[MAX_BLOCKS];
static int apart;           // in modules apart (compare_apart),
static uint32_t apart_depth; // begun this deep in calls of one from another
static int apart_tails;      // every one of them goes into another by a tail call: none leaves while there is fuel
static unsigned left_early;

static uint32_t apart_mask;  // of their jump caches: a few slots at times, that are not enough
static int modes;            // the blocks are of both modes (mode_cases)

static void give_jumps(unsigned mode, uint32_t mask) {
    context->jumps = (uint32_t)(uintptr_t)jumps[mode];
    context->other_jumps = modes && apart_depth != 1 ? (uint32_t)(uintptr_t)jumps[!mode] : 0;
    context->jump_mask = context->other_mask = mask;
    context->unnamed = 0;
}

static void run_wasm(const IrBlock *const *blocks, unsigned count, unsigned first, int fuel, unsigned char *state,
                     Outcome *out) {
    context->state = (uint32_t)(uintptr_t)state;
    context->window = (uint32_t)(uintptr_t)&paged_b;
    ir_wasm_tlb_clear(context);
    memset(&context->exit, 0xa5, sizeof context->exit);
    uint32_t mask = apart ? apart_mask : JUMP_SLOTS - 1;
    for (unsigned mode = 0; mode < 2; ++mode)
        for (unsigned i = 0; i < ir_wasm_jump_cells(mask); ++i)
            jumps[mode][i] = (IrWasmJump){.pc = ir_wasm_jump_empty(i)};
    for (unsigned i = 0; i < count; ++i) {
        IrWasmJump *cell = &jumps[blocks[i]->compat][ir_wasm_jump_slot(blocks[i]->pc, mask)];
        for (unsigned k = 0; k < IR_WASM_JUMP_REACH; ++k, ++cell) { // where there is no room, the blocks leave for it
            if (cell->function) continue;
            *cell = (IrWasmJump){.pc = blocks[i]->pc, .function = table_base + i, .pc_delta = moved[i]};
            break;
        }
    }
    give_jumps(blocks[first]->compat, mask);
    context->pc_delta = moved[first];
    IrWasmBlockFn fn = (IrWasmBlockFn)(uintptr_t)(table_base + first);
    context->cross_depth = apart ? apart_depth : 0;
    uint32_t kind = fn(context, fuel);
    uint64_t pc;
    memcpy(&pc, state + blocks[0]->guest->pc_offset, 8);
    // Modules that call one another do so only so deep (IR_WASM_CROSS_DEPTH_MAX), then leave with
    // for a block that is there: the engine goes on with it, or finds it has no fuel.
    for (int left = 1; apart && kind == IR_EXIT_JUMP && left;) {
        int next = block_of(blocks, count, pc);
        if (next < 0) break;
        left = context->fuel != 0;
        left_early += left && apart_tails && !context->unnamed && mask == JUMP_SLOTS - 1;
        give_jumps(blocks[next]->compat, mask);
        context->cross_depth = 0, context->pc_delta = moved[next];
        kind = ((IrWasmBlockFn)(uintptr_t)(table_base + (unsigned)next))(context, (int)context->fuel);
        memcpy(&pc, state + blocks[0]->guest->pc_offset, 8);
    }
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

static unsigned stats_apart;
static unsigned stats_exits[4], stats_blocks, stats_ops, stats_refused, stats_cases, stats_chained;

// Runs what is in the table both ways from `state0` and the window as it is in window_a; 0 when they
// agree. `interp_blocks` is the unoptimized oracle; `wasm_blocks` may have been optimized block by block.
static int compare_run(const IrBlock *const *interp_blocks, const IrBlock *const *wasm_blocks, unsigned count,
                       const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp,
                       unsigned first, int fuel) {
    static unsigned char state_a[4096] __attribute__((aligned(16))), state_b[4096] __attribute__((aligned(16)));
    memcpy(state_a, state0, state_size);
    memcpy(state_b, state0, state_size);
    static unsigned char initial[WINDOW];
    memcpy(initial, window_a, WINDOW);
    memcpy(window_b, window_a, WINDOW);
    Outcome a, b;
    run_interp(interp_blocks, count, first, fuel, state_a, interp, &a);
    run_wasm(wasm_blocks, count, first, fuel, state_b, &b);
    ++stats_cases;
    stats_blocks += a.blocks;
    if (a.blocks > 1) ++stats_chained;
    if (a.exit.kind < 4) ++stats_exits[a.exit.kind];
    for (unsigned i = 0; i < count; ++i) stats_ops += wasm_blocks[i]->nops;
    const char *what = exit_differs(&a.exit, &b.exit);
    if (!what && a.fuel != b.fuel) what = "fuel left";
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
    if (!strcmp(what, "fuel left")) fprintf(stderr, "  fuel left: %d / %d\n", a.fuel, b.fuel);
    // Replay every prefix from the original memory, including for a loop that writes it.
    for (int f = 1; f < fuel; ++f) {
        memcpy(state_a, state0, state_size);
        memcpy(state_b, state0, state_size);
        memcpy(window_a, initial, WINDOW);
        memcpy(window_b, initial, WINDOW);
        Outcome da, db;
        run_interp(interp_blocks, count, first, f, state_a, interp, &da);
        run_wasm(wasm_blocks, count, first, f, state_b, &db);
        const char *dw = exit_differs(&da.exit, &db.exit);
        if (!dw && da.fuel != db.fuel) dw = "fuel left";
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

// One module of all the blocks.
static int compare_at(const IrBlock *const *interp_blocks, const IrBlock *const *wasm_blocks, unsigned count,
                      const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp,
                      unsigned first, int fuel, uint32_t flags, IrWasmPaths *paths) {
    unsigned char *module = NULL;
    size_t size = 0;
    const char *why = NULL;
    if (ir_wasm_module_paths(wasm_blocks, count, flags, paths, &module, &size, &why)) {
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
    return compare_run(interp_blocks, wasm_blocks, count, state0, state_size, compared, interp, first, fuel);
}

// The addresses `b` holds of its own, `by` further on (IR_WASM_F_PIC's contract: the constants that
// are addresses are marked IR_CONST_PC).
static void move_block(IrBlock *b, uint64_t by) {
    b->pc += by, b->term.pc += by, b->term.pc_false += by;
    if (b->term.ic_target) b->term.ic_target += by;
    for (uint32_t i = 0; i < b->nranges; ++i) b->ranges[i].pc += by;
    for (uint32_t i = 0; i < b->ninsns; ++i) b->insn_pc[i] += by;
    for (uint32_t i = 0; i < b->nops; ++i)
        if (ir_is_const_pc(&b->ops[i]) || (b->ops[i].op == IR_EXIT_IF && b->ops[i].aux == IR_TRAP_NONE)) b->ops[i].imm += by;
}

// The blocks in modules of one to three, half of them position-independent and made for another
// address: a jump from one to the next goes into another module, with the address the next one runs
// at, by a tail call or, no deeper than IR_WASM_CROSS_DEPTH_MAX, by a plain one. Modules made apart
// may have the same addresses of their own (two libraries' code both begin at 0x1000), as these do
// at times.
static int compare_apart(const IrBlock *const *interp_blocks, IrBlock *const *wasm_blocks, unsigned count,
                         const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp,
                         unsigned first) {
    int refused = 0, differs = 0, tail_only = rn(2), same = rn(3) == 0, tails = 1;
    for (unsigned at = 0, n; at < count && !refused && !differs; at += n) {
        n = 1 + rn(3);
        if (n > count - at) n = count - at;
        while (wasm_blocks[at + n - 1]->compat != wasm_blocks[at]->compat) --n; // a module is of one mode
        uint64_t by = same ? wasm_blocks[0]->pc + 0x1000 - wasm_blocks[at]->pc : rn(2) ? (uint64_t)(1 + rn(200)) << 12 : 0;
        uint32_t flags = (by ? IR_WASM_F_PIC | (rn(2) ? IR_WASM_F_AGGRESSIVE : 0) : rn(2) ? IR_WASM_F_DETACHED : 0) |
                         (tail_only || rn(2) ? IR_WASM_F_CROSS_TAIL : 0);
        tails &= !(flags & IR_WASM_F_DETACHED) || (flags & IR_WASM_F_CROSS_TAIL);
        unsigned char *module = NULL;
        size_t size = 0;
        const char *why = NULL;
        for (unsigned i = at; i < at + n; ++i) moved[i] = -by, move_block(wasm_blocks[i], by);
        refused = ir_wasm_module_flags((const IrBlock *const *)wasm_blocks + at, n, flags, &module, &size, &why);
        for (unsigned i = at; i < at + n; ++i) move_block(wasm_blocks[i], -by);
        if (!refused) differs = instantiate(module, (uint32_t)size, table_base + at, n);
        if (differs) fprintf(stderr, "a module of %u blocks does not compile (%zu bytes, flags %#x)\n", n, size, flags);
        free(module);
    }
    if (refused) ++stats_refused;
    else if (!differs) {
        apart = 1, apart_depth = rn(3) ? rn(2) ? (uint32_t)IR_WASM_CROSS_TAILS : rn(IR_WASM_CROSS_DEPTH_MAX + 1) : 0;
        apart_tails = tails && apart_depth == (uint32_t)IR_WASM_CROSS_TAILS;
        apart_mask = rn(3) ? JUMP_SLOTS - 1 : (2u << rn(3)) - 1u;
        left_early = 0;
        differs = compare_run(interp_blocks, (const IrBlock *const *)wasm_blocks, count, state0, state_size, compared,
                              interp, first, (int)(1 + rn(4 * IR_WASM_CROSS_DEPTH_MAX)));
        apart = apart_tails = 0;
        if (left_early) fprintf(stderr, "modules that can tail-call each other left %u times with fuel\n", left_early), differs = 1;
        ++stats_apart;
    }
    memset(moved, 0, sizeof moved);
    return differs;
}

static int compare_pair(const IrBlock *const *interp_blocks, const IrBlock *const *wasm_blocks, unsigned count,
                        const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp) {
    unsigned first = rn(count);
    int fuel = (int)(1 + rn(3 * MAX_BLOCKS));
    // Keep the original random sequence and oracle. Replay a subset with
    // both experiments, including partial writes, non-entry starts and loops.
    if ((stats_cases & 15u) == 0) {
        unsigned char saved[WINDOW];
        memcpy(saved, window_a, WINDOW);
        uint32_t flags = IR_WASM_F_COMPACT | IR_WASM_F_EDGE_REGS;
        if (compare_at(interp_blocks, wasm_blocks, count, state0, state_size, compared, interp, first, fuel, flags, NULL))
            return 1;
        memcpy(window_a, saved, WINDOW);
        if (count > 1) {
            IrWasmEdge edges[MAX_BLOCKS * 2];
            IrWasmPaths plan = {.edges = edges};
            for (unsigned i = 0; i < count; ++i) {
                const IrBlock *b = wasm_blocks[i];
                edges[plan.count++] = (IrWasmEdge){.from = b->pc, .to = b->term.pc};
                if (b->term.kind == IR_TERM_BRANCH)
                    edges[plan.count++] = (IrWasmEdge){.from = b->pc, .to = b->term.pc_false};
            }
            if (compare_at(interp_blocks, wasm_blocks, count, state0, state_size, compared, interp, first, fuel,
                           IR_WASM_F_COMPACT, &plan)) return 1;
            memcpy(window_a, saved, WINDOW);
        }
    }
    return compare_at(interp_blocks, wasm_blocks, count, state0, state_size, compared, interp, first, fuel, 0, NULL);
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
//   - optimized blocks compared against unoptimized oracle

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
        // Same-base multi-access memory ops (tests the reuse of a page's address in a block).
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
        // 4-byte flag slots (deferred writes and flag liveness).
        IrValue zf = ir_cmp(b, IR_EQ, ir_bin(b, IR_AND, res, ir_const(b, IR_I64, 3)), ir_const(b, IR_I64, 0));
        IrValue sf = ir_cmp(b, IR_LTS, res, ir_const(b, IR_I64, 0));
        ir_put(b, 104 + 4 * rn(6), zf);
        ir_put(b, 104 + 4 * rn(6), sf);
        last_cond = zf;
        // Occasional intra-module IR_EXIT_IF in its own insn.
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

// Fixed regressions must compile, even when the random corpus allows a refusal.
static int check_fixed(const IrBlock *const *list, unsigned n, const unsigned char *state, IrInterp *interp, int fuel) {
    unsigned refused = stats_refused;
    for (unsigned i = 0; i < n; ++i) {
        char why[200];
        if (ir_check(list[i], why, sizeof why)) {
            fprintf(stderr, "malformed regression block %u: %s\n", i, why);
            return 1;
        }
    }
    const uint32_t modes[] = {IR_WASM_F_COMPACT, IR_WASM_F_COMPACT | IR_WASM_F_EDGE_REGS,
                              IR_WASM_F_AGGRESSIVE, 0};
    unsigned char saved[WINDOW];
    memcpy(saved, window_a, WINDOW);
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; ++m) {
        memcpy(window_a, saved, WINDOW);
        if (compare_at(list, list, n, state, STATE, STATE, interp, 0, fuel, modes[m], NULL)) return 1;
    }
    if (stats_refused == refused) return 0;
    fprintf(stderr, "Wasm refused a fixed regression case\n");
    return 1;
}

// A measured branch can reverse after training. Both arms, early fuel
// stops, a partial write and a fault must still agree with the interpreter.
static int check_edge_paths(IrBlock *blocks, const IrBlock *const *list, IrInterp *interp) {
    unsigned char state[STATE] = {0};
    unsigned refused = stats_refused;
    IrBlock *a = blocks, *b = blocks + 1, *c = blocks + 2;
    for (unsigned i = 0; i < 3; ++i) ir_block_reset(&blocks[i], 0x1000 + 0x20 * i);
    ir_begin_insn(a, a->pc);
    ir_put(a, 8, ir_const(a, IR_I64, 42));
    ir_term_branch(a, ir_get(a, IR_I32, 32), b->pc, c->pc);
    for (unsigned i = 1; i < 3; ++i) {
        IrBlock *dst = &blocks[i];
        ir_begin_insn(dst, dst->pc);
        IrValue old = ir_get(dst, IR_I64, 8);
        ir_put(dst, 9, ir_const(dst, IR_I8, i));
        ir_call(dst, &bump_helper, IR_I64, old, ir_const(dst, IR_I64, 0), IR_NONE);
        if (i == 2) {
            ir_begin_insn(dst, dst->pc + 4);
            ir_load(dst, IR_I64, ir_const(dst, IR_I64, WINDOW - 1), 0);
        }
        ir_term_jump(dst, 0x2000);
    }
    IrWasmEdge records[2];
    IrWasmPaths train = {.edges = records, .capacity = 2};
    state[32] = 1;
    if (compare_at(list, list, 3, state, STATE, STATE, interp, 0, 2, IR_WASM_F_COMPACT, &train) ||
        train.count != 2 || records[0].hits != 1 || records[0].to != b->pc || records[0].slots != 1 ||
        records[1].hits != 0) return 1;
    for (unsigned arm = 0; arm < 3; ++arm) {
        IrWasmEdge edge = {.from = a->pc, .to = arm == 2 ? 0x2000 : records[arm].to};
        for (unsigned taken = 0; taken < 2; ++taken) {
            state[32] = (unsigned char)taken;
            for (int fuel = 1; fuel <= 3; ++fuel) {
                IrWasmPaths plan = {.edges = &edge, .count = 1};
                if (compare_at(list, list, 3, state, STATE, STATE, interp, 0, fuel, IR_WASM_F_COMPACT, &plan) ||
                    plan.specialized != (arm != 2) || plan.promoted != (arm != 2)) return 1;
            }
        }
    }
    // A cold suffix overwrites the promoted slot. The taken side exit
    // must instead see the old value, even at the exact fuel boundary.
    ir_block_reset(a, 0x1000);
    ir_begin_insn(a, a->pc);
    ir_put(a, 8, ir_const(a, IR_I64, 99));
    ir_exit_if(a, ir_get(a, IR_I32, 32), IR_TRAP_NONE, c->pc);
    ir_begin_insn(a, a->pc + 4);
    ir_put(a, 8, ir_const(a, IR_I64, 1));
    ir_term_jump(a, b->pc);
    for (unsigned taken = 0; taken < 2; ++taken) {
        state[32] = (unsigned char)taken;
        for (int fuel = 1; fuel <= 2; ++fuel) {
            IrWasmEdge edge = {.from = a->pc, .to = c->pc};
            IrWasmPaths plan = {.edges = &edge, .count = 1};
            if (compare_at(list, list, 3, state, STATE, STATE, interp, 0, fuel, IR_WASM_F_COMPACT, &plan) ||
                plan.specialized != 1 || plan.promoted != 1) return 1;
        }
    }
    // Enter a loop from the selected edge. Re-enter the original function
    // at the first back edge. An explicit spin hint disables this rewrite.
    ir_block_reset(a, 0x1000);
    ir_block_reset(b, 0x1020);
    ir_begin_insn(a, a->pc);
    ir_put(a, 8, ir_const(a, IR_I64, 3));
    ir_term_jump(a, b->pc);
    ir_begin_insn(b, b->pc);
    IrValue next = ir_bin(b, IR_SUB, ir_get(b, IR_I64, 8), ir_const(b, IR_I64, 1));
    ir_put(b, 8, next);
    ir_term_branch(b, ir_get(b, IR_I32, 8), b->pc, 0x2000);
    for (int fuel = 1; fuel <= 5; ++fuel) {
        IrWasmEdge edge = {.from = a->pc, .to = b->pc};
        IrWasmPaths plan = {.edges = &edge, .count = 1};
        if (compare_at(list, list, 2, state, STATE, STATE, interp, 0, fuel, IR_WASM_F_COMPACT, &plan) ||
            plan.specialized != 1 || plan.promoted != 1) return 1;
    }
    b->spin_hint = 1;
    IrWasmEdge edge = {.from = a->pc, .to = b->pc};
    IrWasmPaths plan = {.edges = &edge, .count = 1};
    if (compare_at(list, list, 2, state, STATE, STATE, interp, 0, 1, IR_WASM_F_COMPACT, &plan) ||
        plan.specialized != 0) return 1;
    return stats_refused != refused;
}

// The fault address lives in a temporary also used by BSWAP. Two writes
// share this expression. In the last case one survives to a second exit,
// so the definition must remain available on the successful first access.
static void cold_block(IrBlock *b, unsigned kind) {
    uint32_t flag = small_guest.flags_offset;
    ir_block_reset(b, 0x1000);
    ir_begin_insn(b, b->pc);
    IrValue x = ir_un(b, IR_BSWAP, ir_get(b, IR_I64, 8));
    ir_put(b, 32, x);
    ir_put(b, flag, ir_conv(b, IR_TRUNC, IR_I32, x));
    ir_begin_insn(b, 0x1004);
    IrValue addr = ir_get(b, IR_I64, 16);
    if (kind == 0) ir_load(b, IR_I64, addr, 0);
    else if (kind == 1) ir_store(b, addr, ir_const(b, IR_I64, 23), 0);
    else if (kind == 2) ir_exit_if(b, ir_get(b, IR_I32, 24), IR_TRAP_GENERAL, 123);
    else ir_load(b, IR_I64, ir_const(b, IR_I64, 8), 0);
    ir_begin_insn(b, 0x1008);
    ir_put(b, flag, ir_const(b, IR_I32, 0));
    if (kind == 3) {
        ir_begin_insn(b, 0x100c);
        ir_load(b, IR_I64, addr, 0);
    }
    ir_begin_insn(b, 0x1010);
    ir_put(b, 32, ir_const(b, IR_I64, 0));
    ir_term_jump(b, 0x2000);
}

static int check_cold_recovery(IrBlock *orig, IrBlock *opt, IrInterp *interp) {
    unsigned refused = stats_refused;
    const IrBlock *a[] = {orig}, *b[] = {opt};
    for (unsigned kind = 0; kind < 4; ++kind) {
        cold_block(orig, kind);
        cold_block(opt, kind);
        ir_optimize(opt);
        char why[160];
        if (ir_check(orig, why, sizeof why) || ir_check(opt, why, sizeof why)) {
            fprintf(stderr, "cold recovery test malformed: %s\n", why);
            return 1;
        }
        for (unsigned fail = 0; fail < 2; ++fail) {
            unsigned char state[STATE] = {0};
            state[15] = 42;
            state[24] = (unsigned char)fail;
            uint64_t addr = fail ? WINDOW + 17 : 64;
            memcpy(state + 16, &addr, sizeof addr);
            if (compare_at(a, b, 1, state, STATE, STATE, interp, 0, 1, 0, NULL) ||
                compare_at(a, b, 1, state, STATE, STATE, interp, 0, 1,
                           IR_WASM_F_COMPACT, NULL)) return 1;
        }
        // The same optimized IR with hints removed must encode differently.
        // Otherwise an encoder that always computes eagerly could pass.
        unsigned char *lazy = NULL, *eager = NULL;
        size_t n = 0, m = 0;
        const char *reason = NULL;
        int failed = ir_wasm_module(b, 1, &lazy, &n, &reason);
        for (uint32_t i = 0; i < opt->nops; ++i) opt->ops[i].flags &= (uint8_t)~IR_OP_COLD;
        if (!failed) failed = ir_wasm_module(b, 1, &eager, &m, &reason);
        if (!failed && n == m && !memcmp(lazy, eager, n)) failed = 1;
        free(lazy);
        free(eager);
        if (failed) {
            fprintf(stderr, "missing Wasm cold path for case %u\n", kind);
            return 1;
        }
    }
    return stats_refused != refused;
}

// Place a fault on either side of a block boundary. The later clear never runs.
static int check_fault_flags(IrBlock *blocks, const IrBlock *const *list, IrInterp *interp) {
    uint32_t flag = small_guest.flags_offset;
    for (unsigned side = 0; side < 2; ++side) {
        for (unsigned write = 0; write < 2; ++write) {
            ir_block_reset(&blocks[0], 0x1000);
            ir_block_reset(&blocks[1], 0x1020);
            ir_begin_insn(&blocks[0], 0x1000);
            ir_put(&blocks[0], flag, ir_const(&blocks[0], IR_I32, 1));
            IrBlock *b = &blocks[side];
            ir_begin_insn(b, side ? 0x1020 : 0x1004);
            IrValue addr = ir_const(b, IR_I64, WINDOW);
            if (write) ir_store(b, addr, ir_const(b, IR_I32, 42), 0);
            else ir_load(b, IR_I32, addr, 0);
            ir_term_jump(&blocks[0], 0x1020);
            ir_begin_insn(&blocks[1], side ? 0x1024 : 0x1020);
            ir_put(&blocks[1], flag, ir_const(&blocks[1], IR_I32, 0));
            ir_term_jump(&blocks[1], 0x1040);

            ir_optimize(&blocks[0]);
            ir_optimize(&blocks[1]);
            unsigned char state[STATE] __attribute__((aligned(16))) = {0};
            if (check_fixed(list, 2, state, interp, 4)) return 1;
            Outcome out;
            run_interp(list, 2, 0, 4, state, interp, &out);
            uint32_t saved;
            memcpy(&saved, state + flag, sizeof saved);
            if (out.exit.kind != IR_EXIT_FAULT || out.exit.write != write || saved != 1) {
                fprintf(stderr, "lost flags on faulting %s in block %u\n", write ? "store" : "load", side);
                return 1;
            }
        }
    }
    return 0;
}

// Every block can hand control back to the scheduler, including a block whose
// successor immediately overwrites both a general register and a condition flag.
static int check_boundary_state(IrBlock *blocks, const IrBlock *const *list, IrInterp *interp) {
    unsigned char state[STATE] = {0};
    uint32_t flag = small_guest.flags_offset;
    IrBlock *a = blocks, *b = blocks + 1, *c = blocks + 2;
    for (unsigned side = 0; side < 2; ++side) {
        ir_block_reset(a, 0x1000);
        ir_block_reset(b, 0x1020);
        ir_begin_insn(a, a->pc);
        ir_put(a, 8, ir_const(a, IR_I64, 42));
        ir_put(a, flag, ir_const(a, IR_I32, 1));
        if (side) {
            ir_begin_insn(a, 0x1004);
            ir_exit_if(a, ir_get(a, IR_I32, flag + 4), IR_TRAP_NONE, b->pc);
        }
        ir_term_jump(a, b->pc);
        ir_begin_insn(b, b->pc);
        ir_put(b, 8, ir_const(b, IR_I64, 0));
        ir_put(b, flag, ir_const(b, IR_I32, 0));
        ir_term_jump(b, 0x1040);
        state[flag + 4] = (unsigned char)side;
        if (check_fixed(list, 2, state, interp, 1)) return 1;
    }
    // B0 can skip the inner loop. Its helper flushes cached registers only
    // on the taken path, so B2 must still commit B0's write on the other path.
    ir_block_reset(a, 0x1000);
    ir_block_reset(b, 0x1020);
    ir_block_reset(c, 0x1040);
    ir_begin_insn(a, a->pc);
    ir_put(a, 8, ir_const(a, IR_I64, 42));
    ir_term_branch(a, ir_get(a, IR_I32, flag), b->pc, c->pc);
    ir_begin_insn(b, b->pc);
    ir_call(b, &bump_helper, IR_I64, ir_get(b, IR_I64, 8), ir_const(b, IR_I64, 0), IR_NONE);
    ir_term_branch(b, ir_const(b, IR_I32, 0), b->pc, c->pc);
    ir_begin_insn(c, c->pc);
    ir_term_branch(c, ir_const(c, IR_I32, 0), a->pc, 0x1060);
    if (check_fixed(list, 3, state, interp, 1)) return 1;
    state[flag] = 1;
    if (check_fixed(list, 3, state, interp, 3)) return 1;

    // Two producer-consumer edges make slot 8 eligible. A partial write
    // must be visible to the helper. The final access either ends exactly
    // at the chunk boundary or faults one byte beyond it.
    for (unsigned write = 0; write < 2; ++write) {
        for (unsigned cross = 0; cross < 2; ++cross) {
            ir_block_reset(a, 0x1000);
            ir_block_reset(b, 0x1020);
            ir_block_reset(c, 0x1040);
            ir_begin_insn(a, a->pc);
            ir_put(a, 8, ir_const(a, IR_I64, 42));
            ir_term_jump(a, b->pc);
            ir_begin_insn(b, b->pc);
            ir_put(b, 8, ir_bin(b, IR_ADD, ir_get(b, IR_I64, 8), ir_const(b, IR_I64, 1)));
            ir_term_jump(b, c->pc);
            ir_begin_insn(c, c->pc);
            IrValue old = ir_get(c, IR_I64, 8);
            ir_put(c, 9, ir_const(c, IR_I8, 1));
            ir_call(c, &bump_helper, IR_I64, old, ir_const(c, IR_I64, 0), IR_NONE);
            ir_begin_insn(c, c->pc + 4);
            IrValue addr = ir_const(c, IR_I64, WINDOW - 8 + cross);
            if (write) ir_store(c, addr, ir_get(c, IR_I64, 8), 0);
            else ir_put(c, 16, ir_load(c, IR_I64, addr, 0));
            ir_term_jump(c, 0x1060);
            if (check_fixed(list, 3, state, interp, 3)) return 1;
        }
    }

    // A fault before the back edge still consumes the budget for this block.
    ir_block_reset(a, 0x1000);
    ir_begin_insn(a, a->pc);
    ir_load(a, IR_I32, ir_const(a, IR_I64, WINDOW), 0);
    ir_term_branch(a, ir_const(a, IR_I32, 1), a->pc, 0x1020);
    if (check_fixed(list, 1, state, interp, 2)) return 1;

    // Two XORs cancel. Treating an atomic update as a spin wait skips one.
    ir_block_reset(a, 0x1000);
    ir_begin_insn(a, a->pc);
    IrValue address = ir_const(a, IR_I64, 0);
    ir_rmw(a, IR_RMW_XOR, address, ir_const(a, IR_I32, 1), 0);
    ir_term_branch(a, ir_const(a, IR_I32, 1), a->pc, 0x1020);
    return check_fixed(list, 1, state, interp, 2);
}

// The online compiler sees the entries actually visited inside an interpreter
// chain, including a taken side exit. A fuel stop leaves the next PC in exit.
static int check_interp_path(IrBlock *blocks, IrInterp *interp) {
    IrInterpCode code[3] = {0};
    IrMemory mem = {.paged = &paged_a};
    unsigned char state[STATE] = {0};
    int failed = 1;
    for (unsigned i = 0; i < 3; ++i) {
        IrBlock *b = &blocks[i];
        ir_block_reset(b, 0x1000 + 0x40 * i);
        ir_begin_insn(b, b->pc);
        if (!i) ir_exit_if(b, ir_get(b, IR_I32, 8), IR_TRAP_NONE, 0x1080);
        ir_term_jump(b, i ? 0x1000 : 0x1040);
        if (ir_interp_prepare(&code[i], b)) goto done;
        ir_interp_link(interp, b->pc, &code[i]);
    }
    for (unsigned side = 0; side < 2; ++side) {
        state[8] = (unsigned char)side;
        uint64_t path[4] = {0, 0, 0, UINT64_MAX};
        IrExit exit;
        int ran;
        uint64_t target = side ? 0x1080 : 0x1040;
        if (ir_interp_exec_chain(interp, code, state, &mem, &exit, 3, &ran, path) ||
            ran != 3 || path[0] != 0x1000 || path[1] != target || path[2] != 0x1000 ||
            path[3] != UINT64_MAX || exit.kind != IR_EXIT_JUMP || exit.pc != target) goto done;
    }
    failed = 0;
done:
    ir_interp_links_clear(interp);
    for (unsigned i = 0; i < 3; ++i) ir_interp_code_destroy(&code[i]);
    if (failed) fprintf(stderr, "incorrect interpreter chain path\n");
    return failed;
}

// A straight chain with eight hot registers and independent 64-bit accesses.
// Each block is also a possible entry. Growing a copy of the suffix at every
// entry, or inlining a band lookup at each access, should exceed this budget.
static int check_chain_size(IrBlock *blocks, const IrBlock *const *list, IrInterp *interp) {
    enum { N = 8 };
    unsigned char state[STATE] = {0};
    for (unsigned i = 0; i < N; ++i) {
        IrBlock *b = &blocks[i];
        ir_block_reset(b, 0x1000 + 0x40 * i);
        for (unsigned k = 0; k < 8; ++k) {
            ir_begin_insn(b, b->pc + 8 * k);
            IrValue addr = ir_const(b, IR_I64, 8 * (8 * i + k));
            IrValue old = ir_get(b, IR_I64, 8 + 8 * k);
            IrValue val = ir_bin(b, IR_ADD, old, ir_const(b, IR_I64, k + 1));
            ir_store(b, addr, val, 0);
            ir_begin_insn(b, b->pc + 8 * k + 4);
            ir_put(b, 8 + 8 * k, ir_load(b, IR_I64, addr, 0));
        }
        ir_term_jump(b, b->pc + 0x40);
    }
    if (check_fixed(list, N, state, interp, N) || check_fixed(list, N, state, interp, N / 2)) return 1;
    unsigned char *bytes = NULL;
    size_t size = 0;
    const char *why = NULL;
    if (ir_wasm_module(list, N, &bytes, &size, &why)) {
        fprintf(stderr, "Wasm chain: %s\n", why);
        return 1;
    }
    free(bytes);
    if (size > 24 * 1024) {
        fprintf(stderr, "Wasm chain exceeds the 24 KiB budget (%zu bytes)\n", size);
        return 1;
    }
    // Inverted back-edge self-loop (pc_false == loop_pc): exercises IR_WASM_F_AGGRESSIVE's
    // inverted OP_LOOP lifting both to completion and on mid-loop fuel exhaustion.
    {
        IrBlock *lb = &blocks[0];
        ir_block_reset(lb, 0x2000);
        ir_begin_insn(lb, 0x2000);
        IrValue cnt = ir_get(lb, IR_I64, 8);
        IrValue acc = ir_get(lb, IR_I64, 16);
        IrValue nacc = ir_bin(lb, IR_ADD, acc, cnt);
        IrValue ncnt = ir_bin(lb, IR_SUB, cnt, ir_const(lb, IR_I64, 1));
        ir_put(lb, 16, nacc);
        ir_put(lb, 8, ncnt);
        IrValue done = ir_cmp(lb, IR_EQ, ncnt, ir_const(lb, IR_I64, 0));
        ir_term_branch(lb, done, 0x2040, 0x2000); // branch-not-taken loops back to 0x2000
        unsigned char lstate[STATE] = {0};
        uint64_t init_cnt = 10, init_acc = 7;
        memcpy(lstate + 8, &init_cnt, 8);
        memcpy(lstate + 16, &init_acc, 8);
        if (check_fixed(list, 1, lstate, interp, 20) || check_fixed(list, 1, lstate, interp, 4)) return 1;
    }
    // Aggressive AOT v2: If-Then-Join loop (B0 -> [B1] -> B2 -> B0) + XMM v128 register promotion.
    {
        IrBlock *b0 = &blocks[0], *b1 = &blocks[1], *b2 = &blocks[2];
        ir_block_reset(b0, 0x3000);
        ir_begin_insn(b0, 0x3000);
        IrValue cnt0 = ir_get(b0, IR_I64, 8);
        IrValue bit = ir_cmp(b0, IR_NE, ir_bin(b0, IR_AND, cnt0, ir_const(b0, IR_I64, 1)), ir_const(b0, IR_I64, 0));
        ir_term_branch(b0, bit, 0x3040, 0x3080);

        ir_block_reset(b1, 0x3040);
        ir_begin_insn(b1, 0x3040);
        IrValue acc1 = ir_get(b1, IR_I64, 16);
        IrValue cnt1 = ir_get(b1, IR_I64, 8);
        ir_put(b1, 16, ir_bin(b1, IR_ADD, acc1, cnt1));
        IrValue vx = ir_get(b1, IR_V128, 64);
        IrValue vy = ir_get(b1, IR_V128, 80);
        ir_put(b1, 64, ir_bin(b1, IR_XOR, vx, vy));
        ir_term_jump(b1, 0x3080);

        ir_block_reset(b2, 0x3080);
        ir_begin_insn(b2, 0x3080);
        IrValue cnt2 = ir_get(b2, IR_I64, 8);
        IrValue ncnt = ir_bin(b2, IR_SUB, cnt2, ir_const(b2, IR_I64, 1));
        ir_put(b2, 8, ncnt);
        IrValue more = ir_cmp(b2, IR_NE, ncnt, ir_const(b2, IR_I64, 0));
        ir_term_branch(b2, more, 0x3000, 0x30c0);

        unsigned char s[STATE] = {0};
        uint64_t icnt = 9, iacc = 3, x0 = 0x1122334455667788ULL, y0 = 0x0102030405060708ULL;
        memcpy(s + 8, &icnt, 8);
        memcpy(s + 16, &iacc, 8);
        memcpy(s + 64, &x0, 8);
        memcpy(s + 80, &y0, 8);
        const int fuels[] = {1, 2, 3, 5, 7, 40};
        for (size_t fi = 0; fi < sizeof fuels / sizeof fuels[0]; ++fi)
            if (check_fixed(list, 3, s, interp, fuels[fi])) return 1;
    }
    // Aggressive AOT v2: Full Diamond If-Then-Else-Join loop (B0 -> B1|B2 -> B3 -> B0, inverted latch).
    {
        IrBlock *b0 = &blocks[0], *b1 = &blocks[1], *b2 = &blocks[2], *b3 = &blocks[3];
        ir_block_reset(b0, 0x4000);
        ir_begin_insn(b0, 0x4000);
        IrValue cnt0 = ir_get(b0, IR_I64, 8);
        IrValue odd = ir_cmp(b0, IR_NE, ir_bin(b0, IR_AND, cnt0, ir_const(b0, IR_I64, 1)), ir_const(b0, IR_I64, 0));
        ir_term_branch(b0, odd, 0x4040, 0x4080);

        ir_block_reset(b1, 0x4040);
        ir_begin_insn(b1, 0x4040);
        ir_put(b1, 16, ir_bin(b1, IR_ADD, ir_get(b1, IR_I64, 16), ir_get(b1, IR_I64, 8)));
        ir_term_jump(b1, 0x40c0);

        ir_block_reset(b2, 0x4080);
        ir_begin_insn(b2, 0x4080);
        ir_put(b2, 16, ir_bin(b2, IR_XOR, ir_get(b2, IR_I64, 16), ir_get(b2, IR_I64, 8)));
        ir_term_jump(b2, 0x40c0);

        ir_block_reset(b3, 0x40c0);
        ir_begin_insn(b3, 0x40c0);
        IrValue ncnt = ir_bin(b3, IR_SUB, ir_get(b3, IR_I64, 8), ir_const(b3, IR_I64, 1));
        ir_put(b3, 8, ncnt);
        IrValue done = ir_cmp(b3, IR_EQ, ncnt, ir_const(b3, IR_I64, 0));
        ir_term_branch(b3, done, 0x4100, 0x4000); // inverted latch

        unsigned char s[STATE] = {0};
        uint64_t icnt = 8, iacc = 11;
        memcpy(s + 8, &icnt, 8);
        memcpy(s + 16, &iacc, 8);
        const int fuels[] = {1, 2, 3, 5, 8, 40};
        for (size_t fi = 0; fi < sizeof fuels / sizeof fuels[0]; ++fi)
            if (check_fixed(list, 4, s, interp, fuels[fi])) return 1;
    }
    // Aggressive AOT v2: Early-Continue loop (B0 -> B0 | B1 -> B0).
    {
        IrBlock *b0 = &blocks[0], *b1 = &blocks[1];
        ir_block_reset(b0, 0x5000);
        ir_begin_insn(b0, 0x5000);
        IrValue cnt0 = ir_bin(b0, IR_SUB, ir_get(b0, IR_I64, 8), ir_const(b0, IR_I64, 1));
        ir_put(b0, 8, cnt0);
        IrValue skip = ir_cmp(b0, IR_NE, ir_bin(b0, IR_AND, cnt0, ir_const(b0, IR_I64, 1)), ir_const(b0, IR_I64, 0));
        ir_term_branch(b0, skip, 0x5000, 0x5040);

        ir_block_reset(b1, 0x5040);
        ir_begin_insn(b1, 0x5040);
        ir_put(b1, 16, ir_bin(b1, IR_ADD, ir_get(b1, IR_I64, 16), ir_get(b1, IR_I64, 8)));
        IrValue more = ir_cmp(b1, IR_NE, ir_get(b1, IR_I64, 8), ir_const(b1, IR_I64, 0));
        ir_term_branch(b1, more, 0x5000, 0x5080);

        unsigned char s[STATE] = {0};
        uint64_t icnt = 10, iacc = 5;
        memcpy(s + 8, &icnt, 8);
        memcpy(s + 16, &iacc, 8);
        const int fuels[] = {1, 2, 3, 5, 30};
        for (size_t fi = 0; fi < sizeof fuels / sizeof fuels[0]; ++fi)
            if (check_fixed(list, 2, s, interp, fuels[fi])) return 1;
    }
    // Aggressive AOT v3: Loop calling an inlined short leaf helper (CALL -> leaf RET -> latch -> OP_LOOP)
    // + cross-block deferred IR_I64 dead-write elimination (offset 40 overwritten by callee before read).
    {
        IrBlock *b0 = &blocks[0], *b1 = &blocks[1], *b2 = &blocks[2];
        // b0 (0x6000): write return address to state[32], dead-write state[40], CALL b1 (0x6040), ret_pc=0x6080
        ir_block_reset(b0, 0x6000);
        ir_begin_insn(b0, 0x6000);
        ir_put(b0, 32, ir_const(b0, IR_I64, 0x6080));
        ir_put(b0, 40, ir_bin(b0, IR_ADD, ir_get(b0, IR_I64, 8), ir_const(b0, IR_I64, 99)));
        ir_put(b0, 48, ir_bin(b0, IR_ADD, ir_get(b0, IR_I64, 8), ir_const(b0, IR_I64, 1)));
        ir_term_jump(b0, 0x6040);
        b0->term.hint = IR_HINT_CALL;
        b0->term.pc_false = 0x6080;

        // b1 (0x6040): leaf helper — overwrites dead state[40], reads state[48], updates acc[16], RET via state[32]
        ir_block_reset(b1, 0x6040);
        ir_begin_insn(b1, 0x6040);
        ir_put(b1, 40, ir_const(b1, IR_I64, 0xdead));
        ir_put(b1, 16, ir_bin(b1, IR_ADD, ir_get(b1, IR_I64, 16), ir_get(b1, IR_I64, 48)));
        ir_term_jump_ind(b1, ir_get(b1, IR_I64, 32), IR_HINT_RETURN);

        // b2 (0x6080): caller continuation + loop latch back to 0x6000
        ir_block_reset(b2, 0x6080);
        ir_begin_insn(b2, 0x6080);
        IrValue ncnt = ir_bin(b2, IR_SUB, ir_get(b2, IR_I64, 8), ir_const(b2, IR_I64, 1));
        ir_put(b2, 8, ncnt);
        IrValue more = ir_cmp(b2, IR_NE, ncnt, ir_const(b2, IR_I64, 0));
        ir_term_branch(b2, more, 0x6000, 0x60c0);

        unsigned char s[STATE] = {0};
        uint64_t icnt = 6, iacc = 10;
        memcpy(s + 8, &icnt, 8);
        memcpy(s + 16, &iacc, 8);
        const int fuels[] = {1, 2, 3, 4, 7, 30};
        for (size_t fi = 0; fi < sizeof fuels / sizeof fuels[0]; ++fi)
            if (check_fixed(list, 3, s, interp, fuels[fi])) return 1;
    }
    return 0;
}

// Cross the public table in both directions. One module passes a hot state
// slot privately, the other uses the public ABI throughout. The final indirect
// return misses the cache, and shorter runs exhaust fuel on each boundary.
static int check_fragment_calls(IrBlock *blocks, const IrBlock *const *list, IrInterp *interp) {
    for (unsigned i = 0; i < 4; ++i) {
        IrBlock *b = &blocks[i];
        ir_block_reset(b, 0x1000 + 0x40 * i);
        ir_begin_insn(b, b->pc);
        IrValue old = ir_get(b, IR_I64, 8);
        ir_put(b, 8, ir_bin(b, IR_ADD, old, ir_const(b, IR_I64, 1u << i)));
        if (i == 0) {
            ir_term_jump(b, 0x1080);
            b->term.hint = IR_HINT_CALL;
            b->term.pc_false = 0x1040;
        } else if (i == 2) {
            ir_term_jump_ind(b, ir_const(b, IR_I64, 0x10c0), IR_HINT_NONE);
        } else {
            ir_term_jump_ind(b, ir_const(b, IR_I64, i == 3 ? 0x1040 : 0x2000), IR_HINT_RETURN);
        }
    }
    // Modes 4 to 7: detached modules (the live JIT's, refactor/39-aot.md section 10.14), whose
    // blocks the runner copies into the table and which go to the other module through the gate.
    for (unsigned mode = 0; mode < 8; ++mode) {
        for (unsigned i = 0; i < 2; ++i) {
            uint32_t flags = mode & 1 ? IR_WASM_F_CROSS_TAIL : 0;
            if (i == ((mode >> 1) & 1)) flags |= IR_WASM_F_COMPACT;
            if (mode & 4) flags |= IR_WASM_F_DETACHED;
            unsigned char *module = NULL;
            size_t size = 0;
            const char *why = NULL;
            if (ir_wasm_module_flags(list + 2 * i, 2, flags, &module, &size, &why)) {
                fprintf(stderr, "Wasm fragment refused: %s\n", why);
                return 1;
            }
            int failed = instantiate(module, (uint32_t)size, table_base + 2 * i, 2);
            free(module);
            if (failed) return 1;
        }
        for (int fuel = 1; fuel <= 5; ++fuel) {
            unsigned char a[STATE] = {0}, b[STATE] = {0};
            Outcome expected, actual;
            run_interp(list, 4, 0, fuel, a, interp, &expected);
            run_wasm(list, 4, 0, fuel, b, &actual);
            if (exit_differs(&expected.exit, &actual.exit) || expected.fuel != actual.fuel ||
                memcmp(a, b, STATE) || context->cross_depth) {
                fprintf(stderr, "Wasm fragment call mismatch (mode %u, fuel %d)\n", mode, fuel);
                return 1;
            }
        }
    }
    return 0;
}

// A scratch-only helper can change the next GET in the same instruction.
// Compare an unoptimized interpreter against Wasm for CALL and both CALL_IF outcomes.
static int check_scratch_forwarding(IrBlock *orig, IrBlock *opt, IrInterp *interp) {
    const IrBlock *a[] = {orig}, *b[] = {opt};
    unsigned char state[STATE] = {0};
    unsigned refused = stats_refused;
    // Also check address reuse across helpers. The second access must
    // follow the new address even if the first address is still cached.
    window_a[7] = 7;
    window_a[42] = 42;
    for (int mode = 0; mode < 3; ++mode) {
        for (int optimized = 0; optimized < 2; ++optimized) {
            IrBlock *block = optimized ? opt : orig;
            ir_block_reset(block, 0x1000);
            ir_begin_insn(block, block->pc);
            ir_put(block, SCRATCH, ir_const(block, IR_I64, 7));
            ir_load(block, IR_I8, ir_get(block, IR_I64, SCRATCH), 0);
            IrValue value = ir_const(block, IR_I64, 42);
            if (mode == 0)
                ir_call(block, &scratch_helper, IR_I64, value, IR_NONE, IR_NONE);
            else
                ir_call_if(block, ir_const(block, IR_I32, mode == 1), &scratch_helper, IR_I64, value, IR_NONE);
            IrValue addr = ir_get(block, IR_I64, SCRATCH);
            IrValue byte = ir_load(block, IR_I8, addr, 0);
            ir_put(block, 8, addr);
            ir_put(block, 16, byte);
            ir_term_jump(block, 0x2000);
            if (optimized) ir_optimize(block);
            char why[160];
            if (ir_check(block, why, sizeof why)) {
                fprintf(stderr, "scratch forwarding test malformed: %s\n", why);
                return 1;
            }
        }
        if (compare_at(a, b, 1, state, STATE, STATE, interp, 0, 1, 0, NULL) || refused != stats_refused) return 1;
    }
    window_a[7] = window_a[42] = 0;
    return 0;
}

// Blocks of both modes, in modules of one each, that jump into the other mode (IrTerm.no_chain) as well
// as into their own.
static int mode_case(IrBlock *orig, IrBlock *opt, const IrBlock *const *orig_list, const uint64_t *pcs, IrInterp *interp) {
    unsigned n = 2 + rn(MAX_BLOCKS - 1), split = 1 + rn(n - 1);
    uint64_t saved_rng = rng;
    for (unsigned copy = 0; copy < 2; ++copy) {
        rng = saved_rng;
        for (unsigned i = 0; i < n; ++i) {
            IrBlock *b = copy ? &opt[i] : &orig[i];
            unsigned base = i < split ? 0 : split;
            cfg_block(b, pcs + base, base ? n - split : split, i - base, base != 0);
            if (rn(3)) continue;
            unsigned to = rn(n), or_to = rn(n);
            IrValue taken = ir_bin(b, IR_AND, ir_get(b, IR_I32, 8), ir_const(b, IR_I32, 1));
            b->term = (IrTerm){0};
            ir_term_jump_ind(b, ir_select(b, taken, ir_const(b, IR_I64, pcs[to]), ir_const(b, IR_I64, pcs[or_to])),
                             (IrJumpHint)rn(3));
            b->term.cond = ir_select(b, taken, ir_const(b, IR_I32, to >= split), ir_const(b, IR_I32, or_to >= split));
            b->term.no_chain = 1;
            char why[200];
            if (ir_check(b, why, sizeof why)) return fprintf(stderr, "a block of two modes: %s\n", why), 1;
        }
    }
    if (rn(2) == 0)
        for (unsigned i = 0; i < n; ++i) ir_optimize(&opt[i]);
    unsigned char state[STATE];
    for (unsigned i = 0; i < STATE; ++i) state[i] = (unsigned char)rnd();
    random_window();
    IrBlock *each[MAX_BLOCKS];
    for (unsigned i = 0; i < n; ++i) each[i] = &opt[i];
    modes = 1;
    int differs = compare_apart(orig_list, each, n, state, STATE, STATE, interp, rn(n));
    modes = 0;
    return differs;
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
    memset(window_a, 0, WINDOW);
    if (check_scratch_forwarding(orig, opt, &interp)) return 1;
    if (check_interp_path(opt, &interp)) return 1;
    if (check_fragment_calls(opt, opt_list, &interp)) return 1;
    if (check_chain_size(opt, opt_list, &interp)) return 1;
    if (check_boundary_state(opt, opt_list, &interp)) return 1;
    if (check_edge_paths(opt, opt_list, &interp)) {
        fprintf(stderr, "Wasm path training or specialization failed\n");
        return 1;
    }
    if (check_cold_recovery(orig, opt, &interp)) return 1;
    if (check_fault_flags(opt, opt_list, &interp)) return 1;
    for (unsigned c = 0; c < count; ++c) {
        unsigned n = 2 + rn(MAX_BLOCKS - 1);
        uint64_t pcs[MAX_BLOCKS];
        for (unsigned i = 0; i < MAX_BLOCKS; ++i) pcs[i] = 0x1000 + 0x20 * i;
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
        // Rebuild identical blocks into `opt[]` and optionally optimize them as in the JIT.
        rng = saved_rng;
        for (unsigned i = 0; i < n; ++i) cfg_block(&opt[i], pcs, n, i, compat);
        if (rn(2) == 0)
            for (unsigned i = 0; i < n; ++i) ir_optimize(&opt[i]);
        unsigned char state[STATE];
        for (unsigned i = 0; i < STATE; ++i) state[i] = (unsigned char)rnd();
        random_window();
        if (compare_pair(orig_list, opt_list, n, state, STATE, STATE, &interp)) return 1;
        IrBlock *each[MAX_BLOCKS];
        for (unsigned i = 0; i < n; ++i) each[i] = &opt[i];
        if (compare_apart(orig_list, each, n, state, STATE, STATE, &interp, rn(n))) return 1;
        if (c % 2 == 0 && mode_case(orig, opt, orig_list, pcs, &interp)) return 1;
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
        give_pages(rn(4) == 0);
        interp.tlb_window = NULL;
        if (compare(list, n, state, STATE, STATE, &interp)) return 1;
        give_pages(0);
        interp.tlb_window = NULL;
        IrBlock *each[MAX_BLOCKS];
        for (unsigned i = 0; i < n; ++i) each[i] = &blocks[i];
        if (compare_apart(list, each, n, state, STATE, STATE, &interp, rn(n))) return 1;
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

// One lifted instruction followed by a direct jump. Count calls only on
// the generated side so an unconditional fallback can't pass as SIMD.
static size_t sse_fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    if (pc < 0x1000 || pc >= 0x1008) return 0;
    size_t n = 0x1008 - pc;
    if (n > max) n = max;
    memcpy(buf, (unsigned char *)ctx + (pc - 0x1000), n);
    return n;
}

static int check_sse(IrBlock *b, IrInterp *interp, const X86CpuEnv *env, const X86LiftOptions *options) {
    static const struct {
        unsigned char op, prefix, rm, fallback;
        uint32_t mx;
        uint64_t left, right;
    } cases[] = {
        // The last packed lane decides the guard. Other lanes include signed zero.
        {0x58, 0, 0xc1, 0, 0x1fa0, 0x3f800000, 0x33800000}, // ADDPS, sticky PE
        {0x5c, 0, 0xc0, 0, 0x9fe0, 0x40000000, 0},          // SUBPS, alias and FTZ/DAZ
        {0x59, 0, 0x00, 0, 0x1fa0, 0x40000000, 0x40400000}, // MULPS [rax]
        {0x5e, 0, 0xc1, 0, 0x1fa0, 0x3f800000, 0x40400000}, // DIVPS
        {0x58, 0xf3, 0xc1, 0, 0x1fa0, 0x7f800001, 1},       // ADDSS ignores high lanes
        {0xc6, 0, 0xc1, 0, 0x1f80, 0xff800001, 0x7fc00001}, // SHUFPS, preserve bits
        {0x58, 0, 0xc1, 1, 0x1f80, 0x3f800000, 0x33800000}, // new PE
        {0x58, 0, 0xc1, 1, 0x5fa0, 0x3f800000, 0x33800000}, // round up
        {0x58, 0, 0xc1, 1, 0x1fa0, 0x7f800001, 0xffc01234}, // NaN payload
        {0x5c, 0, 0xc1, 1, 0x9fe0, 0x3f800000, 1},          // DAZ
        {0x59, 0, 0xc1, 1, 0x9fa0, 0x00800000, 0x3f000000}, // FTZ
        {0x59, 0, 0xc1, 1, 0x1fa0, 0x00800000, 0x00800000}, // underflow to zero
        {0x59, 0, 0xc1, 1, 0x1fa0, 0x7f7fffff, 0x40000000}, // overflow
        {0x5e, 0, 0xc1, 1, 0x1fa0, 0x3f800000, 0},          // division by zero
        {0x58, 0x66, 0xc1, 0, 0x1fa0, 0x4000000000000000, 0x3ff0000000000000}, // ADDPD
        {0x5c, 0x66, 0xc1, 0, 0x1fa0, 0x4000000000000000, 0x4000000000000000},
        {0x59, 0x66, 0xc1, 0, 0x1fa0, 0x4000000000000000, 0x8000000000000000},
        {0x5e, 0x66, 0xc1, 0, 0x1fa0, 0x4000000000000000, 0x4008000000000000},
        {0x59, 0xf2, 0xc1, 0, 0x1fa0, 0x7ff0000000000001, 1}, // MULSD preserves high lane
        {0x59, 0x66, 0xc1, 1, 0x1fa0, 0x0010000000000000, 0x0010000000000000},
        {0x5e, 0x66, 0xc1, 1, 0x1fa0, 0x3ff0000000000000, 0},
        {0x58, 0x66, 0xc1, 1, 0x1fa0, 0x7ff0000000000001, 0xfff8000000001234},
        {0x58, 0, 0xc1, 1, 0x1fa0, 0x3f800000, 1}, // denormal operand flag
        {0x58, 0, 0xc1, 1, 0x1f20, 0x3f800000, 0x33800000}, // unmasked exception
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        unsigned char bytes[8] = {0};
        unsigned n = 0;
        if (cases[i].prefix) bytes[n++] = cases[i].prefix;
        bytes[n++] = 0x0f;
        bytes[n++] = cases[i].op;
        bytes[n++] = cases[i].rm;
        if (cases[i].op == 0xc6) bytes[n++] = 0x1b;
        bytes[n] = 0xeb;
        X86LiftSource src = {bytes, sse_fetch};
        X86LiftOptions opt = *options;
        opt.inline_float = 0; // the live JIT sees scalar helper calls too
        if (x86_lift_block(b, 0x1000, &src, &opt)) return 1;
        ir_optimize(b);
        X86CpuState s;
        x86_cpu_state_init(&s, env);
        uint32_t a[] = {0x3f800000, 0x80000000, 0x40400000, (uint32_t)cases[i].left};
        uint32_t r[] = {0x40000000, 0x3f800000, 0xbf800000, (uint32_t)cases[i].right};
        uint64_t ad[] = {0x4000000000000000, cases[i].left}, rd[] = {0x4008000000000000, cases[i].right};
        int d = cases[i].prefix == 0x66 || cases[i].prefix == 0xf2;
        memcpy(s.fx + X86_FX_MXCSR, &cases[i].mx, 4);
        memcpy(s.fx + X86_FX_XMM, d ? (void *)ad : (void *)a, 16);
        memcpy(s.fx + X86_FX_XMM + 16, d ? (void *)rd : (void *)r, 16);
        s.gpr[0] = 0x200;
        memcpy(window_a + 0x200, s.fx + X86_FX_XMM + 16, 16);
        s.rip = b->pc;
        const IrBlock *list[] = {b};
        unsigned refused = stats_refused;
        sse_calls = 0;
        if (compare_at(list, list, 1, (const unsigned char *)&s, sizeof s, offsetof(X86CpuState, xtmp),
                       interp, 0, 2, 0, NULL) || refused != stats_refused || sse_calls != cases[i].fallback) {
            fprintf(stderr, "SSE case %zu, helper calls %u (expected %u)\n", i, sse_calls, cases[i].fallback);
            return 1;
        }
    }
    return 0;
}

// Compare the whole state, including the returned RFLAGS or GPR mask.
// The branch ends the block before any subsequent instruction can hide it.
static int check_sse_select(IrBlock *b, IrInterp *interp, const X86CpuEnv *env, const X86LiftOptions *options) {
    static const struct {
        unsigned char bytes[8], fallback;
        uint32_t mx;
        uint64_t a, b;
    } cases[] = {
        // Signed zeros must select the second operand in both directions.
        {{0x0f, 0x5d, 0xc1, 0xeb}, 0, 0x1f80, 0, 0x80000000},
        {{0x66, 0x0f, 0x5f, 0xc1, 0xeb}, 0, 0x1f80, 0x8000000000000000, 0},
        {{0xf3, 0x0f, 0x5f, 0xc1, 0xeb}, 0, 0x1f80, 0x7f8000013f800000, 0x40000000},
        {{0x0f, 0x5d, 0xc1, 0xeb}, 1, 0x1f80, 0x7fc01234, 0x7f800001},
        {{0x0f, 0x5f, 0xc1, 0xeb}, 1, 0x1fc0, 1, 0x80000000},
        {{0x0f, 0x2e, 0xc1, 0xeb}, 0, 0x1f80, 0xbf800000, 0x3f800000},
        {{0x0f, 0x2f, 0xc1, 0xeb}, 0, 0x1f80, 0x80000000, 0},
        {{0x66, 0x0f, 0x2f, 0xc1, 0xeb}, 0, 0x1f80, 0x7ff0000000000000, 0},
        {{0x0f, 0x2f, 0xc1, 0xeb}, 1, 0x1f80, 0x7fc01234, 0},
        {{0x0f, 0x2e, 0xc1, 0xeb}, 1, 0x1f80, 0x7fc01234, 0},
        {{0x66, 0x0f, 0x2e, 0xc1, 0xeb}, 1, 0x1f80, 0x7ff0000000000001, 0},
        {{0x0f, 0xc2, 0xc1, 3, 0xeb}, 1, 0x1f80, 0x7fc01234, 0},
        {{0x66, 0x0f, 0xc2, 0xc1, 1, 0xeb}, 1, 0x1f80, 1, 0},
        {{0x66, 0x0f, 0xc6, 0xc1, 1, 0xeb}, 0, 0x1f80, 1, 0x7ff0000000000001},
        {{0x66, 0x0f, 0x3a, 0x21, 0xc1, 0xe2, 0xeb}, 0, 0x1f80, 1, 2},
        {{0x66, 0x0f, 0x3a, 0x21, 0x00, 0xd4, 0xeb}, 0, 0x1f80, 1, 2},
        {{0x66, 0x0f, 0x3a, 0x0c, 0xc1, 5, 0xeb}, 0, 0x1f80, 1, 2},
        {{0x66, 0x0f, 0x38, 0x14, 0xc1, 0xeb}, 0, 0x1f80, 0x80000000, 2},
        {{0x0f, 0x50, 0xc1, 0xeb}, 0, 0x1f80, 1, 0xff800001},
        {{0x66, 0x0f, 0x50, 0xc1, 0xeb}, 0, 0x1f80, 1, 0x8000000000000000},
        {{0x66, 0x0f, 0x38, 0, 0xc1, 0xeb}, 0, 0x1f80, 0x0001020304050607, 0x807f4010},
        {{0x66, 0x0f, 0x3a, 0x0f, 0xc1, 23, 0xeb}, 0, 0x1f80, 1, 2},
        {{0xf3, 0x0f, 0x12, 0xc1, 0xeb}, 0, 0x1f80, 1, 2},
        {{0xf3, 0x0f, 0x16, 0xc1, 0xeb}, 0, 0x1f80, 1, 0x8000000000000001},
        {{0xf2, 0x0f, 0x12, 0xc1, 0xeb}, 0, 0x1f80, 1, 2},
        {{0x66, 0x0f, 0x3a, 0x22, 0xc0, 2, 0xeb}, 0, 0x1f80, 1, 2},
        // SQRT uses only the source. Check -0, an ignored NaN, and sticky PE.
        {{0x0f, 0x51, 0xc1, 0xeb}, 0, 0x1fa0, 1, 0x8000000040000000},
        {{0xf3, 0x0f, 0x51, 0xc1, 0xeb}, 0, 0x1fa0, 1, 0x7f80000140000000},
        {{0x66, 0x0f, 0x51, 0xc1, 0xeb}, 0, 0x1fa0, 1, 0x4000000000000000},
        {{0xf2, 0x0f, 0x51, 0xc1, 0xeb}, 1, 0x1fa0, 1, 0xbff0000000000000},
        {{0x0f, 0x51, 0xc1, 0xeb}, 1, 0x1fa0, 1, 1},
        {{0x0f, 0x51, 0xc1, 0xeb}, 1, 0x1f80, 1, 0x40000000},
        // Masked input NaNs are ignored. Masked output still raises exceptions.
        {{0x66, 0x0f, 0x3a, 0x40, 0xc1, 0xe5, 0xeb}, 0, 0x1fa0, 0x400000007f800001, 0x4040000000000001},
        {{0x66, 0x0f, 0x3a, 0x41, 0x00, 0x32, 0xeb}, 0, 0x1fa0, 0x4000000000000000, 0x3ff0000000000000},
        {{0x66, 0x0f, 0x3a, 0x40, 0xc0, 0xff, 0xeb}, 0, 0x1fa0, 0x3f800000, 0},
        {{0x66, 0x0f, 0x3a, 0x40, 0xc1, 0x10, 0xeb}, 1, 0x1fa0, 0x7f800001, 0x40000000},
        {{0x66, 0x0f, 0x3a, 0x40, 0xc1, 0xff, 0xeb}, 1, 0x9fe0, 0x00800000, 0x00800000},
        {{0x66, 0x0f, 0x3a, 0x40, 0xc1, 0xff, 0xeb}, 1, 0x1fa0, 0x7f7fffff7f7fffff, 0x3f8000003f800000},
        // GPR, packed and scalar conversions including saturation and rounding boundaries.
        {{0xf3, 0x0f, 0x2a, 0xc0, 0xeb}, 0, 0x1f80, 1, 2},
        {{0xf2, 0x48, 0x0f, 0x2a, 0x00, 0xeb}, 0, 0x1fa0, 1, 0x8000000000000001},
        {{0xf3, 0x0f, 0x2a, 0x00, 0xeb}, 1, 0x5fa0, 1, 0x01000001},
        {{0x0f, 0x5b, 0xc1, 0xeb}, 0, 0x1fa0, 0, 0x0100000180000000},
        {{0xf3, 0x0f, 0xe6, 0xc1, 0xeb}, 0, 0x1f80, 0, 0x0100000180000000},
        {{0x0f, 0x5a, 0xc1, 0xeb}, 0, 0x1f80, 1, 0x800000003f800000},
        {{0xf3, 0x0f, 0x5a, 0xc1, 0xeb}, 1, 0x1fa0, 1, 0x7fc01234},
        {{0x66, 0x0f, 0x5a, 0xc1, 0xeb}, 0, 0x1fa0, 1, 0x3ff0000000000001},
        {{0xf2, 0x0f, 0x5a, 0xc1, 0xeb}, 1, 0x1fa0, 1, 0x0010000000000000},
        {{0x66, 0x0f, 0x5b, 0xc1, 0xeb}, 0, 0x1fa0, 0, 0x40200000bfc00000},
        {{0xf3, 0x0f, 0x5b, 0xc1, 0xeb}, 1, 0x1fa0, 0, 0x4f000000},
        {{0xf2, 0x0f, 0xe6, 0xc1, 0xeb}, 1, 0x1fa0, 0, 0x41dfffffffe00000},
        {{0x66, 0x0f, 0xe6, 0xc1, 0xeb}, 0, 0x1fa0, 0, 0x41dfffffffe00000},
        {{0xf2, 0x48, 0x0f, 0x2d, 0xc1, 0xeb}, 0, 0x1fa0, 0, 0xc00c000000000000},
        {{0xf3, 0x0f, 0x2c, 0xc1, 0xeb}, 0, 0x1fa0, 0, 0xbfc00000},
        {{0xf2, 0x48, 0x0f, 0x2c, 0xc1, 0xeb}, 1, 0x1fa0, 0, 0x43e0000000000000},
    };
    unsigned fixed = sizeof cases / sizeof cases[0];
    for (unsigned i = 0; i < fixed + 8; ++i) {
        unsigned char bytes[8] = {0x0f, 0xc2, 0xc1, (unsigned char)(i - fixed), 0xeb};
        if (i < fixed) memcpy(bytes, cases[i].bytes, sizeof bytes);
        X86LiftSource src = {bytes, sse_fetch};
        X86LiftOptions opt = *options;
        opt.inline_float = 0;
        if (x86_lift_block(b, 0x1000, &src, &opt)) return 1;
        ir_optimize(b);
        X86CpuState s;
        x86_cpu_state_init(&s, env);
        uint64_t data[] = {i < fixed ? cases[i].a : 0x3f80000040000000, 0xbff0000000000000,
                           i < fixed ? cases[i].b : 0x3f8000003f800000, 0x4000000000000000};
        if (i < fixed) memcpy(s.fx + X86_FX_MXCSR, &cases[i].mx, 4);
        memcpy(s.fx + X86_FX_XMM, data, sizeof data);
        s.gpr[0] = 0x200;
        memcpy(window_a + 0x200, data + 2, 16);
        s.rip = b->pc;
        const IrBlock *list[] = {b};
        unsigned refused = stats_refused;
        sse_calls = 0;
        if (compare_at(list, list, 1, (const unsigned char *)&s, sizeof s, offsetof(X86CpuState, xtmp),
                       interp, 0, 2, 0, NULL) || refused != stats_refused || sse_calls != (i < fixed ? cases[i].fallback : 0)) {
            fprintf(stderr, "SSE SIMD case %u, helper calls %u\n", i, sse_calls);
            return 1;
        }
    }
    return 0;
}

// Code of random x86-64-v3-crypto instructions, each a place a block may start at: VEX ones of
// every map with random L, W, vvvv, registers, ModRM, SIB, displacement and immediate (encodings
// that are #UD among them), and the legacy-encoded ones v3 adds.
enum { VEX_TEXT = 1 << 16, VEX_TEXT_ADDR = 0x400000 };
static uint64_t vex_starts[VEX_TEXT / 2];
static unsigned vex_nstarts;

static size_t buf_fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    const unsigned char *p = ctx;
    if (pc != 0 || max == 0) return 0;
    size_t n = max < 15 ? max : 15;
    memcpy(buf, p, n);
    return n;
}

// Whether the instruction in `p` (15 bytes) lifts to something but #UD under `options`.
static int vex_lifts(const unsigned char *p, const X86LiftOptions *options) {
    static IrBlock b;
    static int ready;
    if (!ready) ir_block_init(&b, &x86_ir_guest), ready = 1;
    X86LiftOptions one = *options;
    one.max_insns = 1, one.superblock = 0;
    X86LiftSource src = {(void *)p, buf_fetch};
    if (x86_lift_block(&b, 0, &src, &one)) return 0;
    return !(b.term.kind == IR_TERM_TRAP && b.term.insn == 0);
}

// `x87`: mostly x87 instructions, with a few of those between them.
static void vex_text(const X86LiftOptions *options, int x87) {
    static const unsigned char map1[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d,
                                         0x2e, 0x2f, 0x50, 0x51, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d,
                                         0x5e, 0x5f, 0x60, 0x64, 0x66, 0x67, 0x6b, 0x6c, 0x6e, 0x6f, 0x70, 0x71, 0x72, 0x73,
                                         0x74, 0x77, 0x7c, 0x7e, 0x7f, 0xae, 0xc2, 0xc4, 0xc5, 0xc6, 0xd0, 0xd1, 0xd4, 0xd5,
                                         0xd6, 0xd7, 0xda, 0xdb, 0xe0, 0xe2, 0xe4, 0xe6, 0xe7, 0xeb, 0xef, 0xf0, 0xf1, 0xf4,
                                         0xf6, 0xf7, 0xf8, 0xfe};
    static const unsigned char map2[] = {0x00, 0x04, 0x08, 0x0b, 0x0c, 0x0d, 0x0e, 0x13, 0x16, 0x17, 0x18, 0x19, 0x1a,
                                         0x1c, 0x20, 0x25, 0x28, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x36, 0x37, 0x39,
                                         0x40, 0x45, 0x46, 0x47, 0x58, 0x59, 0x5a, 0x78, 0x79, 0x8c, 0x8e, 0x90, 0x91,
                                         0x92, 0x93, 0x96, 0x99, 0x9a, 0x9f, 0xa6, 0xa9, 0xab, 0xad, 0xb6, 0xb8, 0xbb,
                                         0xbe, 0xdb, 0xdc, 0xdd, 0xde, 0xdf, 0xf2, 0xf3, 0xf5, 0xf6, 0xf7};
    static const unsigned char map3[] = {0x00, 0x01, 0x02, 0x04, 0x05, 0x06, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e,
                                         0x0f, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1d, 0x20, 0x21, 0x22, 0x38, 0x39,
                                         0x40, 0x41, 0x42, 0x44, 0x46, 0x4a, 0x4b, 0x4c, 0xdf, 0xf0};
    // legacy: LZCNT, TZCNT, MOVBE, AESENC, PCLMULQDQ, XSAVE, XRSTOR, XSAVEOPT, MASKMOVDQU
    static const unsigned char legacy[][5] = {{0xf3, 0x0f, 0xbd}, {0xf3, 0x0f, 0xbc}, {0x0f, 0x38, 0xf0}, {0x0f, 0x38, 0xf1},
                                              {0x66, 0x0f, 0x38, 0xdc}, {0x66, 0x0f, 0x3a, 0x44}, {0x0f, 0xae, 0x20 | 0x80},
                                              {0x0f, 0xae, 0x28 | 0x80}, {0x0f, 0xae, 0x30 | 0x80}, {0x66, 0x0f, 0xf7}};
    text = malloc(VEX_TEXT);
    text_addr = VEX_TEXT_ADDR;
    size_t at = 0;
    vex_nstarts = 0;
    while (at + 32 < VEX_TEXT) {
        unsigned char p[24];
        size_t n = 0;
        if (x87 && rn(8)) {
            static const unsigned char usual[] = {0xd8, 0xd9, 0xdc, 0xdd, 0xde}; // of doubles and singles
            p[n++] = rn(2) ? usual[rn(sizeof usual)] : (unsigned char)(0xd8 + rn(8));
            if (rn(5) < 3) p[n++] = (unsigned char)(0xc0 | rn(8) << 3 | rn(rn(2) ? 2 : 8));
            else p[n++] = (unsigned char)(0x40 | rn(8) << 3 | (rn(8) | 1)), p[n++] = (unsigned char)rn(128);
        } else if (rn(8) == 0) {
            unsigned k = rn(sizeof legacy / sizeof legacy[0]);
            for (unsigned i = 0; i < 5 && legacy[k][i]; ++i) p[n++] = legacy[k][i];
            if (legacy[k][1] == 0xae) { // XSAVE and the like: the ModRM is in the template, memory through rbx
                p[n - 1] = (unsigned char)((p[n - 1] & 0x38) | 0x80 | 3);
                for (int i = 0; i < 4; ++i) p[n++] = (unsigned char)(rn(2) ? 0 : rnd());
            }
        } else {
            unsigned map = 1 + rn(3), op = map == 1 ? map1[rn(sizeof map1)] : map == 2 ? map2[rn(sizeof map2)] : map3[rn(sizeof map3)];
            unsigned pp = map == 1 ? rn(4) : rn(8) == 0 ? rn(4) : 1;
            if (map == 2 && op >= 0xf2) pp = rn(4);
            if (map == 3 && op == 0xf0) pp = 3;
            unsigned w = rn(2), l = rn(2), v = rn(4) ? 0 : rn(16); // vvvv unused (1111b) most of the time
            if (map == 2 && op >= 0xf2) l = 0;                    // BMI: L1 is #UD
            p[n++] = 0xc4;
            p[n++] = (unsigned char)(rnd() & 0xe0) | (unsigned char)map;
            p[n++] = (unsigned char)(w << 7 | (~v & 15) << 3 | l << 2 | pp);
            p[n++] = (unsigned char)op;
            // Register forms half the time; memory forms mostly through one base register and a
            // small displacement (the registers point into the window), so that blocks run on.
            unsigned m = rn(4);
            if (m < 2) p[n++] = (unsigned char)(0xc0 | rn(64));
            else if (m == 2) p[n++] = (unsigned char)(0x40 | rn(8) << 3 | (rn(8) | 1)), p[n++] = (unsigned char)rn(128);
        }
        while (n < sizeof p) p[n++] = (unsigned char)rnd();
        X86Decoded d;
        if (x86_decode(p, 15, &d) != 0) continue;
        if (rn(64) && !vex_lifts(p, options)) continue; // a few #UD, not one in every block
        memcpy(text + at, p, d.len);
        vex_starts[vex_nstarts++] = text_addr + at;
        at += d.len;
    }
    text_size = at;
}

static int run_x86_cases(unsigned count, const char *path, int x87) {
    int vex = path == NULL;
    if (!vex && load_text(path)) {
        fprintf(stderr, "cannot read the code of %s\n", path);
        return 1;
    }
    guest = &x86_ir_guest;
    static GuestCpuModel model, host;
    static GuestIsaPolicy policy;
    static X86CpuEnv env;
    if (guest_cpu_model_init(&model, GUEST_X86_64, vex ? GUEST_CPU_X86_64_V3_CRYPTO : GUEST_CPU_X86_64_V2, NULL, NULL)) return 1;
    host = model;
    guest_isa_policy_init(&policy, &model, &host, &x86_isa_translator);
    env.cpu = &model;
    X86LiftSource src = {NULL, fetch};
    X86LiftOptions options = {.policy = &policy, .inline_float = 1, .may_retry = 1}; // as vmia-aot-build lifts
    if (vex) vex_text(&options, x87);
    IrBlock blocks[MAX_BLOCKS];
    const IrBlock *list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_init(&blocks[i], &x86_ir_guest), list[i] = &blocks[i];
    IrInterp interp;
    ir_interp_init(&interp);
    if (check_sse(blocks, &interp, &env, &options)) return 1;
    if (check_sse_select(blocks, &interp, &env, &options)) return 1;
    for (unsigned c = 0; c < count; ++c) {
        // The blocks from one place on, as its branches go.
        uint64_t todo[4 * MAX_BLOCKS];
        unsigned ntodo = 0, n = 0;
        todo[ntodo++] = vex ? vex_starts[rn(vex_nstarts)] : code_place();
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
        if (vex) {
            for (int i = 0; i < 16 * 16; ++i) s.ymmh[i / 16][i % 16] = (unsigned char)rnd();
            uint32_t mx = 0x1f80 | (uint32_t)rn(4) << 13 | (rn(2) ? 0x8040u : 0);
            memcpy(s.fx + X86_FX_MXCSR, &mx, 4);
            for (int r = 0; r < 16; ++r)
                if (r != 4 && rn(4)) s.gpr[r] = 0x100 + rn(WINDOW - 0x1200); // bases of the memory forms
            s.gpr[0] = rn(8), s.gpr[2] = 0; // XSAVE's RFBM
        }
        if (rn(2)) { // some x87 registers in use
            unsigned char *st = s.fx + X86_FX_ST;
            for (int i = 0; i < 8 * 16; ++i) st[i] = (unsigned char)rnd();
            s.fx[4] = (unsigned char)rnd(); // the abridged tag word
            uint16_t top = (uint16_t)(rn(8) << 11);
            if (x87) { // rounded to 53 digits or to 24, with doubles in the registers (x87.h, "Values")
                static const uint16_t controls[] = {0x27f, 0x27f, 0x7f, 0x37f, 0xe7f, 0x23f};
                uint16_t control = controls[rn(6)];
                memcpy(s.fx + X86_FX_FCW, &control, 2);
                top |= 0x20;
                s.fx[4] |= (unsigned char)rnd();
            }
            memcpy(s.fx + X86_FX_FSW, &top, 2);
            x86_x87_normalize(s.fx);
            for (int i = 0; x87 && i < 8; ++i) {
                if (rn(8) == 0) continue;
                uint64_t v[2] = {(rnd() & ~(UINT64_C(0x7ff) << 52)) | (uint64_t)(1023 - 40 + rn(80)) << 52, X86_X87_TAG_DOUBLE};
                if (rn(2)) v[0] &= ~UINT64_C(0x1fffffff); // a single's digits
                memcpy(st + 16 * i, v, 16);
            }
        }
        s.fs_base = rn(WINDOW), s.gs_base = rn(WINDOW); // thread pointers into the window
        s.rip = blocks[0].pc;
        random_window();
        give_pages(rn(4) == 0);
        interp.tlb_window = NULL;
        if (compare(list, n, (const unsigned char *)&s, sizeof s, offsetof(X86CpuState, xtmp), &interp)) return 1;
        give_pages(0);
        interp.tlb_window = NULL;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&blocks[i]);
    ir_interp_destroy(&interp);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4 || (strcmp(argv[1], "ir") && strcmp(argv[1], "cfg") && strcmp(argv[1], "x86") && strcmp(argv[1], "vex") &&
                     strcmp(argv[1], "x87")) ||
        (!strcmp(argv[1], "x86") && argc < 5)) {
        fprintf(stderr, "usage: ir_wasm_diff ir|cfg|vex|x87 SEED COUNT | x86 SEED COUNT FILE\n");
        return 2;
    }
    rng = strtoull(argv[2], NULL, 0) * 0x9e3779b97f4a7c15u + 1;
    unsigned count = (unsigned)strtoul(argv[3], NULL, 0);
    window_a = aligned_alloc(16, WINDOW);
    window_b = aligned_alloc(16, WINDOW);
    for (unsigned i = 0; i < 2; ++i) jumps[i] = malloc(ir_wasm_jump_cells(JUMP_SLOTS - 1) * sizeof *jumps[i]);
    context = aligned_alloc(16, (sizeof(*context) + 15u) & ~15u);
    if (!window_a || !window_b || !jumps[0] || !jumps[1] || !context) return 2;
    memset(context, 0, sizeof(*context));
    paged_a = paged_window(window_a);
    paged_b = paged_window(window_b);
    int failed = !strcmp(argv[1], "ir") ? run_ir_cases(count)
               : !strcmp(argv[1], "cfg") ? run_cfg_cases(count)
               : !strcmp(argv[1], "vex") ? run_x86_cases(count, NULL, 0)
               : !strcmp(argv[1], "x87") ? run_x86_cases(count, NULL, 1)
                                         : run_x86_cases(count, argv[4], 0);
    printf("ir_wasm_diff %s seed %s: %u cases (%u in modules apart), %u blocks run (%u cases ran more than one), %u operations; "
           "exits: %u jump, %u system call, %u trap, %u fault; %u modules refused\n",
           argv[1], argv[2], stats_cases, stats_apart, stats_blocks, stats_chained, stats_ops, stats_exits[0], stats_exits[1],
           stats_exits[2], stats_exits[3], stats_refused);
    return failed;
}

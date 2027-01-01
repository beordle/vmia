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
#include "arch/ir/ir_flags.h"
#include "arch/ir/ir_interp.h"
#include "arch/ir/ir_loop.h"
#include "arch/ir/ir_ops.h"
#include "arch/ir/ir_region.h"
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

// The memory of the cases with loops (run_loop_cases): chunks here and there on the host. An access
// of two chunks that follow each other there is made, by the interpreter too: a loop that looks at
// no address makes it, and what makes it otherwise is not this program's to test.
static int spread;
static uint32_t spread_access(const GuestWindow *w, uint64_t address, uint32_t size) {
    GuestWindowExtent e;
    unsigned need = GUEST_WINDOW_PAGE_READ | (size & IR_WASM_ACCESS_STORE ? GUEST_WINDOW_PAGE_WRITE : 0);
    if (!guest_window_paged_extent(w, address, size & ~(uint32_t)IR_WASM_ACCESS_STORE, need, 1, &e)) return 0;
    return (uint32_t)(e.host + (uintptr_t)(address - e.low));
}
static int spread_read(void *w, uint64_t address, void *out, size_t size) {
    uint32_t host = spread_access(w, address, (uint32_t)size);
    if (!host) return IR_FAULT_MAPERR;
    memcpy(out, (const void *)(uintptr_t)host, size);
    return 0;
}
static int spread_write(void *w, uint64_t address, const void *in, size_t size) {
    uint32_t host = spread_access(w, address, (uint32_t)size | IR_WASM_ACCESS_STORE);
    if (!host) return IR_FAULT_MAPERR;
    memcpy((void *)(uintptr_t)host, in, size);
    return 0;
}

static unsigned spans_asked, spans_found; // IR_WASM_ACCESS_SPAN
static unsigned runs_asked, runs_kept;    // accesses found in no run; those the next one is found by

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
    IrWasmContext *c = (IrWasmContext *)(uintptr_t)context;
    if (size & IR_WASM_ACCESS_EXTENT) return ir_wasm_extent(c, address, size);
    if (size & IR_WASM_ACCESS_SPAN) {
        uint32_t span = ir_wasm_span(c, address, size);
        ++spans_asked, spans_found += span != 0;
        return span;
    }
    // An access of two chunks is one of the run they are in, or the interpreter's.
    uint32_t host = ir_wasm_run(c, address, size);
    ++runs_asked, runs_kept += address - c->run[0][ir_wasm_run_slot(address)].low < c->run[0][ir_wasm_run_slot(address)].limit;
    return host || !spread ? host : spread_access((const GuestWindow *)(uintptr_t)c->window, address, size);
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
static size_t window_bytes = WINDOW;       // each; more only where `spread`
// Each a paged window (arch/window.h) of 2^32 bytes whose chunk 0 is the window, readable and writable.
static GuestWindow paged_a, paged_b;
static IrWasmContext *context;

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
// less, in a chunk whose other pages the guest writes or not (guest_paged.h's settle): what a run may
// hold (ir_wasm_run), and faults in the middle of a chunk.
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
    ir_wasm_forget(context); // as wasm_aot_ctx_forget_pages does
    GuestWindow *const both[] = {&paged_a, &paged_b};
    for (unsigned i = 0; i < 2; ++i) {
        ((uintptr_t *)(uintptr_t)both[i]->load)[0] = all & GUEST_WINDOW_PAGE_READ ? both[i]->slot[0] : 0;
        ((uintptr_t *)(uintptr_t)both[i]->store)[0] = (all & RW) == RW && !(any & GUEST_WINDOW_PAGE_COPY) ? both[i]->slot[0] : 0;
    }
}

static IrWasmJump *jumps[2]; // by IrBlock.compat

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

static unsigned stats_versions, stats_assumed; // blocks in two versions, and runs of the one that assumes

// The interpreter as the back end's module goes: from block to block of the module while fuel lasts.
static void run_interp(const IrBlock *const *blocks, unsigned count, unsigned first, int fuel, unsigned char *state,
                       IrInterp *interp, Outcome *out) {
    IrMemory mem = {&paged_a, 0, 0, spread ? spread_read : NULL, spread ? spread_write : NULL, &paged_a};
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
        int held = !(out->exit.kind == IR_EXIT_TRAP && out->exit.trap == IR_TRAP_ASSUMED);
        if (blocks[at]->full) stats_assumed += (unsigned)held;
        if (!held && blocks[at]->full &&
            ir_interp_run(interp, blocks[at]->full, state, &mem, &out->exit)) {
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

static uint32_t moves; // of the window's memory

static void run_wasm(const IrBlock *const *blocks, unsigned count, unsigned first, int fuel, unsigned char *state,
                     Outcome *out) {
    context->state = (uint32_t)(uintptr_t)state;
    context->window = (uint32_t)(uintptr_t)&paged_b;
    context->moves = (uint32_t)(uintptr_t)&moves;
    memset(&context->exit, 0xa5, sizeof context->exit);
    // As a worker does before each run (worker/wasm_aot_rt.h); its runs and extents last, as the mappings do.
    memset(context->refused, 0, sizeof context->refused);
    uint32_t mask = apart ? apart_mask : JUMP_SLOTS - 1;
    for (unsigned mode = 0; mode < 2; ++mode)
        for (unsigned i = 0; i < ir_wasm_jump_cells(mask); ++i)
            jumps[mode][i] = (IrWasmJump){.pc = ir_wasm_jump_empty(i)};
    unsigned named = 0;
    for (unsigned i = 0; i < count; ++i) {
        IrWasmJump *cell = &jumps[blocks[i]->compat][ir_wasm_jump_slot(blocks[i]->pc, mask)];
        for (unsigned k = 0; k < IR_WASM_JUMP_REACH; ++k, ++cell) { // where there is no room, the blocks leave for it
            if (cell->function) continue;
            *cell = (IrWasmJump){.pc = blocks[i]->pc, .function = table_base + i, .pc_delta = moved[i]};
            ++named;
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
        left_early += left && apart_tails && named == count; // in whichever cell each is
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

// How many times more a module is entered after it was left, each at a random block with the state and
// the memory it was left with: what an instance keeps to itself must not outlive the run.
static unsigned reentries;

// Runs what is in the table both ways from `state0` and the window as it is in window_a; 0 when they
// agree. `interp_blocks` is the unoptimized oracle; `wasm_blocks` may have been optimized block by block.
static int compare_run(const IrBlock *const *interp_blocks, const IrBlock *const *wasm_blocks, unsigned count,
                       const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp,
                       unsigned first, int fuel, uint32_t flags, const IrWasmPaths *paths) {
    static unsigned char state_a[4096] __attribute__((aligned(16))), state_b[4096] __attribute__((aligned(16)));
    memcpy(state_a, state0, state_size);
    memcpy(state_b, state0, state_size);
    static unsigned char state0_again[4096], *initial;
    if (!initial && !(initial = malloc(window_bytes))) exit(2);
    memcpy(initial, window_a, window_bytes);
    memcpy(window_b, window_a, window_bytes);
    Outcome a, b;
    run_interp(interp_blocks, count, first, fuel, state_a, interp, &a);
    run_wasm(wasm_blocks, count, first, fuel, state_b, &b);
    for (unsigned n = 0; n < reentries; ++n) {
        if (exit_differs(&a.exit, &b.exit) || a.fuel != b.fuel || memcmp(state_a, state_b, compared) ||
            memcmp(window_a, window_b, window_bytes)) break;
        memcpy(state0_again, state_a, state_size);
        memcpy(initial, window_a, window_bytes);
        state0 = state0_again;
        first = rn(count), fuel = (int)(1 + rn(12));
        run_interp(interp_blocks, count, first, fuel, state_a, interp, &a);
        run_wasm(wasm_blocks, count, first, fuel, state_b, &b);
    }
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
    if (!what && memcmp(window_a, window_b, window_bytes)) {
        while (window_a[at] == window_b[at]) ++at;
        what = "memory";
    }
    if (!what) return 0;
    fprintf(stderr, "differs: %s (byte %zu), first block %u, fuel %d, module flags %#x%s\n", what, at, first, fuel, flags,
            paths ? ", with a plan of paths" : "");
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
        memcpy(window_a, initial, window_bytes);
        memcpy(window_b, initial, window_bytes);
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
        if (!dw && memcmp(window_a, window_b, window_bytes)) {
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
    return compare_run(interp_blocks, wasm_blocks, count, state0, state_size, compared, interp, first, fuel, flags, paths);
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
                              interp, first, (int)(1 + rn(4 * IR_WASM_CROSS_DEPTH_MAX)), 0, NULL);
        apart = apart_tails = 0;
        if (left_early) fprintf(stderr, "modules that can tail-call each other left %u times with fuel\n", left_early), differs = 1;
        ++stats_apart;
    }
    memset(moved, 0, sizeof moved);
    return differs;
}

static unsigned stats_regions, stats_region_loops, stats_region_joins;

// The regions of a module (arch/ir/ir_region.h), checked by what a back end takes for granted.
static int check_regions(const IrBlock *const *blocks, unsigned count) {
    uint32_t order[MAX_BLOCKS];
    for (unsigned i = 0; i < count; ++i) {
        unsigned at = i;
        for (; at && blocks[order[at - 1]]->pc > blocks[i]->pc; --at) order[at] = order[at - 1];
        order[at] = i;
    }
    IrRegionPlan plan;
    const char *what = ir_region_plan(&plan, blocks, order, count) ? "no plan" : NULL;
    for (size_t n = 0; !what && n < plan.count; ++n) {
        const IrRegion *r = &plan.regions[n];
        unsigned in[IR_REGION_BLOCKS] = {0}, back[IR_REGION_BLOCKS] = {0};
        ++stats_regions, stats_region_loops += r->loops;
        if (r->count < 1 || (r->count < 2 && !r->loops) || r->count > IR_REGION_BLOCKS) what = "a region's size";
        else if (plan.rooted[r->block[0]] != (int32_t)n) what = "a region not at its root";
        for (uint32_t i = 0; !what && i < r->count; ++i) {
            const IrBlock *b = blocks[r->block[i]];
            unsigned need = 1;
            if (i && r->idom[i] >= i) what = "a dominator after its block";
            for (uint32_t k = 0; !what && k < b->nops + 2; ++k) {
                uint64_t pc;
                if (k < b->nops) {
                    if (b->ops[k].op != IR_EXIT_IF || b->ops[k].aux != IR_TRAP_NONE) continue;
                    pc = b->ops[k].imm;
                } else if (k == b->nops) {
                    if (b->term.kind != IR_TERM_BRANCH && (b->term.kind != IR_TERM_JUMP || b->term.hint == IR_HINT_CALL)) continue;
                    pc = b->term.pc;
                } else {
                    if (b->term.kind != IR_TERM_BRANCH) continue;
                    pc = b->term.pc_false;
                }
                int64_t to = ir_find_block(blocks, order, count, pc);
                uint32_t at = 0;
                if (to < 0) continue;
                IrRegionEdge edge = ir_region_edge(r, i, (uint32_t)to, &at);
                if (edge == IR_REGION_LEAVES) continue;
                if (r->block[at] != (uint32_t)to) what = "a jump to another block";
                uint32_t up = i;
                while (up && up != (edge == IR_REGION_BACK ? at : r->idom[at])) up = r->idom[up];
                if (up != (edge == IR_REGION_BACK ? at : r->idom[at])) what = "a jump past a dominator";
                if (edge == IR_REGION_BACK) ++back[at];
                else if (at <= i) what = "a jump on that goes back";
                else if (++in[at], r->need[at] + 1u > need) need = r->need[at] + 1u;
            }
            if (need != r->need[i]) what = "what a block needs";
        }
        for (uint32_t i = 0; !what && i < r->count; ++i) {
            if (in[i] != r->in[i] || (i && !in[i])) what = "how many jumps lead to a block";
            if (what) fprintf(stderr, "block %#llx of the region at %#llx: %u jumps, not %u\n", (unsigned long long)blocks[r->block[i]]->pc,
                              (unsigned long long)blocks[r->block[0]]->pc, in[i], r->in[i]);
            if (!back[i] != !r->loop[i]) what = "where the loops are";
            stats_region_joins += in[i] > 1;
        }
    }
    ir_region_plan_destroy(&plan);
    if (!what) return 0;
    fprintf(stderr, "regions: %s\n", what);
    for (unsigned i = 0; i < count; ++i) ir_print(blocks[i], stderr);
    return 1;
}

static int compare_pair(const IrBlock *const *interp_blocks, const IrBlock *const *wasm_blocks, unsigned count,
                        const unsigned char *state0, size_t state_size, size_t compared, IrInterp *interp) {
    if (check_regions(wasm_blocks, count)) return 1;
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
//   - same-base multi-access stack/non-stack memory ops (IrWasmContext.span, and a run kept in locals)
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
    if (size > 48 * 1024) {
        fprintf(stderr, "Wasm chain exceeds the 48 KiB budget (%zu bytes)\n", size);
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

// ---- Loops that look at no address (arch/ir/ir_loop.h) -------------------------------------------
// Loops of a few blocks over pointers that step through memory of every kind the back end tells apart.

enum {
    SPREAD_CHUNKS = 22, // on the host; those no guest chunk has are looked at for writes past an end
    SPREAD_BAND_SHIFT = 26,
    SPREAD_BAND_CHUNKS = 1 << (SPREAD_BAND_SHIFT - IR_WASM_CHUNK_SHIFT),
    READ_WRITE = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE,
    READ_ONLY = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ,
};
static const uint64_t spread_band = UINT64_C(0x7f0000000000);
static GuestWindow band_a, band_b;
static const GuestWindow *high_window(const GuestWindow *w, uint64_t at, uint64_t *base) {
    if (at - spread_band >= UINT64_C(1) << SPREAD_BAND_SHIFT) return NULL;
    *base = spread_band;
    return w == &paged_a ? &band_a : &band_b;
}

// Which guest chunk is which of the host's.
static const struct { uint8_t high, bits; uint16_t chunk, host; } spread_map[] = {
    {0, READ_WRITE, 1, 3}, {0, READ_WRITE, 2, 1},   // next to each other for the guest alone
    {0, READ_ONLY, 4, 5},
    {0, READ_WRITE | GUEST_WINDOW_PAGE_COPY, 6, 7}, // to be copied before a write
    {0, 0, 7, 9},                                   // pages of each kind: below
    {0, READ_WRITE, 8, 11}, {0, READ_WRITE, 9, 12}, // on the host too
    {0, READ_ONLY, 10, 13},                         // there, but to be read alone
    {0, READ_WRITE, 0xffff, 15},
    {1, READ_WRITE, 0, 17}, {1, READ_WRITE, SPREAD_BAND_CHUNKS - 1, 19},
};

static void spread_chunk(GuestWindow *w, uint32_t chunk, unsigned char *host, uint8_t bits) {
    enum { PAGES = WINDOW >> GUEST_WINDOW_PAGE_SHIFT };
    uint8_t *pages = (uint8_t *)(uintptr_t)w->pages + (size_t)chunk * PAGES;
    ((uintptr_t *)(uintptr_t)w->slot)[chunk] = (uintptr_t)host;
    memset(pages, bits, PAGES);
    if (bits) ((uintptr_t *)(uintptr_t)w->load)[chunk] = (uintptr_t)host;
    if (bits == READ_WRITE) ((uintptr_t *)(uintptr_t)w->store)[chunk] = (uintptr_t)host;
    if (bits) return;
    memset(pages, READ_WRITE, 8);                                      // [0, 8): written
    memset(pages + 9, READ_ONLY, 4), memset(pages + 13, READ_WRITE, 3); // 8: nothing; [9, 13): read
}

static GuestWindow spread_window(uint64_t size) {
    size_t chunks = (size_t)(size >> IR_WASM_CHUNK_SHIFT);
    uintptr_t *slot = calloc(3 * chunks, sizeof *slot);
    uint8_t *pages = calloc((size_t)(size >> GUEST_WINDOW_PAGE_SHIFT), 1);
    if (!slot || !pages) exit(2);
    return (GuestWindow){.size = size, .shift = IR_WASM_CHUNK_SHIFT, .slot = slot, .load = slot + chunks,
                         .store = slot + 2 * chunks, .pages = pages};
}

// What a program's system calls do: pages of a few chunks are mapped, protected and unmapped, alike in
// both windows, and what the context kept is forgotten: nobody changes the mappings while the code runs
// (arch/ir/wasm.h, "How long a run holds"). What another thread does meanwhile is check_moving's.
static void spread_remap(IrInterp *interp) {
    enum { PAGES = WINDOW >> GUEST_WINDOW_PAGE_SHIFT };
    static const uint8_t kinds[] = {READ_WRITE, READ_WRITE, READ_WRITE, READ_ONLY, 0, READ_WRITE | GUEST_WINDOW_PAGE_LAZY};
    static const struct { uint8_t high; uint16_t chunk; } at[] = {{0, 7}, {0, 9}, {0, 1}, {1, 0}};
    unsigned which = rn(sizeof at / sizeof at[0]), whole = rn(4) == 0;
    uint8_t bits[PAGES], all = 0xff;
    for (unsigned i = 0; i < PAGES; ++i) {
        bits[i] = whole ? READ_WRITE : i && rn(4) ? bits[i - 1] : kinds[rn(sizeof kinds)];
        all &= bits[i] & GUEST_WINDOW_PAGE_LAZY ? 0 : bits[i];
    }
    for (int b = 0; b < 2; ++b) {
        GuestWindow *w = at[which].high ? (b ? &band_b : &band_a) : b ? &paged_b : &paged_a;
        uint32_t chunk = at[which].chunk;
        memcpy((uint8_t *)(uintptr_t)w->pages + (size_t)chunk * PAGES, bits, PAGES);
        ((uintptr_t *)(uintptr_t)w->load)[chunk] = all & GUEST_WINDOW_PAGE_READ ? w->slot[chunk] : 0;
        ((uintptr_t *)(uintptr_t)w->store)[chunk] = all & GUEST_WINDOW_PAGE_WRITE ? w->slot[chunk] : 0;
    }
    ir_interp_invalidate(interp);
    ir_wasm_forget(context);
}

static void spread_start(void) {
    spread = 1, window_bytes = (size_t)SPREAD_CHUNKS * WINDOW;
    window_a = aligned_alloc(16, window_bytes), window_b = aligned_alloc(16, window_bytes);
    if (!window_a || !window_b) exit(2);
    paged_a = spread_window(UINT64_C(1) << 32), paged_b = spread_window(UINT64_C(1) << 32);
    band_a = spread_window(UINT64_C(1) << SPREAD_BAND_SHIFT), band_b = spread_window(UINT64_C(1) << SPREAD_BAND_SHIFT);
    paged_a.high_window = paged_b.high_window = high_window;
    for (size_t i = 0; i < sizeof spread_map / sizeof spread_map[0]; ++i) {
        size_t at = (size_t)spread_map[i].host * WINDOW;
        spread_chunk(spread_map[i].high ? &band_a : &paged_a, spread_map[i].chunk, window_a + at, spread_map[i].bits);
        spread_chunk(spread_map[i].high ? &band_b : &paged_b, spread_map[i].chunk, window_b + at, spread_map[i].bits);
    }
    for (size_t i = 0; i < window_bytes; i += 8) {
        uint64_t v = rn(4) ? rnd() : rn(4) ? 0 : rn(WINDOW);
        memcpy(window_a + i, &v, 8);
    }
}

// The state's: pointers, how far some go, data, what is counted down, and how often the loop is entered.
enum { POINTERS = 8, STEPS = 32, DATA = 56, ROUNDS = 48, OUTER = 88, OUTSIDE = 0x9000 };

static uint64_t spread_pointer(void) {
    static const uint64_t at[] = {0x10000, 0x20000, 0x30000, 0x40000, 0x50000, 0x60000, 0x70000, 0x78000, 0x79000,
                                  0x7d000, 0x80000, 0x90000, 0xa0000, 0xb0000, 0xffff0000, UINT64_C(0x100000000),
                                  UINT64_C(0x7f0000000000), UINT64_C(0x7f0000010000), UINT64_C(0x7f0003ff0000),
                                  UINT64_C(0x7f0004000000), 0};
    if (rn(4)) return (rn(2) ? 0x11000 : 0x81000) + rn(2 * WINDOW - 0x2000); // mostly memory of some length
    return at[rn(sizeof at / sizeof at[0])] + (rn(3) ? rn(WINDOW) : rn(2) ? rn(600) : (uint64_t)-(int64_t)rn(600));
}

// 32-bit code's loops: addresses are of 32 bits, and a register is mostly written by its low half,
// which clears the other; what the state holds above it at first is anything.
static int loop_half;
static IrValue low_half(IrBlock *b, IrValue v) { return ir_conv(b, IR_ZEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I32, v)); }

static IrValue loop_number(IrBlock *b, IrValue data, unsigned depth) {
    if (!depth || rn(5) == 0) switch (rn(4)) {
        case 0: return ir_const(b, IR_I64, rn(2) ? rn(300) : -(uint64_t)rn(300));
        case 1: return ir_get(b, IR_I64, STEPS + 8 * rn(2));
        case 2: return ir_conv(b, IR_ZEXT, IR_I64, ir_get(b, rn(2) ? IR_I8 : IR_I16, DATA + 8 * rn(4)));
        default: return ir_bin(b, IR_AND, data, ir_const(b, IR_I64, rn(2) ? 1 : rn(300)));
    }
    IrValue x = loop_number(b, data, depth - 1);
    switch (rn(9)) {
    case 0: case 1: return ir_bin(b, IR_ADD, x, loop_number(b, data, depth - 1));
    case 2: case 3: return ir_bin(b, IR_SUB, rn(3) ? x : ir_const(b, IR_I64, 0), loop_number(b, data, depth - 1));
    case 4: return ir_bin(b, IR_AND, x, loop_number(b, data, depth - 1));
    case 5: return ir_bin(b, IR_SHL, x, ir_const(b, IR_I64, rn(4)));
    case 6: return ir_bin(b, IR_MUL, x, ir_const(b, IR_I64, (uint64_t)((int64_t)rn(9) - 4)));
    case 7: {
        IrValue y = loop_number(b, data, depth - 1);
        return ir_select(b, ir_cmp(b, IR_LTU, x, y), y, x);
    }
    default: {
        IrType ty = rn(3) ? IR_I32 : rn(2) ? IR_I16 : IR_I8;
        IrValue v = ir_conv(b, IR_TRUNC, ty, x);
        if (rn(2)) v = ir_bin(b, rn(2) ? IR_ADD : IR_SUB, v, ir_const(b, ty, rn(100)));
        return ir_conv(b, rn(4) ? IR_ZEXT : IR_SEXT, IR_I64, v);
    }
    }
}

typedef enum {
    LOOP_ANY,
    LOOP_MASKED,  // an AND with 0 or -1: at most the other operand it is not
    LOOP_DOUBLED, // a register taken 2^32 times, which moves by less than one of an int
    LOOP_SHAPES,
} LoopShape;

static IrValue loop_address(IrBlock *b, IrValue data, LoopShape shape) {
    IrValue p = ir_get(b, IR_I64, POINTERS + 8 * rn(rn(4) ? 2 : 3));
    if (shape == LOOP_MASKED) {
        IrValue mask = ir_bin(b, IR_SUB, ir_const(b, IR_I64, 0), ir_bin(b, IR_AND, data, ir_const(b, IR_I64, 1)));
        return ir_bin(b, IR_ADD, p, ir_bin(b, IR_AND, ir_get(b, IR_I64, STEPS), mask));
    }
    if (shape == LOOP_DOUBLED) {
        IrValue x = ir_get(b, IR_I64, STEPS);
        for (int i = 0; i < 32; ++i) x = ir_bin(b, IR_ADD, x, x);
        return ir_bin(b, IR_ADD, p, x);
    }
    if (rn(40) == 0) return ir_const_pc(b, IR_I64, b->pc + 0x10000 + rn(4096));
    if (rn(4) == 0) p = ir_bin(b, rn(4) ? IR_ADD : IR_SUB, p, loop_number(b, data, rn(4)));
    return ir_bin(b, IR_ADD, p, ir_const(b, IR_I64, (uint64_t)((int64_t)rn(64) - 32)));
}

static IrValue loop_pointer(IrBlock *b, IrValue data, LoopShape shape) {
    IrValue p = loop_address(b, data, shape);
    return loop_half ? low_half(b, p) : p;
}

// Block `i` of `n`: [head, last] are the loop's, those before and after it go on to the next; an
// `outer` loop goes round all of them.
static void loop_block(IrBlock *b, unsigned n, unsigned i, unsigned head, unsigned last, LoopShape shape) {
    uint64_t pc = 0x1000 + 0x20 * i, next = i + 1 < n ? pc + 0x20 : OUTSIDE;
    ir_block_reset(b, pc);
    b->compat = (uint8_t)loop_half;
    for (unsigned k = 0, insns = 1 + rn(last - head > 1 ? 2 : 3); k < insns; ++k) {
        ir_begin_insn(b, pc + 4 * k);
        IrValue data = ir_get(b, IR_I64, DATA + 8 * rn(4)), p = loop_pointer(b, data, shape);
        IrType ty = types[rn(16) ? rn(4) : 4];
        unsigned flags = rn(12) ? 0 : IR_MEM_ALIGNED;
        if (rn(24) == 0) {
            uint64_t span = IR_STATE_SPAN(SCRATCH, 1 + rn(STATE - SCRATCH));
            if (rn(2)) ir_emit(b, &(IrOp){.op = IR_LOAD_STATE, .ty = IR_VOID, .a = p, .b = IR_NONE, .c = IR_NONE, .imm = span});
            else ir_emit(b, &(IrOp){.op = IR_STORE_STATE, .ty = IR_VOID, .a = p, .b = IR_NONE, .c = IR_NONE, .imm = span});
        } else if (ty == IR_V128) {
            if (rn(2)) ir_put(b, 128, ir_load(b, ty, p, flags));
            else ir_store(b, p, ir_get(b, ty, 128), flags);
        } else if (rn(5) < 3) {
            IrValue v = ir_load(b, ty, p, flags);
            if (ty != IR_I64) v = ir_conv(b, IR_ZEXT, IR_I64, v);
            ir_put(b, DATA + 8 * rn(4), rn(2) ? v : ir_bin(b, IR_ADD, v, data));
        } else {
            ir_store(b, p, ty == IR_I64 ? data : ir_conv(b, IR_TRUNC, ty, data), flags);
        }
        ir_begin_insn(b, pc + 4 * k + 2);
        if (rn(3) == 0) {
            uint32_t slot = POINTERS + 8 * rn(5);
            IrValue v = ir_bin(b, rn(3) ? IR_ADD : IR_SUB, ir_get(b, IR_I64, slot), ir_const(b, IR_I64, UINT64_C(1) << rn(rn(4) ? 5 : 13)));
            if (rn(4) == 0) v = ir_select(b, ir_cmp(b, IR_LTU, data, ir_const(b, IR_I64, rnd())), v, ir_get(b, IR_I64, slot));
            if (rn(10) == 0 || (loop_half && rn(8))) v = low_half(b, v);
            if (loop_half && rn(4) == 0) ir_put(b, slot, ir_conv(b, IR_TRUNC, IR_I32, v));
            else if (rn(24)) ir_put(b, slot, v);
            else ir_put(b, slot + 2 * rn(4), ir_conv(b, IR_TRUNC, IR_I16, v)); // a part of it
            if (rn(24) == 0) { // the part above its lowest 16 bits, on by one: the address moves, though no whole register is written
                IrValue high = ir_bin(b, IR_SHR, ir_get(b, IR_I64, slot), ir_const(b, IR_I64, 16));
                ir_put(b, slot + 2, ir_conv(b, IR_TRUNC, IR_I16, ir_bin(b, IR_ADD, high, ir_const(b, IR_I64, 1))));
            }
        }
        if (rn(30) == 0) ir_put(b, DATA, ir_call(b, rn(4) ? &mix_helper : rn(2) ? &bump_helper : &scratch_helper, IR_I64, data, data, data));
        if (rn(8) == 0) {
            IrValue left = ir_bin(b, IR_AND, ir_get(b, IR_I64, ROUNDS), ir_const(b, IR_I64, 127));
            ir_exit_if(b, ir_cmp(b, IR_EQ, left, ir_const(b, IR_I64, 3)), IR_TRAP_NONE, rn(2) ? OUTSIDE : 0x1000 + 0x20 * rn(n));
        }
    }
    ir_begin_insn(b, pc + 0x18);
    if (shape == LOOP_DOUBLED) {
        IrValue now = ir_cmp(b, IR_EQ, ir_get(b, IR_I64, ROUNDS), ir_const(b, IR_I64, 30));
        now = ir_select(b, now, ir_const(b, IR_I64, 1), ir_const(b, IR_I64, 0));
        ir_put(b, STEPS, ir_bin(b, IR_ADD, ir_get(b, IR_I64, STEPS), now));
    }
    if (i == last) {
        IrValue left = ir_bin(b, IR_SUB, ir_get(b, IR_I64, ROUNDS), ir_const(b, IR_I64, 1));
        ir_put(b, ROUNDS, left);
        if (rn(2)) {
            IrValue p = ir_bin(b, IR_ADD, ir_get(b, IR_I64, POINTERS), ir_const(b, IR_I64, rn(3) ? 4 : (uint64_t)-4));
            ir_put(b, POINTERS, loop_half ? low_half(b, p) : p);
        }
        ir_term_branch(b, ir_cmp(b, IR_NE, left, ir_const(b, IR_I64, 0)), 0x1000 + 0x20 * head, next);
    } else if (i >= head && i < last) {
        IrValue odd = ir_bin(b, IR_AND, ir_get(b, IR_I64, DATA), ir_const(b, IR_I64, 1));
        ir_term_branch(b, ir_cmp(b, IR_EQ, odd, ir_const(b, IR_I64, 0)), next, 0x1000 + 0x20 * (i + 1 + rn(last - i)));
    } else if (i + 1 == n) {
        IrValue left = ir_bin(b, IR_SUB, ir_get(b, IR_I64, OUTER), ir_const(b, IR_I64, 1));
        ir_put(b, OUTER, left), ir_put(b, ROUNDS, ir_const(b, IR_I64, 1 + rn(60)));
        ir_term_branch(b, ir_cmp(b, IR_NE, left, ir_const(b, IR_I64, 0)), 0x1000, OUTSIDE);
    } else {
        ir_term_jump(b, next);
    }
}

// What ir_loop_plan finds in loops of one block, by hand: `make` makes the block's body.
static IrValue sum_of(IrBlock *b, IrValue x, uint64_t y) { return ir_bin(b, IR_ADD, x, ir_const(b, IR_I64, y)); }
static void step(IrBlock *b, uint32_t slot, uint64_t by) { ir_put(b, slot, sum_of(b, ir_get(b, IR_I64, slot), by)); }
static int check_loop_plans(IrBlock *b) {
    enum { COPY, DOWN, INDEXED, TABLE, STANDS, CHASES, NARROW, WRITES, SCRATCHES, HELPS, SWAPS, HALF, HALF_DOWN, HALF_INDEX, HALF_SUM, FAR_STEP, CASES };
    static const struct { uint8_t streams; int32_t back, ahead; uint32_t bytes; } want[CASES] = {
        [COPY] = {2, 0, 8, 8}, [DOWN] = {1, -4, 0, 12}, [INDEXED] = {1, 0, 32, 1}, [TABLE] = {2, 0, 0, 1028},
        [HELPS] = {1, 0, 1, 1}, [HALF] = {2, 0, 8, 8}, [HALF_DOWN] = {1, -4, 0, 12}, [HALF_INDEX] = {1, 0, 32, 1}, // the rest: no plan
    };
    for (int c = 0; c < CASES; ++c) {
        ir_block_reset(b, 0x1000);
        ir_begin_insn(b, 0x1000);
        IrValue p = ir_get(b, IR_I64, 8), q = ir_get(b, IR_I64, 16);
        switch (c) {
        case COPY: ir_store(b, q, ir_load(b, IR_I64, p, 0), 0), step(b, 8, 8), step(b, 16, 8); break;
        case DOWN: ir_load(b, IR_I32, sum_of(b, p, (uint64_t)-8), 0), ir_load(b, IR_I32, p, 0), step(b, 8, (uint64_t)-4); break;
        case INDEXED: ir_load(b, IR_I8, ir_bin(b, IR_ADD, p, ir_bin(b, IR_SHL, q, ir_const(b, IR_I64, 3))), 0), step(b, 16, 4); break;
        case TABLE: {
            IrValue index = ir_conv(b, IR_ZEXT, IR_I64, ir_load(b, IR_I8, q, 0));
            ir_load(b, IR_I32, sum_of(b, ir_bin(b, IR_ADD, p, ir_bin(b, IR_SHL, index, ir_const(b, IR_I64, 2))), 4), 0);
            ir_load(b, IR_I32, p, 0), step(b, 16, 1);
            break;
        }
        case STANDS: ir_load(b, IR_I32, p, 0); break;
        case CHASES: ir_put(b, 8, ir_load(b, IR_I64, p, 0)), step(b, 16, 1); break;
        case NARROW: ir_load(b, IR_I32, p, 0), ir_put(b, 8, ir_conv(b, IR_ZEXT, IR_I64, ir_conv(b, IR_TRUNC, IR_I32, sum_of(b, p, 4)))); break;
        case WRITES: case SCRATCHES: case HELPS:
            ir_load(b, IR_I8, p, 0), step(b, 8, 1);
            ir_put(b, 56, ir_call(b, c == WRITES ? &bump_helper : c == HELPS ? &mix_helper : &scratch_helper, IR_I64, p, p, p));
            break;
        case SWAPS: ir_load(b, IR_I8, p, 0), ir_put(b, 8, sum_of(b, q, 1)), ir_put(b, 16, p); break;
        case HALF:
            ir_store(b, low_half(b, q), ir_load(b, IR_I64, low_half(b, p), 0), 0);
            ir_put(b, 8, low_half(b, sum_of(b, p, 8))), ir_put(b, 16, ir_conv(b, IR_TRUNC, IR_I32, sum_of(b, q, 8)));
            break;
        case HALF_DOWN: { // the registers as 32-bit code's arithmetic has them
            IrValue at = ir_conv(b, IR_TRUNC, IR_I32, p);
            ir_load(b, IR_I32, ir_conv(b, IR_ZEXT, IR_I64, ir_bin(b, IR_ADD, at, ir_const(b, IR_I32, 0xfffffff8u))), 0);
            ir_load(b, IR_I32, ir_conv(b, IR_ZEXT, IR_I64, at), 0);
            ir_put(b, 8, ir_conv(b, IR_ZEXT, IR_I64, ir_bin(b, IR_SUB, at, ir_const(b, IR_I32, 4))));
            break;
        }
        case HALF_INDEX:
            ir_load(b, IR_I8, low_half(b, ir_bin(b, IR_ADD, p, ir_bin(b, IR_SHL, q, ir_const(b, IR_I64, 3)))), 0);
            ir_put(b, 16, low_half(b, sum_of(b, q, 4)));
            break;
        case HALF_SUM: // an index of 32 bits that a 64-bit address is made of: where it wraps the address does not
            ir_load(b, IR_I8, ir_bin(b, IR_ADD, p, low_half(b, q)), 0), ir_put(b, 16, low_half(b, sum_of(b, q, 1)));
            break;
        default: ir_load(b, IR_I8, p, 0), step(b, 8, 1 << 17); break;
        }
        ir_term_branch(b, ir_cmp(b, IR_NE, ir_get(b, IR_I64, 48), ir_const(b, IR_I64, 0)), 0x1000, OUTSIDE);
        const IrBlock *list[] = {b};
        uint32_t order[] = {0};
        IrRegionPlan plan;
        if (ir_region_plan(&plan, list, order, 1)) return 1;
        IrLoop loop = {0};
        int planned = plan.count == 1 && ir_loop_plan(list, order, 1, &plan.regions[0], 0, &loop, NULL);
        const IrStream *t = &loop.stream[c == TABLE ? 1 : 0];
        int same = !want[c].streams ? !planned && !plan.count
                                    : planned && loop.least == 1 && loop.count == want[c].streams && t->back == want[c].back &&
                                          t->ahead == want[c].ahead && t->bytes == want[c].bytes;
        ir_region_plan_destroy(&plan);
        if (same) continue;
        fprintf(stderr, "loop plan %d: %d, %u streams, back %d ahead %d bytes %u\n", c, planned, loop.count, t->back, t->ahead, t->bytes);
        ir_print(b, stderr);
        return 1;
    }
    return 0;
}

// A few accesses off one register about where a run that the context has begins or ends, or any page
// does: what the first may do says nothing of the others.
static int check_edges(IrBlock *orig, IrBlock *opt, IrInterp *interp, unsigned char *state) {
    const IrBlock *orig_list[] = {orig}, *opt_list[] = {opt};
    uint64_t at = rn(2) ? (rn(2) ? 0x70000 : 0x90000) + ((uint64_t)rn(17) << GUEST_WINDOW_PAGE_SHIFT) : 0;
    const IrWasmExtent *e = &context->extent[rn(sizeof context->extent / sizeof context->extent[0])];
    if (!at) at = e->low + (rn(2) ? e->bytes : 0);
    at += (uint64_t)((int64_t)rn(400) - 200);
    memcpy(state + POINTERS, &at, 8);
    uint64_t saved_rng = rng;
    for (int k = 0; k < 2; ++k) {
        IrBlock *b = k ? opt : orig;
        rng = saved_rng;
        ir_block_reset(b, 0x1000);
        for (unsigned i = 0, n = 2 + rn(4); i < n; ++i) {
            ir_begin_insn(b, 0x1000 + 4 * i);
            static const int near[] = {8, 200, 0x1100, 0x7000};
            int most = near[rn(4)];
            IrType ty = types[rn(4)];
            IrValue p = sum_of(b, ir_get(b, IR_I64, POINTERS), (uint64_t)((int64_t)rn(2 * (unsigned)most) - most));
            if (rn(2)) {
                IrValue v = ir_load(b, ty, p, 0);
                ir_put(b, DATA + 8 * rn(4), ty == IR_I64 ? v : ir_conv(b, IR_ZEXT, IR_I64, v));
            } else {
                IrValue v = ir_get(b, IR_I64, DATA + 8 * rn(4));
                ir_store(b, p, ty == IR_I64 ? v : ir_conv(b, IR_TRUNC, ty, v), 0);
            }
        }
        ir_term_jump(b, OUTSIDE);
    }
    uint32_t flags = rn(2) ? IR_WASM_F_COMPACT : 0;
    if (compare_at(orig_list, opt_list, 1, state, STATE, STATE, interp, 0, 100, flags, NULL)) return 1;
    if (rn(4)) return 0;
    spread_remap(interp); // and with the runs it found, of pages that have changed since
    return compare_at(orig_list, opt_list, 1, state, STATE, STATE, interp, 0, 100, flags, NULL);
}

static int run_loop_cases(unsigned count) {
    guest = &small_guest;
    spread_start();
    IrBlock orig[MAX_BLOCKS], opt[MAX_BLOCKS];
    const IrBlock *orig_list[MAX_BLOCKS], *opt_list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) {
        ir_block_init(&orig[i], &small_guest), orig_list[i] = &orig[i];
        ir_block_init(&opt[i], &small_guest), opt_list[i] = &opt[i];
    }
    IrInterp interp;
    ir_interp_init(&interp);
    if (check_loop_plans(opt)) return 1;
    uint32_t half_entered = 0;
    for (unsigned c = 0; c < count; ++c) {
        LoopShape shape = rn(12) ? LOOP_ANY : (LoopShape)rn(LOOP_SHAPES);
        unsigned loops = shape == LOOP_ANY ? 1 + rn(5) : 1, outer = rn(4) == 0, n = loops + 2 * outer;
        loop_half = rn(3) == 0;
        uint64_t saved_rng = rng;
        for (unsigned i = 0; i < n; ++i) loop_block(&orig[i], n, i, outer, outer + loops - 1, shape);
        rng = saved_rng;
        for (unsigned i = 0; i < n; ++i) loop_block(&opt[i], n, i, outer, outer + loops - 1, shape);
        char why[200];
        for (unsigned i = 0; i < n; ++i)
            if (ir_check(&orig[i], why, sizeof why)) {
                fprintf(stderr, "loop block malformed: %s\n", why);
                ir_print(&orig[i], stderr);
                return 1;
            }
        if (rn(2))
            for (unsigned i = 0; i < n; ++i) ir_optimize(&opt[i]);
        if (check_regions(opt_list, n)) return 1;
        unsigned char state[STATE];
        for (unsigned i = 0; i < STATE; ++i) state[i] = (unsigned char)rnd();
        for (unsigned i = 0; i < 5; ++i) {
            uint64_t v = i < 3 ? spread_pointer() : rn(3) ? rn(200) : rn(3) ? rn(5000) : -(uint64_t)rn(600);
            if (shape != LOOP_ANY) v = i < 3 ? 0x82000 + rn(256) : shape == LOOP_MASKED ? 0x2f000 : 0;
            memcpy(state + POINTERS + 8 * i, &v, 8);
        }
        uint64_t rounds = 1 + rn(400), entries = 1 + rn(20);
        memcpy(state + ROUNDS, &rounds, 8), memcpy(state + OUTER, &entries, 8);
        uint32_t flags = (rn(2) ? IR_WASM_F_LOOP_CHECK : 0) | (rn(4) ? 0 : IR_WASM_F_PIC) |
                         (rn(3) ? 0 : IR_WASM_F_COMPACT);
        reentries = rn(4);
        if (c && rn(4) == 0) spread_remap(&interp);
        uint32_t before = context->loop_count[IR_WASM_LOOP_ENTERED];
        // Now and then each fuel, so that it runs out everywhere.
        for (int fuel = c % 64 ? (int)(1 + rn(3000)) : 1; fuel; fuel = c % 64 || fuel == 64 ? 0 : fuel + 1)
            if (compare_at(orig_list, opt_list, n, state, STATE, STATE, &interp, 0, fuel, flags, NULL)) {
                fprintf(stderr, "loop case %u\n", c);
                return 1;
            }
        if (loop_half) half_entered += context->loop_count[IR_WASM_LOOP_ENTERED] - before;
        if (check_edges(&orig[0], &opt[0], &interp, state)) {
            fprintf(stderr, "edge case %u\n", c);
            return 1;
        }
    }
    const uint32_t *counted = context->loop_count;
    printf("  loops that look at no address: entered %u times, %u of 32-bit addresses, %u by an extent, %u at the end of the memory, %u not for want of it\n",
           counted[IR_WASM_LOOP_ENTERED], half_entered, counted[IR_WASM_LOOP_EXTENT], counted[IR_WASM_LOOP_SPENT], counted[IR_WASM_LOOP_REFUSED]);
    printf("  %u accesses in no run that the code had, %u in one it has since\n", runs_asked, runs_kept);
    for (int i = 0; count >= 1000 && i < 4; ++i)
        if (!counted[i] || !half_entered || !runs_kept) {
            fprintf(stderr, "none of one kind: the cases do not test it\n");
            return 1;
        }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&orig[i]), ir_block_destroy(&opt[i]);
    ir_interp_destroy(&interp);
    return 0;
}

// ---- Flags between blocks (arch/ir/ir_flags.h) ---------------------------------------------------
// Blocks that set every flag as an instruction set's arithmetic does, with what may leave early on
// either side of it: a load or a trap before the next block sets them, a side exit, a block that
// sets none, one that reads one, a helper that reads the state.

static void set_flags(IrBlock *b, IrValue x, IrValue y, unsigned kind) {
    static const IrType widths[] = {IR_I8, IR_I16, IR_I32, IR_I64};
    IrType ty = widths[rn(4)];
    if (ty != IR_I64) x = ir_conv(b, IR_TRUNC, ty, x), y = ir_conv(b, IR_TRUNC, ty, y);
    IrValue zero = ir_const(b, ty, 0);
    IrValue r = kind == 0 ? ir_bin(b, IR_SUB, x, y) : kind == 1 ? ir_bin(b, IR_ADD, x, y) : ir_bin(b, IR_AND, x, y);
    IrValue carry = kind == 0 ? ir_cmp(b, IR_LTU, x, y) : kind == 1 ? ir_cmp(b, IR_LTU, r, x) : ir_const(b, IR_I32, 0);
    IrValue over = kind == 0 ? ir_cmp(b, IR_LTS, x, y) : kind == 1 ? ir_cmp(b, IR_LTS, r, x) : ir_const(b, IR_I32, 0);
    IrValue mixed = ir_bin(b, IR_XOR, ir_bin(b, IR_XOR, x, y), r);
    if (ty == IR_I64) mixed = ir_conv(b, IR_TRUNC, IR_I32, mixed);
    else if (ty != IR_I32) mixed = ir_conv(b, IR_ZEXT, IR_I32, mixed);
    uint32_t at = small_guest.flags_offset;
    if (kind != 3) ir_put(b, at, carry); // kind 3 leaves one flag, as INC does
    ir_put(b, at + 4, ir_cmp(b, IR_EQ, r, zero));
    ir_put(b, at + 8, ir_cmp(b, IR_LTS, r, zero));
    ir_put(b, at + 12, over);
    ir_put(b, at + 16, mixed);
    ir_put(b, at + 20, ir_bin(b, IR_ADD, carry, ir_const(b, IR_I32, 7)));
}

static void flags_leave(IrBlock *b, const uint64_t *pcs, unsigned n) {
    IrValue v = ir_get(b, IR_I64, 8 + 8 * rn(8));
    switch (rn(6)) {
    case 0: case 1: { // a load that now and then faults
        IrValue addr = ir_bin(b, IR_AND, v, ir_const(b, IR_I64, rn(3) ? 0x7ff8 : UINT64_C(0x3fffffff8)));
        ir_put(b, 8 + 8 * rn(8), ir_load(b, IR_I64, addr, rn(4) ? 0 : IR_MEM_STACK));
        break;
    }
    case 2: {
        IrValue addr = ir_bin(b, IR_AND, v, ir_const(b, IR_I64, rn(3) ? 0x7ff8 : UINT64_C(0x3fffffff8)));
        ir_store(b, addr, v, 0);
        break;
    }
    case 3:
        ir_exit_if(b, ir_cmp(b, IR_EQ, ir_bin(b, IR_AND, v, ir_const(b, IR_I64, 15)), ir_const(b, IR_I64, 3)),
                   IR_TRAP_GENERAL, 5);
        break;
    default:
        ir_exit_if(b, ir_cmp(b, IR_EQ, ir_bin(b, IR_AND, v, ir_const(b, IR_I64, 3)), ir_const(b, IR_I64, 1)),
                   IR_TRAP_NONE, rn(5) ? pcs[rn(n)] : 0x9000);
        break;
    }
}

static void flags_block(IrBlock *b, const uint64_t *pcs, unsigned n, unsigned index) {
    uint32_t at = small_guest.flags_offset;
    uint64_t pc = pcs[index];
    IrValue cond = IR_NONE;
    ir_block_reset(b, pc);
    unsigned insns = rn(5) ? 1 + rn(4) : 0;
    ir_begin_insn(b, pc);
    for (unsigned k = 0; k < insns; ++k) {
        if (rn(3) == 0) flags_leave(b, pcs, n), ir_begin_insn(b, ++pc);
        IrValue x = ir_get(b, IR_I64, 8 + 8 * rn(8)), y = rn(3) ? ir_get(b, IR_I64, 8 + 8 * rn(8)) : ir_const(b, IR_I64, rn(200));
        if (rn(12) == 0) ir_put(b, 16, ir_conv(b, IR_ZEXT, IR_I64, ir_get(b, IR_I32, at + 4 * rn(6))));
        if (rn(20) == 0) ir_call(b, &bump_helper, IR_I64, x, ir_const(b, IR_I64, rn(8)), IR_NONE);
        if (rn(4)) {
            unsigned kind = rn(9);
            set_flags(b, x, y, kind > 3 ? kind % 3 : kind);
            cond = ir_cmp(b, rn(2) ? IR_EQ : IR_LTU, x, y);
        }
        if (rn(2)) ir_put(b, 8 + 8 * rn(8), ir_bin(b, rn(2) ? IR_ADD : IR_SUB, x, ir_const(b, IR_I64, 1 + rn(9))));
        ir_begin_insn(b, ++pc);
    }
    if (rn(4) == 0) flags_leave(b, pcs, n), ir_begin_insn(b, ++pc);
    if (cond == IR_NONE) cond = ir_cmp(b, IR_LTS, ir_get(b, IR_I64, 8 + 8 * rn(8)), ir_const(b, IR_I64, 0));
    uint64_t next = pcs[(index + 1) % n], other = rn(12) ? pcs[rn(n)] : 0x9000;
    switch (rn(8)) {
    case 0: ir_term_jump(b, next); break;
    case 1: ir_term_branch(b, cond, b->pc, next); break; // the block's own loop
    case 2: ir_term_branch(b, cond, other, next); break;
    case 3:
        ir_term_jump_ind(b, ir_select(b, cond, ir_const(b, IR_I64, next), ir_const(b, IR_I64, other)),
                         rn(2) ? IR_HINT_RETURN : IR_HINT_NONE);
        break;
    case 4: ir_term_jump(b, next), b->term.hint = IR_HINT_CALL, b->term.pc_false = other; break;
    default: ir_term_branch(b, cond, next, other); break;
    }
}

// The loops the back end writes as one function, made of blocks that all set the flags first.
static void flags_loop(IrBlock *b, const uint64_t *pcs, unsigned shape, unsigned index) {
    flags_block(b, pcs, 4, index);
    if (b->term.kind == IR_TERM_JUMP_IND) b->term.target = IR_NONE;
    IrValue cond = ir_cmp(b, IR_LTU, ir_get(b, IR_I64, 8 + 8 * rn(8)), ir_get(b, IR_I64, 8 + 8 * rn(8)));
    b->term.kind = IR_TERM_NONE, b->term.hint = IR_HINT_NONE;
    static const int8_t taken[5][4] = {{1, 1, 0, 0}, {1, 2, 0, 0}, {1, 3, 3, 0}, {0, 0, 0, 0}, {1, 2, 0, 0}};
    static const int8_t fallen[5][4] = {{2, 2, 3, -1}, {2, -1, 3, -1}, {2, -1, -1, -2}, {1, -2, -2, -2}, {-1, -1, 3, -1}};
    int to = fallen[shape][index];
    if (to == -1) ir_term_jump(b, pcs[taken[shape][index]]);
    else ir_term_branch(b, cond, pcs[taken[shape][index]], to < 0 ? 0x9000 : pcs[to]);
}

static int run_flags_cases(unsigned count) {
    guest = &small_guest;
    IrBlock orig[MAX_BLOCKS], opt[MAX_BLOCKS];
    const IrBlock *orig_list[MAX_BLOCKS], *opt_list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) {
        ir_block_init(&orig[i], &small_guest), orig_list[i] = &orig[i];
        ir_block_init(&opt[i], &small_guest), opt_list[i] = &opt[i];
    }
    IrInterp interp;
    ir_interp_init(&interp);
    unsigned pending = 0, deferred = 0, made = 0;
    reentries = 3;
    for (unsigned c = 0; c < count; ++c) {
        unsigned shape = rn(10), n = shape < 5 ? 4 : 2 + rn(MAX_BLOCKS - 1);
        uint64_t pcs[MAX_BLOCKS];
        for (unsigned i = 0; i < n; ++i) pcs[i] = 0x1000 + 0x40 * i;
        for (unsigned i = 0; i < n; ++i) {
            uint64_t saved = rng;
            for (unsigned copy = 0; copy < 2; ++copy) {
                IrBlock *b = copy ? &opt[i] : &orig[i];
                rng = saved;
                if (shape < 5) flags_loop(b, pcs, shape, i);
                else flags_block(b, pcs, n, i);
            }
            char why[200];
            if (ir_check(&orig[i], why, sizeof why)) {
                fprintf(stderr, "flags block malformed: %s\n", why);
                ir_print(&orig[i], stderr);
                return 1;
            }
        }
        if (rn(4))
            for (unsigned i = 0; i < n; ++i) ir_optimize(&opt[i]);
        uint32_t order[MAX_BLOCKS];
        for (unsigned i = 0; i < n; ++i) order[i] = i;
        IrFlagsPlan plan;
        if (ir_flags_plan(&plan, opt_list, order, n)) return 1;
        for (unsigned i = 0; i < n; ++i)
            pending += plan.blocks[i].pending_in, deferred += plan.blocks[i].recipe != 0, ++made;
        ir_flags_plan_destroy(&plan);
        unsigned char state[STATE], saved[WINDOW];
        for (unsigned i = 0; i < STATE; ++i) state[i] = (unsigned char)rnd();
        for (unsigned i = 0; i < 24; i += 4) memset(state + small_guest.flags_offset + i, 0, 4), state[small_guest.flags_offset + i] = (unsigned char)rn(2);
        random_window();
        memcpy(saved, window_a, WINDOW);
        unsigned first = rn(n);
        int fuel = (int)(1 + rn(24));
        const uint32_t modes[] = {0, IR_WASM_F_AGGRESSIVE, IR_WASM_F_COMPACT | IR_WASM_F_EDGE_REGS};
        for (size_t m = 0; m < sizeof modes / sizeof modes[0]; ++m) {
            memcpy(window_a, saved, WINDOW);
            if (compare_at(orig_list, opt_list, n, state, STATE, STATE, &interp, first, fuel, modes[m], NULL)) {
                fprintf(stderr, "flags case %u, shape %u, mode %#x\n", c, shape, (unsigned)modes[m]);
                return 1;
            }
        }
    }
    printf("ir_wasm_diff flags: of %u blocks %u entered with flags pending, %u defer theirs\n", made, pending, deferred);
    // The generator must keep reaching what it is for.
    if (count >= 1000 && (pending * 10 < made || deferred * 10 < made)) {
        fprintf(stderr, "too few flags left pending\n");
        return 1;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&orig[i]), ir_block_destroy(&opt[i]);
    ir_interp_destroy(&interp);
    return stats_refused != 0;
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

// The blocks `list` lifted again, cut where they run through the same code (ir_region_cuts), into
// `cut`: none goes past a cut, and what a block of `list` does they do. How many, or -1.
static unsigned stats_cut, stats_cut_compared, stats_cut_retried;

// Each cut's block, lifted into `cut`; 0, or 1 having said why.
static int lift_cuts(const IrCuts *cuts, IrBlock *cut, const IrBlock **cut_list, const X86LiftSource *src,
                     const X86LiftOptions *options) {
    char why[200] = "";
    for (size_t i = 0; i < cuts->count; ++i) {
        cut_list[i] = &cut[i];
        int failed = x86_lift_block(&cut[i], cuts->pc[i], src, options) || ir_check(&cut[i], why, sizeof why);
        if (failed) fprintf(stderr, "cut block at %#llx: %s\n", (unsigned long long)cuts->pc[i], why);
        for (uint32_t k = 1; !failed && k < cut[i].ninsns; ++k)
            if ((failed = ir_cut_at(cuts, cut[i].insn_pc[k])))
                fprintf(stderr, "cut block at %#llx goes past a cut\n", (unsigned long long)cuts->pc[i]);
        if (failed) return 1;
    }
    return 0;
}

// Whether the cut blocks do what block `at` of `list` does, from `state` and the window as it is, which
// it leaves so. `whole`, `parts`: how it ended, and they, with as many steps as it has instructions.
static int cut_blocks_agree(const IrBlock *const *list, unsigned n, unsigned at, const IrBlock *const *cut_list, unsigned made,
                            const X86CpuState *state, IrInterp *interp, Outcome *whole, Outcome *parts) {
    static unsigned char window[WINDOW], window_after[WINDOW];
    static X86CpuState a, b;
    memcpy(window, window_a, WINDOW);
    a = *state, a.rip = list[at]->pc;
    run_interp(list, n, at, 1, (unsigned char *)&a, interp, whole);
    memcpy(window_after, window_a, WINDOW), memcpy(window_a, window, WINDOW);
    unsigned first = (unsigned)block_of(cut_list, made, list[at]->pc);
    int same = 0;
    for (int fuel = 1; !same && fuel <= (int)list[at]->ninsns; ++fuel) {
        b = *state, b.rip = list[at]->pc;
        run_interp(cut_list, made, first, fuel, (unsigned char *)&b, interp, parts);
        // Not `insn`, `hint`: the instruction's place in its block, and a cut block's jump on.
        same = whole->exit.kind == parts->exit.kind && whole->exit.pc == parts->exit.pc &&
               !memcmp(&a, &b, offsetof(X86CpuState, xtmp)) && !memcmp(window_a, window_after, WINDOW);
        memcpy(window_a, window, WINDOW);
    }
    // A block that went round a loop can end where no cut is: the cut blocks do not stop there.
    for (unsigned j = 0; !same && whole->exit.kind == IR_EXIT_JUMP && j < made; ++j)
        for (uint32_t k = 1; k < cut_list[j]->ninsns; ++k) same |= cut_list[j]->insn_pc[k] == whole->exit.pc;
    return same;
}

static int is_retry(const Outcome *out) { return out->exit.kind == IR_EXIT_TRAP && out->exit.trap == IR_TRAP_RETRY; }

static int cut_blocks(const IrBlock *const *list, unsigned n, IrBlock *cut, const X86LiftSource *src, X86LiftOptions options,
                      const X86CpuState *state, IrInterp *interp) {
    IrCuts cuts;
    const IrBlock *cut_list[MAX_BLOCKS];
    if (ir_region_cuts(&cuts, list, n)) return -1;
    if (cuts.count > MAX_BLOCKS) {
        ir_region_cuts_destroy(&cuts);
        return 0;
    }
    const unsigned made = (unsigned)cuts.count;
    options.versions = 0;
    X86LiftOptions cut_options = options;
    cut_options.cuts = &cuts;
    int failed = made < n || lift_cuts(&cuts, cut, cut_list, src, &cut_options);
    if (failed) fprintf(stderr, "cut blocks: one malformed, or past a cut\n");

    // The same blocks with nothing left to another translation, lifted when a case needs them.
    static IrBlock plain[MAX_BLOCKS], plain_cut[MAX_BLOCKS];
    const IrBlock *plain_list[MAX_BLOCKS], *plain_cut_list[MAX_BLOCKS];
    int have_plain = 0;
    for (unsigned i = 0; !failed && i < n; ++i) {
        Outcome whole, parts;
        int same = cut_blocks_agree(list, n, i, cut_list, made, state, interp, &whole, &parts);
        if (!same && (is_retry(&whole) || is_retry(&parts))) {
            // Which instruction is left to another translation (IR_TRAP_RETRY) depends on what the block has
            // before it, and the guest sees nothing of it: with none left, they do the same.
            if (!have_plain) {
                static int ready;
                for (unsigned k = 0; !ready && k < MAX_BLOCKS; ++k)
                    ir_block_init(&plain[k], &x86_ir_guest), ir_block_init(&plain_cut[k], &x86_ir_guest);
                ready = have_plain = 1;
                options.may_retry = cut_options.may_retry = 0;
                for (unsigned k = 0; !failed && k < n; ++k) {
                    plain_list[k] = &plain[k];
                    failed = x86_lift_block(&plain[k], list[k]->pc, src, &options) != 0;
                }
                failed = failed || lift_cuts(&cuts, plain_cut, plain_cut_list, src, &cut_options);
            }
            if (failed) break;
            same = cut_blocks_agree(plain_list, n, i, plain_cut_list, made, state, interp, &whole, &parts);
            ++stats_cut_retried;
        }
        stats_cut_compared += !same || whole.exit.kind != IR_EXIT_JUMP || block_of(cut_list, made, whole.exit.pc) >= 0;
        if (!same) {
            fprintf(stderr, "cut blocks: not what the block at %#llx does: it ends with %d.%d at %#llx, they with %d.%d at %#llx\n",
                    (unsigned long long)list[i]->pc, (int)whole.exit.kind, (int)whole.exit.trap, (unsigned long long)whole.exit.pc,
                    (int)parts.exit.kind, (int)parts.exit.trap, (unsigned long long)parts.exit.pc);
            failed = 1;
        }
    }
    ir_region_cuts_destroy(&cuts);
    if (failed) {
        for (unsigned i = 0; i < n; ++i) ir_print(list[i], stderr);
        fprintf(stderr, "cut:\n");
        for (unsigned i = 0; i < made; ++i) ir_print(&cut[i], stderr);
        return -1;
    }
    stats_cut += made > n;
    return (int)made;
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
    X86LiftOptions options = {.policy = &policy, .inline_float = 1, .may_retry = 1, .versions = 1}; // as vmia-aot-build lifts
    if (vex) vex_text(&options, x87);
    IrBlock blocks[MAX_BLOCKS];
    const IrBlock *list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_init(&blocks[i], &x86_ir_guest), list[i] = &blocks[i];
    IrBlock cut[MAX_BLOCKS];
    const IrBlock *cut_list[MAX_BLOCKS];
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_init(&cut[i], &x86_ir_guest);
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
        options.compat = rn(3) == 0; // the same bytes as 32-bit code
        while (ntodo && n < (unsigned)(1 + rn(MAX_BLOCKS))) {
            uint64_t pc = todo[--ntodo];
            if (block_of(list, n, pc) >= 0 || pc < text_addr || pc >= text_addr + text_size) continue;
            char why[200];
            if (x86_lift_block(&blocks[n], pc, &src, &options) || ir_check(&blocks[n], why, sizeof why)) {
                ++stats_refused;
                continue;
            }
            const IrTerm *t = &blocks[n].term;
            stats_versions += blocks[n].full != NULL;
            ++n;
            if (t->kind == IR_TERM_BRANCH && ntodo + 2 <= 4 * MAX_BLOCKS) todo[ntodo++] = t->pc_false, todo[ntodo++] = t->pc;
            if ((t->kind == IR_TERM_JUMP || t->kind == IR_TERM_SYSCALL) && ntodo < 4 * MAX_BLOCKS) todo[ntodo++] = t->pc;
        }
        if (!n) continue;
        static X86CpuState s;
        x86_cpu_state_init(&s, &env);
        for (int r = 0; r < 16; ++r) s.gpr[r] = x86_value();
        s.gpr[4] = 0x1000 + rn(WINDOW - 0x2000); // rsp
        if (rn(2)) s.gpr[5] = s.gpr[4] + rn(256); // a frame pointer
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
            // Half of them as programs have it, which the blocks that assume are for.
            int usual = x87 && rn(2);
            if (usual) {
                static const uint16_t controls[] = {0x27f, 0x7f};
                uint8_t used = (uint8_t)((1u << rn(6)) - 1);
                memcpy(s.fx + X86_FX_FCW, &controls[rn(2)], 2);
                s.fx[4] = (uint8_t)(used << (top >> 11) | used >> (8 - (top >> 11)));
            }
            x86_x87_normalize(s.fx);
            for (int i = 0; x87 && i < 8; ++i) {
                if (!usual && rn(8) == 0) continue;
                uint64_t v[2] = {(rnd() & ~(UINT64_C(0x7ff) << 52)) | (uint64_t)(1023 - 40 + rn(80)) << 52, X86_X87_TAG_DOUBLE};
                if (rn(2)) v[0] &= ~UINT64_C(0x1fffffff); // a single's digits
                memcpy(st + 16 * i, v, 16);
            }
        }
        for (int r = 0; options.compat && r < 16; ++r) s.gpr[r] = r < 8 ? (uint32_t)s.gpr[r] : 0;
        s.fs_base = rn(WINDOW), s.gs_base = rn(WINDOW); // thread pointers into the window
        s.rip = blocks[0].pc;
        random_window();
        give_pages(rn(4) == 0);
        interp.tlb_window = NULL;
        if (options.superblock && n > 1) { // as the live compiler has them
            for (unsigned i = 0; i < MAX_BLOCKS; ++i) cut_list[i] = &cut[i];
            // A block that assumes leaves the x87's empty registers otherwise than its parts would.
            const IrBlock *plain[MAX_BLOCKS];
            for (unsigned i = 0; i < n; ++i) plain[i] = list[i]->full ? list[i]->full : list[i];
            int made = cut_blocks(plain, n, cut, &src, options, &s, &interp);
            if (made < 0 || (made && compare(cut_list, (unsigned)made, (const unsigned char *)&s, sizeof s,
                                             offsetof(X86CpuState, xtmp), &interp))) return 1;
        }
        if (rn(8) == 0) s.x87_hold = rn(3);
        if (compare(list, n, (const unsigned char *)&s, sizeof s, offsetof(X86CpuState, xtmp), &interp)) return 1;
        give_pages(0);
        interp.tlb_window = NULL;
    }
    for (unsigned i = 0; i < MAX_BLOCKS; ++i) ir_block_destroy(&blocks[i]), ir_block_destroy(&cut[i]);
    ir_interp_destroy(&interp);
    return 0;
}

// ---- Chunks that another thread moves (arch/ir/wasm.h, "How long a run holds") -------------------
// With shared memory, another thread's first write of a chunk that is copied before it is written moves
// the chunk while code of this one runs. A helper plays that thread, in the middle of a block or a loop.

#ifdef __wasm_atomics__
enum {
    MOVED_CHUNK = 2,                 // guest chunks 2 and 3 are to be copied; 4 is there to be read alone, and stays:
    MOVED_CHUNKS = 3,                // next to each other on the host too
    PTR_P = 8, PTR_Q = 16, PTR_R = 24, PTR_SP = 32, PTR_FP = 40, SEEN = 48, LEFT = 80, MOVE_AT = 88,
};
#define MOVED_NEW (UINT64_C(1) << 40) // in a word the other thread wrote; one it did not is its address
static unsigned char *moved_from, *moved_to; // MOVED_CHUNKS chunks each

static void moved_pages(uint32_t chunk, uint8_t bits) {
    memset((uint8_t *)(uintptr_t)paged_b.pages + ((size_t)chunk << (IR_WASM_CHUNK_SHIFT - GUEST_WINDOW_PAGE_SHIFT)), bits,
           WINDOW >> GUEST_WINDOW_PAGE_SHIFT);
}

// As core/mm/guest_paged.c's own() and the write after it: the window names the new chunk, that is
// counted, the pages may be written, and then the words of the chunk are.
static void other_thread_writes(uint32_t chunk) {
    unsigned char *to = moved_to + (size_t)(chunk - MOVED_CHUNK) * WINDOW;
    memcpy(to, (const void *)paged_b.slot[chunk], WINDOW);
    ((uintptr_t *)(uintptr_t)paged_b.slot)[chunk] = ((uintptr_t *)(uintptr_t)paged_b.load)[chunk] = (uintptr_t)to;
    __atomic_fetch_add(&moves, 1, __ATOMIC_ACQ_REL);
    moved_pages(chunk, READ_WRITE);
    ((uintptr_t *)(uintptr_t)paged_b.store)[chunk] = (uintptr_t)to;
    for (uint32_t i = 0; i < WINDOW; i += 8) {
        uint64_t v = (((uint64_t)chunk << IR_WASM_CHUNK_SHIFT) + i) | MOVED_NEW;
        memcpy(to + i, &v, sizeof v);
    }
}

static uint64_t other_thread_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)state, (void)c;
    if (a == b) other_thread_writes(MOVED_CHUNK);
    return 0;
}
static const IrHelper other_thread = {"other thread", other_thread_fn, 0, 1, 1};
static const IrHelper *const moving_helpers[] = {NULL, &other_thread};
static const IrGuest moving_guest = {
    .name = "moving", .state_size = STATE, .pc_offset = 0, .scratch_offset = SCRATCH, .scratch_size = STATE - SCRATCH,
    .flags_offset = 104, .flags_size = 24, .stack_offsets = {PTR_SP, PTR_FP}, .stack_offset_count = 2,
    .helpers = moving_helpers, .helper_count = 2,
};

// The three chunks as they were, and nothing kept of them.
static void moved_start(void) {
    for (uint32_t c = 0; c < MOVED_CHUNKS; ++c) {
        uintptr_t from = (uintptr_t)moved_from + (size_t)c * WINDOW;
        ((uintptr_t *)(uintptr_t)paged_b.slot)[MOVED_CHUNK + c] = ((uintptr_t *)(uintptr_t)paged_b.load)[MOVED_CHUNK + c] = from;
        ((uintptr_t *)(uintptr_t)paged_b.store)[MOVED_CHUNK + c] = 0;
        moved_pages(MOVED_CHUNK + c, c < 2 ? READ_WRITE | GUEST_WINDOW_PAGE_COPY : READ_ONLY);
    }
    for (uint32_t i = 0; i < MOVED_CHUNKS * WINDOW; i += 8) {
        uint64_t v = ((uint64_t)MOVED_CHUNK << IR_WASM_CHUNK_SHIFT) + i;
        memcpy(moved_from + i, &v, sizeof v);
    }
    ir_wasm_forget(context);
}

static int moved_wrong(int right, const char *what, uint32_t flags) {
    if (!right) fprintf(stderr, "a chunk that another thread moves: %s (module flags %#x)\n", what, flags);
    return !right;
}

static uint64_t slot_of(const unsigned char *state, uint32_t at) {
    uint64_t v;
    memcpy(&v, state + at, sizeof v);
    return v;
}
static void give_slot(unsigned char *state, uint32_t at, uint64_t v) { memcpy(state + at, &v, sizeof v); }

// `b` in the table, for run_wasm.
static int moved_module(const IrBlock *b, uint32_t flags) {
    char why[200];
    if (ir_check(b, why, sizeof why)) return moved_wrong(0, why, flags);
    unsigned char *module = NULL;
    size_t size = 0;
    const char *no = NULL;
    if (ir_wasm_module_flags(&b, 1, flags, &module, &size, &no)) return moved_wrong(0, no, flags);
    int failed = instantiate(module, (uint32_t)size, table_base, 1);
    free(module);
    return moved_wrong(!failed, "the module does not compile", flags);
}

static void moved_call(IrBlock *b) {
    ir_call(b, &other_thread, IR_I64, ir_get(b, IR_I64, LEFT), ir_get(b, IR_I64, MOVE_AT), ir_const(b, IR_I64, 0));
}
// An instruction that loads into SEEN's word `to`.
static void moved_load(IrBlock *b, unsigned to, uint32_t pointer, uint64_t by) {
    ir_begin_insn(b, b->pc + 4 * to);
    ir_put(b, SEEN + 8 * to, ir_load(b, IR_I64, ir_bin(b, IR_ADD, ir_get(b, IR_I64, pointer), ir_const(b, IR_I64, by)), 0));
}

// What this thread knows of the chunk before the other one writes it (by the same register, the same
// page by another one, the frame pointer), and a page of it that it knows nothing of.
static int moved_in_block(IrBlock *b, uint32_t flags, int frame) {
    const uint64_t at = (uint64_t)MOVED_CHUNK << IR_WASM_CHUNK_SHIFT;
    const IrBlock *list[] = {b};
    Outcome out;
    unsigned char state[STATE] __attribute__((aligned(16))) = {0};
    ir_block_reset(b, 0x1000);
    b->compat = (uint8_t)frame;
    if (frame) moved_load(b, 0, PTR_FP, (uint64_t)-8);
    else moved_load(b, 0, PTR_P, 16);
    moved_call(b);
    if (frame) {
        moved_load(b, 1, PTR_Q, 0);
        moved_load(b, 2, PTR_FP, (uint64_t)-16);
        moved_load(b, 3, PTR_FP, (uint64_t)-24);
    } else {
        moved_load(b, 1, PTR_Q, 0);
        moved_load(b, 2, PTR_P, 8);
        moved_load(b, 3, PTR_R, 0);
    }
    ir_term_jump(b, OUTSIDE);
    if (moved_module(b, flags)) return 1;
    moved_start();
    give_slot(state, PTR_P, at + 0x100), give_slot(state, PTR_R, at + 0x200), give_slot(state, PTR_FP, at + 0x400);
    give_slot(state, PTR_Q, at + 0x300), give_slot(state, MOVE_AT, 1);
    int failed = 0;
    for (unsigned i = 0; i < 3; ++i) { // the last time the other thread writes in between
        if (i == 2) give_slot(state, PTR_Q, at + 0x5000), give_slot(state, LEFT, 1);
        run_wasm(list, 1, 0, 1, state, &out);
        failed |= moved_wrong(out.exit.kind == IR_EXIT_JUMP && out.exit.pc == OUTSIDE, "the block did not end", flags);
        for (unsigned k = 0; k < 4 && i < 2; ++k)
            failed |= moved_wrong(!(slot_of(state, SEEN + 8 * k) & MOVED_NEW), "new bytes before they were written", flags);
    }
    int first = (slot_of(state, SEEN + 8) & MOVED_NEW) != 0;
    int then = (slot_of(state, SEEN + 16) & MOVED_NEW) && (slot_of(state, SEEN + 24) & MOVED_NEW);
    failed |= moved_wrong(!first || then, frame ? "old bytes after new ones, by the frame pointer" : "old bytes after new ones in one block", flags);
    // (The helper has returned: in this thread's order all of it is before the loads.)
    return failed | moved_wrong(first && then, "old bytes after the other thread wrote", flags);
}

// A loop that looks at its address once for many rounds, the other thread writing half way.
static int moved_in_loop(IrBlock *b, uint32_t flags) {
    enum { MANY = 400 };
    const uint64_t at = (uint64_t)MOVED_CHUNK << IR_WASM_CHUNK_SHIFT;
    const IrBlock *list[] = {b};
    Outcome out;
    unsigned char state[STATE] __attribute__((aligned(16))) = {0};
    ir_block_reset(b, 0x1000);
    ir_begin_insn(b, 0x1000);
    moved_call(b);
    ir_begin_insn(b, 0x1004);
    IrValue p = ir_get(b, IR_I64, PTR_P);
    IrValue old = ir_bin(b, IR_SHR, ir_load(b, IR_I64, p, 0), ir_const(b, IR_I64, 40));
    ir_put(b, SEEN, ir_bin(b, IR_ADD, ir_get(b, IR_I64, SEEN), old));
    ir_put(b, PTR_P, ir_bin(b, IR_ADD, p, ir_const(b, IR_I64, 8)));
    IrValue left = ir_bin(b, IR_SUB, ir_get(b, IR_I64, LEFT), ir_const(b, IR_I64, 1));
    ir_put(b, LEFT, left);
    ir_term_branch(b, ir_cmp(b, IR_NE, left, ir_const(b, IR_I64, 0)), 0x1000, OUTSIDE);
    if (moved_module(b, flags)) return 1;
    moved_start();
    give_slot(state, PTR_P, at + 0x40), give_slot(state, LEFT, MANY), give_slot(state, MOVE_AT, MANY / 2);
    run_wasm(list, 1, 0, 2 * MANY, state, &out);
    int failed = moved_wrong(out.exit.kind == IR_EXIT_JUMP && out.exit.pc == OUTSIDE, "the loop did not end", flags);
    return failed | moved_wrong(slot_of(state, SEEN) == MANY / 2, "a loop read old bytes after the other thread wrote", flags);
}

static int run_by_page(uint64_t at) {
    const IrWasmRun *run = &context->run[0][ir_wasm_run_slot(at)];
    return run->limit && at - run->low < run->limit;
}

// Reads of chunks nobody writes ask once for each chunk: later ones, and of other pages, are answered
// within the module, by a run that says that it is of such a chunk and is not one by page.
static int moved_reads(IrBlock *b, uint32_t flags) {
    const uint64_t at = (uint64_t)MOVED_CHUNK << IR_WASM_CHUNK_SHIFT, stays = at + 2 * WINDOW;
    const IrBlock *list[] = {b};
    Outcome out;
    unsigned char state[STATE] __attribute__((aligned(16))) = {0};
    ir_block_reset(b, 0x1000);
    moved_load(b, 0, PTR_P, 0), moved_load(b, 1, PTR_P, 0x2000), moved_load(b, 2, PTR_Q, 0), moved_load(b, 3, PTR_R, 0);
    ir_term_jump(b, OUTSIDE);
    if (moved_module(b, flags)) return 1;
    moved_start();
    int failed = 0;
    unsigned asked = 0;
    for (unsigned i = 0; i < 40; ++i) {
        uint64_t in = (uint64_t)(i % 12) << GUEST_WINDOW_PAGE_SHIFT;
        const uint64_t where[] = {at + in, at + in + 0x2000, at + WINDOW + in + 8 * i, i & 1 ? stays - 8 : at + WINDOW - 8};
        give_slot(state, PTR_P, where[0]), give_slot(state, PTR_Q, where[2]), give_slot(state, PTR_R, where[3]);
        if (i == 1) asked = runs_asked;
        run_wasm(list, 1, 0, 1, state, &out);
        for (unsigned k = 0; k < 4; ++k) {
            failed |= moved_wrong(slot_of(state, SEEN + 8 * k) == where[k], "a read gives other bytes", flags);
            failed |= moved_wrong(!run_by_page(where[k]), "a run by page is of it", flags);
        }
    }
    failed |= moved_wrong(runs_asked == asked, "a read of it asks each time", flags);
    const IrWasmRun *far = &context->far[0][ir_wasm_far_slot(at)];
    failed |= moved_wrong((far->delta & IR_WASM_RUN_MOVES) && far->low == at && far->limit + IR_WASM_RUN_TAIL == 2 * WINDOW,
                          "its run is not of it and the other one alone", flags);
    // Written by this thread's own first write or the other's, it is as any other chunk is.
    other_thread_writes(MOVED_CHUNK);
    run_wasm(list, 1, 0, 1, state, &out);
    run_wasm(list, 1, 0, 1, state, &out);
    return failed | moved_wrong(run_by_page(slot_of(state, PTR_P)) && slot_of(state, SEEN) == (slot_of(state, PTR_P) | MOVED_NEW),
                                "it has no run by page once it stays", flags);
}

// What the import answers: no span or extent of such a chunk, those beside it end where it begins, and
// all of them are looked for anew once the count is another.
static int moved_asked(void) {
    enum { SPAN = (IR_WASM_SPAN_FRAME_READ + 1) << IR_WASM_ACCESS_SPAN_SHIFT };
    const uint64_t at = (uint64_t)MOVED_CHUNK << IR_WASM_CHUNK_SHIFT, stays = at + 2 * WINDOW;
    const uint32_t from = (uint32_t)(uintptr_t)moved_from, to = (uint32_t)(uintptr_t)moved_to;
    moved_start();
    int failed = moved_wrong(ir_wasm_run(context, at + 64, 8) == from + 64, "the import says it is elsewhere", 0);
    failed |= moved_wrong(!ir_wasm_extent(context, at + 64, 8) && !ir_wasm_span(context, at + 64, 32 | SPAN), "an extent or a span is of it", 0);
    failed |= moved_wrong(ir_wasm_extent(context, stays + 64, 8) == from + 2 * WINDOW + 64 && context->extent_behind == 64 &&
                          context->extent_ahead == WINDOW - 64, "the extent beside it", 0);
    failed |= moved_wrong(ir_wasm_span(context, stays + 64, 32 | SPAN) && ir_wasm_run(context, stays + 64, 8) &&
                          run_by_page(stays + 64) && !(context->far[0][ir_wasm_far_slot(stays)].delta & IR_WASM_RUN_MOVES),
                          "what stays has no span or run", 0);
    for (int kind = 0; kind < 3; ++kind) { // the window says something else, and only the count tells
        uint32_t now = to + (uint32_t)kind * WINDOW;
        ((uintptr_t *)(uintptr_t)paged_b.slot)[MOVED_CHUNK + 2] = ((uintptr_t *)(uintptr_t)paged_b.load)[MOVED_CHUNK + 2] = now;
        ++moves;
        uint32_t said = kind == 0 ? ir_wasm_run(context, stays + 64, 8) : kind == 1 ? ir_wasm_extent(context, stays + 64, 8)
                                                                               : ir_wasm_span(context, stays + 64, 32 | SPAN);
        failed |= moved_wrong(said == now + 64, "a changed count was not noticed", 0);
    }
    // Read-only pages a fork shares, one of them still to be loaded, by whoever touches it first.
    const uint8_t shared = READ_ONLY | GUEST_WINDOW_PAGE_COPY;
    for (int lazy = 0; lazy < 2; ++lazy) {
        moved_start();
        moved_pages(MOVED_CHUNK + 2, shared);
        if (lazy) {
            ((uint8_t *)(uintptr_t)paged_b.pages)[((stays + WINDOW) >> GUEST_WINDOW_PAGE_SHIFT) - 1] = shared | GUEST_WINDOW_PAGE_LAZY;
            ((uintptr_t *)(uintptr_t)paged_b.load)[MOVED_CHUNK + 2] = 0;
        }
        failed |= moved_wrong(!ir_wasm_extent(context, stays + 64, 8) == lazy, lazy ? "an extent of a chunk that a page's loading moves"
                                                                                    : "no extent of shared read-only pages", 0);
    }
    return failed;
}

static int check_moving(void) {
    static const uint32_t flags[] = {0, IR_WASM_F_COMPACT, IR_WASM_F_PIC, IR_WASM_F_AGGRESSIVE};
    moved_from = aligned_alloc(WINDOW, MOVED_CHUNKS * WINDOW), moved_to = aligned_alloc(WINDOW, MOVED_CHUNKS * WINDOW);
    if (!moved_from || !moved_to) return 1;
    guest = &moving_guest;
    IrBlock b;
    ir_block_init(&b, &moving_guest);
    context->window = (uint32_t)(uintptr_t)&paged_b, context->moves = (uint32_t)(uintptr_t)&moves;
    int failed = moved_asked();
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; ++i)
        failed |= moved_in_block(&b, flags[i], 0) | moved_in_block(&b, flags[i], 1) | moved_in_loop(&b, flags[i]) |
                  moved_reads(&b, flags[i]);
    ir_block_destroy(&b);
    for (uint32_t c = 0; c < MOVED_CHUNKS; ++c) { // the other cases' window has chunk 0 alone
        ((uintptr_t *)(uintptr_t)paged_b.slot)[MOVED_CHUNK + c] = ((uintptr_t *)(uintptr_t)paged_b.load)[MOVED_CHUNK + c] = 0;
        ((uintptr_t *)(uintptr_t)paged_b.store)[MOVED_CHUNK + c] = 0;
        moved_pages(MOVED_CHUNK + c, 0);
    }
    ir_wasm_forget(context);
    free(moved_from), free(moved_to);
    if (!failed) printf("  chunks that another thread moves: in a block, by the frame pointer, in a loop; reads of them kept\n");
    return failed;
}
#else
static int check_moving(void) { return 0; } // one worker: nobody else writes while the code runs
#endif

// Regions of shapes that chance seldom makes: what a region leaves out for want of room. Letters are
// blocks in the order of their addresses; one in `big` has as many operations as a region holds. `with_region`: blocks that must have one.
static int region_shape(const char *const *jumps_of, const char *big, const char *with_region) {
    static IrBlock blocks[8];
    const IrBlock *list[8];
    uint32_t order[8];
    unsigned n = 0;
    for (; jumps_of[n]; ++n) {
        IrBlock *b = &blocks[n];
        ir_block_init(b, &small_guest);
        ir_block_reset(b, 0x1000 + 16 * n);
        ir_begin_insn(b, b->pc);
        IrValue v = ir_get(b, IR_I32, 8);
        for (unsigned k = 0; k < (strchr(big, 'A' + (int)n) ? IR_REGION_OPS : 1); ++k) ir_put(b, 8, v);
        const char *to = jumps_of[n];
        if (to[0] && to[1]) ir_term_branch(b, v, 0x1000 + 16 * (uint64_t)(to[0] - 'A'), 0x1000 + 16 * (uint64_t)(to[1] - 'A'));
        else if (to[0]) ir_term_jump(b, 0x1000 + 16 * (uint64_t)(to[0] - 'A'));
        else ir_term_jump(b, 0x9000);
        list[n] = b, order[n] = n;
    }
    int failed = check_regions(list, n);
    IrRegionPlan plan;
    if (failed || ir_region_plan(&plan, list, order, n)) return 1;
    for (const char *w = with_region; *w; ++w)
        if (plan.rooted[*w - 'A'] < 0) failed = 1, fprintf(stderr, "no region at block %c of the shape %s\n", *w, big);
    ir_region_plan_destroy(&plan);
    for (unsigned i = 0; i < n; ++i) ir_block_destroy(&blocks[i]);
    return failed;
}

static int region_shapes(void) {
    // B and C have no room beside A, and only they lead to D, a loop's way in: the loop is D's region.
    static const char *const join[] = {"BC", "D", "D", "E", "F", "EG", "", NULL};
    // C and D jump to each other, and D is the way in by B, which has no room: in A's region, C's jump to D
    // would go into a loop past its header.
    static const char *const crossed[] = {"BC", "D", "D", "C", NULL};
    return region_shape(join, "BC", "DE") || region_shape(crossed, "B", "");
}

int main(int argc, char **argv) {
    if (argc < 4 || (strcmp(argv[1], "ir") && strcmp(argv[1], "cfg") && strcmp(argv[1], "loops") && strcmp(argv[1], "flags") &&
                     strcmp(argv[1], "x86") && strcmp(argv[1], "vex") && strcmp(argv[1], "x87")) ||
        (!strcmp(argv[1], "x86") && argc < 5)) {
        fprintf(stderr, "usage: ir_wasm_diff ir|cfg|loops|flags|vex|x87 SEED COUNT | x86 SEED COUNT FILE\n");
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
    int failed = !strcmp(argv[1], "ir") ? region_shapes() || check_moving() || run_ir_cases(count)
               : !strcmp(argv[1], "cfg") ? run_cfg_cases(count)
               : !strcmp(argv[1], "loops") ? run_loop_cases(count)
               : !strcmp(argv[1], "flags") ? run_flags_cases(count)
               : !strcmp(argv[1], "vex") ? run_x86_cases(count, NULL, 0)
               : !strcmp(argv[1], "x87") ? run_x86_cases(count, NULL, 1)
                                         : run_x86_cases(count, argv[4], 0);
    printf("ir_wasm_diff %s seed %s: %u cases (%u in modules apart), %u blocks run (%u cases ran more than one), %u operations; "
           "exits: %u jump, %u system call, %u trap, %u fault; %u modules refused\n",
           argv[1], argv[2], stats_cases, stats_apart, stats_blocks, stats_chained, stats_ops, stats_exits[0], stats_exits[1],
           stats_exits[2], stats_exits[3], stats_refused);
    if (spans_asked) printf("  %u spans of the stack looked for, %u in one piece\n", spans_asked, spans_found);
    if (stats_versions) printf("  %u blocks in two versions, %u ran as one that assumes\n", stats_versions, stats_assumed);
    printf("  %u regions, %u loops and %u joins in them; %u cases with code cut from others', %u blocks compared with the cut ones, %u of them again with nothing left to retry\n",
           stats_regions, stats_region_loops, stats_region_joins, stats_cut, stats_cut_compared, stats_cut_retried);
    if (!failed && count >= 1000 && !strcmp(argv[1], "cfg") && (!stats_regions || !stats_region_loops || !stats_region_joins)) {
        fprintf(stderr, "no region, loop or join: the cases test none\n");
        return 1;
    }
    if (!failed && count >= 1000 && !strcmp(argv[1], "x86") && (!spans_found || spans_found == spans_asked)) {
        fprintf(stderr, "every span of the stack was found, or none: the cases test one half\n");
        return 1;
    }
    if (!failed && count >= 1000 && !strcmp(argv[1], "x86") && (!stats_cut || !stats_cut_compared)) {
        fprintf(stderr, "no block was cut: the cases test none\n");
        return 1;
    }
    return failed;
}

// Tests for M4 x86-64 native codegen stack:
//   1. runtime/arch/emit/x86_64_asm.h (encodings, rel32 fixups, live x86-64 execution)
//   2. runtime/arch/ir/emit_x86_64.c  (differential tests against ir_interp_run, incl. 300 random blocks)
//   3. runtime/engine/wasm_jit/emit_x86_64.c (live WASM -> x86-64 JIT execution: fib, mem_loop, traps,
//      br_table, call_indirect, host import, f64 NaN comparisons, stack overflow unwind)

#include "arch/emit/x86_64_asm.h"
#include "arch/ir/emit_x86_64.h"
#include "arch/ir/ir.h"
#include "arch/ir/ir_interp.h"
#include "arch/ir/ir_jit.h"
#include "arch/ir/ir_ops.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
#include "check.h"
#include "engine/wasm_jit/wasm_jit.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <sys/mman.h>
#endif

static void test_x64_asm_encodings(void) {
    uint8_t code[64];
    X64Buf b;
    x64_buf_init(&b, code, sizeof(code));
    x64_nop(&b);
    x64_ret(&b);
    x64_push(&b, X64_RBP);
    x64_pop(&b, X64_RBP);
    x64_add_rr(&b, 1, X64_RAX, X64_RCX);
    CHECK(x64_ok(&b));
    CHECK_EQ(code[0], 0x90u);
    CHECK_EQ(code[1], 0xc3u);
    CHECK_EQ(code[2], 0x55u);
    CHECK_EQ(code[3], 0x5du);

    uint8_t tiny[2];
    x64_buf_init(&b, tiny, sizeof(tiny));
    x64_mov_ri64(&b, X64_RAX, UINT64_C(0x123456789abcdef0));
    CHECK(!x64_ok(&b));
    CHECK_EQ(b.overflow, 1);
}

#if defined(__x86_64__) || defined(_M_X64)
static void *x64_jit_alloc(size_t sz) {
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

typedef struct {
    uint64_t r[8];
    uint64_t pc;
    unsigned char v[32];
    unsigned char scratch[32];
    uint32_t f[8]; // flags: 0 or 1 each (xflag_guest)
    uint64_t pad;
    unsigned char q[4][16]; // vector registers the back end keeps in host registers (xvpin_guest)
} XTestState;

static uint64_t xtest_helper_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    XTestState *s = (XTestState *)state;
    s->r[7] += 1;
    return (a * 5u) ^ (b + 13u) ^ (c << 2);
}

static const IrHelper xtest_helper = {
    .name = "xtest_helper", .fn = xtest_helper_fn,
    .effects = IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, .id = 0, .version = 1,
};
static const IrHelper *const xtest_helpers[] = {&xtest_helper};
static const IrGuest xtest_guest = {
    .name = "xtest", .state_size = sizeof(XTestState),
    .pc_offset = (uint32_t)offsetof(XTestState, pc),
    .scratch_offset = (uint32_t)offsetof(XTestState, scratch),
    .scratch_size = sizeof(((XTestState *)0)->scratch),
    .helpers = xtest_helpers, .helper_count = 1,
};

typedef struct {
    unsigned char data[256];
    uint64_t ro_start;
} XTestRam;

static int xram_read(void *ctx, uint64_t addr, void *out, size_t size) {
    XTestRam *ram = (XTestRam *)ctx;
    if (size > sizeof(ram->data) || addr > sizeof(ram->data) - size) return IR_FAULT_MAPERR;
    memcpy(out, ram->data + addr, size);
    return 0;
}

static int xram_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    XTestRam *ram = (XTestRam *)ctx;
    if (size > sizeof(ram->data) || addr > sizeof(ram->data) - size) return IR_FAULT_MAPERR;
    if (ram->ro_start && addr + size > ram->ro_start) return IR_FAULT_ACCERR;
    memcpy(ram->data + addr, in, size);
    return 0;
}

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static void diff_x64_block(uint8_t *jit_page, size_t jit_sz, const IrBlock *b, const XTestState *init_st,
                           const XTestRam *init_ram, int use_linear) {
    char why[256];
    if (ir_check(b, why, sizeof(why)) != 0) {
        fprintf(stderr, "ir_check failed: %s\n", why);
        CHECK(0);
    }
    XTestState st_ref = *init_st, st_jit = *init_st;
    XTestRam ram_ref = *init_ram, ram_jit = *init_ram;
    IrMemory m_ref = {.ctx = &ram_ref, .delta = use_linear ? (uintptr_t)ram_ref.data : 0,
                      .limit = use_linear ? sizeof(ram_ref.data) : 0, .read = xram_read, .write = xram_write};
    IrMemory m_jit = {.ctx = &ram_jit, .delta = use_linear ? (uintptr_t)ram_jit.data : 0,
                      .limit = use_linear ? sizeof(ram_jit.data) : 0, .read = xram_read, .write = xram_write};

    IrInterp interp;
    ir_interp_init(&interp);
    IrExit ex_ref, ex_jit;
    memset(&ex_ref, 0xaa, sizeof(ex_ref));
    memset(&ex_jit, 0x55, sizeof(ex_jit));
    CHECK_EQ(ir_interp_run(&interp, b, &st_ref, &m_ref, &ex_ref), 0);
    ir_interp_destroy(&interp);

    size_t nbytes = 0;
    CHECK_EQ(ir_x64_emit(b, jit_page, jit_sz, &nbytes), 0);
    CHECK(nbytes > 0);

    uint64_t *vals = (uint64_t *)calloc(b->nops ? 2u * b->nops : 2u, sizeof(uint64_t));
    CHECK(vals != NULL);
    IrX64Fn fn = (IrX64Fn)(uintptr_t)jit_page;
    fn(&st_jit, &m_jit, &ex_jit, vals);
    free(vals);

    CHECK_EQ(ex_jit.kind, ex_ref.kind);
    CHECK_EQ(ex_jit.trap, ex_ref.trap);
    CHECK_EQ(ex_jit.fault, ex_ref.fault);
    CHECK_EQ(ex_jit.write, ex_ref.write);
    CHECK_EQ(ex_jit.insn, ex_ref.insn);
    CHECK_EQ(ex_jit.pc, ex_ref.pc);
    CHECK_EQ(ex_jit.info, ex_ref.info);
    CHECK_EQ(memcmp(&st_jit, &st_ref, sizeof(st_ref)), 0);
    CHECK_EQ(memcmp(ram_jit.data, ram_ref.data, sizeof(ram_ref.data)), 0);
}

static void test_live_ir_x64(void) {
    size_t jsz = 65536;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);

    XTestRam ram;
    uint64_t seed = UINT64_C(0x123456789abcdef1);
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)xorshift64(&seed);

    // 1. Memory + atomic + CALL/CALL_IF + EXIT_IF + V128 + float
    {
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x1000);
        IrValue addr = ir_get(&b, IR_I64, (uint32_t)offsetof(XTestState, r[0]));
        IrValue cond = ir_get(&b, IR_I32, (uint32_t)offsetof(XTestState, r[1]));
        IrValue ld = ir_load(&b, IR_I32, addr, 0);
        ir_store(&b, addr, ir_bin(&b, IR_ADD, ld, ir_const(&b, IR_I32, 77)), 0);
        ir_begin_insn(&b, 0x1004);
        IrValue rmw = ir_rmw(&b, IR_RMW_ADD, ir_const(&b, IR_I64, 32), ir_const(&b, IR_I64, 9), 0);
        ir_begin_insn(&b, 0x1008);
        IrValue h1 = ir_call(&b, &xtest_helper, IR_I64, rmw, addr, ir_const(&b, IR_I64, 3));
        IrValue h2 = ir_call_if(&b, cond, &xtest_helper, IR_I64, h1, addr);
        ir_put(&b, (uint32_t)offsetof(XTestState, r[2]), h1);
        ir_put(&b, (uint32_t)offsetof(XTestState, r[3]), h2);
        ir_begin_insn(&b, 0x100c);
        ir_exit_if(&b, ir_cmp(&b, IR_EQ, cond, ir_const(&b, IR_I32, 2)), IR_TRAP_NONE, 0x8888);
        ir_begin_insn(&b, 0x1010);
        ir_term_branch(&b, cond, 0x2000, 0x3000);

        for (int lin = 0; lin <= 1; ++lin) {
            XTestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = 16;
            for (uint64_t c = 0; c <= 2; ++c) { st.r[1] = c; diff_x64_block(jit, jsz, &b, &st, &ram, lin); }
            st.r[0] = 255; st.r[1] = 0;
            diff_x64_block(jit, jsz, &b, &st, &ram, lin);
        }
        ir_block_destroy(&b);
    }

    // 2. 300 random IrBlocks across all 4 integer widths + ir_optimize
    static const IrType types[] = {IR_I8, IR_I16, IR_I32, IR_I64};
    static const IrOpcode bin_ops[] = {IR_ADD, IR_SUB, IR_MUL, IR_AND, IR_OR, IR_XOR, IR_ANDN,
                                       IR_SHL, IR_SHR, IR_SAR, IR_ROL, IR_ROR,
                                       IR_UDIV, IR_UREM, IR_SDIV, IR_SREM};
    static const IrOpcode cmp_ops[] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES};
    for (int iter = 0; iter < 300; ++iter) {
        IrType ty = types[xorshift64(&seed) & 3u];
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x4000);
        IrValue pool[24];
        int np = 0;
        for (int r = 0; r < 4; ++r) pool[np++] = ir_get(&b, ty, (uint32_t)(r * 8u));
        for (int k = 0; k < 10 && np < 22; ++k) {
            IrValue a = pool[xorshift64(&seed) % (uint64_t)np];
            IrValue bv = pool[xorshift64(&seed) % (uint64_t)np];
            uint64_t pick = xorshift64(&seed) % 8u;
            if (pick < 5) pool[np++] = ir_bin(&b, bin_ops[xorshift64(&seed) % 16u], a, bv);
            else if (pick == 5) pool[np++] = ir_un(&b, (k & 1) ? IR_NOT : IR_NEG, a);
            else if (pick == 6) {
                IrValue cond = ir_cmp(&b, cmp_ops[xorshift64(&seed) % 6u], a, bv);
                IrValue c = pool[xorshift64(&seed) % (uint64_t)np];
                pool[np++] = ir_select(&b, cond, a, c);
            } else pool[np++] = ir_const(&b, ty, xorshift64(&seed));
        }
        for (int r = 0; r < 4; ++r) {
            IrValue v = pool[np - 1 - (r % np)];
            IrValue w = (ty == IR_I64) ? v : ir_conv(&b, (r & 1) ? IR_SEXT : IR_ZEXT, IR_I64, v);
            ir_put(&b, (uint32_t)((4 + r) * 8u), w);
        }
        ir_term_jump(&b, 0x4004);
        if (iter & 1) ir_optimize(&b);

        XTestState st;
        memset(&st, 0, sizeof(st));
        for (int r = 0; r < 8; ++r) st.r[r] = xorshift64(&seed);
        diff_x64_block(jit, jsz, &b, &st, &ram, 1);
        ir_block_destroy(&b);
    }

    // 3. Red-team edge cases: canary overflow, IR_OP_COLD + fault, LOAD/STORE_STATE,
    //    UMULH/SMULH/UDIV2/SREM2/BSWAP/CLZ/CTZ/POPCNT/PARITY8, V128 + FP NaN, RO/OOB atomics
    {
        XTestRam r2;
        memset(&r2, 0, sizeof(r2));
        for (size_t i = 0; i < sizeof(r2.data); ++i) r2.data[i] = (unsigned char)(i * 19u + 7u);
        r2.ro_start = 192;

        // 3a. Exact-fit buffer canary fuzzing
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x5000);
        IrValue a = ir_get(&b, IR_I64, 0);
        IrValue bv = ir_get(&b, IR_I64, 8);
        ir_put(&b, 16, ir_bin(&b, IR_ADD, a, bv));
        ir_term_jump(&b, 0x5004);
        uint8_t full[512];
        size_t exact = 0;
        CHECK_EQ(ir_x64_emit(&b, full, sizeof(full), &exact), 0);
        for (size_t cap = 0; cap <= exact; ++cap) {
            uint8_t guarded[520];
            memset(guarded, 0xa5, sizeof(guarded));
            size_t got = 0;
            int rc = ir_x64_emit(&b, guarded + 4, cap, &got);
            CHECK_EQ(guarded[0], 0xa5u);
            CHECK_EQ(guarded[3], 0xa5u);
            CHECK_EQ(guarded[4 + cap], 0xa5u);
            CHECK_EQ(guarded[5 + cap], 0xa5u);
            if (cap < exact) CHECK_EQ(rc, -1);
            else { CHECK_EQ(rc, 0); CHECK_EQ(got, exact); }
        }
        ir_block_destroy(&b);

        // 3b. IR_OP_COLD + fault + LOAD_STATE/STORE_STATE + RO/OOB CMPXCHG
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x5100);
        IrValue addr = ir_get(&b, IR_I64, 0);
        ir_put(&b, 16, ir_bin(&b, IR_ADD, addr, ir_const(&b, IR_I64, 111)));
        ir_begin_insn(&b, 0x5104);
        IrValue old = ir_cmpxchg(&b, addr, ir_const(&b, IR_I64, 0), ir_const(&b, IR_I64, 0xbeef), 0);
        ir_put(&b, 16, old);
        ir_begin_insn(&b, 0x5108);
        ir_load_state(&b, ir_const(&b, IR_I64, 8), (uint32_t)offsetof(XTestState, scratch), 24, 0);
        ir_store_state(&b, ir_const(&b, IR_I64, 64), (uint32_t)offsetof(XTestState, scratch), 24, IR_NONE, 0);
        ir_term_jump(&b, 0x510c);
        ir_optimize(&b);

        uint64_t addrs[] = {16, 200, 255, UINT64_MAX}; // RW, RO write-fault, OOB read-fault, wraparound
        for (size_t i = 0; i < 4; ++i) {
            XTestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = addrs[i];
            diff_x64_block(jit, jsz, &b, &st, &r2, 0);
            if (addrs[i] < 192 || addrs[i] >= 255) diff_x64_block(jit, jsz, &b, &st, &r2, 1);
        }
        ir_block_destroy(&b);

        // 3c. UMULH/SMULH/UDIV2/SREM2/BSWAP/CLZ/CTZ/POPCNT/PARITY8 + V128 + FP NaN
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x5200);
        IrValue x = ir_get(&b, IR_I64, 0);
        IrValue y = ir_get(&b, IR_I64, 8);
        IrValue z = ir_get(&b, IR_I64, 16);
        ir_put(&b, 24, ir_bin(&b, IR_UMULH, x, y));
        ir_put(&b, 32, ir_bin(&b, IR_SMULH, x, y));
        ir_put(&b, 40, ir_div2(&b, IR_UDIV2, z, x, y));
        ir_put(&b, 48, ir_bin(&b, IR_ADD, ir_un(&b, IR_BSWAP, x),
                              ir_bin(&b, IR_ADD, ir_un(&b, IR_CLZ, x), ir_un(&b, IR_CTZ, y))));
        ir_put(&b, 56, ir_un(&b, IR_FSQRT, x));
        IrValue va = ir_get(&b, IR_V128, (uint32_t)offsetof(XTestState, v[0]));
        IrValue vb = ir_get(&b, IR_V128, (uint32_t)offsetof(XTestState, v[16]));
        ir_put(&b, (uint32_t)offsetof(XTestState, v[0]), ir_vec(&b, IR_VADD, 2, va, vb));
        ir_term_trap(&b, IR_TRAP_BREAKPOINT, 0x5204, 0x77);

        XTestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = UINT64_C(0xc024000000000000); // -10.0 -> sqrt gives canonical qNaN
        st.r[1] = 17;
        st.r[2] = 3;
        for (size_t i = 0; i < 32; ++i) st.v[i] = (unsigned char)(i * 11u + 1u);
        diff_x64_block(jit, jsz, &b, &st, &r2, 1);
        ir_block_destroy(&b);
    }

    munmap(jit, jsz);
}

// ---- Integer instruction selection (refactor/56-host-emit.md, "整数指令选择") ------------------
// Random blocks of mixed integer widths against the interpreter: operations on registers and on
// immediates at the imm8/imm32 boundaries, shifts by constants and by values, conversions (the
// register invariant: TRUNC and ZEXT that make no code), comparisons of every kind used as a value,
// by a SELECT, by an EXIT_IF and by the block's branch (the compare made at its use), and, in the
// JIT's form (ir_x64_emit_jit), guest loads and stores with values alive across them, some of which
// fault, with PUTs the optimizer made cold in between.

typedef struct {
    unsigned char data[8192];
    uint64_t ro_start;
} XBigRam;

static int xbig_read(void *ctx, uint64_t addr, void *out, size_t size) {
    XBigRam *ram = (XBigRam *)ctx;
    if (size > sizeof(ram->data) || addr > sizeof(ram->data) - size) return IR_FAULT_MAPERR;
    memcpy(out, ram->data + addr, size);
    return 0;
}

static int xbig_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    XBigRam *ram = (XBigRam *)ctx;
    if (size > sizeof(ram->data) || addr > sizeof(ram->data) - size) return IR_FAULT_MAPERR;
    if (ram->ro_start && addr + size > ram->ro_start) return IR_FAULT_ACCERR;
    memcpy(ram->data + addr, in, size);
    return 0;
}

static void *xbig_page_host(void *ctx, uint64_t page_addr, int write, int *cow_split) {
    XBigRam *ram = (XBigRam *)ctx;
    (void)write;
    *cow_split = 0;
    return page_addr + 4096u <= sizeof(ram->data) ? ram->data + page_addr : NULL;
}

enum { XISEL_PLAIN, XISEL_FAST_CALLBACKS, XISEL_FAST_LINEAR, XISEL_FAST_PAGES };

static IrJitFastCtx xisel_fast;
static uint64_t xisel_blocks, xisel_faults, xisel_side_exits;

// Runs `b` in the interpreter and as native code from the same state and memory; everything a
// guest could see afterwards must be the same.
static void diff_x64_isel(uint8_t *jit_page, size_t jit_sz, const IrBlock *b, const XTestState *init_st,
                          const XBigRam *init_ram, int mode) {
    static XBigRam ram_ref, ram_jit;
    char why[256];
    if (ir_check(b, why, sizeof(why)) != 0) {
        fprintf(stderr, "ir_check failed: %s\n", why);
        ir_print(b, stderr);
        CHECK(0);
        return;
    }
    XTestState st_ref = *init_st, st_jit = *init_st;
    ram_ref = *init_ram;
    ram_jit = *init_ram;
    int linear = mode == XISEL_PLAIN || mode == XISEL_FAST_LINEAR;
    IrMemory m_ref = {.ctx = &ram_ref, .delta = linear ? (uintptr_t)ram_ref.data : 0,
                      .limit = linear ? sizeof(ram_ref.data) : 0, .read = xbig_read, .write = xbig_write};
    IrMemory m_jit = {.ctx = &ram_jit, .delta = linear ? (uintptr_t)ram_jit.data : 0,
                      .limit = linear ? sizeof(ram_jit.data) : 0, .read = xbig_read, .write = xbig_write};

    IrInterp interp;
    ir_interp_init(&interp);
    IrExit ex_ref, ex_jit;
    memset(&ex_ref, 0xaa, sizeof(ex_ref));
    memset(&ex_jit, 0x55, sizeof(ex_jit));
    CHECK_EQ(ir_interp_run(&interp, b, &st_ref, &m_ref, &ex_ref), 0);
    ir_interp_destroy(&interp);

    size_t nbytes = 0;
    uint64_t *vals = (uint64_t *)calloc(b->nops ? 2u * b->nops : 2u, sizeof(uint64_t));
    CHECK(vals != NULL);
    if (mode == XISEL_PLAIN) {
        CHECK_EQ(ir_x64_emit(b, jit_page, jit_sz, &nbytes), 0);
        ((IrX64Fn)(uintptr_t)jit_page)(&st_jit, &m_jit, &ex_jit, vals);
    } else {
        CHECK_EQ(ir_x64_emit_jit(b, jit_page, jit_sz, &nbytes), 0);
        memset(&xisel_fast, 0, sizeof(xisel_fast));
        ir_jit_tlb_flush(&xisel_fast);
        ir_jit_chain_flush(&xisel_fast);
        xisel_fast.exit = &ex_jit;
        xisel_fast.values = vals;
        if (mode == XISEL_FAST_PAGES) {
            xisel_fast.page_ctx = &ram_jit;
            xisel_fast.page_host = xbig_page_host;
        }
        ((IrJitBlockFn)(uintptr_t)jit_page)(&st_jit, &m_jit, &ex_jit, vals, &xisel_fast);
    }
    free(vals);

    int same = ex_jit.kind == ex_ref.kind && ex_jit.insn == ex_ref.insn && ex_jit.pc == ex_ref.pc &&
               ex_jit.info == ex_ref.info && memcmp(&st_jit, &st_ref, sizeof(st_ref)) == 0 &&
               memcmp(ram_jit.data, ram_ref.data, sizeof(ram_ref.data)) == 0;
    if (ex_ref.kind == IR_EXIT_FAULT) same = same && ex_jit.fault == ex_ref.fault && ex_jit.write == ex_ref.write;
    if (ex_ref.kind == IR_EXIT_TRAP) same = same && ex_jit.trap == ex_ref.trap;
    if (!same) {
        fprintf(stderr, "isel mismatch (mode %d): exit kind %u/%u insn %u/%u pc %llx/%llx info %llx/%llx\n", mode,
                ex_jit.kind, ex_ref.kind, ex_jit.insn, ex_ref.insn, (unsigned long long)ex_jit.pc,
                (unsigned long long)ex_ref.pc, (unsigned long long)ex_jit.info, (unsigned long long)ex_ref.info);
        for (int r = 0; r < 8; ++r)
            fprintf(stderr, "  r%d in %016llx jit %016llx ref %016llx\n", r, (unsigned long long)init_st->r[r],
                    (unsigned long long)st_jit.r[r], (unsigned long long)st_ref.r[r]);
        ir_print(b, stderr);
    }
    CHECK(same);
    ++xisel_blocks;
    if (ex_ref.kind == IR_EXIT_FAULT) ++xisel_faults;
    if (ex_ref.kind == IR_EXIT_JUMP && ex_ref.pc >= 0x9000u && ex_ref.pc < 0xa000u) ++xisel_side_exits;
}

typedef struct {
    IrBlock *b;
    uint64_t *seed;
    IrValue pool[96];
    int np;
    IrValue conds[32];
    int nc;
} XGen;

static const IrType xgen_types[] = {IR_I8, IR_I16, IR_I32, IR_I64};

static uint64_t xgen_rand(XGen *g, uint64_t n) { return xorshift64(g->seed) % n; }

// A constant at an edge of the immediate forms, or any.
static uint64_t xgen_edge(XGen *g) {
    static const uint64_t edges[] = {
        0, 1, 2, 0x7f, 0x80, 0x81, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x10000,
        0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, UINT64_C(0x100000000),
        UINT64_C(0xffffffff7fffffff), UINT64_C(0xffffffff80000000), UINT64_C(0xffffffffffffff80),
        UINT64_C(0xffffffffffffff7f), UINT64_C(0x7fffffffffffffff), UINT64_C(0x8000000000000000), UINT64_MAX,
        7, 8, 15, 16, 31, 32, 33, 63, 64,
    };
    uint64_t pick = xgen_rand(g, sizeof(edges) / sizeof(edges[0]) + 4u);
    return pick < sizeof(edges) / sizeof(edges[0]) ? edges[pick] : xorshift64(g->seed);
}

static IrValue xgen_as(XGen *g, IrValue v, IrType to) {
    IrType from = ir_value_type(g->b, v);
    if (from == to) return v;
    if (ir_type_bytes(to) < ir_type_bytes(from)) return ir_conv(g->b, IR_TRUNC, to, v);
    return ir_conv(g->b, xgen_rand(g, 2) ? IR_SEXT : IR_ZEXT, to, v);
}

// An operand of type `ty`: a value of the pool (converted), now and then a constant.
static IrValue xgen_operand(XGen *g, IrType ty, unsigned const_in) {
    if (const_in && xgen_rand(g, const_in) == 0) return ir_const(g->b, ty, xgen_edge(g));
    return xgen_as(g, g->pool[xgen_rand(g, (uint64_t)g->np)], ty);
}

static void xgen_push(XGen *g, IrValue v) {
    if (g->np < (int)(sizeof(g->pool) / sizeof(g->pool[0]))) g->pool[g->np++] = v;
    else g->pool[4 + xgen_rand(g, (uint64_t)g->np - 4u)] = v;
}

static IrValue xgen_cmp(XGen *g) {
    static const IrOpcode cmp_ops[] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES};
    IrType sty = xgen_types[xgen_rand(g, 4)];
    IrValue c;
    if (xgen_rand(g, 4) == 0) { // (x & y) == 0, != 0: a TEST where the comparison is deferred
        IrType ty = xgen_rand(g, 2) ? IR_I32 : IR_I64;
        IrValue x = xgen_operand(g, ty, 0);
        IrValue m = ir_bin(g->b, IR_AND, x, xgen_operand(g, ty, 2));
        if (xgen_rand(g, 6) == 0) xgen_push(g, m); // the AND has another use: no TEST
        c = ir_cmp(g->b, xgen_rand(g, 2) ? IR_EQ : IR_NE, m, ir_const(g->b, ty, 0));
    } else {
        IrValue x = xgen_operand(g, sty, 8), y = xgen_operand(g, sty, 3);
        c = ir_cmp(g->b, cmp_ops[xgen_rand(g, 6)], xgen_rand(g, 5) ? x : y, xgen_rand(g, 9) ? y : x);
    }
    if (g->nc < (int)(sizeof(g->conds) / sizeof(g->conds[0]))) g->conds[g->nc++] = c;
    return c;
}

// A condition: a comparison made now, one made earlier (operations lie between it and its use), or
// any i32.
static IrValue xgen_cond(XGen *g) {
    uint64_t pick = xgen_rand(g, 8);
    if (pick < 4) return xgen_cmp(g);
    if (pick < 7 && g->nc) return g->conds[xgen_rand(g, (uint64_t)g->nc)];
    return xgen_operand(g, IR_I32, 0);
}

static void xgen_block(IrBlock *b, uint64_t *seed, int steps, int with_mem) {
    static const IrOpcode bin_ops[] = {IR_ADD, IR_SUB, IR_MUL, IR_AND, IR_OR, IR_XOR, IR_ANDN};
    static const IrOpcode shift_ops[] = {IR_SHL, IR_SHR, IR_SAR, IR_ROL, IR_ROR};
    XGen gen = {.b = b, .seed = seed};
    XGen *g = &gen;
    uint64_t pc = 0x4000;
    ir_begin_insn(b, pc);
    for (int r = 0; r < 4; ++r) g->pool[g->np++] = ir_get(b, IR_I64, (uint32_t)(r * 8u));
    for (int k = 0; k < steps; ++k) {
        ir_begin_insn(b, pc += 4); // one exit point an instruction, before its PUT
        IrType ty = xgen_types[xgen_rand(g, 4)];
        uint64_t pick = xgen_rand(g, with_mem ? 20u : 16u);
        if (pick < 5) {
            IrValue x = xgen_operand(g, ty, 6);
            IrValue y = xgen_rand(g, 8) == 0 ? x : xgen_operand(g, ty, 2);
            xgen_push(g, ir_bin(b, bin_ops[xgen_rand(g, 7)], x, y));
        } else if (pick < 7) {
            IrType cty = xgen_types[xgen_rand(g, 4)];
            xgen_push(g, ir_bin(b, shift_ops[xgen_rand(g, 5)], xgen_operand(g, ty, 8), xgen_operand(g, cty, 2)));
        } else if (pick == 7) {
            xgen_push(g, ir_un(b, xgen_rand(g, 2) ? IR_NOT : IR_NEG, xgen_operand(g, ty, 8)));
        } else if (pick == 8) {
            xgen_push(g, xgen_operand(g, ty, 0)); // a conversion kept for its own sake
        } else if (pick == 9) {
            xgen_push(g, xgen_cmp(g)); // a comparison as a value
        } else if (pick < 12) {
            IrValue c = xgen_cond(g);
            IrValue x = xgen_operand(g, ty, 5), y = xgen_operand(g, ty, 5);
            xgen_push(g, ir_select(b, c, x, y));
        } else if (pick < 14) {
            IrValue c = xgen_cond(g);
            if (xgen_rand(g, 6) == 0) ir_exit_if(b, c, IR_TRAP_DIVIDE, 0x77u + (uint64_t)k);
            else ir_exit_if(b, c, IR_TRAP_NONE, 0x9000u + (uint64_t)k * 4u);
        } else if (pick < 16) {
            // A PUT that a later one overwrites: cold once optimized, applied when the block leaves early.
            IrValue v = g->pool[xgen_rand(g, (uint64_t)g->np)];
            ir_put(b, (uint32_t)((4 + xgen_rand(g, 4)) * 8u), v);
        } else {
            // Guest memory: mostly inside the RAM, sometimes past its end (a fault).
            IrValue base = xgen_operand(g, IR_I64, 0);
            uint64_t mask = xgen_rand(g, 12) == 0 ? 0x3fffu : 0x1fffu;
            IrValue addr = ir_bin(b, IR_AND, base, ir_const(b, IR_I64, mask));
            if (xgen_rand(g, 2)) addr = ir_bin(b, IR_ADD, addr, ir_const(b, IR_I64, xgen_rand(g, 64)));
            if (pick < 18) xgen_push(g, ir_load(b, ty, addr, 0));
            else ir_store(b, addr, xgen_operand(g, ty, 4), 0);
        }
    }
    ir_begin_insn(b, pc += 4);
    for (int r = 0; r < 4; ++r) ir_put(b, (uint32_t)((4 + r) * 8u), g->pool[xgen_rand(g, (uint64_t)g->np)]);
    ir_begin_insn(b, pc += 4);
    if (xgen_rand(g, 4) == 0) ir_term_jump(b, 0x8000);
    else ir_term_branch(b, xgen_cond(g), 0x8000, 0x8800);
}

static void xisel_state(XTestState *st, uint64_t *seed) {
    memset(st, 0, sizeof(*st));
    for (int r = 0; r < 8; ++r) {
        uint64_t pick = xorshift64(seed) % 4u;
        st->r[r] = pick == 0 ? xorshift64(seed) & 0xffu : pick == 1 ? (uint64_t)(int64_t)(int32_t)xorshift64(seed)
                                                                    : xorshift64(seed);
    }
}

static void test_x64_isel(void) {
    size_t jsz = 1u << 20;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);
    static XBigRam ram;
    uint64_t seed = UINT64_C(0x6973656c2d783634);
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)xorshift64(&seed);

    // 1. Random blocks: both emitters, with and without the optimizer (which marks PUTs cold).
    for (int iter = 0; iter < 6000; ++iter) {
        int mode = iter % 4;
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        xgen_block(&b, &seed, 6 + (int)(xorshift64(&seed) % 40u), mode != XISEL_PLAIN);
        if ((iter / 4) & 1) ir_optimize(&b);
        ram.ro_start = mode == XISEL_FAST_CALLBACKS ? 6000u : 0u;
        for (int run = 0; run < 3; ++run) {
            XTestState st;
            xisel_state(&st, &seed);
            diff_x64_isel(jit, jsz, &b, &st, &ram, mode);
        }
        ir_block_destroy(&b);
    }

    // 2. Every comparison of every width at its edges, as a value, a SELECT's condition, an
    //    EXIT_IF's and the branch's, with an operation between the comparison and each use.
    static const IrOpcode cmp_ops[] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES};
    static const uint64_t edge[] = {0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000,
                                    0xffffffff, UINT64_C(0x100000000), UINT64_C(0x7fffffffffffffff),
                                    UINT64_C(0x8000000000000000), UINT64_MAX};
    for (unsigned t = 0; t < 4; ++t) {
        for (unsigned c = 0; c < 6; ++c) {
            for (unsigned form = 0; form < 5; ++form) { // reg/reg, reg/imm, imm/reg, same operand, AND then 0
                IrType ty = xgen_types[t];
                IrBlock b;
                ir_block_init(&b, &xtest_guest);
                ir_begin_insn(&b, 0x4000);
                IrValue x = ir_get(&b, IR_I64, 0), y = ir_get(&b, IR_I64, 8);
                if (ty != IR_I64) {
                    x = ir_conv(&b, IR_TRUNC, ty, x);
                    y = ir_conv(&b, IR_TRUNC, ty, y);
                }
                IrValue k = ir_const(&b, ty, edge[(t * 7u + c * 3u + form) % 15u]);
                IrValue cv;
                if (form == 4) {
                    IrType wty = ty == IR_I64 ? IR_I64 : IR_I32;
                    IrValue wx = ty == wty ? x : ir_conv(&b, IR_ZEXT, wty, x), wy = ty == wty ? y : ir_conv(&b, IR_SEXT, wty, y);
                    cv = ir_cmp(&b, cmp_ops[c], ir_bin(&b, IR_AND, wx, (c & 1) ? wy : ir_const(&b, wty, 0x80u)),
                                ir_const(&b, wty, 0));
                } else {
                    cv = ir_cmp(&b, cmp_ops[c], form == 2 ? k : x, form == 1 ? k : form == 3 ? x : y);
                }
                IrValue between = ir_bin(&b, IR_SUB, ir_get(&b, IR_I64, 16), ir_get(&b, IR_I64, 24)); // sets flags
                IrValue sel = ir_select(&b, cv, ir_get(&b, IR_I64, 16), between);
                ir_begin_insn(&b, 0x4004);
                ir_exit_if(&b, cv, IR_TRAP_NONE, 0x9000);
                ir_put(&b, 32, sel);
                if (c & 1) ir_put(&b, 40, cv); // the 0/1 itself: not deferred
                ir_begin_insn(&b, 0x4008);
                ir_term_branch(&b, cv, 0x8000, 0x8800);
                for (unsigned i = 0; i < 15; ++i) {
                    for (unsigned j = 0; j < 15; ++j) {
                        XTestState st;
                        memset(&st, 0, sizeof(st));
                        st.r[0] = edge[i];
                        st.r[1] = edge[j];
                        st.r[2] = 0x1111;
                        st.r[3] = 0x2222 + i;
                        diff_x64_isel(jit, jsz, &b, &st, &ram, (i + j) & 1 ? XISEL_FAST_LINEAR : XISEL_PLAIN);
                    }
                }
                ir_block_destroy(&b);
            }
        }
    }

    // 3. Values in every pool register alive across a load whose slow path calls C (no extent, no
    //    TLB: every access), then across one that faults: the registers come back, and the state at
    //    the fault is the one before the faulting instruction.
    for (int faulting = 0; faulting <= 1; ++faulting) {
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x4000);
        IrValue live[8];
        for (int r = 0; r < 8; ++r)
            live[r] = ir_bin(&b, IR_ADD, ir_get(&b, IR_I64, (uint32_t)((r & 3) * 8)), ir_const(&b, IR_I64, 0x101u * (uint64_t)(r + 1)));
        ir_put(&b, 32, live[0]); // cold after ir_optimize: insn 2 overwrites it
        ir_begin_insn(&b, 0x4004);
        IrValue ld = ir_load(&b, IR_I32, ir_get(&b, IR_I64, 0), 0);
        ir_store(&b, ir_bin(&b, IR_ADD, ir_get(&b, IR_I64, 8), ir_const(&b, IR_I64, 8)), live[3], 0);
        ir_begin_insn(&b, 0x4008);
        IrValue sum = ir_conv(&b, IR_ZEXT, IR_I64, ld);
        for (int r = 0; r < 8; ++r) sum = ir_bin(&b, IR_XOR, ir_bin(&b, IR_ADD, sum, live[r]), ir_const(&b, IR_I64, (uint64_t)r));
        ir_put(&b, 32, sum);
        ir_term_jump(&b, 0x8000);
        ir_optimize(&b);
        XTestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 64;
        st.r[1] = faulting ? sizeof(ram.data) - 4u : 128;
        st.r[2] = UINT64_C(0x0123456789abcdef);
        st.r[3] = UINT64_C(0xfedcba9876543210);
        ram.ro_start = 0;
        uint64_t before = xisel_faults;
        for (int mode = XISEL_FAST_CALLBACKS; mode <= XISEL_FAST_PAGES; ++mode) diff_x64_isel(jit, jsz, &b, &st, &ram, mode);
        CHECK_EQ(xisel_faults - before, faulting ? 3u : 0u);
        ir_block_destroy(&b);
    }

    // The random blocks reached what they are for.
    CHECK(xisel_blocks > 20000u);
    CHECK(xisel_faults > 200u);
    CHECK(xisel_side_exits > 500u);
    munmap(jit, jsz);
}

// ---- Flags (refactor/56-host-emit.md, "条件标志") ------------------------------------------------
// A guest whose flags are slots of 0 or 1 (IrGuest.flags_bool), as AArch64's and AArch32's N, Z, C
// and V are: the back end writes a comparison there with a SETcc to the slot's byte, takes the flags
// of the ADD, SUB or logical instruction that made a result for the comparisons that follow it, and
// makes one CMP or TEST serve several of them. Against the interpreter: every comparison (the new
// IR_ADDV and IR_SUBV among them) of the operands, of them exchanged and of the result with zero,
// written to flag slots, read back, inverted, selected on, left on and branched on, with operations
// that keep the host's flags and operations that do not in between, some of which fault.

static const IrGuest xflag_guest = {
    .name = "xflag", .state_size = sizeof(XTestState),
    .pc_offset = (uint32_t)offsetof(XTestState, pc),
    .scratch_offset = (uint32_t)offsetof(XTestState, scratch),
    .scratch_size = sizeof(((XTestState *)0)->scratch),
    .flags_offset = (uint32_t)offsetof(XTestState, f),
    .flags_size = sizeof(((XTestState *)0)->f),
    .flags_bool = 1,
    .helpers = xtest_helpers, .helper_count = 1,
};

// The same with vector registers the back end keeps in host registers (section 4 of test_x64_flags).
static const IrGuest xflagpin_guest = {
    .name = "xflagpin", .state_size = sizeof(XTestState),
    .pc_offset = (uint32_t)offsetof(XTestState, pc),
    .scratch_offset = (uint32_t)offsetof(XTestState, scratch),
    .scratch_size = sizeof(((XTestState *)0)->scratch),
    .flags_offset = (uint32_t)offsetof(XTestState, f),
    .flags_size = sizeof(((XTestState *)0)->f),
    .flags_bool = 1,
    .vpinned_offsets = {(uint16_t)offsetof(XTestState, q[0]), (uint16_t)offsetof(XTestState, q[1]),
                        (uint16_t)offsetof(XTestState, q[2]), (uint16_t)offsetof(XTestState, q[3])},
    .vpinned_count = 4,
    .helpers = xtest_helpers, .helper_count = 1,
};

enum { XFLAG_CMPS = 8 };
static const IrOpcode xflag_cmps[XFLAG_CMPS] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES, IR_ADDV, IR_SUBV};

static uint32_t xflag_slot(unsigned j) { return (uint32_t)(offsetof(XTestState, f) + 4u * (j & 7u)); }

// Comparison `op` of pair `pair` of (a, b, res, 0): the operands, exchanged, the result with zero
// either way round, the result with an operand either way round.
static IrValue xflag_cmp(IrBlock *b, unsigned op, unsigned pair, IrValue x, IrValue y, IrValue res) {
    IrValue zero = ir_const(b, ir_value_type(b, x), 0);
    IrValue l, r;
    switch (pair % 8u) {
    case 0: l = x, r = y; break;
    case 1: l = y, r = x; break;
    case 2: l = res, r = zero; break;
    case 3: l = zero, r = res; break;
    case 4: l = res, r = x; break;
    case 5: l = x, r = res; break;
    case 6: l = res, r = y; break;
    default: l = y, r = res; break;
    }
    return ir_cmp(b, xflag_cmps[op % XFLAG_CMPS], l, r);
}

typedef struct {
    IrBlock *b;
    uint64_t *seed;
    IrValue ints[48];
    int ni;
    IrValue bools[48];
    int nb;
} XFlagGen;

static uint64_t xflag_rand(XFlagGen *g, uint64_t n) { return xorshift64(g->seed) % n; }
static IrValue xflag_bool(XFlagGen *g) { return g->bools[xflag_rand(g, (uint64_t)g->nb)]; }
static void xflag_push_bool(XFlagGen *g, IrValue v) {
    if (g->nb < 48) g->bools[g->nb++] = v;
    else g->bools[xflag_rand(g, 48)] = v;
}
static IrValue xflag_int(XFlagGen *g, IrType ty, unsigned const_in) {
    static const uint64_t edges[] = {0, 1, 2, 0x7f, 0x80, 0x7fffffff, 0x80000000, 0xffffffff,
                                     UINT64_C(0x7fffffffffffffff), UINT64_C(0x8000000000000000), UINT64_MAX};
    if (const_in && xflag_rand(g, const_in) == 0) return ir_const(g->b, ty, edges[xflag_rand(g, 11)]);
    IrValue v = g->ints[xflag_rand(g, (uint64_t)g->ni)];
    IrType from = ir_value_type(g->b, v);
    if (from == ty) return v;
    return ty == IR_I32 ? ir_conv(g->b, IR_TRUNC, ty, v) : ir_conv(g->b, xflag_rand(g, 2) ? IR_SEXT : IR_ZEXT, ty, v);
}
static void xflag_push_int(XFlagGen *g, IrValue v) {
    if (g->ni < 48) g->ints[g->ni++] = v;
    else g->ints[4 + xflag_rand(g, 44)] = v;
}

static void xflag_block(IrBlock *b, uint64_t *seed, int steps, int with_mem) {
    static const IrOpcode makers[] = {IR_SUB, IR_SUB, IR_SUB, IR_ADD, IR_ADD, IR_AND, IR_OR, IR_XOR};
    XFlagGen gen = {.b = b, .seed = seed};
    XFlagGen *g = &gen;
    uint64_t pc = 0x4000;
    ir_begin_insn(b, pc);
    for (int r = 0; r < 4; ++r) g->ints[g->ni++] = ir_get(b, IR_I64, (uint32_t)(r * 8u));
    for (unsigned j = 0; j < 4; ++j) g->bools[g->nb++] = ir_get(b, IR_I32, xflag_slot(j));
    for (int k = 0; k < steps; ++k) {
        ir_begin_insn(b, pc += 4);
        uint64_t pick = xflag_rand(g, with_mem ? 16u : 14u);
        if (pick < 6) {
            // A flag-setting instruction: the result (used later or not), then some of its flags.
            IrType ty = xflag_rand(g, 2) ? IR_I32 : IR_I64;
            IrValue x = xflag_int(g, ty, 8), y = xflag_rand(g, 10) == 0 ? x : xflag_int(g, ty, 3);
            IrValue res = ir_bin(b, makers[xflag_rand(g, 8)], x, y);
            unsigned n = 1u + (unsigned)xflag_rand(g, 5);
            IrValue flags[5];
            for (unsigned f = 0; f < n; ++f) flags[f] = xflag_cmp(b, (unsigned)xflag_rand(g, 8), (unsigned)xflag_rand(g, 8), x, y, res);
            if (xflag_rand(g, 3) == 0) ir_put(b, (uint32_t)((4 + xflag_rand(g, 4)) * 8u), xflag_int(g, IR_I64, 0)); // keeps the flags
            for (unsigned f = 0; f < n; ++f) {
                if (xflag_rand(g, 4)) ir_put(b, xflag_slot((unsigned)xflag_rand(g, 8)), flags[f]);
                if (xflag_rand(g, 2)) xflag_push_bool(g, flags[f]);
            }
            if (xflag_rand(g, 2)) xflag_push_int(g, res);
        } else if (pick < 8) {
            // What a front end makes of conditions: inverted, combined, compared, selected.
            IrValue x = xflag_bool(g), y = xflag_bool(g), v;
            switch (xflag_rand(g, 6)) {
            case 0: v = ir_bin(b, IR_XOR, x, ir_const(b, IR_I32, 1)); break;
            case 1: v = ir_cmp(b, IR_EQ, x, ir_const(b, IR_I32, 0)); break;
            case 2: v = ir_cmp(b, IR_NE, x, ir_const(b, IR_I32, 0)); break;
            case 3: v = ir_bin(b, xflag_rand(g, 2) ? IR_AND : IR_OR, x, y); break;
            case 4: v = ir_cmp(b, IR_EQ, x, y); break;
            default: v = ir_select(b, xflag_bool(g), x, y); break;
            }
            xflag_push_bool(g, v);
            if (xflag_rand(g, 2)) ir_put(b, xflag_slot((unsigned)xflag_rand(g, 8)), v);
        } else if (pick == 8) {
            xflag_push_bool(g, ir_get(b, IR_I32, xflag_slot((unsigned)xflag_rand(g, 8))));
        } else if (pick < 11) {
            IrType ty = xflag_rand(g, 2) ? IR_I32 : IR_I64;
            xflag_push_int(g, ir_select(b, xflag_bool(g), xflag_int(g, ty, 5), xflag_int(g, ty, 5)));
        } else if (pick < 13) {
            if (xflag_rand(g, 6) == 0) ir_exit_if(b, xflag_bool(g), IR_TRAP_DIVIDE, 0x77u + (uint64_t)k);
            else ir_exit_if(b, xflag_bool(g), IR_TRAP_NONE, 0x9000u + (uint64_t)k * 4u);
        } else if (pick == 13) {
            ir_put(b, xflag_slot((unsigned)xflag_rand(g, 8)), xflag_rand(g, 3) ? xflag_bool(g) : ir_const(b, IR_I32, xflag_rand(g, 2)));
        } else {
            IrValue addr = ir_bin(b, IR_AND, xflag_int(g, IR_I64, 0), ir_const(b, IR_I64, xflag_rand(g, 10) == 0 ? 0x3fffu : 0x1fffu));
            if (pick == 14) xflag_push_int(g, ir_load(b, IR_I64, addr, 0));
            else ir_store(b, addr, xflag_int(g, IR_I32, 4), 0);
        }
    }
    ir_begin_insn(b, pc += 4);
    for (int r = 0; r < 4; ++r) ir_put(b, (uint32_t)((4 + r) * 8u), xflag_int(g, IR_I64, 0));
    ir_begin_insn(b, pc += 4);
    if (xflag_rand(g, 5) == 0) ir_term_jump(b, 0x8000);
    else ir_term_branch(b, xflag_bool(g), 0x8000, 0x8800);
}

static void test_x64_flags(void) {
    size_t jsz = 1u << 20;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);
    static XBigRam ram;
    uint64_t seed = UINT64_C(0x666c6167732d7836);
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)xorshift64(&seed);
    static const uint64_t edge[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7ffffffe, 0x7fffffff, 0x80000000, 0x80000001,
                                    0xfffffffe, 0xffffffff, UINT64_C(0x100000000), UINT64_C(0x7ffffffffffffffe),
                                    UINT64_C(0x7fffffffffffffff), UINT64_C(0x8000000000000000),
                                    UINT64_C(0x8000000000000001), UINT64_MAX - 1u, UINT64_MAX};
    enum { NEDGE = sizeof(edge) / sizeof(edge[0]) };

    // 0. What IR_ADDV and IR_SUBV are, against the compiler's own overflow checks.
    for (unsigned i = 0; i < NEDGE; ++i) {
        for (unsigned j = 0; j < NEDGE; ++j) {
            int32_t r32;
            int64_t r64;
            CHECK_EQ(ir_op_addv(IR_I32, (uint32_t)edge[i], (uint32_t)edge[j]),
                     (uint64_t)__builtin_add_overflow((int32_t)edge[i], (int32_t)edge[j], &r32));
            CHECK_EQ(ir_op_subv(IR_I32, (uint32_t)edge[i], (uint32_t)edge[j]),
                     (uint64_t)__builtin_sub_overflow((int32_t)edge[i], (int32_t)edge[j], &r32));
            CHECK_EQ(ir_op_addv(IR_I64, edge[i], edge[j]),
                     (uint64_t)__builtin_add_overflow((int64_t)edge[i], (int64_t)edge[j], &r64));
            CHECK_EQ(ir_op_subv(IR_I64, edge[i], edge[j]),
                     (uint64_t)__builtin_sub_overflow((int64_t)edge[i], (int64_t)edge[j], &r64));
        }
    }

    // 1. Random blocks, both emitters, with and without the optimizer.
    uint64_t blocks0 = xisel_blocks, faults0 = xisel_faults, exits0 = xisel_side_exits;
    for (int iter = 0; iter < 6000; ++iter) {
        int mode = iter % 4;
        IrBlock b;
        ir_block_init(&b, &xflag_guest);
        xflag_block(&b, &seed, 4 + (int)(xorshift64(&seed) % 28u), mode != XISEL_PLAIN);
        if ((iter / 4) & 1) ir_optimize(&b);
        ram.ro_start = mode == XISEL_FAST_CALLBACKS ? 6000u : 0u;
        for (int run = 0; run < 3; ++run) {
            XTestState st;
            xisel_state(&st, &seed);
            for (unsigned j = 0; j < 8; ++j) st.f[j] = (uint32_t)(xorshift64(&seed) & 1u);
            diff_x64_isel(jit, jsz, &b, &st, &ram, mode);
        }
        ir_block_destroy(&b);
    }
    CHECK(xisel_blocks - blocks0 == 18000u);
    CHECK(xisel_faults - faults0 > 100u);
    CHECK(xisel_side_exits - exits0 > 500u);

    // 2. Every comparison of every pair, at the edges of carry and overflow, in the shapes the ARM
    //    front ends make: the instruction's result and four flags written to their slots, a fifth
    //    comparison that a SELECT, an EXIT_IF and the branch take, the result kept or not, the
    //    second operand a register, a constant or the first; with nothing, a move, or an operation
    //    that changes the host's flags between the flags' writes and the uses.
    for (unsigned width = 0; width < 2; ++width) {
        for (unsigned maker = 0; maker < 3; ++maker) { // SUB, ADD, AND
            for (unsigned form = 0; form < 12; ++form) {
                for (unsigned first = 0; first < 64; first += 5) {
                    IrType ty = width ? IR_I64 : IR_I32;
                    IrBlock b;
                    ir_block_init(&b, &xflag_guest);
                    ir_begin_insn(&b, 0x4000);
                    IrValue x = ir_get(&b, IR_I64, 0), y = ir_get(&b, IR_I64, 8);
                    if (!width) x = ir_conv(&b, IR_TRUNC, ty, x), y = ir_conv(&b, IR_TRUNC, ty, y);
                    if (form % 4u == 1) y = ir_const(&b, ty, edge[(first + form) % NEDGE]);
                    if (form % 4u == 2) x = ir_const(&b, ty, edge[(first + form) % NEDGE]);
                    if (form % 4u == 3) y = x;
                    IrValue res = ir_bin(&b, maker == 0 ? IR_SUB : maker == 1 ? IR_ADD : IR_AND, x, y);
                    IrValue fl[5];
                    for (unsigned f = 0; f < 5; ++f) fl[f] = xflag_cmp(&b, (first + f * 3u) % 8u, (first / 8u + f) % 8u, x, y, res);
                    for (unsigned f = 0; f < 4; ++f) ir_put(&b, xflag_slot(f), fl[(f + first) % 4u]);
                    if (form >= 4) ir_put(&b, 32, width ? res : ir_conv(&b, IR_ZEXT, IR_I64, res)); // the result is kept
                    IrValue other = ir_get(&b, IR_I64, 16);
                    if (form >= 8) other = ir_bin(&b, IR_ADD, other, ir_get(&b, IR_I64, 24)); // the host's flags go
                    ir_put(&b, 40, ir_select(&b, fl[4], other, ir_get(&b, IR_I64, 24)));
                    ir_begin_insn(&b, 0x4004);
                    ir_exit_if(&b, ir_bin(&b, IR_XOR, fl[first % 4u], ir_const(&b, IR_I32, 1)), IR_TRAP_NONE, 0x9000);
                    ir_put(&b, xflag_slot(4), ir_get(&b, IR_I32, xflag_slot(first % 4u))); // a flag read back
                    ir_begin_insn(&b, 0x4008);
                    ir_term_branch(&b, fl[4], 0x8000, 0x8800);
                    if (first & 1) ir_optimize(&b);
                    for (unsigned i = 0; i < NEDGE; ++i) {
                        for (unsigned j = 0; j < NEDGE; ++j) {
                            XTestState st;
                            memset(&st, 0, sizeof(st));
                            st.r[0] = edge[i];
                            st.r[1] = edge[j];
                            st.r[2] = 0x1111;
                            st.r[3] = 0x2222 + i;
                            for (unsigned k = 0; k < 8; ++k) st.f[k] = (i + j + k) & 1u;
                            diff_x64_isel(jit, jsz, &b, &st, &ram, (i + j) & 1 ? XISEL_FAST_LINEAR : XISEL_PLAIN);
                        }
                    }
                    ir_block_destroy(&b);
                }
            }
        }
    }

    // 3. A fault between a flag's write and the next: the flags the faulting instruction's
    //    predecessors wrote are in the state, the cold ones (overwritten later in the block) too.
    for (int faulting = 0; faulting <= 1; ++faulting) {
        IrBlock b;
        ir_block_init(&b, &xflag_guest);
        ir_begin_insn(&b, 0x4000);
        IrValue x = ir_get(&b, IR_I64, 16), y = ir_get(&b, IR_I64, 24);
        IrValue d = ir_bin(&b, IR_SUB, x, y);
        ir_put(&b, xflag_slot(0), ir_cmp(&b, IR_LTS, d, ir_const(&b, IR_I64, 0)));
        ir_put(&b, xflag_slot(1), ir_cmp(&b, IR_EQ, d, ir_const(&b, IR_I64, 0)));
        ir_put(&b, xflag_slot(2), ir_cmp(&b, IR_LEU, y, x));
        ir_put(&b, xflag_slot(3), ir_cmp(&b, IR_SUBV, x, y));
        ir_begin_insn(&b, 0x4004);
        IrValue ld = ir_load(&b, IR_I64, ir_get(&b, IR_I64, 8), 0);
        ir_begin_insn(&b, 0x4008);
        IrValue s = ir_bin(&b, IR_ADD, ld, x);
        ir_put(&b, xflag_slot(0), ir_cmp(&b, IR_LTS, s, ir_const(&b, IR_I64, 0)));
        ir_put(&b, xflag_slot(1), ir_cmp(&b, IR_EQ, s, ir_const(&b, IR_I64, 0)));
        ir_put(&b, xflag_slot(2), ir_cmp(&b, IR_LTU, s, ld));
        ir_put(&b, xflag_slot(3), ir_cmp(&b, IR_ADDV, ld, x));
        ir_put(&b, 32, s);
        ir_term_branch(&b, ir_cmp(&b, IR_LTU, x, y), 0x8000, 0x8800);
        ir_optimize(&b);
        unsigned cold = 0;
        for (uint32_t i = 0; i < b.nops; ++i) cold += b.ops[i].op == IR_PUT && (b.ops[i].flags & IR_OP_COLD);
        CHECK_EQ(cold, 4u);
        for (unsigned i = 0; i < NEDGE; ++i) {
            for (unsigned j = 0; j < NEDGE; ++j) {
                XTestState st;
                memset(&st, 0, sizeof(st));
                st.r[1] = faulting ? sizeof(ram.data) - 4u : 128;
                st.r[2] = edge[i];
                st.r[3] = edge[j];
                for (unsigned k = 0; k < 8; ++k) st.f[k] = (i + k) & 1u;
                ram.ro_start = 0;
                uint64_t before = xisel_faults;
                for (int mode = XISEL_FAST_CALLBACKS; mode <= XISEL_FAST_PAGES; ++mode) diff_x64_isel(jit, jsz, &b, &st, &ram, mode);
                CHECK_EQ(xisel_faults - before, faulting ? 3u : 0u);
            }
        }
        ir_block_destroy(&b);
    }

    // 4. A PUT between a comparison's flag writes and its uses, of each kind the emitter says keeps
    //    the host's flags: a constant (zero among them: no XOR may make it) or a register, to a
    //    general register's slot, to a flag's, and to the halves and the low quarter of a vector
    //    register kept in a host register (a scalar result: the value low, zero high).
    for (unsigned width = 0; width < 2; ++width) {
        for (unsigned kind = 0; kind < 9; ++kind) {
            for (unsigned src = 0; src < 5; ++src) {
                static const uint64_t consts[4] = {0, 1, UINT64_C(0x123456789a), UINT64_MAX};
                const uint32_t q1 = (uint32_t)offsetof(XTestState, q[1]);
                IrType ty = width ? IR_I64 : IR_I32;
                IrBlock b;
                ir_block_init(&b, &xflagpin_guest);
                ir_begin_insn(&b, 0x4000);
                IrValue x = ir_get(&b, IR_I64, 0), y = ir_get(&b, IR_I64, 8);
                IrValue v64 = src < 4 ? ir_const(&b, IR_I64, consts[src]) : ir_get(&b, IR_I64, 16);
                IrValue v32 = src < 4 ? ir_const(&b, IR_I32, consts[src]) : ir_conv(&b, IR_TRUNC, IR_I32, v64);
                IrValue zero = ir_const(&b, IR_I64, 0);
                if (!width) x = ir_conv(&b, IR_TRUNC, ty, x), y = ir_conv(&b, IR_TRUNC, ty, y);
                if (kind & 1u) y = ir_const(&b, ty, 0x45);
                IrValue res = ir_bin(&b, IR_SUB, x, y);
                ir_put(&b, xflag_slot(0), ir_cmp(&b, IR_LTS, res, ir_const(&b, ty, 0)));
                ir_put(&b, xflag_slot(1), ir_cmp(&b, IR_EQ, res, ir_const(&b, ty, 0)));
                ir_put(&b, xflag_slot(2), ir_cmp(&b, IR_LEU, y, x));
                ir_put(&b, xflag_slot(3), ir_cmp(&b, IR_SUBV, x, y));
                ir_begin_insn(&b, 0x4004);
                switch (kind) {
                case 0: case 1: ir_put(&b, q1, v64), ir_put(&b, q1 + 8u, zero); break; // a scalar result
                case 2: ir_put(&b, q1, v64); break;
                case 3: ir_put(&b, q1 + 8u, v64); break;
                case 4: ir_put(&b, q1, v32); break;
                case 5: ir_put(&b, q1 + 8u, zero), ir_put(&b, q1, v64); break;
                case 6: ir_put(&b, 48, v64); break;
                case 7: ir_put(&b, xflag_slot(5), ir_bin(&b, IR_AND, v32, ir_const(&b, IR_I32, 1))); break;
                default: ir_put(&b, q1 + 4u, v32); break; // not on the register: through the state
                }
                ir_begin_insn(&b, 0x4008);
                IrValue lo = ir_cmp(&b, IR_LTU, x, y);
                ir_put(&b, 40, ir_select(&b, lo, ir_get(&b, IR_I64, 0), ir_get(&b, IR_I64, 24)));
                ir_term_branch(&b, lo, 0x8000, 0x8800);
                if (src & 1u) ir_optimize(&b);
                for (unsigned i = 0; i < NEDGE; ++i) {
                    XTestState st;
                    xisel_state(&st, &seed);
                    st.r[0] = edge[i];
                    st.r[1] = edge[(i * 7u + kind) % NEDGE];
                    for (unsigned k = 0; k < 8; ++k) st.f[k] = (i + k) & 1u;
                    ram.ro_start = 0;
                    for (int mode = 0; mode < 4; ++mode) diff_x64_isel(jit, jsz, &b, &st, &ram, mode);
                    st.r[1] = 0x45;
                    diff_x64_isel(jit, jsz, &b, &st, &ram, XISEL_FAST_LINEAR);
                }
                ir_block_destroy(&b);
            }
        }
    }
    munmap(jit, jsz);
}

// ---- Parts of pinned vector registers (refactor/56-host-emit.md, "钉住的向量寄存器的部分读写") ----
// A guest whose vector registers the back end keeps in host registers for the block
// (IrGuest.vpinned_offsets): integers of every width written to and read from any bytes of them
// (a scalar result's two writes, the value to the low half and zero to the high one, with and
// without a constant between them, alone and in the other order; the halves and quarters; bytes
// across two registers), between whole registers read, combined and written, helper calls that
// read the state, accesses that fault and early exits. Against the interpreter, which has only
// the state.

static const IrGuest xvpin_guest = {
    .name = "xvpin", .state_size = sizeof(XTestState),
    .pc_offset = (uint32_t)offsetof(XTestState, pc),
    .scratch_offset = (uint32_t)offsetof(XTestState, scratch),
    .scratch_size = sizeof(((XTestState *)0)->scratch),
    .vpinned_offsets = {(uint16_t)offsetof(XTestState, q[0]), (uint16_t)offsetof(XTestState, q[1]),
                        (uint16_t)offsetof(XTestState, q[2]), (uint16_t)offsetof(XTestState, q[3])},
    .vpinned_count = 4,
    .helpers = xtest_helpers, .helper_count = 1,
};

static void xvpin_block(IrBlock *b, uint64_t *seed, int steps, int with_mem) {
    static const IrType widths[4] = {IR_I8, IR_I16, IR_I32, IR_I64};
    const uint32_t q0 = (uint32_t)offsetof(XTestState, q);
    XFlagGen gen = {.b = b, .seed = seed};
    XFlagGen *g = &gen;
    uint64_t pc = 0x4000;
    ir_begin_insn(b, pc);
    for (int r = 0; r < 4; ++r) g->ints[g->ni++] = ir_get(b, IR_I64, (uint32_t)(r * 8u));
    for (int k = 0; k < steps; ++k) {
        ir_begin_insn(b, pc += 4);
        uint64_t pick = xflag_rand(g, with_mem ? 20u : 17u);
        uint32_t reg = q0 + 16u * (uint32_t)xflag_rand(g, 4);
        if (pick < 4) {
            // A scalar result: the value to the low half, zero to the high one.
            IrValue v = xflag_int(g, IR_I64, 6);
            unsigned how = (unsigned)xflag_rand(g, 8);
            if (how == 0) {
                ir_put(b, reg + 8u, ir_const(b, IR_I64, 0));
                ir_put(b, reg, v);
            } else if (how == 1) {
                ir_put(b, reg, v);
            } else if (how == 2) {
                ir_put(b, reg + 8u, ir_const(b, IR_I64, 0));
            } else if (how == 3) {
                ir_put(b, reg, v);
                ir_put(b, reg + 8u, xflag_int(g, IR_I64, 4));
            } else if (how == 4) {
                ir_put(b, reg, v);
                ir_put(b, 32, xflag_int(g, IR_I64, 0)); // not a constant between: two instructions
                ir_put(b, reg + 8u, ir_const(b, IR_I64, 0));
            } else {
                ir_put(b, reg, v);
                ir_put(b, reg + 8u, ir_const(b, IR_I64, 0));
            }
        } else if (pick < 7) {
            // Any width at any bytes, across two registers and past the last one too.
            IrType ty = widths[xflag_rand(g, 4)];
            uint32_t off = xflag_rand(g, 3) ? reg + (uint32_t)xflag_rand(g, 4) * ir_type_bytes(ty) % 16u
                                            : q0 + (uint32_t)xflag_rand(g, 64u - ir_type_bytes(ty) + 1u);
            IrValue v = xflag_int(g, IR_I64, 4);
            ir_put(b, off, ty == IR_I64 ? v : ir_conv(b, IR_TRUNC, ty, v));
        } else if (pick < 10) {
            IrType ty = widths[xflag_rand(g, 4)];
            uint32_t off = xflag_rand(g, 3) ? reg + (uint32_t)xflag_rand(g, 4) * ir_type_bytes(ty) % 16u
                                            : q0 + (uint32_t)xflag_rand(g, 64u - ir_type_bytes(ty) + 1u);
            IrValue v = ir_get(b, ty, off);
            xflag_push_int(g, ty == IR_I64 ? v : ir_conv(b, xflag_rand(g, 2) ? IR_ZEXT : IR_SEXT, IR_I64, v));
        } else if (pick < 13) {
            // Whole registers: read, combined, written to a register or beside them.
            IrValue x = ir_get(b, IR_V128, reg), y = ir_get(b, IR_V128, q0 + 16u * (uint32_t)xflag_rand(g, 4));
            IrValue v = xflag_rand(g, 3) ? ir_bin(b, xflag_rand(g, 2) ? IR_XOR : IR_OR, x, y) : x;
            ir_put(b, xflag_rand(g, 4) ? q0 + 16u * (uint32_t)xflag_rand(g, 4) : (uint32_t)offsetof(XTestState, v), v);
        } else if (pick == 13) {
            xflag_push_int(g, ir_call(b, &xtest_helper, IR_I64, xflag_int(g, IR_I64, 0), xflag_int(g, IR_I64, 0), xflag_int(g, IR_I64, 0)));
        } else if (pick == 14) {
            IrValue c = ir_cmp(b, IR_LTU, xflag_int(g, IR_I64, 0), xflag_int(g, IR_I64, 3));
            if (xflag_rand(g, 4) == 0) ir_exit_if(b, c, IR_TRAP_DIVIDE, 0x77u + (uint64_t)k);
            else ir_exit_if(b, c, IR_TRAP_NONE, 0x9000u + (uint64_t)k * 4u);
        } else if (pick < 17) {
            xflag_push_int(g, ir_bin(b, xflag_rand(g, 2) ? IR_ADD : IR_XOR, xflag_int(g, IR_I64, 0), xflag_int(g, IR_I64, 4)));
        } else {
            IrValue addr = ir_bin(b, IR_AND, xflag_int(g, IR_I64, 0), ir_const(b, IR_I64, xflag_rand(g, 8) == 0 ? 0x3fffu : 0x1fffu));
            if (pick == 17) xflag_push_int(g, ir_load(b, IR_I64, addr, 0));
            else ir_store(b, addr, xflag_int(g, IR_I32, 4), 0);
        }
    }
    ir_begin_insn(b, pc += 4);
    for (int r = 0; r < 3; ++r) ir_put(b, (uint32_t)((5 + r) * 8u), xflag_int(g, IR_I64, 0));
    ir_term_jump(b, 0x8000);
}

static void test_x64_vpin_parts(void) {
    size_t jsz = 1u << 20;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);
    static XBigRam ram;
    uint64_t seed = UINT64_C(0x7670696e2d707574);
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)xorshift64(&seed);
    uint64_t blocks0 = xisel_blocks, faults0 = xisel_faults, exits0 = xisel_side_exits;
    for (int iter = 0; iter < 6000; ++iter) {
        int mode = iter % 4;
        IrBlock b;
        ir_block_init(&b, &xvpin_guest);
        xvpin_block(&b, &seed, 3 + (int)(xorshift64(&seed) % 26u), mode != XISEL_PLAIN);
        if ((iter / 4) & 1) ir_optimize(&b);
        ram.ro_start = mode == XISEL_FAST_CALLBACKS ? 6000u : 0u;
        for (int run = 0; run < 2; ++run) {
            XTestState st;
            xisel_state(&st, &seed);
            for (size_t i = 0; i < sizeof(st.q); ++i) ((unsigned char *)st.q)[i] = (unsigned char)xorshift64(&seed);
            for (size_t i = 0; i < sizeof(st.v); ++i) st.v[i] = (unsigned char)xorshift64(&seed);
            diff_x64_isel(jit, jsz, &b, &st, &ram, mode);
        }
        ir_block_destroy(&b);
    }
    CHECK(xisel_blocks - blocks0 == 12000u);
    CHECK(xisel_faults - faults0 > 50u);
    CHECK(xisel_side_exits - exits0 > 200u);

    // What the two writes of a scalar result cost: with only that in a block, the code holds no
    // store of a vector register to the state between its entry and its exit (MOVDQU m128, xmm:
    // F3 [REX] 0F 7F) but the four at the block's end.
    IrBlock b;
    ir_block_init(&b, &xvpin_guest);
    ir_begin_insn(&b, 0x4000);
    ir_put(&b, (uint32_t)offsetof(XTestState, q[1]), ir_bin(&b, IR_ADD, ir_get(&b, IR_I64, 0), ir_get(&b, IR_I64, (uint32_t)offsetof(XTestState, q[2]))));
    ir_put(&b, (uint32_t)offsetof(XTestState, q[1]) + 8u, ir_const(&b, IR_I64, 0));
    ir_term_jump(&b, 0x4004);
    size_t n = 0, stores = 0;
    CHECK_EQ(ir_x64_emit_jit(&b, jit, jsz, &n), 0); // the registers are pinned in this form only
    for (size_t i = 0; i + 4 < n; ++i) {
        size_t k = i;
        if (jit[k] != 0xf3) continue;
        if ((jit[k + 1] & 0xf0) == 0x40) ++k;
        stores += jit[k + 1] == 0x0f && jit[k + 2] == 0x7f && (jit[k + 3] & 0xc0) != 0xc0;
    }
    CHECK_EQ(stores, 4u);
    ir_block_destroy(&b);
    munmap(jit, jsz);
}

// The optimizer makes the opposite comparison of a comparison inverted (c ^ 1, c == 0) and takes
// c != 0 for c; IR_ADDV and IR_SUBV, which have no opposite, stay.
static void test_ir_opt_inverted_comparison(void) {
    static const struct { IrOpcode from, to; int exchanged; } inv[] = {
        {IR_EQ, IR_NE, 0}, {IR_NE, IR_EQ, 0}, {IR_LTU, IR_LEU, 1}, {IR_LEU, IR_LTU, 1},
        {IR_LTS, IR_LES, 1}, {IR_LES, IR_LTS, 1}, {IR_ADDV, IR_XOR, 0}, {IR_SUBV, IR_XOR, 0},
    };
    for (unsigned k = 0; k < sizeof(inv) / sizeof(inv[0]); ++k) {
        for (unsigned how = 0; how < 3; ++how) { // c ^ 1, c == 0, c != 0
            IrBlock b;
            ir_block_init(&b, &xtest_guest);
            ir_begin_insn(&b, 0x1000);
            IrValue x = ir_get(&b, IR_I64, 0), y = ir_get(&b, IR_I64, 8);
            IrValue c = ir_cmp(&b, inv[k].from, x, y);
            IrValue v = how == 0 ? ir_bin(&b, IR_XOR, c, ir_const(&b, IR_I32, 1))
                                 : ir_cmp(&b, how == 1 ? IR_EQ : IR_NE, c, ir_const(&b, IR_I32, 0));
            ir_put(&b, 16, ir_conv(&b, IR_ZEXT, IR_I64, v));
            ir_term_jump(&b, 0x1004);
            static const uint64_t vals[] = {0, 1, UINT64_C(0x7fffffffffffffff), UINT64_C(0x8000000000000000), UINT64_MAX};
            XTestState want[25];
            IrInterp interp;
            ir_interp_init(&interp);
            XTestRam ram0;
            memset(&ram0, 0, sizeof(ram0));
            IrMemory m = {.ctx = &ram0, .read = xram_read, .write = xram_write};
            IrExit e;
            for (unsigned i = 0; i < 25; ++i) {
                memset(&want[i], 0, sizeof(want[i]));
                want[i].r[0] = vals[i / 5], want[i].r[1] = vals[i % 5];
                CHECK_EQ(ir_interp_run(&interp, &b, &want[i], &m, &e), 0);
            }
            ir_optimize(&b);
            for (unsigned i = 0; i < 25; ++i) {
                XTestState got;
                memset(&got, 0, sizeof(got));
                got.r[0] = vals[i / 5], got.r[1] = vals[i % 5];
                CHECK_EQ(ir_interp_run(&interp, &b, &got, &m, &e), 0);
                CHECK_EQ(memcmp(&got, &want[i], sizeof(got)), 0);
            }
            ir_interp_destroy(&interp);
            const IrOp *put = &b.ops[b.nops - 1u];
            CHECK_EQ(put->op, IR_PUT);
            const IrOp *last = &b.ops[b.ops[put->a].a]; // under the ZEXT
            if (how == 2) {
                CHECK_EQ(last->op, inv[k].from);
            } else if (inv[k].to == IR_XOR) {
                CHECK(last->op == IR_XOR || last->op == IR_EQ);
            } else {
                CHECK_EQ(last->op, inv[k].to);
                CHECK_EQ(b.ops[last->a].imm, inv[k].exchanged ? 8u : 0u); // GET of y first when exchanged
                CHECK_EQ(b.nops, 5u);                                     // two GETs, the comparison, ZEXT, PUT
            }
            ir_block_destroy(&b);
        }
    }
}

// The optimizer makes one comparison of the conditions that take two flags of a subtraction (HI, LS,
// GE, LT, GT, LE), in the forms the AArch64 and the AArch32 front ends write them, and what the
// block computes stays what it was.
static void test_ir_opt_flag_conditions(void) {
    static const uint64_t vals[] = {0, 1, 2, 0x7fffffff, 0x80000000, 0xffffffff, UINT64_C(0x7fffffffffffffff),
                                    UINT64_C(0x8000000000000000), UINT64_MAX};
    enum { N = sizeof(vals) / sizeof(vals[0]), CONDS = 12 };
    static const IrOpcode want_op[CONDS] = {IR_LTU, IR_LEU, IR_LES, IR_LTS, IR_LTS, IR_LES,
                                            IR_LTU, IR_LEU, IR_LES, IR_LTS, IR_LTS, IR_LES};
    for (int wide = 0; wide <= 1; ++wide) {
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x1000);
        IrType ty = wide ? IR_I64 : IR_I32;
        IrValue x = ir_get(&b, ty, 0), y = ir_get(&b, ty, 8), zero = ir_const(&b, ty, 0), one = ir_const(&b, IR_I32, 1);
        IrValue d = ir_bin(&b, IR_SUB, x, y);
        IrValue n = ir_cmp(&b, IR_LTS, d, zero), z = ir_cmp(&b, IR_EQ, d, zero);
        IrValue c = ir_cmp(&b, IR_LEU, y, x), v = ir_cmp(&b, IR_SUBV, x, y);
        IrValue cond[CONDS];
        // As AArch32 writes them: HI, LS, GE, LT, GT, LE.
        cond[0] = ir_bin(&b, IR_ANDN, z, c);
        cond[1] = ir_bin(&b, IR_XOR, cond[0], one);
        cond[2] = ir_cmp(&b, IR_EQ, n, v);
        cond[3] = ir_bin(&b, IR_XOR, cond[2], one);
        cond[4] = ir_bin(&b, IR_ANDN, z, ir_cmp(&b, IR_EQ, n, v));
        cond[5] = ir_bin(&b, IR_XOR, cond[4], one);
        // As AArch64 writes them without a hint.
        IrValue nz = ir_cmp(&b, IR_EQ, z, ir_const(&b, IR_I32, 0));
        cond[6] = ir_bin(&b, IR_AND, c, nz);
        cond[7] = ir_bin(&b, IR_XOR, cond[6], one);
        cond[8] = ir_cmp(&b, IR_EQ, v, n);
        cond[9] = ir_cmp(&b, IR_NE, n, v);
        cond[10] = ir_bin(&b, IR_AND, nz, ir_cmp(&b, IR_EQ, n, v));
        cond[11] = ir_bin(&b, IR_XOR, cond[10], one);
        IrValue all = ir_const(&b, IR_I32, 0);
        for (unsigned k = 0; k < CONDS; ++k)
            all = ir_bin(&b, IR_OR, all, ir_bin(&b, IR_SHL, cond[k], ir_const(&b, IR_I32, k)));
        ir_put(&b, 16, ir_conv(&b, IR_ZEXT, IR_I64, all));
        ir_term_jump(&b, 0x1004);

        XTestState want[N * N];
        IrInterp interp;
        ir_interp_init(&interp);
        XTestRam ram0;
        memset(&ram0, 0, sizeof(ram0));
        IrMemory m = {.ctx = &ram0, .read = xram_read, .write = xram_write};
        IrExit e;
        for (unsigned i = 0; i < N * N; ++i) {
            memset(&want[i], 0, sizeof(want[i]));
            want[i].r[0] = vals[i / N], want[i].r[1] = vals[i % N];
            CHECK_EQ(ir_interp_run(&interp, &b, &want[i], &m, &e), 0);
            // What the conditions are, from the operands themselves.
            uint64_t ux = wide ? vals[i / N] : (uint32_t)vals[i / N], uy = wide ? vals[i % N] : (uint32_t)vals[i % N];
            int64_t sx = wide ? (int64_t)ux : (int32_t)ux, sy = wide ? (int64_t)uy : (int32_t)uy;
            unsigned six = (ux > uy) | (unsigned)(ux <= uy) << 1 | (unsigned)(sx >= sy) << 2 | (unsigned)(sx < sy) << 3 |
                           (unsigned)(sx > sy) << 4 | (unsigned)(sx <= sy) << 5;
            CHECK_EQ(want[i].r[2], (uint64_t)(six | six << 6));
        }
        ir_optimize(&b);
        for (unsigned i = 0; i < N * N; ++i) {
            XTestState got;
            memset(&got, 0, sizeof(got));
            got.r[0] = vals[i / N], got.r[1] = vals[i % N];
            CHECK_EQ(ir_interp_run(&interp, &b, &got, &m, &e), 0);
            CHECK_EQ(memcmp(&got, &want[i], sizeof(got)), 0);
        }
        ir_interp_destroy(&interp);
        // Each condition is one comparison of the operands now: the OR chain's SHL operands.
        unsigned seen = 0;
        for (uint32_t i = 0; i < b.nops; ++i) {
            const IrOp *op = &b.ops[i];
            if (op->op != IR_SHL || op->ty != IR_I32) continue;
            unsigned k = (unsigned)b.ops[op->b].imm;
            CHECK(k < CONDS);
            const IrOp *cmp = &b.ops[op->a];
            CHECK_EQ(cmp->op, want_op[k]);
            CHECK_EQ(cmp->sty, ty);
            CHECK(b.ops[cmp->a].op == IR_GET && b.ops[cmp->b].op == IR_GET);
            ++seen;
        }
        CHECK(seen >= CONDS - 1u); // cond << 0 is cond itself
        ir_block_destroy(&b);
    }
}

// ---- The optimizer's commutative constants (arch/ir/opt.c) ------------------------------------

static void test_ir_opt_commutative_constant(void) {
    // 0 | x, 0 + x, 0 ^ x, -1 & x and 1 * x are x: the constant goes second, where the identities look.
    static const struct { IrOpcode op; uint64_t k; } ids[] = {
        {IR_OR, 0}, {IR_ADD, 0}, {IR_XOR, 0}, {IR_AND, UINT64_MAX}, {IR_MUL, 1},
    };
    for (unsigned t = 0; t < 4; ++t) {
        for (unsigned k = 0; k < sizeof(ids) / sizeof(ids[0]); ++k) {
            IrType ty = xgen_types[t];
            IrBlock b;
            ir_block_init(&b, &xtest_guest);
            ir_begin_insn(&b, 0x1000);
            IrValue x = ir_get(&b, ty, 0);
            ir_put(&b, 8, ir_bin(&b, ids[k].op, ir_const(&b, ty, ids[k].k), x));
            ir_term_jump(&b, 0x1004);
            ir_optimize(&b);
            CHECK_EQ(b.nops, 2u); // GET, PUT
            CHECK_EQ(b.ops[0].op, IR_GET);
            CHECK_EQ(b.ops[1].op, IR_PUT);
            CHECK_EQ(b.ops[1].a, 0u);
            ir_block_destroy(&b);
        }
    }
    // What is not an identity keeps its value, with the constant second; SUB is left as it is.
    static const IrOpcode comm[] = {IR_ADD, IR_MUL, IR_AND, IR_OR, IR_XOR, IR_EQ, IR_NE, IR_SUB};
    for (unsigned k = 0; k < sizeof(comm) / sizeof(comm[0]); ++k) {
        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0x1000);
        IrValue x = ir_get(&b, IR_I32, 0);
        IrValue c = ir_const(&b, IR_I32, 0x1234);
        IrValue v = comm[k] == IR_EQ || comm[k] == IR_NE ? ir_cmp(&b, comm[k], c, x) : ir_bin(&b, comm[k], c, x);
        ir_put(&b, 8, v);
        ir_term_jump(&b, 0x1004);
        IrInterp interp;
        ir_interp_init(&interp);
        XTestState s0, s1;
        memset(&s0, 0, sizeof(s0));
        s0.r[0] = 0x1234;
        s0.r[1] = UINT64_MAX;
        s1 = s0;
        XTestRam ram0;
        memset(&ram0, 0, sizeof(ram0));
        IrMemory m = {.ctx = &ram0, .read = xram_read, .write = xram_write};
        IrExit e0, e1;
        CHECK_EQ(ir_interp_run(&interp, &b, &s0, &m, &e0), 0);
        ir_optimize(&b);
        CHECK_EQ(ir_interp_run(&interp, &b, &s1, &m, &e1), 0);
        ir_interp_destroy(&interp);
        CHECK_EQ(memcmp(&s0, &s1, sizeof(s0)), 0);
        const IrOp *last = &b.ops[b.ops[b.nops - 1u].a];
        CHECK_EQ(last->op, comm[k]);
        if (comm[k] == IR_SUB) CHECK_EQ(b.ops[last->a].op, IR_CONST);
        else CHECK_EQ(b.ops[last->b].op, IR_CONST);
        ir_block_destroy(&b);
    }
}

// ---- Minimal WASM binary builder for x86-64 WASM JIT live test ------------------------------

typedef struct { uint8_t data[2048]; size_t len; } XWBuf;
static void xwb_u8(XWBuf *w, uint8_t b) { w->data[w->len++] = b; }
static void xwb_bytes(XWBuf *w, const void *p, size_t n) { memcpy(w->data + w->len, p, n); w->len += n; }
static void xwb_u32(XWBuf *w, uint32_t v) { do { uint8_t b = (uint8_t)(v & 0x7fu); v >>= 7; if (v) b |= 0x80u; xwb_u8(w, b); } while (v); }
static void xwb_i32(XWBuf *w, int32_t v) { int m = 1; while (m) { uint8_t b = (uint8_t)(v & 0x7f); v >>= 7; if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) m = 0; else b |= 0x80u; xwb_u8(w, b); } }
static void xwb_str(XWBuf *w, const char *s) { size_t n = strlen(s); xwb_u32(w, (uint32_t)n); xwb_bytes(w, s, n); }
static void xwb_sec(XWBuf *d, uint8_t id, const XWBuf *s) { xwb_u8(d, id); xwb_u32(d, (uint32_t)s->len); xwb_bytes(d, s->data, s->len); }

static int x64_import_cb(WasmJitInstance *inst, uint32_t idx, uint64_t *ar, void *ctx) {
    (void)inst;
    CHECK_EQ(idx, 0);
    (*(int *)ctx)++;
    ar[0] = (uint32_t)((uint32_t)ar[0] + (uint32_t)ar[1]);
    return 0;
}

static void test_live_wasm_jit_x64(void) {
    XWBuf m = {0};
    static const uint8_t hdr[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    xwb_bytes(&m, hdr, 8);

    // Types: 0:(i32,i32)->i32, 1:(i32)->i32, 2:(f64,f64)->i32
    XWBuf s = {0};
    xwb_u32(&s, 3);
    xwb_u8(&s, 0x60); xwb_u32(&s, 2); xwb_u8(&s, 0x7f); xwb_u8(&s, 0x7f); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
    xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7f); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
    xwb_u8(&s, 0x60); xwb_u32(&s, 2); xwb_u8(&s, 0x7c); xwb_u8(&s, 0x7c); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
    xwb_sec(&m, 1, &s);

    // Import 0: env.add
    s.len = 0; xwb_u32(&s, 1); xwb_str(&s, "env"); xwb_str(&s, "add"); xwb_u8(&s, 0); xwb_u32(&s, 0);
    xwb_sec(&m, 2, &s);

    // Funcs: 1:fib, 2:div_s, 3:fp_cmp, 4:host_call
    s.len = 0; xwb_u32(&s, 4); xwb_u32(&s, 1); xwb_u32(&s, 0); xwb_u32(&s, 2); xwb_u32(&s, 0);
    xwb_sec(&m, 3, &s);

    // Memory: 1 page
    s.len = 0; xwb_u32(&s, 1); xwb_u8(&s, 0x00); xwb_u32(&s, 1);
    xwb_sec(&m, 5, &s);

    // Exports
    s.len = 0; xwb_u32(&s, 4);
    xwb_str(&s, "fib");       xwb_u8(&s, 0); xwb_u32(&s, 1);
    xwb_str(&s, "div_s");     xwb_u8(&s, 0); xwb_u32(&s, 2);
    xwb_str(&s, "fp_cmp");    xwb_u8(&s, 0); xwb_u32(&s, 3);
    xwb_str(&s, "host_call"); xwb_u8(&s, 0); xwb_u32(&s, 4);
    xwb_sec(&m, 7, &s);

    // Code
    s.len = 0; xwb_u32(&s, 4);
    // 1: fib(n)
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 2); xwb_u8(&f, 0x48);
        xwb_u8(&f, 0x04); xwb_u8(&f, 0x40); xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x0f); xwb_u8(&f, 0x0b);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x6b); xwb_u8(&f, 0x10); xwb_u32(&f, 1);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 2); xwb_u8(&f, 0x6b); xwb_u8(&f, 0x10); xwb_u32(&f, 1);
        xwb_u8(&f, 0x6a); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 2: div_s(a, b)
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x6d); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 3: fp_cmp(a, b) -> 6-bit mask of eq..ge
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x41); xwb_i32(&f, 0);
        for (uint8_t cop = 0x61; cop <= 0x66; ++cop) {
            xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x74);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, cop);
            xwb_u8(&f, 0x72);
        }
        xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 4: host_call(a, b) -> env.add(a, b) + 1
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 1);
        xwb_u8(&f, 0x10); xwb_u32(&f, 0);
        xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x6a); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    xwb_sec(&m, 10, &s);

    WasmJitModule mod;
    CHECK_EQ(wasm_jit_module_parse(&mod, m.data, m.len), 0);
    size_t jsz = 65536;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);
    WasmJitCompiled comp;
    CHECK_EQ(wasm_jit_compile_x64(&mod, jit, jsz, &comp), 0);

    int calls = 0;
    WasmJitInstance inst;
    CHECK_EQ(wasm_jit_instance_init(&inst, &comp, x64_import_cb, &calls), 0);

    uint64_t args[2] = {20, 0};
    CHECK_EQ(wasm_jit_call(&inst, 1, args), 0);
    CHECK_EQ((uint32_t)args[0], 6765u);

    args[0] = 10; args[1] = 0;
    CHECK_EQ(wasm_jit_call(&inst, 2, args), WASM_TRAP_DIV_BY_ZERO);
    args[0] = 0x80000000u; args[1] = 0xffffffffu;
    CHECK_EQ(wasm_jit_call(&inst, 2, args), WASM_TRAP_INT_OVERFLOW);

    double dnan = (double)NAN, dok = 1.5;
    memcpy(&args[0], &dnan, 8); memcpy(&args[1], &dok, 8);
    CHECK_EQ(wasm_jit_call(&inst, 3, args), 0);
    CHECK_EQ((uint32_t)args[0], 0x10u); // only NE is true on NaN

    args[0] = 20; args[1] = 21;
    CHECK_EQ(wasm_jit_call(&inst, 4, args), 0);
    CHECK_EQ((uint32_t)args[0], 42u);
    CHECK_EQ(calls, 1);

    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    munmap(jit, jsz);
}

static void test_redteam_wasm_jit_x64(void) {
    // Tests: mem_loop (grow+fill+copy+loop+br_if), br_table, call_indirect (valid/type/null/OOB),
    // trapping vs saturating trunc, i64 div_s/rem_s/popcnt/extend8_s, inf_rec stack overflow unwind,
    // value-producing block/if/else + dead nested control flow, OOB load trap.
    XWBuf m = {0};
    static const uint8_t hdr[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    xwb_bytes(&m, hdr, 8);

    // Types: 0:(i32)->i32, 1:(f64)->i32, 2:(i64,i64)->i64, 3:(i32,i32)->i32
    XWBuf s = {0};
    xwb_u32(&s, 4);
    xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7f); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
    xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7c); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
    xwb_u8(&s, 0x60); xwb_u32(&s, 2); xwb_u8(&s, 0x7e); xwb_u8(&s, 0x7e); xwb_u32(&s, 1); xwb_u8(&s, 0x7e);
    xwb_u8(&s, 0x60); xwb_u32(&s, 2); xwb_u8(&s, 0x7f); xwb_u8(&s, 0x7f); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
    xwb_sec(&m, 1, &s);

    // Funcs 0..7
    s.len = 0; xwb_u32(&s, 8);
    xwb_u32(&s, 0); // 0: mem_loop(n)
    xwb_u32(&s, 0); // 1: br_table_fn(x)
    xwb_u32(&s, 1); // 2: trunc_trap(d)
    xwb_u32(&s, 1); // 3: trunc_sat(d)
    xwb_u32(&s, 2); // 4: i64_ops(a, b)
    xwb_u32(&s, 0); // 5: inf_rec(n)
    xwb_u32(&s, 3); // 6: ind_call(idx, x) -> call_indirect type 0
    xwb_u32(&s, 0); // 7: dead_val_if(x)
    xwb_sec(&m, 3, &s);

    // Table min 4
    s.len = 0; xwb_u32(&s, 1); xwb_u8(&s, 0x70); xwb_u8(&s, 0x00); xwb_u32(&s, 4);
    xwb_sec(&m, 4, &s);

    // Memory min 1, max 4
    s.len = 0; xwb_u32(&s, 1); xwb_u8(&s, 0x01); xwb_u32(&s, 1); xwb_u32(&s, 4);
    xwb_sec(&m, 5, &s);

    // Elem: table[0]=func 1 (type 0), table[1]=func 2 (type 1), table[2]=null
    s.len = 0; xwb_u32(&s, 1);
    xwb_u32(&s, 0); xwb_u8(&s, 0x41); xwb_i32(&s, 0); xwb_u8(&s, 0x0b);
    xwb_u32(&s, 2); xwb_u32(&s, 1); xwb_u32(&s, 2);
    xwb_sec(&m, 9, &s);

    // Code
    s.len = 0; xwb_u32(&s, 8);
    // 0: mem_loop(n): grow(1), fill(65536, 4, n), copy(65536+n, 65536, n), sum [65536..65536+2*n)
    {
        XWBuf f = {0}; xwb_u32(&f, 1); xwb_u32(&f, 2); xwb_u8(&f, 0x7f);
        xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x40); xwb_u8(&f, 0); xwb_u8(&f, 0x1a);
        xwb_u8(&f, 0x41); xwb_i32(&f, 65536); xwb_u8(&f, 0x41); xwb_i32(&f, 4); xwb_u8(&f, 0x20); xwb_u32(&f, 0);
        xwb_u8(&f, 0xfc); xwb_u32(&f, 11); xwb_u8(&f, 0);
        xwb_u8(&f, 0x41); xwb_i32(&f, 65536); xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x6a);
        xwb_u8(&f, 0x41); xwb_i32(&f, 65536); xwb_u8(&f, 0x20); xwb_u32(&f, 0);
        xwb_u8(&f, 0xfc); xwb_u32(&f, 10); xwb_u8(&f, 0); xwb_u8(&f, 0);
        xwb_u8(&f, 0x03); xwb_u8(&f, 0x40);
        xwb_u8(&f, 0x20); xwb_u32(&f, 2); xwb_u8(&f, 0x20); xwb_u32(&f, 1);
        xwb_u8(&f, 0x2d); xwb_u32(&f, 0); xwb_u32(&f, 65536); xwb_u8(&f, 0x6a); xwb_u8(&f, 0x21); xwb_u32(&f, 2);
        xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x6a); xwb_u8(&f, 0x22); xwb_u32(&f, 1);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x74); xwb_u8(&f, 0x48);
        xwb_u8(&f, 0x0d); xwb_u32(&f, 0); xwb_u8(&f, 0x0b);
        xwb_u8(&f, 0x20); xwb_u32(&f, 2); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 1: br_table_fn(x) -> 0:11, 1:22, default:99
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x02); xwb_u8(&f, 0x40); xwb_u8(&f, 0x02); xwb_u8(&f, 0x40); xwb_u8(&f, 0x02); xwb_u8(&f, 0x40);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x0e); xwb_u32(&f, 2); xwb_u32(&f, 0); xwb_u32(&f, 1); xwb_u32(&f, 2);
        xwb_u8(&f, 0x0b); xwb_u8(&f, 0x41); xwb_i32(&f, 11); xwb_u8(&f, 0x0f);
        xwb_u8(&f, 0x0b); xwb_u8(&f, 0x41); xwb_i32(&f, 22); xwb_u8(&f, 0x0f);
        xwb_u8(&f, 0x0b); xwb_u8(&f, 0x41); xwb_i32(&f, 99); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 2: trunc_trap(d)
    {
        XWBuf f = {0}; xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0xaa); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 3: trunc_sat(d)
    {
        XWBuf f = {0}; xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0xfc); xwb_u32(&f, 2); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 4: i64_ops(a, b) -> rem_s(a, b) + popcnt(a) + extend8_s(b)
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x81);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x7b); xwb_u8(&f, 0x7c);
        xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0xc2); xwb_u8(&f, 0x7c); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 5: inf_rec(n)
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 1); xwb_u8(&f, 0x6a);
        xwb_u8(&f, 0x10); xwb_u32(&f, 5); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 6: ind_call(idx, x) -> call_indirect type 0 (x, idx)
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x20); xwb_u32(&f, 0);
        xwb_u8(&f, 0x11); xwb_u32(&f, 0); xwb_u32(&f, 0); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    // 7: dead_val_if(x)
    {
        XWBuf f = {0}; xwb_u32(&f, 0);
        xwb_u8(&f, 0x02); xwb_u8(&f, 0x7f); xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x04); xwb_u8(&f, 0x7f);
        xwb_u8(&f, 0x41); xwb_i32(&f, 55); xwb_u8(&f, 0x0c); xwb_u32(&f, 1);
        xwb_u8(&f, 0x02); xwb_u8(&f, 0x40); xwb_u8(&f, 0x00); xwb_u8(&f, 0x0b);
        xwb_u8(&f, 0x05); xwb_u8(&f, 0x41); xwb_i32(&f, 66); xwb_u8(&f, 0x0b); xwb_u8(&f, 0x0b); xwb_u8(&f, 0x0b);
        xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
    }
    xwb_sec(&m, 10, &s);

    WasmJitModule mod;
    CHECK_EQ(wasm_jit_module_parse(&mod, m.data, m.len), 0);
    size_t jsz = 131072;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);
    WasmJitCompiled comp;
    CHECK_EQ(wasm_jit_compile_x64(&mod, jit, jsz, &comp), 0);
    WasmJitInstance inst;
    CHECK_EQ(wasm_jit_instance_init(&inst, &comp, NULL, NULL), 0);

    uint64_t args[2] = {40, 0};
    CHECK_EQ(wasm_jit_call(&inst, 0, args), 0);
    CHECK_EQ((uint32_t)args[0], 320u); // 2 * 40 * 4

    args[0] = 1; CHECK_EQ(wasm_jit_call(&inst, 1, args), 0); CHECK_EQ((uint32_t)args[0], 22u);
    args[0] = 7; CHECK_EQ(wasm_jit_call(&inst, 1, args), 0); CHECK_EQ((uint32_t)args[0], 99u);

    double dnan = (double)NAN, dbig = 3e9, dok = -19.8;
    memcpy(&args[0], &dok, 8); CHECK_EQ(wasm_jit_call(&inst, 2, args), 0); CHECK_EQ((int32_t)args[0], -19);
    memcpy(&args[0], &dnan, 8); CHECK_EQ(wasm_jit_call(&inst, 2, args), WASM_TRAP_INT_OVERFLOW);
    memcpy(&args[0], &dbig, 8); CHECK_EQ(wasm_jit_call(&inst, 2, args), WASM_TRAP_INT_OVERFLOW);
    memcpy(&args[0], &dnan, 8); CHECK_EQ(wasm_jit_call(&inst, 3, args), 0); CHECK_EQ((int32_t)args[0], 0);
    memcpy(&args[0], &dbig, 8); CHECK_EQ(wasm_jit_call(&inst, 3, args), 0); CHECK_EQ((int32_t)args[0], INT32_MAX);

    // i64 rem_s(INT64_MIN, -1) == 0 (must not trap!) + popcnt(INT64_MIN)==1 + extend8_s(-1)==-1 => 0
    args[0] = UINT64_C(0x8000000000000000); args[1] = UINT64_MAX;
    CHECK_EQ(wasm_jit_call(&inst, 4, args), 0);
    CHECK_EQ((int64_t)args[0], 0);

    // Stack overflow + clean unwind
    args[0] = 0;
    CHECK_EQ(wasm_jit_call(&inst, 5, args), WASM_TRAP_STACK_OVERFLOW);
    CHECK(inst.sp == inst.stack);

    // call_indirect: valid, type mismatch, null, OOB
    args[0] = 0; args[1] = 0; CHECK_EQ(wasm_jit_call(&inst, 6, args), 0); CHECK_EQ((uint32_t)args[0], 11u);
    args[0] = 1; args[1] = 0; CHECK_EQ(wasm_jit_call(&inst, 6, args), WASM_TRAP_CALL_INDIRECT_TYPE);
    args[0] = 2; args[1] = 0; CHECK_EQ(wasm_jit_call(&inst, 6, args), WASM_TRAP_CALL_INDIRECT_NULL);
    args[0] = 9; args[1] = 0; CHECK_EQ(wasm_jit_call(&inst, 6, args), WASM_TRAP_CALL_INDIRECT_OOB);

    // Value-producing if/else + dead nested control flow
    args[0] = 1; CHECK_EQ(wasm_jit_call(&inst, 7, args), 0); CHECK_EQ((uint32_t)args[0], 55u);
    args[0] = 0; CHECK_EQ(wasm_jit_call(&inst, 7, args), 0); CHECK_EQ((uint32_t)args[0], 66u);

    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    munmap(jit, jsz);
}

typedef struct {
    uint64_t base;
    const unsigned char *bytes;
    size_t len;
} X86ProgBuf;

static size_t x86_prog_fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    const X86ProgBuf *p = (const X86ProgBuf *)ctx;
    if (pc < p->base || pc >= p->base + p->len) return 0;
    size_t off = (size_t)(pc - p->base);
    size_t avail = p->len - off;
    size_t n = avail < max ? avail : max;
    memcpy(buf, p->bytes + off, n);
    return n;
}

static void test_live_lifted_x86_64_loop(void) {
    // Emit a real x86-64 guest loop (sum_{i=1..20} (i*i ^ i), storing each acc into [rsi]),
    // lift it with x86_lift_block + ir_optimize, and step block-by-block comparing ir_x64_emit
    // vs ir_interp_run byte-for-byte on X86CpuState and RAM!
    uint8_t guest_code[128];
    X64Buf gb;
    x64_buf_init(&gb, guest_code, sizeof(guest_code));
    // rdi = n (20), rsi = ram_ptr (0), rax = acc (0), rcx = i (1)
    x64_mov_ri32(&gb, X64_RAX, 0);
    x64_mov_ri32(&gb, X64_RCX, 1);
    size_t loop_top = x64_pos(&gb);
    x64_cmp_rr(&gb, 1, X64_RCX, X64_RDI);
    X64Fixup done_fx = x64_jcc_placeholder(&gb, X64_G);
    x64_mov_rr(&gb, 1, X64_RDX, X64_RCX);
    x64_imul_rr(&gb, 1, X64_RDX, X64_RCX);
    x64_xor_rr(&gb, 1, X64_RDX, X64_RCX);
    x64_add_rr(&gb, 1, X64_RAX, X64_RDX);
    x64_store_disp(&gb, 3, X64_RSI, 0, X64_RAX);
    x64_add_ri(&gb, 1, X64_RSI, 8);
    x64_add_ri(&gb, 1, X64_RCX, 1);
    x64_jmp_to(&gb, loop_top);
    x64_patch_fixup(&gb, done_fx, x64_pos(&gb));
    x64_ret(&gb);
    CHECK(x64_ok(&gb));

    X86ProgBuf pb = {0x400000, guest_code, x64_pos(&gb)};
    X86LiftSource src = {&pb, x86_prog_fetch};
    X86LiftOptions opt;
    memset(&opt, 0, sizeof(opt));

    XTestRam ram_ref, ram_jit;
    memset(&ram_ref, 0, sizeof(ram_ref));
    // Push return sentinel 0xdeadbeef0000 at guest stack [240]
    uint64_t ret_sentinel = UINT64_C(0xdeadbeef0000);
    memcpy(ram_ref.data + 240, &ret_sentinel, 8);
    ram_jit = ram_ref;
    IrMemory m_ref = {.ctx = &ram_ref, .delta = (uintptr_t)ram_ref.data, .limit = sizeof(ram_ref.data),
                      .read = xram_read, .write = xram_write};
    IrMemory m_jit = {.ctx = &ram_jit, .delta = (uintptr_t)ram_jit.data, .limit = sizeof(ram_jit.data),
                      .read = xram_read, .write = xram_write};

    X86CpuState st_ref, st_jit;
    memset(&st_ref, 0, sizeof(st_ref));
    st_ref.gpr[X86_RDI] = 20;
    st_ref.gpr[X86_RSI] = 0;
    st_ref.gpr[X86_RSP] = 240;
    st_ref.rip = 0x400000;
    st_jit = st_ref;

    size_t jsz = 65536;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);

    IrInterp interp;
    ir_interp_init(&interp);
    int steps = 0;
    while (st_ref.rip != ret_sentinel && steps < 200) {
        IrBlock b;
        ir_block_init(&b, &x86_ir_guest);
        CHECK_EQ(x86_lift_block(&b, st_ref.rip, &src, &opt), 0);

        IrExit ex_ref, ex_jit;
        CHECK_EQ(ir_interp_run(&interp, &b, &st_ref, &m_ref, &ex_ref), 0);

        size_t nb = 0;
        CHECK_EQ(ir_x64_emit(&b, jit, jsz, &nb), 0);
        uint64_t *vals = (uint64_t *)calloc(b.nops ? 2u * b.nops : 2u, sizeof(uint64_t));
        CHECK(vals != NULL);
        IrX64Fn fn = (IrX64Fn)(uintptr_t)jit;
        fn(&st_jit, &m_jit, &ex_jit, vals);
        free(vals);

        CHECK_EQ(ex_jit.kind, ex_ref.kind);
        CHECK_EQ(ex_jit.pc, ex_ref.pc);
        CHECK_EQ(memcmp(&st_jit, &st_ref, sizeof(st_ref)), 0);
        CHECK_EQ(memcmp(ram_jit.data, ram_ref.data, sizeof(ram_ref.data)), 0);
        ir_block_destroy(&b);
        ++steps;
    }
    ir_interp_destroy(&interp);
    munmap(jit, jsz);

    CHECK_EQ(st_jit.rip, ret_sentinel);
    uint64_t expected = 0;
    for (uint64_t i = 1; i <= 20; ++i) expected += (i * i) ^ i;
    CHECK_EQ(st_jit.gpr[X86_RAX], expected);
}

typedef struct {
    unsigned char pages_mem[3 * 4096];
    uint8_t perms[3];
} XPagedRam;

static int xpaged_read(void *ctx, uint64_t addr, void *out, size_t size) {
    XPagedRam *pr = (XPagedRam *)ctx;
    if (size > sizeof(pr->pages_mem) || addr > sizeof(pr->pages_mem) - size) return IR_FAULT_MAPERR;
    for (size_t i = 0; i < size; ++i) {
        size_t pg = (size_t)((addr + i) >> 12);
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_MAPPED)) return IR_FAULT_MAPERR;
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_READ)) return IR_FAULT_ACCERR;
    }
    memcpy(out, pr->pages_mem + addr, size);
    return 0;
}

static int xpaged_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    XPagedRam *pr = (XPagedRam *)ctx;
    if (size > sizeof(pr->pages_mem) || addr > sizeof(pr->pages_mem) - size) return IR_FAULT_MAPERR;
    for (size_t i = 0; i < size; ++i) {
        size_t pg = (size_t)((addr + i) >> 12);
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_MAPPED)) return IR_FAULT_MAPERR;
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_WRITE)) return IR_FAULT_ACCERR;
    }
    memcpy(pr->pages_mem + addr, in, size);
    return 0;
}

static void test_round3_x64_paged_and_wasm_coverage(void) {
    // 1. Real GuestWindow (paged != NULL alongside non-zero limit) on ir_x64_emit
    {
        XPagedRam pr_init;
        memset(&pr_init, 0, sizeof(pr_init));
        for (size_t i = 0; i < sizeof(pr_init.pages_mem); ++i) pr_init.pages_mem[i] = (unsigned char)(i * 37u + 3u);
        pr_init.perms[0] = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
        pr_init.perms[1] = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ;
        pr_init.perms[2] = 0;

        IrBlock b;
        ir_block_init(&b, &xtest_guest);
        ir_begin_insn(&b, 0xf000);
        IrValue ra = ir_get(&b, IR_I64, 0);
        IrValue wa = ir_get(&b, IR_I64, 8);
        IrValue v = ir_load(&b, IR_I64, ra, 0);
        ir_put(&b, 16, v);
        ir_begin_insn(&b, 0xf004);
        ir_store(&b, wa, ir_bin(&b, IR_XOR, v, ir_const(&b, IR_I64, UINT64_C(0xaa55aa55aa55aa55))), 0);
        ir_term_jump(&b, 0xf008);

        size_t jsz = 65536;
        uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
        CHECK(jit != NULL);
        size_t nb = 0;
        CHECK_EQ(ir_x64_emit(&b, jit, jsz, &nb), 0);
        IrX64Fn fn = (IrX64Fn)(uintptr_t)jit;

        static const uint64_t cases[][2] = {
            {0x0010, 0x0020}, {0x1010, 0x0040}, {0x0010, 0x1020},
            {0x2000, 0x0020}, {0x0ffc, 0x0060}, {0x0010, 0x0ffc},
        };
        for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
            XPagedRam r_ref = pr_init, r_jit = pr_init;
            uintptr_t s_ref[1] = {(uintptr_t)r_ref.pages_mem}, s_jit[1] = {(uintptr_t)r_jit.pages_mem}, z[1] = {0};
            GuestWindow g_ref = {.size = sizeof(r_ref.pages_mem), .shift = 14, .slot = s_ref, .load = z, .store = z, .pages = r_ref.perms};
            GuestWindow g_jit = {.size = sizeof(r_jit.pages_mem), .shift = 14, .slot = s_jit, .load = z, .store = z, .pages = r_jit.perms};
            IrMemory m_ref = {.ctx = &r_ref, .delta = (uintptr_t)r_ref.pages_mem, .limit = sizeof(r_ref.pages_mem),
                              .read = xpaged_read, .write = xpaged_write, .paged = &g_ref};
            IrMemory m_jit = {.ctx = &r_jit, .delta = (uintptr_t)r_jit.pages_mem, .limit = sizeof(r_jit.pages_mem),
                              .read = xpaged_read, .write = xpaged_write, .paged = &g_jit};
            XTestState st_ref, st_jit;
            memset(&st_ref, 0, sizeof(st_ref));
            st_ref.r[0] = cases[ci][0]; st_ref.r[1] = cases[ci][1];
            st_jit = st_ref;
            IrInterp interp; ir_interp_init(&interp);
            IrExit ex_ref, ex_jit;
            memset(&ex_ref, 0xaa, sizeof(ex_ref)); memset(&ex_jit, 0x55, sizeof(ex_jit));
            CHECK_EQ(ir_interp_run(&interp, &b, &st_ref, &m_ref, &ex_ref), 0);
            ir_interp_destroy(&interp);
            uint64_t vals[64] = {0};
            fn(&st_jit, &m_jit, &ex_jit, vals);
            CHECK_EQ(ex_jit.kind, ex_ref.kind);
            CHECK_EQ(ex_jit.fault, ex_ref.fault);
            CHECK_EQ(ex_jit.write, ex_ref.write);
            CHECK_EQ(ex_jit.pc, ex_ref.pc);
            CHECK_EQ(ex_jit.info, ex_ref.info);
            CHECK_EQ(memcmp(&st_jit, &st_ref, sizeof(st_ref)), 0);
            CHECK_EQ(memcmp(r_jit.pages_mem, r_ref.pages_mem, sizeof(r_ref.pages_mem)), 0);
        }
        munmap(jit, jsz);
        ir_block_destroy(&b);
    }

    // 2. WASM x86-64: signed/unsigned sub-word loads/stores + OOB trap + f64 helpers + trunc_u(-1.0) trap
    {
        XWBuf m = {0};
        static const uint8_t hdr[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
        xwb_bytes(&m, hdr, 8);
        // Types: 0:(i32)->i64, 1:(f64,f64)->f64, 2:(f64)->i32
        XWBuf s = {0};
        xwb_u32(&s, 3);
        xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7f); xwb_u32(&s, 1); xwb_u8(&s, 0x7e);
        xwb_u8(&s, 0x60); xwb_u32(&s, 2); xwb_u8(&s, 0x7c); xwb_u8(&s, 0x7c); xwb_u32(&s, 1); xwb_u8(&s, 0x7c);
        xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7c); xwb_u32(&s, 1); xwb_u8(&s, 0x7f);
        xwb_sec(&m, 1, &s);
        s.len = 0; xwb_u32(&s, 3); xwb_u32(&s, 0); xwb_u32(&s, 1); xwb_u32(&s, 2); xwb_sec(&m, 3, &s);
        s.len = 0; xwb_u32(&s, 1); xwb_u8(&s, 0x00); xwb_u32(&s, 1); xwb_sec(&m, 5, &s);

        s.len = 0; xwb_u32(&s, 3);
        // func 0: mem_subword(addr): store8(addr, 0xfe), store16(addr+2, 0xff80), store32(addr+4, 0x80000001),
        //         return load8_s(addr) + load16_s(addr+2) + load32_s(addr+4)
        {
            XWBuf f = {0}; xwb_u32(&f, 0);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 0xfe); xwb_u8(&f, 0x3a); xwb_u32(&f, 0); xwb_u32(&f, 0);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, 0xff80); xwb_u8(&f, 0x3b); xwb_u32(&f, 1); xwb_u32(&f, 2);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x41); xwb_i32(&f, (int32_t)0x80000001u); xwb_u8(&f, 0x36); xwb_u32(&f, 2); xwb_u32(&f, 4);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x30); xwb_u32(&f, 0); xwb_u32(&f, 0); // i64.load8_s = -2
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x32); xwb_u32(&f, 1); xwb_u32(&f, 2); // i64.load16_s = -128
            xwb_u8(&f, 0x7c);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x34); xwb_u32(&f, 2); xwb_u32(&f, 4); // i64.load32_s = -2147483647
            xwb_u8(&f, 0x7c); xwb_u8(&f, 0x0b);
            xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
        }
        // func 1: fp_helpers(a, b) -> copysign(min(ceil(abs(a)), floor(b)), b)
        {
            XWBuf f = {0}; xwb_u32(&f, 0);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x99); xwb_u8(&f, 0x9b); // ceil(abs(a))
            xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x9c);                   // floor(b)
            xwb_u8(&f, 0xa4);                                                     // min
            xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0xa6);                   // copysign(..., b)
            xwb_u8(&f, 0x0b);
            xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
        }
        // func 2: trunc_u(d) -> i32.trunc_f64_u
        {
            XWBuf f = {0}; xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0xab); xwb_u8(&f, 0x0b);
            xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
        }
        xwb_sec(&m, 10, &s);

        WasmJitModule mod;
        CHECK_EQ(wasm_jit_module_parse(&mod, m.data, m.len), 0);
        size_t jsz = 65536;
        uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
        CHECK(jit != NULL);
        WasmJitCompiled comp;
        CHECK_EQ(wasm_jit_compile_x64(&mod, jit, jsz, &comp), 0);
        WasmJitInstance inst;
        CHECK_EQ(wasm_jit_instance_init(&inst, &comp, NULL, NULL), 0);

        uint64_t args[2] = {16, 0};
        CHECK_EQ(wasm_jit_call(&inst, 0, args), 0);
        CHECK_EQ((int64_t)args[0], (int64_t)-2 + (int64_t)-128 + (int64_t)-2147483647);
        args[0] = 65532; // offset+4 store32 hits 65536..65540 -> OOB trap!
        CHECK_EQ(wasm_jit_call(&inst, 0, args), WASM_TRAP_MEM_OOB);

        double fa = -2.3, fb = -5.8, fr = 0.0;
        memcpy(&args[0], &fa, 8); memcpy(&args[1], &fb, 8);
        CHECK_EQ(wasm_jit_call(&inst, 1, args), 0);
        memcpy(&fr, &args[0], 8);
        // ceil(abs(-2.3))=3.0, floor(-5.8)=-6.0, min=-6.0, copysign(-6.0, -5.8)=-6.0
        CHECK(fabs(fr - (-6.0)) < 1e-12);

        double fneg = -1.0;
        memcpy(&args[0], &fneg, 8);
        CHECK_EQ(wasm_jit_call(&inst, 2, args), WASM_TRAP_INT_OVERFLOW);

        // Truncated .wasm fuzzing
        for (size_t cut = 0; cut < m.len; cut += 5) {
            WasmJitModule bad;
            if (wasm_jit_module_parse(&bad, m.data, cut) == 0) wasm_jit_module_destroy(&bad);
        }

        wasm_jit_instance_destroy(&inst);
        wasm_jit_compiled_destroy(&comp);
        wasm_jit_module_destroy(&mod);
        munmap(jit, jsz);
    }
}

typedef struct {
    unsigned char raw[16384];
    uint64_t pc;
} XBigState;

static const IrGuest xbig_guest = {
    .name = "xbig",
    .state_size = sizeof(XBigState),
    .pc_offset = (uint32_t)offsetof(XBigState, pc),
};

static void test_round4_x64_big_sse_and_wasm_f32_i64(void) {
    // 1. Large IrBlock (> 2100 ops, disp32 values > 32 KiB) + 16 KiB BigState offsets
    {
        IrBlock b;
        ir_block_init(&b, &xbig_guest);
        ir_begin_insn(&b, 0xf100);
        IrValue v = ir_get(&b, IR_I64, 16360);
        IrValue step = ir_const(&b, IR_I64, 7);
        for (int k = 0; k < 2100; ++k) v = ir_bin(&b, IR_ADD, v, step);
        ir_put(&b, 16352, v);
        ir_put(&b, 5003, ir_bin(&b, IR_XOR, ir_get(&b, IR_I8, 5001), ir_const(&b, IR_I8, 0x3c)));
        ir_put(&b, 9006, ir_bin(&b, IR_ADD, ir_get(&b, IR_I16, 9002), ir_const(&b, IR_I16, 0x2345)));
        ir_term_jump(&b, 0xf104);

        XBigState *st_ref = (XBigState *)calloc(1, sizeof(XBigState));
        XBigState *st_jit = (XBigState *)calloc(1, sizeof(XBigState));
        CHECK(st_ref != NULL && st_jit != NULL);
        for (size_t i = 0; i < sizeof(st_ref->raw); ++i) st_ref->raw[i] = (unsigned char)(i * 17u + 3u);
        memcpy(st_jit, st_ref, sizeof(*st_ref));
        XTestRam ram; memset(&ram, 0, sizeof(ram));
        IrMemory m = {.ctx = &ram, .delta = (uintptr_t)ram.data, .limit = sizeof(ram.data),
                      .read = xram_read, .write = xram_write};

        IrInterp interp; ir_interp_init(&interp);
        IrExit ex_ref, ex_jit;
        CHECK_EQ(ir_interp_run(&interp, &b, st_ref, &m, &ex_ref), 0);
        ir_interp_destroy(&interp);

        size_t jsz = 262144;
        uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
        CHECK(jit != NULL);
        size_t nb = 0;
        CHECK_EQ(ir_x64_emit(&b, jit, jsz, &nb), 0);
        uint64_t *vals = (uint64_t *)calloc(2u * b.nops, sizeof(uint64_t));
        CHECK(vals != NULL);
        ((IrX64Fn)(uintptr_t)jit)(st_jit, &m, &ex_jit, vals);
        free(vals);
        munmap(jit, jsz);

        CHECK_EQ(ex_jit.kind, ex_ref.kind);
        CHECK_EQ(ex_jit.pc, ex_ref.pc);
        CHECK_EQ(memcmp(st_jit, st_ref, sizeof(*st_ref)), 0);
        free(st_ref); free(st_jit);
        ir_block_destroy(&b);
    }

    // 2. Real lifted x86-64 superblock with shifts, rotates, bswap, cmov, mul, and SSE2 FP
    {
        uint8_t code[128];
        X64Buf gb;
        x64_buf_init(&gb, code, sizeof(code));
        x64_add_rr(&gb, 1, X64_RAX, X64_RCX);
        x64_rol_cl(&gb, 1, X64_RAX);
        x64_ror_cl(&gb, 0, X64_RDX);
        x64_bswap(&gb, 1, X64_RAX);
        x64_cmp_rr(&gb, 1, X64_RAX, X64_RDX);
        x64_cmovcc(&gb, X64_L, 1, X64_RBX, X64_RAX);
        x64_imul_rr(&gb, 1, X64_RBX, X64_RDI);
        x64_mov_to_xmm(&gb, 1, 0, X64_R8);
        x64_mov_to_xmm(&gb, 1, 1, X64_R9);
        x64_fadd(&gb, 1, 0, 1);
        x64_fmul(&gb, 1, 0, 1);
        x64_mov_from_xmm(&gb, 1, X64_R10, 0);
        x64_ret(&gb);
        CHECK(x64_ok(&gb));

        X86ProgBuf pb = {0x410000, code, x64_pos(&gb)};
        X86LiftSource src = {&pb, x86_prog_fetch};
        X86LiftOptions opt;
        memset(&opt, 0, sizeof(opt));
        opt.superblock = 1;
        opt.inline_float = 1;

        IrBlock b;
        ir_block_init(&b, &x86_ir_guest);
        CHECK_EQ(x86_lift_block(&b, 0x410000, &src, &opt), 0);

        size_t jsz = 65536;
        uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
        CHECK(jit != NULL);
        size_t nb = 0;
        CHECK_EQ(ir_x64_emit(&b, jit, jsz, &nb), 0);
        IrX64Fn fn = (IrX64Fn)(uintptr_t)jit;

        XTestRam ram; memset(&ram, 0, sizeof(ram));
        uint64_t ret_pc = UINT64_C(0x55550000);
        memcpy(ram.data + 128, &ret_pc, 8);
        IrMemory m = {.ctx = &ram, .delta = (uintptr_t)ram.data, .limit = sizeof(ram.data),
                      .read = xram_read, .write = xram_write};

        uint64_t seed = UINT64_C(0xabcdef0123456789);
        IrInterp interp; ir_interp_init(&interp);
        uint64_t *vals = (uint64_t *)calloc(b.nops ? 2u * b.nops : 2u, sizeof(uint64_t));
        CHECK(vals != NULL);

        for (int iter = 0; iter < 150; ++iter) {
            X86CpuState st_ref, st_jit;
            memset(&st_ref, 0, sizeof(st_ref));
            for (int r = 0; r < 16; ++r) st_ref.gpr[r] = xorshift64(&seed);
            st_ref.gpr[X86_RSP] = 128;
            st_ref.rip = 0x410000;
            uint32_t mxcsr = 0x1f80u;
            memcpy(st_ref.fx + X86_FX_MXCSR, &mxcsr, 4);
            st_jit = st_ref;

            IrExit ex_ref, ex_jit;
            CHECK_EQ(ir_interp_run(&interp, &b, &st_ref, &m, &ex_ref), 0);
            fn(&st_jit, &m, &ex_jit, vals);
            CHECK_EQ(ex_jit.kind, ex_ref.kind);
            CHECK_EQ(ex_jit.pc, ex_ref.pc);
            CHECK_EQ(memcmp(&st_jit, &st_ref, sizeof(st_ref)), 0);
        }
        free(vals);
        ir_interp_destroy(&interp);
        munmap(jit, jsz);
        ir_block_destroy(&b);
    }

    // 3. WASM x86-64: clz(0)/ctz(0), i64 rotl/rotr, f32 demote/promote, u2fp(UINT64_MAX), trunc_sat_u
    {
        XWBuf m = {0};
        static const uint8_t hdr[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
        xwb_bytes(&m, hdr, 8);
        // Types: 0:(i64,i64)->i64, 1:(f64)->f64, 2:(i64)->f64
        XWBuf s = {0};
        xwb_u32(&s, 3);
        xwb_u8(&s, 0x60); xwb_u32(&s, 2); xwb_u8(&s, 0x7e); xwb_u8(&s, 0x7e); xwb_u32(&s, 1); xwb_u8(&s, 0x7e);
        xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7c); xwb_u32(&s, 1); xwb_u8(&s, 0x7c);
        xwb_u8(&s, 0x60); xwb_u32(&s, 1); xwb_u8(&s, 0x7e); xwb_u32(&s, 1); xwb_u8(&s, 0x7c);
        xwb_sec(&m, 1, &s);
        s.len = 0; xwb_u32(&s, 3); xwb_u32(&s, 0); xwb_u32(&s, 1); xwb_u32(&s, 2); xwb_sec(&m, 3, &s);
        s.len = 0; xwb_u32(&s, 3);
        // 0: clz(a) + ctz(a) + rotl(a, b) + rotr(a, b)
        {
            XWBuf f = {0}; xwb_u32(&f, 0);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x79);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x7a); xwb_u8(&f, 0x7c);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x89); xwb_u8(&f, 0x7c);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0x20); xwb_u32(&f, 1); xwb_u8(&f, 0x8a); xwb_u8(&f, 0x7c);
            xwb_u8(&f, 0x0b);
            xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
        }
        // 1: f64.promote_f32(f32.demote_f64(d))
        {
            XWBuf f = {0}; xwb_u32(&f, 0);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0xb6); xwb_u8(&f, 0xbb); xwb_u8(&f, 0x0b);
            xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
        }
        // 2: f64.convert_i64_u(x)
        {
            XWBuf f = {0}; xwb_u32(&f, 0);
            xwb_u8(&f, 0x20); xwb_u32(&f, 0); xwb_u8(&f, 0xba); xwb_u8(&f, 0x0b);
            xwb_u32(&s, (uint32_t)f.len); xwb_bytes(&s, f.data, f.len);
        }
        xwb_sec(&m, 10, &s);

        WasmJitModule mod;
        CHECK_EQ(wasm_jit_module_parse(&mod, m.data, m.len), 0);
        size_t jsz = 65536;
        uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
        CHECK(jit != NULL);
        WasmJitCompiled comp;
        CHECK_EQ(wasm_jit_compile_x64(&mod, jit, jsz, &comp), 0);
        WasmJitInstance inst;
        CHECK_EQ(wasm_jit_instance_init(&inst, &comp, NULL, NULL), 0);

        // clz(0)=64, ctz(0)=64, rotl(0)=0, rotr(0)=0 -> 128
        uint64_t args[2] = {0, 7};
        CHECK_EQ(wasm_jit_call(&inst, 0, args), 0);
        CHECK_EQ(args[0], 128u);

        double d = 3.25, out_d = 0.0;
        memcpy(&args[0], &d, 8);
        CHECK_EQ(wasm_jit_call(&inst, 1, args), 0);
        memcpy(&out_d, &args[0], 8);
        CHECK(fabs(out_d - 3.25) < 1e-12);

        args[0] = UINT64_MAX;
        CHECK_EQ(wasm_jit_call(&inst, 2, args), 0);
        memcpy(&out_d, &args[0], 8);
        CHECK(out_d > 1.844e19 && out_d < 1.845e19);

        wasm_jit_instance_destroy(&inst);
        wasm_jit_compiled_destroy(&comp);
        wasm_jit_module_destroy(&mod);
        munmap(jit, jsz);
    }
}

static void test_round5_x64_vreg_ra_pressure_and_new_vops(void) {
    XTestRam ram;
    memset(&ram, 0, sizeof(ram));
    uint32_t sh32[4] = {0u, 31u, 32u, 0xffffffffu};
    uint64_t sh64[2] = {63u, 64u};
    int16_t pack16[8] = {-32768, -129, -128, -1, 0, 127, 128, 32767};
    int32_t pack32[4] = {-2147483647 - 1, -32769, 32768, 65536};
    memcpy(ram.data + 0, sh32, 16);
    memcpy(ram.data + 16, sh64, 16);
    memcpy(ram.data + 32, pack16, 16);
    memcpy(ram.data + 48, pack32, 16);
    for (size_t i = 64; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)(i * 73u + 0x81u);

    IrBlock b;
    ir_block_init(&b, &xtest_guest);
    ir_begin_insn(&b, 0xf300);
    IrValue vsh32 = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 0), 0);
    IrValue vsh64 = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 16), 0);
    IrValue vp16  = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 32), 0);
    IrValue vp32  = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 48), 0);
    IrValue vx    = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 64), 0);
    IrValue vy    = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 80), 0);

    // 20 simultaneously live IR_V128 values (> 12 xmm4..xmm15 registers, forcing spill + reload)
    // plus all 7 new vector opcodes (VSHLV/VSHRV/VSARV/VPACKSS/VPACKUS/VPMADDWD/VPSADBW):
    IrValue live[20];
    live[0]  = ir_vec(&b, IR_VSHLV, 2, vx, vsh32);
    live[1]  = ir_vec(&b, IR_VSHLV, 3, vx, vsh64);
    live[2]  = ir_vec(&b, IR_VSHRV, 2, vx, vsh32);
    live[3]  = ir_vec(&b, IR_VSHRV, 3, vx, vsh64);
    live[4]  = ir_vec(&b, IR_VSARV, 2, vx, vsh32);
    live[5]  = ir_vec(&b, IR_VSARV, 3, vx, vsh64);
    live[6]  = ir_vec(&b, IR_VPACKSS, 1, vp16, vx);
    live[7]  = ir_vec(&b, IR_VPACKSS, 2, vp32, vy);
    live[8]  = ir_vec(&b, IR_VPACKUS, 1, vp16, vx);
    live[9]  = ir_vec(&b, IR_VPACKUS, 2, vp32, vy);
    live[10] = ir_vec(&b, IR_VPMADDWD, 1, vp16, vx);
    live[11] = ir_vec(&b, IR_VPSADBW, 0, vx, vy);
    for (int k = 12; k < 20; ++k) {
        live[k] = ir_vec(&b, (k & 1) ? IR_VADD : IR_VSUB, (unsigned)(k & 3), live[k - 12], vy);
    }

    IrValue pre = live[0];
    for (int k = 1; k < 16; ++k) pre = ir_bin(&b, IR_XOR, pre, live[k]);
    ir_call(&b, &xtest_helper, IR_I64, ir_conv(&b, IR_TRUNC, IR_I64, pre), ir_const(&b, IR_I64, 7), IR_NONE);
    ir_begin_insn(&b, 0xf304);
    IrValue post = pre;
    for (int k = 16; k < 20; ++k) post = ir_bin(&b, IR_XOR, post, live[k]);
    post = ir_bin(&b, IR_XOR, post, ir_vec(&b, IR_VPMADDWD, 1, post, live[17]));
    post = ir_bin(&b, IR_XOR, post, ir_vec(&b, IR_VPSADBW, 0, post, live[18]));
    ir_store(&b, ir_const(&b, IR_I64, 128), post, 0);
    ir_put(&b, (uint32_t)offsetof(XTestState, r[0]), ir_conv(&b, IR_TRUNC, IR_I64, post));
    ir_term_jump(&b, 0xf308);

    size_t jsz = 65536;
    uint8_t *jit = (uint8_t *)x64_jit_alloc(jsz);
    CHECK(jit != NULL);
    XTestState st;
    memset(&st, 0, sizeof(st));
    diff_x64_block(jit, jsz, &b, &st, &ram, 1);
    diff_x64_block(jit, jsz, &b, &st, &ram, 0);
    munmap(jit, jsz);
    ir_block_destroy(&b);
}
#endif

int main(void) {
    test_x64_asm_encodings();
#if defined(__x86_64__) || defined(_M_X64)
    test_live_ir_x64();
    test_x64_isel();
    test_x64_flags();
    test_x64_vpin_parts();
    test_ir_opt_inverted_comparison();
    test_ir_opt_flag_conditions();
    test_ir_opt_commutative_constant();
    test_live_wasm_jit_x64();
    test_redteam_wasm_jit_x64();
    test_live_lifted_x86_64_loop();
    test_round3_x64_paged_and_wasm_coverage();
    test_round4_x64_big_sse_and_wasm_f32_i64();
    test_round5_x64_vreg_ra_pressure_and_new_vops();
#endif
    return check_result();
}

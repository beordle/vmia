// Differential tests for runtime/arch/ir/emit_aarch64.c against ir_interp_run:
//   - On every host: checks compilation & buffer-overflow handling.
//   - On AArch64 hosts (macOS Apple Silicon MAP_JIT, Linux AArch64 mmap/mprotect): executes every
//     compiled IrBlock natively and asserts byte-exact parity with ir_interp_run across guest
//     state, guest memory, and all IrExit fields.

#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/ir/emit_aarch64.h"
#include "arch/ir/ir.h"
#include "arch/ir/ir_interp.h"
#include "check.h"
#include "shadow_entry_stubs.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(__arm64__)
#include <sys/mman.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

typedef struct {
    uint64_t r[8];
    uint64_t pc;
    unsigned char v[32];      // two 128-bit slots
    unsigned char scratch[32]; // scratch span for LOAD_STATE / STORE_STATE
} TestState;

static uint64_t test_helper_fn(void *state, uint64_t a, uint64_t b, uint64_t c) {
    TestState *s = (TestState *)state;
    s->r[7] += 1;
    return (a * 3u) ^ (b + 17u) ^ (c << 1);
}

static const IrHelper test_helper = {
    .name = "test_helper",
    .fn = test_helper_fn,
    .effects = IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
    .id = 0,
    .version = 1,
};

static const IrHelper *const test_helpers[] = {&test_helper};

static const IrGuest test_guest = {
    .name = "test",
    .state_size = sizeof(TestState),
    .pc_offset = (uint32_t)offsetof(TestState, pc),
    .scratch_offset = (uint32_t)offsetof(TestState, scratch),
    .scratch_size = sizeof(((TestState *)0)->scratch),
    .helpers = test_helpers,
    .helper_count = 1,
};

#if defined(__aarch64__) || defined(__arm64__)
typedef struct {
    unsigned char data[256];
    uint64_t ro_start; // [ro_start, sizeof(data)) is read-only (write returns IR_FAULT_ACCERR)
} TestRam;

static int ram_read(void *ctx, uint64_t addr, void *out, size_t size) {
    TestRam *ram = (TestRam *)ctx;
    if (size > sizeof(ram->data) || addr > sizeof(ram->data) - size) return IR_FAULT_MAPERR;
    memcpy(out, ram->data + addr, size);
    return 0;
}

static int ram_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    TestRam *ram = (TestRam *)ctx;
    if (size > sizeof(ram->data) || addr > sizeof(ram->data) - size) return IR_FAULT_MAPERR;
    if (ram->ro_start && addr + size > ram->ro_start) return IR_FAULT_ACCERR;
    memcpy(ram->data + addr, in, size);
    return 0;
}

static void *jit_page = NULL;
static const size_t jit_page_size = 65536;

static void jit_init(void) {
#if defined(__APPLE__)
    jit_page = mmap(NULL, jit_page_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#else
    jit_page = mmap(NULL, jit_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    CHECK(jit_page != MAP_FAILED && jit_page != NULL);
}

static void jit_fini(void) {
    if (jit_page) munmap(jit_page, jit_page_size);
    jit_page = NULL;
}

static void diff_block(const IrBlock *b, const void *init_state, size_t state_size, const TestRam *init_ram,
                       int use_linear) {
    char why[256];
    if (ir_check(b, why, sizeof(why)) != 0) {
        fprintf(stderr, "ir_check failed: %s\n", why);
        CHECK(0);
    }

    // 1. Run reference interpreter
    unsigned char *st_ref = (unsigned char *)malloc(state_size);
    unsigned char *st_jit = (unsigned char *)malloc(state_size);
    CHECK(st_ref != NULL && st_jit != NULL);
    memcpy(st_ref, init_state, state_size);
    memcpy(st_jit, init_state, state_size);

    TestRam ram_ref = *init_ram;
    TestRam ram_jit = *init_ram;

    IrMemory mem_ref = {
        .ctx = &ram_ref,
        .delta = use_linear ? (uintptr_t)ram_ref.data : 0,
        .limit = use_linear ? sizeof(ram_ref.data) : 0,
        .read = ram_read,
        .write = ram_write,
        .paged = NULL,
    };
    IrMemory mem_jit = {
        .ctx = &ram_jit,
        .delta = use_linear ? (uintptr_t)ram_jit.data : 0,
        .limit = use_linear ? sizeof(ram_jit.data) : 0,
        .read = ram_read,
        .write = ram_write,
        .paged = NULL,
    };

    IrInterp interp;
    ir_interp_init(&interp);
    IrExit ex_ref, ex_jit;
    memset(&ex_ref, 0xaa, sizeof(ex_ref));
    memset(&ex_jit, 0x55, sizeof(ex_jit));
    CHECK_EQ(ir_interp_run(&interp, b, st_ref, &mem_ref, &ex_ref), 0);
    ir_interp_destroy(&interp);

    // 2. Emit & run native AArch64 JIT
#if defined(__APPLE__)
    pthread_jit_write_protect_np(0);
#else
    CHECK_EQ(mprotect(jit_page, jit_page_size, PROT_READ | PROT_WRITE), 0);
#endif
    size_t words = 0;
    CHECK_EQ(ir_a64_emit(b, (uint32_t *)jit_page, jit_page_size / 4, &words), 0);
    CHECK(words > 0);
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(jit_page, words * 4);
#else
    CHECK_EQ(mprotect(jit_page, jit_page_size, PROT_READ | PROT_EXEC), 0);
    __builtin___clear_cache((char *)jit_page, (char *)jit_page + words * 4);
#endif

    uint64_t *values = (uint64_t *)calloc(b->nops ? 2u * b->nops : 2u, sizeof(uint64_t));
    CHECK(values != NULL);
    IrA64Fn fn = (IrA64Fn)(uintptr_t)jit_page;
    fn(st_jit, &mem_jit, &ex_jit, values);
    free(values);

    // 3. Compare state, memory, and IrExit bit-for-bit
    CHECK_EQ(ex_jit.kind, ex_ref.kind);
    CHECK_EQ(ex_jit.trap, ex_ref.trap);
    CHECK_EQ(ex_jit.hint, ex_ref.hint);
    CHECK_EQ(ex_jit.fault, ex_ref.fault);
    CHECK_EQ(ex_jit.write, ex_ref.write);
    CHECK_EQ(ex_jit.stack, ex_ref.stack);
    CHECK_EQ(ex_jit.insn, ex_ref.insn);
    CHECK_EQ(ex_jit.pc, ex_ref.pc);
    CHECK_EQ(ex_jit.info, ex_ref.info);
    CHECK_EQ(memcmp(st_jit, st_ref, state_size), 0);
    CHECK_EQ(memcmp(ram_jit.data, ram_ref.data, sizeof(ram_ref.data)), 0);

    free(st_ref);
    free(st_jit);
}

static void test_diff_scalar_ops(void) {
    static const IrType types[] = {IR_I8, IR_I16, IR_I32, IR_I64};
    static const uint64_t vals[] = {0, 1, 7, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0x7fffffff, 0x80000000u,
                                    UINT64_C(0x8000000000000000), UINT64_MAX};
    TestRam ram;
    memset(&ram, 0, sizeof(ram));

    for (size_t ti = 0; ti < sizeof(types) / sizeof(types[0]); ++ti) {
        IrType ty = types[ti];
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0x1000);
        IrValue a = ir_get(&b, ty, (uint32_t)offsetof(TestState, r[0]));
        IrValue bv = ir_get(&b, ty, (uint32_t)offsetof(TestState, r[1]));

        IrValue v0 = ir_bin(&b, IR_ADD, a, bv);
        v0 = ir_bin(&b, IR_SUB, v0, bv);
        v0 = ir_bin(&b, IR_MUL, v0, a);
        v0 = ir_bin(&b, IR_ANDN, v0, bv);
        v0 = ir_bin(&b, IR_XOR, v0, ir_un(&b, IR_NOT, a));
        v0 = ir_bin(&b, IR_OR, v0, ir_un(&b, IR_NEG, bv));
        v0 = ir_bin(&b, IR_SHL, v0, bv);
        v0 = ir_bin(&b, IR_SHR, v0, a);
        v0 = ir_bin(&b, IR_SAR, v0, bv);
        v0 = ir_bin(&b, IR_ROL, v0, a);
        v0 = ir_bin(&b, IR_ROR, v0, bv);
        IrValue v1 = ir_bin(&b, IR_UDIV, a, bv);
        IrValue v2 = ir_bin(&b, IR_UREM, a, bv);
        IrValue v3 = ir_bin(&b, IR_SDIV, a, bv);
        IrValue v4 = ir_bin(&b, IR_SREM, a, bv);
        IrValue v5 = ir_un(&b, IR_CLZ, a);
        IrValue v6 = ir_un(&b, IR_CTZ, bv);

        IrValue w0 = (ty == IR_I64) ? v0 : ir_conv(&b, IR_ZEXT, IR_I64, v0);
        IrValue w1 = (ty == IR_I64) ? v1 : ir_conv(&b, IR_ZEXT, IR_I64, v1);
        IrValue w2 = (ty == IR_I64) ? v2 : ir_conv(&b, IR_ZEXT, IR_I64, v2);
        IrValue w3 = (ty == IR_I64) ? v3 : ir_conv(&b, IR_SEXT, IR_I64, v3);
        IrValue w4 = (ty == IR_I64) ? v4 : ir_conv(&b, IR_ZEXT, IR_I64, v4);
        IrValue w5 = (ty == IR_I64) ? v5 : ir_conv(&b, IR_ZEXT, IR_I64, v5);
        IrValue w6 = (ty == IR_I64) ? v6 : ir_conv(&b, IR_ZEXT, IR_I64, v6);

        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), w0);
        ir_put(&b, (uint32_t)offsetof(TestState, r[3]), w1);
        ir_put(&b, (uint32_t)offsetof(TestState, r[4]), w2);
        ir_put(&b, (uint32_t)offsetof(TestState, r[5]), w3);
        ir_put(&b, (uint32_t)offsetof(TestState, r[6]), w4);
        ir_put(&b, (uint32_t)offsetof(TestState, r[7]), ir_bin(&b, IR_ADD, w5, w6));
        ir_term_jump(&b, 0x1004);

        for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); ++i) {
            TestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = vals[i];
            st.r[1] = vals[(i + 5) % (sizeof(vals) / sizeof(vals[0]))];
            diff_block(&b, &st, sizeof(st), &ram, 1);
            // Explicitly test div-by-zero and INT_MIN / -1
            st.r[1] = 0;
            diff_block(&b, &st, sizeof(st), &ram, 1);
            st.r[1] = UINT64_MAX;
            diff_block(&b, &st, sizeof(st), &ram, 1);
        }
        ir_block_destroy(&b);
    }
}

// IR_ADDV and IR_SUBV (the V flag of an addition and of a subtraction), as a value, selected on
// and branched on, at the boundaries of signed overflow in both widths.
static void test_diff_overflow_ops(void) {
    static const uint64_t vals[] = {0, 1, 2, 0x7ffffffe, 0x7fffffff, 0x80000000u, 0x80000001u, 0xffffffffu,
                                    UINT64_C(0x7ffffffffffffffe), UINT64_C(0x7fffffffffffffff),
                                    UINT64_C(0x8000000000000000), UINT64_C(0x8000000000000001), UINT64_MAX};
    enum { N = sizeof(vals) / sizeof(vals[0]) };
    TestRam ram;
    memset(&ram, 0, sizeof(ram));
    for (int wide = 0; wide <= 1; ++wide) {
        for (int sub = 0; sub <= 1; ++sub) {
            IrBlock b;
            ir_block_init(&b, &test_guest);
            ir_begin_insn(&b, 0x1000);
            IrType ty = wide ? IR_I64 : IR_I32;
            IrValue x = ir_get(&b, ty, (uint32_t)offsetof(TestState, r[0]));
            IrValue y = ir_get(&b, ty, (uint32_t)offsetof(TestState, r[1]));
            IrValue v = ir_cmp(&b, sub ? IR_SUBV : IR_ADDV, x, y);
            IrValue k = ir_cmp(&b, sub ? IR_SUBV : IR_ADDV, x, ir_const(&b, ty, 1));
            ir_put(&b, (uint32_t)offsetof(TestState, r[2]), ir_conv(&b, IR_ZEXT, IR_I64, v));
            ir_put(&b, (uint32_t)offsetof(TestState, r[3]), ir_conv(&b, IR_ZEXT, IR_I64, k));
            ir_put(&b, (uint32_t)offsetof(TestState, r[4]),
                   ir_select(&b, v, ir_const(&b, IR_I64, 0x1111), ir_const(&b, IR_I64, 0x2222)));
            ir_term_branch(&b, v, 0x2000, 0x3000);
            for (unsigned i = 0; i < N; ++i) {
                for (unsigned j = 0; j < N; ++j) {
                    TestState st;
                    memset(&st, 0, sizeof(st));
                    st.r[0] = vals[i];
                    st.r[1] = vals[j];
                    diff_block(&b, &st, sizeof(st), &ram, 1);
                }
            }
            ir_block_destroy(&b);
        }
    }
}

static void test_diff_mem_calls_exits_and_fp(void) {
    TestRam ram;
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)(i * 37u + 11u);

    // 1. Memory load/store (linear + callback), atomic RMW, CMPXCHG, CALL, CALL_IF, EXIT_IF
    IrBlock b;
    ir_block_init(&b, &test_guest);
    ir_begin_insn(&b, 0x2000);
    IrValue addr = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
    IrValue cond = ir_get(&b, IR_I32, (uint32_t)offsetof(TestState, r[1]));
    IrValue loaded = ir_load(&b, IR_I32, addr, 0);
    IrValue bumped = ir_bin(&b, IR_ADD, loaded, ir_const(&b, IR_I32, 99));
    ir_store(&b, addr, bumped, 0);
    ir_begin_insn(&b, 0x2004);
    IrValue rmw = ir_rmw(&b, IR_RMW_ADD, ir_const(&b, IR_I64, 32), ir_const(&b, IR_I64, 5), 0);
    ir_begin_insn(&b, 0x2008);
    IrValue cas = ir_cmpxchg(&b, ir_const(&b, IR_I64, 40), ir_const(&b, IR_I64, 0), ir_const(&b, IR_I64, 0xbeef), 0);
    ir_begin_insn(&b, 0x200c);
    IrValue h1 = ir_call(&b, &test_helper, IR_I64, rmw, cas, addr);
    IrValue h2 = ir_call_if(&b, cond, &test_helper, IR_I64, h1, addr);
    ir_put(&b, (uint32_t)offsetof(TestState, r[2]), h1);
    ir_put(&b, (uint32_t)offsetof(TestState, r[3]), h2);
    ir_begin_insn(&b, 0x2010);
    ir_exit_if(&b, ir_cmp(&b, IR_EQ, cond, ir_const(&b, IR_I32, 2)), IR_TRAP_NONE, 0x9999);
    ir_begin_insn(&b, 0x2014);
    ir_exit_if(&b, ir_cmp(&b, IR_EQ, cond, ir_const(&b, IR_I32, 3)), IR_TRAP_DIVIDE, 0xdead);
    ir_begin_insn(&b, 0x2018);
    ir_term_branch(&b, cond, 0x3000, 0x4000);

    for (int linear = 0; linear <= 1; ++linear) {
        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 16;
        for (uint64_t c = 0; c <= 3; ++c) {
            st.r[1] = c;
            diff_block(&b, &st, sizeof(st), &ram, linear);
        }
        // Out-of-bounds fault test
        st.r[0] = 255;
        st.r[1] = 0;
        diff_block(&b, &st, sizeof(st), &ram, linear);
    }
    ir_block_destroy(&b);

    // 2. Floats (with NaN) + V128 vector ops + SYSCALL terminator
    ir_block_init(&b, &test_guest);
    ir_begin_insn(&b, 0x5000);
    IrValue fa = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
    IrValue fb = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
    IrValue fsum = ir_bin(&b, IR_FADD, fa, fb);
    IrValue fsq = ir_un(&b, IR_FSQRT, fsum);
    IrValue fi = ir_conv(&b, IR_FTOSI, IR_I64, fsq);
    ir_put(&b, (uint32_t)offsetof(TestState, r[2]), fsq);
    ir_put(&b, (uint32_t)offsetof(TestState, r[3]), fi);
    IrValue va = ir_get(&b, IR_V128, (uint32_t)offsetof(TestState, v[0]));
    IrValue vb = ir_get(&b, IR_V128, (uint32_t)offsetof(TestState, v[16]));
    IrValue vc = ir_vec(&b, IR_VADD, 2, va, vb);
    ir_put(&b, (uint32_t)offsetof(TestState, v[0]), vc);
    IrOp msk = {.op = IR_VMOVMSK8, .ty = IR_I32, .sty = IR_V128, .a = vc, .b = IR_NONE, .c = IR_NONE};
    ir_put(&b, (uint32_t)offsetof(TestState, r[4]), ir_conv(&b, IR_ZEXT, IR_I64, ir_emit(&b, &msk)));
    ir_term_syscall(&b, 0x5004);

    TestState st;
    memset(&st, 0, sizeof(st));
    double d1 = 12.25, d2 = 3.75;
    memcpy(&st.r[0], &d1, 8);
    memcpy(&st.r[1], &d2, 8);
    for (size_t i = 0; i < 32; ++i) st.v[i] = (unsigned char)(i * 19u + 0x80u);
    diff_block(&b, &st, sizeof(st), &ram, 1);

    // Negative input to sqrt -> canonical positive quiet NaN
    d1 = -10.0;
    memcpy(&st.r[0], &d1, 8);
    diff_block(&b, &st, sizeof(st), &ram, 1);
    ir_block_destroy(&b);
}

static uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

typedef struct {
    uint64_t base;
    const unsigned char *bytes;
    size_t len;
} ProgBuf;

static size_t prog_fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    const ProgBuf *p = (const ProgBuf *)ctx;
    if (pc < p->base || pc >= p->base + p->len) return 0;
    size_t off = (size_t)(pc - p->base);
    size_t avail = p->len - off;
    size_t n = avail < max ? avail : max;
    memcpy(buf, p->bytes + off, n);
    return n;
}

static void test_diff_real_lifted_aarch64(void) {
    // Lift a real sequence of AArch64 instructions into IrBlock, optimize with ir_optimize,
    // and differential-test ir_a64_emit vs ir_interp_run across 200 randomized register states.
    const uint32_t prog[] = {
        0x8b010000u, // add x0, x0, x1
        0xcb020000u, // sub x0, x0, x2
        0x9b037c04u, // mul x4, x0, x3
        0xca040025u, // eor x5, x1, x4
        0x9100a4a5u, // add x5, x5, #41
        0xeb05001fu, // cmp x0, x5
        0x9a84b006u, // csel x6, x0, x4, lt
        0xd65f03c0u, // ret
    };
    ProgBuf pb = {0x400000, (const unsigned char *)prog, sizeof(prog)};
    AArch64LiftSource src = {&pb, prog_fetch};
    IrBlock b;
    ir_block_init(&b, &aarch64_ir_guest);
    AArch64LiftOptions opt;
    memset(&opt, 0, sizeof(opt));
    CHECK_EQ(aarch64_lift_block(&b, 0x400000, &src, &opt), 0);
    ir_optimize(&b);

    TestRam ram;
    memset(&ram, 0, sizeof(ram));
    uint64_t seed = UINT64_C(0x9e3779b97f4a7c15);
    for (int iter = 0; iter < 200; ++iter) {
        AArch64CpuState st;
        memset(&st, 0, sizeof(st));
        for (int r = 0; r < 31; ++r) st.x[r] = xorshift64(&seed);
        st.pc = 0x400000;
        diff_block(&b, &st, sizeof(st), &ram, 1);
    }
    ir_block_destroy(&b);
}

static void test_diff_edge_cases(void) {
    TestRam ram;
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)(i * 13u + 5u);

    // 1. All 6 comparisons across all 4 integer widths + BSWAP/UMULH/SMULH/POPCNT/PARITY8/DIV2
    static const IrType types[] = {IR_I8, IR_I16, IR_I32, IR_I64};
    static const IrOpcode cmps[] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES};
    static const uint64_t edge[] = {0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff,
                                    0x7fffffff, 0x80000000u, UINT64_C(0x7fffffffffffffff),
                                    UINT64_C(0x8000000000000000), UINT64_MAX};
    for (size_t ti = 0; ti < 4; ++ti) {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0x6000);
        IrValue a = ir_get(&b, types[ti], (uint32_t)offsetof(TestState, r[0]));
        IrValue bv = ir_get(&b, types[ti], (uint32_t)offsetof(TestState, r[1]));
        IrValue acc = ir_const(&b, IR_I64, 0);
        for (size_t ci = 0; ci < 6; ++ci) {
            IrValue c = ir_conv(&b, IR_ZEXT, IR_I64, ir_cmp(&b, cmps[ci], a, bv));
            acc = ir_bin(&b, IR_OR, ir_bin(&b, IR_SHL, acc, ir_const(&b, IR_I64, 1)), c);
        }
        IrValue pc = ir_un(&b, IR_POPCNT, a);
        IrValue p8 = ir_un(&b, IR_PARITY8, a);
        IrValue sw = (types[ti] == IR_I8) ? a : ir_un(&b, IR_BSWAP, a);
        IrValue sel = ir_select(&b, ir_cmp(&b, IR_NE, bv, ir_const(&b, types[ti], 0)), a, bv);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), acc);
        ir_put(&b, (uint32_t)offsetof(TestState, r[3]), types[ti] == IR_I64 ? pc : ir_conv(&b, IR_ZEXT, IR_I64, pc));
        ir_put(&b, (uint32_t)offsetof(TestState, r[4]), ir_conv(&b, IR_ZEXT, IR_I64, p8));
        ir_put(&b, (uint32_t)offsetof(TestState, r[5]), types[ti] == IR_I64 ? sw : ir_conv(&b, IR_ZEXT, IR_I64, sw));
        ir_put(&b, (uint32_t)offsetof(TestState, r[6]), types[ti] == IR_I64 ? sel : ir_conv(&b, IR_ZEXT, IR_I64, sel));
        ir_term_jump_ind(&b, ir_const(&b, IR_I64, 0x6100), IR_HINT_RETURN);

        for (size_t i = 0; i < sizeof(edge) / sizeof(edge[0]); ++i) {
            TestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = edge[i];
            st.r[1] = edge[(i * 5 + 3) % (sizeof(edge) / sizeof(edge[0]))];
            diff_block(&b, &st, sizeof(st), &ram, 1);
        }
        ir_block_destroy(&b);
    }

    // 2. 64-bit UMULH/SMULH + 128-by-64 UDIV2/UREM2/SDIV2/SREM2/FAULTS + IR_TERM_TRAP
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0x7000);
        IrValue hi = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue lo = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
        IrValue d = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[2]));
        ir_put(&b, (uint32_t)offsetof(TestState, r[3]), ir_bin(&b, IR_UMULH, lo, d));
        ir_put(&b, (uint32_t)offsetof(TestState, r[4]), ir_bin(&b, IR_SMULH, lo, d));
        ir_put(&b, (uint32_t)offsetof(TestState, r[5]), ir_div2(&b, IR_UDIV2, hi, lo, d));
        ir_put(&b, (uint32_t)offsetof(TestState, r[6]), ir_div2(&b, IR_SREM2, hi, lo, d));
        IrValue uf = ir_conv(&b, IR_ZEXT, IR_I64, ir_div2(&b, IR_UDIV2_FAULTS, hi, lo, d));
        IrValue sf = ir_conv(&b, IR_ZEXT, IR_I64, ir_div2(&b, IR_SDIV2_FAULTS, hi, lo, d));
        ir_put(&b, (uint32_t)offsetof(TestState, r[7]), ir_bin(&b, IR_OR, ir_bin(&b, IR_SHL, uf, ir_const(&b, IR_I64, 1)), sf));
        ir_term_trap(&b, IR_TRAP_BREAKPOINT, 0x7004, 0x1234);

        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 3;
        st.r[1] = UINT64_C(0x123456789abcdef0);
        st.r[2] = 17;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[2] = 0; // divide by zero
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[0] = UINT64_MAX;
        st.r[1] = UINT64_C(0x8000000000000000);
        st.r[2] = UINT64_MAX; // signed overflow
        diff_block(&b, &st, sizeof(st), &ram, 1);
        ir_block_destroy(&b);
    }

    // 3. Memory edge cases: wraparound addr (UINT64_MAX), boundary straddle, IR_MEM_ALIGNED,
    //    IR_MEM_STACK, unaligned state offset, and LOAD_STATE/STORE_STATE.
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0x8000);
        IrValue addr = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue v = ir_load(&b, IR_I64, addr, IR_MEM_ALIGNED | IR_MEM_STACK);
        // Unaligned state offset (offset 3 inside TestState)
        ir_put(&b, 3, ir_conv(&b, IR_TRUNC, IR_I32, v));
        ir_term_jump(&b, 0x8004);

        uint64_t addrs[] = {8, 12, 250, 256, UINT64_MAX - 2, UINT64_MAX};
        for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); ++i) {
            TestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = addrs[i];
            diff_block(&b, &st, sizeof(st), &ram, 1);
            diff_block(&b, &st, sizeof(st), &ram, 0);
        }
        ir_block_destroy(&b);
    }

    // 4. Large block (> 2100 ops) to exercise emit_load_val / emit_store_val offset > 32760 path.
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0x9000);
        IrValue v = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue step = ir_const(&b, IR_I64, 3);
        for (int k = 0; k < 2100; ++k) v = ir_bin(&b, IR_ADD, v, step);
        ir_put(&b, (uint32_t)offsetof(TestState, r[1]), v);
        ir_term_jump(&b, 0x9004);

        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 100;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        ir_block_destroy(&b);
    }
}

static void test_diff_random_ir_blocks(void) {
    static const IrType types[] = {IR_I8, IR_I16, IR_I32, IR_I64};
    static const IrOpcode bin_ops[] = {
        IR_ADD, IR_SUB, IR_MUL, IR_AND, IR_OR, IR_XOR, IR_ANDN,
        IR_SHL, IR_SHR, IR_SAR, IR_ROL, IR_ROR,
        IR_UDIV, IR_UREM, IR_SDIV, IR_SREM,
    };
    static const IrOpcode un_ops[] = {IR_NOT, IR_NEG, IR_CLZ, IR_CTZ, IR_POPCNT};
    static const IrOpcode cmp_ops[] = {IR_EQ, IR_NE, IR_LTU, IR_LEU, IR_LTS, IR_LES};

    TestRam ram;
    uint64_t seed = UINT64_C(0xdeadbeefcafebabe);
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)xorshift64(&seed);

    for (int iter = 0; iter < 500; ++iter) {
        IrType ty = types[xorshift64(&seed) & 3u];
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xa000);

        IrValue pool[32];
        int npool = 0;
        for (int r = 0; r < 4; ++r)
            pool[npool++] = ir_get(&b, ty, (uint32_t)(offsetof(TestState, r[0]) + (size_t)r * 8u));

        int nops = 6 + (int)(xorshift64(&seed) % 14u);
        for (int k = 0; k < nops && npool < 30; ++k) {
            uint64_t pick = xorshift64(&seed) % 10u;
            IrValue a = pool[xorshift64(&seed) % (uint64_t)npool];
            IrValue bv = pool[xorshift64(&seed) % (uint64_t)npool];
            if (pick < 5) {
                IrOpcode op = bin_ops[xorshift64(&seed) % (sizeof(bin_ops) / sizeof(bin_ops[0]))];
                pool[npool++] = ir_bin(&b, op, a, bv);
            } else if (pick < 7) {
                IrOpcode op = un_ops[xorshift64(&seed) % (sizeof(un_ops) / sizeof(un_ops[0]))];
                pool[npool++] = ir_un(&b, op, a);
            } else if (pick < 9) {
                IrOpcode cop = cmp_ops[xorshift64(&seed) % 6u];
                IrValue cond = ir_cmp(&b, cop, a, bv);
                IrValue c = pool[xorshift64(&seed) % (uint64_t)npool];
                pool[npool++] = ir_select(&b, cond, a, c);
            } else {
                pool[npool++] = ir_const(&b, ty, xorshift64(&seed));
            }
        }
        // Write final 4 values back to state
        for (int r = 0; r < 4; ++r) {
            IrValue v = pool[npool - 1 - (r % npool)];
            IrValue w = (ty == IR_I64) ? v : ir_conv(&b, (r & 1) ? IR_SEXT : IR_ZEXT, IR_I64, v);
            ir_put(&b, (uint32_t)(offsetof(TestState, r[4]) + (size_t)r * 8u), w);
        }
        if (iter & 1) ir_term_jump(&b, 0xa004);
        else {
            IrValue cond = ir_cmp(&b, IR_NE, pool[npool - 1], ir_const(&b, ty, 0));
            ir_term_branch(&b, cond, 0xa100, 0xa200);
        }

        if (iter % 2 == 0) ir_optimize(&b);

        TestState st;
        memset(&st, 0, sizeof(st));
        for (int r = 0; r < 8; ++r) st.r[r] = xorshift64(&seed);
        diff_block(&b, &st, sizeof(st), &ram, 1);
        ir_block_destroy(&b);
    }
}

static void test_diff_redteam_cold_state_v128_fp(void) {
    TestRam ram;
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)(i * 29u + 7u);

    // 1. IR_OP_COLD + early fault vs normal completion
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xb000);
        IrValue a = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue addr = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
        // This PUT becomes IR_OP_COLD after ir_optimize because the next insn overwrites r[2]
        // after a potentially faulting LOAD.
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), ir_bin(&b, IR_ADD, a, ir_const(&b, IR_I64, 111)));
        ir_begin_insn(&b, 0xb004);
        IrValue loaded = ir_load(&b, IR_I64, addr, 0);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), ir_bin(&b, IR_ADD, loaded, ir_const(&b, IR_I64, 222)));
        ir_term_jump(&b, 0xb008);
        ir_optimize(&b);

        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 50;
        st.r[1] = 16; // valid load
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[1] = 252; // faulting load -> cold PUT r[2]=161 must be visible!
        diff_block(&b, &st, sizeof(st), &ram, 1);
        diff_block(&b, &st, sizeof(st), &ram, 0);
        ir_block_destroy(&b);
    }

    // 2. LOAD_STATE / STORE_STATE (cond=IR_NONE, cond=0, cond=1, and fault)
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xb100);
        IrValue src = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue dst = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
        IrValue cond = ir_get(&b, IR_I32, (uint32_t)offsetof(TestState, r[2]));
        ir_load_state(&b, src, (uint32_t)offsetof(TestState, scratch), 24, 0);
        ir_store_state(&b, dst, (uint32_t)offsetof(TestState, scratch), 24, cond, 0);
        ir_term_jump(&b, 0xb104);

        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 8;
        st.r[1] = 64;
        st.r[2] = 0; // store skipped
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[2] = 1; // store executed
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[1] = 240; // store faults when cond=1, succeeds when cond=0
        st.r[2] = 0;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[2] = 1;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        ir_block_destroy(&b);
    }

    // 3. Full V128 vector suite + V128 LOAD/STORE/ZEXT/TRUNC/SELECT/bitwise
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xb200);
        IrValue va = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 16), 0);
        IrValue vb = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 32), 0);
        IrValue sc = ir_get(&b, IR_I32, (uint32_t)offsetof(TestState, r[0]));
        IrValue vc = ir_vec(&b, IR_VADD, 0, va, vb);
        vc = ir_vec(&b, IR_VSUB, 1, vc, vb);
        vc = ir_vec(&b, IR_VMUL, 2, vc, va);
        vc = ir_vec(&b, IR_VCMPEQ, 0, vc, va);
        vc = ir_vec(&b, IR_VMINU, 0, vc, vb);
        vc = ir_vec(&b, IR_VMAXU, 1, vc, va);
        vc = ir_vec(&b, IR_VEXTMUL, 1, vc, vb);
        IrValue sp = ir_vec(&b, IR_VSPLAT, 2, sc, IR_NONE);
        vc = ir_bin(&b, IR_XOR, vc, sp);
        vc = ir_bin(&b, IR_ANDN, vc, va);
        vc = ir_un(&b, IR_NOT, vc);
        vc = ir_vec(&b, IR_VSHLI, 2, vc, ir_const(&b, IR_I64, 5));
        vc = ir_vec(&b, IR_VSHRI, 2, vc, ir_const(&b, IR_I64, 3));
        vc = ir_vec(&b, IR_VSARI, 2, vc, ir_const(&b, IR_I64, 4));
        vc = ir_vec_imm(&b, IR_VBSHL, vc, 3);
        vc = ir_vec_imm(&b, IR_VBSHR, vc, 2);
        vc = ir_vec_imm(&b, IR_VSHUF32, vc, 0x1b);
        vc = ir_vec(&b, IR_VUNPCKL, 1, vc, vb);
        vc = ir_vec(&b, IR_VUNPCKH, 2, vc, va);
        vc = ir_vec(&b, IR_VSWIZZLE, 0, vc, vb);
        IrValue zv = ir_conv(&b, IR_ZEXT, IR_V128, sc);
        IrValue sel = ir_select(&b, sc, vc, zv);
        ir_store(&b, ir_const(&b, IR_I64, 96), sel, 0);
        ir_put(&b, (uint32_t)offsetof(TestState, r[1]), ir_conv(&b, IR_TRUNC, IR_I64, sel));
        ir_term_jump(&b, 0xb204);

        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 0x12345678u;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[0] = 0;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        ir_block_destroy(&b);
    }

    // 4. Full scalar f32 & f64 suite (including +-0, +-inf, NaN, saturation bounds)
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xb300);
        IrValue a64 = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue b64 = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
        IrValue f1 = ir_bin(&b, IR_FADD, a64, b64);
        IrValue f2 = ir_bin(&b, IR_FSUB, f1, b64);
        IrValue f3 = ir_bin(&b, IR_FMUL, f2, b64);
        IrValue f4 = ir_bin(&b, IR_FDIV, f3, b64);
        IrValue f32 = ir_conv(&b, IR_FCVT, IR_I32, f4);
        IrValue f32s = ir_un(&b, IR_FSQRT, f32);
        IrValue back64 = ir_conv(&b, IR_FCVT, IR_I64, f32s);
        IrValue cmp = ir_bin(&b, IR_OR,
                             ir_bin(&b, IR_OR, ir_cmp(&b, IR_FEQ, a64, b64), ir_cmp(&b, IR_FLT, a64, b64)),
                             ir_cmp(&b, IR_FLE, a64, b64));
        IrValue si = ir_conv(&b, IR_FTOSI, IR_I64, a64);
        IrValue sf = ir_conv(&b, IR_SITOF, IR_I64, si);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), back64);
        ir_put(&b, (uint32_t)offsetof(TestState, r[3]), ir_conv(&b, IR_ZEXT, IR_I64, cmp));
        ir_put(&b, (uint32_t)offsetof(TestState, r[4]), si);
        ir_put(&b, (uint32_t)offsetof(TestState, r[5]), sf);
        ir_term_jump(&b, 0xb304);

        static const uint64_t fbits[] = {
            UINT64_C(0x0000000000000000), // +0.0
            UINT64_C(0x8000000000000000), // -0.0
            UINT64_C(0x4024000000000000), // 10.0
            UINT64_C(0xc024000000000000), // -10.0
            UINT64_C(0x7ff0000000000000), // +inf
            UINT64_C(0xfff0000000000000), // -inf
            UINT64_C(0x7ff8000000001234), // qNaN with payload
            UINT64_C(0x43f0000000000000), // > INT64_MAX
        };
        for (size_t i = 0; i < sizeof(fbits) / sizeof(fbits[0]); ++i) {
            TestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = fbits[i];
            st.r[1] = fbits[(i + 3) % (sizeof(fbits) / sizeof(fbits[0]))];
            diff_block(&b, &st, sizeof(st), &ram, 1);
        }
        ir_block_destroy(&b);
    }

    // 5. Real lifted AArch64 superblock with branches, loads/stores, bitops, div, and FP
    {
        const uint32_t prog[] = {
            0xf9400022u, // ldr x2, [x1]
            0x9ac30844u, // udiv x4, x2, x3
            0x9ac30c45u, // sdiv x5, x2, x3
            0xdac01086u, // clz x6, x4
            0xdac000a7u, // rbit x7, x5
            0x8b0600e8u, // add x8, x7, x6
            0xf9000428u, // str x8, [x1, #8]
            0xb4000040u, // cbz x0, +2 insns
            0x91000400u, // add x0, x0, #1
            0xd65f03c0u, // ret
        };
        ProgBuf pb = {0x500000, (const unsigned char *)prog, sizeof(prog)};
        AArch64LiftSource src = {&pb, prog_fetch};
        IrBlock b;
        ir_block_init(&b, &aarch64_ir_guest);
        AArch64LiftOptions opt;
        memset(&opt, 0, sizeof(opt));
        opt.superblock = 1;
        CHECK_EQ(aarch64_lift_block(&b, 0x500000, &src, &opt), 0);
        ir_optimize(&b);

        uint64_t seed = UINT64_C(0x13579bdf2468ace0);
        for (int iter = 0; iter < 300; ++iter) {
            AArch64CpuState st;
            memset(&st, 0, sizeof(st));
            for (int r = 0; r < 31; ++r) st.x[r] = xorshift64(&seed);
            st.x[0] = (iter % 3 == 0) ? 0 : xorshift64(&seed);
            st.x[1] = (iter % 10 == 0) ? 250 : ((xorshift64(&seed) % 200u) & ~7u); // mix valid + faulting
            st.x[3] = (iter % 7 == 0) ? 0 : xorshift64(&seed);                    // mix div-by-0
            st.pc = 0x500000;
            diff_block(&b, &st, sizeof(st), &ram, iter & 1);
        }
        ir_block_destroy(&b);
    }
}

static void test_diff_atomics_narrow_calls_and_unaligned_mem(void) {
    TestRam ram;
    memset(&ram, 0, sizeof(ram));
    for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)(i * 17u + 3u);
    ram.ro_start = 192; // [192..256) is read-only for callback-mode write-fault testing

    // 1. ATOMIC_RMW (all 5 kinds x all 4 widths) + CMPXCHG (match, mismatch, read-fault write=0,
    //    RO write-fault write=1, aligned fault write=1)
    static const IrType types[] = {IR_I8, IR_I16, IR_I32, IR_I64};
    static const IrRmw rmws[] = {IR_RMW_XCHG, IR_RMW_ADD, IR_RMW_AND, IR_RMW_OR, IR_RMW_XOR};
    for (size_t ti = 0; ti < 4; ++ti) {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xc000);
        IrValue addr = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue val = ir_get(&b, types[ti], (uint32_t)offsetof(TestState, r[1]));
        IrValue old = ir_rmw(&b, rmws[ti % 5], addr, val, 0);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]),
               types[ti] == IR_I64 ? old : ir_conv(&b, IR_ZEXT, IR_I64, old));
        ir_begin_insn(&b, 0xc004);
        IrValue old2 = ir_cmpxchg(&b, addr, val, ir_const(&b, types[ti], 0x5a), 0);
        ir_put(&b, (uint32_t)offsetof(TestState, r[3]),
               types[ti] == IR_I64 ? old2 : ir_conv(&b, IR_ZEXT, IR_I64, old2));
        ir_term_jump(&b, 0xc008);

        uint64_t addrs[] = {16, 17, 200, 255}; // aligned, unaligned, RO page, OOB read-fault
        for (size_t ai = 0; ai < sizeof(addrs) / sizeof(addrs[0]); ++ai) {
            TestState st;
            memset(&st, 0, sizeof(st));
            st.r[0] = addrs[ai];
            st.r[1] = UINT64_C(0x1122334455667788);
            // Callback mode tests RO write-fault (write=1) and OOB read-fault (write=0)
            diff_block(&b, &st, sizeof(st), &ram, 0);
            if (addrs[ai] < 192) diff_block(&b, &st, sizeof(st), &ram, 1); // linear atomic fast path
        }
        ir_block_destroy(&b);
    }

    // 2. LOAD_STATE / STORE_STATE with non-power-of-two size (24 bytes)
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xc100);
        ir_load_state(&b, ir_const(&b, IR_I64, 16), (uint32_t)offsetof(TestState, scratch), 24, 0);
        ir_store_state(&b, ir_const(&b, IR_I64, 64), (uint32_t)offsetof(TestState, scratch), 24, IR_NONE, 0);
        ir_term_jump(&b, 0xc104);

        TestState st;
        memset(&st, 0, sizeof(st));
        diff_block(&b, &st, sizeof(st), &ram, 1);
        diff_block(&b, &st, sizeof(st), &ram, 0);
        ir_block_destroy(&b);
    }

    // 3. Fast-path unaligned LOAD/STORE across all 4 widths (I8/I16/I32/I64) + narrow CALL/CALL_IF
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xc200);
        IrValue base = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue cond = ir_get(&b, IR_I32, (uint32_t)offsetof(TestState, r[1]));
        IrValue v8 = ir_load(&b, IR_I8, base, 0);
        IrValue v16 = ir_load(&b, IR_I16, ir_bin(&b, IR_ADD, base, ir_const(&b, IR_I64, 1)), 0);
        IrValue v32 = ir_load(&b, IR_I32, ir_bin(&b, IR_ADD, base, ir_const(&b, IR_I64, 3)), 0);
        IrValue v64 = ir_load(&b, IR_I64, ir_bin(&b, IR_ADD, base, ir_const(&b, IR_I64, 7)), 0);
        ir_store(&b, ir_const(&b, IR_I64, 81), v8, 0);
        ir_begin_insn(&b, 0xc204);
        ir_store(&b, ir_const(&b, IR_I64, 83), v16, 0);
        ir_begin_insn(&b, 0xc208);
        ir_store(&b, ir_const(&b, IR_I64, 85), v32, 0);
        ir_begin_insn(&b, 0xc20c);
        ir_store(&b, ir_const(&b, IR_I64, 91), v64, 0);
        ir_begin_insn(&b, 0xc210);
        // Narrow return types from helper returning full 64-bit value + cond = 0x80000000
        IrValue c8 = ir_call(&b, &test_helper, IR_I8, base, v64, IR_NONE);
        IrValue c16 = ir_call_if(&b, cond, &test_helper, IR_I16, base, v64);
        ir_call(&b, &test_helper, IR_VOID, base, IR_NONE, IR_NONE);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), ir_conv(&b, IR_ZEXT, IR_I64, c8));
        ir_put(&b, (uint32_t)offsetof(TestState, r[3]), ir_conv(&b, IR_ZEXT, IR_I64, c16));
        ir_term_branch(&b, cond, 0xc300, 0xc400);

        TestState st;
        memset(&st, 0, sizeof(st));
        st.r[0] = 13;
        st.r[1] = 0;
        diff_block(&b, &st, sizeof(st), &ram, 1);
        st.r[1] = 0x80000000u; // non-zero high bit in i32 cond
        diff_block(&b, &st, sizeof(st), &ram, 1);
        ir_block_destroy(&b);
    }
}

typedef struct {
    unsigned char pages_mem[3 * 4096];
    uint8_t perms[3];
} PagedRam;

static int paged_ram_read(void *ctx, uint64_t addr, void *out, size_t size) {
    PagedRam *pr = (PagedRam *)ctx;
    if (size > sizeof(pr->pages_mem) || addr > sizeof(pr->pages_mem) - size) return IR_FAULT_MAPERR;
    for (size_t i = 0; i < size; ++i) {
        size_t pg = (size_t)((addr + i) >> 12);
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_MAPPED)) return IR_FAULT_MAPERR;
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_READ)) return IR_FAULT_ACCERR;
    }
    memcpy(out, pr->pages_mem + addr, size);
    return 0;
}

static int paged_ram_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    PagedRam *pr = (PagedRam *)ctx;
    if (size > sizeof(pr->pages_mem) || addr > sizeof(pr->pages_mem) - size) return IR_FAULT_MAPERR;
    for (size_t i = 0; i < size; ++i) {
        size_t pg = (size_t)((addr + i) >> 12);
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_MAPPED)) return IR_FAULT_MAPERR;
        if (!(pr->perms[pg] & GUEST_WINDOW_PAGE_WRITE)) return IR_FAULT_ACCERR;
    }
    memcpy(pr->pages_mem + addr, in, size);
    return 0;
}

static void test_diff_paged_window_and_multiblock_loop(void) {
    // 1. Real GuestWindow (paged != NULL, AND limit != 0 simultaneously to verify prologue clears R_LIMIT)
    {
        PagedRam pr_ref;
        memset(&pr_ref, 0, sizeof(pr_ref));
        for (size_t i = 0; i < sizeof(pr_ref.pages_mem); ++i) pr_ref.pages_mem[i] = (unsigned char)(i * 31u + 9u);
        pr_ref.perms[0] = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE;
        pr_ref.perms[1] = GUEST_WINDOW_PAGE_MAPPED | GUEST_WINDOW_PAGE_READ; // read-only
        pr_ref.perms[2] = 0;                                                 // unmapped

        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xd000);
        IrValue raddr = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue waddr = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
        IrValue v = ir_load(&b, IR_I64, raddr, 0);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), v);
        ir_begin_insn(&b, 0xd004);
        ir_store(&b, waddr, ir_bin(&b, IR_XOR, v, ir_const(&b, IR_I64, UINT64_C(0x55aa55aa55aa55aa))), 0);
        ir_term_jump(&b, 0xd008);

        // Compile once
#if defined(__APPLE__)
        pthread_jit_write_protect_np(0);
#else
        CHECK_EQ(mprotect(jit_page, jit_page_size, PROT_READ | PROT_WRITE), 0);
#endif
        size_t words = 0;
        CHECK_EQ(ir_a64_emit(&b, (uint32_t *)jit_page, jit_page_size / 4, &words), 0);
#if defined(__APPLE__)
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(jit_page, words * 4);
#else
        CHECK_EQ(mprotect(jit_page, jit_page_size, PROT_READ | PROT_EXEC), 0);
        __builtin___clear_cache((char *)jit_page, (char *)jit_page + words * 4);
#endif
        IrA64Fn fn = (IrA64Fn)(uintptr_t)jit_page;

        static const uint64_t cases[][2] = {
            {0x0010, 0x0020}, // RW -> RW (in-page fast paged access)
            {0x1010, 0x0040}, // RO -> RW (read succeeds, write succeeds)
            {0x0010, 0x1020}, // RW -> RO (write must fault IR_FAULT_ACCERR!)
            {0x2000, 0x0020}, // unmapped read (IR_FAULT_MAPERR)
            {0x0ffc, 0x0060}, // cross-page RW->RO 8-byte read (succeeds via callback)
            {0x0010, 0x0ffc}, // cross-page RW->RO 8-byte write (must fault without modifying page 0!)
        };
        for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
            PagedRam r_ref = pr_ref, r_jit = pr_ref;
            uintptr_t slot_ref[1] = {(uintptr_t)r_ref.pages_mem};
            uintptr_t slot_jit[1] = {(uintptr_t)r_jit.pages_mem};
            uintptr_t zero_tbl[1] = {0};
            GuestWindow gw_ref = {.size = sizeof(r_ref.pages_mem), .shift = 14,
                                  .slot = slot_ref, .load = zero_tbl, .store = zero_tbl, .pages = r_ref.perms};
            GuestWindow gw_jit = {.size = sizeof(r_jit.pages_mem), .shift = 14,
                                  .slot = slot_jit, .load = zero_tbl, .store = zero_tbl, .pages = r_jit.perms};
            // Deliberately set non-zero delta & limit alongside paged != NULL!
            IrMemory m_ref = {.ctx = &r_ref, .delta = (uintptr_t)r_ref.pages_mem, .limit = sizeof(r_ref.pages_mem),
                              .read = paged_ram_read, .write = paged_ram_write, .paged = &gw_ref};
            IrMemory m_jit = {.ctx = &r_jit, .delta = (uintptr_t)r_jit.pages_mem, .limit = sizeof(r_jit.pages_mem),
                              .read = paged_ram_read, .write = paged_ram_write, .paged = &gw_jit};

            TestState st_ref, st_jit;
            memset(&st_ref, 0, sizeof(st_ref));
            st_ref.r[0] = cases[ci][0];
            st_ref.r[1] = cases[ci][1];
            st_jit = st_ref;

            IrInterp interp;
            ir_interp_init(&interp);
            IrExit ex_ref, ex_jit;
            memset(&ex_ref, 0xaa, sizeof(ex_ref));
            memset(&ex_jit, 0x55, sizeof(ex_jit));
            CHECK_EQ(ir_interp_run(&interp, &b, &st_ref, &m_ref, &ex_ref), 0);
            ir_interp_destroy(&interp);

            uint64_t values[64] = {0};
            fn(&st_jit, &m_jit, &ex_jit, values);

            CHECK_EQ(ex_jit.kind, ex_ref.kind);
            CHECK_EQ(ex_jit.fault, ex_ref.fault);
            CHECK_EQ(ex_jit.write, ex_ref.write);
            CHECK_EQ(ex_jit.pc, ex_ref.pc);
            CHECK_EQ(ex_jit.info, ex_ref.info);
            CHECK_EQ(memcmp(&st_jit, &st_ref, sizeof(st_ref)), 0);
            CHECK_EQ(memcmp(r_jit.pages_mem, r_ref.pages_mem, sizeof(r_ref.pages_mem)), 0);
        }
        ir_block_destroy(&b);
    }

    // 2. Multi-block real AArch64 loop: compute sum_{i=1..20} (i^2 ^ i) storing each step into RAM
    {
        const uint32_t prog[] = {
            // 0x600000: x0 = n (20), x1 = ram_ptr (0), x2 = acc (0), x3 = i (1)
            0xd2800002u, // mov x2, #0
            0xd2800023u, // mov x3, #1
            // loop @ 0x600008:
            0xeb00007fu, // cmp x3, x0
            0x540000ecu, // b.gt +7 insns (done @ 0x600024)
            0x9b037c64u, // mul x4, x3, x3
            0xca030084u, // eor x4, x4, x3
            0x8b040042u, // add x2, x2, x4
            0xf8008422u, // str x2, [x1], #8
            0x91000463u, // add x3, x3, #1
            0x17fffff9u, // b -7 insns (loop @ 0x600008)
            // done @ 0x600024:
            0xaa0203e0u, // mov x0, x2
            0xd65f03c0u, // ret
        };
        ProgBuf pb = {0x600000, (const unsigned char *)prog, sizeof(prog)};
        AArch64LiftSource src = {&pb, prog_fetch};
        AArch64LiftOptions opt;
        memset(&opt, 0, sizeof(opt));

        TestRam ram_ref, ram_jit;
        memset(&ram_ref, 0, sizeof(ram_ref));
        ram_jit = ram_ref;
        IrMemory m_ref = {.ctx = &ram_ref, .delta = (uintptr_t)ram_ref.data, .limit = sizeof(ram_ref.data),
                          .read = ram_read, .write = ram_write};
        IrMemory m_jit = {.ctx = &ram_jit, .delta = (uintptr_t)ram_jit.data, .limit = sizeof(ram_jit.data),
                          .read = ram_read, .write = ram_write};

        AArch64CpuState st_ref, st_jit;
        memset(&st_ref, 0, sizeof(st_ref));
        st_ref.x[0] = 20;
        st_ref.x[1] = 0;
        st_ref.x[30] = 0xdeadbeef0000ULL; // return sentinel PC
        st_ref.pc = 0x600000;
        st_jit = st_ref;

        IrInterp interp;
        ir_interp_init(&interp);
        int steps = 0;
        while (st_ref.pc != 0xdeadbeef0000ULL && steps < 200) {
            IrBlock b;
            ir_block_init(&b, &aarch64_ir_guest);
            CHECK_EQ(aarch64_lift_block(&b, st_ref.pc, &src, &opt), 0);
            ir_optimize(&b);

            IrExit ex_ref, ex_jit;
            CHECK_EQ(ir_interp_run(&interp, &b, &st_ref, &m_ref, &ex_ref), 0);

#if defined(__APPLE__)
            pthread_jit_write_protect_np(0);
#else
            CHECK_EQ(mprotect(jit_page, jit_page_size, PROT_READ | PROT_WRITE), 0);
#endif
            size_t words = 0;
            CHECK_EQ(ir_a64_emit(&b, (uint32_t *)jit_page, jit_page_size / 4, &words), 0);
#if defined(__APPLE__)
            pthread_jit_write_protect_np(1);
            sys_icache_invalidate(jit_page, words * 4);
#else
            CHECK_EQ(mprotect(jit_page, jit_page_size, PROT_READ | PROT_EXEC), 0);
            __builtin___clear_cache((char *)jit_page, (char *)jit_page + words * 4);
#endif
            uint64_t *values = (uint64_t *)calloc(b.nops ? 2u * b.nops : 2u, sizeof(uint64_t));
            CHECK(values != NULL);
            IrA64Fn fn = (IrA64Fn)(uintptr_t)jit_page;
            fn(&st_jit, &m_jit, &ex_jit, values);
            free(values);

            CHECK_EQ(ex_jit.kind, ex_ref.kind);
            CHECK_EQ(ex_jit.pc, ex_ref.pc);
            CHECK_EQ(memcmp(&st_jit, &st_ref, sizeof(st_ref)), 0);
            CHECK_EQ(memcmp(ram_jit.data, ram_ref.data, sizeof(ram_ref.data)), 0);
            ir_block_destroy(&b);
            ++steps;
        }
        ir_interp_destroy(&interp);
        CHECK_EQ(st_jit.pc, 0xdeadbeef0000ULL);
        uint64_t expected = 0;
        for (uint64_t i = 1; i <= 20; ++i) expected += (i * i) ^ i;
        CHECK_EQ(st_jit.x[0], expected);
    }
}

typedef struct {
    unsigned char raw[16384];
    uint64_t pc;
} BigState;

static const IrGuest big_guest = {
    .name = "big",
    .state_size = sizeof(BigState),
    .pc_offset = (uint32_t)offsetof(BigState, pc),
};

static void test_diff_round4_canaries_bigstate_and_isa_families(void) {
    // 1. Exact-fit and overflow canary fuzzing: cap_words = 0 .. exact_words
    {
        IrBlock b;
        ir_block_init(&b, &test_guest);
        ir_begin_insn(&b, 0xe000);
        IrValue a = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
        IrValue bv = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[1]));
        IrValue c = ir_bin(&b, IR_ADD, a, bv);
        ir_exit_if(&b, ir_cmp(&b, IR_EQ, c, ir_const(&b, IR_I64, 0)), IR_TRAP_DIVIDE, 1);
        ir_put(&b, (uint32_t)offsetof(TestState, r[2]), c);
        ir_term_jump(&b, 0xe004);

        uint32_t full[512];
        size_t exact = 0;
        CHECK_EQ(ir_a64_emit(&b, full, 512, &exact), 0);
        CHECK(exact > 8 && exact < 500);

        for (size_t cap = 0; cap <= exact; ++cap) {
            uint32_t guarded[516];
            for (size_t i = 0; i < 516; ++i) guarded[i] = 0xa5a5a5a5u;
            size_t got = 0;
            int rc = ir_a64_emit(&b, guarded + 2, cap, &got);
            // Leading and trailing canaries must never be touched!
            CHECK_EQ(guarded[0], 0xa5a5a5a5u);
            CHECK_EQ(guarded[1], 0xa5a5a5a5u);
            CHECK_EQ(guarded[2 + cap], 0xa5a5a5a5u);
            CHECK_EQ(guarded[3 + cap], 0xa5a5a5a5u);
            if (cap < exact) {
                CHECK_EQ(rc, -1);
            } else {
                CHECK_EQ(rc, 0);
                CHECK_EQ(got, exact);
            }
        }
        ir_block_destroy(&b);
    }

    // 2. Large state offsets (> 4095 for I8, > 8190 for I16, > 16380 for I32)
    {
        IrBlock b;
        ir_block_init(&b, &big_guest);
        ir_begin_insn(&b, 0xe100);
        IrValue v8 = ir_get(&b, IR_I8, 5001);
        IrValue v16 = ir_get(&b, IR_I16, 9002);
        IrValue v32 = ir_get(&b, IR_I32, 16372);
        IrValue v64 = ir_get(&b, IR_I64, 16360);
        IrValue vv = ir_get(&b, IR_V128, 12000);
        ir_put(&b, 5003, ir_bin(&b, IR_XOR, v8, ir_const(&b, IR_I8, 0x5a)));
        ir_put(&b, 9006, ir_bin(&b, IR_ADD, v16, ir_const(&b, IR_I16, 0x1234)));
        ir_put(&b, 16376, ir_bin(&b, IR_SUB, v32, ir_const(&b, IR_I32, 77)));
        ir_put(&b, 16352, ir_bin(&b, IR_ADD, v64, ir_const(&b, IR_I64, 999)));
        ir_put(&b, 12016, ir_un(&b, IR_NOT, vv));
        ir_term_jump(&b, 0xe104);

        BigState *st = (BigState *)calloc(1, sizeof(BigState));
        CHECK(st != NULL);
        for (size_t i = 0; i < sizeof(st->raw); ++i) st->raw[i] = (unsigned char)(i * 23u + 1u);
        TestRam ram;
        memset(&ram, 0, sizeof(ram));
        diff_block(&b, st, sizeof(*st), &ram, 1);
        free(st);
        ir_block_destroy(&b);
    }

    // 3. Broad real AArch64 ISA families lifted & diffed against ir_interp_run:
    //    adds/adcs/subs/sbcs/ccmp/csinc/csinv/csneg/extr/ubfm/sbfm/smaddl/umaddl/
    //    ldp/stp/ldrsb/ldrsh/ldrsw/fadd/fdiv/fsqrt/fcmp/scvtf/fcvtzs + NEON add/mul/eor.
    {
        const uint32_t prog[] = {
            0xab010002u, // adds x2, x0, x1
            0xba030044u, // adcs x4, x2, x3
            0xeb040025u, // subs x5, x1, x4
            0xfa050086u, // sbcs x6, x4, x5
            0xfa4600a0u, // ccmp x5, x6, #0, eq
            0x9a8614a7u, // csinc x7, x5, x6, ne
            0xda87b0c8u, // csinv x8, x6, x7, lt
            0xda88c4e9u, // csneg x9, x7, x8, gt
            0x93c8290au, // extr x10, x8, x8, #10
            0xd3453d2bu, // ubfm x11, x9, #5, #15
            0x93433d4cu, // sbfm x12, x10, #3, #15
            0x9b2c2d6du, // smaddl x13, w11, w12, x11
            0x9ba9318eu, // umaddl x14, w12, w9, x12
            0xa9003bfdu, // stp x29, x14, [x31, #0]  (sp = x31 = 64)
            0xa94043ffu, // ldp x31? no, use x15/x16 below:
            0xa94043efu, // ldp x15, x16, [x31, #0]
            0x398003f1u, // ldrsb x17, [sp, #0]
            0x798003f2u, // ldrsh x18, [sp, #0]
            0xb98003f3u, // ldrsw x19, [sp, #0]
            0x9e620000u, // scvtf d0, x0
            0x9e620021u, // scvtf d1, x1
            0x1e612802u, // fadd d2, d0, d1
            0x1e611843u, // fdiv d3, d2, d1
            0x1e61c064u, // fsqrt d4, d3
            0x1e612080u, // fcmp d4, d1
            0x9e780094u, // fcvtzs x20, d4
            0x4e218402u, // add v2.16b, v0.16b, v1.16b
            0x4e211c43u, // eor v3.16b, v2.16b, v1.16b
            0x4ea19c64u, // mul v4.4s, v3.4s, v1.4s
            0xd65f03c0u, // ret
        };
        // Drop the accidental placeholder at index 14 by copying cleanly without it:
        uint32_t clean[32];
        size_t nclean = 0;
        for (size_t i = 0; i < sizeof(prog) / sizeof(prog[0]); ++i) {
            if (i == 14) continue;
            clean[nclean++] = prog[i];
        }

        ProgBuf pb = {0x700000, (const unsigned char *)clean, nclean * 4};
        AArch64LiftSource src = {&pb, prog_fetch};
        AArch64LiftOptions opt;
        memset(&opt, 0, sizeof(opt));
        IrBlock b;
        ir_block_init(&b, &aarch64_ir_guest);
        CHECK_EQ(aarch64_lift_block(&b, 0x700000, &src, &opt), 0);
        ir_optimize(&b);

        TestRam ram;
        uint64_t seed = UINT64_C(0xfeedface12345678);
        for (size_t i = 0; i < sizeof(ram.data); ++i) ram.data[i] = (unsigned char)xorshift64(&seed);

        for (int iter = 0; iter < 150; ++iter) {
            AArch64CpuState st;
            memset(&st, 0, sizeof(st));
            for (int r = 0; r < 31; ++r) st.x[r] = xorshift64(&seed);
            for (int v = 0; v < 4; ++v) {
                for (int k = 0; k < 16; ++k) st.vreg[v][k] = (unsigned char)xorshift64(&seed);
            }
            st.sp = 64;
            st.pc = 0x700000;
            diff_block(&b, &st, sizeof(st), &ram, iter & 1);
        }
        ir_block_destroy(&b);
    }
}

static void test_diff_vreg_ra_pressure_and_new_vops(void) {
    TestRam ram;
    memset(&ram, 0, sizeof(ram));
    // Craft rich boundary lanes across ram.data[0..256):
    // [0..16): 32-bit shift counts {0, 31, 32, 0xffffffff} & 64-bit shift counts {63, 64}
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
    ir_block_init(&b, &test_guest);
    ir_begin_insn(&b, 0xf200);
    IrValue vsh32 = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 0), 0);
    IrValue vsh64 = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 16), 0);
    IrValue vp16  = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 32), 0);
    IrValue vp32  = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 48), 0);
    IrValue vx    = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 64), 0);
    IrValue vy    = ir_load(&b, IR_V128, ir_const(&b, IR_I64, 80), 0);

    // 22 simultaneously live IR_V128 values (> 16 v16..v31 registers, forcing spill + reload)
    // plus all 7 new vector opcodes (VSHLV/VSHRV/VSARV/VPACKSS/VPACKUS/VPMADDWD/VPSADBW):
    IrValue live[22];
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
    for (int k = 12; k < 22; ++k) {
        live[k] = ir_vec(&b, (k & 1) ? IR_VADD : IR_VSUB, (unsigned)(k & 3), live[k - 12], vy);
    }

    // Fold first 18 before an IR_CALL, keeping live[18..21] live across the C call (testing vcall_pfx):
    IrValue pre = live[0];
    for (int k = 1; k < 18; ++k) pre = ir_bin(&b, IR_XOR, pre, live[k]);
    ir_call(&b, &test_helper, IR_I64, ir_conv(&b, IR_TRUNC, IR_I64, pre), ir_const(&b, IR_I64, 7), IR_NONE);
    ir_begin_insn(&b, 0xf204);
    IrValue post = pre; // pre itself also crosses IR_CALL!
    for (int k = 18; k < 22; ++k) post = ir_bin(&b, IR_XOR, post, live[k]);
    // New call-free V128 values after the call must safely re-enter v16..v31:
    post = ir_bin(&b, IR_XOR, post, ir_vec(&b, IR_VPMADDWD, 1, post, live[19]));
    post = ir_bin(&b, IR_XOR, post, ir_vec(&b, IR_VPSADBW, 0, post, live[20]));
    ir_store(&b, ir_const(&b, IR_I64, 128), post, 0);
    ir_put(&b, (uint32_t)offsetof(TestState, r[0]), ir_conv(&b, IR_TRUNC, IR_I64, post));
    ir_term_jump(&b, 0xf208);

    TestState st;
    memset(&st, 0, sizeof(st));
    diff_block(&b, &st, sizeof(st), &ram, 1); // fast linear path
    diff_block(&b, &st, sizeof(st), &ram, 0); // slow callback path (V128 load/store misses!)
    ir_block_destroy(&b);
}
#endif

static void test_emit_compile_only(void) {
    IrBlock b;
    ir_block_init(&b, &test_guest);
    ir_begin_insn(&b, 0x1000);
    IrValue a = ir_get(&b, IR_I64, (uint32_t)offsetof(TestState, r[0]));
    IrValue c = ir_const(&b, IR_I64, 42);
    ir_put(&b, (uint32_t)offsetof(TestState, r[1]), ir_bin(&b, IR_ADD, a, c));
    ir_term_jump(&b, 0x1004);

    uint32_t code[256];
    size_t words = 0;
    CHECK_EQ(ir_a64_emit(&b, code, 256, &words), 0);
    CHECK(words > 0 && words <= 256);

    // Tiny buffer must fail cleanly with -1
    uint32_t tiny[4];
    CHECK_EQ(ir_a64_emit(&b, tiny, 4, &words), -1);
    ir_block_destroy(&b);
}

int main(void) {
    test_emit_compile_only();
#if defined(__aarch64__) || defined(__arm64__)
    jit_init();
    test_diff_scalar_ops();
    test_diff_overflow_ops();
    test_diff_mem_calls_exits_and_fp();
    test_diff_real_lifted_aarch64();
    test_diff_edge_cases();
    test_diff_random_ir_blocks();
    test_diff_redteam_cold_state_v128_fp();
    test_diff_atomics_narrow_calls_and_unaligned_mem();
    test_diff_paged_window_and_multiblock_loop();
    test_diff_round4_canaries_bigstate_and_isa_families();
    test_diff_vreg_ra_pressure_and_new_vops();
    jit_fini();
#endif
    return check_result();
}

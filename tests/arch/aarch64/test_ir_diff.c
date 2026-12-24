// Hardware-vs-IR differential fuzzer for the AArch64 SSA IR front end and interpreter
// (runtime/arch/aarch64/lift.h, runtime/arch/ir/ir_interp.h).
//
// Generates thousands of randomized and boundary-value AArch64 instructions across all userland
// ISA families (integer ALU imm/shifted/extended/carry, logical imm/shifted, bitfield/extr,
// conditional select/compare, mul/div/var-shift/bitops, branches, loads/stores/pairs/atomics,
// scalar FP, and AdvSIMD/NEON), executes each once natively on real ARM64 hardware and once
// through aarch64_lift_block + ir_check + ir_interp_run, and asserts bit-exact agreement on
// GPRs (x0..x7), NZCV flags, SIMD/FP registers (v0..v3), next PC (for branches), and memory.
//
// Environment controls:
//   IR_DIFF_SEED=N    PRNG seed (default 0x564d4941a64ULL)
//   IR_DIFF_COUNT=N   random cases per generator family (default 200)
//   IR_DIFF_VERBOSE=1 print every tested instruction

#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/ir/ir_interp.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "shadow_entry_stubs.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#define A64_DIFF_NATIVE 1
#elif defined(__linux__) && defined(__aarch64__)
#define A64_DIFF_NATIVE 1
#else
#define A64_DIFF_NATIVE 0
#endif

#if !A64_DIFF_NATIVE
int main(void) {
    printf("test_ir_diff (aarch64): skipped (requires native AArch64 host)\n");
    return 0;
}
#else

enum {
    MEM_SIZE = 256,
    MEM_BASE_OFF = 64, // x7 points to mem + 64 so offsets in [-64, +191] stay in bounds
};

// State shared with the native AArch64 trampoline.
// Layout:
//   0x000: x[0..7]   (64 bytes)
//   0x040: nzcv      (8 bytes, bits [31:28])
//   0x048: branch_taken (8 bytes, 0 = fallthrough, 1 = taken)
//   0x050: v[0..3]   (64 bytes, 16-byte aligned)
typedef struct {
    uint64_t x[8];
    uint64_t nzcv;
    uint64_t branch_taken;
    _Alignas(16) uint8_t v[4][16];
} NativeState;

_Static_assert(offsetof(NativeState, x) == 0x00, "x offset");
_Static_assert(offsetof(NativeState, nzcv) == 0x40, "nzcv offset");
_Static_assert(offsetof(NativeState, branch_taken) == 0x48, "branch_taken offset");
_Static_assert(offsetof(NativeState, v) == 0x50, "v offset");

typedef void (*JitFn)(NativeState *st);

static uint32_t *jit_page;

static void jit_write_begin(void) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(0);
#endif
}

static void jit_write_end(void *p, size_t n) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(p, n);
#else
    __builtin___clear_cache((char *)p, (char *)p + n);
#endif
}

// Emits a native trampoline executing `insn` (or a branch to +8/+16).
// Uses x9 as state pointer (caller-saved), x10 as scratch.
// If is_branch != 0, `insn` is expected to branch +12 bytes (3 insns) on taken:
//   insn               ; if taken -> label_taken
//   mov x10, #0
//   b label_done
// label_taken:
//   mov x10, #1
// label_done:
//   str x10, [x9, #0x48]
static void emit_trampoline(uint32_t insn, int is_branch) {
    jit_write_begin();
    uint32_t *p = jit_page;
    *p++ = 0xaa0003e9u; // mov x9, x0
    *p++ = 0xf940212au; // ldr x10, [x9, #0x40] (nzcv)
    *p++ = 0xd51b420au; // msr nzcv, x10
    *p++ = 0x3dc01520u; // ldr q0, [x9, #0x50]
    *p++ = 0x3dc01921u; // ldr q1, [x9, #0x60]
    *p++ = 0x3dc01d22u; // ldr q2, [x9, #0x70]
    *p++ = 0x3dc02123u; // ldr q3, [x9, #0x80]
    *p++ = 0xa9400520u; // ldp x0, x1, [x9, #0x00]
    *p++ = 0xa9410d22u; // ldp x2, x3, [x9, #0x10]
    *p++ = 0xa9421524u; // ldp x4, x5, [x9, #0x20]
    *p++ = 0xa9431d26u; // ldp x6, x7, [x9, #0x30]

    *p++ = insn;
    if (is_branch) {
        *p++ = 0xd280000au; // mov x10, #0
        *p++ = 0x14000002u; // b +8 (label_done)
        *p++ = 0xd280002au; // mov x10, #1
        *p++ = 0xf900252au; // str x10, [x9, #0x48]
    }

    *p++ = 0xa9000520u; // stp x0, x1, [x9, #0x00]
    *p++ = 0xa9010d22u; // stp x2, x3, [x9, #0x10]
    *p++ = 0xa9021524u; // stp x4, x5, [x9, #0x20]
    *p++ = 0xa9031d26u; // stp x6, x7, [x9, #0x30]
    *p++ = 0xd53b420au; // mrs x10, nzcv
    *p++ = 0xf900212au; // str x10, [x9, #0x40]
    *p++ = 0x3d801520u; // str q0, [x9, #0x50]
    *p++ = 0x3d801921u; // str q1, [x9, #0x60]
    *p++ = 0x3d801d22u; // str q2, [x9, #0x70]
    *p++ = 0x3d802123u; // str q3, [x9, #0x80]
    *p++ = 0xd65f03c0u; // ret
    jit_write_end(jit_page, (size_t)((char *)p - (char *)jit_page));
}

// ---- IR Interpreter Harness -----------------------------------------------------------------------

static uint32_t ir_code_words[4];
static uint64_t ir_code_base = 0x100000;

static size_t fetch_ir_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    (void)ctx;
    if (pc < ir_code_base || pc >= ir_code_base + sizeof ir_code_words) return 0;
    size_t off = (size_t)(pc - ir_code_base);
    size_t avail = sizeof ir_code_words - off;
    if (avail > max) avail = max;
    memcpy(out, (const unsigned char *)ir_code_words + off, avail);
    return avail;
}

typedef struct {
    uint64_t base;
    uint8_t *buf;
    size_t len;
} FlatMem;

static int flat_read(void *ctx, uint64_t addr, void *out, size_t size) {
    FlatMem *m = ctx;
    if (addr < m->base || addr - m->base + size > m->len) return IR_FAULT_MAPERR;
    memcpy(out, m->buf + (addr - m->base), size);
    return 0;
}

static int flat_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    FlatMem *m = ctx;
    if (addr < m->base || addr - m->base + size > m->len) return IR_FAULT_MAPERR;
    memcpy(m->buf + (addr - m->base), in, size);
    return 0;
}

// ---- PRNG & Interesting Values --------------------------------------------------------------------

static uint64_t rng_state = 0x564d4941a64ULL;
static int verbose_mode = 0;

static uint64_t rng_u64(void) {
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * UINT64_C(0x2545f4914f6cdd1d);
}

static uint32_t rng_u32(void) { return (uint32_t)(rng_u64() >> 32); }

static uint64_t rng_interesting_u64(void) {
    static const uint64_t edge[] = {
        0,
        1,
        2,
        7,
        31,
        32,
        63,
        64,
        0x7fffffffULL,
        0x80000000ULL,
        0xffffffffULL,
        0x100000000ULL,
        0x7fffffffffffffffULL,
        0x8000000000000000ULL,
        0xfffffffffffffffeULL,
        0xffffffffffffffffULL,
        0x0123456789abcdefULL,
        0xfedcba9876543210ULL,
        0x5555555555555555ULL,
        0xaaaaaaaaaaaaaaaaULL,
    };
    unsigned r = rng_u32() % 100u;
    if (r < 45u) return edge[rng_u32() % (sizeof edge / sizeof edge[0])];
    if (r < 65u) return (uint64_t)(int64_t)(int32_t)rng_u32();
    return rng_u64();
}

static float rng_interesting_f32(void) {
    static const float vals[] = {
        0.0f, -0.0f, 1.0f, -1.0f, 2.5f, -3.75f, 0.5f, -0.25f, 123.456f, -9876.5f,
        1e20f, -1e20f, 1e-20f, 65536.0f, -2147483648.0f, 2147483520.0f,
    };
    unsigned r = rng_u32() % 100u;
    if (r < 70u) return vals[rng_u32() % (sizeof vals / sizeof vals[0])];
    return (float)((int32_t)(rng_u32() % 20001u) - 10000) / 17.0f;
}

static double rng_interesting_f64(void) {
    static const double vals[] = {
        0.0, -0.0, 1.0, -1.0, 2.5, -3.75, 0.5, -0.25, 123456.789, -9876543.25,
        1e100, -1e100, 1e-100, 4294967296.0, -2147483648.0, 9007199254740991.0,
    };
    unsigned r = rng_u32() % 100u;
    if (r < 70u) return vals[rng_u32() % (sizeof vals / sizeof vals[0])];
    return (double)((int64_t)(rng_u32() % 200001u) - 100000) / 37.0;
}

// ---- Core Differential Runner ---------------------------------------------------------------------

static uint64_t total_passed = 0;
static uint64_t total_failed = 0;
static uint64_t total_skipped = 0;

static void fill_random_state(NativeState *st, uint8_t mem[MEM_SIZE], int fp_mode) {
    memset(st, 0, sizeof *st);
    for (int i = 0; i < 7; ++i) st->x[i] = rng_interesting_u64();
    st->x[7] = (uint64_t)(uintptr_t)(mem + MEM_BASE_OFF);
    st->nzcv = ((uint64_t)(rng_u32() & 0xfu)) << 28;
    st->branch_taken = 0;

    if (fp_mode == 1) { // single-precision FP in v0..v3
        for (int i = 0; i < 4; ++i) {
            float f[4] = {rng_interesting_f32(), rng_interesting_f32(), rng_interesting_f32(), rng_interesting_f32()};
            memcpy(st->v[i], f, 16);
        }
    } else if (fp_mode == 2) { // double-precision FP in v0..v3
        for (int i = 0; i < 4; ++i) {
            double d[2] = {rng_interesting_f64(), rng_interesting_f64()};
            memcpy(st->v[i], d, 16);
        }
    } else {
        for (int i = 0; i < 4; ++i) {
            uint64_t lo = rng_interesting_u64();
            uint64_t hi = rng_interesting_u64();
            memcpy(st->v[i], &lo, 8);
            memcpy(st->v[i] + 8, &hi, 8);
        }
    }
    for (size_t i = 0; i < MEM_SIZE; i += 8) {
        uint64_t v = rng_u64();
        memcpy(mem + i, &v, 8);
    }
}

static int run_diff_one(const char *cat, uint32_t insn, int fp_mode, int is_branch, int check_mem) {
    static _Alignas(16) uint8_t mem_hw[MEM_SIZE];
    static _Alignas(16) uint8_t mem_ir[MEM_SIZE];
    NativeState hw;
    fill_random_state(&hw, mem_hw, fp_mode);
    memcpy(mem_ir, mem_hw, MEM_SIZE);

    // 1. Lift and run in IR interpreter
    ir_code_words[0] = insn;
    ir_code_words[1] = 0xd65f03c0u; // ret (sentinel)
    ir_code_words[2] = 0xd65f03c0u;
    ir_code_words[3] = 0xd65f03c0u;

    IrBlock b;
    ir_block_init(&b, &aarch64_ir_guest);
    AArch64LiftSource src = {NULL, fetch_ir_code};
    AArch64LiftOptions opt = {.superblock = 0};
    int lrc = aarch64_lift_block(&b, ir_code_base, &src, &opt);
    if (lrc < 0) {
        fprintf(stderr, "FAIL [%s] insn=%#010x: lift returned %d\n", cat, insn, lrc);
        ir_block_destroy(&b);
        total_failed++;
        return 0;
    }

    char err[256];
    if (ir_check(&b, err, sizeof err) != 0) {
        fprintf(stderr, "FAIL [%s] insn=%#010x: ir_check failed: %s\n", cat, insn, err);
        ir_block_destroy(&b);
        total_failed++;
        return 0;
    }
    ir_optimize(&b);

    AArch64CpuState st;
    AArch64CpuEnv env = {0};
    aarch64_cpu_state_init(&st, &env);
    st.pc = ir_code_base;
    for (int i = 0; i < 8; ++i) st.x[i] = hw.x[i];
    st.x[7] = (uint64_t)(uintptr_t)(mem_ir + MEM_BASE_OFF);
    st.n = (uint32_t)((hw.nzcv >> 31) & 1u);
    st.z = (uint32_t)((hw.nzcv >> 30) & 1u);
    st.c = (uint32_t)((hw.nzcv >> 29) & 1u);
    st.v = (uint32_t)((hw.nzcv >> 28) & 1u);
    for (int i = 0; i < 4; ++i) memcpy(st.vreg[i], hw.v[i], 16);

    FlatMem fm = {(uint64_t)(uintptr_t)mem_ir, mem_ir, MEM_SIZE};
    IrMemory ir_mem = {&fm, 0, 0, flat_read, flat_write, NULL};
    IrInterp interp;
    ir_interp_init(&interp);
    IrExit ex;
    int irc = ir_interp_run(&interp, &b, &st, &ir_mem, &ex);
    ir_interp_destroy(&interp);
    ir_block_destroy(&b);

    if (irc < 0 || ex.kind == IR_EXIT_TRAP) {
        fprintf(stderr, "FAIL [%s] insn=%#010x: IR trapped (irc=%d kind=%d trap=%d info=%#llx)\n",
                cat, insn, irc, (int)ex.kind, (int)ex.trap, (unsigned long long)ex.info);
        total_failed++;
        return 0;
    }

    // 2. Execute natively on Apple Silicon / AArch64 hardware
    NativeState hw_in = hw;
    emit_trampoline(insn, is_branch);
    ((JitFn)jit_page)(&hw);

    // 3. Compare results
    int ok = 1;
    // Normalize x7 delta (hw.x[7] is relative to mem_hw, st.x[7] is relative to mem_ir)
    uint64_t hw_x7_rel = hw.x[7] - (uint64_t)(uintptr_t)mem_hw;
    uint64_t ir_x7_rel = st.x[7] - (uint64_t)(uintptr_t)mem_ir;

    for (int i = 0; i < 7; ++i) {
        if (st.x[i] != hw.x[i]) {
            if (ok) fprintf(stderr, "FAIL [%s] insn=%#010x:\n", cat, insn);
            fprintf(stderr, "  x%d: hw=%#018" PRIx64 " ir=%#018" PRIx64 " (in=%#018" PRIx64 ")\n",
                    i, hw.x[i], st.x[i], hw_in.x[i]);
            ok = 0;
        }
    }
    if (ir_x7_rel != hw_x7_rel) {
        if (ok) fprintf(stderr, "FAIL [%s] insn=%#010x:\n", cat, insn);
        fprintf(stderr, "  x7(rel): hw=%#018" PRIx64 " ir=%#018" PRIx64 "\n", hw_x7_rel, ir_x7_rel);
        ok = 0;
    }

    uint64_t ir_nzcv = ((uint64_t)(st.n & 1u) << 31) | ((uint64_t)(st.z & 1u) << 30) |
                       ((uint64_t)(st.c & 1u) << 29) | ((uint64_t)(st.v & 1u) << 28);
    if ((ir_nzcv & 0xf0000000ULL) != (hw.nzcv & 0xf0000000ULL)) {
        if (ok) fprintf(stderr, "FAIL [%s] insn=%#010x:\n", cat, insn);
        fprintf(stderr, "  NZCV: hw=%#x ir=%#x (in=%#x)\n",
                (unsigned)(hw.nzcv >> 28), (unsigned)(ir_nzcv >> 28), (unsigned)(hw_in.nzcv >> 28));
        ok = 0;
    }

    for (int i = 0; i < 4; ++i) {
        if (memcmp(st.vreg[i], hw.v[i], 16) != 0) {
            if (ok) fprintf(stderr, "FAIL [%s] insn=%#010x:\n", cat, insn);
            uint64_t hlo, hhi, ilo, ihi;
            memcpy(&hlo, hw.v[i], 8);
            memcpy(&hhi, hw.v[i] + 8, 8);
            memcpy(&ilo, st.vreg[i], 8);
            memcpy(&ihi, st.vreg[i] + 8, 8);
            fprintf(stderr, "  v%d: hw=%016" PRIx64 "_%016" PRIx64 " ir=%016" PRIx64 "_%016" PRIx64 "\n",
                    i, hhi, hlo, ihi, ilo);
            ok = 0;
        }
    }

    if (is_branch) {
        uint64_t ir_taken = (ex.pc == ir_code_base + 12) ? 1 : 0;
        if (ir_taken != hw.branch_taken) {
            if (ok) fprintf(stderr, "FAIL [%s] insn=%#010x:\n", cat, insn);
            fprintf(stderr, "  branch_taken: hw=%" PRIu64 " ir=%" PRIu64 " (pc=%#llx)\n",
                    hw.branch_taken, ir_taken, (unsigned long long)ex.pc);
            ok = 0;
        }
    }

    if (check_mem && memcmp(mem_hw, mem_ir, MEM_SIZE) != 0) {
        if (ok) fprintf(stderr, "FAIL [%s] insn=%#010x:\n", cat, insn);
        for (size_t i = 0; i < MEM_SIZE; ++i) {
            if (mem_hw[i] != mem_ir[i]) {
                fprintf(stderr, "  mem[%zu]: hw=%#04x ir=%#04x\n", i, mem_hw[i], mem_ir[i]);
                break;
            }
        }
        ok = 0;
    }

    if (ok) {
        total_passed++;
        if (verbose_mode) printf("PASS [%s] %#010x\n", cat, insn);
    } else {
        total_failed++;
    }
    return ok;
}

// ---- Instruction Generators (All AArch64 Userland Families) ---------------------------------------

static unsigned rng_gpr(void) { return rng_u32() % 7u; } // x0..x6 (keep x7 as mem base)
static unsigned rng_vreg(void) { return rng_u32() % 4u; }

// 1. Add/Sub Immediate (ADD, ADDS, SUB, SUBS)
static void gen_add_sub_imm(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned op = rng_u32() & 1u;
        unsigned S = rng_u32() & 1u;
        unsigned sh = rng_u32() & 1u;
        unsigned imm12 = (rng_u32() % 4 == 0) ? (rng_u32() & 1u ? 0u : 0xfffu) : (rng_u32() & 0xfffu);
        unsigned rn = rng_gpr();
        unsigned rd = (S && (rng_u32() % 5 == 0)) ? 31u : rng_gpr(); // test CMP/CMN (rd=31)
        uint32_t insn = (sf << 31) | (op << 30) | (S << 29) | (0x22u << 23) |
                        (sh << 22) | (imm12 << 10) | (rn << 5) | rd;
        run_diff_one("add_sub_imm", insn, 0, 0, 0);
    }
}

// 2. Logical Immediate (AND, ORR, EOR, ANDS)
static void gen_logical_imm(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned opc = rng_u32() & 3u;
        unsigned n = sf ? (rng_u32() & 1u) : 0u;
        unsigned len = n ? 6u : (1u + (rng_u32() % 5u));
        unsigned levels = (1u << len) - 1u;
        unsigned s = rng_u32() % levels; // 0 .. levels-1 (s != levels for immediate)
        unsigned r = rng_u32() & levels;
        unsigned imms = ((~((1u << (len + 1u)) - 1u)) & 0x3fu) | s;
        unsigned immr = r;
        unsigned rn = rng_gpr();
        unsigned rd = (opc == 3 && (rng_u32() % 4 == 0)) ? 31u : rng_gpr();
        uint32_t insn = (sf << 31) | (opc << 29) | (0x24u << 23) | (n << 22) |
                        (immr << 16) | (imms << 10) | (rn << 5) | rd;
        run_diff_one("logical_imm", insn, 0, 0, 0);
    }
}

// 3. Move Wide Immediate (MOVN, MOVZ, MOVK)
static void gen_move_wide(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        static const unsigned opcs[3] = {0, 2, 3};
        unsigned opc = opcs[rng_u32() % 3u];
        unsigned hw = rng_u32() & (sf ? 3u : 1u);
        unsigned imm16 = rng_u32() & 0xffffu;
        unsigned rd = rng_gpr();
        uint32_t insn = (sf << 31) | (opc << 29) | (0x25u << 23) | (hw << 21) | (imm16 << 5) | rd;
        run_diff_one("move_wide", insn, 0, 0, 0);
    }
}

// 4. Bitfield & Extract (SBFM, BFM, UBFM, EXTR)
static void gen_bitfield_extr(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned mask = sf ? 63u : 31u;
        unsigned rn = rng_gpr();
        unsigned rd = rng_gpr();
        if (rng_u32() % 4 != 0) {
            unsigned opc = rng_u32() % 3u; // 0=SBFM, 1=BFM, 2=UBFM
            unsigned immr = rng_u32() & mask;
            unsigned imms = rng_u32() & mask;
            uint32_t insn = (sf << 31) | (opc << 29) | (0x26u << 23) | (sf << 22) |
                            (immr << 16) | (imms << 10) | (rn << 5) | rd;
            run_diff_one("bitfield", insn, 0, 0, 0);
        } else {
            unsigned rm = (rng_u32() & 1u) ? rn : rng_gpr();
            unsigned imms = rng_u32() & mask;
            uint32_t insn = (sf << 31) | (0x27u << 23) | (sf << 22) | (rm << 16) |
                            (imms << 10) | (rn << 5) | rd;
            run_diff_one("extr", insn, 0, 0, 0);
        }
    }
}

// 5. Add/Sub Shifted & Extended Register + Carry (ADC/ADCS/SBC/SBCS)
static void gen_add_sub_reg(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned op = rng_u32() & 1u;
        unsigned S = rng_u32() & 1u;
        unsigned rn = rng_gpr();
        unsigned rm = rng_gpr();
        unsigned rd = (S && (rng_u32() % 5 == 0)) ? 31u : rng_gpr();
        unsigned kind = rng_u32() % 3u;
        if (kind == 0) { // shifted register
            unsigned shift = rng_u32() % 3u; // LSL, LSR, ASR (3 is reserved)
            unsigned imm6 = rng_u32() & (sf ? 63u : 31u);
            uint32_t insn = (sf << 31) | (op << 30) | (S << 29) | (0x0bu << 24) |
                            (shift << 22) | (rm << 16) | (imm6 << 10) | (rn << 5) | rd;
            run_diff_one("add_sub_shifted", insn, 0, 0, 0);
        } else if (kind == 1) { // extended register
            unsigned option = rng_u32() & 7u;
            unsigned imm3 = rng_u32() % 5u; // 0..4 valid
            uint32_t insn = (sf << 31) | (op << 30) | (S << 29) | (0x0bu << 24) | (1u << 21) |
                            (rm << 16) | (option << 13) | (imm3 << 10) | (rn << 5) | rd;
            run_diff_one("add_sub_extended", insn, 0, 0, 0);
        } else { // ADC/ADCS/SBC/SBCS
            uint32_t insn = (sf << 31) | (op << 30) | (S << 29) | (0x1a000000u) |
                            (rm << 16) | (rn << 5) | rd;
            run_diff_one("add_sub_carry", insn, 0, 0, 0);
        }
    }
}

// 6. Logical Shifted Register (AND/BIC/ORR/ORN/EOR/EON/ANDS/BICS)
static void gen_logical_shifted(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned opc = rng_u32() & 3u;
        unsigned shift = rng_u32() & 3u;
        unsigned N = rng_u32() & 1u;
        unsigned imm6 = rng_u32() & (sf ? 63u : 31u);
        unsigned rn = rng_gpr();
        unsigned rm = rng_gpr();
        unsigned rd = (opc == 3 && (rng_u32() % 5 == 0)) ? 31u : rng_gpr();
        uint32_t insn = (sf << 31) | (opc << 29) | (0x0au << 24) | (shift << 22) | (N << 21) |
                        (rm << 16) | (imm6 << 10) | (rn << 5) | rd;
        run_diff_one("logical_shifted", insn, 0, 0, 0);
    }
}

// 7. Conditional Select & Conditional Compare (CSEL/CSINC/CSINV/CSNEG, CCMP/CCMN)
static void gen_cond_ops(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned op = rng_u32() & 1u;
        unsigned cond = rng_u32() & 0xfu;
        unsigned rn = rng_gpr();
        if (rng_u32() & 1u) { // CSEL/CSINC/CSINV/CSNEG
            unsigned op2 = rng_u32() & 1u;
            unsigned rm = rng_gpr();
            unsigned rd = rng_gpr();
            uint32_t insn = (sf << 31) | (op << 30) | 0x1a800000u | (rm << 16) |
                            (cond << 12) | (op2 << 10) | (rn << 5) | rd;
            run_diff_one("cond_select", insn, 0, 0, 0);
        } else { // CCMP/CCMN (reg or imm)
            unsigned is_imm = rng_u32() & 1u;
            unsigned rm_or_imm5 = is_imm ? (rng_u32() & 0x1fu) : rng_gpr();
            unsigned nzcv = rng_u32() & 0xfu;
            uint32_t insn = (sf << 31) | (op << 30) | 0x3a400000u | (rm_or_imm5 << 16) |
                            (cond << 12) | (is_imm << 11) | (rn << 5) | nzcv;
            run_diff_one("cond_compare", insn, 0, 0, 0);
        }
    }
}

// 8. Data Processing (1/2/3-source): UDIV/SDIV/LSLV/LSRV/ASRV/RORV, RBIT/REV*/CLZ/CLS, MADD/MSUB/SMADDL/UMADDL/SMULH/UMULH
static void gen_dp_123src(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned sf = rng_u32() & 1u;
        unsigned rn = rng_gpr();
        unsigned rm = rng_gpr();
        unsigned ra = (rng_u32() % 4 == 0) ? 31u : rng_gpr();
        unsigned rd = rng_gpr();
        unsigned kind = rng_u32() % 3u;
        if (kind == 0) { // 2-source: UDIV(2), SDIV(3), LSLV(8), LSRV(9), ASRV(10), RORV(11)
            static const unsigned op2s[] = {2, 3, 8, 9, 10, 11};
            unsigned op2 = op2s[rng_u32() % 6u];
            uint32_t insn = (sf << 31) | 0x1ac00000u | (rm << 16) | (op2 << 10) | (rn << 5) | rd;
            run_diff_one("dp_2src", insn, 0, 0, 0);
        } else if (kind == 1) { // 1-source: RBIT(0), REV16(1), REV32(2), REV64(3, sf=1), CLZ(4), CLS(5)
            unsigned op2 = rng_u32() % 6u;
            if (!sf && op2 == 3) op2 = 2; // REV32 on 32-bit is REV
            uint32_t insn = (sf << 31) | 0x5ac00000u | (op2 << 10) | (rn << 5) | rd;
            run_diff_one("dp_1src", insn, 0, 0, 0);
        } else { // 3-source
            unsigned sub = rng_u32() % 5u;
            uint32_t insn;
            if (sub == 0) { // MADD / MSUB
                unsigned o0 = rng_u32() & 1u;
                insn = (sf << 31) | 0x1b000000u | (rm << 16) | (o0 << 15) | (ra << 10) | (rn << 5) | rd;
            } else if (sub == 1) { // SMADDL / SMSUBL
                unsigned o0 = rng_u32() & 1u;
                insn = 0x9b200000u | (rm << 16) | (o0 << 15) | (ra << 10) | (rn << 5) | rd;
            } else if (sub == 2) { // UMADDL / UMSUBL
                unsigned o0 = rng_u32() & 1u;
                insn = 0x9ba00000u | (rm << 16) | (o0 << 15) | (ra << 10) | (rn << 5) | rd;
            } else if (sub == 3) { // SMULH
                insn = 0x9b407c00u | (rm << 16) | (rn << 5) | rd;
            } else { // UMULH
                insn = 0x9bc07c00u | (rm << 16) | (rn << 5) | rd;
            }
            run_diff_one("dp_3src", insn, 0, 0, 0);
        }
    }
}

// 9. Conditional Branches (B.cond, CBZ/CBNZ, TBZ/TBNZ)
static void gen_branches(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned kind = rng_u32() % 3u;
        if (kind == 0) { // B.cond +12 (imm19 = 3)
            unsigned cond = rng_u32() & 0xfu;
            uint32_t insn = 0x54000000u | (3u << 5) | cond;
            run_diff_one("b_cond", insn, 0, 1, 0);
        } else if (kind == 1) { // CBZ/CBNZ +12 (imm19 = 3)
            unsigned sf = rng_u32() & 1u;
            unsigned nz = rng_u32() & 1u;
            unsigned rt = rng_gpr();
            uint32_t insn = (sf << 31) | 0x34000000u | (nz << 24) | (3u << 5) | rt;
            run_diff_one("cbz_cbnz", insn, 0, 1, 0);
        } else { // TBZ/TBNZ +12 (imm14 = 3)
            unsigned b5 = rng_u32() & 1u;
            unsigned nz = rng_u32() & 1u;
            unsigned b40 = rng_u32() & 0x1fu;
            unsigned rt = rng_gpr();
            uint32_t insn = (b5 << 31) | 0x36000000u | (nz << 24) | (b40 << 19) | (3u << 5) | rt;
            run_diff_one("tbz_tbnz", insn, 0, 1, 0);
        }
    }
}

// 10. Loads & Stores (GPR & FP/SIMD: unsigned offset, unscaled, pre/post-index, LDP/STP, LDAR/STLR, LSE, LD1/ST1)
static void gen_loads_stores(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned kind = rng_u32() % 6u;
        if (kind == 0) { // Unsigned offset GPR load/store
            unsigned size = rng_u32() & 3u;
            unsigned opc = rng_u32() & 3u;
            if (size == 3 && opc >= 2) opc = 1; // PRFM / reserved
            if (size == 2 && opc == 3) opc = 2; // reserved
            unsigned imm12 = (rng_u32() % 16u); // offset <= 15 * (1<<size) <= 120 (within [64, 184])
            unsigned rt = rng_gpr();
            uint32_t insn = (size << 30) | 0x39000000u | (opc << 22) | (imm12 << 10) | (7u << 5) | rt;
            run_diff_one("ldst_uoff", insn, 0, 0, 1);
        } else if (kind == 1) { // Unscaled / Pre-index / Post-index GPR load/store
            unsigned size = rng_u32() & 3u;
            unsigned opc = rng_u32() & 3u;
            if (size == 3 && opc >= 2) opc = 1;
            if (size == 2 && opc == 3) opc = 2;
            static const unsigned modes[3] = {0, 1, 3}; // unscaled, post, pre
            unsigned mode = modes[rng_u32() % 3u];
            int imm9 = (int)(rng_u32() % 97u) - 48; // [-48, +48] safely within [-64, +191]
            unsigned rt = rng_gpr();
            uint32_t insn = (size << 30) | 0x38000000u | (opc << 22) | (((uint32_t)imm9 & 0x1ffu) << 12) |
                            (mode << 10) | (7u << 5) | rt;
            run_diff_one("ldst_imm9", insn, 0, 0, 1);
        } else if (kind == 2) { // LDP / STP / LDPSW (GPR, signed-off / pre / post)
            unsigned L = rng_u32() & 1u;
            unsigned opc = L ? (rng_u32() % 3u) : ((rng_u32() & 1u) ? 2u : 0u);
            unsigned mode = 1u + (rng_u32() % 3u); // 1=post, 2=signed, 3=pre
            int imm7 = (int)(rng_u32() % 13u) - 6; // [-6, +6] * scale safely within [-64, +191]
            unsigned rt = rng_gpr();
            unsigned rt2 = (rt + 1u + (rng_u32() % 5u)) % 7u; // distinct from rt for LDP
            uint32_t insn = (opc << 30) | 0x28000000u | (mode << 23) | (L << 22) |
                            (((uint32_t)imm7 & 0x7fu) << 15) | (rt2 << 10) | (7u << 5) | rt;
            run_diff_one("ldp_stp_gpr", insn, 0, 0, 1);
        } else if (kind == 3) { // FP/SIMD LDR/STR (S/D/Q unsigned offset & pre/post) + LDP/STP
            if (rng_u32() & 1u) {
                unsigned pick = rng_u32() % 5u; // B, H, S, D, Q
                unsigned size = (pick == 4) ? 0u : pick;
                unsigned opc = (pick == 4 ? 2u : 0u) | (rng_u32() & 1u);
                unsigned imm12 = rng_u32() % 8u;
                unsigned rt = rng_vreg();
                uint32_t insn = (size << 30) | 0x3d000000u | (opc << 22) | (imm12 << 10) | (7u << 5) | rt;
                run_diff_one("ldst_fp", insn, 0, 0, 1);
            } else {
                unsigned opc = rng_u32() % 3u; // S, D, Q
                unsigned L = rng_u32() & 1u;
                unsigned mode = 1u + (rng_u32() % 3u);
                int imm7 = (int)(rng_u32() % 5u) - 2;
                unsigned rt = rng_vreg();
                unsigned rt2 = (rt + 1u) % 4u;
                uint32_t insn = (opc << 30) | 0x2c000000u | (mode << 23) | (L << 22) |
                                (((uint32_t)imm7 & 0x7fu) << 15) | (rt2 << 10) | (7u << 5) | rt;
                run_diff_one("ldp_stp_fp", insn, 0, 0, 1);
            }
        } else if (kind == 4) { // LDAR / STLR
            unsigned size = rng_u32() & 3u;
            unsigned L = rng_u32() & 1u;
            unsigned rt = rng_gpr();
            uint32_t insn = (size << 30) | 0x089ffc00u | (L << 22) | (7u << 5) | rt;
            run_diff_one("ldar_stlr", insn, 0, 0, 1);
        } else { // LSE Atomics: LDADD/LDCLR/LDEOR/LDSET/SWP/CAS
            unsigned size = rng_u32() & 3u;
            unsigned sub = rng_u32() % 6u;
            unsigned rs = rng_gpr();
            unsigned rt = rng_gpr();
            uint32_t insn;
            if (sub < 4) {
                insn = (size << 30) | 0x38200000u | (rs << 16) | (sub << 12) | (7u << 5) | rt;
            } else if (sub == 4) { // SWP
                insn = (size << 30) | 0x38208000u | (rs << 16) | (7u << 5) | rt;
            } else { // CAS
                insn = (size << 30) | 0x08a07c00u | (rs << 16) | (7u << 5) | rt;
            }
            run_diff_one("lse_atomic", insn, 0, 0, 1);
        }
    }
}

// 11. Scalar Floating-Point (Single & Double)
static void gen_scalar_fp(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned dbl = rng_u32() & 1u;
        unsigned ftype = dbl ? 1u : 0u;
        int fp_mode = dbl ? 2 : 1;
        unsigned rn = rng_vreg();
        unsigned rm = rng_vreg();
        unsigned ra = rng_vreg();
        unsigned rd = rng_vreg();
        unsigned kind = rng_u32() % 7u;
        if (kind == 0) { // 2-source: FMUL(0), FDIV(1), FADD(2), FSUB(3), FMAX(4), FMIN(5), FMAXNM(6), FMINNM(7), FNMUL(8)
            unsigned op = rng_u32() % 9u;
            uint32_t insn = 0x1e200800u | (ftype << 22) | (rm << 16) | (op << 12) | (rn << 5) | rd;
            run_diff_one("fp_2src", insn, fp_mode, 0, 0);
        } else if (kind == 1) { // 1-source: FMOV(0), FABS(1), FNEG(2), FSQRT(3), FCVT(4/5), FRINT*(8..12)
            static const unsigned ops[] = {0, 1, 2, 3, 8, 9, 10, 11, 12};
            unsigned op = ops[rng_u32() % (sizeof ops / sizeof ops[0])];
            uint32_t insn = 0x1e204000u | (ftype << 22) | (op << 15) | (rn << 5) | rd;
            run_diff_one("fp_1src", insn, fp_mode, 0, 0);
        } else if (kind == 2) { // FCVT S<->D
            unsigned opc = dbl ? 4u : 5u; // D->S is opc=4, S->D is opc=5
            uint32_t insn = 0x1e204000u | (ftype << 22) | (opc << 15) | (rn << 5) | rd;
            run_diff_one("fp_fcvt", insn, fp_mode, 0, 0);
        } else if (kind == 3) { // 3-source: FMADD/FMSUB/FNMADD/FNMSUB
            unsigned o1 = rng_u32() & 1u;
            unsigned o0 = rng_u32() & 1u;
            uint32_t insn = 0x1f000000u | (ftype << 22) | (o1 << 21) | (rm << 16) | (o0 << 15) | (ra << 10) | (rn << 5) | rd;
            run_diff_one("fp_3src", insn, fp_mode, 0, 0);
        } else if (kind == 4) { // FCMP (reg or #0.0)
            unsigned is_zero = rng_u32() & 1u;
            uint32_t insn = 0x1e202000u | (ftype << 22) | ((is_zero ? 0u : rm) << 16) | (rn << 5) | (is_zero ? 8u : 0u);
            run_diff_one("fp_fcmp", insn, fp_mode, 0, 0);
        } else if (kind == 5) { // FCSEL
            unsigned cond = rng_u32() & 0xfu;
            uint32_t insn = 0x1e200c00u | (ftype << 22) | (rm << 16) | (cond << 12) | (rn << 5) | rd;
            run_diff_one("fp_fcsel", insn, fp_mode, 0, 0);
        } else { // Int <-> FP conversions & FMOV GPR<->FP & FMOV imm8
            unsigned sub = rng_u32() % 4u;
            if (sub == 0) { // SCVTF / UCVTF (W/X -> S/D)
                unsigned sf = rng_u32() & 1u;
                unsigned is_u = rng_u32() & 1u;
                unsigned grn = rng_gpr();
                uint32_t insn = (sf << 31) | 0x1e220000u | (ftype << 22) | (is_u << 16) | (grn << 5) | rd;
                run_diff_one("fp_icvt", insn, 0, 0, 0);
            } else if (sub == 1) { // FCVTZS / FCVTZU (S/D -> W/X)
                unsigned sf = rng_u32() & 1u;
                unsigned is_u = rng_u32() & 1u;
                unsigned grd = rng_gpr();
                uint32_t insn = (sf << 31) | 0x1e380000u | (ftype << 22) | (is_u << 16) | (rn << 5) | grd;
                run_diff_one("fp_fcvtz", insn, fp_mode, 0, 0);
            } else if (sub == 2) { // FMOV GPR <-> FP (32/64-bit)
                unsigned to_fp = rng_u32() & 1u;
                unsigned sf = dbl;
                unsigned gpr = rng_gpr();
                uint32_t insn;
                if (to_fp) insn = (sf << 31) | 0x1e270000u | (ftype << 22) | (gpr << 5) | rd;
                else insn = (sf << 31) | 0x1e260000u | (ftype << 22) | (rn << 5) | gpr;
                run_diff_one("fp_fmov_gpr", insn, fp_mode, 0, 0);
            } else { // FMOV imm8
                unsigned imm8 = rng_u32() & 0xffu;
                uint32_t insn = 0x1e201000u | (ftype << 22) | (imm8 << 13) | rd;
                run_diff_one("fp_fmov_imm", insn, fp_mode, 0, 0);
            }
        }
    }
}

// 12. AdvSIMD / NEON
static void gen_simd(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned q = rng_u32() & 1u;
        unsigned rn = rng_vreg();
        unsigned rm = rng_vreg();
        unsigned rd = rng_vreg();
        unsigned kind = rng_u32() % 9u;
        if (kind == 0) { // Bitwise 3-same: AND, BIC, ORR, ORN, EOR, BSL, BIT, BIF
            unsigned sub = rng_u32() & 7u;
            unsigned u = sub >> 2;
            unsigned size = sub & 3u;
            uint32_t insn = (q << 30) | (u << 29) | 0x0e201c00u | (size << 22) | (rm << 16) | (rn << 5) | rd;
            run_diff_one("simd_bit", insn, 0, 0, 0);
        } else if (kind == 1) { // Integer ADD / SUB / CMEQ / CMGT / CMGE / CMHI / CMHS / CMTST
            unsigned size = rng_u32() & 3u;
            if (size == 3 && !q) q = 1;
            unsigned sub = rng_u32() % 8u;
            uint32_t insn;
            if (sub == 0) insn = (q << 30) | 0x0e208400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // ADD
            else if (sub == 1) insn = (q << 30) | 0x2e208400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // SUB
            else if (sub == 2) insn = (q << 30) | 0x2e208c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // CMEQ
            else if (sub == 3) insn = (q << 30) | 0x0e203400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // CMGT
            else if (sub == 4) insn = (q << 30) | 0x0e203c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // CMGE
            else if (sub == 5) insn = (q << 30) | 0x2e203400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // CMHI
            else if (sub == 6) insn = (q << 30) | 0x2e203c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // CMHS
            else insn = (q << 30) | 0x0e208c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // CMTST
            run_diff_one("simd_int", insn, 0, 0, 0);
        } else if (kind == 2) { // SMIN/SMAX/UMIN/UMAX/MUL/MLA/MLS (size 0..2)
            unsigned size = rng_u32() % 3u;
            unsigned sub = rng_u32() % 7u;
            uint32_t insn;
            if (sub == 0) insn = (q << 30) | 0x0e206c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // SMIN
            else if (sub == 1) insn = (q << 30) | 0x0e206400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // SMAX
            else if (sub == 2) insn = (q << 30) | 0x2e206c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // UMIN
            else if (sub == 3) insn = (q << 30) | 0x2e206400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // UMAX
            else if (sub == 4) insn = (q << 30) | 0x0e209c00u | (size << 22) | (rm << 16) | (rn << 5) | rd; // MUL
            else if (sub == 5) insn = (q << 30) | 0x0e209400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // MLA
            else insn = (q << 30) | 0x2e209400u | (size << 22) | (rm << 16) | (rn << 5) | rd; // MLS
            run_diff_one("simd_minmax_mul", insn, 0, 0, 0);
        } else if (kind == 3) { // Across-lanes: UMINV, UMAXV, SMINV, SMAXV, ADDV
            unsigned size = rng_u32() % 3u;
            if (size == 2 && !q) q = 1; // 4S only
            static const uint32_t bases[] = {0x2e31a800u, 0x2e30a800u, 0x0e31a800u, 0x0e30a800u, 0x0e31b800u};
            uint32_t insn = (q << 30) | bases[rng_u32() % 5u] | (size << 22) | (rn << 5) | rd;
            run_diff_one("simd_across", insn, 0, 0, 0);
        } else if (kind == 4) { // Permute: ZIP1/ZIP2/UZP1/UZP2/TRN1/TRN2, EXT
            if (rng_u32() % 4 != 0) {
                unsigned size = rng_u32() & 3u;
                if (size == 3 && !q) q = 1;
                static const unsigned opcodes[] = {1, 2, 3, 5, 6, 7};
                unsigned op = opcodes[rng_u32() % 6u];
                uint32_t insn = (q << 30) | 0x0e001800u | (size << 22) | (rm << 16) | (op << 12) | (rn << 5) | rd;
                run_diff_one("simd_perm", insn, 0, 0, 0);
            } else {
                unsigned imm4 = rng_u32() & (q ? 15u : 7u);
                uint32_t insn = (q << 30) | 0x2e000000u | (rm << 16) | (imm4 << 11) | (rn << 5) | rd;
                run_diff_one("simd_ext", insn, 0, 0, 0);
            }
        } else if (kind == 5) { // DUP (general), UMOV, INS (general)
            unsigned sub = rng_u32() % 3u;
            static const unsigned imm5_bhsd[] = {1, 2, 4, 8};
            if (sub == 0) { // DUP Vd, Rn
                unsigned pick = rng_u32() & 3u;
                if (pick == 3) q = 1;
                unsigned grn = rng_gpr();
                uint32_t insn = (q << 30) | 0x0e000c00u | (imm5_bhsd[pick] << 16) | (grn << 5) | rd;
                run_diff_one("simd_dup", insn, 0, 0, 0);
            } else if (sub == 1) { // UMOV Rd, Vn[idx]
                unsigned pick = rng_u32() & 3u;
                unsigned qbit = (pick == 3) ? 1u : 0u;
                unsigned idx = rng_u32() % (16u >> pick);
                unsigned imm5 = (idx << (pick + 1u)) | (1u << pick);
                unsigned grd = rng_gpr();
                uint32_t insn = (qbit << 30) | 0x0e003c00u | (imm5 << 16) | (rn << 5) | grd;
                run_diff_one("simd_umov", insn, 0, 0, 0);
            } else { // INS Vd[idx], Rn
                unsigned pick = rng_u32() & 3u;
                unsigned idx = rng_u32() % (16u >> pick);
                unsigned imm5 = (idx << (pick + 1u)) | (1u << pick);
                unsigned grn = rng_gpr();
                uint32_t insn = 0x4e001c00u | (imm5 << 16) | (grn << 5) | rd;
                run_diff_one("simd_ins", insn, 0, 0, 0);
            }
        } else if (kind == 6) { // 2-reg misc: NOT, CNT, ABS, NEG, CMEQ #0, REV64/REV32/REV16
            unsigned sub = rng_u32() % 6u;
            unsigned size = rng_u32() & 3u;
            if (size == 3 && !q) q = 1;
            uint32_t insn;
            if (sub == 0) insn = (q << 30) | 0x2e205800u | (rn << 5) | rd; // NOT
            else if (sub == 1) insn = (q << 30) | 0x0e205800u | (rn << 5) | rd; // CNT
            else if (sub == 2) insn = (q << 30) | 0x0e20b800u | (size << 22) | (rn << 5) | rd; // ABS
            else if (sub == 3) insn = (q << 30) | 0x2e20b800u | (size << 22) | (rn << 5) | rd; // NEG
            else if (sub == 4) insn = (q << 30) | 0x0e209800u | (size << 22) | (rn << 5) | rd; // CMEQ #0
            else {
                unsigned sz = rng_u32() % 3u;
                insn = (q << 30) | 0x0e200800u | (sz << 22) | (rn << 5) | rd; // REV64
            }
            run_diff_one("simd_misc", insn, 0, 0, 0);
        } else if (kind == 7) { // Vector FP: FADD/FSUB/FMUL/FDIV (2S/4S/2D)
            unsigned dbl = rng_u32() & 1u;
            if (dbl) q = 1;
            int fp_mode = dbl ? 2 : 1;
            unsigned sub = rng_u32() & 3u;
            uint32_t insn;
            if (sub == 0) insn = (q << 30) | 0x0e20d400u | (dbl << 22) | (rm << 16) | (rn << 5) | rd; // FADD
            else if (sub == 1) insn = (q << 30) | 0x0ea0d400u | (dbl << 22) | (rm << 16) | (rn << 5) | rd; // FSUB
            else if (sub == 2) insn = (q << 30) | 0x2e20dc00u | (dbl << 22) | (rm << 16) | (rn << 5) | rd; // FMUL
            else insn = (q << 30) | 0x2e20fc00u | (dbl << 22) | (rm << 16) | (rn << 5) | rd; // FDIV
            run_diff_one("simd_fp", insn, fp_mode, 0, 0);
        } else { // AdvSIMD three-different: S/U ADDL/ADDW/SUBL/SUBW/MLAL/MLSL/MULL (+ *2)
            unsigned u = rng_u32() & 1u;
            unsigned size = rng_u32() % 3u; // 0=B->H, 1=H->S, 2=S->D
            static const unsigned opcodes[] = {0x0, 0x1, 0x2, 0x3, 0x8, 0xa, 0xc};
            unsigned op = opcodes[rng_u32() % 7u];
            uint32_t insn = (q << 30) | (u << 29) | 0x0e200000u | (size << 22) | (rm << 16) | (op << 12) | (rn << 5) | rd;
            run_diff_one("simd_3diff", insn, 0, 0, 0);
        }
    }
}

// 13. Extended AdvSIMD: TBL/TBX, shift-by-imm (SHL/USHR/SSHR/USHLL/SSHLL), XTN/XTN2, USHL/SSHL, LD1..LD4/ST1..ST4
static void gen_simd_extra(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned q = rng_u32() & 1u;
        unsigned rn = rng_vreg();
        unsigned rm = rng_vreg();
        unsigned rd = rng_vreg();
        unsigned kind = rng_u32() % 6u;
        if (kind == 0) { // TBL / TBX (1..4 table registers within v0..v3)
            unsigned tlen = rng_u32() & 3u;
            unsigned base_rn = rng_u32() % (4u - tlen);
            unsigned is_tbx = rng_u32() & 1u;
            uint32_t insn = (q << 30) | 0x0e000000u | (rm << 16) | (tlen << 13) | (is_tbx << 12) | (base_rn << 5) | rd;
            run_diff_one("simd_tbl_tbx", insn, 0, 0, 0);
        } else if (kind == 1) { // SHL / USHR / SSHR (shift by immediate)
            unsigned log2 = rng_u32() & 3u;
            if (log2 == 3) q = 1;
            unsigned ebits = 8u << log2;
            unsigned mode = rng_u32() % 3u; // 0=SHL, 1=USHR, 2=SSHR
            unsigned u = (mode == 1) ? 1u : 0u;
            unsigned op = (mode == 0) ? 10u : 0u;
            unsigned shift = (mode == 0) ? (rng_u32() % ebits) : (1u + (rng_u32() % ebits));
            unsigned imm = (mode == 0) ? (ebits + shift) : (2u * ebits - shift);
            uint32_t insn = (q << 30) | (u << 29) | 0x0f000400u | (imm << 16) | (op << 11) | (rn << 5) | rd;
            run_diff_one("simd_shift_imm", insn, 0, 0, 0);
            if (log2 == 3) run_diff_one("scalar_shift_imm", insn | 0x50000000u, 0, 0, 0);
            const unsigned sz = (rng_u32() & 1u) << 22;
            run_diff_one("scalar_fcvtzs", 0x5ea1b800u | sz | (rn << 5) | rd, 0, 0, 0);
            run_diff_one("scalar_scvtf", 0x5e21d800u | sz | (rn << 5) | rd, 0, 0, 0);
            run_diff_one("scalar_ucvtf", 0x7e21d800u | (rn << 5) | rd, 0, 0, 0);
        } else if (kind == 2) { // USHLL / SSHLL / USHLL2 / SSHLL2
            unsigned log2 = rng_u32() % 3u; // 0=B->H, 1=H->S, 2=S->D
            unsigned ebits = 8u << log2;
            unsigned u = rng_u32() & 1u;
            unsigned shift = rng_u32() % ebits;
            unsigned imm = ebits + shift;
            uint32_t insn = (q << 30) | (u << 29) | 0x0f00a400u | (imm << 16) | (rn << 5) | rd;
            run_diff_one("simd_ushll_sshll", insn, 0, 0, 0);
        } else if (kind == 3) { // XTN / XTN2
            unsigned size = rng_u32() % 3u;
            uint32_t insn = (q << 30) | 0x0e212800u | (size << 22) | (rn << 5) | rd;
            run_diff_one("simd_xtn", insn, 0, 0, 0);
        } else if (kind == 4) { // USHL / SSHL (three-same variable shift)
            unsigned size = rng_u32() & 3u;
            if (size == 3) q = 1;
            unsigned u = rng_u32() & 1u;
            uint32_t insn = (q << 30) | (u << 29) | 0x0e204400u | (size << 22) | (rm << 16) | (rn << 5) | rd;
            run_diff_one("simd_ushl_sshl", insn, 0, 0, 0);
        } else { // LD1..LD4 / ST1..ST4 (no-offset & post-index imm)
            static const unsigned opcodes[] = {0x0, 0x2, 0x4, 0x6, 0x7, 0x8, 0xa};
            static const unsigned nregs_of[] = {4, 4, 3, 3, 1, 2, 2};
            unsigned pick = rng_u32() % 7u;
            unsigned op = opcodes[pick];
            unsigned nregs = nregs_of[pick];
            unsigned base_rd = rng_u32() % (5u - nregs);
            unsigned L = rng_u32() & 1u;
            unsigned post = rng_u32() & 1u;
            unsigned size = rng_u32() & 3u;
            int interleave = (op == 0x0 || op == 0x4 || op == 0x8);
            if (interleave && size == 3) q = 1;
            uint32_t insn = (q << 30) | 0x0c000000u | (post << 23) | (L << 22) |
                            (post ? (31u << 16) : 0u) | (op << 12) | (size << 10) | (7u << 5) | base_rd;
            run_diff_one("simd_ld_st_multi", insn, 0, 0, 1);
        }
    }
}

// 14. The FP and AdvSIMD classes arch/aarch64/advsimd.c computes (and the native forms beside
// them), one template each with its registers v0 (or x0): fields says which registers vary (0: Rd
// and Rn, 1: and Rm, 3: and Ra, 4: Rd and Rm, the table at v0, 5: Rd alone). tests/linux/
// cross_aarch64_simd.c runs every word of the space against qemu on an x86-64 host.
static const struct {
    uint32_t base;
    unsigned fields;
    int fp_mode;
    const char *name;
} simd_templates[] = {
    {0x2e303800u, 0, 0, "uaddlv h0, v0.8b"},
    {0x4e703800u, 0, 0, "saddlv s0, v0.8h"},
    {0x6eb03800u, 0, 0, "uaddlv d0, v0.4s"},
    {0x4eb0a800u, 0, 0, "smaxv s0, v0.4s"},
    {0x6e31a800u, 0, 0, "uminv b0, v0.16b"},
    {0x2ea13800u, 0, 0, "shll v0.2d, v0.2s, #32"},
    {0x6e213800u, 0, 0, "shll2 v0.8h, v0.16b, #8"},
    {0x6e602800u, 0, 0, "uaddlp v0.4s, v0.8h"},
    {0x4ea06800u, 0, 0, "sadalp v0.2d, v0.4s"},
    {0x4e604800u, 0, 0, "cls v0.8h, v0.8h"},
    {0x6ea04800u, 0, 0, "clz v0.4s, v0.4s"},
    {0x6e605800u, 0, 0, "rbit v0.16b, v0.16b"},
    {0x6e600800u, 0, 0, "rev32 v0.8h, v0.8h"},
    {0x4e212800u, 0, 0, "xtn2 v0.16b, v0.8h"},
    {0x0e614800u, 0, 0, "sqxtn v0.4h, v0.4s"},
    {0x6ea14800u, 0, 0, "uqxtn2 v0.4s, v0.2d"},
    {0x2e212800u, 0, 0, "sqxtun v0.8b, v0.8h"},
    {0x4ea07800u, 0, 0, "sqabs v0.4s, v0.4s"},
    {0x6e607800u, 0, 0, "sqneg v0.8h, v0.8h"},
    {0x4e203800u, 0, 0, "suqadd v0.16b, v0.16b"},
    {0x6ee03800u, 0, 0, "usqadd v0.2d, v0.2d"},
    {0x4ea0a800u, 0, 0, "cmlt v0.4s, v0.4s, #0"},
    {0x6e609800u, 0, 0, "cmle v0.8h, v0.8h, #0"},
    {0x4ea00c00u, 1, 0, "sqadd v0.4s, v0.4s, v0.4s"},
    {0x6ee02c00u, 1, 0, "uqsub v0.2d, v0.2d, v0.2d"},
    {0x4e604c00u, 1, 0, "sqshl v0.8h, v0.8h, v0.8h"},
    {0x6ea05c00u, 1, 0, "uqrshl v0.4s, v0.4s, v0.4s"},
    {0x4ee05400u, 1, 0, "srshl v0.2d, v0.2d, v0.2d"},
    {0x6e201400u, 1, 0, "urhadd v0.16b, v0.16b, v0.16b"},
    {0x4e602400u, 1, 0, "shsub v0.8h, v0.8h, v0.8h"},
    {0x4ea07400u, 1, 0, "sabd v0.4s, v0.4s, v0.4s"},
    {0x6e607c00u, 1, 0, "uaba v0.8h, v0.8h, v0.8h"},
    {0x4ea0b400u, 1, 0, "sqdmulh v0.4s, v0.4s, v0.4s"},
    {0x6e60b400u, 1, 0, "sqrdmulh v0.8h, v0.8h, v0.8h"},
    {0x6e209c00u, 1, 0, "pmul v0.16b, v0.16b, v0.16b"},
    {0x4ea0bc00u, 1, 0, "addp v0.4s, v0.4s, v0.4s"},
    {0x6e60a400u, 1, 0, "umaxp v0.8h, v0.8h, v0.8h"},
    {0x4ee08c00u, 1, 0, "cmtst v0.2d, v0.2d, v0.2d"},
    {0x2e205000u, 1, 0, "uabal v0.8h, v0.8b, v0.8b"},
    {0x4e607000u, 1, 0, "sabdl2 v0.4s, v0.8h, v0.8h"},
    {0x0e204000u, 1, 0, "addhn v0.8b, v0.8h, v0.8h"},
    {0x6e604000u, 1, 0, "raddhn2 v0.8h, v0.4s, v0.4s"},
    {0x0ea06000u, 1, 0, "subhn v0.2s, v0.2d, v0.2d"},
    {0x0e60d000u, 1, 0, "sqdmull v0.4s, v0.4h, v0.4h"},
    {0x4ea09000u, 1, 0, "sqdmlal2 v0.2d, v0.4s, v0.4s"},
    {0x0e20e000u, 1, 0, "pmull v0.8h, v0.8b, v0.8b"},
    {0x4ee0e000u, 1, 0, "pmull2 v0.1q, v0.2d, v0.2d"},
    {0x6ea0c000u, 1, 0, "umull2 v0.2d, v0.4s, v0.4s"},
    {0x6fa00000u, 1, 0, "mla v0.4s, v0.4s, v0.s[1]"},
    {0x4f508800u, 1, 0, "mul v0.8h, v0.8h, v0.h[5]"},
    {0x0f602000u, 1, 0, "smlal v0.4s, v0.4h, v0.h[2]"},
    {0x6fa0a800u, 1, 0, "umull2 v0.2d, v0.4s, v0.s[3]"},
    {0x4f80c800u, 1, 0, "sqdmulh v0.4s, v0.4s, v0.s[2]"},
    {0x4f70d800u, 1, 0, "sqrdmulh v0.8h, v0.8h, v0.h[7]"},
    {0x4f50b000u, 1, 0, "sqdmull2 v0.4s, v0.8h, v0.h[1]"},
    {0x4f3d2400u, 0, 0, "srshr v0.4s, v0.4s, #3"},
    {0x6f113400u, 0, 0, "ursra v0.8h, v0.8h, #15"},
    {0x6f6f4400u, 0, 0, "sri v0.2d, v0.2d, #17"},
    {0x6f0d5400u, 0, 0, "sli v0.16b, v0.16b, #5"},
    {0x4f3f7400u, 0, 0, "sqshl v0.4s, v0.4s, #31"},
    {0x6f147400u, 0, 0, "uqshl v0.8h, v0.8h, #4"},
    {0x6f686400u, 0, 0, "sqshlu v0.2d, v0.2d, #40"},
    {0x0f0d8400u, 0, 0, "shrn v0.8b, v0.8h, #3"},
    {0x4f178c00u, 0, 0, "rshrn2 v0.8h, v0.4s, #9"},
    {0x0f2c9400u, 0, 0, "sqshrn v0.2s, v0.2d, #20"},
    {0x2f1f9c00u, 0, 0, "uqrshrn v0.4h, v0.4s, #1"},
    {0x6f088c00u, 0, 0, "sqrshrun2 v0.16b, v0.8h, #8"},
    {0x4f27a400u, 0, 0, "sshll2 v0.2d, v0.4s, #7"},
    {0x2f08a400u, 0, 0, "ushll v0.8h, v0.8b, #0"},
    {0x5f7f7400u, 0, 0, "sqshl d0, d0, #63"},
    {0x5ea00c00u, 1, 0, "sqadd s0, s0, s0"},
    {0x7e602c00u, 1, 0, "uqsub h0, h0, h0"},
    {0x5ea0b400u, 1, 0, "sqdmulh s0, s0, s0"},
    {0x5f70d000u, 1, 0, "sqrdmulh h0, h0, v0.h[3]"},
    {0x5ea0d000u, 1, 0, "sqdmull d0, s0, s0"},
    {0x5f607800u, 1, 0, "sqdmlsl s0, h0, v0.h[6]"},
    {0x5e214800u, 0, 0, "sqxtn b0, h0"},
    {0x7ea14800u, 0, 0, "uqxtn s0, d0"},
    {0x7e612800u, 0, 0, "sqxtun h0, s0"},
    {0x7f400400u, 0, 0, "ushr d0, d0, #64"},
    {0x5f7f3400u, 0, 0, "srsra d0, d0, #1"},
    {0x5f3b9400u, 0, 0, "sqshrn s0, d0, #5"},
    {0x5ef1b800u, 0, 0, "addp d0, v0.2d"},
    {0x7ee08800u, 0, 0, "cmge d0, d0, #0"},
    {0x5e207800u, 0, 0, "sqabs b0, b0"},
    {0x7ee03800u, 0, 0, "usqadd d0, d0"},
    {0x5e170400u, 0, 0, "dup b0, v0.b[11]"},
    {0x4e162c00u, 0, 0, "smov x0, v0.h[5]"},
    {0x6e142400u, 0, 0, "mov v0.s[2], v0.s[1]"},
    {0x6e1f0400u, 0, 0, "mov v0.b[15], v0.b[0]"},
    {0x6e0a7400u, 0, 0, "mov v0.h[2], v0.h[7]"},
    {0x6e084400u, 0, 0, "mov v0.d[0], v0.d[1]"},
    {0x5e1e0400u, 0, 0, "dup h0, v0.h[7]"},
    {0x5e180400u, 0, 0, "dup d0, v0.d[1]"},
    {0x4e002000u, 4, 0, "tbl v0.16b, {v0.16b, v1.16b}, v0.16b"},
    {0x0e001000u, 4, 0, "tbx v0.8b, {v0.16b}, v0.8b"},
    {0x4e004000u, 4, 0, "tbl v0.16b, {v0.16b, v1.16b, v2.16b}, v0.16b"},
    {0x4e807800u, 1, 0, "zip2 v0.4s, v0.4s, v0.4s"},
    {0x4e401800u, 1, 0, "uzp1 v0.8h, v0.8h, v0.8h"},
    {0x4e006800u, 1, 0, "trn2 v0.16b, v0.16b, v0.16b"},
    {0x6f05e540u, 5, 0, "movi v0.2d, #0xff00ff00ff00ff00"},
    {0x6f00d640u, 5, 0, "mvni v0.4s, #0x12, msl #16"},
    {0x4f07f680u, 5, 0, "fmov v0.4s, #-1.25"},
    {0x0f03f600u, 5, 0, "fmov v0.2s, #1.0"},
    {0x6f07f7e0u, 5, 0, "fmov v0.2d, #-1.9375"},
    {0x4e284800u, 0, 0, "aese v0.16b, v0.16b"},
    {0x4e285800u, 0, 0, "aesd v0.16b, v0.16b"},
    {0x4e286800u, 0, 0, "aesmc v0.16b, v0.16b"},
    {0x4e287800u, 0, 0, "aesimc v0.16b, v0.16b"},
    {0x5e000000u, 1, 0, "sha1c q0, s0, v0.4s"},
    {0x5e003000u, 1, 0, "sha1su0 v0.4s, v0.4s, v0.4s"},
    {0x5e280800u, 0, 0, "sha1h s0, s0"},
    {0x5e281800u, 0, 0, "sha1su1 v0.4s, v0.4s"},
    {0x5e004000u, 1, 0, "sha256h q0, q0, v0.4s"},
    {0x5e005000u, 1, 0, "sha256h2 q0, q0, v0.4s"},
    {0x5e282800u, 0, 0, "sha256su0 v0.4s, v0.4s"},
    {0x5e006000u, 1, 0, "sha256su1 v0.4s, v0.4s, v0.4s"},
    {0x4e20c400u, 1, 1, "fmaxnm v0.4s, v0.4s, v0.4s"},
    {0x6ee0f400u, 1, 2, "fminp v0.2d, v0.2d, v0.2d"},
    {0x6ea0d400u, 1, 1, "fabd v0.4s, v0.4s, v0.4s"},
    {0x4e60cc00u, 1, 2, "fmla v0.2d, v0.2d, v0.2d"},
    {0x4fa05800u, 1, 1, "fmls v0.4s, v0.4s, v0.s[3]"},
    {0x4fc09800u, 1, 2, "fmul v0.2d, v0.2d, v0.d[1]"},
    {0x4e20dc00u, 1, 1, "fmulx v0.4s, v0.4s, v0.4s"},
    {0x4e20fc00u, 1, 1, "frecps v0.4s, v0.4s, v0.4s"},
    {0x4ee0fc00u, 1, 2, "frsqrts v0.2d, v0.2d, v0.2d"},
    {0x6e20e400u, 1, 1, "fcmge v0.4s, v0.4s, v0.4s"},
    {0x6ee0ec00u, 1, 2, "facgt v0.2d, v0.2d, v0.2d"},
    {0x4ea0e800u, 0, 1, "fcmlt v0.4s, v0.4s, #0.0"},
    {0x4ee0d800u, 0, 2, "fcmeq v0.2d, v0.2d, #0.0"},
    {0x4ea1d800u, 0, 1, "frecpe v0.4s, v0.4s"},
    {0x6ee1d800u, 0, 2, "frsqrte v0.2d, v0.2d"},
    {0x5ee1f800u, 0, 2, "frecpx d0, d0"},
    {0x4ea1c800u, 0, 0, "urecpe v0.4s, v0.4s"},
    {0x2ea1c800u, 0, 0, "ursqrte v0.2s, v0.2s"},
    {0x6ea1f800u, 0, 1, "fsqrt v0.4s, v0.4s"},
    {0x4ee0f800u, 0, 2, "fabs v0.2d, v0.2d"},
    {0x0ea0f800u, 0, 1, "fabs v0.2s, v0.2s"},
    {0x6ea0f800u, 0, 1, "fneg v0.4s, v0.4s"},
    {0x6ee0f800u, 0, 2, "fneg v0.2d, v0.2d"},
    {0x4e218800u, 0, 1, "frintn v0.4s, v0.4s"},
    {0x6e618800u, 0, 2, "frinta v0.2d, v0.2d"},
    {0x6e219800u, 0, 1, "frintx v0.4s, v0.4s"},
    {0x4ee19800u, 0, 2, "frintz v0.2d, v0.2d"},
    {0x4e21a800u, 0, 1, "fcvtns v0.4s, v0.4s"},
    {0x6e61c800u, 0, 2, "fcvtau v0.2d, v0.2d"},
    {0x4f39fc00u, 0, 1, "fcvtzs v0.4s, v0.4s, #7"},
    {0x6f5fe400u, 0, 0, "ucvtf v0.2d, v0.2d, #33"},
    {0x4e21d800u, 0, 0, "scvtf v0.4s, v0.4s"},
    {0x0e616800u, 0, 2, "fcvtn v0.2s, v0.2d"},
    {0x4e216800u, 0, 1, "fcvtn2 v0.8h, v0.4s"},
    {0x0e617800u, 0, 1, "fcvtl v0.2d, v0.2s"},
    {0x4e217800u, 0, 0, "fcvtl2 v0.4s, v0.8h"},
    {0x7e616800u, 0, 2, "fcvtxn s0, d0"},
    {0x6e30c800u, 0, 1, "fmaxnmv s0, v0.4s"},
    {0x6eb0f800u, 0, 1, "fminv s0, v0.4s"},
    {0x7e70c800u, 0, 2, "fmaxnmp d0, v0.2d"},
    {0x7e30d800u, 0, 1, "faddp s0, v0.2s"},
    {0x1f000000u, 3, 1, "fmadd s0, s0, s0, s0"},
    {0x1f608000u, 3, 2, "fnmsub d0, d0, d0, d0"},
    {0x1e206800u, 1, 1, "fmaxnm s0, s0, s0"},
    {0x1e608800u, 1, 2, "fnmul d0, d0, d0"},
    {0x1e27c000u, 0, 1, "frinti s0, s0"},
    {0x1e654000u, 0, 2, "frintm d0, d0"},
    {0x1e23c000u, 0, 1, "fcvt h0, s0"},
    {0x1ee2c000u, 0, 0, "fcvt d0, h0"},
    {0x9e700000u, 0, 2, "fcvtms x0, d0"},
    {0x1e290000u, 0, 1, "fcvtpu w0, s0"},
    {0x1e58d000u, 0, 2, "fcvtzs w0, d0, #12"},
    {0x9e03b000u, 0, 0, "ucvtf s0, x0, #20"},
    {0x9e390000u, 0, 1, "fcvtzu x0, s0"},
    {0x9e630000u, 0, 0, "ucvtf d0, x0"},
    {0x1e601c00u, 1, 2, "fcsel d0, d0, d0, ne"},
    {0x1e20b414u, 1, 1, "fccmpe s0, s0, #4, lt"},
    {0x9eae0000u, 0, 0, "fmov x0, v0.d[1]"},
    {0x9eaf0000u, 0, 0, "fmov v0.d[1], x0"},
    {0x1e2c1000u, 5, 0, "fmov s0, #0.5"},
    {0x7fa09800u, 1, 1, "fmulx s0, s0, v0.s[3]"},
    {0x5fc01800u, 1, 2, "fmla d0, d0, v0.d[1]"},
    {0x7ea0d400u, 1, 1, "fabd s0, s0, s0"},
    {0x7ee0e400u, 1, 2, "fcmgt d0, d0, d0"},
    {0x5e20fc00u, 1, 1, "frecps s0, s0, s0"},
    {0x5ee1b800u, 0, 2, "fcvtzs d0, d0"},
    {0x5f3de400u, 0, 0, "scvtf s0, s0, #3"},
};

static void gen_simd_helper(int count) {
    for (int i = 0; i < count; ++i) {
        unsigned t = rng_u32() % (unsigned)(sizeof simd_templates / sizeof simd_templates[0]);
        unsigned f = simd_templates[t].fields;
        uint32_t insn = simd_templates[t].base | rng_vreg();
        if (f <= 3) insn |= rng_vreg() << 5;
        if (f == 1 || f == 3 || f == 4) insn |= rng_vreg() << 16;
        if (f == 3) insn |= rng_vreg() << 10;
        run_diff_one(simd_templates[t].name, insn, simd_templates[t].fp_mode, 0, 0);
    }
}

int main(void) {
    const char *seed_env = getenv("IR_DIFF_SEED");
    if (seed_env) rng_state = strtoull(seed_env, NULL, 0);
    int count = 200;
    const char *count_env = getenv("IR_DIFF_COUNT");
    if (count_env) count = atoi(count_env);
    if (count < 1) count = 1;
    if (getenv("IR_DIFF_VERBOSE")) verbose_mode = 1;

    int flags = MAP_PRIVATE | MAP_ANON;
#if defined(__APPLE__)
    flags |= MAP_JIT;
#endif
    jit_page = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);
    if (jit_page == MAP_FAILED) {
        perror("mmap MAP_JIT");
        return 1;
    }

    gen_add_sub_imm(count);
    gen_logical_imm(count);
    gen_move_wide(count);
    gen_bitfield_extr(count);
    gen_add_sub_reg(count);
    gen_logical_shifted(count);
    gen_cond_ops(count);
    gen_dp_123src(count);
    gen_branches(count);
    gen_loads_stores(count);
    gen_scalar_fp(count);
    gen_simd(count);
    gen_simd_extra(count);
    gen_simd_helper(4 * count);

    printf("test_ir_diff (aarch64): %" PRIu64 " passed, %" PRIu64 " failed, %" PRIu64 " skipped (seed=%#" PRIx64 ")\n",
           total_passed, total_failed, total_skipped, rng_state);
    return total_failed ? 1 : 0;
}

#endif

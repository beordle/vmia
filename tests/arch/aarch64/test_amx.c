// Unit & hardware-differential tests for Apple Silicon AMX emulation (arch/aarch64/amx.c)
// and translator emission (arch/aarch64/shadow_emit.c).
// Runs on every host (macOS, Linux, Windows); on Apple Silicon macOS it also compares
// aarch64_amx_exec bit-for-bit against the real hardware AMX coprocessor.

#include "arch/aarch64/amx.h"
#include "arch/aarch64/shadow_emit.h"
#include "check.h"
#include "shadow_entry_stubs.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline uint32_t amx_insn(unsigned op, unsigned rt) {
    return 0x00201000u | ((op & 31u) << 5) | (rt & 31u);
}

typedef struct {
    uint8_t *base;
    size_t size;
    uint64_t guest_base;
} TestMem;

static int test_mem_read(void *ctx, uint64_t addr, void *dst, size_t len) {
    TestMem *m = ctx;
    if (addr < m->guest_base || addr - m->guest_base + len > m->size) return -1;
    memcpy(dst, m->base + (addr - m->guest_base), len);
    return 0;
}

static int test_mem_write(void *ctx, uint64_t addr, const void *src, size_t len) {
    TestMem *m = ctx;
    if (addr < m->guest_base || addr - m->guest_base + len > m->size) return -1;
    memcpy(m->base + (addr - m->guest_base), src, len);
    return 0;
}

static int run_amx(AArch64AmxState *amx, unsigned op, uint64_t operand, TestMem *mem) {
    uint64_t regs[31] = {0};
    regs[0] = operand;
    unsigned rt = (op == 17) ? (unsigned)operand : 0u;
    return aarch64_amx_exec(amx, amx_insn(op, rt), regs, test_mem_read, test_mem_write, mem);
}

static void test_ldst_and_fault(void) {
    uint8_t backing[4096];
    memset(backing, 0, sizeof(backing));
    for (size_t i = 0; i < 256; ++i) backing[i] = (uint8_t)(i ^ 0x5au);
    TestMem mem = {.base = backing, .size = sizeof(backing), .guest_base = 0x10000};

    AArch64AmxState amx;
    CHECK(run_amx(&amx, 17, 0, &mem) == 0); // AMX_SET
    CHECK(amx.active == 1);

    // LDX pair (multiple=1, reg=2 -> X[2], X[3])
    CHECK(run_amx(&amx, 0, (1ULL << 62) | (2ULL << 56) | 0x10000ULL, &mem) == 0);
    CHECK(memcmp(amx.x[2], backing, 64) == 0);
    CHECK(memcmp(amx.x[3], backing + 64, 64) == 0);

    // STX pair -> offset 512
    CHECK(run_amx(&amx, 2, (1ULL << 62) | (2ULL << 56) | 0x10200ULL, &mem) == 0);
    CHECK(memcmp(backing + 512, backing, 128) == 0);

    // LDZI / STZI round-trip (left + right halves of rows 4..5)
    CHECK(run_amx(&amx, 6, (4ULL << 56) | 0x10000ULL, &mem) == 0);
    CHECK(run_amx(&amx, 6, (5ULL << 56) | 0x10040ULL, &mem) == 0);
    CHECK(run_amx(&amx, 7, (4ULL << 56) | 0x10300ULL, &mem) == 0);
    CHECK(run_amx(&amx, 7, (5ULL << 56) | 0x10340ULL, &mem) == 0);
    CHECK(memcmp(backing + 0x300, backing, 128) == 0);

    // Out-of-bounds read must propagate memory fault (-1)
    CHECK(run_amx(&amx, 0, (0ULL << 56) | 0x999999ULL, &mem) == -1);

    CHECK(run_amx(&amx, 17, 1, &mem) == 0); // AMX_CLR
    CHECK(amx.active == 0);
}

static void test_fma_and_extr(void) {
    _Alignas(64) uint8_t backing[8192];
    memset(backing, 0, sizeof(backing));
    TestMem mem = {.base = backing, .size = sizeof(backing), .guest_base = 0x20000};

    float *xf = (float *)(backing + 0);
    float *yf = (float *)(backing + 64);
    for (int i = 0; i < 16; ++i) {
        xf[i] = (float)(i + 1);
        yf[i] = (float)(2 * i + 1);
    }

    AArch64AmxState amx;
    CHECK(run_amx(&amx, 17, 0, &mem) == 0);
    CHECK(run_amx(&amx, 0, (0ULL << 56) | 0x20000ULL, &mem) == 0); // LDX X[0]
    CHECK(run_amx(&amx, 1, (0ULL << 56) | 0x20040ULL, &mem) == 0); // LDY Y[0]

    // Matrix FMA32: Z[i*4 + 1][j] = xf[j] * yf[i] (z_sub = 1, skip_z = 1)
    CHECK(run_amx(&amx, 12, (1ULL << 27) | (1ULL << 20), &mem) == 0);
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) {
            float got;
            memcpy(&got, &amx.z[i * 4 + 1][j * 4], 4);
            CHECK(got == xf[j] * yf[i]);
        }
    }

    // EXTRY 32-bit vertical column extraction: col=3 (z_row = (3<<2)|1 = 13), lw=1 (bits 29:28 = 1) -> Y[1]
    CHECK(run_amx(&amx, 9, (1ULL << 28) | (13ULL << 20) | 64ULL, &mem) == 0);
    for (int i = 0; i < 16; ++i) {
        float got;
        memcpy(&got, &amx.y[1][i * 4], 4);
        CHECK(got == xf[3] * yf[i]);
    }

    // EXTRX horizontal row extraction: z_row = 2*4+1 = 9 -> X[2] (x_off = 128)
    CHECK(run_amx(&amx, 8, (9ULL << 20) | (128ULL << 10), &mem) == 0);
    for (int j = 0; j < 16; ++j) {
        float got;
        memcpy(&got, &amx.x[2][j * 4], 4);
        CHECK(got == xf[j] * yf[2]);
    }

    // FMA32 skip_x=1, skip_y=1, skip_z=1 zeroes Z row 9 in vector mode
    CHECK(run_amx(&amx, 12, (1ULL << 63) | (1ULL << 29) | (1ULL << 28) | (1ULL << 27) | (9ULL << 20), &mem) == 0);
    for (int j = 0; j < 16; ++j) {
        float got;
        memcpy(&got, &amx.z[9][j * 4], 4);
        CHECK(got == 0.0f);
    }

    CHECK(run_amx(&amx, 17, 1, &mem) == 0);
}

static void test_emitter_modes(void) {
    uint32_t source[FN_CODE_WORDS];
    for (size_t i = 0; i < FN_CODE_WORDS; ++i) source[i] = 0xd503201fu; // nop
    source[0] = amx_insn(17, 0);  // AMX_SET
    source[1] = amx_insn(0, 1);   // LDX x1
    source[2] = amx_insn(12, 18); // FMA32 x18 (virtual register!)
    source[3] = amx_insn(17, 1);  // AMX_CLR

    // Mode 1: host_amx = 0 (portable trap to FN_TRAP_AMX)
    AArch64TranslateRequest req = {
        .source = source,
        .guest_page = 0x100000,
        .bank_base = 0x4000000,
        .shadow_base = 0x4010000,
        .host_amx = 0,
    };
    AArch64TranslateResult res;
    CHECK(aarch64_translate_page(&req, &res) == 0);
    // Must not emit raw AMX instructions when host_amx == 0
    for (size_t i = 0; i < res.code_bytes / 4; ++i)
        CHECK((res.code[i] & 0xfffffc00u) != 0x00201000u);
    free(res.code);
    aarch64_offset_map_free(res.offsets);
    free(res.stub_pcs);
    free(res.exits);

    // Mode 2: host_amx = 1 with linear window (native passthrough + VA redirect + vreg remap)
    req.host_amx = 1;
    req.window = AARCH64_WINDOW_LINEAR;
    CHECK(aarch64_translate_page(&req, &res) == 0);
    int saw_set = 0, saw_ldx_x26 = 0, saw_fma_x26 = 0, saw_clr = 0;
    for (size_t i = 0; i < res.main_code_bytes / 4; ++i) {
        if (res.code[i] == amx_insn(17, 0)) saw_set = 1;
        if (res.code[i] == amx_insn(0, 26)) saw_ldx_x26 = 1;
        if (res.code[i] == amx_insn(12, 26)) saw_fma_x26 = 1;
        if (res.code[i] == amx_insn(17, 1)) saw_clr = 1;
    }
    CHECK(saw_set && saw_ldx_x26 && saw_fma_x26 && saw_clr);
    free(res.code);
    aarch64_offset_map_free(res.offsets);
    free(res.stub_pcs);
    free(res.exits);
}

#if defined(__APPLE__) && defined(__aarch64__)
#define HW_AMX_IMM(op, imm5) \
    __asm volatile("nop\nnop\nnop\n.word %0" :: "i"(0x00201000u | ((op) << 5) | (imm5)) : "memory")
#define HW_AMX_GPR(op, val) do { \
    register uint64_t _r __asm__("x0") = (uint64_t)(val); \
    __asm volatile(".word %0" :: "i"(0x00201000u | ((op) << 5) | 0u), "r"(_r) : "memory"); \
} while (0)

static void test_hw_differential(void) {
    _Alignas(64) float x_in[16], y_in[16];
    _Alignas(64) uint8_t hw_z[64][64], hw_x[8][64], hw_y[8][64];
    for (int i = 0; i < 16; ++i) {
        x_in[i] = (float)(i * 3 - 20) * 0.25f;
        y_in[i] = (float)(i * 5 - 31) * 0.125f;
    }

    // Run on real Apple Silicon hardware
    HW_AMX_IMM(17, 0);
    HW_AMX_GPR(0, (0ULL << 56) | (uint64_t)x_in);
    HW_AMX_GPR(1, (0ULL << 56) | (uint64_t)y_in);
    // Matrix FMA32 into z_sub=2, then FMS32 with odd x_mask (mode=0, val=1)
    uint64_t op_fma = (1ULL << 27) | (2ULL << 20);
    uint64_t op_fms = (1ULL << 41) | (2ULL << 20);
    uint64_t op_extry = (1ULL << 28) | ((5ULL << 2 | 2ULL) << 20) | 128ULL; // col 5, z_sub 2 -> Y[2]
    uint64_t op_extrx = ((3ULL * 4 + 2) << 20) | (192ULL << 10);           // row 14 -> X[3]
    HW_AMX_GPR(12, op_fma);
    HW_AMX_GPR(13, op_fms);
    HW_AMX_GPR(9, op_extry);
    HW_AMX_GPR(8, op_extrx);
    for (int r = 0; r < 64; ++r) HW_AMX_GPR(5, ((uint64_t)r << 56) | (uint64_t)&hw_z[r][0]);
    for (int r = 0; r < 8; ++r) HW_AMX_GPR(2, ((uint64_t)r << 56) | (uint64_t)&hw_x[r][0]);
    for (int r = 0; r < 8; ++r) HW_AMX_GPR(3, ((uint64_t)r << 56) | (uint64_t)&hw_y[r][0]);
    HW_AMX_IMM(17, 1);

    // Run identical sequence in pure-C emulator
    _Alignas(64) uint8_t emu_mem[256];
    memcpy(emu_mem + 0, x_in, 64);
    memcpy(emu_mem + 64, y_in, 64);
    TestMem mem = {.base = emu_mem, .size = sizeof(emu_mem), .guest_base = 0x30000};
    AArch64AmxState amx;
    CHECK(run_amx(&amx, 17, 0, &mem) == 0);
    CHECK(run_amx(&amx, 0, (0ULL << 56) | 0x30000ULL, &mem) == 0);
    CHECK(run_amx(&amx, 1, (0ULL << 56) | 0x30040ULL, &mem) == 0);
    CHECK(run_amx(&amx, 12, op_fma, &mem) == 0);
    CHECK(run_amx(&amx, 13, op_fms, &mem) == 0);
    CHECK(run_amx(&amx, 9, op_extry, &mem) == 0);
    CHECK(run_amx(&amx, 8, op_extrx, &mem) == 0);

    CHECK(memcmp(amx.z, hw_z, sizeof(hw_z)) == 0);
    CHECK(memcmp(amx.x, hw_x, sizeof(hw_x)) == 0);
    CHECK(memcmp(amx.y, hw_y, sizeof(hw_y)) == 0);
    CHECK(run_amx(&amx, 17, 1, &mem) == 0);
}
#endif

int main(void) {
    test_ldst_and_fault();
    test_fma_and_extr();
    test_emitter_modes();
#if defined(__APPLE__) && defined(__aarch64__)
    test_hw_differential();
#endif
    printf("test_amx: ok\n");
    return 0;
}

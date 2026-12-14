// Tests for runtime/arch/emit/aarch64_asm.h:
//   1. Exact 32-bit instruction word encodings and fixup/range error checks (runs on every host).
//   2. Live JIT execution of dynamically emitted AArch64 functions on AArch64 hosts (macOS Apple
//      Silicon via MAP_JIT, Linux AArch64 via mmap/mprotect).

#include "arch/emit/aarch64_asm.h"
#include "check.h"
#include "shadow_entry_stubs.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#if defined(__aarch64__) || defined(__arm64__)
#include <sys/mman.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

static void test_encodings(void) {
    uint32_t code[32];
    A64Buf b;
    a64_buf_init(&b, code, 32);

    a64_nop(&b);
    a64_ret(&b);
    a64_add_reg(&b, 1, 0, 1, 2);       // add x0, x1, x2
    a64_sub_reg(&b, 0, 3, 4, 5);       // sub w3, w4, w5
    a64_add_imm(&b, 1, 0, 1, 42, 0);   // add x0, x1, #42
    a64_movz(&b, 1, 0, 0x1234, 0);     // movz x0, #0x1234
    a64_movk(&b, 1, 0, 0x5678, 16);    // movk x0, #0x5678, lsl #16
    a64_mul(&b, 1, 0, 1, 2);           // mul x0, x1, x2
    a64_sdiv(&b, 1, 0, 1, 2);          // sdiv x0, x1, x2
    a64_ldr_uimm(&b, 3, 0, 1, 16);     // ldr x0, [x1, #16]
    a64_str_uimm(&b, 2, 0, 1, 8);      // str w0, [x1, #8]
    a64_stp_pre(&b, A64_FP, A64_LR, A64_SP, -16);
    a64_ldp_post(&b, A64_FP, A64_LR, A64_SP, 16);
    a64_fadd(&b, 1, 0, 1, 2);          // fadd d0, d1, d2
    a64_dmb_ish(&b);

    CHECK(a64_ok(&b));
    CHECK_EQ(code[0], 0xd503201fu);
    CHECK_EQ(code[1], 0xd65f03c0u);
    CHECK_EQ(code[2], 0x8b020020u);
    CHECK_EQ(code[3], 0x4b050083u);
    CHECK_EQ(code[4], 0x9100a820u);
    CHECK_EQ(code[5], 0xd2824680u);
    CHECK_EQ(code[6], 0xf2aacf00u);
    CHECK_EQ(code[7], 0x9b027c20u);
    CHECK_EQ(code[8], 0x9ac20c20u);
    CHECK_EQ(code[9], 0xf9400820u);
    CHECK_EQ(code[10], 0xb9000820u);
    CHECK_EQ(code[11], 0xa9bf7bfdu);
    CHECK_EQ(code[12], 0xa8c17bfdu);
    CHECK_EQ(code[13], 0x1e622820u);
    CHECK_EQ(code[14], 0xd5033bbfu);
}

static void test_fixups_and_errors(void) {
    uint32_t code[8];
    A64Buf b;
    a64_buf_init(&b, code, 8);

    A64Fixup f_fwd = a64_b_cond_placeholder(&b, A64_EQ);
    a64_nop(&b);
    size_t target = a64_pos(&b);
    a64_ret(&b);
    CHECK_EQ(a64_patch_fixup(&b, f_fwd, target), 0);
    CHECK(a64_ok(&b));
    // b.eq +2 words: 0x54000040
    CHECK_EQ(code[0], 0x54000040u);

    // Overflow detection
    uint32_t tiny[1];
    a64_buf_init(&b, tiny, 1);
    a64_nop(&b);
    CHECK(a64_ok(&b));
    a64_nop(&b);
    CHECK(!a64_ok(&b));
    CHECK_EQ(b.overflow, 1);

    // Out-of-range immediate & misaligned offset error detection
    a64_buf_init(&b, code, 8);
    a64_add_imm(&b, 1, 0, 0, 0x1000u, 0);
    CHECK_EQ(b.error, 1);

    a64_buf_init(&b, code, 8);
    a64_ldr_uimm(&b, 3, 0, 1, 4); // 64-bit load requires 8-byte alignment
    CHECK_EQ(b.error, 1);
}

#if defined(__aarch64__) || defined(__arm64__)
static void *jit_alloc(size_t size) {
#if defined(__APPLE__)
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    return p == MAP_FAILED ? NULL : p;
}

static void jit_write_begin(void *p, size_t size) {
#if defined(__APPLE__)
    (void)p;
    (void)size;
    pthread_jit_write_protect_np(0);
#else
    (void)mprotect(p, size, PROT_READ | PROT_WRITE);
#endif
}

static void jit_write_end(void *p, size_t size) {
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(p, size);
#else
    (void)mprotect(p, size, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)p, (char *)p + size);
#endif
}

static uint64_t helper_mix(uint64_t a, uint64_t b) { return a * 131u + b + 7u; }

static void test_live_alu_and_loop(void) {
    size_t page = 4096;
    uint32_t *mem = jit_alloc(page);
    CHECK(mem != NULL);

    // Function 1: sum_{i=1..n} (i * i) + constant, exercising mov_imm64, loops, mul, add, cbz.
    jit_write_begin(mem, page);
    A64Buf b;
    a64_buf_init(&b, mem, page / 4);

    // x0 = n; x1 = acc = 0; x2 = i = 1
    a64_mov_imm64(&b, 1, 0);
    a64_mov_imm64(&b, 2, 1);
    size_t loop_top = a64_pos(&b);
    a64_cmp_reg(&b, 1, 2, 0); // cmp i, n
    A64Fixup exit_fx = a64_b_cond_placeholder(&b, A64_GT);
    a64_mul(&b, 1, 3, 2, 2);        // x3 = i * i
    a64_add_reg(&b, 1, 1, 1, 3);    // acc += i * i
    a64_add_imm(&b, 1, 2, 2, 1, 0); // i++
    a64_b_to(&b, loop_top);
    CHECK_EQ(a64_patch_fixup(&b, exit_fx, a64_pos(&b)), 0);
    a64_mov_imm64(&b, 4, UINT64_C(0x123456789abcdef0));
    a64_eor_reg(&b, 1, 0, 1, 4);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    uint64_t (*fn)(uint64_t) = (uint64_t (*)(uint64_t))(uintptr_t)mem;
    // sum_{i=1..10} i^2 = 385
    CHECK_EQ(fn(10), 385u ^ UINT64_C(0x123456789abcdef0));
    CHECK_EQ(fn(0), 0u ^ UINT64_C(0x123456789abcdef0));

    // Function 2: bit ops, div, csel, cset, extensions, and calling a C helper via BLR.
    jit_write_begin(mem, page);
    a64_buf_init(&b, mem, page / 4);
    a64_stp_pre(&b, A64_FP, A64_LR, A64_SP, -16);
    a64_mov_sp(&b, A64_FP, A64_SP);
    // x0 = a, x1 = b
    // x9 = udiv(a, b) + clz(a) + rev(b)
    a64_udiv(&b, 1, 9, 0, 1);
    a64_clz(&b, 1, 10, 0);
    a64_add_reg(&b, 1, 9, 9, 10);
    a64_rev(&b, 1, 10, 1);
    a64_add_reg(&b, 1, 9, 9, 10);
    // x0 = x9, x1 = (a > b ? 100 : 200)
    a64_cmp_reg(&b, 1, 0, 1);
    a64_mov_imm32(&b, 10, 100);
    a64_mov_imm32(&b, 11, 200);
    a64_csel(&b, 1, 1, 10, 11, A64_HI);
    a64_mov_reg(&b, 1, 0, 9);
    a64_mov_imm64(&b, 12, (uint64_t)(uintptr_t)&helper_mix);
    a64_blr(&b, 12);
    a64_ldp_post(&b, A64_FP, A64_LR, A64_SP, 16);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    uint64_t (*fn2)(uint64_t, uint64_t) = (uint64_t (*)(uint64_t, uint64_t))(uintptr_t)mem;
    uint64_t a = 1000u, bv = 7u;
    uint64_t expect9 = (a / bv) + (uint64_t)__builtin_clzll(a) + __builtin_bswap64(bv);
    CHECK_EQ(fn2(a, bv), helper_mix(expect9, 100u));

    // Function 3: memory loads/stores (uimm, signed, reg-offset) + scalar f64 arithmetic & fcvt.
    jit_write_begin(mem, page);
    a64_buf_init(&b, mem, page / 4);
    // void fn3(int64_t *ints, double *fps):
    //   ints[2] = ldrsb(ints, 0) + ldrsw(ints, 8)
    //   fps[2]  = sqrt(fps[0] * fps[1] + (double)ints[2])
    a64_ldrsb_uimm(&b, 1, 9, 0, 0);
    a64_ldrsw_uimm(&b, 10, 0, 8);
    a64_add_reg(&b, 1, 11, 9, 10);
    a64_str_uimm(&b, 3, 11, 0, 16);

    a64_ldr_fp_uimm(&b, 1, 0, 1, 0);
    a64_ldr_fp_uimm(&b, 1, 1, 1, 8);
    a64_fmul(&b, 1, 2, 0, 1);
    a64_scvtf(&b, 1, 1, 3, 11);
    a64_fadd(&b, 1, 2, 2, 3);
    a64_fsqrt(&b, 1, 2, 2);
    a64_str_fp_uimm(&b, 1, 2, 1, 16);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    void (*fn3)(int64_t *, double *) = (void (*)(int64_t *, double *))(uintptr_t)mem;
    int64_t ints[3] = {0};
    ((int8_t *)&ints[0])[0] = -5;
    ((int32_t *)&ints[1])[0] = 21;
    double fps[3] = {3.0, 3.0, 0.0};
    fn3(ints, fps);
    CHECK_EQ(ints[2], 16);
    CHECK(fabs(fps[2] - 5.0) < 1e-12); // sqrt(3*3 + 16) = 5.0

    munmap(mem, page);
}
#endif

int main(void) {
    test_encodings();
    test_fixups_and_errors();
#if defined(__aarch64__) || defined(__arm64__)
    test_live_alu_and_loop();
#endif
    return 0;
}

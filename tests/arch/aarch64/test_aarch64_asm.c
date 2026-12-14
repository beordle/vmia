// Tests for runtime/arch/emit/aarch64_asm.h:
//   1. Exact 32-bit instruction word encodings and fixup/range error checks (runs on every host).
//   2. Live JIT execution of dynamically emitted AArch64 functions on AArch64 hosts (macOS Apple
//      Silicon via MAP_JIT, Linux AArch64 via mmap/mprotect), covering integer ALU, bit ops,
//      shifts, extensions, multiply/divide, branches/labels, memory loads/stores, and scalar FP.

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
    uint32_t code[16];
    A64Buf b;
    a64_buf_init(&b, code, 16);

    A64Fixup f_cond = a64_b_cond_placeholder(&b, A64_EQ);
    A64Fixup f_tbz = a64_tbz_placeholder(&b, 3, 63); // tbz x3, #63, target
    a64_nop(&b);
    size_t target = a64_pos(&b);
    a64_ret(&b);
    CHECK_EQ(a64_patch_fixup(&b, f_cond, target), 0);
    CHECK_EQ(a64_patch_fixup(&b, f_tbz, target), 0);
    CHECK(a64_ok(&b));
    // b.eq +3 words: 0x54000060; tbz x3, #63, +2 words: 0xb6f80043
    CHECK_EQ(code[0], 0x54000060u);
    CHECK_EQ(code[1], 0xb6f80043u);

    // Out-of-range TBZ fixup (> +8191 words)
    CHECK_EQ(a64_patch_fixup(&b, f_tbz, f_tbz.word_idx + 9000), -1);
    CHECK_EQ(b.error, 1);

    // Overflow detection
    uint32_t tiny[1];
    a64_buf_init(&b, tiny, 1);
    a64_nop(&b);
    CHECK(a64_ok(&b));
    a64_nop(&b);
    CHECK(!a64_ok(&b));
    CHECK_EQ(b.overflow, 1);

    // Out-of-range immediate & misaligned offset error detection
    a64_buf_init(&b, code, 16);
    a64_add_imm(&b, 1, 0, 0, 0x1000u, 0);
    CHECK_EQ(b.error, 1);

    a64_buf_init(&b, code, 16);
    a64_ldr_uimm(&b, 3, 0, 1, 4); // 64-bit load requires 8-byte alignment
    CHECK_EQ(b.error, 1);

    a64_buf_init(&b, code, 16);
    a64_stp(&b, 0, 1, A64_SP, 512); // max signed offset for pair64 is +504
    CHECK_EQ(b.error, 1);

    a64_buf_init(&b, code, 16);
    a64_ldr_fp_uimm(&b, 1, 0, 1, 4); // f64 load requires 8-byte alignment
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

    // 1. Loop + mov_imm64 + mul + add + eor
    jit_write_begin(mem, page);
    A64Buf b;
    a64_buf_init(&b, mem, page / 4);
    a64_mov_imm64(&b, 1, 0);
    a64_mov_imm64(&b, 2, 1);
    size_t loop_top = a64_pos(&b);
    a64_cmp_reg(&b, 1, 2, 0);
    A64Fixup exit_fx = a64_b_cond_placeholder(&b, A64_GT);
    a64_mul(&b, 1, 3, 2, 2);
    a64_add_reg(&b, 1, 1, 1, 3);
    a64_add_imm(&b, 1, 2, 2, 1, 0);
    a64_b_to(&b, loop_top);
    CHECK_EQ(a64_patch_fixup(&b, exit_fx, a64_pos(&b)), 0);
    a64_mov_imm64(&b, 4, UINT64_C(0x123456789abcdef0));
    a64_eor_reg(&b, 1, 0, 1, 4);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    uint64_t (*fn)(uint64_t) = (uint64_t (*)(uint64_t))(uintptr_t)mem;
    CHECK_EQ(fn(10), 385u ^ UINT64_C(0x123456789abcdef0));
    CHECK_EQ(fn(0), 0u ^ UINT64_C(0x123456789abcdef0));

    // 2. Signed/unsigned mul/div/madd/msub/smulh/umulh/neg + mov_imm edge cases
    jit_write_begin(mem, page);
    a64_buf_init(&b, mem, page / 4);
    // void fn_muldiv(int64_t a, int64_t b, int64_t *out)
    a64_sdiv(&b, 1, 9, 0, 1);           // out[0] = a / b (signed)
    a64_msub(&b, 1, 10, 9, 1, 0);       // out[1] = a - (a / b) * b = a % b
    a64_madd(&b, 1, 11, 0, 1, 9);       // out[2] = a * b + (a / b)
    a64_smulh(&b, 12, 0, 1);            // out[3] = smulh(a, b)
    a64_umulh(&b, 13, 0, 1);            // out[4] = umulh(a, b)
    a64_neg(&b, 1, 14, 0);              // out[5] = -a
    a64_mov_imm64(&b, 15, ~UINT64_C(0x42)); // movn path
    a64_mov_imm32(&b, 16, 0x12340000u);     // hi-only movz path
    a64_str_uimm(&b, 3, 9, 2, 0);
    a64_str_uimm(&b, 3, 10, 2, 8);
    a64_str_uimm(&b, 3, 11, 2, 16);
    a64_str_uimm(&b, 3, 12, 2, 24);
    a64_str_uimm(&b, 3, 13, 2, 32);
    a64_str_uimm(&b, 3, 14, 2, 40);
    a64_str_uimm(&b, 3, 15, 2, 48);
    a64_str_uimm(&b, 3, 16, 2, 56);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    void (*fn_muldiv)(int64_t, int64_t, int64_t *) =
        (void (*)(int64_t, int64_t, int64_t *))(uintptr_t)mem;
    int64_t md_out[8] = {0};
    int64_t sa = -INT64_C(0x100000007), sb = 13;
    fn_muldiv(sa, sb, md_out);
    CHECK_EQ(md_out[0], sa / sb);
    CHECK_EQ(md_out[1], sa % sb);
    CHECK_EQ(md_out[2], sa * sb + (sa / sb));
    CHECK_EQ(md_out[3], (int64_t)(((__int128)sa * (__int128)sb) >> 64));
    CHECK_EQ((uint64_t)md_out[4],
             (uint64_t)(((unsigned __int128)(uint64_t)sa * (unsigned __int128)(uint64_t)sb) >> 64));
    CHECK_EQ(md_out[5], -sa);
    CHECK_EQ((uint64_t)md_out[6], ~UINT64_C(0x42));
    CHECK_EQ((uint64_t)md_out[7], UINT64_C(0x12340000));

    // 3. Bitwise, shifts (reg + imm), extensions, rbit/rev16/rev, BLR helper call
    jit_write_begin(mem, page);
    a64_buf_init(&b, mem, page / 4);
    a64_stp_pre(&b, A64_FP, A64_LR, A64_SP, -16);
    a64_mov_sp(&b, A64_FP, A64_SP);
    // x0 = a, x1 = b
    a64_udiv(&b, 1, 9, 0, 1);
    a64_clz(&b, 1, 10, 0);
    a64_add_reg(&b, 1, 9, 9, 10);
    a64_rev(&b, 1, 10, 1);
    a64_add_reg(&b, 1, 9, 9, 10);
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

    munmap(mem, page);
}

static void test_live_bits_shifts_and_branches(void) {
    size_t page = 4096;
    uint32_t *mem = jit_alloc(page);
    CHECK(mem != NULL);

    // 1. Shifts (imm & var), bitwise (and/bic/orr/orn/mvn), extensions, rbit/rev16/rev32
    // Save/restore callee-saved x19-x24 via stp/ldp.
    jit_write_begin(mem, page);
    A64Buf b;
    a64_buf_init(&b, mem, page / 4);
    a64_stp_pre(&b, 19, 20, A64_SP, -48);
    a64_stp(&b, 21, 22, A64_SP, 16);
    a64_stp(&b, 23, 24, A64_SP, 32);
    a64_lsl_imm(&b, 1, 9, 0, 5);
    a64_lsr_imm(&b, 1, 10, 0, 3);
    a64_asr_imm(&b, 1, 11, 0, 4);
    a64_lslv(&b, 1, 12, 0, 1);
    a64_lsrv(&b, 1, 13, 0, 1);
    a64_asrv(&b, 1, 14, 0, 1);
    a64_rorv(&b, 1, 15, 0, 1);
    a64_bic_reg(&b, 1, 16, 0, 1);
    a64_mvn_reg(&b, 1, 17, 0);
    a64_sxtb(&b, 1, 18, 0);
    a64_sxth(&b, 1, 19, 0);
    a64_sxtw(&b, 20, 0);
    a64_uxtb(&b, 21, 0);
    a64_uxth(&b, 22, 0);
    a64_rev16(&b, 0, 23, 0);
    a64_rbit(&b, 0, 24, 0);
    a64_str_uimm(&b, 3, 9, 2, 0);
    a64_str_uimm(&b, 3, 10, 2, 8);
    a64_str_uimm(&b, 3, 11, 2, 16);
    a64_str_uimm(&b, 3, 12, 2, 24);
    a64_str_uimm(&b, 3, 13, 2, 32);
    a64_str_uimm(&b, 3, 14, 2, 40);
    a64_str_uimm(&b, 3, 15, 2, 48);
    a64_str_uimm(&b, 3, 16, 2, 56);
    a64_str_uimm(&b, 3, 17, 2, 64);
    a64_str_uimm(&b, 3, 18, 2, 72);
    a64_str_uimm(&b, 3, 19, 2, 80);
    a64_str_uimm(&b, 3, 20, 2, 88);
    a64_str_uimm(&b, 3, 21, 2, 96);
    a64_str_uimm(&b, 3, 22, 2, 104);
    a64_str_uimm(&b, 3, 23, 2, 112);
    a64_str_uimm(&b, 3, 24, 2, 120);
    a64_ldp(&b, 23, 24, A64_SP, 32);
    a64_ldp(&b, 21, 22, A64_SP, 16);
    a64_ldp_post(&b, 19, 20, A64_SP, 48);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    void (*fn_bits)(uint64_t, uint64_t, uint64_t *) =
        (void (*)(uint64_t, uint64_t, uint64_t *))(uintptr_t)mem;
    uint64_t x = UINT64_C(0x8000000080018085), s = 7;
    uint64_t out[16] = {0};
    fn_bits(x, s, out);
    CHECK_EQ(out[0], x << 5);
    CHECK_EQ(out[1], x >> 3);
    CHECK_EQ((int64_t)out[2], ((int64_t)x) >> 4);
    CHECK_EQ(out[3], x << s);
    CHECK_EQ(out[4], x >> s);
    CHECK_EQ((int64_t)out[5], ((int64_t)x) >> s);
    CHECK_EQ(out[6], (x >> s) | (x << (64 - s)));
    CHECK_EQ(out[7], x & ~s);
    CHECK_EQ(out[8], ~x);
    CHECK_EQ((int64_t)out[9], (int64_t)(int8_t)(x & 0xffu));
    CHECK_EQ((int64_t)out[10], (int64_t)(int16_t)(x & 0xffffu));
    CHECK_EQ((int64_t)out[11], (int64_t)(int32_t)(x & 0xffffffffu));
    CHECK_EQ(out[12], x & 0xffu);
    CHECK_EQ(out[13], x & 0xffffu);
    CHECK_EQ(out[14], UINT64_C(0x01808580)); // rev16 of 0x80018085
    CHECK_EQ(out[15], UINT64_C(0xa1018001)); // rbit32 of 0x80018085

    // 2. CBZ / CBNZ / TBZ / TBNZ / CSET / internal BL
    jit_write_begin(mem, page);
    a64_buf_init(&b, mem, page / 4);
    // uint64_t fn_br(int64_t v):
    //   if (v == 0) return 1000;
    //   if (v < 0)  return sub_add1(2000); // via TBNZ bit 63 + BL
    //   return (v > 10) ? 1 : 0;           // via CMP_IMM + CSET
    A64Fixup f_zero = a64_cbz_placeholder(&b, 1, 0);
    A64Fixup f_neg = a64_tbnz_placeholder(&b, 0, 63);
    a64_cmp_imm(&b, 1, 0, 10);
    a64_cset(&b, 1, 0, A64_GT);
    a64_ret(&b);

    size_t lbl_zero = a64_pos(&b);
    a64_mov_imm32(&b, 0, 1000);
    a64_ret(&b);

    size_t lbl_neg = a64_pos(&b);
    a64_stp_pre(&b, A64_FP, A64_LR, A64_SP, -16);
    a64_mov_imm32(&b, 0, 2000);
    A64Fixup f_call = a64_bl_placeholder(&b);
    a64_ldp_post(&b, A64_FP, A64_LR, A64_SP, 16);
    a64_ret(&b);

    size_t lbl_sub = a64_pos(&b);
    a64_add_imm(&b, 1, 0, 0, 1, 0);
    a64_ret(&b);

    CHECK_EQ(a64_patch_fixup(&b, f_zero, lbl_zero), 0);
    CHECK_EQ(a64_patch_fixup(&b, f_neg, lbl_neg), 0);
    CHECK_EQ(a64_patch_fixup(&b, f_call, lbl_sub), 0);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    uint64_t (*fn_br)(int64_t) = (uint64_t (*)(int64_t))(uintptr_t)mem;
    CHECK_EQ(fn_br(0), 1000u);
    CHECK_EQ(fn_br(-5), 2001u);
    CHECK_EQ(fn_br(10), 0u);
    CHECK_EQ(fn_br(11), 1u);

    munmap(mem, page);
}

static void test_live_mem_and_fp(void) {
    size_t page = 4096;
    uint32_t *mem = jit_alloc(page);
    CHECK(mem != NULL);

    // 1. Loads & stores: uimm (8/16/32/64), signed (ldrsb/ldrsh/ldrsw), register-offset (ldr_reg/str_reg)
    jit_write_begin(mem, page);
    A64Buf b;
    a64_buf_init(&b, mem, page / 4);
    // void fn_mem(uint8_t *buf, uint64_t idx, int64_t *out)
    a64_ldrsb_uimm(&b, 1, 9, 0, 0);
    a64_ldrsh_uimm(&b, 1, 10, 0, 2);
    a64_ldrsw_uimm(&b, 11, 0, 4);
    a64_ldr_reg(&b, 0, 12, 0, 1);  // ldrb w12, [buf, idx]
    a64_add_imm(&b, 1, 13, 12, 5, 0);
    a64_str_reg(&b, 0, 13, 0, 1);  // strb w13, [buf, idx]
    a64_str_uimm(&b, 3, 9, 2, 0);
    a64_str_uimm(&b, 3, 10, 2, 8);
    a64_str_uimm(&b, 3, 11, 2, 16);
    a64_str_uimm(&b, 3, 12, 2, 24);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    void (*fn_mem)(uint8_t *, uint64_t, int64_t *) =
        (void (*)(uint8_t *, uint64_t, int64_t *))(uintptr_t)mem;
    uint8_t buf[16] = {0};
    buf[0] = (uint8_t)(int8_t)-7;
    int16_t v16 = -300;
    memcpy(buf + 2, &v16, sizeof(v16));
    int32_t v32 = -100000;
    memcpy(buf + 4, &v32, sizeof(v32));
    buf[11] = 40;
    int64_t mout[4] = {0};
    fn_mem(buf, 11, mout);
    CHECK_EQ(mout[0], -7);
    CHECK_EQ(mout[1], -300);
    CHECK_EQ(mout[2], -100000);
    CHECK_EQ(mout[3], 40);
    CHECK_EQ(buf[11], 45);

    // 2. Scalar f64 & f32 ops: fadd/fsub/fmul/fdiv/fsqrt/fabs/fneg/fcmp/fcvt/scvtf/ucvtf/fcvtzs/fcvtzu/fmov
    jit_write_begin(mem, page);
    a64_buf_init(&b, mem, page / 4);
    // void fn_fp(const double *in, double *dout, int64_t *iout)
    a64_ldr_fp_uimm(&b, 1, 0, 0, 0);   // d0 = in[0] (-9.0)
    a64_ldr_fp_uimm(&b, 1, 1, 0, 8);   // d1 = in[1] (4.0)
    a64_fabs(&b, 1, 2, 0);             // d2 = 9.0
    a64_fsqrt(&b, 1, 3, 2);            // d3 = 3.0
    a64_fsub(&b, 1, 4, 1, 3);          // d4 = 1.0
    a64_fdiv(&b, 1, 5, 2, 1);          // d5 = 2.25
    a64_fneg(&b, 1, 6, 5);             // d6 = -2.25
    a64_fcvt_d_to_s(&b, 7, 5);         // s7 = (float)2.25
    a64_fcvt_s_to_d(&b, 7, 7);         // d7 = (double)(float)2.25
    a64_str_fp_uimm(&b, 1, 3, 1, 0);   // dout[0] = 3.0
    a64_str_fp_uimm(&b, 1, 4, 1, 8);   // dout[1] = 1.0
    a64_str_fp_uimm(&b, 1, 6, 1, 16);  // dout[2] = -2.25
    a64_str_fp_uimm(&b, 1, 7, 1, 24);  // dout[3] = 2.25

    a64_fcvtzs(&b, 1, 1, 9, 6);        // iout[0] = (int64_t)(-2.25) = -2
    a64_fcvtzu(&b, 1, 1, 10, 5);       // iout[1] = (uint64_t)(2.25) = 2
    a64_fcmp(&b, 1, 0, 1);             // -9.0 < 4.0
    a64_cset(&b, 1, 11, A64_LT);       // iout[2] = 1
    a64_fmov_to_gpr(&b, 1, 12, 1);     // iout[3] = bits(4.0)
    a64_fmov_to_fp(&b, 1, 16, 12);     // d16 = 4.0 (caller-saved)
    a64_ucvtf(&b, 1, 1, 17, 10);       // d17 = (double)2u (caller-saved)
    a64_fmul(&b, 1, 16, 16, 17);       // d16 = 8.0
    a64_str_fp_uimm(&b, 1, 16, 1, 32); // dout[4] = 8.0
    a64_str_uimm(&b, 3, 9, 2, 0);
    a64_str_uimm(&b, 3, 10, 2, 8);
    a64_str_uimm(&b, 3, 11, 2, 16);
    a64_str_uimm(&b, 3, 12, 2, 24);
    a64_ret(&b);
    CHECK(a64_ok(&b));
    jit_write_end(mem, page);

    void (*fn_fp)(const double *, double *, int64_t *) =
        (void (*)(const double *, double *, int64_t *))(uintptr_t)mem;
    double fin[2] = {-9.0, 4.0};
    double dout[5] = {0};
    int64_t iout[4] = {0};
    fn_fp(fin, dout, iout);
    CHECK(fabs(dout[0] - 3.0) < 1e-12);
    CHECK(fabs(dout[1] - 1.0) < 1e-12);
    CHECK(fabs(dout[2] - (-2.25)) < 1e-12);
    CHECK(fabs(dout[3] - 2.25) < 1e-12);
    CHECK(fabs(dout[4] - 8.0) < 1e-12);
    CHECK_EQ(iout[0], -2);
    CHECK_EQ(iout[1], 2);
    CHECK_EQ(iout[2], 1);
    uint64_t bits4 = 0;
    memcpy(&bits4, &fin[1], sizeof(bits4));
    CHECK_EQ((uint64_t)iout[3], bits4);

    munmap(mem, page);
}
#endif

int main(void) {
    test_encodings();
    test_fixups_and_errors();
#if defined(__aarch64__) || defined(__arm64__)
    test_live_alu_and_loop();
    test_live_bits_shifts_and_branches();
    test_live_mem_and_fp();
#endif
    return check_result();
}

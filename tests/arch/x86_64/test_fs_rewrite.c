// The translator's rewrite of fs: memory operands (runtime/arch/x86_64/shadow_emit.c), for every
// encoding: legacy with and without REX, two- and three-byte VEX, XOP and EVEX, and the decoding
// those depend on.
//
// Each case translates one or a few guest instructions and checks the bytes of the rewritten
// instruction, which works on any x86-64 host. When the host has the instructions' extensions, it
// also runs the translation, with the GS base pointing to a thread block as the engines set it up,
// and compares registers and memory with what the guest instruction does.

#include "block_harness.h"
#include "arch/x86_64/insn_policy.h"

// mov rax, fs:[rbx + r12*2 + 0x10]: REX's X bit names the index, which stays in the instruction.
static void test_legacy_rex_index(void) {
    reset();
    test_regs_in.gpr[RBX] = 0x100;
    test_regs_in.gpr[R12] = 0x20;
    if (translate_and_run(BYTES(0x64, 0x4a, 0x8b, 0x44, 0x63, 0x10), GUEST_RIP,
                          BYTES(0x4b, 0x8b, 0x44, 0x63, 0x10), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], fs_u64(0x150));
        check_others_kept(1u << RAX);
    }
}

// andn r11, rax, fs:[r9 + r10*4 + 8]: VEX's R, X and B name r11, r10 and r9. Taking them from an
// absent REX addressed [rcx + rdx*4 + 8] and picked r11, the destination, as the scratch register.
static void test_vex_extension_bits(void) {
    reset();
    test_regs_in.gpr[R9] = 0x200;
    test_regs_in.gpr[R10] = 0x10;
    if (translate_and_run(BYTES(0x64, 0xc4, 0x02, 0xf8, 0xf2, 0x5c, 0x91, 0x08), GUEST_RIP,
                          BYTES(0xc4, 0x02, 0xf8, 0xf2, 0x5c, 0x90, 0x08), __builtin_cpu_supports("bmi"))) {
        CHECK_EQ(test_regs_out.gpr[R11], ~test_regs_in.gpr[RAX] & fs_u64(0x248));
        check_others_kept(1u << R11);
    }
}

// shlx rax, fs:[rbx], r11: vvvv names r11, the shift count, which the scratch register must not be.
static void test_vex_vvvv_kept(void) {
    reset();
    test_regs_in.gpr[RBX] = 0x40;
    test_regs_in.gpr[R11] = 5;
    if (translate_and_run(BYTES(0x64, 0xc4, 0xe2, 0xa1, 0xf7, 0x03), GUEST_RIP,
                          BYTES(0xc4, 0xc2, 0xa1, 0xf7, 0x02), __builtin_cpu_supports("bmi2"))) {
        CHECK_EQ(test_regs_out.gpr[RAX], fs_u64(0x40) << 5);
        check_others_kept(1u << RAX);
    }
}

// vmovdqu xmm9, fs:[rcx + 0x30] (two-byte VEX, which has R but no B: the scratch is rax to rdi),
// then vmovdqu xmm10, fs:[r13 + r14*2 - 8] (three-byte VEX with R, X and B).
static void test_vex_vector_loads(void) {
    reset();
    test_regs_in.gpr[RCX] = 0x30;
    if (translate_and_run(BYTES(0x64, 0xc5, 0x7a, 0x6f, 0x49, 0x30), GUEST_RIP,
                          BYTES(0xc5, 0x7a, 0x6f, 0x4e, 0x30), __builtin_cpu_supports("avx"))) {
        CHECK(memcmp(test_regs_out.xmm[9], fs_area + 0x60, 16) == 0);
        check_others_kept(0);
    }
    reset();
    test_regs_in.gpr[R13] = 0x108;
    test_regs_in.gpr[R14] = 0x40;
    if (translate_and_run(BYTES(0x64, 0xc4, 0x01, 0x7a, 0x6f, 0x54, 0x75, 0xf8), GUEST_RIP,
                          BYTES(0xc4, 0x01, 0x7a, 0x6f, 0x54, 0x73, 0xf8), __builtin_cpu_supports("avx"))) {
        CHECK(memcmp(test_regs_out.xmm[10], fs_area + 0x180, 16) == 0);
        check_others_kept(0);
    }
}

static void set_dwords(uint64_t xmm[2], uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    xmm[0] = a | (uint64_t)b << 32;
    xmm[1] = c | (uint64_t)d << 32;
}

static void check_gathered(const uint64_t xmm[2], size_t base, const uint32_t index[4]) {
    for (unsigned i = 0; i < 4; ++i) CHECK_EQ((uint32_t)(xmm[i / 2] >> (i % 2 * 32)), fs_u32(base + 4 * index[i]));
}

// vpgatherdd xmm1, fs:[r9 + xmm10*4], xmm3: the index is a vector register (VSIB), which stays.
static void test_vex_gather(void) {
    static const uint32_t index[4] = {3, 0, 7, 1};
    reset();
    test_regs_in.gpr[R9] = 0x300;
    set_dwords(test_regs_in.xmm[10], index[0], index[1], index[2], index[3]);
    set_dwords(test_regs_in.xmm[3], ~0u, ~0u, ~0u, ~0u);
    if (translate_and_run(BYTES(0x64, 0xc4, 0x82, 0x61, 0x90, 0x0c, 0x91), GUEST_RIP,
                          BYTES(0xc4, 0x82, 0x61, 0x90, 0x0c, 0x93), __builtin_cpu_supports("avx2"))) {
        check_gathered(test_regs_out.xmm[1], 0x300, index);
        check_others_kept(0);
    }
}

static int has_avx512vl(void) {
    return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512vl");
}

// EVEX: vmovdqu32 xmm17, fs:[r9 + r10*2 + 0x40], whose disp8 of 4 the CPU scales by 16, then
// vmovdqa64 xmm1, xmm17 to see the result. The disp8 stays as it is.
static void test_evex_load(void) {
    reset();
    test_regs_in.gpr[R9] = 0x100;
    test_regs_in.gpr[R10] = 0x18;
    if (translate_and_run(BYTES(0x64, 0x62, 0x81, 0x7e, 0x08, 0x6f, 0x4c, 0x51, 0x04,
                                0x62, 0xb1, 0xfd, 0x08, 0x6f, 0xc9), GUEST_RIP,
                          BYTES(0x62, 0x81, 0x7e, 0x08, 0x6f, 0x4c, 0x53, 0x04), has_avx512vl())) {
        CHECK(memcmp(test_regs_out.xmm[1], fs_area + 0x170, 16) == 0);
        check_others_kept(0);
    }
}

// EVEX without a base: vmovdqu32 xmm17, fs:[rax*8 + 0x40] gets the scratch register as its base
// (B changes) and keeps its disp32, which EVEX does not scale.
static void test_evex_no_base(void) {
    reset();
    test_regs_in.gpr[RAX] = 2;
    if (translate_and_run(BYTES(0x64, 0x62, 0xe1, 0x7e, 0x08, 0x6f, 0x0c, 0xc5, 0x40, 0x00, 0x00, 0x00,
                                0x62, 0xb1, 0xfd, 0x08, 0x6f, 0xc9), GUEST_RIP,
                          BYTES(0x62, 0xc1, 0x7e, 0x08, 0x6f, 0x8c, 0xc3, 0x40, 0x00, 0x00, 0x00), has_avx512vl())) {
        CHECK(memcmp(test_regs_out.xmm[1], fs_area + 0x50, 16) == 0);
        check_others_kept(0);
    }
}

// EVEX store without a SIB: vmovdqu64 fs:[r8 + 0x80], xmm4 (disp8 8, scaled by 16).
static void test_evex_store(void) {
    reset();
    test_regs_in.gpr[R8] = 0x10;
    if (translate_and_run(BYTES(0x64, 0x62, 0xd1, 0xfe, 0x08, 0x7f, 0x60, 0x08), GUEST_RIP,
                          BYTES(0x62, 0xd1, 0xfe, 0x08, 0x7f, 0x63, 0x08), has_avx512vl())) {
        CHECK(memcmp(fs_area + 0x90, test_regs_in.xmm[4], 16) == 0);
        check_others_kept(0);
    }
}

// EVEX gather: kxnorw k1, k1, k1, then vpgatherdd xmm1{k1}, fs:[r9 + xmm2*4 + 0x10] (disp8 4,
// scaled by the element size).
static void test_evex_gather(void) {
    static const uint32_t index[4] = {2, 5, 0, 9};
    reset();
    test_regs_in.gpr[R9] = 0x200;
    set_dwords(test_regs_in.xmm[2], index[0], index[1], index[2], index[3]);
    if (translate_and_run(BYTES(0xc5, 0xf4, 0x46, 0xc9,
                                0x64, 0x62, 0xd2, 0x7d, 0x09, 0x90, 0x4c, 0x91, 0x04), GUEST_RIP,
                          BYTES(0x62, 0xd2, 0x7d, 0x09, 0x90, 0x4c, 0x93, 0x04), has_avx512vl())) {
        check_gathered(test_regs_out.xmm[1], 0x210, index);
        check_others_kept(0);
    }
}

// shl dword fs:[rax], cl, and cmpxchg8b fs:[rsi + rdi]: instructions that use rcx, or rax to rdx,
// implicitly. The scratch register is none of those.
static void test_implicit_registers(void) {
    reset();
    test_regs_in.gpr[RAX] = 0x80;
    test_regs_in.gpr[RCX] = 3;
    uint32_t before = fs_u32(0x80);
    if (translate_and_run(BYTES(0x64, 0xd3, 0x20), GUEST_RIP, BYTES(0xd3, 0x26), 1)) {
        CHECK_EQ(fs_u32(0x80), before << 3);
        check_others_kept(0);
    }
    reset();
    test_regs_in.gpr[RSI] = 0x100;
    test_regs_in.gpr[RDI] = 0x20;
    test_regs_in.gpr[RAX] = fs_u32(0x120);
    test_regs_in.gpr[RDX] = fs_u32(0x124);
    test_regs_in.gpr[RBX] = 0x89abcdef;
    test_regs_in.gpr[RCX] = 0x01234567;
    if (translate_and_run(BYTES(0x64, 0x0f, 0xc7, 0x0c, 0x3e), GUEST_RIP, BYTES(0x0f, 0xc7, 0x4c, 0x3d, 0x00), 1)) {
        CHECK_EQ(fs_u64(0x120), 0x0123456789abcdefull);
        check_others_kept(0);
    }
}

// mov eax, fs:[rip + 0x100]: the address is fs base + the guest's RIP-relative address.
static void test_rip_relative(void) {
    reset();
    state.fs_base = (uint64_t)(uintptr_t)fs_area - (GUEST_RIP + 7 + 0x100) + 0x40;
    if (translate_and_run(BYTES(0x64, 0x8b, 0x05, 0x00, 0x01, 0x00, 0x00), GUEST_RIP, BYTES(0x8b, 0x06), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], fs_u32(0x40));
        check_others_kept(1u << RAX);
    }
}

// A REX byte before the fs prefix is not right before the opcode, so the CPU ignores it: the
// instruction is mov eax, fs:[rbx], not two instructions, and not mov rax.
static void test_ignored_rex(void) {
    reset();
    test_regs_in.gpr[RBX] = 0x40;
    if (translate_and_run(BYTES(0x48, 0x64, 0x8b, 0x03), GUEST_RIP, BYTES(0x8b, 0x06), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], fs_u32(0x40));
        check_others_kept(1u << RAX);
    }
}

// A REX among the prefixes the translator drops (here before es:) goes with them: the CPU ignores
// it there, and kept, it would be the instruction's. mov eax, 1, not mov rax, imm64 (which would
// need 4 bytes more than the guest's instruction has: the block did not translate at all). With a
// REX after it, both are ignored (a REX followed by another REX is not right before the opcode).
static void test_rex_before_dropped_prefix(void) {
    reset();
    test_regs_in.gpr[RAX] = 0x1234567890abcdefu;
    if (translate_and_run(BYTES(0x64, 0x48, 0x26, 0xb8, 0x01, 0x00, 0x00, 0x00), GUEST_RIP,
                          BYTES(0x64, 0xb8, 0x01, 0x00, 0x00, 0x00), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], 1);
        check_others_kept(1u << RAX);
    }
    reset();
    if (translate_and_run(BYTES(0x64, 0x43, 0x4d, 0x26, 0xb8, 0x01, 0x00, 0x00, 0x00), GUEST_RIP,
                          BYTES(0x64, 0xb8, 0x01, 0x00, 0x00, 0x00), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], 1);
        check_others_kept(1u << RAX);
    }
}

// INT3 is copied with its prefixes, segment overrides too: the engine finds where its trap is
// reported (after it) only past a copy as long as the guest's (tests/linux/int_gates.c). A block
// that starts with an instruction longer than 15 bytes, or one the bytes there are end before
// (tests/linux/insn_fetch.c), is a trap to the engine (X86_SYSTEM_FETCH), not the translator's ud2.
static void test_int3_and_too_long(void) {
    static const unsigned char int3[] = {0x64, 0x65, 0x2e, 0xcc};
    X86TranslateResult result;
    unsigned char *entry = translate(int3, sizeof int3, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (entry) {
        CHECK(memcmp(entry, int3, sizeof int3) == 0);
        free(result.code);
    }
    unsigned char long_insn[17];
    memset(long_insn, 0x66, 15);
    long_insn[15] = 0xcc;
    long_insn[16] = 0x90;
    entry = translate(long_insn, sizeof long_insn, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (entry) {
        CHECK(!(entry[0] == 0x0f && entry[1] == 0x0b));
        CHECK_EQ(result.guest_bytes, 15);
        free(result.code);
    }
    static const unsigned char cut[] = {0x48, 0xb8, 0x11, 0x22}; // mov rax, imm64: 6 bytes short
    entry = translate(cut, sizeof cut, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (entry) {
        CHECK(!(entry[0] == 0x0f && entry[1] == 0x0b));
        CHECK_EQ(result.guest_bytes, sizeof cut);
        free(result.code);
    }
}

// An fs prefix on an instruction without a memory operand does nothing.
static void test_no_memory_operand(void) {
    reset();
    if (translate_and_run(BYTES(0x64, 0x48, 0x89, 0xc3), GUEST_RIP, BYTES(0x64, 0x48, 0x89, 0xc3), 1)) {
        CHECK_EQ(test_regs_out.gpr[RBX], test_regs_in.gpr[RAX]);
        check_others_kept(1u << RBX);
    }
}

// Instructions that do not translate: the block is a ud2, which raises SIGILL in the guest.
static void check_rejected(const unsigned char *insn, size_t len) {
    X86TranslateResult result;
    unsigned char *entry = translate(insn, len, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (!entry) return;
    CHECK(entry[0] == 0x0f && entry[1] == 0x0b);
    free(result.code);
}

static void test_rejected(void) {
    check_rejected(BYTES(0x64, 0x66, 0x0f, 0xf7, 0xc1));                                     // maskmovdqu, fs:[rdi]
    check_rejected(BYTES(0x48, 0xc5, 0xf8, 0x77));                                           // REX, then VEX: #UD
    check_rejected(BYTES(0x41, 0x62, 0xf1, 0x7e, 0x08, 0x7a, 0xca));                         // REX, then EVEX: #UD
}

// A 32-bit address size (67) with fs: the offset, eax + 0x20 here, is cut to 32 bits (the base's
// high half and the carry out of bit 31 dropped), then the fs base added whole: mov rax, fs:[eax +
// 0x20] with eax 0xfffffff0 reads fs:[0x10]. The instruction runs on [r11] (with REX, else [rsi]),
// which holds both.
static void test_address_size(void) {
    reset();
    test_regs_in.gpr[RAX] = 0xdeadbeeffffffff0u;
    if (translate_and_run(BYTES(0x64, 0x67, 0x48, 0x8b, 0x40, 0x20), GUEST_RIP, BYTES(0x49, 0x8b, 0x03), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], fs_u64(0x10));
        check_others_kept(1u << RAX);
    }
    // mov edx, fs:[eax + ecx*4]: the index is part of the 32-bit offset too.
    reset();
    test_regs_in.gpr[RAX] = 0x1111111100000010u;
    test_regs_in.gpr[RCX] = 0x2222222200000004u;
    if (translate_and_run(BYTES(0x64, 0x67, 0x8b, 0x14, 0x88), GUEST_RIP, BYTES(0x8b, 0x16), 1)) {
        CHECK_EQ(test_regs_out.gpr[RDX], fs_u32(0x20));
        check_others_kept(1u << RDX);
    }
}

// MOV moffs, the string instructions, XLAT, INS and OUTS with fs: or gs: in 64-bit code have no
// ModRM operand to rewrite: they are the engine's (X86_SYSTEM_SEGMENT_STRING). 32-bit code's fs:
// string instructions are still refused, and its fs: moffs is lowered to a ModRM operand.
static void test_segment_strings(void) {
    static const struct { unsigned char bytes[12]; size_t len; } cases[] = {
        {{0x64, 0xa4}, 2},                                         // movsb, fs:[rsi]
        {{0x64, 0x48, 0xa1, 0x28, 0, 0, 0, 0, 0, 0, 0}, 11},        // movabs rax, fs:[0x28]
        {{0x65, 0x67, 0x48, 0xa1, 0x30, 0, 0, 0}, 8},               // mov rax, gs:[0x30] (moffs32)
        {{0xf3, 0x65, 0x67, 0x48, 0xad}, 5},                        // rep lodsq, gs:[esi]
        {{0x65, 0xd7}, 2},                                          // xlat, gs:[rbx + al]
        {{0x64, 0x6e}, 2},                                          // outsb, fs:[rsi]
    };
    X86Decoded d;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        CHECK_EQ(x86_decode(cases[i].bytes, cases[i].len, &d), 0);
        CHECK_EQ(d.len, cases[i].len);
        CHECK_EQ(x86_insn_system(&d), X86_SYSTEM_SEGMENT_STRING);
        X86TranslateResult result;
        unsigned char *entry = translate(cases[i].bytes, cases[i].len, GUEST_RIP, &result);
        CHECK(entry != NULL);
        if (!entry) continue;
        CHECK(!(entry[0] == 0x0f && entry[1] == 0x0b)); // not refused: a trap to the engine
        free(result.code);
    }
    static const unsigned char movsb[] = {0x64, 0xa4}, teb[] = {0x64, 0xa1, 0x18, 0, 0, 0};
    CHECK(x86_decode_compat(movsb, sizeof movsb, &d) != 0);
    CHECK_EQ(x86_decode_compat(teb, sizeof teb, &d), 0);
    CHECK_EQ(x86_insn_system(&d), X86_SYSTEM_NONE);
}

// Bytes the translator only has to copy, as one instruction each: XOP (8F with a map of 8 or
// more, not POP, for a guest of AMD's), and EVEX 0F 7A, which has a ModRM. Followed by a nop, they
// translate whole.
static void check_copied(const unsigned char *insns, size_t len) {
    X86TranslateResult result;
    unsigned char *entry = translate(insns, len, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (!entry) return;
    CHECK_EQ(result.guest_bytes, len);
    CHECK(memcmp(entry, insns, len) == 0);
    CHECK_EQ(entry[len], 0xe9);
    free(result.code);
}

// Bytes an Intel CPU refuses as the block's first instruction: ud2, of the guest's one.
static void check_refused(const unsigned char *insns, size_t len) {
    X86TranslateResult result;
    unsigned char *entry = translate(insns, len, GUEST_RIP, &result);
    CHECK(entry != NULL);
    if (!entry) return;
    CHECK(entry[0] == 0x0f && entry[1] == 0x0b);
    free(result.code);
}

static void test_decoded_lengths(void) {
    test_vendor_amd = 1;
    check_copied(BYTES(0x8f, 0xe8, 0x78, 0xc0, 0xca, 0xc3, 0x90));       // vprotb xmm1, xmm2, 0xc3
    test_vendor_amd = 0;
    check_refused(BYTES(0x8f, 0xe8, 0x78, 0xc0, 0xca, 0xc3, 0x90));      // pop r/m /5 on Intel's CPUs
    check_copied(BYTES(0x62, 0xf1, 0x7e, 0x08, 0x7a, 0xca, 0x90));       // vcvtudq2pd xmm1, xmm2
}

// Byte checks only: no host this runs on needs to have XOP or 3DNow!.
// vpcmov xmm1, xmm2, fs:[rbx + r10*2 + 0x10], xmm4 for a guest of AMD's: XOP's B bit names the
// scratch register r11, and the rewritten instruction is decoded as AMD's still (x86_decode_like).
// pfadd mm0, fs:[rsi]: the 3DNow! opcode is an immediate after the operand, which stays.
static void test_xop_and_3dnow(void) {
    test_vendor_amd = 1;
    translate_and_run(BYTES(0x64, 0x8f, 0xa8, 0x68, 0xa2, 0x4c, 0x53, 0x10, 0x40), GUEST_RIP,
                      BYTES(0x8f, 0x88, 0x68, 0xa2, 0x4c, 0x53, 0x10, 0x40), 0);
    test_vendor_amd = 0;
    translate_and_run(BYTES(0x64, 0x0f, 0x0f, 0x06, 0x9e), GUEST_RIP, BYTES(0x0f, 0x0f, 0x07, 0x9e), 0);
}

// andn r11, rax, [rip + 0] with its target more than 2 GiB from the translation: the far
// RIP-relative rewrite has the same choice of scratch register, and must not pick r11.
static uint64_t far_word = 0x0f0f0f0ff0f0f0f0ull;
static void test_far_rip_relative(void) {
    uint64_t guest_rip = (uint64_t)(uintptr_t)&far_word - 9;
    int64_t distance = (int64_t)(uintptr_t)code - (int64_t)(uintptr_t)&far_word;
    if (distance > -(INT64_C(1) << 32) && distance < (INT64_C(1) << 32)) {
        fprintf(stderr, "test_far_rip_relative: skipped, translation too close to the data\n");
        return;
    }
    reset();
    if (translate_and_run(BYTES(0xc4, 0x62, 0xf8, 0xf2, 0x1d, 0x00, 0x00, 0x00, 0x00), guest_rip,
                          BYTES(0xc4, 0x42, 0xf8, 0xf2, 0x1a), __builtin_cpu_supports("bmi"))) {
        CHECK_EQ(test_regs_out.gpr[R11], ~test_regs_in.gpr[RAX] & far_word);
        check_others_kept(1u << R11);
    }
}

// Regression test: in 64-bit mode CS/DS/ES/SS (2E/3E/26/36) are null segment prefixes and do NOT
// cancel a preceding FS (64) or GS (65) override on Intel/AMD hardware.
static void test_null_segment_after_fs_gs(void) {
    X86Decoded d;
    static const unsigned char gs_ds[] = {0x65, 0x3e, 0x48, 0x8b, 0x01};
    static const unsigned char fs_all_null[] = {0x64, 0x26, 0x2e, 0x36, 0x3e, 0x48, 0x8b, 0x43, 0x10};
    CHECK_EQ(x86_decode(gs_ds, sizeof gs_ds, &d), 0);
    CHECK_EQ(d.has_gs, 1);
    CHECK_EQ(d.has_fs, 0);
    // In 32-bit compat mode DS (3E) DOES override GS (65).
    CHECK_EQ(x86_decode_compat(gs_ds, sizeof gs_ds, &d), 0);
    CHECK_EQ(d.has_gs, 0);
    CHECK_EQ(d.has_fs, 0);

    CHECK_EQ(x86_decode(fs_all_null, sizeof fs_all_null, &d), 0);
    CHECK_EQ(d.has_fs, 1);
    CHECK_EQ(d.has_gs, 0);

    // Execute translated `fs: ds: mov rax, [rbx + r12*2 + 0x10]` on real hardware: must read fs_area!
    reset();
    test_regs_in.gpr[RBX] = 0x100;
    test_regs_in.gpr[R12] = 0x20;
    if (translate_and_run(BYTES(0x64, 0x3e, 0x4a, 0x8b, 0x44, 0x63, 0x10), GUEST_RIP,
                          BYTES(0x4b, 0x8b, 0x44, 0x63, 0x10), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], fs_u64(0x150));
        check_others_kept(1u << RAX);
    }

    // Verify UINTR / USER_MSR instructions classify as X86_SYSTEM_FORBIDDEN and cross-page
    // forbidden-byte sweep catches boundary-straddling opcodes.
    static const unsigned char stui[] = {0xf3, 0x0f, 0x01, 0xef};
    static const unsigned char uwrmsr[] = {0xf3, 0x0f, 0x38, 0xf8, 0xc0};
    CHECK_EQ(x86_decode(stui, sizeof stui, &d), 0);
    CHECK_EQ(x86_insn_system(&d), X86_SYSTEM_FORBIDDEN);
    CHECK_EQ(x86_decode(uwrmsr, sizeof uwrmsr, &d), 0);
    CHECK_EQ(x86_insn_system(&d), X86_SYSTEM_FORBIDDEN);

    unsigned char cross[18];
    memset(cross, 0x90, sizeof cross);
    CHECK_EQ(x86_hybrid_has_forbidden_bytes(cross, 16, 18), 0);
    cross[15] = 0x0f;
    cross[16] = 0xa2; // cross-page cpuid!
    CHECK_EQ(x86_hybrid_has_forbidden_bytes(cross, 16, 18), 1);
    cross[16] = 0x1f; // benign 0f 1f nop across known next page -> allowed
    CHECK_EQ(x86_hybrid_has_forbidden_bytes(cross, 16, 18), 0);
    // Same trailing 0x0f when next page is NOT in max_scan (end of mmap) -> conservatively rejected!
    CHECK_EQ(x86_hybrid_has_forbidden_bytes(cross, 16, 16), 1);
}

int main(void) {
    // The translation goes 16 GiB away from this program's data, for test_far_rip_relative.
    void *hint = (void *)(((uintptr_t)&far_word + (UINT64_C(1) << 34)) & ~(uintptr_t)0xffff);
    if (harness_init(hint)) return 1;

    test_legacy_rex_index();
    test_vex_extension_bits();
    test_vex_vvvv_kept();
    test_vex_vector_loads();
    test_vex_gather();
    test_evex_load();
    test_evex_no_base();
    test_evex_store();
    test_evex_gather();
    test_implicit_registers();
    test_rip_relative();
    test_ignored_rex();
    test_rex_before_dropped_prefix();
    test_int3_and_too_long();
    test_no_memory_operand();
    test_rejected();
    test_address_size();
    test_segment_strings();
    test_decoded_lengths();
    test_xop_and_3dnow();
    test_far_rip_relative();
    test_null_segment_after_fs_gs();
    return check_result();
}

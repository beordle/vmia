// End to end on an aarch64 CPU (run.sh runs it under qemu-aarch64 with several -cpu models): guest
// code translated by runtime/arch/aarch64/shadow_emit.c runs through the real trampolines
// (shadow_entry.S) and stops at its closing `svc #0` or at a trap, with the guest's registers in
// the thread state. Checked: a forbidden instruction traps (FN_TRAP_ILLEGAL) at its own pc with the
// registers as they were before it; a PAC hint the model lacks does nothing; each LSE atomic gives
// the same memory and registers whether it runs (a host with LSE) or is emulated by an LL/SC loop
// (one without), the engine's registers (x18, x26..x28) among its operands, NZCV kept; an MRS of an
// ID register reads the model.
//
// The kernel's part (the SIGILL frame the workers build from these registers through
// aarch64_shadow_trap_signal and kernel_signal_fault) is tests/core/test_signal_aarch64.c's.

#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>

enum { NOP = 0xd503201fu, SVC = 0xd4000001u, BANK_BYTES = 1 << 20 };

static AArch64ThreadState state;
static _Alignas(16) unsigned char dispatch_stack[1 << 16];
static _Alignas(16) uint64_t guest_stack[1024];
static AArch64ShadowPage *table[FN_TABLE_SIZE];
static _Alignas(FN_CODE_SIZE) uint32_t guest[FN_CODE_WORDS];
static unsigned char *bank;
static size_t bank_used;
static jmp_buf back;
static uint64_t stop_pc, stop_kind;
enum { STOPPED_SVC = 1, STOPPED_TRAP = 2 };

static void unexpected(const char *what) {
    fprintf(stderr, "guest_isa: unexpected %s\n", what);
    exit(2);
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("branch out of the page");
    return 0;
}
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("signal");
    return 0;
}
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *s, uint64_t next_pc) {
    (void)s;
    stop_pc = next_pc;
    longjmp(back, STOPPED_SVC);
}
uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *s, uint64_t pc, uint64_t kind) {
    (void)s;
    stop_pc = pc;
    stop_kind = kind;
    longjmp(back, STOPPED_TRAP);
}

// The guest's registers before each run: x_n = 0x1111 * n, a stack, NZCV = Z C.
static void reset_registers(void) {
    memset(&state, 0, sizeof(state));
    for (int n = 0; n < 31; ++n) state.saved_x[n] = UINT64_C(0x1111) * (uint64_t)n;
    state.virt_x[0] = UINT64_C(0x1111) * 18;
    state.virt_x[1] = UINT64_C(0x1111) * 26;
    state.virt_x[2] = UINT64_C(0x1111) * 27;
    state.virt_x[3] = UINT64_C(0x1111) * 28;
    state.saved_sp = (uint64_t)(uintptr_t)(guest_stack + 512);
    state.saved_nzcv = 0x60000000;
}

static uint64_t reg(int n) {
    switch (n) {
    case 18: return state.virt_x[0];
    case 26: return state.virt_x[1];
    case 27: return state.virt_x[2];
    case 28: return state.virt_x[3];
    default: return state.saved_x[n];
    }
}
static void set_reg(int n, uint64_t value) {
    switch (n) {
    case 18: state.virt_x[0] = value; break;
    case 26: state.virt_x[1] = value; break;
    case 27: state.virt_x[2] = value; break;
    case 28: state.virt_x[3] = value; break;
    default: state.saved_x[n] = value; break;
    }
}

// Runs `code` (then svc #0) translated for `cpu` and `policy`, from the registers in `state`.
static int run(const uint32_t *code, size_t count, const GuestCpuModel *cpu, const GuestIsaPolicy *policy) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) guest[w] = NOP;
    memcpy(guest, code, count * sizeof(code[0]));
    guest[count] = SVC;
    uintptr_t shadow = (uintptr_t)bank + bank_used;
    AArch64TranslateRequest request = {
        .source = guest, .guest_page = (uintptr_t)guest, .bank_base = (uintptr_t)bank, .shadow_base = shadow,
        .immutable = 1, .cpu = cpu, .isa = policy,
    };
    AArch64TranslateResult result;
    if (aarch64_translate_page(&request, &result)) unexpected("translation failure");
    if (bank_used + result.code_bytes > BANK_BYTES) unexpected("full bank");
    memcpy((void *)shadow, result.code, result.code_bytes);
    __builtin___clear_cache((char *)shadow, (char *)shadow + result.code_bytes);
    bank_used += (result.code_bytes + 15) & ~(size_t)15;
    uintptr_t entry = shadow + aarch64_offset_bytes(&result.offsets, 0);
    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);
    state.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    state.table_base = (uintptr_t)table;
    int stopped = setjmp(back);
    if (!stopped) aarch64_shadow_enter_asm(&state, entry);
    return stopped;
}

static uint64_t guest_pc(size_t word) { return (uint64_t)(uintptr_t)&guest[word]; }

static GuestCpuModel host, crypto, lse;
static GuestIsaPolicy enforce_v8, enforce_lse;
static GuestCpuModel v8;

// A forbidden instruction stops at its own pc, the instructions before it done, every register
// as it was.
static void test_forbidden(void) {
    static const uint32_t code[] = {
        0xd2800540u, // movz x0, #42
        0x9ac24c20u, // crc32x w0, w1, x2
        0xd2800020u, // movz x0, #1 (not reached)
    };
    reset_registers();
    CHECK_EQ(run(code, 3, &v8, &enforce_v8), STOPPED_TRAP);
    CHECK_EQ(stop_kind, FN_TRAP_ILLEGAL);
    CHECK_EQ(stop_pc, guest_pc(1));
    CHECK_EQ(state.saved_x[0], 42);
    for (int n = 1; n < 31; ++n) CHECK_EQ(reg(n), UINT64_C(0x1111) * (uint64_t)n);
    CHECK_EQ(state.saved_sp, (uint64_t)(uintptr_t)(guest_stack + 512));
    CHECK_EQ(state.saved_nzcv, 0x60000000);
    // With the model's crypto it runs.
    reset_registers();
    CHECK_EQ(run(code, 3, &crypto, &enforce_lse), STOPPED_SVC);
    CHECK_EQ(stop_pc, guest_pc(4));
    CHECK_EQ(state.saved_x[0], 1);
    // An instruction the model and the host both lack (SVE here) traps the same way.
    static const uint32_t sve[] = {0x04a00000u}; // add z0.s, z0.s, z0.s
    reset_registers();
    CHECK_EQ(run(sve, 1, &lse, &enforce_lse), STOPPED_TRAP);
    CHECK_EQ(stop_kind, FN_TRAP_ILLEGAL);
    CHECK_EQ(stop_pc, guest_pc(0));
}

// PACIASP where the model has no PAC: x30 stays as it is, as on a CPU without it.
static void test_hint(void) {
    static const uint32_t code[] = {0xd503233fu}; // paciasp
    reset_registers();
    CHECK_EQ(run(code, 1, &v8, &enforce_v8), STOPPED_SVC);
    CHECK_EQ(state.saved_x[30], UINT64_C(0x1111) * 30);
    if (getauxval(AT_HWCAP) & (UINT64_C(1) << 30)) { // HWCAP_PACA: the host baseline signs x30
        reset_registers();
        state.saved_x[30] = (uint64_t)(uintptr_t)guest;
        CHECK_EQ(run(code, 1, NULL, NULL), STOPPED_SVC);
        CHECK(state.saved_x[30] != (uint64_t)(uintptr_t)guest);
    }
}

static void test_id_register(void) {
    static const uint32_t code[] = {0xd5380600u, 0xd538061au}; // mrs x0, id_aa64isar0_el1; mrs x26, ...
    reset_registers();
    CHECK_EQ(run(code, 2, &lse, &enforce_lse), STOPPED_SVC);
    CHECK_EQ(state.saved_x[0], 0x211120);
    CHECK_EQ(state.virt_x[1], 0x211120);
}

// A vector-to-vector INS may share opcode bits and register numbers with a
// vector/GPR copy. Register virtualization must distinguish the two classes.
static void test_advsimd_copies(void) {
    static const uint32_t lanes[] = {
        0x6e092c7au, // ins v26.b[4], v3.b[5]
        0x6e090f41u, // ins v1.b[4], v26.b[1]
        0x6e1a365cu, // ins v28.h[6], v18.h[3]
        0x6e0c479bu, // ins v27.s[1], v28.s[2]
        0x6e084652u, // ins v18.d[0], v18.d[1]
    };
    reset_registers();
    set_reg(26, 2);
    state.saved_v[3][5] = 0xa5;
    state.saved_v[26][1] = 0x6b;
    const unsigned char halfword[] = {0x38, 0x71};
    const unsigned char word[] = {0x47, 0x8e, 0xa1, 0xc3};
    const unsigned char doubleword[] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    memcpy(state.saved_v[18] + 6, halfword, sizeof(halfword));
    memcpy(state.saved_v[28] + 8, word, sizeof(word));
    memcpy(state.saved_v[18] + 8, doubleword, sizeof(doubleword));
    CHECK_EQ(run(lanes, sizeof(lanes) / sizeof(lanes[0]), &v8, &enforce_v8), STOPPED_SVC);
    CHECK_EQ(reg(18), 0x1111 * 18);
    CHECK_EQ(reg(26), 2);
    CHECK_EQ(reg(27), 0x1111 * 27);
    CHECK_EQ(reg(28), 0x1111 * 28);
    CHECK_EQ(state.saved_nzcv, 0x60000000);
    CHECK_EQ(state.saved_v[26][4], 0xa5);
    CHECK_EQ(state.saved_v[1][4], 0x6b);
    CHECK(!memcmp(state.saved_v[28] + 12, halfword, sizeof(halfword)));
    CHECK(!memcmp(state.saved_v[27] + 4, word, sizeof(word)));
    CHECK(!memcmp(state.saved_v[18], doubleword, sizeof(doubleword)));
    CHECK(!memcmp(state.saved_v[18] + 8, doubleword, sizeof(doubleword)));

    static const uint32_t general[] = {
        0x4e010f40u, // dup v0.16b, w26
        0x4e071f52u, // ins v18.b[3], w26
        0x4e0b2c7au, // smov x26, v3.b[5]
        0x0e0b3c7cu, // umov w28, v3.b[5]
    };
    reset_registers();
    set_reg(26, 0x53);
    state.saved_v[3][5] = 0xa5;
    CHECK_EQ(run(general, 4, &v8, &enforce_v8), STOPPED_SVC);
    CHECK_EQ(state.saved_v[0][15], 0x53);
    CHECK_EQ(state.saved_v[18][3], 0x53);
    CHECK_EQ(reg(26), UINT64_C(0xffffffffffffffa5));
    CHECK_EQ(reg(28), 0xa5);
}

// One LSE atomic: its registers and memory before, and what both must be after.
typedef struct {
    const char *name;
    uint32_t insn;
    int address_reg;          // holds &memory[0] (sp: the guest's stack)
    uint64_t memory[2];       // before
    int regs[4];              // registers set before (-1: none)
    uint64_t values[4];
    uint64_t memory_after[2];
    int result_regs[2];       // registers to check after (-1: none)
    uint64_t results[2];
} Atomic;

static const Atomic atomics[] = {
    {"ldadd x1, x2, [x3]", 0xf8210062u, 3, {5, 0}, {1, -1, -1, -1}, {3}, {8, 0}, {2, -1}, {5}},
    {"ldaddalb w1, w2, [x3]", 0x38e10062u, 3, {0x77ff, 0}, {1, -1, -1, -1}, {0x102}, {0x7701, 0}, {2, -1}, {0xff}},
    {"stadd w1, [x3]", 0xb821007fu, 3, {UINT64_C(0xaaaaaaaaffffffff), 0}, {1, -1, -1, -1}, {2},
     {UINT64_C(0xaaaaaaaa00000001), 0}, {-1, -1}, {0}},
    {"ldclr x1, x2, [x3]", 0xf8211062u, 3, {0xff, 0}, {1, -1, -1, -1}, {0x0f}, {0xf0, 0}, {2, -1}, {0xff}},
    {"ldeorl w1, w2, [x3]", 0xb8612062u, 3, {0xff, 0}, {1, -1, -1, -1}, {0x0f}, {0xf0, 0}, {2, -1}, {0xff}},
    {"ldseta x1, x2, [x3]", 0xf8a13062u, 3, {0xf0, 0}, {1, -1, -1, -1}, {0x0f}, {0xff, 0}, {2, -1}, {0xf0}},
    {"ldsmaxh w1, w2, [x3] (signed)", 0x78214062u, 3, {0xfff0, 0}, {1, -1, -1, -1}, {5}, {5, 0}, {2, -1}, {0xfff0}},
    {"ldsmaxh w1, w2, [x3] (kept)", 0x78214062u, 3, {0x7000, 0}, {1, -1, -1, -1}, {0x8000}, {0x7000, 0}, {2, -1},
     {0x7000}},
    {"ldsminb w1, w2, [x3]", 0x38215062u, 3, {0x01, 0}, {1, -1, -1, -1}, {0x80}, {0x80, 0}, {2, -1}, {0x01}},
    {"ldumax w1, w2, [x3]", 0xb8216062u, 3, {0x80000000u, 0}, {1, -1, -1, -1}, {5}, {0x80000000u, 0}, {2, -1},
     {0x80000000u}},
    {"ldumin x28, x18, [x26]", 0xf83c7352u, 26, {7, 0}, {28, -1, -1, -1}, {3}, {3, 0}, {18, -1}, {7}},
    {"ldadd x26, x2, [x27]", 0xf83a0362u, 27, {1, 0}, {26, -1, -1, -1}, {10}, {11, 0}, {2, -1}, {1}},
    {"swpal x1, x2, [sp]", 0xf8e183e2u, 31, {9, 0}, {1, -1, -1, -1}, {4}, {4, 0}, {2, -1}, {9}},
    {"cas x1, x2, [x3] (equal)", 0xc8a17c62u, 3, {6, 0}, {1, 2, -1, -1}, {6, 60}, {60, 0}, {1, -1}, {6}},
    {"cas x1, x2, [x3] (not)", 0xc8a17c62u, 3, {7, 0}, {1, 2, -1, -1}, {6, 60}, {7, 0}, {1, -1}, {7}},
    {"casalb w1, w2, [x3]", 0x08e1fc62u, 3, {0x1234, 0}, {1, 2, -1, -1}, {0x7734, 0x56}, {0x1256, 0}, {1, -1},
     {0x34}},
    {"casp x0, x1, x2, x3, [x4]", 0x48207c82u, 4, {1, 2}, {0, 1, 2, 3}, {1, 2, 30, 40}, {30, 40}, {0, 1}, {1, 2}},
    {"casp x0, x1, x2, x3, [x4] (not)", 0x48207c82u, 4, {1, 3}, {0, 1, 2, 3}, {1, 2, 30, 40}, {1, 3}, {0, 1}, {1, 3}},
    {"casp w28, w29, w26, w27, [x26]", 0x083c7f5au, 26, {UINT64_C(0x0000000500000004), 0}, {28, 29, 27, -1},
     {4, 5, 9}, {0, 0}, {28, 29}, {4, 5}},
    {"caspal x18, x19, x28, x29, [x30]", 0x4872ffdcu, 30, {11, 12}, {18, 19, 28, 29}, {11, 12, 21, 22}, {21, 22},
     {18, 19}, {11, 12}},
};

static void test_atomic(const Atomic *a, const GuestIsaPolicy *policy, const char *how) {
    static _Alignas(16) uint64_t memory[2];
    reset_registers();
    uint64_t *where = a->address_reg == 31 ? (uint64_t *)(uintptr_t)state.saved_sp : memory;
    memcpy(where, a->memory, sizeof(memory));
    if (a->address_reg != 31) set_reg(a->address_reg, (uint64_t)(uintptr_t)memory);
    for (int i = 0; i < 4; ++i)
        if (a->regs[i] >= 0) set_reg(a->regs[i], a->values[i]);
    uint64_t expected[31];
    for (int n = 0; n < 31; ++n) expected[n] = reg(n);
    int stopped = run(&a->insn, 1, &lse, policy);
    for (int i = 0; i < 2; ++i)
        if (a->result_regs[i] >= 0) expected[a->result_regs[i]] = a->results[i];
    // casp w28, w29, w26, w27, [x26]: the pair's store goes to [x26], whose low half x26 is.
    if (a->insn == 0x083c7f5au) {
        uint64_t stored = (uint64_t)(uintptr_t)memory & 0xffffffffu;
        if (memory[0] != (UINT64_C(9) << 32 | stored)) {
            fprintf(stderr, "%s (%s): memory %#llx\n", a->name, how, (unsigned long long)memory[0]);
            CHECK(0);
        }
    } else if (memcmp(where, a->memory_after, sizeof(memory))) {
        fprintf(stderr, "%s (%s): memory %#llx %#llx, expected %#llx %#llx\n", a->name, how,
                (unsigned long long)where[0], (unsigned long long)where[1], (unsigned long long)a->memory_after[0],
                (unsigned long long)a->memory_after[1]);
        CHECK(0);
    }
    CHECK_EQ(stopped, STOPPED_SVC);
    for (int n = 0; n < 31; ++n) {
        if (reg(n) == expected[n]) continue;
        fprintf(stderr, "%s (%s): x%d = %#llx, expected %#llx\n", a->name, how, n, (unsigned long long)reg(n),
                (unsigned long long)expected[n]);
        CHECK(0);
    }
    CHECK_EQ(state.saved_nzcv, 0x60000000);
    CHECK_EQ(state.saved_sp, (uint64_t)(uintptr_t)(guest_stack + 512));
}

static void test_atomics(void) {
    // The model has LSE: on this host each runs, or is emulated where the host lacks it.
    int emulated = !guest_cpu_words_have(host.words, GUEST_A64_ATOMICS);
    printf("LSE atomics %s\n", emulated ? "emulated (the host lacks them)" : "run (the host has them)");
    for (size_t i = 0; i < sizeof(atomics) / sizeof(atomics[0]); ++i) {
        GuestIsaRequirement r = aarch64_isa_requirement(atomics[i].insn);
        CHECK_EQ(guest_isa_action(&enforce_lse, &r), emulated ? GUEST_ISA_EMULATE : GUEST_ISA_RUN);
        test_atomic(&atomics[i], &enforce_lse, emulated ? "emulated" : "run");
        // The emulation works on any host: as the translator uses it for a CASP of its own registers.
        if (!emulated) {
            GuestIsaPolicy forced = enforce_lse;
            for (size_t w = 0; w < GUEST_CPU_WORDS; ++w) {
                forced.emulated[w] |= forced.native[w] & aarch64_isa_translator.emulated[w];
                forced.native[w] &= ~aarch64_isa_translator.emulated[w];
            }
            test_atomic(&atomics[i], &forced, "emulated on a host with LSE");
        }
    }
}

int main(void) {
    bank = mmap(NULL, BANK_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bank == MAP_FAILED || aarch64_build_bank_header(bank, FN_BANK_HEADER_SIZE)) unexpected("bank");
    bank_used = FN_BANK_HEADER_SIZE;
    if (guest_cpu_host(GUEST_AARCH64, &host)) unexpected("host CPU");
    CHECK(guest_cpu_words_have(host.words, GUEST_A64_CPUID));
    CHECK(!guest_cpu_model_init(&v8, GUEST_AARCH64, GUEST_CPU_ARMV8, &host, NULL));
    CHECK(!guest_cpu_model_init(&crypto, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO, &host, NULL));
    // A host without LSE can still run the baseline: the translator emulates it.
    CHECK(!guest_cpu_model_init(&lse, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO_LSE, &host,
                                aarch64_isa_translator.emulated));
    guest_isa_policy_init(&enforce_v8, &v8, &host, &aarch64_isa_translator);
    guest_isa_policy_init(&enforce_lse, &lse, &host, &aarch64_isa_translator);
    test_forbidden();
    test_hint();
    test_id_register();
    test_advsimd_copies();
    test_atomics();
    return check_result();
}

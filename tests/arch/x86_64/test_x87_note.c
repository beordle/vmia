// The note an AMD guest's translated x87 instructions leave in the thread state
// (X86TranslateRequest.vendor_amd, shadow_emit.c emit_x87_note): the FIP, FOP and FDP the guest's
// instruction leaves, for the host signal frames an AMD host's kernel saves without them
// (x86_resume_x87_pointers; runtime/refactor/37-ir.md, 11.6). Runs the translations on any x86-64
// host: the note is the translator's, not the CPU's.

#include "block_harness.h"

#include <stdint.h>
#include <string.h>

static _Alignas(64) unsigned char data[256];

static uint64_t note64(unsigned off) {
    uint64_t v;
    memcpy(&v, state.x87_note + off, 8);
    return v;
}
static unsigned note16(unsigned off) { return (unsigned)state.x87_note[off] | (unsigned)state.x87_note[off + 1] << 8; }

static int run(const unsigned char *insns, size_t len, uint64_t guest_rip) {
    X86TranslateResult result;
    unsigned char *entry = translate(insns, len, guest_rip, &result);
    CHECK(entry != NULL);
    if (!entry) return 0;
    CHECK_EQ(result.guest_bytes, len);
    free(result.code);
    test_entry = (uintptr_t)entry;
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s:%d: the translation faulted\n", __FILE__, __LINE__);
        ++check_failures;
        return 0;
    }
    test_run_block();
    CHECK_EQ(test_exit_rip, guest_rip + len);
    return 1;
}

static void put_float(size_t off, float v) { memcpy(data + off, &v, 4); }
static float get_float(size_t off) {
    float v;
    memcpy(&v, data + off, 4);
    return v;
}

// The last x87 instruction that changes the pointers gives them; FNSTCW does not; an instruction
// with no memory operand leaves FDP; FNINIT's are 0.
static void test_sequence(void) {
    static const unsigned char insns[] = {
        0xdb, 0xe3,       // 0: fninit
        0xd9, 0x43, 0x08, // 2: fld dword [rbx + 8]
        0xd8, 0xc0,       // 5: fadd st0, st0
        0xd9, 0x7b, 0x20, // 7: fnstcw [rbx + 0x20]
        0xd9, 0x5b, 0x10, // 10: fstp dword [rbx + 0x10]
    };
    reset();
    memset(data, 0, sizeof data);
    put_float(8, 1.5f);
    test_regs_in.gpr[RBX] = (uint64_t)(uintptr_t)data;
    memset(state.x87_note, 0xee, sizeof state.x87_note);
    test_vendor_amd = 1;
    if (run(insns, sizeof insns, GUEST_RIP)) {
        CHECK(get_float(0x10) == 3.0f);
        CHECK_EQ(note64(X86_X87_NOTE_FIP), GUEST_RIP + 10);
        CHECK_EQ(note16(X86_X87_NOTE_FOP), 0x15bu);
        CHECK_EQ(note64(X86_X87_NOTE_FDP), (uint64_t)(uintptr_t)data + 0x10);
        CHECK(state.x87_note[X86_X87_NOTE_FIP_SET] == 1 && state.x87_note[X86_X87_NOTE_FDP_SET] == 1);
        check_others_kept(0);
    }
    // fninit; fadd st0, st0 (on an empty stack: masked, a NaN): FDP stays FNINIT's 0.
    static const unsigned char reg_only[] = {0xdb, 0xe3, 0xd8, 0xc0, 0xdd, 0xd8};
    memset(state.x87_note, 0xee, sizeof state.x87_note);
    if (run(reg_only, sizeof reg_only, GUEST_RIP)) {
        CHECK_EQ(note64(X86_X87_NOTE_FIP), GUEST_RIP + 4);
        CHECK_EQ(note16(X86_X87_NOTE_FOP), 0x5d8u);
        CHECK_EQ(note64(X86_X87_NOTE_FDP), 0);
        CHECK(state.x87_note[X86_X87_NOTE_FDP_SET] == 1);
    }
    // FNCLEX and FNSTSW AX change nothing: the note of fninit alone.
    static const unsigned char control[] = {0xdb, 0xe3, 0xdb, 0xe2, 0xdf, 0xe0};
    memset(state.x87_note, 0xee, sizeof state.x87_note);
    if (run(control, sizeof control, GUEST_RIP)) {
        CHECK_EQ(note64(X86_X87_NOTE_FIP), 0);
        CHECK_EQ(note16(X86_X87_NOTE_FOP), 0);
    }
    test_vendor_amd = 0;
}

// A RIP-relative operand: FDP is the guest's address, a constant of the translation.
static void test_rip_relative(void) {
    reset();
    memset(data, 0, sizeof data);
    put_float(8, 2.5f);
    uint64_t rip = (uint64_t)(uintptr_t)data + 0x1000;
    int32_t disp = (int32_t)((int64_t)((uintptr_t)data + 8) - (int64_t)(rip + 6));
    unsigned char insns[8] = {0xd9, 0x05, 0, 0, 0, 0, 0xdd, 0xd8}; // fld dword [rip + disp]; fstp st0
    memcpy(insns + 2, &disp, 4);
    memset(state.x87_note, 0xee, sizeof state.x87_note);
    test_vendor_amd = 1;
    if (run(insns, sizeof insns, rip)) {
        CHECK_EQ(note64(X86_X87_NOTE_FIP), rip + 6);
        CHECK_EQ(note16(X86_X87_NOTE_FOP), 0x5d8u);
        CHECK_EQ(note64(X86_X87_NOTE_FDP), (uint64_t)(uintptr_t)data + 8);
        CHECK(state.x87_note[X86_X87_NOTE_FDP_SET] == 1);
    }
    test_vendor_amd = 0;
}

// FLDENV loads the pointers: the note reads them back from the CPU, and the control word the
// read-back masks is the environment's again.
static void test_fldenv(void) {
    reset();
    memset(data, 0, sizeof data);
    unsigned char *env = data + 0x40;
    uint16_t fcw = 0x27f, tag = 0xffff, fop = 0x1ab;
    uint32_t fip = 0x12345678u, fdp = 0x9abcdef0u;
    memcpy(env, &fcw, 2), memcpy(env + 8, &tag, 2), memcpy(env + 12, &fip, 4);
    memcpy(env + 18, &fop, 2), memcpy(env + 20, &fdp, 4);
    static const unsigned char insns[] = {0xd9, 0x63, 0x40, 0xd9, 0x7b, 0x7f}; // fldenv [rbx + 0x40]; fnstcw [rbx + 0x7f]
    test_regs_in.gpr[RBX] = (uint64_t)(uintptr_t)data;
    memset(state.x87_note, 0xee, sizeof state.x87_note);
    test_vendor_amd = 1;
    if (run(insns, sizeof insns, GUEST_RIP)) {
        CHECK_EQ(note64(X86_X87_NOTE_FIP), fip);
        CHECK_EQ(note16(X86_X87_NOTE_FOP), fop);
        CHECK_EQ(note64(X86_X87_NOTE_FDP), fdp);
        CHECK(state.x87_note[X86_X87_NOTE_FIP_SET] == 1 && state.x87_note[X86_X87_NOTE_FDP_SET] == 1);
        uint16_t after;
        memcpy(&after, data + 0x7f, 2);
        CHECK_EQ(after, fcw);
    }
    __asm__ volatile("fninit");
    test_vendor_amd = 0;
}

// 32-bit code's VEX.W1 VPEXTRD and VPINSRD: #UD on AMD's CPUs, W ignored on Intel's.
static void test_amd_invalid(void) {
    static const unsigned char pextrd[] = {0xc4, 0xe3, 0xf9, 0x16, 0xc0, 0x01}; // vpextrd eax, xmm0, 1 (W1)
    static const unsigned char pinsrd[] = {0xc4, 0xe3, 0xf9, 0x22, 0xc0, 0x01}; // vpinsrd xmm0, xmm0, eax, 1 (W1)
    static const unsigned char andn[] = {0xc4, 0xe2, 0xf8, 0xf2, 0xc0};         // andn eax, eax, eax (W1)
    static const unsigned char ud2[] = {0x0f, 0x0b};
    const unsigned char *insns[] = {pextrd, pinsrd, andn};
    size_t lens[] = {sizeof pextrd, sizeof pinsrd, sizeof andn};
    for (int amd = 0; amd < 2; ++amd)
        for (size_t i = 0; i < 3; ++i) {
            test_vendor_amd = amd;
            X86TranslateResult result;
            unsigned char *entry = translate(insns[i], lens[i], x86_compat_id(0x401000), &result);
            CHECK(entry != NULL);
            if (!entry) continue;
            unsigned char w0[6];
            memcpy(w0, insns[i], lens[i]);
            w0[2] &= 0x7f; // the W0 form 64-bit code runs
            int refused = contains(&result, ud2, sizeof ud2) && !contains(&result, w0, lens[i]);
            CHECK_EQ(refused, amd && i < 2);
            free(result.code);
        }
    test_vendor_amd = 0;
}

// FDS: the segment register of the operand, as the guest encodes it (its number plus 1): an
// override, SS for an ESP or EBP base, else DS; FNINIT's unknown (0).
static void test_fds(void) {
    static const struct {
        unsigned char insns[4];
        size_t len;
        unsigned segment;
    } cases[] = {
        {{0x2e, 0xd9, 0x03}, 3, 1},       // fld dword cs:[rbx]
        {{0xd9, 0x03}, 2, 3},             // fld dword [rbx]
        {{0xd9, 0x45, 0x00}, 3, 2},       // fld dword [rbp]
        {{0xd9, 0x04, 0x24}, 3, 2},       // fld dword [rsp]
        {{0x26, 0xd9, 0x04, 0x24}, 4, 0}, // fld dword es:[rsp]
        {{0xdb, 0xe3}, 2, (unsigned)-1},  // fninit
    };
    test_vendor_amd = 1;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        reset();
        memset(data, 0, sizeof data);
        test_regs_in.gpr[RBX] = test_regs_in.gpr[RBP] = (uint64_t)(uintptr_t)data;
        memset(state.x87_note, 0xee, sizeof state.x87_note);
        unsigned char insns[8];
        memcpy(insns, cases[i].insns, cases[i].len);
        size_t len = cases[i].len;
        if (cases[i].segment != (unsigned)-1) insns[len++] = 0xdd, insns[len++] = 0xd8; // fstp st0
        if (run(insns, len, GUEST_RIP)) {
            CHECK(state.x87_note[X86_X87_NOTE_FDP_SET] == 1);
            CHECK_EQ(state.x87_note[X86_X87_NOTE_FDS], cases[i].segment + 1);
        }
    }
    test_vendor_amd = 0;
}

// Without vendor_amd (an Intel guest's), nothing is noted.
static void test_off(void) {
    static const unsigned char insns[] = {0xdb, 0xe3, 0xd9, 0xe8, 0xdd, 0xd8}; // fninit; fld1; fstp st0
    reset();
    memset(state.x87_note, 0xee, sizeof state.x87_note);
    test_vendor_amd = 0;
    if (run(insns, sizeof insns, GUEST_RIP))
        for (size_t i = 0; i < sizeof state.x87_note; ++i) CHECK(state.x87_note[i] == 0xee);
}

int main(void) {
    if (harness_init(NULL)) return 1;
    test_sequence();
    test_rip_relative();
    test_fldenv();
    test_fds();
    test_amd_invalid();
    test_off();
    __asm__ volatile("fninit");
    return check_result();
}

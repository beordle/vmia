// What the IR's helpers give where the architecture leaves the result to the CPU's vendor
// (runtime/refactor/37-ir.md, 11.6), for a guest shown Intel's CPU and for one shown AMD's
// (GuestCpuModel.vendor), whatever the host is: so AMD's rules are checked on an Intel machine too.
//
// - DPPS and DPPD when NaNs meet: which product's NaN each lane returns. Intel's are measured (an
//   Intel Xeon, tests/linux/sse_float.c and a probe of every subset of NaN products), and so are
//   AMD's (an AMD EPYC 9754, the same probe): the SDM's pseudo-code order, (p0 + p1) + (p2 + p3) in
//   every lane, and p0 + p1 in both of DPPD's.
// - The x87 pointers: AMD's FXSAVE stores FOP, FIP and FDP only while FSW.ES is set (APM vol. 5;
//   measured on that EPYC, which reports XSaveErPtr), FXRSTOR loads them whatever ES is (measured:
//   a following FNSTENV shows the image's), and every non-control x87 instruction sets FOP and
//   FDP (APM vol. 1, 6.3.5; measured: FLDS sets FOP 0x105 and FDP); Intel's FXSAVE stores them
//   always, and FOP and FDP change only with an unmasked exception (FDP_EXCPTN_ONLY).
// - Leaf 0 of CPUID: a named model shows its own vendor on the other vendor's host; leaf 1's EAX
//   its signature, wherever it runs.
// - PUSH of a segment register in 32-bit code, as the IR front end lifts it: Intel's CPUs store the
//   selector's 16 bits into the 32-bit slot, AMD's zero-extend it. The vendor is the model's when
//   the block runs, not when it was lifted (lift.c, compat_push_selector).
// - An instruction whose first 15 bytes do not end it, its 16th not fetchable: a page fault there on
//   a CPU that fetches that byte first (an Intel Ice Lake server, family 6 model 0x6a: measured on a
//   Xeon Platinum 8370C), #GP(0) on the others (an Emerald Rapids, AMD's); the model's signature
//   decides when the block runs (cpu_state.c, x86_cpu_exit; tests/linux/insn_fetch.c).
// - The shadow engine's thread of an AMD guest: a host signal's image without the pointers (an
//   AMD host's XSAVE) gets them back from the thread state's (x86_resume_x87_pointers).

#include "abi/cpu_model.h"
#include "abi/signal_layout.h"
#include "arch/ir/ir_interp.h"
#include "arch/x86_64/lift.h"
#include "arch/x86_64/bcd.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/shadow_emit.h"
#include "arch/x86_64/sse.h"
#include "arch/x86_64/x87.h"
#include "check.h"

#include <stdint.h>
#include <string.h>

static GuestCpuModel model_of(GuestCpuVendor vendor) {
    GuestCpuModel model;
    guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V2, NULL, NULL);
    model.vendor = vendor;
    return model;
}

static void state_for(X86CpuState *s, X86CpuEnv *env, const GuestCpuModel *model) {
    *env = (X86CpuEnv){.cpu = model};
    x86_cpu_state_init(s, env);
}

static uint64_t ld(const unsigned char *p, unsigned n) {
    uint64_t v = 0;
    memcpy(&v, p, n);
    return v;
}

// ---- DPPS, DPPD ----------------------------------------------------------------------------------

// Lane i of the destination is a quiet NaN of payload i + 1 where bit i of `nans` is set, else 1.0;
// the source is 1.0 everywhere: the products are the destination's lanes.
static void dpps(X86CpuState *s, unsigned nans, uint32_t out[4]) {
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t a = nans >> i & 1 ? 0x7fc00000u | (i + 1) : 0x3f800000u, b = 0x3f800000u;
        memcpy(s->fx + X86_FX_XMM + 4 * i, &a, 4);
        memcpy(s->fx + X86_FX_XMM + 16 + 4 * i, &b, 4);
    }
    x86_sse_helper.fn(s, X86_SSE_DPPS, X86_SLOT_XMM(1), 0xff);
    for (unsigned i = 0; i < 4; ++i) out[i] = (uint32_t)ld(s->fx + X86_FX_XMM + 4 * i, 4);
}

static void dppd(X86CpuState *s, unsigned nans, uint64_t out[2]) {
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t a = nans >> i & 1 ? UINT64_C(0x7ff8000000000000) | (i + 1) : UINT64_C(0x3ff0000000000000);
        uint64_t b = UINT64_C(0x3ff0000000000000);
        memcpy(s->fx + X86_FX_XMM + 8 * i, &a, 8);
        memcpy(s->fx + X86_FX_XMM + 16 + 8 * i, &b, 8);
    }
    x86_sse_helper.fn(s, X86_SSE_DPPD, X86_SLOT_XMM(1), 0x33);
    for (unsigned i = 0; i < 2; ++i) out[i] = ld(s->fx + X86_FX_XMM + 8 * i, 8);
}

// The payload of each lane's NaN (0: not a NaN), for each subset of NaN products: Intel's as an
// Intel Xeon gives them (dpps $0xff).
static const uint8_t intel_dpps[16][4] = {
    {0, 0, 0, 0}, {1, 1, 1, 1}, {2, 2, 2, 2}, {2, 1, 2, 1}, {3, 3, 3, 3}, {1, 1, 3, 3}, {2, 2, 3, 3}, {2, 1, 3, 3},
    {4, 4, 4, 4}, {1, 1, 4, 4}, {2, 2, 4, 4}, {2, 1, 4, 4}, {4, 3, 4, 3}, {1, 1, 4, 3}, {2, 2, 4, 3}, {2, 1, 4, 3},
};
static const uint8_t intel_dppd[4][2] = {{0, 0}, {1, 1}, {2, 2}, {1, 2}};

// AMD's (the SDM's order, measured): the first NaN of p0, p1, then of p2, p3, the same in every lane.
static unsigned amd_dpps(unsigned nans) {
    for (unsigned i = 0; i < 4; ++i)
        if (nans >> i & 1) return i + 1;
    return 0;
}

// DPPS $0xff of `a` and `b`: each lane's product is a[i] * b[i].
static void dpps_of(X86CpuState *s, const uint32_t a[4], const uint32_t b[4], uint32_t out[4]) {
    memcpy(s->fx + X86_FX_XMM, a, 16);
    memcpy(s->fx + X86_FX_XMM + 16, b, 16);
    x86_sse_helper.fn(s, X86_SSE_DPPS, X86_SLOT_XMM(1), 0xff);
    memcpy(out, s->fx + X86_FX_XMM, 16);
}

static void check_dpp(void) {
    for (int amd = 0; amd <= 1; ++amd) {
        GuestCpuModel model = model_of(amd ? GUEST_CPU_VENDOR_AMD : GUEST_CPU_VENDOR_INTEL);
        X86CpuState s;
        X86CpuEnv env;
        state_for(&s, &env, &model);
        for (unsigned nans = 0; nans < 16; ++nans) {
            uint32_t got[4];
            dpps(&s, nans, got);
            for (unsigned i = 0; i < 4; ++i) {
                unsigned want = amd ? amd_dpps(nans) : intel_dpps[nans][i];
                uint32_t expected = want ? 0x7fc00000u | want : 0x40800000u; // 4.0 without a NaN
                if (got[i] != expected)
                    fprintf(stderr, "%s dpps nans %x lane %u: %08x, expected %08x\n", amd ? "AMD" : "Intel", nans, i,
                            got[i], expected);
                CHECK_EQ(got[i], expected);
            }
        }
        // NaNs in both operands (the probe's "dpps mixed"): the products are NaN 0x22,
        // 1, NaN 0x11, NaN 0x44. Both rows are measured.
        static const uint32_t a[4] = {0x3f800000u, 0x3f800000u, 0x7fc00011u, 0x3f800000u};
        static const uint32_t b[4] = {0x7fc00022u, 0x3f800000u, 0x3f800000u, 0x7fc00044u};
        static const uint32_t mixed[2][4] = {{0x7fc00022u, 0x7fc00022u, 0x7fc00044u, 0x7fc00011u},
                                             {0x7fc00022u, 0x7fc00022u, 0x7fc00022u, 0x7fc00022u}};
        uint32_t got_mixed[4];
        dpps_of(&s, a, b, got_mixed);
        for (unsigned i = 0; i < 4; ++i) CHECK_EQ(got_mixed[i], mixed[amd][i]);
        for (unsigned nans = 0; nans < 4; ++nans) {
            uint64_t got[2];
            dppd(&s, nans, got);
            for (unsigned i = 0; i < 2; ++i) {
                unsigned want = amd ? (nans & 1 ? 1 : nans & 2 ? 2 : 0) : intel_dppd[nans][i];
                uint64_t expected = want ? UINT64_C(0x7ff8000000000000) | want : UINT64_C(0x4000000000000000);
                CHECK(got[i] == expected);
            }
        }
    }
}

// ---- The x87 pointers ----------------------------------------------------------------------------

enum { FOP = 6, FIP = 8, FDP = 16 };

// FXRSTOR64 of an image with FOP, FIP and FDP set and the FPU otherwise as FNINIT leaves it, with
// FSW.ES `pending` (an unmasked invalid operation).
static void fxrstor_with_pointers(X86CpuState *s, int pending) {
    unsigned char *image = s->scratch;
    memset(image, 0, 512);
    uint16_t fcw = pending ? 0x37e : 0x37f, fsw = pending ? 0x81 : 0, fop = 0x5a5;
    uint64_t fip = UINT64_C(0x123456789a), fdp = UINT64_C(0x55aa55aa55);
    uint32_t mxcsr = 0x1f80;
    memcpy(image, &fcw, 2), memcpy(image + 2, &fsw, 2), memcpy(image + FOP, &fop, 2);
    memcpy(image + FIP, &fip, 8), memcpy(image + FDP, &fdp, 8), memcpy(image + 24, &mxcsr, 4);
    x86_x87_helper.fn(s, X86_X87_FXSAVE | X86_X87_REX_W | X86_X87_MEM | 1u << 3, 0x1000, 0);
}

// FXSAVE64: the image the store helper prepares.
static const unsigned char *fxsave(X86CpuState *s) {
    CHECK(x86_x87_store_helper.fn(s, X86_X87_FXSAVE | X86_X87_REX_W | X86_X87_MEM, 0x2000, 0) == 1);
    return s->scratch;
}

static void check_x87(void) {
    for (int amd = 0; amd <= 1; ++amd) {
        GuestCpuModel model = model_of(amd ? GUEST_CPU_VENDOR_AMD : GUEST_CPU_VENDOR_INTEL);
        X86CpuState s;
        X86CpuEnv env;
        state_for(&s, &env, &model);

        // FXRSTOR without ES: both load the pointers; AMD's FXSAVE then stores none, and its
        // FNSTENV shows them (measured on the EPYC: fip 3456789a, fop 5a5, fdp aa55aa55).
        fxrstor_with_pointers(&s, 0);
        CHECK(ld(s.fx + FIP, 8) == UINT64_C(0x123456789a));
        CHECK(ld(s.fx + FDP, 8) == UINT64_C(0x55aa55aa55));
        CHECK(ld(s.fx + FOP, 2) == 0x5a5);
        const unsigned char *image = fxsave(&s);
        CHECK(ld(image + FIP, 8) == (amd ? 0 : UINT64_C(0x123456789a)));
        CHECK(ld(image + FDP, 8) == (amd ? 0 : UINT64_C(0x55aa55aa55)));
        CHECK(ld(image + FOP, 2) == (amd ? 0 : 0x5a5));
        CHECK(x86_x87_store_helper.fn(&s, 0x130 | X86_X87_MEM, 0x6000, 0) == 1); // FNSTENV
        CHECK(ld(s.scratch + 12, 4) == 0x3456789au);
        CHECK((ld(s.scratch + 16, 4) >> 16 & 0x7ff) == 0x5a5u);
        CHECK(ld(s.scratch + 20, 4) == 0xaa55aa55u);
        // With ES both load them, and both FXSAVEs store them.
        fxrstor_with_pointers(&s, 1);
        CHECK(ld(s.fx + FIP, 8) == UINT64_C(0x123456789a));
        image = fxsave(&s);
        CHECK(ld(image + FIP, 8) == UINT64_C(0x123456789a));
        CHECK(ld(image + FDP, 8) == UINT64_C(0x55aa55aa55));
        CHECK(ld(image + FOP, 2) == 0x5a5);

        // FLD m32 (D9 /0, ModRM 0x00) at 0x4000, without an exception: AMD's sets FOP and FDP.
        state_for(&s, &env, &model);
        uint64_t fip = UINT64_C(0x401000);
        memcpy(s.fx + FIP, &fip, 8); // the front end's, after the instruction
        x86_x87_helper.fn(&s, 0x100 | X86_X87_MEM, 0x4000, 0x3fc00000u);
        CHECK(ld(s.fx + FOP, 2) == (amd ? 0x100 : 0));
        CHECK(ld(s.fx + FDP, 8) == (amd ? 0x4000 : 0));
        // FNSTCW (D9 /7) is a control instruction: it changes neither.
        x86_x87_helper.fn(&s, 0x138 | X86_X87_MEM, 0x5000, 0);
        CHECK(ld(s.fx + FDP, 8) == (amd ? 0x4000 : 0));
        // FXSAVE without ES: AMD's stores no pointers, Intel's stores FIP (and its FOP and FDP).
        image = fxsave(&s);
        CHECK(ld(image + FIP, 8) == (amd ? 0 : fip));
        CHECK(ld(image + FOP, 2) == 0);
        CHECK(ld(image + FDP, 8) == 0);
        // The state keeps them: FNSTENV (D9 /6) shows them.
        CHECK(x86_x87_store_helper.fn(&s, 0x130 | X86_X87_MEM, 0x6000, 0) == 1);
        uint32_t env_fip, env_fop, env_fdp;
        memcpy(&env_fip, s.scratch + 12, 4), memcpy(&env_fop, s.scratch + 16, 4), memcpy(&env_fdp, s.scratch + 20, 4);
        CHECK(env_fip == (uint32_t)fip);
        CHECK((env_fop >> 16 & 0x7ff) == (amd ? 0x100u : 0));
        CHECK(env_fdp == (amd ? 0x4000u : 0));
        // Their selectors: Intel's 0; AMD's 64-bit code's CS and DS (measured: 0x33 and 0), and
        // 32-bit code's (measured: 0x23 and 0x2b), here also in the 32-bit FXSAVE's image with ES.
        CHECK((env_fop & 0xffff) == (amd ? 0x33u : 0));
        CHECK((ld(s.scratch + 24, 4) & 0xffff) == 0);
        s.compat = 1;
        CHECK(x86_x87_store_helper.fn(&s, 0x130 | X86_X87_MEM, 0x6000, 0) == 1);
        CHECK((ld(s.scratch + 16, 4) & 0xffff) == (amd ? 0x23u : 0));
        CHECK((ld(s.scratch + 24, 4) & 0xffff) == (amd ? 0x2bu : 0));
        fxrstor_with_pointers(&s, 1);
        CHECK(x86_x87_store_helper.fn(&s, X86_X87_FXSAVE | X86_X87_MEM, 0x2000, 0) == 1); // 32-bit FXSAVE
        CHECK(ld(s.scratch + FIP, 4) == 0x3456789au && ld(s.scratch + FDP, 4) == 0xaa55aa55u);
        CHECK(ld(s.scratch + 12, 2) == (amd ? 0x23u : 0) && ld(s.scratch + 20, 2) == (amd ? 0x2bu : 0));
        s.compat = 0;
    }
}

// ---- The shadow engine's x87 pointers across a host signal ------------------------------------

static X86ThreadState thread; // large: not on the stack

static void check_resume(void) {
    unsigned char *image = x86_xsave_area(&thread);
    memset(image, 0, 576);
    uint16_t fcw = 0x37f, fsw = 0x2800, fop = 0x305;
    uint64_t fip = UINT64_C(0x200100ab), fdp = UINT64_C(0x34001008), bv = 3;
    memcpy(image, &fcw, 2), memcpy(image + 2, &fsw, 2), image[4] = 0xe0, memcpy(image + FOP, &fop, 2);
    memcpy(image + FIP, &fip, 8), memcpy(image + FDP, &fdp, 8), memcpy(image + 512, &bv, 8);
    memset(image + 32 + 16 * 5, 0x41, 10); // ST(5)..ST(7) hold values
    memset(image + 32 + 16 * 6, 0x42, 10);
    memset(image + 32 + 16 * 7, 0x43, 10);
    unsigned char fx[512];
    // What an AMD host's kernel saves: the same registers, no pointers.
#define HOST_IMAGE() (memcpy(fx, image, 512), memset(fx + FOP, 0, 18))
    thread.x87_capture = 0; // an Intel guest: as the host saved it
    HOST_IMAGE();
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == 0);
    thread.x87_capture = 1;
    HOST_IMAGE();
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == fip && ld(fx + FDP, 8) == fdp && ld(fx + FOP, 2) == fop);
    // An x87 instruction ran in translated code since the thread entered: its note, newer than the
    // image, gives the pointers; FIP alone when the instruction had no memory operand.
    unsigned char *note = thread.x87_note;
    uint64_t nfip = UINT64_C(0x8049000), nfdp = UINT64_C(0x804a010);
    uint16_t nfop = 0x105;
    memcpy(note + X86_X87_NOTE_FIP, &nfip, 8), memcpy(note + X86_X87_NOTE_FOP, &nfop, 2);
    note[X86_X87_NOTE_FIP_SET] = 1;
    HOST_IMAGE();
    fx[32] ^= 1;
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == nfip && ld(fx + FOP, 2) == nfop && ld(fx + FDP, 8) == fdp);
    memcpy(note + X86_X87_NOTE_FDP, &nfdp, 8);
    note[X86_X87_NOTE_FDP_SET] = 1;
    HOST_IMAGE();
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == nfip && ld(fx + FOP, 2) == nfop && ld(fx + FDP, 8) == nfdp);
    // ES set: the host stored them itself (here 0, kept), whatever the note says.
    HOST_IMAGE();
    fx[2] |= 0x80;
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == 0);
    note[X86_X87_NOTE_FIP_SET] = note[X86_X87_NOTE_FDP_SET] = 0; // the exit stub's clearing
    // The host's image has pointers (an Intel host's): kept.
    HOST_IMAGE();
    uint64_t other = 0x1234;
    memcpy(fx + FIP, &other, 8);
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == other && ld(fx + FDP, 8) == 0);
    // The x87 state initial in the thread state's image (XSTATE_BV bit 0 clear): nothing to give.
    bv = 2;
    memcpy(image + 512, &bv, 8);
    HOST_IMAGE();
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == 0);
    // ... but a note still does.
    note[X86_X87_NOTE_FIP_SET] = 1;
    HOST_IMAGE();
    x86_resume_x87_pointers(&thread, fx);
    CHECK(ld(fx + FIP, 8) == nfip && ld(fx + FDP, 8) == 0);
    note[X86_X87_NOTE_FIP_SET] = 0;
#undef HOST_IMAGE
}

// ---- DAA, DAS, AAA, AAS, AAM, AAD (arch/x86_64/bcd.h) ------------------------------------------------

// Over tests/linux/compat.c's inputs (case bcd: AL, CF, AF, the other arithmetic flags all clear
// or all set, AH 0, 0x7f, 0x80 or 0xff), the hash of AX and the arithmetic flags after each, as
// that case hashes them: against what the case printed natively on a Xeon (Intel) and on the CI's
// EPYC 9754 (AMD, Zen 4c) (refactor/37-ir.md, 11.6).
static void check_bcd(void) {
    static const struct {
        uint8_t op, imm;
        uint64_t intel, amd;
    } ops[] = {
        {0x27, 0, UINT64_C(0x40297e78441efb25), UINT64_C(0x7265c50f341efb25)},    // DAA
        {0x2f, 0, UINT64_C(0x7559439499ca4925), UINT64_C(0x8fed7d7989ca4925)},    // DAS
        {0x37, 0, UINT64_C(0xf6846f11eafd5325), UINT64_C(0x304fa81d65655325)},    // AAA
        {0x3f, 0, UINT64_C(0xe9deba5b507c2b25), UINT64_C(0x86210c78c0d42b25)},    // AAS
        {0xd4, 10, UINT64_C(0xac645bb7eb15f925), UINT64_C(0xac645bb7eb15f925)},   // AAM
        {0xd5, 10, UINT64_C(0xb891f36950bb3325), UINT64_C(0xb891f36950bb3325)},   // AAD
        {0xd4, 0xc8, UINT64_C(0x29707455939cd725), UINT64_C(0x29707455939cd725)}, // AAM 0xc8
        {0xd5, 0x12, UINT64_C(0xd7844e792a8bb325), UINT64_C(0xd7844e792a8bb325)}, // AAD 0x12
    };
    static const uint8_t ahs[4] = {0x00, 0x7f, 0x80, 0xff};
    for (size_t k = 0; k < sizeof ops / sizeof ops[0]; ++k)
        for (int amd = 0; amd < 2; ++amd) {
            uint64_t hash = UINT64_C(0xcbf29ce484222325);
            for (uint32_t i = 0; i < 8192; ++i) {
                uint16_t ax = (uint16_t)(ahs[(i >> 11) & 3] << 8 | (i & 0xff));
                uint32_t flags = 0x202 | (i & 0x100 ? X86_BCD_CF : 0) | (i & 0x200 ? X86_BCD_AF : 0) |
                                 (i & 0x400 ? X86_BCD_SF | X86_BCD_ZF | X86_BCD_PF | X86_BCD_OF : 0);
                CHECK(x86_bcd(ops[k].op, ops[k].imm, amd, &ax, &flags) == 0);
                hash = (hash ^ (ax | (flags & X86_BCD_FLAGS) << 16)) * UINT64_C(0x100000001b3);
            }
            if (hash != (amd ? ops[k].amd : ops[k].intel)) {
                fprintf(stderr, "bcd %02x/%02x %s: %016llx\n", ops[k].op, ops[k].imm, amd ? "amd" : "intel",
                        (unsigned long long)hash);
                ++check_failures;
            }
        }
    uint16_t ax = 0x1234;
    uint32_t flags = 0x202;
    CHECK(x86_bcd(0xd4, 0, 0, &ax, &flags) == -1 && ax == 0x1234 && flags == 0x202); // AAM 0: #DE
}

// ---- Signal frames and CPUID ---------------------------------------------------------------------

static void check_model(void) {
    GuestCpuModel intel = model_of(GUEST_CPU_VENDOR_INTEL), amd = model_of(GUEST_CPU_VENDOR_AMD);
    GuestSignalLayout layout;
    guest_signal_layout(&intel, &layout);
    CHECK(!layout.x87_pointers_on_error);
    guest_signal_layout(&amd, &layout);
    CHECK(layout.x87_pointers_on_error);

    CHECK(guest_cpu_x86_vendor_of(0x756e6547u, 0x49656e69u, 0x6c65746eu) == GUEST_CPU_VENDOR_INTEL);
    CHECK(guest_cpu_x86_vendor_of(0x68747541u, 0x69746e65u, 0x444d4163u) == GUEST_CPU_VENDOR_AMD);
    CHECK(guest_cpu_x86_vendor_of(0x6f677948u, 0x6e65476eu, 0x656e6975u) == GUEST_CPU_VENDOR_AMD);
    // Leaf 0: the model's vendor on the other's host; a host it does not tell apart stays.
    uint32_t regs[4] = {0x10, 0x68747541u, 0x444d4163u, 0x69746e65u}; // AuthenticAMD: EAX, EBX, ECX, EDX
    guest_cpu_x86_cpuid(&intel, 0, 0, regs);
    CHECK(regs[0] == 0x10 && regs[1] == 0x756e6547u && regs[3] == 0x49656e69u && regs[2] == 0x6c65746eu);
    guest_cpu_x86_cpuid(&amd, 0, 0, regs);
    CHECK(regs[1] == 0x68747541u && regs[3] == 0x69746e65u && regs[2] == 0x444d4163u);
    uint32_t none[4] = {0, 0, 0, 0};
    guest_cpu_x86_cpuid(&amd, 0, 0, none);
    CHECK(!none[0] && !none[1] && !none[2] && !none[3]);
    // A model made from a host takes its vendor.
    GuestCpuModel host = intel, made;
    host.baseline = GUEST_CPU_HOST;
    host.vendor = GUEST_CPU_VENDOR_AMD;
    CHECK(!guest_cpu_model_init(&made, GUEST_X86_64, GUEST_CPU_X86_64_V1, &host, NULL));
    CHECK(made.vendor == GUEST_CPU_VENDOR_AMD);
    CHECK(!guest_cpu_model_init(&made, GUEST_X86_64, GUEST_CPU_X86_64_V1, NULL, NULL));
    CHECK(made.vendor == GUEST_CPU_VENDOR_INTEL);
    // Its signature too; leaf 1's EAX is the model's, the host's only where it has none.
    host.signature = 0x00a00f11;
    CHECK(!guest_cpu_model_init(&made, GUEST_X86_64, GUEST_CPU_X86_64_V1, &host, NULL));
    CHECK(made.signature == 0x00a00f11);
    uint32_t leaf1[4] = {0x000306c3, 0x00010800, 0xffffffffu, 0xffffffffu};
    guest_cpu_x86_cpuid(&made, 1, 0, leaf1);
    CHECK(leaf1[0] == 0x00a00f11 && leaf1[1] == 0x00010800);
    made.signature = 0;
    leaf1[0] = 0x000306c3;
    guest_cpu_x86_cpuid(&made, 1, 0, leaf1);
    CHECK(leaf1[0] == 0x000306c3);
    CHECK(!strcmp(guest_cpu_vendor_name(GUEST_CPU_VENDOR_AMD), "AuthenticAMD") &&
          !strcmp(guest_cpu_vendor_name(GUEST_CPU_VENDOR_INTEL), "GenuineIntel"));
}

// ---- PUSH of a segment register in 32-bit code ---------------------------------------------------

enum { PUSH_PC = 0x1000, PUSH_STACK = 0x8000 };
static const unsigned char push_code[] = {0x1e, 0x0f, 0xa8}; // push %ds; push %gs
static uint32_t push_slots[4];

static size_t push_fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    (void)ctx;
    if (pc < PUSH_PC || pc >= PUSH_PC + sizeof(push_code)) return 0;
    size_t n = PUSH_PC + sizeof(push_code) - pc;
    n = n < max ? n : max;
    memcpy(buf, push_code + (pc - PUSH_PC), n);
    return n;
}

static int push_access(uint64_t addr, size_t size) {
    return addr >= PUSH_STACK && addr + size <= PUSH_STACK + sizeof(push_slots) ? 0 : IR_FAULT_MAPERR;
}
static int push_read(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx;
    int fault = push_access(addr, size);
    if (!fault) memcpy(out, (unsigned char *)push_slots + (addr - PUSH_STACK), size);
    return fault;
}
static int push_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx;
    int fault = push_access(addr, size);
    if (!fault) memcpy((unsigned char *)push_slots + (addr - PUSH_STACK), in, size);
    return fault;
}

static void check_push_selector(void) {
    // One block, lifted once, run for a guest of each vendor.
    IrBlock b;
    ir_block_init(&b, &x86_ir_guest);
    X86LiftSource src = {NULL, push_fetch};
    X86LiftOptions options = {.max_insns = 2, .compat = 1};
    CHECK(!x86_lift_block(&b, PUSH_PC, &src, &options));
    IrInterp interp;
    ir_interp_init(&interp);
    IrMemory mem = {NULL, 0, 0, push_read, push_write, NULL};
    for (int amd = 0; amd <= 1; ++amd) {
        GuestCpuModel model = model_of(amd ? GUEST_CPU_VENDOR_AMD : GUEST_CPU_VENDOR_INTEL);
        static X86CpuState s;
        X86CpuEnv env;
        state_for(&s, &env, &model);
        s.compat = 1;
        s.rip = PUSH_PC;
        s.selectors[3] = 0x2b; // DS and GS as in Linux's 32-bit code
        s.selectors[5] = 0x63;
        s.gpr[X86_RSP] = PUSH_STACK + sizeof(push_slots);
        for (unsigned i = 0; i < 4; ++i) push_slots[i] = 0xa5a5a5a5u;
        IrExit exit;
        ir_interp_run(&interp, &b, &s, &mem, &exit);
        CHECK(exit.kind == IR_EXIT_JUMP && exit.pc == PUSH_PC + sizeof(push_code));
        CHECK(s.gpr[X86_RSP] == PUSH_STACK + 8);
        // DS and GS
        CHECK(push_slots[3] == (amd ? 0x2bu : 0xa5a5002bu));
        CHECK(push_slots[2] == (amd ? 0x63u : 0xa5a50063u));
        CHECK(push_slots[1] == 0xa5a5a5a5u && push_slots[0] == 0xa5a5a5a5u);
    }
    ir_interp_destroy(&interp);
    ir_block_destroy(&b);
}

// ---- The 16th byte of an instruction longer than 15 ------------------------------------------------

enum { FETCH_PC = 0x2000 - 15 };
static size_t fetch_reach; // how many bytes from FETCH_PC may be fetched

static size_t prefixes_fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    (void)ctx;
    if (pc < FETCH_PC || pc >= FETCH_PC + fetch_reach) return 0;
    size_t n = FETCH_PC + fetch_reach - pc;
    n = n < max ? n : max;
    memset(buf, 0x66, n); // operand-size prefixes, as many as there are
    return n;
}

static void check_sixteenth_byte(void) {
    static const struct {
        GuestCpuVendor vendor;
        uint32_t signature;
        int fetches;
    } cpus[] = {
        {GUEST_CPU_VENDOR_INTEL, 0x000606a6, 1}, // Ice Lake server (Xeon Platinum 8370C)
        {GUEST_CPU_VENDOR_INTEL, 0x00050657, 1}, // Cascade Lake (a 2.8 GHz Xeon, stepping 7)
        {GUEST_CPU_VENDOR_INTEL, 0x000c06f2, 0}, // Emerald Rapids
        {GUEST_CPU_VENDOR_INTEL, 0x000306c3, 0}, // Haswell, as vmia.wasm shows it: not measured
        {GUEST_CPU_VENDOR_AMD, 0x000606a6, 0},   // AMD's, whatever the number
        {GUEST_CPU_VENDOR_AMD, 0x00a10f11, 0},   // Zen 4 (EPYC 9V74)
        {GUEST_CPU_VENDOR_INTEL, 0, 0},          // not recorded
    };
    IrInterp interp;
    ir_interp_init(&interp);
    IrMemory mem = {NULL, 0, 0, push_read, push_write, NULL};
    for (int reach = 15; reach <= 16; ++reach) {
        // One block, lifted once, run for a guest of each CPU.
        fetch_reach = (size_t)reach;
        IrBlock b;
        ir_block_init(&b, &x86_ir_guest);
        X86LiftSource src = {NULL, prefixes_fetch};
        X86LiftOptions options = {0};
        CHECK(!x86_lift_block(&b, FETCH_PC, &src, &options));
        for (size_t i = 0; i < sizeof cpus / sizeof *cpus; ++i) {
            GuestCpuModel model = model_of(cpus[i].vendor);
            model.signature = cpus[i].signature;
            CHECK(guest_cpu_x86_fetches_16th_byte(&model) == cpus[i].fetches);
            static X86CpuState s;
            X86CpuEnv env;
            state_for(&s, &env, &model);
            s.rip = FETCH_PC;
            CHECK(x86_cpu_run_block(&s, &interp, &b, &mem) == X86_EXIT_TRAP);
            if (reach == 15 && cpus[i].fetches) { // the page fault at the 16th byte
                CHECK(x86_cpu_fetch_faulted(&s));
                CHECK(s.exit_info[0] == 11 && s.exit_info[2] == FETCH_PC + 15 && (uint32_t)s.exit_info[3] == 14);
            } else { // #GP(0): SIGSEGV, SI_KERNEL, no address
                CHECK(!x86_cpu_fetch_faulted(&s));
                CHECK(s.exit_info[0] == 11 && s.exit_info[1] == 0x80 && s.exit_info[2] == 0 &&
                      s.exit_info[3] == 13);
            }
        }
        ir_block_destroy(&b);
    }
    ir_interp_destroy(&interp);
}

int main(void) {
    check_dpp();
    check_x87();
    check_model();
    check_resume();
    check_bcd();
    check_push_selector();
    check_sixteenth_byte();
    printf("vendor rules: %s\n", check_failures ? "FAILED" : "ok");
    return check_failures != 0;
}

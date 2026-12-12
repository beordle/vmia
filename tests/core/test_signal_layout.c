// The signal frame of a guest's CPU model (runtime/abi/signal_layout.h): the fpstate an x86-64
// frame holds, the records of an aarch64 one, and AT_MINSIGSTKSZ, as Linux has them on a CPU of
// the model. The models are named baselines and made-up ones, so the numbers mean the same on
// every host. tests/linux/smoke.c checks the same numbers against the host's own kernel.

#include "abi/signal_layout.h"
#include "check.h"
#include "core/guest.h"

#include <stdlib.h>
#include <string.h>

static GuestCpuModel named(GuestMachine machine, GuestCpuBaseline baseline) {
    GuestCpuModel model;
    CHECK(!guest_cpu_model_init(&model, machine, baseline, NULL, NULL));
    return model;
}

// x86-64: no XSAVE below v3, an FXSAVE image; v3's x87, SSE and AVX; v4's AVX-512 as well, where
// every CPU of the level has its components.
static void test_x86_levels(void) {
    static const struct {
        GuestCpuBaseline baseline;
        uint64_t features;
        uint32_t size, fpstate, min_stack;
    } levels[] = {
        {GUEST_CPU_X86_64_V1, 0, 512, 512, 1440},
        {GUEST_CPU_X86_64_V2, 0, 512, 512, 1440},
        {GUEST_CPU_X86_64_V3, 0x7, 832, 836, 1776},
        {GUEST_CPU_X86_64_V4, 0xe7, 2688, 2692, 3632},
    };
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); ++i) {
        GuestCpuModel model = named(GUEST_X86_64, levels[i].baseline);
        GuestSignalLayout layout;
        CHECK_EQ(guest_signal_layout(&model, &layout), 0);
        CHECK_EQ(layout.machine, GUEST_X86_64);
        CHECK_EQ(layout.xstate.features, levels[i].features);
        CHECK_EQ(layout.xstate.size, levels[i].size);
        CHECK_EQ(guest_signal_x86_fpstate_bytes(&layout), levels[i].fpstate);
        CHECK_EQ(layout.min_stack, levels[i].min_stack);
        // The auxiliary vector says the same.
        GuestCpuAux aux;
        guest_cpu_auxv(&model, &aux);
        CHECK_EQ(aux.minsigstksz, levels[i].min_stack);
        // The frame's components are where the guest's CPUID puts them.
        for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
            uint32_t regs[4] = {0};
            guest_cpu_x86_cpuid(&model, 0xd, c, regs);
            CHECK_EQ(regs[0], layout.xstate.bytes[c]);
            CHECK_EQ(regs[1], layout.xstate.offset[c]);
        }
        uint32_t regs[4] = {0};
        guest_cpu_x86_cpuid(&model, 0xd, 0, regs);
        CHECK_EQ(regs[0] | (uint64_t)regs[3] << 32, levels[i].features);
    }
    GuestCpuModel v4 = named(GUEST_X86_64, GUEST_CPU_X86_64_V4);
    GuestSignalLayout layout;
    guest_signal_layout(&v4, &layout);
    CHECK_EQ(layout.xstate.offset[2], 576);
    CHECK_EQ(layout.xstate.offset[5], 1088);
    CHECK_EQ(layout.xstate.offset[6], 1152);
    CHECK_EQ(layout.xstate.offset[7], 1664);
    CHECK_EQ(layout.xstate.bytes[7], 1024);
}

// A CPU with PKRU and AMX (XCR0 0x602e7): AT_MINSIGSTKSZ counts the tile data, which a frame
// leaves out until the process asks for it. 11952 is what Linux gives on such a CPU.
static void test_x86_dynamic(void) {
    GuestCpuModel model = named(GUEST_X86_64, GUEST_CPU_X86_64_V4);
    model.words[GUEST_CPU_X86_XCR0] = 0x602e7;
    GuestSignalLayout layout;
    CHECK_EQ(guest_signal_layout(&model, &layout), 0);
    CHECK_EQ(layout.min_stack, 11952);
    CHECK_EQ(layout.xstate.features, 0x202e7);
    CHECK_EQ(layout.xstate.size, 2816); // XTILECFG ends it
    CHECK_EQ(layout.xstate.offset[9], 2688);
    CHECK_EQ(layout.xstate.offset[18], 0);
    GuestX86Xstate all;
    guest_cpu_x86_xstate(&model, &all);
    CHECK_EQ(all.features, 0x602e7);
    CHECK_EQ(all.size, 11008);
    // No XSAVE (OSXSAVE clear): no component, whatever the XCR0 word says.
    model.words[GUEST_CPU_X86_LEAF1] &= ~(UINT64_C(1) << (32 + 27));
    guest_cpu_x86_xstate(&model, &all);
    CHECK_EQ(all.features, 0);
    CHECK_EQ(all.size, 512);
}

// The host baseline: the host's own area, less what Linux leaves out of frames. Whatever the host,
// the frame's size is where its last component ends, and the components are where CPUID says.
static void test_x86_host(void) {
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_X86_64, &host)) return; // not an x86-64 host
    GuestSignalLayout layout;
    CHECK_EQ(guest_signal_layout(&host, &layout), 0);
    GuestX86Xstate own;
    CHECK_EQ(guest_cpu_x86_host_xstate(&own), 0);
    CHECK_EQ(layout.xstate.features, own.features & ~(UINT64_C(1) << GUEST_X86_XTILEDATA));
    uint32_t end = layout.xstate.features ? 576 : 512;
    for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
        if (!(layout.xstate.features >> c & 1)) continue;
        CHECK_EQ(layout.xstate.offset[c], own.offset[c]);
        if (layout.xstate.offset[c] + layout.xstate.bytes[c] > end) end = layout.xstate.offset[c] + layout.xstate.bytes[c];
    }
    CHECK_EQ(layout.xstate.size, end);
    CHECK(layout.min_stack >= 1440 && layout.min_stack % 16 == 0);
}

// aarch64: fpsimd_context, esr_context and the terminator fit struct rt_sigframe's __reserved, so
// AT_MINSIGSTKSZ is the frame, its record and alignment: 4720, as on Linux without SVE or SME. A
// model with SVE cannot be laid out (no model the translator makes has it).
static void test_aarch64(void) {
    static const GuestCpuBaseline baselines[] = {GUEST_CPU_ARMV8, GUEST_CPU_ARMV8_CRYPTO, GUEST_CPU_ARMV8_CRYPTO_LSE};
    for (size_t i = 0; i < sizeof(baselines) / sizeof(baselines[0]); ++i) {
        GuestCpuModel model = named(GUEST_AARCH64, baselines[i]);
        GuestSignalLayout layout;
        CHECK_EQ(guest_signal_layout(&model, &layout), 0);
        CHECK_EQ(layout.machine, GUEST_AARCH64);
        CHECK_EQ(layout.min_stack, 4720);
        GuestCpuAux aux;
        guest_cpu_auxv(&model, &aux);
        CHECK_EQ(aux.minsigstksz, 4720);
    }
    GuestCpuModel sve = named(GUEST_AARCH64, GUEST_CPU_ARMV8);
    sve.words[GUEST_CPU_AARCH64_HWCAP] |= UINT64_C(1) << (GUEST_A64_SVE % 64);
    GuestSignalLayout layout;
    CHECK_EQ(guest_signal_layout(&sve, &layout), -1);
}

// The auxiliary vector carries AT_MINSIGSTKSZ (51) with the CPU's other entries.
static void test_auxv(void) {
    enum { AT_MINSIGSTKSZ = 51 };
    unsigned char *storage = calloc(1, 8192);
    GuestRegion stack = {.start = {0x7f0000000000}, .size = 8192, .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.stack = stack, .page_size = 4096};
    ElfImage image;
    memset(&image, 0, sizeof(image));
    unsigned char random[16] = {0};
    char *argv[] = {"program", NULL};
    char *envp[] = {NULL};
    GuestCpuModel v3 = named(GUEST_X86_64, GUEST_CPU_X86_64_V3);
    GuestCpuAux aux;
    guest_cpu_auxv(&v3, &aux);
    GuestAddress sp;
    CHECK_EQ(guest_initial_stack(&image, &memory, storage, (GuestAddress){0}, (GuestAddress){0}, &aux, random,
                                 "/program", 1, argv, 0, envp, &sp),
             0);
    CHECK_EQ(memory.start_stack.value, sp.value);
    const uint64_t *words = (const uint64_t *)(storage + (sp.value - stack.start.value));
    words += 1 + 1 + 1 + 1; // argc, argv[0], NULL, envp's NULL
    uint64_t found = 0;
    for (; words[0]; words += 2)
        if (words[0] == AT_MINSIGSTKSZ) found = words[1];
    CHECK_EQ(found, 1776);
    free(storage);
}

int main(void) {
    test_x86_levels();
    test_x86_dynamic();
    test_x86_host();
    test_aarch64();
    test_auxv();
    return check_result();
}

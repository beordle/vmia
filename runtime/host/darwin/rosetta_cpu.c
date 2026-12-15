// What Rosetta 2 runs, for the record of the host's CPU (abi/cpu_model.h, guest_host_cpu_set_refine).
//
// Under Rosetta (sysctl.proc_translated 1) CPUID does not say what Rosetta runs, and Rosetta does
// not run all it says. Measured on GitHub's macOS 15.8.3 and 26.7.3 runners (Apple M1, virtual):
// both run AVX, AVX2, FMA, F16C, BMI1, BMI2, LZCNT and MOVBE and CPUID reports none of them, nor
// OSXSAVE; both raise SIGILL on ADX, SHA, VAES and AVX-512; macOS 15 raises it on XGETBV, XSAVE,
// XSAVEOPT, XSAVEC and XSAVES, and answers 0 to all of CPUID 0xd; macOS 26 runs XGETBV (XCR0 7)
// and XSAVE but not XSAVEOPT or XSAVEC. FXSAVE runs on both. Go enables AVX on the same condition
// (src/internal/cpu/cpu_x86_darwin.go). The record is then, once, as the x86_64 slice of vmia starts
// (a constructor, before any thread or probe):
//
//   - CPUID's, plus from Darwin 24 (macOS 15) on, each of the measured features above that runs
//     here (one instruction each, SIGILL caught): one that faults stays out;
//   - less ADX and SHA when they fault, should CPUID say them;
//   - the XSAVE family the same on every macOS: emulated (GuestHostCpu.xsave_emulated), with XSAVE,
//     OSXSAVE and XSAVEOPT, XCR0 x87, SSE and AVX (where AVX runs) in the standard layout, which is
//     what the engine gives the guest without the host's XSAVE (engine/shadow/x86_64_system.c).
//
// So a guest of the x86-64-v3-crypto baseline, a Linux vmia's default, runs here, and a snapshot of
// one restores. Natively (an Intel Mac) nothing changes. `vmia run --cpu host ... cat /proc/cpuinfo`
// shows the record; tests/release/macos_cross.sh prints it beside probes of its own (refactor/06-hosts.md
// section 6.4.7).

#include "abi/cpu_model.h"

#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define BIT(n) (UINT64_C(1) << (n))
#define HIGH(n) BIT(32 + (n))

// One feature: the word of the record and its bit, and the instruction that shows it.
typedef enum {
    PROBE_FMA,
    PROBE_AVX,
    PROBE_AVX2,
    PROBE_BMI1,
    PROBE_BMI2,
    PROBE_F16C,
    PROBE_LZCNT,
    PROBE_MOVBE,
    PROBE_ADDED = PROBE_MOVBE, // the last of those Rosetta runs unreported (from Darwin 24)
    PROBE_ADX,
    PROBE_SHA,
    PROBE_COUNT,
} Probe;

static const struct {
    unsigned word;
    uint64_t bit;
} probe_bits[PROBE_COUNT] = {
    [PROBE_FMA] = {GUEST_CPU_X86_LEAF1, HIGH(12)},   [PROBE_AVX] = {GUEST_CPU_X86_LEAF1, HIGH(28)},
    [PROBE_AVX2] = {GUEST_CPU_X86_LEAF7, BIT(5)},    [PROBE_BMI1] = {GUEST_CPU_X86_LEAF7, BIT(3)},
    [PROBE_BMI2] = {GUEST_CPU_X86_LEAF7, BIT(8)},    [PROBE_F16C] = {GUEST_CPU_X86_LEAF1, HIGH(29)},
    [PROBE_LZCNT] = {GUEST_CPU_X86_EXT1, HIGH(5)},   [PROBE_MOVBE] = {GUEST_CPU_X86_LEAF1, HIGH(22)},
    [PROBE_ADX] = {GUEST_CPU_X86_LEAF7, BIT(19)},    [PROBE_SHA] = {GUEST_CPU_X86_LEAF7, BIT(29)},
};

static struct {
    int done;     // the probes ran (under Rosetta only)
    int darwin;   // kern.osrelease's major number
    uint32_t ran; // which ran, a bit per Probe
} rosetta;

static sigjmp_buf probe_return;

static void probe_fault(int signal) {
    (void)signal;
    siglongjmp(probe_return, 1);
}

// Runs probe `which`; 1 when it ran as the feature has it.
static int run(Probe which) {
    volatile uint32_t value = 1;
    if (sigsetjmp(probe_return, 1)) return 0;
    switch (which) {
    case PROBE_FMA: __asm__ volatile("vfmadd231ps %%xmm0, %%xmm0, %%xmm0" ::: "xmm0"); break;
    case PROBE_AVX: __asm__ volatile("vaddps %%ymm0, %%ymm0, %%ymm0" ::: "xmm0"); break;
    case PROBE_AVX2: __asm__ volatile("vpaddd %%ymm0, %%ymm0, %%ymm0" ::: "xmm0"); break;
    case PROBE_BMI1: __asm__ volatile("andn %%eax, %%eax, %%eax" ::: "eax", "cc"); break;
    case PROBE_BMI2: __asm__ volatile("pdep %%eax, %%eax, %%eax" ::: "eax"); break;
    case PROBE_F16C: __asm__ volatile("vcvtph2ps %%xmm0, %%xmm0" ::: "xmm0"); break;
    case PROBE_LZCNT: {
        // Without LZCNT the encoding is BSR's, which does not fault: LZCNT of 1 is 31, BSR's 0.
        uint32_t result = value;
        __asm__ volatile("lzcnt %1, %0" : "=r"(result) : "r"(result) : "cc");
        return result == 31;
    }
    case PROBE_MOVBE: {
        uint32_t result;
        __asm__ volatile("movbe %1, %0" : "=r"(result) : "m"(value));
        return result == 0x01000000u;
    }
    case PROBE_ADX: __asm__ volatile("adcx %%eax, %%eax" ::: "eax", "cc"); break;
    case PROBE_SHA: __asm__ volatile("sha1nexte %%xmm0, %%xmm0" ::: "xmm0"); break;
    default: return 0;
    }
    return 1;
}

static void refine(GuestHostCpu *cpu) {
    if (!rosetta.done || !cpu->model_known || cpu->model.machine != GUEST_X86_64) return;
    uint64_t *words = cpu->model.words;
    for (unsigned probe = 0; probe < PROBE_COUNT; ++probe) {
        int ran = rosetta.ran >> probe & 1;
        if (probe <= PROBE_ADDED && ran && rosetta.darwin >= 24) words[probe_bits[probe].word] |= probe_bits[probe].bit;
        if (!ran) words[probe_bits[probe].word] &= ~probe_bits[probe].bit;
    }
    // The XSAVE family, emulated: x87, SSE and AVX where AVX runs, in the standard format.
    int avx = (words[GUEST_CPU_X86_LEAF1] & HIGH(28)) != 0;
    uint64_t xcr0 = avx ? 7u : 3u;
    cpu->xsave_emulated = 1;
    words[GUEST_CPU_X86_XCR0] = xcr0;
    words[GUEST_CPU_X86_LEAF1] |= HIGH(26) | HIGH(27); // XSAVE, OSXSAVE
    words[GUEST_CPU_X86_XSAVE] = BIT(0);               // XSAVEOPT alone, as XSAVE
    GuestX86Xstate *area = &cpu->xstate;
    memset(area, 0, sizeof(*area));
    area->features = xcr0;
    area->size = GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER;
    if (avx) {
        area->offset[2] = 576;
        area->bytes[2] = 256;
        area->size = 576 + 256;
    }
    cpu->xstate_aligned = 0;
}

__attribute__((constructor)) static void probe_rosetta(void) {
    int translated = 0;
    size_t size = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, NULL, 0) || translated != 1) return;
    char release[32] = "";
    size = sizeof(release) - 1;
    if (!sysctlbyname("kern.osrelease", release, &size, NULL, 0)) rosetta.darwin = atoi(release);
    struct sigaction action = {.sa_handler = probe_fault}, previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGILL, &action, &previous)) return;
    for (unsigned probe = 0; probe < PROBE_COUNT; ++probe)
        if (run((Probe)probe)) rosetta.ran |= 1u << probe;
    sigaction(SIGILL, &previous, NULL);
    rosetta.done = 1;
    guest_host_cpu_set_refine(refine);
}

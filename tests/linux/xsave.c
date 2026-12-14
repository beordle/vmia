// The guest's XSAVE family as a v3 CPU has it (x86-64-v3: XSAVE, XSAVEOPT, XCR0 x87, SSE and AVX),
// on a host whose CPU runs it and on one that does not (Rosetta 2), where the engine saves the
// guest's registers with FXSAVE and vector moves and emulates XSAVE, XSAVEOPT, XRSTOR and XGETBV
// (runtime/refactor/06-hosts.md section 6.4.7; --debug shadow-emulate-xsave makes a Linux host act
// so). tests/linux/run.sh runs it both ways with --cpu x86-64-v3-crypto and compares the output,
// which says only what the architecture fixes: not XSTATE_BV bits a CPU may leave set or clear for a
// component in its initial state.
//
//   xsave          the checks; prints one line each, then PASSED or FAILED
//   xsave bench N  N rounds each of getpid, a signal's round trip, XSAVE+XRSTOR (rates on stdout)
#define _GNU_SOURCE
#include <cpuid.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, ...)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("FAIL: " __VA_ARGS__);                                                                              \
            printf("\n");                                                                                              \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

static _Alignas(64) unsigned char area[4096];
static _Alignas(32) unsigned char ymm_in[16][32], ymm_out[16][32];

#define YMM_LOAD(base)                                                                                                 \
    "vmovdqu 0*32(" base "), %%ymm0\n\tvmovdqu 1*32(" base "), %%ymm1\n\tvmovdqu 2*32(" base "), %%ymm2\n\t"           \
    "vmovdqu 3*32(" base "), %%ymm3\n\tvmovdqu 4*32(" base "), %%ymm4\n\tvmovdqu 5*32(" base "), %%ymm5\n\t"           \
    "vmovdqu 6*32(" base "), %%ymm6\n\tvmovdqu 7*32(" base "), %%ymm7\n\tvmovdqu 8*32(" base "), %%ymm8\n\t"           \
    "vmovdqu 9*32(" base "), %%ymm9\n\tvmovdqu 10*32(" base "), %%ymm10\n\tvmovdqu 11*32(" base "), %%ymm11\n\t"      \
    "vmovdqu 12*32(" base "), %%ymm12\n\tvmovdqu 13*32(" base "), %%ymm13\n\tvmovdqu 14*32(" base "), %%ymm14\n\t"    \
    "vmovdqu 15*32(" base "), %%ymm15\n\t"
#define YMM_STORE(base)                                                                                                \
    "vmovdqu %%ymm0, 0*32(" base ")\n\tvmovdqu %%ymm1, 1*32(" base ")\n\tvmovdqu %%ymm2, 2*32(" base ")\n\t"           \
    "vmovdqu %%ymm3, 3*32(" base ")\n\tvmovdqu %%ymm4, 4*32(" base ")\n\tvmovdqu %%ymm5, 5*32(" base ")\n\t"           \
    "vmovdqu %%ymm6, 6*32(" base ")\n\tvmovdqu %%ymm7, 7*32(" base ")\n\tvmovdqu %%ymm8, 8*32(" base ")\n\t"           \
    "vmovdqu %%ymm9, 9*32(" base ")\n\tvmovdqu %%ymm10, 10*32(" base ")\n\tvmovdqu %%ymm11, 11*32(" base ")\n\t"      \
    "vmovdqu %%ymm12, 12*32(" base ")\n\tvmovdqu %%ymm13, 13*32(" base ")\n\tvmovdqu %%ymm14, 14*32(" base ")\n\t"    \
    "vmovdqu %%ymm15, 15*32(" base ")\n\t"
#define YMM_CLOBBERS                                                                                                   \
    "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", \
        "xmm13", "xmm14", "xmm15"

static void fill(unsigned seed) {
    for (unsigned r = 0; r < 16; ++r)
        for (unsigned i = 0; i < 32; ++i) ymm_in[r][i] = (unsigned char)(seed * 31 + r * 7 + i * 13 + 1);
}

static uint64_t xstate_bv(void) {
    uint64_t bv;
    memcpy(&bv, area + 512, 8);
    return bv;
}

// XSAVE (or XSAVEOPT) of x87, SSE and AVX with ymm_in loaded; then the registers zeroed and XRSTOR
// from the image: they must be ymm_in again, and the image must hold them where the standard
// format has them.
static void round_trip(int opt) {
    const char *name = opt ? "xsaveopt" : "xsave";
    memset(area, 0, sizeof(area));
    memset(ymm_out, 0, sizeof(ymm_out));
    fill(opt ? 2 : 1);
    if (opt)
        __asm__ volatile(YMM_LOAD("%0") "xsaveopt64 (%1)" ::"r"(ymm_in), "r"(area), "a"(7), "d"(0) : YMM_CLOBBERS);
    else
        __asm__ volatile(YMM_LOAD("%0") "xsave64 (%1)" ::"r"(ymm_in), "r"(area), "a"(7), "d"(0) : YMM_CLOBBERS);
    int image_ok = 1;
    for (unsigned r = 0; r < 16; ++r) {
        image_ok &= !memcmp(area + 160 + 16 * r, ymm_in[r], 16);
        image_ok &= !memcmp(area + 576 + 16 * r, ymm_in[r] + 16, 16);
    }
    CHECK(image_ok, "%s: the image's XMM (160) and upper YMM halves (576)", name);
    CHECK((xstate_bv() & 6) == 6, "%s: XSTATE_BV %#llx lacks SSE or AVX", name, (unsigned long long)xstate_bv());
    __asm__ volatile("vpxor %%ymm0, %%ymm0, %%ymm0\n\tvpcmpeqb %%ymm1, %%ymm1, %%ymm1\n\t"
                     "xrstor64 (%1)\n\t" YMM_STORE("%0") ::"r"(ymm_out), "r"(area), "a"(7), "d"(0)
                     : YMM_CLOBBERS);
    CHECK(!memcmp(ymm_in, ymm_out, sizeof(ymm_in)), "%s, xrstor: ymm0-15", name);
    printf("%s round trip, XSTATE_BV SSE|AVX %llu\n", name, (unsigned long long)(xstate_bv() & 6));
}

// XRSTOR of an image whose XSTATE_BV has a component clear puts it in its initial state.
static void restore_initial(void) {
    fill(3);
    memset(area, 0xa5, 576 + 256);
    uint64_t header[8] = {0};
    memcpy(area + 512, header, sizeof(header));
    uint32_t mxcsr = 0x1f80;
    memcpy(area + 24, &mxcsr, 4);
    uint16_t fcw = 0x27f;
    __asm__ volatile("fldcw %3\n\t" YMM_LOAD("%1") "xrstor64 (%2)\n\t" YMM_STORE("%0")
                     : : "r"(ymm_out), "r"(ymm_in), "r"(area), "m"(fcw), "a"(7), "d"(0)
                     : YMM_CLOBBERS);
    __asm__ volatile("fnstcw %0" : "=m"(fcw));
    static const unsigned char zero[16][32];
    CHECK(!memcmp(ymm_out, zero, sizeof(zero)), "xrstor of XSTATE_BV 0: ymm0-15 not zero");
    CHECK(fcw == 0x37f, "xrstor of XSTATE_BV 0: FCW %#x", fcw);
    // SSE from the image, AVX initial: the upper halves zero, the lower the image's.
    memset(area, 0, 576 + 256);
    for (unsigned r = 0; r < 16; ++r) memset(area + 160 + 16 * r, (int)(r + 1), 16), memset(area + 576 + 16 * r, 0xee, 16);
    memcpy(area + 24, &mxcsr, 4);
    header[0] = 2;
    memcpy(area + 512, header, sizeof(header));
    __asm__ volatile(YMM_LOAD("%1") "xrstor64 (%2)\n\t" YMM_STORE("%0")::"r"(ymm_out), "r"(ymm_in), "r"(area), "a"(7),
                     "d"(0)
                     : YMM_CLOBBERS);
    int ok = 1;
    for (unsigned r = 0; r < 16; ++r)
        for (unsigned i = 0; i < 32; ++i) ok &= ymm_out[r][i] == (i < 16 ? r + 1 : 0);
    CHECK(ok, "xrstor of SSE alone: xmm the image's, upper halves zero");
    // RFBM without AVX: the upper halves stay as they were.
    header[0] = 6;
    memcpy(area + 512, header, sizeof(header));
    __asm__ volatile(YMM_LOAD("%1") "xrstor64 (%2)\n\t" YMM_STORE("%0")::"r"(ymm_out), "r"(ymm_in), "r"(area), "a"(3),
                     "d"(0)
                     : YMM_CLOBBERS);
    ok = 1;
    for (unsigned r = 0; r < 16; ++r)
        for (unsigned i = 0; i < 32; ++i) ok &= ymm_out[r][i] == (i < 16 ? r + 1 : ymm_in[r][i]);
    CHECK(ok, "xrstor of x87 and SSE: the upper halves kept");
    printf("xrstor initial states\n");
}

// XSAVE leaves bytes of components outside RFBM, and XSTATE_BV bits outside it, as they were.
static void partial_save(void) {
    fill(4);
    memset(area, 0x5a, 576 + 256);
    uint64_t header[8] = {(UINT64_C(0x5a5a5a5a5a5a5a5a) & ~UINT64_C(7)) | 4};
    memcpy(area + 512, header, 8);
    __asm__ volatile(YMM_LOAD("%0") "xsave64 (%1)" ::"r"(ymm_in), "r"(area), "a"(2), "d"(0) : YMM_CLOBBERS);
    int ok = 1;
    for (unsigned i = 576; i < 576 + 256; ++i) ok &= area[i] == 0x5a;
    CHECK(ok, "xsave of SSE: the AVX bytes as they were");
    CHECK((xstate_bv() & 4) == 4, "xsave of SSE: XSTATE_BV's AVX bit as it was");
    CHECK((xstate_bv() & ~UINT64_C(7)) == (UINT64_C(0x5a5a5a5a5a5a5a5a) & ~UINT64_C(7)),
          "xsave of SSE: XSTATE_BV's other bits as they were");
    printf("xsave of SSE alone\n");
}

static void misaligned(int sig) {
    (void)sig;
    printf("xsave misaligned: SIGSEGV\n");
    fflush(stdout);
    _exit(failures ? 1 : 0);
}

// A signal handler that changes every vector register: they are the interrupted code's after it.
static void clobber(int sig) {
    (void)sig;
    __asm__ volatile("vpcmpeqb %%ymm0, %%ymm0, %%ymm0\n\tvmovdqa %%ymm0, %%ymm1\n\tvmovdqa %%ymm0, %%ymm7\n\t"
                     "vmovdqa %%ymm0, %%ymm8\n\tvmovdqa %%ymm0, %%ymm15\n\tfninit" ::: YMM_CLOBBERS, "st");
}

static void signal_keeps(void) {
    signal(SIGUSR1, clobber);
    fill(5);
    long pid = getpid();
    __asm__ volatile(YMM_LOAD("%1") "mov $62, %%eax\n\tmov %2, %%rdi\n\tmov $10, %%esi\n\tsyscall\n\t" YMM_STORE("%0")
                     : : "r"(ymm_out), "r"(ymm_in), "r"(pid)
                     : YMM_CLOBBERS, "rax", "rdi", "rsi", "rcx", "r11");
    CHECK(!memcmp(ymm_in, ymm_out, sizeof(ymm_in)), "ymm0-15 after a signal's handler");
    printf("signal keeps ymm\n");
}

static void identity(void) {
    unsigned a, b, c, d;
    __cpuid(1, a, b, c, d);
    int osxsave = c >> 27 & 1;
    printf("cpuid 1: xsave %u osxsave %u avx %u fma %u f16c %u movbe %u\n", c >> 26 & 1, osxsave, c >> 28 & 1, c >> 12 & 1,
           c >> 29 & 1, c >> 22 & 1);
    __cpuid_count(7, 0, a, b, c, d);
    printf("cpuid 7: avx2 %u bmi1 %u bmi2 %u\n", b >> 5 & 1, b >> 3 & 1, b >> 8 & 1);
    if (!osxsave) return;
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    printf("xgetbv 0: %#x\n", low);
    __cpuid_count(0xd, 0, a, b, c, d);
    // The sizes are the host's (at least what XCR0 needs): only whether they hold x87, SSE and AVX.
    printf("cpuid 0xd.0: xcr0 %#x, area of x87, SSE and AVX %s\n", a, b >= 576 + 256 && c >= b ? "fits" : "does not fit");
    __cpuid_count(0xd, 1, a, b, c, d);
    printf("cpuid 0xd.1: xsaveopt %u xsavec %u xgetbv1 %u xsaves %u\n", a & 1, a >> 1 & 1, a >> 2 & 1, a >> 3 & 1);
    __cpuid_count(0xd, 2, a, b, c, d);
    printf("cpuid 0xd.2: %u bytes at %u\n", a, b);
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nothing(int sig) { (void)sig; }

static int bench(long rounds) {
    double start = now();
    for (long i = 0; i < rounds; ++i) syscall(SYS_getpid);
    double getpid_s = now() - start;
    signal(SIGUSR1, nothing);
    pid_t pid = getpid();
    start = now();
    for (long i = 0; i < rounds; ++i) kill(pid, SIGUSR1);
    double signal_s = now() - start;
    start = now();
    for (long i = 0; i < rounds; ++i)
        __asm__ volatile("xsave64 (%0)\n\txrstor64 (%0)" ::"r"(area), "a"(7), "d"(0) : YMM_CLOBBERS);
    double xsave_s = now() - start;
    printf("getpid %.0f/s\nsignal round trip %.0f/s\nxsave+xrstor %.0f/s\n", rounds / getpid_s, rounds / signal_s,
           rounds / xsave_s);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "bench")) return bench(atol(argv[2]));
    identity();
    round_trip(0);
    round_trip(1);
    restore_initial();
    partial_save();
    signal_keeps();
    printf("%s\n", failures ? "FAILED" : "PASSED");
    // Last: XSAVE to an address not 64-byte aligned raises #GP, SIGSEGV.
    signal(SIGSEGV, misaligned);
    __asm__ volatile("xsave64 (%0)" ::"r"(area + 8), "a"(7), "d"(0) : "memory");
    printf("xsave misaligned: no fault\n");
    return 1;
}

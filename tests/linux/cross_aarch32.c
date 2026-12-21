// An AArch32 (ARM EABI) program run by the x86-64 worker's AArch64 path in compat mode
// (runtime/refactor/58-aarch32.md): the A32 and T32 front end, the ARM EABI system call table
// (core/syscall_arm32.c), its signal frames and sigpage (abi/aarch64/aarch32.c), set_tls and
// CLONE_SETTLS (TPIDRURO), the 4 GiB address space. Built in ARM and in Thumb, with soft float
// (arm-linux-musleabi) and with hard float for an ARMv8 core (arm-linux-musleabihf, cortex_a53:
// VFP, NEON, the Cryptographic Extension and CRC32, which the second section uses: libm and fenv,
// conversions, rounding modes and flags, the VFP state across a signal handler, NEON intrinsics).
// What it prints is compared with qemu-arm's run of the same file (tests/linux/run.sh). It prints
// nothing that differs between an arm64 kernel and qemu-arm's arm one (uname's machine, argv[0],
// the hwcaps the front end does not have).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static __thread int tls_value = 7;
static volatile sig_atomic_t seen_signal, seen_code;
static volatile uintptr_t seen_addr;
static sigjmp_buf recover;

// Handlers in both instruction sets: each returns through the sigpage's code for its own set.
__attribute__((target("arm"))) static void on_plain_arm(int signal) { seen_signal = signal; }
__attribute__((target("thumb"))) static void on_plain_thumb(int signal) { seen_signal = signal + 100; }
__attribute__((target("thumb"))) static void on_info_thumb(int signal, siginfo_t *info, void *context) {
    (void)context;
    seen_signal = signal;
    seen_code = info->si_code;
}
static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)context;
    seen_signal = signal;
    seen_code = info->si_code;
    seen_addr = (uintptr_t)info->si_addr;
    siglongjmp(recover, 1);
}

static void *thread_main(void *arg) {
    long n = (long)arg;
    tls_value = (int)n * 10; // its own TLS (CLONE_SETTLS gave the thread its TPIDRURO)
    uint64_t acc = 0;
    for (long i = 0; i < 20000 * n; i++) acc = acc * 6364136223846793005ull + (uint64_t)i;
    return (void *)(uintptr_t)(acc ^ (uint64_t)tls_value);
}

#if defined(__ARM_PCS_VFP) && defined(__ARM_NEON)
#include <arm_acle.h>
#include <arm_neon.h>
#include <fenv.h>
#include <math.h>
#include <sys/auxv.h>
#include <ucontext.h>

static volatile double dv[] = {0.1, -2.5, 1e300, 3.0e-310, 1.0 / 3.0, 12345.678, -0.0, 2.5, 3.5, -1.5,
                               4294967296.5, -2147483648.75, 1e-5, 7.0e15, -123.456};
static volatile float fv[] = {0.1f, -2.5f, 3.0e38f, 1.0e-40f, 1.0f / 3.0f, 12345.678f, -0.0f, 2.5f, 3.5f, -1.5f,
                              4294967296.5f, -2147483648.75f, 65504.0f, 1e-8f, 6.0e4f, 1.0e5f};

static void dump(const char *name, const void *p, size_t n) {
    const unsigned char *c = p;
    printf("%s", name);
    for (size_t i = 0; i < n; i++) printf("%s%02x", i % 4 ? "" : " ", c[i]);
    printf("\n");
}

// A handler that changes the VFP registers (callee-saved D8 and D9, caller-saved Q8, Q15) and the
// rounding mode: the frame's VFP record gives them back.
static void on_fp_signal(int signal) {
    (void)signal;
    __asm__ volatile("vmov.f64 d8, #-1.0\n\tvmov.f64 d9, #2.0\n\tvmov.i32 q8, #0\n\tvmov.i32 q15, #0x55"
                     ::: "d8", "d9", "q8", "q15");
    fesetround(FE_TOWARDZERO);
}
static volatile uint32_t frame_fpscr, frame_magic;
static volatile uint64_t frame_d9;
static void on_fp_info(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)info;
    const unsigned long *space = (const unsigned long *)(const void *)((ucontext_t *)context)->uc_regspace;
    frame_magic = (uint32_t)space[0];
    memcpy((void *)&frame_d9, &space[2 + 18], 8);
    frame_fpscr = (uint32_t)space[2 + 64];
}

static void float_and_neon(void) {
    unsigned long hw = getauxval(AT_HWCAP), hw2 = getauxval(AT_HWCAP2);
    printf("hwcap vfp %lu vfpv3 %lu vfpv4 %lu neon %lu vfpd32 %lu\n", hw >> 6 & 1, hw >> 13 & 1, hw >> 16 & 1,
           hw >> 12 & 1, hw >> 19 & 1);
    printf("hwcap2 aes %lu pmull %lu sha1 %lu sha2 %lu crc32 %lu\n", hw2 & 1, hw2 >> 1 & 1, hw2 >> 2 & 1,
           hw2 >> 3 & 1, hw2 >> 4 & 1);

    // libm (musl's, in C: VFP arithmetic, conversions, comparisons), and conversions to integers.
    for (unsigned i = 0; i < sizeof dv / sizeof dv[0]; i++) {
        double x = dv[i];
        printf("d %a: %a %a %a %a %a %ld %lld %u %a\n", x, sqrt(fabs(x)), sin(x), exp(x / 1000), log(fabs(x) + 1),
               fma(x, 1.5, 0.25), lrint(x), (long long)x, (unsigned)x, (double)(float)x);
    }
    for (unsigned i = 0; i < sizeof fv / sizeof fv[0]; i++) {
        float x = fv[i];
        printf("f %a: %a %a %a %a %d %u %a %a\n", (double)x, (double)sqrtf(fabsf(x)), (double)sinf(x),
               (double)powf(fabsf(x), 0.75f), (double)rintf(x), (int)x, (unsigned)x, (double)fmaf(x, x, -1.0f),
               (double)fminf(x, 0.5f));
    }
    // The rounding modes, and the flags.
    static const int modes[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
    for (unsigned i = 0; i < 4; i++) {
        fesetround(modes[i]);
        printf("round %d: %a %a %a %ld %a %a\n", fegetround() == modes[i], dv[0] * dv[4], dv[5] / 7.0,
               (double)(fv[0] * fv[4]), lrint(dv[7]), nearbyint(dv[8]), (double)(float)dv[4]);
    }
    fesetround(FE_TONEAREST);
    volatile double zero = 0.0, big = 1e300, tiny = 1e-300;
    feclearexcept(FE_ALL_EXCEPT);
    volatile double r = 1.0 / zero;
    printf("divbyzero %d %a\n", fetestexcept(FE_ALL_EXCEPT), r);
    feclearexcept(FE_ALL_EXCEPT);
    r = big * big;
    printf("overflow %d %a\n", fetestexcept(FE_ALL_EXCEPT), r);
    feclearexcept(FE_ALL_EXCEPT);
    r = tiny * tiny;
    printf("underflow %d %a\n", fetestexcept(FE_ALL_EXCEPT), r);
    feclearexcept(FE_ALL_EXCEPT);
    r = sqrt(-big);
    printf("invalid %d %d\n", fetestexcept(FE_ALL_EXCEPT), isnan(r));
    feclearexcept(FE_ALL_EXCEPT);
    printf("strtod %.17g %a %a\n", strtod("2.2250738585072011e-308", NULL), (double)strtof("3.40282347e38", NULL),
           strtod("0x1.fffffffffffffp1023", NULL));

    // The VFP state across a signal handler.
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_fp_signal;
    sigaction(SIGUSR2, &sa, NULL);
    fesetround(FE_UPWARD);
    uint64_t d8 = 0;
    __asm__ volatile("vmov.f64 d8, #0.5" ::: "d8");
    raise(SIGUSR2);
    __asm__ volatile("vmov %Q0, %R0, d8" : "=r"(d8));
    printf("after a handler: d8 %016llx rounding upward %d\n", (unsigned long long)d8, fegetround() == FE_UPWARD);
    sa.sa_handler = NULL;
    sa.sa_sigaction = on_fp_info;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR2, &sa, NULL);
    __asm__ volatile("vmov.f64 d9, #-3.0" ::: "d9");
    raise(SIGUSR2);
    printf("frame: magic %08x d9 %016llx rounding %u\n", frame_magic, (unsigned long long)frame_d9,
           (frame_fpscr >> 22) & 3u);
    fesetround(FE_TONEAREST);

    // NEON.
    uint8_t bytes[64];
    for (unsigned i = 0; i < 64; i++) bytes[i] = (uint8_t)(i * 37u + 11u);
    uint8x16x3_t t3 = vld3q_u8(bytes);
    uint8x16_t u8 = vaddq_u8(t3.val[0], vmulq_u8(t3.val[1], t3.val[2]));
    dump("vld3 mul add", &u8, 16);
    uint8x8x4_t t4 = vld4_u8(bytes + 7);
    uint8_t out4[32];
    uint8x8x4_t o4 = {{t4.val[3], t4.val[1], vrev64_u8(t4.val[0]), vcnt_u8(t4.val[2])}};
    vst4_u8(out4, o4);
    dump("vld4 vst4", out4, 32);
    uint8x8_t lane = vld1_lane_u8(bytes + 3, vld1_dup_u8(bytes + 9), 5);
    dump("vld1 lane dup", &lane, 8);
    uint8x8x2_t table = {{vld1_u8(bytes), vld1_u8(bytes + 8)}};
    uint8x8_t idx = vand_u8(vld1_u8(bytes + 20), vdup_n_u8(0x1f));
    uint8x8_t tb = vtbl2_u8(table, idx), tx = vtbx1_u8(vdup_n_u8(0xee), table.val[1], idx);
    dump("vtbl vtbx", &tb, 8), dump("", &tx, 8);
    int16x8_t s16 = vreinterpretq_s16_u8(vld1q_u8(bytes + 16)), t16 = vreinterpretq_s16_u8(vld1q_u8(bytes + 32));
    int16x8_t q16 = vqrdmulhq_s16(s16, t16);
    int8x8_t n8 = vqmovn_s16(vrshrq_n_s16(q16, 3));
    int32x4_t l32 = vmlal_s16(vmovl_s16(vget_low_s16(s16)), vget_high_s16(s16), vget_low_s16(t16));
    uint16x4_t sh = vqshrun_n_s32(l32, 9);
    dump("qrdmulh qmovn", &q16, 16), dump("", &n8, 8), dump("mlal qshrun", &l32, 16), dump("", &sh, 8);
    int64x2_t wide = vpaddlq_s32(vabdq_s32(l32, vreinterpretq_s32_s16(t16)));
    dump("abd paddl", &wide, 16);
    uint8x16_t ex = vextq_u8(t3.val[0], t3.val[1], 5);
    uint8x16x2_t zp = vzipq_u8(ex, t3.val[2]);
    uint16x4x2_t uz = vuzp_u16(vreinterpret_u16_u8(lane), vreinterpret_u16_u8(tb));
    uint32x2x2_t tr = vtrn_u32(vreinterpret_u32_u8(tx), vreinterpret_u32_u8(lane));
    dump("ext zip", &zp, 32), dump("uzp trn", &uz, 16), dump("", &tr, 16);
    float32x4_t f = {fv[0], fv[1], fv[4], fv[5]}, g = {fv[7], fv[8], fv[9], fv[12]};
    float32x4_t est = vrecpeq_f32(g);
    est = vmulq_f32(est, vrecpsq_f32(g, est));
    est = vmulq_f32(est, vrecpsq_f32(g, est));
    float32x4_t rs = vrsqrteq_f32(vabsq_f32(f));
    rs = vmulq_f32(rs, vrsqrtsq_f32(vmulq_f32(vabsq_f32(f), rs), rs));
    float32x4_t fm = vfmaq_f32(vmlaq_f32(f, g, est), f, g);
    dump("recpe recps", &est, 16), dump("rsqrte rsqrts", &rs, 16), dump("fma mla", &fm, 16);
    int32x4_t ci = vcvtq_n_s32_f32(fm, 8), cn = vcvtnq_s32_f32(fm);
    float32x4_t cf = vcvtq_n_f32_u32(vreinterpretq_u32_s32(ci), 12), rn = vrndaq_f32(vmulq_n_f32(f, 3.0f));
    float32x4_t mx = vmaxnmq_f32(f, g), mn = vminq_f32(f, g);
    float32x2_t pmin = vpmin_f32(vget_low_f32(f), vget_high_f32(g));
    dump("cvt fixed", &ci, 16), dump("cvtn", &cn, 16), dump("cvt to float", &cf, 16), dump("rnda", &rn, 16);
    dump("maxnm min pmin", &mx, 16), dump("", &mn, 16), dump("", &pmin, 8);
    float16x4_t h = vcvt_f16_f32(f);
    float32x4_t hb = vcvt_f32_f16(h);
    dump("f16", &h, 8), dump("", &hb, 16);
    uint32x4_t cmp = vorrq_u32(vcgtq_f32(f, g), vcaleq_f32(f, g));
    dump("compare", &cmp, 16);
    poly8x8_t pm = vmul_p8(vreinterpret_p8_u8(lane), vreinterpret_p8_u8(tb));
    uint64x2_t pl; // VMULL.P64 (arm_neon.h has no vmull_p64 for AArch32)
    uint64x1_t pa = vcreate_u64(0x87654321deadbeefull ^ bytes[5]), pb = vcreate_u64(0x0123456789abcdefull);
    __asm__("vmull.p64 %q0, %P1, %P2" : "=w"(pl) : "w"(pa), "w"(pb));
    dump("pmul", &pm, 8), dump("pmull.p64", &pl, 16);
    uint8x16_t state = vld1q_u8(bytes), key = vld1q_u8(bytes + 16);
    uint8x16_t aes = vaesmcq_u8(vaeseq_u8(state, key)), aesd = vaesimcq_u8(vaesdq_u8(aes, key));
    dump("aese aesmc", &aes, 16), dump("aesd aesimc", &aesd, 16);
    uint32x4_t abcd = vreinterpretq_u32_u8(state), wk = vreinterpretq_u32_u8(key);
    uint32x4_t s1 = vsha1cq_u32(abcd, vsha1h_u32(vgetq_lane_u32(abcd, 0)), wk);
    s1 = vsha1mq_u32(vsha1pq_u32(s1, 7, wk), 9, vsha1su1q_u32(vsha1su0q_u32(wk, abcd, s1), wk));
    uint32x4_t s2 = vsha256hq_u32(abcd, wk, s1);
    s2 = vsha256h2q_u32(s2, abcd, vsha256su1q_u32(vsha256su0q_u32(wk, s1), s2, abcd));
    dump("sha1", &s1, 16), dump("sha256", &s2, 16);
    printf("crc32 %08x %08x %08x crc32c %08x %08x %08x\n", __crc32b(0xffffffffu, bytes[3]), __crc32h(1u, 0xbeef),
           __crc32w(0x12345678u, 0xcafef00du), __crc32cb(0, 0x80), __crc32ch(~0u, 0x1234), __crc32cw(7u, 0xdeadbeefu));
    printf("FLOAT_NEON_OK\n");
}
#endif

static uint32_t crc32_bytes(const unsigned char *p, size_t n) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & -(c & 1u));
    }
    return ~c;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("pointer bytes %zu, long long %zu\n", sizeof(void *), sizeof(long long));

    // Integer arithmetic the compiler leaves to the CPU and its helpers (64-bit division: __aeabi_ldivmod).
    volatile long long a = 123456789012345LL, b = -977;
    volatile unsigned u = 0xdeadbeefu;
    printf("div %lld mod %lld shift %u rot %u clz %d\n", a / b, a % b, u >> 7,
           (u >> 13) | (u << 19), __builtin_clz(u >> 9));

    // Memory: malloc (brk and mmap), a big mapping that stays below 4 GiB, mremap.
    unsigned char *heap = malloc(3 << 20);
    for (size_t i = 0; i < (3u << 20); i++) heap[i] = (unsigned char)(i * 31u);
    printf("heap crc %08x\n", crc32_bytes(heap, 3u << 20));
    free(heap);
    char *map = mmap(NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    printf("mmap ok %d below 4G %d\n", map != MAP_FAILED, (uint64_t)(uintptr_t)map + (64u << 20) <= (1ull << 32));
    map[(64 << 20) - 1] = 5;
    char *grown = mremap(map, 64 << 20, 128 << 20, MREMAP_MAYMOVE);
    printf("mremap ok %d kept %d\n", grown != MAP_FAILED, grown[(64 << 20) - 1]);
    munmap(grown, 128 << 20);

    // Files: 64-bit offsets in register pairs (pwrite64/pread64, ftruncate64), stat64, _llseek.
    char path[] = "/tmp/vmia-aarch32-XXXXXX";
    int fd = mkstemp(path);
    long long far = 5ll << 30; // past 4 GiB: only the pair carries it
    printf("ftruncate %d\n", ftruncate(fd, far + 4096));
    printf("pwrite %zd\n", pwrite(fd, "armv7", 5, far));
    char got[8] = {0};
    printf("pread %zd %s\n", pread(fd, got, 5, far), got);
    struct stat st;
    fstat(fd, &st);
    printf("size %lld regular %d\n", (long long)st.st_size, S_ISREG(st.st_mode));
    printf("lseek %lld\n", (long long)lseek(fd, far + 1, SEEK_SET));
    close(fd);
    unlink(path);

    // Signals: handlers in ARM and in Thumb, with and without SA_SIGINFO, returning through the
    // sigpage (no SA_RESTORER: the raw system call leaves it out).
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_plain_arm;
    sigaction(SIGUSR1, &sa, NULL);
    raise(SIGUSR1);
    printf("arm handler %d\n", seen_signal);
    sa.sa_handler = on_plain_thumb;
    sigaction(SIGUSR2, &sa, NULL);
    raise(SIGUSR2);
    printf("thumb handler %d\n", seen_signal);
    sa.sa_sigaction = on_info_thumb;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, NULL);
    union sigval value = {.sival_int = 3};
    sigqueue(getpid(), SIGUSR1, value);
    printf("siginfo handler %d code %d\n", seen_signal, seen_code);

    // A fault: SIGSEGV with the address, then back by siglongjmp.
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    if (!sigsetjmp(recover, 1)) *(volatile int *)(uintptr_t)0x1230 = 1;
    printf("segv %d code %d addr %#lx\n", seen_signal, seen_code, (unsigned long)seen_addr);

    // Threads: each its own TLS, joined with futexes.
    pthread_t threads[4];
    for (long i = 0; i < 4; i++) pthread_create(&threads[i], NULL, thread_main, (void *)(i + 1));
    for (int i = 0; i < 4; i++) {
        void *result;
        pthread_join(threads[i], &result);
        printf("thread %d %08lx\n", i, (unsigned long)(uintptr_t)result);
    }
    printf("main tls %d\n", tls_value);

    // fork and wait: the child is AArch32 too.
    pid_t child = fork();
    if (child == 0) _exit(tls_value + 35);
    int status = 0;
    waitpid(child, &status, 0);
    printf("child exit %d\n", WEXITSTATUS(status));

    // cacheflush (ARM's private call): code written to memory, then run.
    uint32_t *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    code[0] = 0xe3a0002a; // mov r0, #42
    code[1] = 0xe12fff1e; // bx lr
    syscall(0xf0002, code, code + 2, 0);
    int (*fn)(void) = (int (*)(void))(uintptr_t)code;
    int first = fn();
    code[0] = 0xe3a00063; // mov r0, #99
    syscall(0xf0002, code, code + 2, 0);
    printf("cacheflush %d %d\n", first, fn());

    // The kuser helpers at the top of the address space (arm64's kuser32.S), as old code calls them:
    // its version, the thread pointer, a memory barrier, and compare-and-exchange of 32 and 64 bits.
    // The stack lies below their page, as Linux's STACK_TOP.
    typedef int (*kuser_cmpxchg_t)(int32_t old, int32_t new, volatile int32_t *ptr);
    typedef int (*kuser_cmpxchg64_t)(const int64_t *old, const int64_t *new, volatile int64_t *ptr);
    typedef void *(*kuser_get_tls_t)(void);
    typedef void (*kuser_memory_barrier_t)(void);
    void *thread_pointer;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(thread_pointer));
    volatile int32_t word = 5;
    volatile int64_t dword = 0x100000005ll;
    int64_t old64 = 0x100000005ll, new64 = 0x700000009ll, wrong64 = 1;
    ((kuser_memory_barrier_t)0xffff0fa0)();
    int swapped = ((kuser_cmpxchg_t)0xffff0fc0)(5, 6, &word);
    int refused = ((kuser_cmpxchg_t)0xffff0fc0)(5, 7, &word);
    int swapped64 = ((kuser_cmpxchg64_t)0xffff0f60)(&old64, &new64, &dword);
    int refused64 = ((kuser_cmpxchg64_t)0xffff0f60)(&wrong64, &old64, &dword);
    printf("kuser version %d tls %d cmpxchg %d %d %d cmpxchg64 %d %d %llx stack below %d\n",
           *(volatile int32_t *)0xffff0ffc, ((kuser_get_tls_t)0xffff0fe0)() == thread_pointer, swapped == 0,
           refused != 0, (int)word, swapped64 == 0, refused64 != 0, (unsigned long long)dword,
           (uintptr_t)&thread_pointer < 0xffff0000u);

#if defined(__ARM_PCS_VFP) && defined(__ARM_NEON)
    float_and_neon();
#endif
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("clock monotonic %d\n", t1.tv_sec > t0.tv_sec || (t1.tv_sec == t0.tv_sec && t1.tv_nsec >= t0.tv_nsec));
    printf("AARCH32_ON_X86_64_LINUX_OK\n");
    return 0;
}

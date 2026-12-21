// An AArch32 (ARM EABI) program run by the x86-64 worker's AArch64 path in compat mode
// (runtime/refactor/58-aarch32.md): the A32 and T32 front end, the ARM EABI system call table
// (core/syscall_arm32.c), its signal frames and sigpage (abi/aarch64/aarch32.c), set_tls and
// CLONE_SETTLS (TPIDRURO), the 4 GiB address space. Built once in ARM and once in Thumb; what it
// prints is compared with qemu-arm's run of the same file (tests/linux/run.sh). It prints nothing
// that differs between an arm64 kernel and qemu-arm's arm one (uname's machine, argv[0]).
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

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("clock monotonic %d\n", t1.tv_sec > t0.tv_sec || (t1.tv_sec == t0.tv_sec && t1.tv_nsec >= t0.tv_nsec));
    printf("AARCH32_ON_X86_64_LINUX_OK\n");
    return 0;
}

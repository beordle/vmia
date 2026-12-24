// A 32-bit ARM (EABI) process's own interfaces (runtime/refactor/58-aarch32.md): threads with TLS and
// exclusive loops, the kernel's helpers in the vectors page, both signal frames with what the
// handler sees and changes, call restart, 64-bit arguments in register pairs, fork and exec.
// Built twice, as A32 and as Thumb-2 code; run under qemu-arm too, whose answers must be the same
// (tests/linux/run.sh). `arm32 PROGRAM` execs PROGRAM at the end, for the change of architecture;
// `-qemu` before it leaves out what qemu-arm does not have (the frame's fault_address, the generic
// timer), and `-small-files` keeps files below 4 GiB, for a host that holds them in a 32-bit memory.
#define _GNU_SOURCE
#include <arm_neon.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/personality.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__aarch64__)
// The other direction: an AArch64 process that execs an ARM program.
int main(int argc, char **argv) {
    struct utsname name;
    if (argc < 2 || uname(&name) || strcmp(name.machine, "aarch64")) return 1;
    execv(argv[1], argv + 1);
    return 126;
}
#elif !defined(__arm__)
#error "build with -target arm-linux-musleabihf, thumb-linux-musleabihf or aarch64-linux-musl"
#else

static int failures, no_fault_address, small_files;
#define CHECK(what) \
    do { \
        if (!(what)) printf("line %d: %s (errno %d)\n", __LINE__, #what, errno), ++failures; \
    } while (0)

// ---- Threads ------------------------------------------------------------------------------------

static _Thread_local uint64_t tls_value = 0x1122334455667788u;
static _Atomic uint64_t sum64;
static _Atomic uint8_t sum8;
static int kuser_word;
static int64_t kuser_dword;

typedef int KuserCmpxchg(int old, int new, volatile int *at);
typedef int KuserCmpxchg64(const int64_t *old, const int64_t *new, volatile int64_t *at);
#define KUSER_CMPXCHG64 ((KuserCmpxchg64 *)0xffff0f60)
#define KUSER_BARRIER ((void (*)(void))0xffff0fa0)
#define KUSER_CMPXCHG ((KuserCmpxchg *)0xffff0fc0)
#define KUSER_GET_TLS ((void *(*)(void))0xffff0fe0)
#define KUSER_VERSION (*(const volatile int *)0xffff0ffc)

static void *thread(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    tls_value ^= id;
    for (int i = 0; i < 2000; ++i) {
        atomic_fetch_add(&sum64, UINT64_C(0x100000001));
        atomic_fetch_add(&sum8, 1);
        int old;
        do old = *(volatile int *)&kuser_word;
        while (KUSER_CMPXCHG(old, old + 1, &kuser_word));
        int64_t was, next;
        do was = atomic_load((_Atomic int64_t *)&kuser_dword), next = was + INT64_C(0x100000001);
        while (KUSER_CMPXCHG64(&was, &next, &kuser_dword));
    }
    return (void *)(uintptr_t)(tls_value == (UINT64_C(0x1122334455667788) ^ id) && KUSER_GET_TLS() == __builtin_thread_pointer());
}

static void threads(void) {
    pthread_t t[4];
    for (uintptr_t i = 0; i < 4; ++i) CHECK(pthread_create(&t[i], NULL, thread, (void *)(i + 1)) == 0);
    for (int i = 0; i < 4; ++i) {
        void *ok = NULL;
        pthread_join(t[i], &ok);
        CHECK(ok);
    }
    KUSER_BARRIER();
    CHECK(sum64 == UINT64_C(8000) * UINT64_C(0x100000001));
    CHECK(sum8 == (uint8_t)8000);
    CHECK(kuser_word == 8000);
    CHECK(kuser_dword == INT64_C(8000) * INT64_C(0x100000001));
    CHECK(KUSER_VERSION >= 5);
    CHECK(tls_value == UINT64_C(0x1122334455667788));
}

// ---- Signals ------------------------------------------------------------------------------------

struct old_action {
    void *handler;
    unsigned long flags;
    void *restorer;
    uint32_t mask[2];
};

static volatile sig_atomic_t seen, on_altstack;
static unsigned char altstack[65536];
static unsigned char *fault_page;

static void clobber(void) {
    uint32x4_t ones = vdupq_n_u32(0xffffffffu);
    __asm__ volatile("vmov q8, %q0\n vmov q15, %q0" ::"w"(ones) : "q8", "q15");
}

static void on_segv(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    char here;
    on_altstack = (unsigned char *)&here >= altstack && (unsigned char *)&here < altstack + sizeof(altstack);
    if (sig != SIGSEGV || info->si_addr != fault_page) _exit(90);
    if (!no_fault_address && uc->uc_mcontext.fault_address != (unsigned long)fault_page) _exit(92);
    clobber();
    if (mprotect(fault_page, 4096, PROT_READ | PROT_WRITE)) _exit(91);
    ++seen;
}

static void on_plain(int sig) {
    clobber();
    if (sig == SIGUSR1) ++seen;
}

// The instruction that trapped is skipped, and r0 set, in the frame.
static void on_ill(int sig, siginfo_t *info, void *context) {
    (void)sig, (void)info;
    ucontext_t *uc = context;
    uc->uc_mcontext.arm_pc += 4;
    uc->uc_mcontext.arm_r0 = 0x1234;
    ++seen;
}

static void signals(void) {
    stack_t stack = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    CHECK(sigaltstack(&stack, NULL) == 0);
    struct sigaction action = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
    action.sa_sigaction = on_segv;
    CHECK(sigaction(SIGSEGV, &action, NULL) == 0);
    fault_page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint32_t in[4] = {0x11112222, 0x33334444, 0x55556666, 0x77778888}, out[4], flags;
    __asm__ volatile("vld1.32 {q8}, [%1]\n vmov q15, q8\n cmp %2, %2\n strb %2, [%2]\n"
                     "mrs %0, cpsr\n vand q8, q8, q15\n vst1.32 {q8}, [%3]"
                     : "=&r"(flags) : "r"(in), "r"(fault_page), "r"(out) : "q8", "q15", "cc", "memory");
    CHECK(seen == 1 && on_altstack && !memcmp(in, out, 16) && (flags >> 28) == 6);

    // Handlers without SA_SIGINFO get the older frame, and return by sigreturn.
    seen = 0;
    CHECK(signal(SIGUSR1, on_plain) != SIG_ERR);
    register uint32x4_t live __asm__("q8") = vld1q_u32(in);
    __asm__ volatile("" : "+w"(live));
    raise(SIGUSR1);
    CHECK(seen == 1);
    // The same with no restorer of the program's: the kernel's own code returns.
    for (int siginfo = 0; siginfo < 2; ++siginfo) {
        struct old_action bare = {.handler = (void *)on_plain, .flags = siginfo ? SA_SIGINFO : 0};
        CHECK(syscall(SYS_rt_sigaction, SIGUSR1, &bare, NULL, 8) == 0);
        sigset_t before, after;
        sigprocmask(SIG_BLOCK, NULL, &before);
        kill(getpid(), SIGUSR1);
        sigprocmask(SIG_BLOCK, NULL, &after);
        CHECK(seen == 2 + siginfo && !memcmp(&before, &after, 8));
    }

    seen = 0;
    action.sa_sigaction = on_ill;
    CHECK(sigaction(SIGILL, &action, NULL) == 0);
    register int r0 __asm__("r0") = 0;
#ifdef __thumb__
    __asm__ volatile(".inst.w 0xf7f0a001" : "+r"(r0));
#else
    __asm__ volatile(".inst 0xe7f000f0" : "+r"(r0));
#endif
    int result = r0;
    CHECK(seen == 1 && result == 0x1234);

    // The undefined instructions that are breakpoints.
    seen = 0;
    CHECK(sigaction(SIGTRAP, &action, NULL) == 0);
#ifdef __thumb__
    __asm__ volatile(".inst.w 0xf7f0a000\n .inst.n 0xde01\n nop" ::: "r0");
    CHECK(seen == 2);
#else
    __asm__ volatile(".inst 0xe7f001f0" ::: "r0");
    CHECK(seen == 1);
#endif
}

// The generic timer, which a program may read (arch_timer's user access): CNTFRQ, and CNTVCT in a pair.
static void counters(void) {
    uint32_t frequency;
    uint64_t before, after;
    __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(frequency));
    __asm__ volatile("mrrc p15, 1, %Q0, %R0, c14" : "=r"(before));
    usleep(2000);
    __asm__ volatile("mrrc p15, 1, %Q0, %R0, c14" : "=r"(after));
    CHECK(frequency >= 1000000 && after - before >= frequency / 1000 && after - before < 60ull * frequency);
}

// A read that a signal interrupts: restarted with SA_RESTART, EINTR without.
static void restart(void) {
    for (int flags = 0; flags <= SA_RESTART; flags += SA_RESTART) {
        int fds[2];
        CHECK(pipe(fds) == 0);
        pid_t parent = getpid(), child = fork();
        if (child == 0) {
            usleep(100000);
            kill(parent, SIGUSR1);
            usleep(100000);
            _exit(write(fds[1], "x", 1) != 1);
        }
        struct sigaction action = {.sa_flags = flags};
        action.sa_handler = on_plain;
        sigaction(SIGUSR1, &action, NULL);
        char byte = 0;
        errno = 0;
        ssize_t n = read(fds[0], &byte, 1);
        if (flags) CHECK(n == 1 && byte == 'x');
        else CHECK(n == -1 && errno == EINTR);
        int status = -1;
        CHECK(waitpid(child, &status, 0) == child && status == 0);
        close(fds[0]), close(fds[1]);
    }
}

// ---- Calls --------------------------------------------------------------------------------------

static void calls(void) {
    char path[] = "/tmp/vmia-arm32-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    const off_t far = small_files ? 0x123000 : INT64_C(0x123456000);
    struct stat st;
    char text[8] = {0};
    CHECK(pwrite(fd, "deep", 4, far) == 4);
    CHECK(pread(fd, text, 4, far) == 4 && !strcmp(text, "deep"));
    CHECK(lseek(fd, 0, SEEK_END) == far + 4);
    CHECK(fstat(fd, &st) == 0 && st.st_size == far + 4 && S_ISREG(st.st_mode));
    CHECK(stat(path, &st) == 0 && st.st_size == far + 4);
    char *map = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, far); // mmap2: the offset in pages
    CHECK(map != MAP_FAILED && !memcmp(map, "deep", 4));
    munmap(map, 4096);
    CHECK(ftruncate(fd, far - 1) == 0 && fstat(fd, &st) == 0 && st.st_size == far - 1);
    CHECK(posix_fadvise(fd, far, far, POSIX_FADV_DONTNEED) == 0);
    struct flock lock = {.l_type = F_WRLCK, .l_start = far, .l_len = 10};
    CHECK(fcntl(fd, F_SETLK, &lock) == 0 && fcntl(fd, F_GETLK, &lock) == 0 && lock.l_type == F_UNLCK);
    struct iovec parts[2] = {{"ab", 2}, {"cd", 2}};
    CHECK(pwritev(fd, parts, 2, 8) == 4 && pread(fd, text, 4, 8) == 4 && !memcmp(text, "abcd", 4));
    close(fd), unlink(path);

    struct timespec now, pause = {.tv_nsec = 1000000};
    struct timeval day;
    CHECK(clock_gettime(CLOCK_REALTIME, &now) == 0 && now.tv_sec > 1700000000);
    CHECK(gettimeofday(&day, NULL) == 0 && day.tv_sec - now.tv_sec < 10);
    CHECK(nanosleep(&pause, NULL) == 0);
    int pair[2], passed = -1;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    union { char room[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    struct iovec one = {"f", 1};
    struct msghdr message = {.msg_iov = &one, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET, header->cmsg_type = SCM_RIGHTS, header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &pair[0], sizeof(int));
    CHECK(sendmsg(pair[0], &message, 0) == 1);
    memset(&control, 0, sizeof(control));
    one.iov_base = text;
    message.msg_controllen = sizeof(control);
    CHECK(recvmsg(pair[1], &message, 0) == 1 && (header = CMSG_FIRSTHDR(&message)) != NULL);
    if (header) memcpy(&passed, CMSG_DATA(header), sizeof(int));
    CHECK(write(passed, "z", 1) == 1 && read(pair[1], text, 1) == 1 && text[0] == 'z');
    CHECK(getauxval(AT_HWCAP) & (1 << 12)); // neon
    CHECK(sysconf(_SC_PAGESIZE) == 4096);
}

int main(int argc, char **argv) {
    struct utsname name;
    for (; argc > 1 && argv[1][0] == '-'; --argc, ++argv) {
        if (!strcmp(argv[1], "-qemu")) no_fault_address = 1;
        else if (!strcmp(argv[1], "-small-files")) small_files = 1;
        else return 2;
    }
    // An AArch64 kernel's machine, and the 32-bit one only in the 32-bit personality; qemu-arm's is its own.
    CHECK(uname(&name) == 0 && (no_fault_address || !strcmp(name.machine, "aarch64")));
    CHECK(personality(PER_LINUX32) != -1 && uname(&name) == 0 && !strncmp(name.machine, "armv", 4));
    CHECK(personality(PER_LINUX) != -1);
    threads();
    signals();
    if (!no_fault_address) counters();
    restart();
    calls();
    volatile int copied = 42;
    int status = -1;
    pid_t child = fork();
    if (child == 0) {
        copied = 99;
        _exit(17);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 17 && copied == 42);
    puts(failures ? "FAILED" : "PASSED");
    fflush(stdout);
    if (argc > 1 && !failures) {
        child = vfork();
        if (child == 0) {
            execv(argv[1], argv + 1);
            _exit(127);
        }
        CHECK(waitpid(child, &status, 0) == child && status == 0);
        fflush(stdout);
        if (failures) return 1;
        execv(argv[1], argv + 1);
        return 126;
    }
    return failures != 0;
}
#endif

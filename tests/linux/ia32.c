// IA-32's own system calls in a 32-bit process (runtime/refactor/57-ia32.md), compared with the
// host's IA32_EMULATION: built with -target x86-linux-musl, it prints what each call gave back,
// and tests/linux/run.sh compares that with the same program run natively.
//
// musl reaches the time64 calls and the direct socket calls; Android's bionic for x86 reaches the
// older ones (32-bit time, socketcall, fstat64, _llseek). Those are called here by number, with
// IA-32's own structures, so that what they convert is what is checked.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/stat.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#if !defined(__i386__)
#error "build with -target x86-linux-musl"
#endif

static long call6(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    __asm__ volatile("push %%ebp\n\tmov %7, %%ebp\n\tint $0x80\n\tpop %%ebp"
                     : "=a"(r)
                     : "0"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e), "g"(f)
                     : "memory");
    return r;
}
#define SYS_ARGS(n, a, b, c, d, e, f, ...) call6(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define SYS(...) SYS_ARGS(__VA_ARGS__, 0, 0, 0, 0, 0, 0)

enum { F_GETLK64_ = 12, F_SETLK64_ = 13 };

enum {
    NR_waitpid = 7, NR_time = 13, NR_lseek = 19, NR_times = 43, NR_sigaction = 67, NR_getrlimit = 76,
    NR_getrusage = 77, NR_gettimeofday = 78, NR_mmap = 90, NR_statfs = 99, NR_socketcall = 102,
    NR_setitimer = 104, NR_getitimer = 105, NR_stat = 106, NR_fstat = 108, NR_wait4 = 114, NR_sysinfo = 116,
    NR_sigprocmask = 126, NR_llseek = 140, NR_getdents = 141, NR_newselect = 142, NR_readv = 145,
    NR_writev = 146, NR_nanosleep = 162, NR_rt_sigaction = 174, NR_rt_sigtimedwait = 177, NR_pread64 = 180,
    NR_pwrite64 = 181, NR_sigaltstack = 186, NR_ugetrlimit = 191, NR_mmap2 = 192, NR_ftruncate64 = 194,
    NR_stat64 = 195, NR_fstat64 = 197, NR_fcntl64 = 221, NR_futex = 240, NR_set_thread_area = 243,
    NR_get_thread_area = 244, NR_clock_gettime = 265, NR_clock_getres = 266, NR_statfs64 = 268,
    NR_utimes = 271, NR_waitid = 284, NR_fstatat64 = 300, NR_pselect6 = 308, NR_ppoll = 309,
    NR_timerfd_create = 322, NR_timerfd_settime = 325, NR_timerfd_gettime = 326,
    NR_clone = 120, NR_exit = 1, NR_utime = 30, NR_select = 82, NR_uname = 122, NR_personality = 136, NR_process_vm_readv = 347,
    NR_preadv2 = 378, NR_arch_prctl = 384, NR_rt_sigtimedwait_time64 = 421,
};

typedef struct { int32_t sec, nsec; } ts32;
typedef struct { int32_t sec, usec; } tv32;

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++failures;
}

static const char *dir;

static void path(char *out, size_t size, const char *name) { snprintf(out, size, "%s/%s", dir, name); }

// ---- Files --------------------------------------------------------------------------------------

typedef struct __attribute__((packed)) {
    uint64_t dev;
    uint32_t pad0, ino32, mode, nlink, uid, gid;
    uint64_t rdev;
    uint32_t pad3;
    int64_t size;
    uint32_t blksize;
    uint64_t blocks;
    uint32_t atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
    uint64_t ino;
} stat64_t;

typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink, uid, gid;
    uint32_t rdev, size, blksize, blocks, atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec, unused[2];
} stat32_t;

static void files(void) {
    char name[256];
    path(name, sizeof(name), "file");
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0640);
    check(fd >= 0, "open");
    check(fchmod(fd, 0640) == 0, "fchmod: the mode whatever the umask");
    check(write(fd, "0123456789", 10) == 10, "write");

    stat64_t s64;
    memset(&s64, 0xa5, sizeof(s64));
    check(SYS(NR_fstat64, fd, (long)&s64) == 0 && s64.size == 10 && (s64.mode & 0777) == 0640 &&
              s64.ino32 == (uint32_t)s64.ino && s64.nlink == 1,
          "fstat64: size, mode, inode, links");
    stat64_t at;
    check(SYS(NR_fstatat64, AT_FDCWD, (long)name, (long)&at, 0) == 0 && at.ino == s64.ino && at.size == 10,
          "fstatat64 names the same file");
    check(SYS(NR_stat64, (long)name, (long)&at) == 0 && at.ino == s64.ino && at.blksize == s64.blksize,
          "stat64");
    stat32_t s32;
    long r = SYS(NR_fstat, fd, (long)&s32);
    check((r == 0 && s32.size == 10 && (s32.mode & 0777) == 0640) || r == -EOVERFLOW, "fstat (struct stat)");
    check(SYS(NR_stat, (long)name, (long)&s32) == r, "stat agrees with fstat");

    // _llseek: the offset in two words, the result written as 64 bits.
    int64_t where = -1;
    check(SYS(NR_llseek, fd, 0, 4, (long)&where, SEEK_SET) == 0 && where == 4, "_llseek to 4");
    check(SYS(NR_lseek, fd, -1, SEEK_CUR) == 3, "lseek: a negative offset");
    check(SYS(NR_llseek, fd, 1, 0, (long)&where, SEEK_SET) == 0 && where == 0x100000000LL, "_llseek past 4 GiB");
    // An x86-64 kernel's lseek returns the low 32 bits of a position that does not fit (Linux's
    // ksys_lseek checks it against its own 64-bit off_t).
    check(SYS(NR_lseek, fd, 0, SEEK_CUR) == 0, "lseek: a position over 4 GiB, truncated");

    // pread64, pwrite64: the offset in two words.
    char bytes[8] = {0};
    check(SYS(NR_pread64, fd, (long)bytes, 3, 7, 0) == 3 && !memcmp(bytes, "789", 3), "pread64");
    check(SYS(NR_pwrite64, fd, (long)"ab", 2, 1, 0) == 2, "pwrite64");
    check(SYS(NR_pread64, fd, (long)bytes, 4, 0, 0) == 4 && !memcmp(bytes, "0ab3", 4), "pwrite64 wrote at 1");
    check(SYS(NR_ftruncate64, fd, 6, 0) == 0 && SYS(NR_fstat64, fd, (long)&s64) == 0 && s64.size == 6, "ftruncate64");

    // readv, writev: 32-bit iovecs.
    struct { uint32_t base, len; } iov[2] = {{(uint32_t)(uintptr_t)"xy", 2}, {(uint32_t)(uintptr_t)"z", 1}};
    SYS(NR_lseek, fd, 0, SEEK_SET);
    check(SYS(NR_writev, fd, (long)iov, 2) == 3, "writev");
    char a[2], b[4];
    struct { uint32_t base, len; } riov[2] = {{(uint32_t)(uintptr_t)a, 2}, {(uint32_t)(uintptr_t)b, 4}};
    SYS(NR_lseek, fd, 0, SEEK_SET);
    check(SYS(NR_readv, fd, (long)riov, 2) == 6 && !memcmp(a, "xy", 2) && !memcmp(b, "z3", 2), "readv");

    // fcntl64 with IA-32's packed struct flock64.
    struct __attribute__((packed)) { int16_t type, whence; int64_t start, len; int32_t pid; } lock = {F_WRLCK, SEEK_SET, 2, 3, 0};
    check(SYS(NR_fcntl64, fd, F_SETLK64_, (long)&lock) == 0, "fcntl64 F_SETLK64");
    pid_t child = fork();
    if (!child) {
        struct __attribute__((packed)) { int16_t type, whence; int64_t start, len; int32_t pid; } probe = {F_RDLCK, SEEK_SET, 0, 10, 0};
        int ok = SYS(NR_fcntl64, fd, F_GETLK64_, (long)&probe) == 0 && probe.type == F_WRLCK && probe.start == 2 &&
                 probe.len == 3 && probe.pid == getppid();
        _exit(ok ? 0 : 1);
    }
    int status;
    waitpid(child, &status, 0);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "fcntl64 F_GETLK64 in a child sees the lock");
    struct { int16_t type, whence; int32_t start, len, pid; } narrow = {F_UNLCK, SEEK_SET, 0, 0, 0};
    check(SYS(NR_fcntl64, fd, F_SETLK, (long)&narrow) == 0, "fcntl64 F_SETLK (struct flock)");
    check(SYS(NR_fcntl64, fd, F_GETFD) == 0 && SYS(NR_fcntl64, fd, F_SETFD, FD_CLOEXEC) == 0 &&
              SYS(NR_fcntl64, fd, F_GETFD) == FD_CLOEXEC,
          "fcntl64 F_SETFD");

    // utimes with struct timeval[2].
    tv32 times[2] = {{1000000000, 5}, {1100000000, 7}};
    check(SYS(NR_utimes, (long)name, (long)times) == 0 && SYS(NR_fstat64, fd, (long)&s64) == 0 &&
              s64.atime == 1000000000 && s64.mtime == 1100000000 && s64.mtime_nsec == 7000,
          "utimes");

    // statfs64: the size argument must be the structure's.
    unsigned char sfs[84];
    check(SYS(NR_statfs64, (long)name, 84, (long)sfs) == 0, "statfs64");
    check(SYS(NR_statfs64, (long)name, 88, (long)sfs) == -EINVAL, "statfs64 of another size is EINVAL");
    unsigned char sfs32[64];
    r = SYS(NR_statfs, (long)name, (long)sfs32);
    check(r == 0 || r == -EOVERFLOW, "statfs (struct statfs)");
    close(fd);

    // getdents: 32-bit records.
    int d = open(dir, O_RDONLY | O_DIRECTORY);
    char buffer[4096];
    long n = SYS(NR_getdents, d, (long)buffer, sizeof(buffer));
    int found = 0, dots = 0;
    for (long at_ = 0; n > 0 && at_ < n;) {
        uint16_t reclen;
        memcpy(&reclen, buffer + at_ + 8, 2);
        const char *entry = buffer + at_ + 10;
        unsigned char type = (unsigned char)buffer[at_ + reclen - 1];
        if (!strcmp(entry, "file") && type == DT_REG) found = 1;
        if (!strcmp(entry, ".") && type == DT_DIR) ++dots;
        at_ += reclen;
    }
    check(n > 0 && found && dots == 1, "getdents: the file, a regular file; '.' a directory");
    close(d);
    unlink(name);
}

// ---- Memory -------------------------------------------------------------------------------------

static void memory(void) {
    char name[256];
    path(name, sizeof(name), "pages");
    int fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
    ftruncate(fd, 3 * 4096);
    pwrite(fd, "page2", 5, 2 * 4096);
    long at = SYS(NR_mmap2, 0, 4096, PROT_READ, MAP_PRIVATE, fd, 2);
    check((unsigned long)at < 0xfffff000ul && !memcmp((void *)at, "page2", 5), "mmap2: the offset in pages");
    munmap((void *)at, 4096);
    uint32_t args[6] = {0, 4096, PROT_READ, MAP_PRIVATE, (uint32_t)fd, 2 * 4096};
    at = SYS(NR_mmap, (long)args);
    check((unsigned long)at < 0xfffff000ul && !memcmp((void *)at, "page2", 5), "old mmap: an array of arguments");
    munmap((void *)at, 4096);
    args[5] = 100;
    check(SYS(NR_mmap, (long)args) == -EINVAL, "old mmap: an offset not of pages is EINVAL");
    close(fd);
    unlink(name);
    // The address space ends below 4 GiB.
    void *high = mmap((void *)0xf0000000u, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(high != MAP_FAILED && (uintptr_t)high < 0xffffe000u, "a hint high in the space is under its end");
    munmap(high, 4096);
}

// ---- Time ---------------------------------------------------------------------------------------

static void time32(void) {
    ts32 t = {0, 0};
    check(SYS(NR_clock_gettime, CLOCK_MONOTONIC, (long)&t) == 0 && (t.sec || t.nsec) && t.nsec < 1000000000,
          "clock_gettime: a 32-bit timespec");
    ts32 res;
    check(SYS(NR_clock_getres, CLOCK_MONOTONIC, (long)&res) == 0 && res.sec == 0 && res.nsec == 1, "clock_getres");
    tv32 tv;
    int32_t now;
    check(SYS(NR_gettimeofday, (long)&tv, 0) == 0 && tv.sec > 1600000000 && tv.usec < 1000000, "gettimeofday");
    long r = SYS(NR_time, (long)&now);
    // Of the second the last tick was in: for up to a tick after a second begins, the one before.
    check(r == now && now >= (int32_t)tv.sec - 1, "time");
    ts32 sleep = {0, 20000000}, remain = {9, 9};
    check(SYS(NR_nanosleep, (long)&sleep, (long)&remain) == 0, "nanosleep");
    int32_t ticks[4];
    check(SYS(NR_times, (long)ticks) != -EFAULT, "times");

    // setitimer and getitimer: struct itimerval of 32-bit timevals.
    tv32 value[2] = {{0, 0}, {5, 0}}, old[2];
    check(SYS(NR_setitimer, ITIMER_REAL, (long)value, (long)old) == 0, "setitimer");
    check(SYS(NR_getitimer, ITIMER_REAL, (long)old) == 0 && old[1].sec >= 4 && old[1].sec <= 5, "getitimer");
    tv32 zero[2] = {{0, 0}, {0, 0}};
    SYS(NR_setitimer, ITIMER_REAL, (long)zero, 0);

    // timerfd_settime, timerfd_gettime: struct itimerspec of 32-bit timespecs.
    int fd = (int)SYS(NR_timerfd_create, CLOCK_MONOTONIC, 0);
    ts32 spec[2] = {{0, 0}, {30, 0}}, got[2];
    check(fd >= 0 && SYS(NR_timerfd_settime, fd, 0, (long)spec, 0) == 0, "timerfd_settime");
    check(SYS(NR_timerfd_gettime, fd, (long)got) == 0 && got[1].sec >= 29 && got[1].sec <= 30, "timerfd_gettime");
    close(fd);

    // A futex wait with a 32-bit timeout ends with ETIMEDOUT.
    int word = 0;
    ts32 brief = {0, 10000000};
    check(SYS(NR_futex, (long)&word, 128 /* FUTEX_WAIT_PRIVATE */, 0, (long)&brief) == -ETIMEDOUT,
          "futex: a timed wait ends");

    // select and ppoll with a 32-bit timeout and 32-bit fd_sets.
    int ends[2];
    pipe(ends);
    write(ends[1], "x", 1);
    uint32_t readable[2] = {0, 0};
    readable[ends[0] / 32] |= 1u << (ends[0] % 32);
    tv32 wait = {1, 0};
    check(SYS(NR_newselect, ends[0] + 1, (long)readable, 0, 0, (long)&wait) == 1 &&
              (readable[ends[0] / 32] >> (ends[0] % 32) & 1),
          "_newselect: the pipe is readable");
    uint32_t none[2] = {0, 0};
    none[ends[1] / 32] |= 1u << (ends[1] % 32);
    ts32 pwait = {0, 0};
    check(SYS(NR_pselect6, ends[1] + 1, 0, (long)none, 0, (long)&pwait, 0) == 1, "pselect6: the pipe is writable");
    struct { int32_t fd; int16_t events, revents; } poll = {ends[0], 1, 0};
    ts32 pp = {1, 0};
    check(SYS(NR_ppoll, (long)&poll, 1, (long)&pp, 0, 8) == 1 && poll.revents == 1, "ppoll");
    close(ends[0]);
    close(ends[1]);
}

// ---- Signals ------------------------------------------------------------------------------------

static volatile int caught, caught_code;
static volatile uintptr_t caught_stack;

static void handler(int sig, siginfo_t *info, void *context) {
    (void)context;
    caught = sig;
    caught_code = info->si_code;
    int local;
    caught_stack = (uintptr_t)&local;
}

static void old_handler(int sig) { caught = sig; }

static void signals(void) {
    // rt_sigaction with IA-32's struct sigaction (a 64-bit mask in two words).
    struct { uint32_t handler, flags, restorer, mask[2]; } act = {(uint32_t)(uintptr_t)handler, SA_SIGINFO, 0, {0, 0}}, old;
    // Without SA_RESTORER the handler returns through the vDSO's __kernel_rt_sigreturn.
    check(SYS(NR_rt_sigaction, SIGUSR1, (long)&act, (long)&old, 8) == 0, "rt_sigaction");
    check(SYS(NR_rt_sigaction, SIGUSR1, 0, (long)&old, 8) == 0 && old.handler == act.handler &&
              (old.flags & SA_SIGINFO),
          "rt_sigaction reads back");
    caught = 0;
    kill(getpid(), SIGUSR1);
    check(caught == SIGUSR1 && caught_code == SI_USER, "a handler with siginfo, returned through the vDSO");

    // The old sigaction: struct old_sigaction, its handler returning through __kernel_sigreturn.
    struct { uint32_t handler, mask, flags, restorer; } oact = {(uint32_t)(uintptr_t)old_handler, 0, 0, 0}, oold;
    check(SYS(NR_sigaction, SIGUSR2, (long)&oact, (long)&oold) == 0, "sigaction");
    caught = 0;
    kill(getpid(), SIGUSR2);
    check(caught == SIGUSR2, "an old handler, returned through sigreturn");

    // sigprocmask on the old word keeps the high word.
    sigset_t rt;
    sigemptyset(&rt);
    sigaddset(&rt, SIGRTMIN + 2);
    sigprocmask(SIG_BLOCK, &rt, NULL);
    uint32_t word = 1u << (SIGUSR1 - 1), was;
    check(SYS(NR_sigprocmask, SIG_SETMASK, (long)&word, (long)&was) == 0, "sigprocmask");
    sigset_t now;
    sigprocmask(SIG_SETMASK, NULL, &now);
    check(sigismember(&now, SIGUSR1) && sigismember(&now, SIGRTMIN + 2), "sigprocmask keeps the real-time signals");
    sigemptyset(&now);
    sigprocmask(SIG_SETMASK, &now, NULL);

    // sigaltstack with IA-32's stack_t; the handler runs on it.
    static char stack[16384];
    struct { uint32_t sp; int32_t flags; uint32_t size; } ss = {(uint32_t)(uintptr_t)stack, 0, sizeof(stack)}, oss;
    check(SYS(NR_sigaltstack, (long)&ss, (long)&oss) == 0, "sigaltstack");
    act.flags = SA_SIGINFO | SA_ONSTACK;
    SYS(NR_rt_sigaction, SIGUSR1, (long)&act, 0, 8);
    kill(getpid(), SIGUSR1);
    check(caught_stack >= (uintptr_t)stack && caught_stack < (uintptr_t)stack + sizeof(stack),
          "the handler ran on the alternate stack");
    check(SYS(NR_sigaltstack, 0, (long)&oss) == 0 && oss.sp == (uint32_t)(uintptr_t)stack && oss.size == sizeof(stack),
          "sigaltstack reads back");
    ss.flags = SS_DISABLE;
    SYS(NR_sigaltstack, (long)&ss, 0);

    // rt_sigtimedwait: siginfo in IA-32's layout, a 32-bit timeout.
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    sigprocmask(SIG_BLOCK, &usr2, NULL);
    union sigval v = {.sival_int = 42};
    sigqueue(getpid(), SIGUSR2, v);
    unsigned char info[128];
    ts32 wait = {1, 0};
    uint64_t set = 1ull << (SIGUSR2 - 1);
    long r = SYS(NR_rt_sigtimedwait, (long)&set, (long)info, (long)&wait, 8);
    int32_t signo, code, value;
    memcpy(&signo, info, 4);
    memcpy(&code, info + 8, 4);
    memcpy(&value, info + 20, 4);
    check(r == SIGUSR2 && signo == SIGUSR2 && code == SI_QUEUE && value == 42,
          "rt_sigtimedwait: siginfo with its value at byte 20");
    ts32 none = {0, 0};
    check(SYS(NR_rt_sigtimedwait, (long)&set, 0, (long)&none, 8) == -EAGAIN, "rt_sigtimedwait times out");
    sigprocmask(SIG_UNBLOCK, &usr2, NULL);
}

// ---- Processes ----------------------------------------------------------------------------------

static void processes(void) {
    pid_t child = fork();
    if (!child) _exit(7);
    int status = 0;
    check(SYS(NR_waitpid, child, (long)&status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 7,
          "waitpid");
    child = fork();
    if (!child) _exit(8);
    struct { tv32 utime, stime; int32_t rest[14]; } usage;
    check(SYS(NR_wait4, child, (long)&status, 0, (long)&usage) == child && WEXITSTATUS(status) == 8 &&
              usage.utime.usec < 1000000,
          "wait4 with a 32-bit rusage");
    child = fork();
    if (!child) _exit(9);
    unsigned char info[128] = {0};
    check(SYS(NR_waitid, P_PID, child, (long)info, WEXITED, 0) == 0, "waitid");
    int32_t signo, code, pid, exit_status;
    memcpy(&signo, info, 4);
    memcpy(&code, info + 8, 4);
    memcpy(&pid, info + 12, 4);
    memcpy(&exit_status, info + 20, 4);
    check(signo == SIGCHLD && code == CLD_EXITED && pid == child && exit_status == 9, "waitid's siginfo");

    uint32_t limit[2];
    check(SYS(NR_ugetrlimit, RLIMIT_NOFILE, (long)limit) == 0 && limit[0] > 0 && limit[0] <= limit[1], "ugetrlimit");
    check(SYS(NR_getrusage, RUSAGE_SELF, (long)&usage) == 0, "getrusage");
    struct { int32_t uptime; uint32_t loads[3], total, free, shared, buffer, totalswap, freeswap; uint16_t procs, pad;
             uint32_t totalhigh, freehigh, unit; char reserved[8]; } info32;
    check(SYS(NR_sysinfo, (long)&info32) == 0 && info32.uptime > 0 && info32.unit >= 1 && info32.total > 0 &&
              info32.procs > 0,
          "sysinfo: counts scaled to fit");

    // get_thread_area: the descriptor musl set for this thread.
    struct { int32_t entry; uint32_t base, limit, flags; } desc = {0, 0, 0, 0};
    unsigned short gs;
    __asm__("mov %%gs, %0" : "=r"(gs));
    desc.entry = gs >> 3;
    check(SYS(NR_get_thread_area, (long)&desc) == 0 && desc.base == (uint32_t)(uintptr_t)pthread_self(),
          "get_thread_area: GS's descriptor is the thread's");
}

static void *thread_main(void *arg) {
    (void)arg;
    unsigned short gs;
    __asm__("mov %%gs, %0" : "=r"(gs));
    struct { int32_t entry; uint32_t base, limit, flags; } desc = {gs >> 3, 0, 0, 0};
    long ok = SYS(NR_get_thread_area, (long)&desc) == 0 && desc.base == (uint32_t)(uintptr_t)pthread_self();
    return (void *)ok;
}

static void threads(void) {
    void *result[4];
    pthread_t thread[4];
    for (int i = 0; i < 4; ++i) pthread_create(&thread[i], NULL, thread_main, NULL);
    int ok = 1;
    for (int i = 0; i < 4; ++i) ok &= pthread_join(thread[i], &result[i]) == 0 && result[i];
    check(ok, "threads: each its own TLS descriptor (CLONE_SETTLS), and joined (CLONE_CHILD_CLEARTID)");
}

// ---- Sockets through socketcall -----------------------------------------------------------------

static void sockets(void) {
    int pair[2];
    uint32_t args[6] = {AF_UNIX, SOCK_STREAM, 0, (uint32_t)(uintptr_t)pair};
    check(SYS(NR_socketcall, 8 /* SYS_SOCKETPAIR */, (long)args) == 0, "socketcall socketpair");
    int ends[2];
    pipe(ends);
    // sendmsg with SCM_RIGHTS in IA-32's msghdr and cmsghdr.
    struct { uint32_t base, len; } iov = {(uint32_t)(uintptr_t)"fd", 2};
    struct { uint32_t len; int32_t level, type; int32_t fd; } control = {16, SOL_SOCKET, SCM_RIGHTS, ends[0]};
    struct { uint32_t name, namelen, iov, iovlen, control, controllen, flags; } msg = {
        0, 0, (uint32_t)(uintptr_t)&iov, 1, (uint32_t)(uintptr_t)&control, sizeof(control), 0};
    uint32_t send_args[3] = {(uint32_t)pair[0], (uint32_t)(uintptr_t)&msg, 0};
    check(SYS(NR_socketcall, 16 /* SYS_SENDMSG */, (long)send_args) == 2, "socketcall sendmsg with a descriptor");
    char text[4] = {0};
    struct { uint32_t base, len; } riov = {(uint32_t)(uintptr_t)text, sizeof(text)};
    struct { uint32_t len; int32_t level, type; int32_t fd; } got = {0, 0, 0, -1};
    struct { uint32_t name, namelen, iov, iovlen, control, controllen, flags; } rmsg = {
        0, 0, (uint32_t)(uintptr_t)&riov, 1, (uint32_t)(uintptr_t)&got, sizeof(got), 0};
    uint32_t recv_args[3] = {(uint32_t)pair[1], (uint32_t)(uintptr_t)&rmsg, 0};
    check(SYS(NR_socketcall, 17 /* SYS_RECVMSG */, (long)recv_args) == 2 && !memcmp(text, "fd", 2),
          "socketcall recvmsg");
    check(got.len == 16 && got.level == SOL_SOCKET && got.type == SCM_RIGHTS && rmsg.controllen == 16 &&
              got.fd >= 0 && got.fd != ends[0],
          "recvmsg: IA-32's control message, a new descriptor");
    write(ends[1], "!", 1);
    char one = 0;
    check(read(got.fd, &one, 1) == 1 && one == '!', "the descriptor received is the pipe");
    // SO_RCVTIMEO with a 32-bit timeval.
    tv32 timeout = {2, 500000}, back = {0, 0};
    uint32_t length = sizeof(back);
    uint32_t set_args[5] = {(uint32_t)pair[1], SOL_SOCKET, 20 /* SO_RCVTIMEO_OLD */, (uint32_t)(uintptr_t)&timeout, sizeof(timeout)};
    uint32_t get_args[5] = {(uint32_t)pair[1], SOL_SOCKET, 20, (uint32_t)(uintptr_t)&back,
                            (uint32_t)(uintptr_t)&length};
    check(SYS(NR_socketcall, 14 /* SYS_SETSOCKOPT */, (long)set_args) == 0 &&
              SYS(NR_socketcall, 15 /* SYS_GETSOCKOPT */, (long)get_args) == 0 && back.sec == 2 &&
              back.usec == 500000 && length == sizeof(back),
          "SO_RCVTIMEO_OLD: a 32-bit timeval");
    close(got.fd);
    close(ends[0]);
    close(ends[1]);
    close(pair[0]);
    close(pair[1]);
}

// ---- System V IPC through ipc(2) and the calls of its own ---------------------------------------

enum { NR_ipc = 117 };
enum { IPC_SEMOP = 1, IPC_SEMGET = 2, IPC_MSGSND = 11, IPC_MSGRCV = 12, IPC_MSGGET = 13, IPC_SHMAT = 21,
       IPC_SHMDT = 22, IPC_SHMGET = 23 };

static void sysv(void) {
    // Messages: ipc's MSGSND and MSGRCV (version 0: struct ipc_kludge), a 32-bit mtype.
    long q = SYS(NR_ipc, IPC_MSGGET, IPC_PRIVATE, IPC_CREAT | 0600);
    struct { int32_t type; char text[8]; } message = {7, "hello"}, got = {0, ""};
    check(q >= 0 && SYS(NR_ipc, IPC_MSGSND, q, 6, 0, (long)&message) == 0, "ipc MSGSND");
    // The ctl calls through the C library, which asks for IPC_64's structures.
    struct msqid_ds ds;
    check(msgctl((int)q, IPC_STAT, &ds) == 0 && ds.msg_qnum == 1 && ds.msg_cbytes == 6 &&
              (ds.msg_perm.mode & 0777) == 0600 && ds.msg_stime > 1600000000,
          "msgctl IPC_STAT: one message queued, its bytes, the mode, the time");
    uint32_t kludge[2] = {(uint32_t)(uintptr_t)&got, 7};
    check(SYS(NR_ipc, IPC_MSGRCV, q, 8, 0, (long)kludge) == 6 && got.type == 7 && !strcmp(got.text, "hello"),
          "ipc MSGRCV with ipc_kludge");
    ds.msg_qbytes = 4096;
    check(msgctl((int)q, IPC_SET, &ds) == 0 && msgctl((int)q, IPC_STAT, &ds) == 0 && ds.msg_qbytes == 4096,
          "msgctl IPC_SET");
    msgctl((int)q, IPC_RMID, NULL);

    // Semaphores: semctl IPC_STAT, ipc's SEMOP.
    long sem = SYS(NR_ipc, IPC_SEMGET, IPC_PRIVATE, 2, IPC_CREAT | 0600);
    struct semid_ds sds;
    check(sem >= 0 && semctl((int)sem, 0, IPC_STAT, &sds) == 0 && sds.sem_nsems == 2 && sds.sem_ctime > 1600000000,
          "semctl IPC_STAT: two semaphores, the time");
    struct { uint16_t num; int16_t op, flags; } op = {1, 3, 0};
    check(SYS(NR_ipc, IPC_SEMOP, sem, 1, 0, (long)&op) == 0 && semctl((int)sem, 1, GETVAL) == 3, "ipc SEMOP");
    semctl((int)sem, 0, IPC_RMID);

    // Shared memory: ipc's SHMAT stores the address it attached at.
    long shm = SYS(NR_ipc, IPC_SHMGET, IPC_PRIVATE, 8192, IPC_CREAT | 0600);
    uint32_t at = 0;
    check(shm >= 0 && SYS(NR_ipc, IPC_SHMAT, shm, 0, (long)&at, 0) == 0 && at, "ipc SHMAT");
    if (at) strcpy((char *)(uintptr_t)at, "shared");
    struct shmid_ds hds;
    check(shmctl((int)shm, IPC_STAT, &hds) == 0 && hds.shm_segsz == 8192 && hds.shm_nattch == 1 &&
              hds.shm_cpid == getpid(),
          "shmctl IPC_STAT: its size, one attach, its creator");
    check(SYS(NR_ipc, IPC_SHMDT, 0, 0, 0, at) == 0, "ipc SHMDT");
    shmctl((int)shm, IPC_RMID, NULL);
}

// ---- personality, and the calls 32-bit bionic and glibc use beside musl's -----------------------

static int machine_is(const char *name) {
    struct { char sysname[65], nodename[65], release[65], version[65], machine[65], domain[65]; } u;
    return SYS(NR_uname, (long)&u) == 0 && !strcmp(u.machine, name);
}

static void more(void) {
    // bionic's __libc_init_common: personality(0xffffffff), then PER_LINUX32 (8) kept by a child.
    long old = SYS(NR_personality, 0xffffffff);
    check(old >= 0 && (old & 0xff) == 0, "personality: PER_LINUX to begin with");
    check(SYS(NR_personality, (old & ~0xffL) | 8) == old && SYS(NR_personality, 0xffffffff) == ((old & ~0xffL) | 8),
          "personality: PER_LINUX32 set");
    check(machine_is("i686"), "uname under PER_LINUX32: i686");
    pid_t child = fork();
    if (!child) _exit(SYS(NR_personality, 0xffffffff) == ((old & ~0xffL) | 8) ? 0 : 1);
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "personality: a child keeps it");
    SYS(NR_personality, old);
    check(machine_is("x86_64"), "uname under PER_LINUX: x86_64");

    char name[256];
    path(name, sizeof(name), "utime");
    int fd = open(name, O_CREAT | O_RDWR | O_TRUNC, 0600);
    int32_t times[2] = {1000000, 2000000};
    stat64_t st;
    check(fd >= 0 && SYS(NR_utime, (long)name, (long)times) == 0 && SYS(NR_fstat64, fd, (long)&st) == 0 &&
              st.atime == 1000000 && st.mtime == 2000000,
          "utime: a 32-bit utimbuf");
    check(write(fd, "abcdef", 6) == 6, "write");
    char buf[4] = {0};
    struct { uint32_t base, len; } vec = {(uint32_t)(uintptr_t)buf, 3};
    check(SYS(NR_preadv2, fd, (long)&vec, 1, 2, 0, 0) == 3 && !memcmp(buf, "cde", 3), "preadv2: a split offset");
    close(fd);
    unlink(name);

    int pipes[2];
    check(pipe(pipes) == 0 && write(pipes[1], "x", 1) == 1, "pipe");
    uint32_t readable[32] = {0};
    readable[pipes[0] / 32] |= 1u << (pipes[0] % 32);
    tv32 zero = {0, 0};
    uint32_t args[5] = {(uint32_t)pipes[0] + 1, (uint32_t)(uintptr_t)readable, 0, 0, (uint32_t)(uintptr_t)&zero};
    check(SYS(NR_select, (long)args) == 1 && (readable[pipes[0] / 32] >> (pipes[0] % 32) & 1),
          "the old select: its arguments in a block");
    close(pipes[0]);
    close(pipes[1]);

    char source[8] = "remote!", copy[8] = {0};
    struct { uint32_t base, len; } local = {(uint32_t)(uintptr_t)copy, 8}, remote = {(uint32_t)(uintptr_t)source, 8};
    check(SYS(NR_process_vm_readv, getpid(), (long)&local, 1, (long)&remote, 1, 0) == 8 && !strcmp(copy, "remote!"),
          "process_vm_readv: 32-bit iovecs");

    // A user_desc's padding above its fields is never read (bionic's __init_user_desc leaves its
    // stack there), and a data segment that expands down (contents 1) is a TLS entry too.
    struct { int32_t entry; uint32_t base, limit, flags; } tls = {-1, 0x12345000, 0xfffff, 0xf2e1f053};
    check(SYS(NR_set_thread_area, (long)&tls) == 0 && tls.entry >= 12 && tls.entry <= 14,
          "set_thread_area: padding in the flags, contents 1");
    struct { int32_t entry; uint32_t base, limit, flags; } back = {tls.entry, 0, 0, 0xffffffff};
    check(SYS(NR_get_thread_area, (long)&back) == 0 && back.base == 0x12345000 && back.limit == 0xfffff &&
              back.flags == 0x53,
          "get_thread_area: the fields alone");
    struct { int32_t entry; uint32_t base, limit, flags; } code = {tls.entry, 0x1000, 0xfffff, 0x55};
    check(SYS(NR_set_thread_area, (long)&code) == -EINVAL, "set_thread_area: no code segment");
    // A child of clone(CLONE_SETTLS) with the same padding: without CLONE_VM it runs on as a fork does.
    tls.base = 0x23456000;
    long clone_child = SYS(NR_clone, 0x80000 | SIGCHLD, 0, 0, (long)&tls, 0);
    if (!clone_child) {
        struct { int32_t entry; uint32_t base, limit, flags; } mine = {tls.entry, 0, 0, 0};
        SYS(NR_get_thread_area, (long)&mine);
        SYS(NR_exit, mine.base == 0x23456000 && mine.flags == 0x53 ? 0 : 1);
    }
    status = 0;
    check(clone_child > 0 && waitpid((pid_t)clone_child, &status, 0) == clone_child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "clone(CLONE_SETTLS): padding in the flags");
    tls.base = tls.limit = tls.flags = 0;
    check(SYS(NR_set_thread_area, (long)&tls) == 0, "set_thread_area: an empty descriptor frees the entry");

    check(SYS(NR_arch_prctl, 0x1002, 0) == -EINVAL, "arch_prctl: no ARCH_SET_FS for IA-32");
    check(SYS(NR_arch_prctl, 0x1011, 0) == 1, "arch_prctl: ARCH_GET_CPUID");

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR2);
    unsigned char info[128] = {0};
    int64_t timeout[2] = {1, 0};
    int32_t signo;
    long got = SYS(NR_rt_sigtimedwait_time64, (long)&set, (long)info, (long)timeout, 8);
    memcpy(&signo, info, 4);
    check(got == SIGUSR2 && signo == SIGUSR2, "rt_sigtimedwait_time64: a 32-bit siginfo");
    sigprocmask(SIG_UNBLOCK, &set, NULL);
}

int main(int argc, char **argv) {
    char template[] = "/tmp/vmia-ia32-XXXXXX";
    dir = argc > 1 ? argv[1] : mkdtemp(template);
    setvbuf(stdout, NULL, _IONBF, 0);
    files();
    memory();
    time32();
    signals();
    processes();
    threads();
    sockets();
    sysv();
    more();
    if (argc <= 1) rmdir(dir);
    printf(failures ? "FAILED %d\n" : "PASSED\n", failures);
    return failures != 0;
}

// What Linux keeps per process that a host process running several guest processes (--debug window,
// refactor/22-single-process.md, section 15.6.1) has once for all of them: the CPU time a process has
// used (getrusage, times, the process CPU clock), its children's that it waited for, the signals a
// signalfd reads (those of the process that reads it), and memory: what a fork copies of pages the
// guest may not read, and whose memory /proc/PID/mem reads. Run natively first: every check passes
// there.
//
//   process_state EXEC_PATH [TEST...]   EXEC_PATH: this program, run again as "process_state burn MS"
//
// TEST: cputime, signalfd, memory; all without one. Prints "PASSED" and exits 0 when every check passes;
// otherwise names the first that does not.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const char *self_path;

static void check(int ok, const char *what) {
    if (ok) return;
    printf("FAILED %s (errno %d)\n", what, errno);
    fflush(stdout);
    exit(1);
}

// A child's verdict: its exit status says which check failed (0 none).
static void child_check(int ok, int code) {
    if (!ok) _exit(code);
}

static int64_t clock_ns(clockid_t clock) {
    struct timespec now;
    if (clock_gettime(clock, &now)) return -1;
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int64_t timeval_ns(struct timeval time) { return (int64_t)time.tv_sec * 1000000000 + time.tv_usec * 1000; }

static int64_t usage_ns(int who) {
    struct rusage usage;
    if (getrusage(who, &usage)) return -1;
    return timeval_ns(usage.ru_utime) + timeval_ns(usage.ru_stime);
}

static volatile uint64_t sink;

// Uses `ms` milliseconds of the calling thread's CPU time, whatever else runs on the machine.
static void burn(int ms) {
    int64_t end = clock_ns(CLOCK_THREAD_CPUTIME_ID) + (int64_t)ms * 1000000;
    while (clock_ns(CLOCK_THREAD_CPUTIME_ID) < end)
        for (int i = 0; i < 100000; ++i) sink = sink * 6364136223846793005u + 1442695040888963407u;
}

static void *burn_thread(void *argument) {
    burn((int)(intptr_t)argument);
    return NULL;
}

#define MS INT64_C(1000000)
enum { BURN = 300 };

// ---- CPU time ------------------------------------------------------------------------------------

// A fork child has used next to no CPU time, whatever its parent used before the fork: by
// getrusage, times and the process CPU clock (and its own pid's, from clock_getcpuclockid).
static void fresh_child(void) {
    burn(BURN);
    check(clock_ns(CLOCK_PROCESS_CPUTIME_ID) >= BURN * MS, "the parent's process CPU clock counts what it used");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(clock_ns(CLOCK_PROCESS_CPUTIME_ID) < 100 * MS, 2);
        child_check(usage_ns(RUSAGE_SELF) < 100 * MS, 3);
        struct tms tms;
        child_check(times(&tms) != (clock_t)-1 && tms.tms_utime + tms.tms_stime < 10, 4);
        child_check(tms.tms_cutime + tms.tms_cstime == 0, 5);
        child_check(usage_ns(RUSAGE_CHILDREN) == 0, 6);
        // Its own pid's clock is its own: what it used since the fork.
        burn(100);
        clockid_t own;
        child_check(!clock_getcpuclockid(getpid(), &own), 7);
        int64_t by_pid = clock_ns(own);
        child_check(by_pid >= 90 * MS && by_pid < 250 * MS, 8);
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid, "waitpid of the fresh child");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAILED a fork child's CPU time starts at zero (check %d, status %#x)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
        exit(1);
    }
}

// The CPU time of a child that ended, and of the grandchild it waited for, reaches the parent: in
// wait4's rusage, in RUSAGE_CHILDREN and times' tms_cutime, and in SIGCHLD's si_utime.
static void waited_children(void) {
    int64_t before = usage_ns(RUSAGE_CHILDREN);
    sigset_t chld, old;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    check(!sigprocmask(SIG_BLOCK, &chld, &old), "block SIGCHLD");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        pid_t grandchild = fork();
        child_check(grandchild >= 0, 2);
        if (!grandchild) {
            burn(BURN);
            _exit(0);
        }
        int status;
        child_check(waitpid(grandchild, &status, 0) == grandchild && status == 0, 3);
        child_check(usage_ns(RUSAGE_CHILDREN) >= BURN * MS * 9 / 10, 4);
        burn(BURN);
        _exit(0);
    }
    siginfo_t info;
    struct timespec limit = {60, 0};
    check(sigtimedwait(&chld, &info, &limit) == SIGCHLD, "SIGCHLD from the child");
    check(info.si_pid == pid, "SIGCHLD names the child");
    // Its own time, without its grandchild's: in clock ticks.
    check(info.si_utime + info.si_stime >= BURN / 10 * 9 / 10, "SIGCHLD's si_utime and si_stime count the child's CPU time");
    int status;
    struct rusage usage;
    check(wait4(pid, &status, 0, &usage) == pid, "wait4 of the child");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child's checks of its grandchild");
    int64_t waited = timeval_ns(usage.ru_utime) + timeval_ns(usage.ru_stime);
    // The child's and the grandchild's it waited for.
    check(waited >= 2 * BURN * MS * 9 / 10, "wait4's rusage counts the child's and its waited children's CPU time");
    check(usage_ns(RUSAGE_CHILDREN) - before >= 2 * BURN * MS * 9 / 10, "RUSAGE_CHILDREN counts the children waited for");
    struct tms tms;
    check(times(&tms) != (clock_t)-1 && tms.tms_cutime + tms.tms_cstime >= 2 * BURN / 10 * 9 / 10,
          "times' tms_cutime and tms_cstime count the children waited for");
    check(!sigprocmask(SIG_SETMASK, &old, NULL), "restore the mask");
}

// The process's CPU time is its threads': those that run and those that ended.
static void threads(void) {
    int64_t start = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    pthread_t thread;
    check(!pthread_create(&thread, NULL, burn_thread, (void *)(intptr_t)BURN), "pthread_create");
    burn(BURN);
    check(!pthread_join(thread, NULL), "pthread_join");
    int64_t total = clock_ns(CLOCK_PROCESS_CPUTIME_ID) - start;
    check(total >= 2 * BURN * MS * 9 / 10, "the process CPU clock counts a thread that ended");
    check(usage_ns(RUSAGE_SELF) >= 2 * BURN * MS * 9 / 10, "RUSAGE_SELF counts a thread that ended");
    check(clock_ns(CLOCK_PROCESS_CPUTIME_ID) >= clock_ns(CLOCK_THREAD_CPUTIME_ID), "the process's time is at least its thread's");
}

// A program a vfork child (posix_spawn) runs: what it uses reaches its parent.
static void spawned(void) {
    int64_t before = usage_ns(RUSAGE_CHILDREN);
    char ms[16];
    snprintf(ms, sizeof(ms), "%d", BURN);
    char *const argv[] = {(char *)self_path, "burn", ms, NULL};
    pid_t pid;
    check(!posix_spawn(&pid, self_path, NULL, NULL, argv, environ), "posix_spawn");
    int status;
    struct rusage usage;
    check(wait4(pid, &status, 0, &usage) == pid && status == 0, "wait4 of the spawned program");
    check(timeval_ns(usage.ru_utime) + timeval_ns(usage.ru_stime) >= BURN * MS * 9 / 10,
          "wait4's rusage counts a spawned program's CPU time");
    check(usage_ns(RUSAGE_CHILDREN) - before >= BURN * MS * 9 / 10, "RUSAGE_CHILDREN counts a spawned program");
}

static void cputime(void) {
    fresh_child();
    waited_children();
    threads();
    spawned();
}

// ---- signalfd ------------------------------------------------------------------------------------

// A signalfd reads the signals of the process that reads it (Linux's signalfd_dequeue: current's),
// not those of the process that made it.
static int signal_pair_child(int fd, int expect_own) {
    // The child's own SIGUSR1 is there to read; the parent's SIGUSR2 is not.
    struct signalfd_siginfo info;
    ssize_t got = read(fd, &info, sizeof(info));
    if (got != (ssize_t)sizeof(info)) return 2;
    if ((int)info.ssi_signo != expect_own) return 3;
    if ((pid_t)info.ssi_pid != getpid()) return 4;
    // Nothing more for this process: SIGUSR2 is the parent's.
    got = read(fd, &info, sizeof(info));
    if (got != -1 || errno != EAGAIN) return 5;
    return 0;
}

static void signalfd_inherited(void) {
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    check(!sigprocmask(SIG_BLOCK, &mask, &old), "block SIGUSR1 and SIGUSR2");
    int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    check(fd >= 0, "signalfd");
    check(!kill(getpid(), SIGUSR2), "SIGUSR2 to the parent");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        if (kill(getpid(), SIGUSR1)) _exit(6);
        _exit(signal_pair_child(fd, SIGUSR1));
    }
    int status;
    check(waitpid(pid, &status, 0) == pid, "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAILED an inherited signalfd reads the child's own signals (check %d, status %#x)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
        exit(1);
    }
    // The parent's SIGUSR2 is still the parent's, and the child's SIGUSR1 was never the parent's.
    struct signalfd_siginfo info;
    check(read(fd, &info, sizeof(info)) == (ssize_t)sizeof(info) && info.ssi_signo == SIGUSR2,
          "the parent reads its own SIGUSR2 after the child read its");
    check(read(fd, &info, sizeof(info)) == -1 && errno == EAGAIN, "the parent has nothing more");
    close(fd);
    check(!sigprocmask(SIG_SETMASK, &old, NULL), "restore the mask");
}

// The same signalfd passed to another process with SCM_RIGHTS: the receiver reads its own signals.
static void signalfd_passed(void) {
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    check(!sigprocmask(SIG_BLOCK, &mask, &old), "block SIGUSR1 and SIGUSR2");
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), "socketpair");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        close(pair[0]);
        char byte;
        char control[CMSG_SPACE(sizeof(int))];
        struct iovec vector = {&byte, 1};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                                 .msg_controllen = sizeof(control)};
        if (recvmsg(pair[1], &message, 0) != 1) _exit(7);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        if (!header || header->cmsg_type != SCM_RIGHTS) _exit(8);
        int fd;
        memcpy(&fd, CMSG_DATA(header), sizeof(fd));
        if (kill(getpid(), SIGUSR1)) _exit(6);
        _exit(signal_pair_child(fd, SIGUSR1));
    }
    close(pair[1]);
    int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    check(fd >= 0, "signalfd");
    check(!kill(getpid(), SIGUSR2), "SIGUSR2 to the parent");
    char byte = 0;
    char control[CMSG_SPACE(sizeof(int))];
    memset(control, 0, sizeof(control));
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = sizeof(control)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    check(sendmsg(pair[0], &message, 0) == 1, "sendmsg of the signalfd");
    int status;
    check(waitpid(pid, &status, 0) == pid, "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAILED a signalfd passed with SCM_RIGHTS reads the receiver's own signals (check %d, status %#x)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
        exit(1);
    }
    struct signalfd_siginfo info;
    check(read(fd, &info, sizeof(info)) == (ssize_t)sizeof(info) && info.ssi_signo == SIGUSR2,
          "the sender reads its own SIGUSR2");
    close(fd);
    close(pair[0]);
    check(!sigprocmask(SIG_SETMASK, &old, NULL), "restore the mask");
}

static void signalfd_tests(void) {
    signalfd_inherited();
    signalfd_passed();
}

// ---- Memory --------------------------------------------------------------------------------------

// A fork copies every private page, also those the guest may not read (PROT_NONE): of anonymous
// memory, and the pages a private file mapping wrote. The child sees them once it makes them readable.
static void fork_hidden(void) {
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *anonymous = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(anonymous != MAP_FAILED, "mmap of anonymous memory");
    anonymous[0] = 0x5a;
    anonymous[page + 7] = 0xa5;
    char path[] = "/tmp/process_state.XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0, "mkstemp");
    unlink(path);
    check(!ftruncate(fd, page), "ftruncate");
    unsigned char *file = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    check(file != MAP_FAILED, "mmap of the file");
    file[3] = 0x3c;
    check(!mprotect(anonymous, 2 * page, PROT_NONE) && !mprotect(file, page, PROT_NONE), "mprotect PROT_NONE");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(!mprotect(anonymous, 2 * page, PROT_READ), 2);
        child_check(anonymous[0] == 0x5a && anonymous[page + 7] == 0xa5 && anonymous[1] == 0, 3);
        child_check(!mprotect(file, page, PROT_READ), 4);
        child_check(file[3] == 0x3c && file[4] == 0, 5);
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid, "waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAILED a fork child's PROT_NONE pages hold its parent's bytes (check %d, status %#x)\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
        exit(1);
    }
    munmap(anonymous, 2 * page);
    munmap(file, page);
    close(fd);
}

static volatile uint64_t marker = 1;

// /proc/PID/mem of one process, read by another through a descriptor it inherited: the bytes are
// the first one's, whichever process reads them.
static void other_memory(void) {
    int ready[2], done[2];
    check(!pipe(ready) && !pipe(done), "pipe");
    pid_t holder = fork();
    check(holder >= 0, "fork");
    if (!holder) {
        close(done[1]);
        marker = 0x1111111111111111;
        char byte = 1;
        if (write(ready[1], &byte, 1) != 1) _exit(2);
        if (read(done[0], &byte, 1) < 0) _exit(3); // until the parent's end closes
        _exit(0);
    }
    close(done[0]);
    char byte;
    check(read(ready[0], &byte, 1) == 1, "the holder is ready");
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/mem", (int)holder);
    int mem = open(path, O_RDONLY);
    check(mem >= 0, "open of the holder's /proc/PID/mem");
    uint64_t seen = 0;
    check(pread(mem, &seen, sizeof(seen), (off_t)(uintptr_t)&marker) == sizeof(seen) && seen == 0x1111111111111111,
          "the parent reads the holder's memory");
    pid_t reader = fork();
    check(reader >= 0, "fork");
    if (!reader) {
        marker = 0x2222222222222222;
        uint64_t value = 0;
        _exit(pread(mem, &value, sizeof(value), (off_t)(uintptr_t)&marker) == sizeof(value) &&
                      value == 0x1111111111111111
                  ? 0
                  : 2);
    }
    int status;
    check(waitpid(reader, &status, 0) == reader, "waitpid of the reader");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "another process reads the holder's memory, not its own");
    close(done[1]);
    check(waitpid(holder, &status, 0) == holder && status == 0, "waitpid of the holder");
    close(mem);
    close(ready[0]);
    close(ready[1]);
}

static void memory(void) {
    fork_hidden();
    other_memory();
}

static const struct {
    const char *name;
    void (*run)(void);
} tests[] = {{"cputime", cputime}, {"signalfd", signalfd_tests}, {"memory", memory}};
enum { TESTS = sizeof(tests) / sizeof(tests[0]) };

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "burn")) {
        burn(atoi(argv[2]));
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: process_state EXEC_PATH [cputime|signalfd|memory]...\n");
        return 2;
    }
    self_path = argv[1];
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 2; i < argc; ++i) {
        int known = 0;
        for (int t = 0; t < TESTS; ++t) known |= !strcmp(argv[i], tests[t].name);
        if (!known) {
            fprintf(stderr, "process_state: unknown test %s\n", argv[i]);
            return 2;
        }
    }
    for (int t = 0; t < TESTS; ++t) {
        int chosen = argc == 2;
        for (int i = 2; i < argc; ++i) chosen |= !strcmp(argv[i], tests[t].name);
        if (chosen) tests[t].run();
    }
    printf("PASSED\n");
    return 0;
}

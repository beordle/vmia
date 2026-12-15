// pidfds (runtime/core/task/pidfd.h): pidfd_open, clone's and clone3's CLONE_PIDFD, poll and epoll
// on a pidfd, waitid(P_PIDFD), pidfd_send_signal with a pidfd and with a /proc/ID directory, what a
// child of the clone that made one has of it, pidfds of one thread (PIDFD_THREAD, CLONE_PIDFD with
// CLONE_THREAD) and ioctl's PIDFD_GET_INFO. The expectations are Linux's (6.15 and later): run it
// on the host kernel first. A kernel without PIDFD_THREAD (before 6.9), which also does not hang up
// a reaped child's pidfd, or without PIDFD_GET_INFO (before 6.13) has those checks skipped, each
// group with a "skip" line: the worker has both. Prints "ok NAME" or "FAIL NAME: DETAIL", then
// "DONE"; exit 0 when all passed.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x1000
#endif
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#define PIDFD_NONBLOCK O_NONBLOCK
#define PIDFD_THREAD O_EXCL
#define PIDFD_SIGNAL_THREAD 1

// struct pidfd_info as Linux 6.15 has it: its first version, 64 bytes.
struct pidfd_info_v0 {
    uint64_t mask, cgroupid;
    uint32_t pid, tgid, ppid, ruid, rgid, euid, egid, suid, sgid, fsuid, fsgid;
    int32_t exit_code;
};
#define PIDFD_GET_INFO_SIZED(size) _IOC(_IOC_READ | _IOC_WRITE, 0xFF, 11, size)
#define PIDFD_GET_INFO PIDFD_GET_INFO_SIZED(sizeof(struct pidfd_info_v0))
#define PIDFD_INFO_PID 1u
#define PIDFD_INFO_CREDS 2u
#define PIDFD_INFO_EXIT 8u

struct clone_args_v0 {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
};

static int failures;
static int has_thread_pidfds, has_info; // what this kernel has (probe_kernel)

static void check(int ok, const char *name, const char *detail) {
    if (ok) {
        printf("ok %s\n", name);
    } else {
        printf("FAIL %s: %s (errno %d)\n", name, detail, errno);
        ++failures;
    }
    fflush(stdout);
}

static int pidfd_open(pid_t pid, unsigned flags) { return (int)syscall(SYS_pidfd_open, pid, flags); }

static int pidfd_send_signal(int fd, int signal, siginfo_t *info, unsigned flags) {
    return (int)syscall(SYS_pidfd_send_signal, fd, signal, info, flags);
}

// The lowest descriptor not open: where the next one goes.
static int next_fd(void) {
    int fd = dup(0);
    close(fd);
    return fd;
}

// A child that waits for a byte on `gate` (or its end) and exits with `code`.
static pid_t gated_child(int gate[2], int code) {
    if (pipe(gate)) return -1;
    pid_t pid = fork();
    if (!pid) {
        char byte;
        close(gate[1]);
        while (read(gate[0], &byte, 1) < 0 && errno == EINTR) {}
        _exit(code);
    }
    close(gate[0]);
    return pid;
}

static short revents(int fd, int timeout_ms) {
    struct pollfd entry = {.fd = fd, .events = POLLIN};
    int ready = poll(&entry, 1, timeout_ms);
    return ready < 0 ? -1 : ready ? entry.revents : 0;
}

// The revents of the pidfd of a thread that is ending, once it has hung up. Linux's pidfd_poll has
// it readable alone (POLLIN) from exit_notify, while the thread is ending (exit_state) but not yet
// released, and readable and hung up once release_task has detached its pid, which wakes the pid's
// pollers (kernel/pid.c __change_pid from 6.9, kernel/exit.c __unhash_process from 6.16);
// pthread_join returns earlier still, at CLONE_CHILD_CLEARTID (mm_release). So a first poll for
// POLLIN can see it alone. A poll that asks for no event waits for that wakeup: POLLHUP is always
// reported. Every kernel with PIDFD_THREAD (6.9) has it; a missing one is the harness watchdog's.
static short revents_thread_gone(int fd) {
    struct pollfd entry = {.fd = fd, .events = 0};
    if (fd < 0 || poll(&entry, 1, -1) < 0) return -1; // poll would wait on a negative one for ever
    errno = 0; // a stale one would read as the poll's
    return revents(fd, 0);
}

// The "Pid:" line of the pidfd's /proc/self/fdinfo, or -2 when it has none.
static int fdinfo_pid(int fd) {
    char path[64], text[512];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
    int file = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t size = file < 0 ? -1 : read(file, text, sizeof(text) - 1);
    if (file >= 0) close(file);
    if (size <= 0) return -2;
    text[size] = 0;
    const char *line = strstr(text, "\nPid:\t");
    return line ? atoi(line + 6) : -2;
}

static void test_open_poll_wait(void) {
    int gate[2];
    pid_t pid = gated_child(gate, 7);
    int fd = pidfd_open(pid, 0);
    check(fd >= 0, "open", "pidfd_open of a child");
    if (fd < 0) return;
    check(fcntl(fd, F_GETFD) == FD_CLOEXEC, "open-cloexec", "a pidfd is close-on-exec");
    check(revents(fd, 0) == 0, "poll-running", "not readable while the child runs");
    check(fdinfo_pid(fd) == pid, "fdinfo-pid", "fdinfo's Pid: is the child's");
    close(gate[1]);
    check(revents(fd, 5000) == POLLIN, "poll-ended", "readable, not hung up, once the child ended");
    siginfo_t info = {0};
    int waited = waitid(P_PIDFD, (id_t)fd, &info, WEXITED);
    check(!waited && info.si_pid == pid && info.si_code == CLD_EXITED && info.si_status == 7, "waitid-pidfd",
          "waitid(P_PIDFD) reaps the child with its status");
    if (has_thread_pidfds)
        check(revents(fd, 0) == (POLLIN | POLLHUP), "poll-reaped", "readable and hung up once reaped");
    check(fdinfo_pid(fd) == -1, "fdinfo-reaped", "fdinfo's Pid: is -1 once reaped");
    errno = 0;
    check(waitid(P_PIDFD, (id_t)fd, &info, WEXITED) < 0 && errno == ECHILD, "waitid-reaped", "ECHILD once reaped");
    errno = 0;
    check(pidfd_send_signal(fd, 0, NULL, 0) < 0 && errno == ESRCH, "signal-reaped", "ESRCH once reaped");
    errno = 0;
    check(pidfd_open(pid, 0) < 0 && errno == ESRCH, "open-reaped", "ESRCH for a reaped pid");
    char byte;
    errno = 0;
    check(read(fd, &byte, 1) < 0 && errno == EINVAL, "read", "a pidfd has nothing to read");
    close(fd);
}

static void test_nonblock(void) {
    int gate[2];
    pid_t pid = gated_child(gate, 0);
    int fd = pidfd_open(pid, PIDFD_NONBLOCK);
    check(fd >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK), "nonblock-flag", "PIDFD_NONBLOCK is O_NONBLOCK");
    siginfo_t info = {0};
    errno = 0;
    check(waitid(P_PIDFD, (id_t)fd, &info, WEXITED) < 0 && errno == EAGAIN, "nonblock-waitid",
          "EAGAIN while the child runs");
    info.si_pid = 1;
    check(!waitid(P_PIDFD, (id_t)fd, &info, WEXITED | WNOHANG) && info.si_pid == 0, "nonblock-wnohang",
          "WNOHANG: 0 and no child");
    close(gate[1]);
    revents(fd, 5000);
    check(!waitid(P_PIDFD, (id_t)fd, &info, WEXITED) && info.si_pid == pid, "nonblock-ended",
          "the ended child is reaped");
    close(fd);
}

// A signal is pending in its receiver once pidfd_send_signal (or kill) returns: what the receiver
// sees of what the sender did after it (here the end of a pipe) comes after the signal. The child
// blocks in read until its parent closes the pipe; it must have taken the signal by the time the
// read returns end of file. Many rounds, as a receiver that took the signal late would pass one by
// chance; kill and pidfd_send_signal by turns.
static volatile sig_atomic_t ordered_signal;

static void on_ordered(int signal) { ordered_signal = signal; }

static void test_send_ordered(void) {
    int late = 0, rounds = 200;
    for (int round = 0; round < rounds && !late; ++round) {
        int gate[2], ready[2];
        if (pipe(gate) || pipe(ready)) return;
        pid_t pid = fork();
        if (!pid) {
            struct sigaction action = {.sa_handler = on_ordered, .sa_flags = SA_RESTART};
            sigaction(SIGUSR1, &action, NULL);
            close(gate[1]);
            close(ready[0]);
            write(ready[1], "r", 1);
            char byte;
            while (read(gate[0], &byte, 1) < 0 && errno == EINTR) {}
            _exit(ordered_signal == SIGUSR1 ? 0 : 1);
        }
        close(gate[0]);
        close(ready[1]);
        // The child's handler is in place: the signal may come before its read begins or during it.
        char byte;
        read(ready[0], &byte, 1);
        close(ready[0]);
        if (round % 2) {
            int fd = pidfd_open(pid, 0);
            if (fd < 0 || pidfd_send_signal(fd, SIGUSR1, NULL, 0)) late = 1;
            if (fd >= 0) close(fd);
        } else if (kill(pid, SIGUSR1)) {
            late = 1;
        }
        close(gate[1]);
        int status = -1;
        waitpid(pid, &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) late = 1;
    }
    check(!late, "send-before-eof", "the child read end of file before it took the signal sent before the close");
}

static void test_open_errors(void) {
    errno = 0;
    check(pidfd_open(getpid(), 1) < 0 && errno == EINVAL, "open-flags", "EINVAL for unknown flags");
    errno = 0;
    check(pidfd_open(0, 0) < 0 && errno == EINVAL, "open-zero", "EINVAL for pid 0");
    errno = 0;
    check(pidfd_open(-1, 0) < 0 && errno == EINVAL, "open-negative", "EINVAL for pid -1");
    errno = 0;
    check(waitid(P_PIDFD, 0, &(siginfo_t){0}, WEXITED) < 0 && errno == EBADF, "waitid-not-pidfd",
          "EBADF for a descriptor that is no pidfd");
}

static volatile sig_atomic_t got_signal, got_code, got_value;

static void on_usr1(int signal, siginfo_t *info, void *context) {
    (void)context;
    got_signal = signal;
    got_code = info->si_code;
    got_value = info->si_value.sival_int;
}

static void test_send_signal(void) {
    int ready[2], gate[2];
    if (pipe(ready) || pipe(gate)) return;
    pid_t pid = fork();
    if (!pid) {
        struct sigaction action = {.sa_sigaction = on_usr1, .sa_flags = SA_SIGINFO};
        sigaction(SIGUSR1, &action, NULL);
        close(ready[0]);
        close(gate[1]);
        write(ready[1], "r", 1);
        char byte;
        while (read(gate[0], &byte, 1) < 0 && errno == EINTR) {}
        _exit(got_signal == SIGUSR1 && got_code == SI_QUEUE && got_value == 42 ? 0 : 1);
    }
    close(ready[1]);
    close(gate[0]);
    char byte;
    read(ready[0], &byte, 1);
    int fd = pidfd_open(pid, 0);
    siginfo_t info = {.si_signo = SIGUSR1, .si_code = SI_QUEUE, .si_pid = getpid(), .si_uid = getuid()};
    info.si_value.sival_int = 42;
    check(!pidfd_send_signal(fd, SIGUSR1, &info, 0), "send-siginfo", "a queued signal with its value");
    errno = 0;
    check(pidfd_send_signal(fd, SIGUSR1, &info, 99999) < 0 && errno == EINVAL, "send-flags", "EINVAL for flags");
    errno = 0;
    check(pidfd_send_signal(fd, SIGUSR2, &info, 0) < 0 && errno == EINVAL, "send-signo",
          "EINVAL when si_signo is not the signal");
    siginfo_t user = {.si_signo = SIGUSR1, .si_code = SI_USER};
    errno = 0;
    check(pidfd_send_signal(fd, SIGUSR1, &user, 0) < 0 && errno == EPERM, "send-code",
          "EPERM for the kernel's codes to another process");
    errno = 0;
    check(pidfd_send_signal(fd, 65, NULL, 0) < 0 && errno == EINVAL, "send-range", "EINVAL for signal 65");
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d", (int)pid);
    int directory = open(path, O_DIRECTORY | O_CLOEXEC);
    check(directory >= 0 && !pidfd_send_signal(directory, 0, NULL, 0), "send-proc-dir",
          "an open /proc/PID directory names its process");
    close(directory);
    directory = open("/proc/self", O_DIRECTORY | O_CLOEXEC);
    check(directory >= 0 && !pidfd_send_signal(directory, 0, NULL, 0), "send-proc-self", "/proc/self names the caller");
    close(directory);
    int file = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    errno = 0;
    check(pidfd_send_signal(file, 0, NULL, 0) < 0 && errno == EBADF, "send-not-pidfd",
          "EBADF for a file that names no process");
    close(file);
    close(gate[1]);
    int status = -1;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "send-received", "the child got the signal and its value");
    close(fd);
    close(ready[0]);
}

static void test_clone3(void) {
    int pidfd = -1;
    int expected = next_fd();
    struct clone_args_v0 args = {.flags = CLONE_PIDFD, .pidfd = (uint64_t)(uintptr_t)&pidfd, .exit_signal = SIGCHLD};
    long pid = syscall(SYS_clone3, &args, sizeof(args));
    if (!pid) {
        // The child does not have the parent's pidfd, and its copy of the word is as it was.
        _exit(fcntl(expected, F_GETFD) < 0 && errno == EBADF && pidfd == -1 ? 0 : 1);
    }
    check(pid > 0 && pidfd == expected, "clone3-pidfd", "the parent's word holds its new descriptor");
    if (pid <= 0) return;
    check(fcntl(pidfd, F_GETFD) == FD_CLOEXEC, "clone3-cloexec", "CLONE_PIDFD's descriptor is close-on-exec");
    siginfo_t info = {0};
    check(!waitid(P_PIDFD, (id_t)pidfd, &info, WEXITED) && info.si_pid == pid && info.si_status == 0,
          "clone3-child", "the child had no pidfd of its own");
    close(pidfd);
    args.pidfd = 8; // not a mapped address
    errno = 0;
    check(syscall(SYS_clone3, &args, sizeof(args)) < 0 && errno == EFAULT, "clone3-efault",
          "EFAULT for a pidfd address that cannot be written");
    check(next_fd() == expected, "clone3-efault-nothing", "nothing left open by the failed clone");
}

static void test_clone(void) {
    int pidfd = -1;
    int expected = next_fd();
    long pid = syscall(SYS_clone, CLONE_PIDFD | SIGCHLD, 0, &pidfd, 0, 0);
    if (!pid) _exit(fcntl(expected, F_GETFD) < 0 && errno == EBADF ? 0 : 1);
    check(pid > 0 && pidfd == expected, "clone-pidfd", "clone writes the descriptor at parent_tid");
    if (pid <= 0) return;
    int status = -1;
    waitpid((pid_t)pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "clone-child", "the child had no pidfd of its own");
    close(pidfd);
    errno = 0;
    check(syscall(SYS_clone, CLONE_PIDFD | CLONE_PARENT_SETTID | SIGCHLD, 0, &pidfd, 0, 0) < 0 && errno == EINVAL,
          "clone-parent-settid", "EINVAL with CLONE_PARENT_SETTID, whose word it takes");
    errno = 0;
    check(syscall(SYS_clone, CLONE_PIDFD | CLONE_DETACHED | SIGCHLD, 0, &pidfd, 0, 0) < 0 && errno == EINVAL,
          "clone-detached", "EINVAL with CLONE_DETACHED");
}

static int vfork_expected;

static int vfork_child(void *argument) {
    (void)argument;
    _exit(fcntl(vfork_expected, F_GETFD) < 0 && errno == EBADF ? 0 : 1);
}

static void test_vfork(void) {
    static char stack[64 * 1024] __attribute__((aligned(16)));
    int pidfd = -1;
    vfork_expected = next_fd();
    pid_t pid = clone(vfork_child, stack + sizeof(stack), CLONE_VM | CLONE_VFORK | CLONE_PIDFD | SIGCHLD, NULL,
                      &pidfd);
    check(pid > 0 && pidfd == vfork_expected, "vfork-pidfd", "a vfork's parent has the pidfd");
    if (pid <= 0) return;
    siginfo_t info = {0};
    check(!waitid(P_PIDFD, (id_t)pidfd, &info, WEXITED) && info.si_pid == pid && info.si_status == 0, "vfork-child",
          "the vfork child's own table had no pidfd");
    close(pidfd);
}

static void test_epoll_and_fork(void) {
    int gate[2];
    pid_t pid = gated_child(gate, 0);
    int fd = pidfd_open(pid, 0);
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
    check(!epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event), "epoll-add", "a pidfd in an epoll");
    check(epoll_wait(epoll, &event, 1, 0) == 0, "epoll-running", "no event while the child runs");
    // A fork child inherits a pidfd made before the fork, and may use it.
    pid_t other = fork();
    if (!other) _exit(fcntl(fd, F_GETFD) == FD_CLOEXEC && !pidfd_send_signal(fd, 0, NULL, 0) ? 0 : 1);
    int status = -1;
    waitpid(other, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fork-inherits", "a fork child has the pidfd and uses it");
    close(gate[1]);
    check(epoll_wait(epoll, &event, 1, 5000) == 1 && (event.events & EPOLLIN) && event.data.fd == fd, "epoll-ended",
          "EPOLLIN once the child ended");
    waitpid(pid, NULL, 0);
    close(epoll);
    close(fd);
}

// ---- One thread's pidfd (PIDFD_THREAD) --------------------------------------------------------

static volatile pid_t signalled_thread;

static void on_usr2(int signal) {
    (void)signal;
    signalled_thread = (pid_t)syscall(SYS_gettid);
}

static int thread_gate[2];
static volatile pid_t thread_tid;

static void *gated_thread(void *argument) {
    thread_tid = (pid_t)syscall(SYS_gettid);
    char byte;
    while (read(thread_gate[0], &byte, 1) < 0 && errno == EINTR) {}
    return argument;
}

// Whether a SIGUSR2 that `send` sends lands on thread `tid`, within a second.
static int lands_on(pid_t tid, int fd, unsigned flags) {
    signalled_thread = 0;
    if (pidfd_send_signal(fd, SIGUSR2, NULL, flags)) return 0;
    for (int i = 0; i < 1000 && !signalled_thread; ++i) usleep(1000);
    return signalled_thread == tid;
}

static void test_thread(void) {
    struct sigaction action = {.sa_handler = on_usr2};
    sigaction(SIGUSR2, &action, NULL);
    pthread_t thread;
    if (pipe(thread_gate) || pthread_create(&thread, NULL, gated_thread, NULL)) return;
    while (!thread_tid) usleep(1000);
    pid_t tid = thread_tid;
    errno = 0;
    check(pidfd_open(tid, 0) < 0 && errno == ENOENT, "thread-open-process",
          "ENOENT for a thread's id without PIDFD_THREAD");
    errno = 0;
    check(pidfd_open(tid, PIDFD_THREAD | 1) < 0 && errno == EINVAL, "thread-open-flags", "EINVAL for unknown flags");
    int fd = pidfd_open(tid, PIDFD_THREAD);
    check(fd >= 0 && (fcntl(fd, F_GETFL) & (O_EXCL | O_ACCMODE)) == (O_EXCL | O_RDWR), "thread-open",
          "a pidfd of one thread, PIDFD_THREAD in its status flags");
    check(revents(fd, 0) == 0, "thread-poll-running", "not readable while the thread runs");
    check(fdinfo_pid(fd) == tid, "thread-fdinfo", "fdinfo's Pid: is the thread's id");
    check(lands_on(tid, fd, 0), "thread-signal", "a signal goes to the thread the pidfd names");
    int leader = pidfd_open(getpid(), PIDFD_THREAD);
    check(lands_on(getpid(), leader, 0), "thread-signal-leader", "the first thread's pidfd names that thread");
    int process = pidfd_open(getpid(), 0);
    check(lands_on(getpid(), process, PIDFD_SIGNAL_THREAD), "signal-flag-thread",
          "PIDFD_SIGNAL_THREAD sends a process pidfd's signal to its first thread");
    siginfo_t info;
    errno = 0;
    check(waitid(P_PIDFD, (id_t)fd, &info, WEXITED | WNOHANG) < 0 && errno == ECHILD, "thread-waitid",
          "ECHILD: a thread is nobody's child");
    struct pidfd_info_v0 details = {0};
    if (has_info)
        check(!ioctl(fd, PIDFD_GET_INFO, &details) && details.pid == (uint32_t)tid &&
                  details.tgid == (uint32_t)getpid(),
              "info-thread", "PIDFD_GET_INFO of a thread: its id and its process's");
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d", (int)tid);
    int directory = open(path, O_DIRECTORY | O_CLOEXEC);
    check(directory >= 0 && !pidfd_send_signal(directory, 0, NULL, 0), "send-proc-thread-dir",
          "/proc/TID names that thread's process");
    snprintf(path, sizeof(path), "/proc/%d/task/%d", (int)getpid(), (int)tid);
    int task_directory = open(path, O_DIRECTORY | O_CLOEXEC);
    errno = 0;
    check(task_directory >= 0 && pidfd_send_signal(task_directory, 0, NULL, 0) < 0 && errno == EBADF,
          "send-task-dir", "EBADF for /proc/PID/task/TID");
    close(task_directory);
    close(thread_gate[1]);
    pthread_join(thread, NULL);
    check(revents_thread_gone(fd) == (POLLIN | POLLHUP), "thread-poll-ended", "readable and hung up once the thread ended");
    errno = 0;
    check(pidfd_send_signal(fd, 0, NULL, 0) < 0 && errno == ESRCH, "thread-signal-gone", "ESRCH once it ended");
    errno = 0;
    check(directory >= 0 && pidfd_send_signal(directory, 0, NULL, 0) < 0 && errno == ESRCH, "send-proc-thread-gone",
          "ESRCH for the directory of a thread that ended");
    errno = 0;
    if (has_info)
        check(ioctl(fd, PIDFD_GET_INFO, &details) < 0 && errno == ESRCH, "info-thread-gone",
              "PIDFD_GET_INFO: ESRCH once it ended");
    close(directory);
    close(thread_gate[0]);
    close(process);
    close(leader);
    close(fd);
}

// A thread made by the clone system call itself (musl's clone() refuses CLONE_THREAD), on
// `stack_top`, that reads one byte from `gate` and exits: it touches no memory of the C library.
static pid_t gated_thread_clone(unsigned long flags, char *stack_top, int *pidfd, int gate) {
#if defined(__x86_64__)
    register long r10 __asm__("r10") = 0; // child_tid
    register long r8 __asm__("r8") = 0;   // tls
    register long r12 __asm__("r12") = gate;
    long result;
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov $0, %%eax\n\t" // read(gate, stack, 1)
                     "mov %%r12, %%rdi\n\t"
                     "mov %%rsp, %%rsi\n\t"
                     "mov $1, %%edx\n\t"
                     "syscall\n\t"
                     "mov $60, %%eax\n\t" // exit(0): this thread alone
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "1:"
                     : "=a"(result)
                     : "a"((long)SYS_clone), "D"(flags), "S"(stack_top), "d"(pidfd), "r"(r10), "r"(r8), "r"(r12)
                     : "rcx", "r11", "memory");
    if (result < 0) errno = (int)-result;
    return result < 0 ? -1 : (pid_t)result;
#elif defined(__aarch64__)
    register long x0 __asm__("x0") = (long)flags;
    register long x1 __asm__("x1") = (long)stack_top;
    register long x2 __asm__("x2") = (long)pidfd; // parent_tid
    register long x3 __asm__("x3") = 0;           // tls (aarch64's clone takes it before child_tid)
    register long x4 __asm__("x4") = 0;           // child_tid
    register long x8 __asm__("x8") = SYS_clone;
    register long x9 __asm__("x9") = gate;
    __asm__ volatile("svc #0\n\t"
                     "cbnz x0, 1f\n\t"
                     "mov x0, x9\n\t" // read(gate, stack, 1)
                     "sub x1, sp, #16\n\t"
                     "mov x2, #1\n\t"
                     "mov x8, #63\n\t"
                     "svc #0\n\t"
                     "mov x0, #0\n\t" // exit(0): this thread alone
                     "mov x8, #93\n\t"
                     "svc #0\n\t"
                     "1:"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8), "r"(x9)
                     : "memory");
    long result = x0;
    if (result < 0) errno = (int)-result;
    return result < 0 ? -1 : (pid_t)result;
#else
    (void)flags, (void)stack_top, (void)pidfd, (void)gate;
    errno = ENOSYS;
    return -1;
#endif
}

static void test_clone_thread(void) {
    static char stack[64 * 1024] __attribute__((aligned(16)));
    int gate[2];
    if (pipe(gate)) return;
    int pidfd = -1, expected = next_fd();
    unsigned long flags =
        CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_PIDFD;
    pid_t tid = gated_thread_clone(flags, stack + sizeof(stack), &pidfd, gate[0]);
    check(tid > 0 && pidfd == expected && (fcntl(pidfd, F_GETFL) & O_EXCL), "clone-thread-pidfd",
          "CLONE_PIDFD with CLONE_THREAD: a pidfd of the new thread");
    check(fdinfo_pid(pidfd) == tid, "clone-thread-fdinfo", "fdinfo's Pid: is the thread's id");
    check(revents(pidfd, 0) == 0, "clone-thread-running", "not readable while the thread runs");
    if (write(gate[1], "x", 1) != 1) return;
    check(revents_thread_gone(pidfd) == (POLLIN | POLLHUP), "clone-thread-ended", "readable and hung up once it ended");
    close(gate[0]);
    close(gate[1]);
    close(pidfd);
}

// ---- PIDFD_GET_INFO -----------------------------------------------------------------------------

static void test_info(void) {
    int gate[2];
    pid_t pid = gated_child(gate, 5);
    int fd = pidfd_open(pid, 0);
    struct pidfd_info_v0 info = {0};
    check(!ioctl(fd, PIDFD_GET_INFO, &info) && (info.mask & (PIDFD_INFO_PID | PIDFD_INFO_CREDS)) ==
                                                   (PIDFD_INFO_PID | PIDFD_INFO_CREDS) && !(info.mask & PIDFD_INFO_EXIT),
          "info", "PIDFD_GET_INFO: its ids and credentials, whatever the mask asks");
    check(info.pid == (uint32_t)pid && info.tgid == (uint32_t)pid && info.ppid == (uint32_t)getpid(), "info-ids",
          "the child's pid, its tgid, and its parent");
    check(info.ruid == getuid() && info.euid == geteuid() && info.rgid == getgid() && info.egid == getegid() &&
              info.suid == geteuid() && info.fsuid == geteuid() && info.sgid == getegid() && info.fsgid == getegid(),
          "info-creds", "its credentials, the caller's here");
    // The same request in a larger struct: the mask asks nothing beyond what every kernel gives,
    // so whatever its version none of the fields past the first is filled. Not 0xaa in the mask
    // too: 6.19 and 7.0 read bit 5 there as PIDFD_INFO_SUPPORTED_MASK and write supported_mask at
    // offset 72 of an 80-byte struct (7.1 moved it to 80).
    unsigned char larger[80];
    memset(larger, 0xaa, sizeof(larger));
    memset(larger, 0, sizeof(uint64_t));
    int tail_zero = 1;
    errno = 0;
    int done = ioctl(fd, PIDFD_GET_INFO_SIZED(sizeof(larger)), larger);
    for (size_t i = sizeof(struct pidfd_info_v0); i < sizeof(larger); ++i) tail_zero &= larger[i] == 0;
    check(!done && tail_zero && ((struct pidfd_info_v0 *)larger)->pid == (uint32_t)pid, "info-larger",
          "a larger struct asks the same, zeros past what the kernel knows");
    errno = 0;
    check(ioctl(fd, PIDFD_GET_INFO_SIZED(32), larger) < 0 && errno == ENOTTY, "info-smaller",
          "ENOTTY for a size below the first version's");
    errno = 0;
    check(ioctl(fd, PIDFD_GET_INFO, NULL) < 0 && errno == EINVAL, "info-null", "EINVAL without a struct");
    int count;
    errno = 0;
    check(ioctl(fd, FIONREAD, &count) < 0 && errno == ENOTTY, "ioctl-other", "ENOTTY for any other request");
    int other = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    errno = 0;
    check(ioctl(other, PIDFD_GET_INFO, &info) < 0 && errno == ENOTTY, "info-not-pidfd", "ENOTTY for another file");
    close(other);
    close(gate[1]);
    revents(fd, 5000);
    info = (struct pidfd_info_v0){.mask = PIDFD_INFO_EXIT};
    check(!ioctl(fd, PIDFD_GET_INFO, &info) && (info.mask & PIDFD_INFO_PID) && !(info.mask & PIDFD_INFO_EXIT),
          "info-zombie", "a zombie: its ids, and no exit status before it is reaped");
    waitpid(pid, NULL, 0);
    info = (struct pidfd_info_v0){0};
    errno = 0;
    check(ioctl(fd, PIDFD_GET_INFO, &info) < 0 && errno == ESRCH, "info-reaped", "ESRCH once reaped");
    info = (struct pidfd_info_v0){.mask = PIDFD_INFO_EXIT};
    check(!ioctl(fd, PIDFD_GET_INFO, &info) && (info.mask & PIDFD_INFO_EXIT) && !(info.mask & PIDFD_INFO_PID) &&
              info.exit_code == 5 << 8 && info.pid == 0,
          "info-exit", "PIDFD_INFO_EXIT once reaped: its wait status");
    close(fd);

    pid = fork();
    if (!pid) {
        pause();
        _exit(0);
    }
    fd = pidfd_open(pid, 0);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    info = (struct pidfd_info_v0){.mask = PIDFD_INFO_EXIT};
    check(!ioctl(fd, PIDFD_GET_INFO, &info) && (info.mask & PIDFD_INFO_EXIT) && info.exit_code == SIGKILL,
          "info-exit-signal", "the wait status of a process a signal killed");
    close(fd);

    fd = pidfd_open(getpid(), 0);
    info = (struct pidfd_info_v0){0};
    check(!ioctl(fd, PIDFD_GET_INFO, &info) && info.pid == (uint32_t)getpid() && info.ppid == (uint32_t)getppid(),
          "info-self", "the caller's own pid and parent");
    close(fd);
}

// An open /proc/PID directory names the process it was opened on, not a later one with its pid.
static void test_proc_identity(void) {
    int gate[2];
    pid_t pid = gated_child(gate, 0);
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d", (int)pid);
    int directory = open(path, O_DIRECTORY | O_CLOEXEC);
    close(gate[1]);
    waitpid(pid, NULL, 0);
    errno = 0;
    check(directory >= 0 && pidfd_send_signal(directory, 0, NULL, 0) < 0 && errno == ESRCH, "send-proc-dir-reaped",
          "ESRCH once its process is reaped");
    // The same pid again, where the kernel lets the next one be chosen (ns_last_pid, root only).
    int last = open("/proc/sys/kernel/ns_last_pid", O_WRONLY | O_CLOEXEC);
    char text[16];
    int length = snprintf(text, sizeof(text), "%d", (int)pid - 1);
    pid_t again = last >= 0 && write(last, text, (size_t)length) == length ? fork() : -1;
    if (!again) {
        pause();
        _exit(0);
    }
    if (again == pid) {
        errno = 0;
        check(pidfd_send_signal(directory, 0, NULL, 0) < 0 && errno == ESRCH, "send-proc-dir-reused",
              "ESRCH for a process that has the pid again");
    } else {
        printf("skip send-proc-dir-reused: the pid could not be had again\n");
    }
    if (again > 0) {
        kill(again, SIGKILL);
        waitpid(again, NULL, 0);
    }
    if (last >= 0) close(last);
    close(directory);
}

// Whether the kernel has PIDFD_THREAD (EINVAL for an unknown flag otherwise) and PIDFD_GET_INFO
// (ENOTTY otherwise).
static void probe_kernel(void) {
    int fd = pidfd_open(getpid(), PIDFD_THREAD);
    has_thread_pidfds = fd >= 0 || errno != EINVAL;
    if (fd >= 0) close(fd);
    fd = pidfd_open(getpid(), 0);
    struct pidfd_info_v0 info = {0};
    has_info = fd >= 0 && (!ioctl(fd, PIDFD_GET_INFO, &info) || errno != ENOTTY);
    if (fd >= 0) close(fd);
    if (!has_thread_pidfds)
        printf("skip PIDFD_THREAD, CLONE_PIDFD with CLONE_THREAD and poll-reaped: this kernel has no PIDFD_THREAD\n");
    if (!has_info) printf("skip PIDFD_GET_INFO: this kernel has none\n");
}

static int run_all(void) {
    probe_kernel();
    test_open_poll_wait();
    test_nonblock();
    test_open_errors();
    test_send_signal();
    test_send_ordered();
    test_clone3();
    test_clone();
    test_vfork();
    test_epoll_and_fork();
    if (has_thread_pidfds) {
        test_thread();
        test_clone_thread();
    }
    if (has_info) test_info();
    test_proc_identity();
    return failures ? 1 : 0;
}

// The tests run in a child, whose parent is a process: the first process of an instance (pid 1
// under the worker) has none, and PIDFD_GET_INFO answers ESRCH for its other threads, as Linux's
// pidfd_info for a thread whose ppid is 0 and whose id is not 1.
int main(void) {
    fflush(stdout);
    pid_t runner = fork();
    if (!runner) {
        int failed = run_all();
        fflush(stdout);
        _exit(failed);
    }
    int status = -1;
    waitpid(runner, &status, 0);
    printf("DONE\n");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

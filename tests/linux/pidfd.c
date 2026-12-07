// pidfds (runtime/core/task/pidfd.h): pidfd_open, clone's and clone3's CLONE_PIDFD, poll and epoll
// on a pidfd, waitid(P_PIDFD), pidfd_send_signal with a pidfd and with a /proc/PID directory, and
// what a child of the clone that made one has of it. The expectations are Linux's (5.10 and
// later): run it on the host kernel first. Prints "ok NAME" or "FAIL NAME: DETAIL", then "DONE";
// exit 0 when all passed.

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
#include <sys/epoll.h>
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

struct clone_args_v0 {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
};

static int failures;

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

int main(void) {
    test_open_poll_wait();
    test_nonblock();
    test_open_errors();
    test_send_signal();
    test_clone3();
    test_clone();
    test_vfork();
    test_epoll_and_fork();
    printf("DONE\n");
    return failures ? 1 : 0;
}

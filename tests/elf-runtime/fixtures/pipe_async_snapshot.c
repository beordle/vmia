// An async subscription belongs to its open description and names guest ids in a snapshot.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int set_async(int fd, struct f_owner_ex owner, int signal, int flags) {
    return fcntl(fd, F_SETOWN_EX, &owner) || fcntl(fd, F_SETSIG, signal) || fcntl(fd, F_SETFL, flags);
}

static int check_async(int fd, struct f_owner_ex owner, int signal, int flags) {
    struct f_owner_ex actual;
    if (fcntl(fd, F_GETOWN_EX, &actual) < 0) return fail("F_GETOWN_EX");
    int got_signal = fcntl(fd, F_GETSIG), got_flags = fcntl(fd, F_GETFL);
    if (actual.type != owner.type || actual.pid != owner.pid || got_signal != signal || got_flags < 0 ||
        (got_flags & (O_NONBLOCK | O_ASYNC)) != flags) {
        fprintf(stderr, "fd %d has owner %d:%d, signal %d, flags %#o\n",
                fd, actual.type, actual.pid, got_signal, got_flags);
        return 1;
    }
    return 0;
}

static int expect_signal(int signal, int fd) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    const struct timespec timeout = {.tv_sec = 4};
    siginfo_t info;
    if (sigtimedwait(&set, &info, &timeout) < 0) return fail("wait for restored SIGIO subscription");
    if (info.si_fd != fd || info.si_code != POLL_IN || info.si_band != (POLLIN | POLLRDNORM)) {
        fprintf(stderr, "signal %d has fd %d, code %d, band %#lx\n", signal, info.si_fd, info.si_code,
                (long)info.si_band);
        return 1;
    }
    return 0;
}

static int quiet(const sigset_t *signals) {
    const struct timespec timeout = {.tv_nsec = 100000000};
    if (sigtimedwait(signals, NULL, &timeout) == -1 && errno == EAGAIN) return 0;
    fputs("unexpected async pipe signal\n", stderr);
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 2) return 2;
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGIO);
    sigaddset(&signals, SIGUSR1);
    sigaddset(&signals, SIGUSR2);
    int pipefd[2], alone[2];
    if (sigprocmask(SIG_BLOCK, &signals, NULL) || pipe(pipefd) || pipe(alone)) return fail("set up pipes");
    int original = pipefd[0];
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", original);
    int first = dup(original), second = dup(original), reopened = open(path, O_RDONLY | O_NONBLOCK);
    if (first < 0 || second < 0 || reopened < 0) return fail("duplicate and reopen pipe");

    struct f_owner_ex thread = {.type = F_OWNER_TID, .pid = (pid_t)syscall(SYS_gettid)};
    struct f_owner_ex process = {.type = F_OWNER_PID, .pid = getpid()};
    if (set_async(original, thread, SIGUSR1, O_ASYNC) || set_async(reopened, process, SIGUSR2, O_NONBLOCK | O_ASYNC) ||
        set_async(pipefd[1], process, SIGUSR2, 0) || close(original) || close(alone[1]) ||
        set_async(alone[0], process, SIGIO, O_ASYNC)) return fail("configure subscriptions");

    if (argc == 2) {
        puts("ready: pipe async subscriptions");
        fflush(stdout);
        while (access(argv[1], F_OK)) {
            if (errno != ENOENT) return fail("wait for migration gate");
            usleep(10000);
        }
    }

    if (fcntl(original, F_GETFD) != -1 || errno != EBADF) return fail("the registration fd should remain closed");
    if (check_async(first, thread, SIGUSR1, O_ASYNC) || check_async(second, thread, SIGUSR1, O_ASYNC) ||
        check_async(reopened, process, SIGUSR2, O_NONBLOCK | O_ASYNC) || check_async(pipefd[1], process, SIGUSR2, 0) ||
        check_async(alone[0], process, SIGIO, O_ASYNC) || quiet(&signals)) return 1;
    char byte;
    if (read(alone[0], &byte, 1) != 0) return fail("lone reader should still see EOF");
    if (write(pipefd[1], "x", 1) != 1) return fail("write to restored pipe");
    if (expect_signal(SIGUSR1, original) || expect_signal(SIGUSR2, reopened)) return 1;
    if (read(reopened, &byte, 1) != 1 || byte != 'x' || quiet(&signals)) return 1;

    if (fcntl(second, F_SETFL, 0) || check_async(first, thread, SIGUSR1, 0) ||
        check_async(reopened, process, SIGUSR2, O_NONBLOCK | O_ASYNC)) return 1;
    if (close(pipefd[1])) return fail("close last writer after restoring subscriptions");
    if (expect_signal(SIGUSR2, reopened) || quiet(&signals)) return 1;
    puts("pipe async subscriptions survived with independent reopens and no synthetic signal");
    return 0;
}

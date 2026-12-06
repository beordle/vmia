#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
} Clone3Args;

static sigset_t child_mask;

static void expect_signal(pid_t child, int code, int value) {
    siginfo_t info;
    const struct timespec limit = {.tv_sec = 4};
    assert(sigtimedwait(&child_mask, &info, &limit) == SIGCHLD);
    assert(info.si_pid == child && info.si_code == code && info.si_status == value);
}

static void expect_no_event(pid_t child, int options) {
    siginfo_t info = {.si_pid = -1};
    assert(waitid(P_PID, (id_t)child, &info, options | WNOHANG) == 0);
    assert(info.si_pid == 0);
}

static void expect_event(pid_t child, int options, int code, int value) {
    siginfo_t info;
    for (int attempt = 0;; ++attempt) {
        assert(waitid(P_PID, (id_t)child, &info, options | WNOWAIT | WNOHANG) == 0);
        if (info.si_pid) break;
        if (attempt == 3000) {
            fprintf(stderr, "waitid never observed child %d with code %d\n", child, code);
            kill(child, SIGKILL);
            assert(info.si_pid != 0);
        }
        const struct timespec delay = {.tv_nsec = 1000000};
        nanosleep(&delay, NULL);
    }
    assert(info.si_pid == child && info.si_code == code && info.si_status == value);
    expect_signal(child, code, value);
    assert(waitid(P_PID, (id_t)child, &info, options | WNOWAIT | WNOHANG) == 0);
    assert(info.si_pid == child && info.si_code == code && info.si_status == value);
}

int main(int argc, char **argv) {
    int orphan = argc == 2 && !strcmp(argv[1], "orphan");
    assert(argc == 1 || orphan);
    assert(sigemptyset(&child_mask) == 0 && sigaddset(&child_mask, SIGCHLD) == 0);
    assert(sigprocmask(SIG_BLOCK, &child_mask, NULL) == 0);
    int ready[2], checked[2];
    assert(pipe(ready) == 0 && pipe(checked) == 0);
    pid_t creator = fork();
    assert(creator >= 0);
    if (!creator) {
        assert(close(ready[0]) == 0 && close(checked[1]) == 0);
        Clone3Args args = {.flags = CLONE_PARENT};
        pid_t child = (pid_t)syscall(SYS_clone3, &args, sizeof(args));
        assert(child >= 0);
        if (!child) {
            assert(close(ready[1]) == 0 && close(checked[0]) == 0);
            pause();
            _exit(1);
        }
        assert(write(ready[1], &child, sizeof(child)) == sizeof(child));
        if (orphan) _exit(33);
        char byte;
        assert(read(checked[0], &byte, 1) == 1);
        assert(waitpid(child, NULL, __WALL | WNOHANG) == -1 && errno == ECHILD);
        const struct timespec now = {0};
        assert(sigtimedwait(&child_mask, NULL, &now) == -1 && errno == EAGAIN);
        _exit(33);
    }
    assert(close(ready[1]) == 0 && close(checked[0]) == 0);
    pid_t child;
    assert(read(ready[0], &child, sizeof(child)) == sizeof(child));
    int status;
    if (orphan) {
        assert(waitpid(creator, &status, 0) == creator && WIFEXITED(status) && WEXITSTATUS(status) == 33);
        expect_signal(creator, CLD_EXITED, 33);
    }

    assert(kill(child, SIGSTOP) == 0);
    expect_event(child, WSTOPPED, CLD_STOPPED, SIGSTOP);
    assert(waitpid(child, &status, WUNTRACED | WNOHANG) == child);
    assert(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    expect_no_event(child, WSTOPPED);

    assert(kill(child, SIGCONT) == 0);
    expect_event(child, WCONTINUED, CLD_CONTINUED, SIGCONT);
    assert(waitpid(child, &status, WCONTINUED | WNOHANG) == child && WIFCONTINUED(status));
    expect_no_event(child, WCONTINUED);

    assert(kill(child, SIGKILL) == 0);
    expect_event(child, WEXITED, CLD_KILLED, SIGKILL);
    assert(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    if (!orphan) {
        assert(write(checked[1], "x", 1) == 1);
        assert(waitpid(creator, &status, 0) == creator && WIFEXITED(status) && WEXITSTATUS(status) == 33);
    }
    puts("CLONE_PARENT reports stop, continue, and exit to the guest parent");
    return 0;
}

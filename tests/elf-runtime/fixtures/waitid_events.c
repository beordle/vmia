#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t blocked_child(int code, int *release) {
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(gate[1]) == 0);
        char byte;
        ssize_t count;
        do { count = read(gate[0], &byte, 1); } while (count < 0 && errno == EINTR);
        _exit(count == 0 ? code : 99);
    }
    assert(close(gate[0]) == 0);
    *release = gate[1];
    return child;
}

static void expect_pending(idtype_t type, id_t id, int events) {
    siginfo_t info;
    memset(&info, 0x7b, sizeof(info));
    assert(waitid(type, id, &info, events | WNOHANG) == 0);
    assert(info.si_signo == 0 && info.si_pid == 0);
}

static void expect_event(idtype_t type, id_t id, int options, pid_t child, int code, int status) {
    siginfo_t info = {0};
    assert(waitid(type, id, &info, options) == 0);
    assert(info.si_pid == child && info.si_signo == SIGCHLD && info.si_code == code && info.si_status == status);
}

int main(void) {
    int release;
    pid_t zombie = blocked_child(42, &release);
    expect_pending(P_PID, (id_t)zombie, WSTOPPED);
    assert(close(release) == 0);
    siginfo_t info;
    assert(waitid(P_ALL, 0, &info, WSTOPPED) == -1 && errno == ECHILD);
    assert(waitid(P_PID, (id_t)zombie, &info, WCONTINUED | WNOHANG) == -1 && errno == ECHILD);
    assert(waitid(P_PGID, 0, &info, WSTOPPED | WNOHANG) == -1 && errno == ECHILD);
    expect_event(P_PID, (id_t)zombie, WEXITED | WNOWAIT, zombie, CLD_EXITED, 42);

    pid_t live = blocked_child(7, &release);
    expect_pending(P_ALL, 0, WSTOPPED);
    expect_pending(P_PGID, 0, WCONTINUED);
    assert(kill(live, SIGSTOP) == 0);
    expect_event(P_ALL, 0, WSTOPPED | WNOWAIT, live, CLD_STOPPED, SIGSTOP);
    expect_event(P_PID, (id_t)live, WSTOPPED, live, CLD_STOPPED, SIGSTOP);
    expect_pending(P_ALL, 0, WSTOPPED);
    assert(kill(live, SIGCONT) == 0);
    expect_event(P_ALL, 0, WCONTINUED | WNOWAIT, live, CLD_CONTINUED, SIGCONT);
    expect_event(P_PID, (id_t)live, WCONTINUED, live, CLD_CONTINUED, SIGCONT);
    expect_pending(P_ALL, 0, WCONTINUED);
    assert(close(release) == 0);
    expect_event(P_PID, (id_t)zombie, WEXITED, zombie, CLD_EXITED, 42);
    expect_event(P_PID, (id_t)live, WEXITED, live, CLD_EXITED, 7);
    assert(waitid(P_ALL, 0, &info, WEXITED | WNOHANG) == -1 && errno == ECHILD);
    puts("waitid distinguishes live children, stop and continue events, and preserved exit status");
    return 0;
}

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
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
} Clone3Args;

static void wait_exit(pid_t child, int expected) {
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

static void check_namespace_init(void) {
    assert(getpid() == 1 && getppid() == 0);

    Clone3Args sibling = {.flags = CLONE_PARENT};
    assert(syscall(SYS_clone3, &sibling, sizeof(sibling)) == -1 && errno == EINVAL);

    int fds[2];
    assert(pipe(fds) == 0);
    pid_t creator = fork();
    assert(creator >= 0);
    if (!creator) {
        assert(close(fds[0]) == 0);
        pid_t child = (pid_t)syscall(SYS_clone3, &sibling, sizeof(sibling));
        assert(child >= 0);
        if (!child) {
            assert(getppid() == 1 && getpid() > 1);
            _exit(42);
        }
        assert(child > 1 && child != getpid());
        assert(write(fds[1], &child, sizeof(child)) == sizeof(child));
        assert(waitpid(child, NULL, __WALL | WNOHANG) == -1 && errno == ECHILD);
        _exit(0);
    }
    assert(creator > 1 && close(fds[1]) == 0);
    pid_t child;
    assert(read(fds[0], &child, sizeof(child)) == sizeof(child));
    assert(close(fds[0]) == 0);
    assert(child > 1 && child != creator);
    wait_exit(creator, 0);
    wait_exit(child, 42);
}

int main(void) {
    Clone3Args request = {.flags = CLONE_NEWUSER | CLONE_NEWPID, .exit_signal = SIGCHLD};
    pid_t init = (pid_t)syscall(SYS_clone3, &request, sizeof(request));
    assert(init >= 0);
    if (!init) {
        check_namespace_init();
        _exit(0);
    }
    wait_exit(init, 0);
    puts("PID namespace init rejects CLONE_PARENT and waits for siblings created by its children");
    return 0;
}

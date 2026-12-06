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
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024 };

static long wait_event(pid_t child, int flags, siginfo_t *info) {
    return syscall(SYS_waitid, P_PID, child, info, WEXITED | flags, NULL);
}

static void expect_wait4(pid_t child, int flags, int code) {
    int status;
    assert(waitpid(child, &status, flags) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == code);
}

static void expect_waitid(pid_t child, int flags, int code) {
    siginfo_t info = {0};
    assert(wait_event(child, flags, &info) == 0);
    assert(info.si_pid == child && info.si_signo == SIGCHLD && info.si_code == CLD_EXITED && info.si_status == code);
}

static pid_t ordinary_child(int code) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(code);
    return child;
}

static void check_fork_filters(void) {
    pid_t child = ordinary_child(13);
    assert(waitpid(child, NULL, WNOHANG | __WCLONE) == -1 && errno == ECHILD);
    expect_wait4(child, __WCLONE | __WALL, 13);
    child = ordinary_child(17);
    siginfo_t info;
    assert(wait_event(child, WNOHANG | __WCLONE, &info) == -1 && errno == ECHILD);
    expect_waitid(child, __WCLONE | __WALL, 17);
    puts("wait4 and waitid filter fork children by exit signal and honor __WALL");
}

static int child_status(void *value) { return (int)(intptr_t)value; }

static int child_gate(void *value) {
    int *gate = value;
    assert(close(gate[1]) == 0);
    char byte;
    ssize_t size;
    do { size = read(gate[0], &byte, 1); } while (size < 0 && errno == EINTR);
    return size == 0 ? 23 : 99;
}

static pid_t silent_child(void *stack, int (*entry)(void *), void *argument) {
    pid_t child = clone(entry, (char *)stack + STACK_SIZE, 0, argument);
    assert(child > 0);
    return child;
}

static void check_silent_child(void *stack, int flags) {
    struct sigaction action = {.sa_handler = flags ? SIG_DFL : SIG_IGN, .sa_flags = flags}, previous;
    assert(sigaction(SIGCHLD, &action, &previous) == 0);
    pid_t child = silent_child(stack, child_status, (void *)(intptr_t)19);
    assert(waitpid(child, NULL, WNOHANG) == -1 && errno == ECHILD);
    expect_waitid(child, __WCLONE | WNOWAIT, 19);
    expect_wait4(child, __WCLONE, 19);
    assert(waitpid(child, NULL, WNOHANG | __WALL) == -1 && errno == ECHILD);
    assert(sigaction(SIGCHLD, &previous, NULL) == 0);
}

static void check_orphan_exit_signal(void *stack) {
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0);
    int gate[2], identities[2];
    assert(pipe(gate) == 0 && pipe(identities) == 0);
    pid_t parent = fork();
    assert(parent >= 0);
    if (!parent) {
        assert(close(identities[0]) == 0);
        pid_t child = silent_child(stack, child_gate, gate);
        assert(write(identities[1], &child, sizeof(child)) == sizeof(child));
        _exit(0);
    }
    assert(close(gate[0]) == 0 && close(identities[1]) == 0);
    pid_t child;
    assert(read(identities[0], &child, sizeof(child)) == sizeof(child));
    expect_wait4(parent, 0, 0);
    assert(waitpid(child, NULL, WNOHANG | __WCLONE) == -1 && errno == ECHILD);
    assert(close(gate[1]) == 0 && close(identities[0]) == 0);
    expect_wait4(child, 0, 23);
}

static void check_clone_exit_signal(void) {
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    check_silent_child(stack, 0);
    check_silent_child(stack, SA_NOCLDWAIT);
    check_orphan_exit_signal(stack);
    assert(munmap(stack, STACK_SIZE) == 0);
    puts("non-SIGCHLD clone children remain waitable and adoption switches them to SIGCHLD");
}

int main(int argc, char **argv) {
    if (argc == 1) check_fork_filters();
    else {
        assert(argc == 2 && strcmp(argv[1], "clone") == 0);
        check_clone_exit_signal();
    }
    return 0;
}

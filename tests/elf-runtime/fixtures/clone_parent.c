#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;
} Clone3Args;

typedef struct {
    pid_t parent, child;
    int report[2], release[2], legacy;
    pthread_barrier_t ready;
    sigset_t exit_mask;
} Sibling;

static void rendezvous(pthread_barrier_t *barrier) {
    int result = pthread_barrier_wait(barrier);
    assert(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void expect_exit(pid_t child, int options, int code) {
    int status;
    assert(waitpid(child, &status, options) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == code);
}

static void expect_no_child(pid_t pid, int options) {
    assert(waitpid(pid, NULL, options | WNOHANG) == -1 && errno == ECHILD);
}

static void expect_notification(const Sibling *test, pid_t child, int status) {
    siginfo_t info;
    const struct timespec timeout = {.tv_sec = 4};
    assert(sigtimedwait(&test->exit_mask, &info, &timeout) == SIGUSR1);
    assert(info.si_code == CLD_EXITED && info.si_pid == child && info.si_status == status);
}

static void expect_signalfd(const Sibling *test, pid_t child, int status) {
    int fd = signalfd(-1, &test->exit_mask, SFD_CLOEXEC);
    assert(fd >= 0);
    struct signalfd_siginfo info;
    assert(read(fd, &info, sizeof(info)) == sizeof(info));
    assert(info.ssi_signo == SIGUSR1 && info.ssi_code == CLD_EXITED);
    assert(info.ssi_band == (uint32_t)child && info.ssi_fd == status);
    assert(close(fd) == 0);
}

static void create_sibling(const Sibling *test) {
    assert(close(test->report[0]) == 0);
    pid_t creator = getpid();
    assert(setsid() == creator);
    Clone3Args args = {.flags = CLONE_PARENT};
    long child = test->legacy ? syscall(SYS_clone, CLONE_PARENT | SIGCHLD, 0, 0, 0, 0)
                              : syscall(SYS_clone3, &args, sizeof(args));
    if (child < 0) perror("CLONE_PARENT");
    assert(child >= 0);
    if (!child) {
        assert(close(test->report[1]) == 0 && close(test->release[1]) == 0);
        assert(getppid() == test->parent && getpgrp() == creator && getsid(0) == creator);
        char byte;
        assert(read(test->release[0], &byte, 1) == 1);
        assert(getppid() == test->parent);
        _exit(29);
    }
    expect_no_child((pid_t)child, __WALL);
    pid_t pid = (pid_t)child;
    assert(write(test->report[1], &pid, sizeof(pid)) == sizeof(pid));
    _exit(23);
}

static void *owner(void *argument) {
    Sibling *test = argument;
    Clone3Args args = {.exit_signal = SIGUSR1};
    long creator = syscall(SYS_clone3, &args, sizeof(args));
    if (creator < 0) perror("clone3 creator");
    assert(creator >= 0);
    if (!creator) create_sibling(test);
    expect_exit((pid_t)creator, __WCLONE | __WNOTHREAD, 23);
    expect_notification(test, (pid_t)creator, 23);
    assert(read(test->report[0], &test->child, sizeof(test->child)) == sizeof(test->child));
    assert(waitpid(test->child, NULL, __WCLONE | __WNOTHREAD | WNOHANG) == 0);
    rendezvous(&test->ready);
    rendezvous(&test->ready);
    return NULL;
}

static void check_sibling(int legacy) {
    Sibling test = {.parent = getpid(), .legacy = legacy};
    assert(sigemptyset(&test.exit_mask) == 0 && sigaddset(&test.exit_mask, SIGUSR1) == 0);
    assert(pthread_sigmask(SIG_BLOCK, &test.exit_mask, NULL) == 0);
    assert(pipe(test.report) == 0 && pipe(test.release) == 0);
    assert(pthread_barrier_init(&test.ready, NULL, 2) == 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, owner, &test) == 0);
    rendezvous(&test.ready);
    expect_no_child(test.child, __WCLONE | __WNOTHREAD);
    expect_no_child(test.child, 0);
    rendezvous(&test.ready);
    assert(pthread_join(thread, NULL) == 0);
    // Linux clears the exiting thread's TID before transferring its children.
    // Wait for the transfer while the child is still parked behind the pipe.
    for (unsigned i = 0;; ++i) {
        pid_t result = waitpid(test.child, NULL, __WCLONE | __WNOTHREAD | WNOHANG);
        if (!result) break;
        assert(result == -1 && errno == ECHILD && i < 2000);
        const struct timespec interval = {.tv_nsec = 1000000};
        nanosleep(&interval, NULL);
    }
    assert(write(test.release[1], "x", 1) == 1);

    siginfo_t peek;
    assert(waitid(P_PID, (id_t)test.child, &peek, WEXITED | WNOWAIT | __WCLONE | __WNOTHREAD) == 0);
    assert(peek.si_pid == test.child && peek.si_code == CLD_EXITED && peek.si_status == 29);
    if (legacy) expect_signalfd(&test, test.child, 29);
    else expect_notification(&test, test.child, 29);
    expect_exit(test.child, __WCLONE | __WNOTHREAD, 29);
    assert(pthread_barrier_destroy(&test.ready) == 0);
    assert(close(test.report[0]) == 0 && close(test.report[1]) == 0);
    assert(close(test.release[0]) == 0 && close(test.release[1]) == 0);
}

static void check_killed_sibling(void) {
    int ready[2], checked[2];
    assert(pipe(ready) == 0 && pipe(checked) == 0);
    sigset_t chld;
    assert(sigemptyset(&chld) == 0 && sigaddset(&chld, SIGCHLD) == 0);
    assert(sigprocmask(SIG_BLOCK, &chld, NULL) == 0);
    pid_t creator = fork();
    assert(creator >= 0);
    if (!creator) {
        Clone3Args args = {.flags = CLONE_PARENT};
        pid_t child = (pid_t)syscall(SYS_clone3, &args, sizeof(args));
        assert(child >= 0);
        if (!child) {
            pause();
            _exit(1);
        }
        assert(write(ready[1], &child, sizeof(child)) == sizeof(child));
        char byte;
        assert(read(checked[0], &byte, 1) == 1);
        expect_no_child(child, __WALL);
        const struct timespec now = {0};
        assert(sigtimedwait(&chld, NULL, &now) == -1 && errno == EAGAIN);
        _exit(31);
    }
    pid_t child;
    assert(read(ready[0], &child, sizeof(child)) == sizeof(child));
    assert(kill(child, SIGKILL) == 0);
    int status;
    assert(waitpid(-1, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    siginfo_t info;
    const struct timespec timeout = {.tv_sec = 4};
    assert(sigtimedwait(&chld, &info, &timeout) == SIGCHLD);
    assert(info.si_code == CLD_KILLED && info.si_pid == child && info.si_status == SIGKILL);
    assert(write(checked[1], "x", 1) == 1);
    expect_exit(creator, 0, 31);
    assert(close(ready[0]) == 0 && close(ready[1]) == 0);
    assert(close(checked[0]) == 0 && close(checked[1]) == 0);
}

int main(void) {
    check_sibling(0);
    check_sibling(1);
    check_killed_sibling();
    puts("CLONE_PARENT separates the creator from the parent, wait owner, and exit signal");
    return 0;
}

#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

enum { CHILD_STATUS = 29 };

static void set_disposition(void (*handler)(int), int flags) {
    struct sigaction action = {.sa_handler = handler, .sa_flags = flags};
    assert(sigemptyset(&action.sa_mask) == 0);
    assert(sigaction(SIGCHLD, &action, NULL) == 0);
}

static pid_t fork_and_wait(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) _exit(CHILD_STATUS);
    assert(waitpid(pid, NULL, 0) == -1 && errno == ECHILD);
    return pid;
}

int main(void) {
    sigset_t mask;
    assert(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGCHLD) == 0);
    assert(sigprocmask(SIG_BLOCK, &mask, NULL) == 0);
    siginfo_t info;
    const struct timespec now = {0, 0};
    const struct timespec quiet = {.tv_nsec = 20000000};

    set_disposition(SIG_DFL, SA_NOCLDWAIT);
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        pid_t pid = fork_and_wait();
        assert(sigtimedwait(&mask, &info, &now) == SIGCHLD);
        assert(info.si_pid == pid && info.si_uid == getuid());
        assert(info.si_code == CLD_EXITED && info.si_status == CHILD_STATUS);
    }

    set_disposition(SIG_IGN, 0);
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        fork_and_wait();
        assert(sigtimedwait(&mask, &info, &quiet) == -1 && errno == EAGAIN);
    }

    set_disposition(SIG_DFL, 0);
    assert(kill(getpid(), SIGCHLD) == 0);
    const struct timespec limit = {2, 0};
    assert(sigtimedwait(&mask, &info, &limit) == SIGCHLD);
    assert(info.si_code == SI_USER && info.si_pid == getpid());

    puts("child SIGCHLD preserves fork identities and follows the parent's disposition");
    return 0;
}

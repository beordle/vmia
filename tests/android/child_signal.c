// A Linux parent blocked on signalfd must see the death of an in-process child.
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)

int main(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    CHECK(sigprocmask(SIG_BLOCK, &mask, NULL) == 0);
    int fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    CHECK(fd >= 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) _exit(37);
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    CHECK(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN));
    struct signalfd_siginfo event;
    CHECK(read(fd, &event, sizeof(event)) == sizeof(event));
    CHECK(event.ssi_signo == SIGCHLD && event.ssi_pid == (uint32_t)child && event.ssi_status == 37);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 37);
    enum { CHILDREN = 12 };
    for (int i = 0; i < CHILDREN; ++i) {
        child = fork();
        CHECK(child >= 0);
        if (child == 0) _exit(i);
    }
    int reaped = 0;
    for (int attempts = 0; attempts < 30 && reaped < CHILDREN; ++attempts) {
        ready.revents = 0;
        CHECK(poll(&ready, 1, 100) >= 0);
        while (read(fd, &event, sizeof(event)) == sizeof(event)) {}
        for (;;) {
            child = waitpid(-1, &status, WNOHANG);
            if (child <= 0) break;
            CHECK(WIFEXITED(status));
            ++reaped;
        }
    }
    CHECK(reaped == CHILDREN);
    CHECK(close(fd) == 0);
    puts("child SIGCHLD signalfd passed");
    return 0;
}

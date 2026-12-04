// A jobserver loop as GNU make's (posixos.c, jobserver_acquire): SIGCHLD blocked except while the
// process waits for a token on a pipe, with pselect6's atomic mask (or ppoll's, or epoll_pwait's).
// A child that ends while the process is not waiting leaves SIGCHLD pending; the next wait ends with
// EINTR at once, and the handler must have run by then, as Linux runs it before the call returns,
// with the wait's mask still in force. A kernel that gave the thread's own mask back first left
// SIGCHLD pending and blocked, so every later wait ended with EINTR at once: make -j spun.
//
//   jobserver     runs every check and prints PASSED or FAILED
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t handled;
static int failures;

static void on_child(int signal) {
    (void)signal;
    ++handled;
}

static void report(const char *name, int ok, const char *detail) {
    printf("%s %s%s%s\n", ok ? "ok" : "FAIL", name, ok ? "" : ": ", ok ? "" : detail);
    if (!ok) ++failures;
}

enum { PSELECT, PPOLL, EPOLL_PWAIT };

// Waits up to five seconds for `fd` to be readable with `open` as the mask: 1, 0 on timeout, or -1
// with errno.
static int wait_readable(int how, int fd, int epfd, const sigset_t *open) {
    switch (how) {
    case PSELECT: {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        struct timespec limit = {5, 0};
        int ready = pselect(fd + 1, &readable, NULL, NULL, &limit, open);
        return ready > 0 && !FD_ISSET(fd, &readable) ? -2 : ready;
    }
    case PPOLL: {
        struct pollfd entry = {.fd = fd, .events = POLLIN};
        struct timespec limit = {5, 0};
        int ready = ppoll(&entry, 1, &limit, open);
        return ready > 0 && !(entry.revents & POLLIN) ? -2 : ready;
    }
    default: {
        struct epoll_event event;
        return epoll_pwait(epfd, &event, 1, 5000, open);
    }
    }
}

// One round: a child that ends at once, which leaves SIGCHLD pending while it is blocked, then
// `writers` children that each put a token in the pipe after a while and end. The loop takes every
// token; each EINTR must have run the handler, and the waits must not spin.
static void round_of(int how, const char *name, int writers) {
    int ends[2];
    if (pipe(ends)) {
        report(name, 0, "pipe");
        return;
    }
    int epfd = -1;
    if (how == EPOLL_PWAIT) {
        epfd = epoll_create1(0);
        struct epoll_event event = {.events = EPOLLIN, .data.fd = ends[0]};
        epoll_ctl(epfd, EPOLL_CTL_ADD, ends[0], &event);
    }
    handled = 0;
    pid_t first = fork();
    if (!first) _exit(0);
    // It ends while SIGCHLD is blocked: the signal is pending when the first wait starts.
    struct timespec pause = {0, 50 * 1000 * 1000};
    nanosleep(&pause, NULL);
    for (int i = 0; i < writers; ++i) {
        if (!fork()) {
            struct timespec delay = {0, (30 + 20 * i) * 1000 * 1000};
            nanosleep(&delay, NULL);
            char token = '+';
            _exit(write(ends[1], &token, 1) == 1 ? 0 : 1);
        }
    }

    sigset_t open;
    sigemptyset(&open);
    int tokens = 0, waits = 0, interrupted = 0, unhandled = 0, children = writers + 1, bad = 0;
    while (tokens < writers && waits < 200) {
        ++waits;
        while (children && waitpid(-1, NULL, WNOHANG) > 0) --children;
        int seen = handled;
        int ready = wait_readable(how, ends[0], epfd, &open);
        if (ready < 0 && errno == EINTR) {
            ++interrupted;
            if (handled == seen) ++unhandled; // EINTR, and no handler ran
            continue;
        }
        if (ready == 0) break; // five seconds without a token
        if (ready < 0) {
            bad = 1;
            break;
        }
        char token;
        if (read(ends[0], &token, 1) == 1) ++tokens;
    }
    while (children && waitpid(-1, NULL, 0) > 0) --children;

    char detail[160];
    snprintf(detail, sizeof(detail), "%d of %d tokens, %d waits, %d EINTR (%d without the handler), %d handled%s",
             tokens, writers, waits, interrupted, unhandled, (int)handled, bad ? ", an error" : "");
    // Every child's SIGCHLD may merge into one, but at least the first one is caught, and an EINTR
    // never comes without its handler.
    report(name, !bad && tokens == writers && !unhandled && handled >= 1 && waits < 50, detail);

    sigset_t now;
    sigprocmask(SIG_SETMASK, NULL, &now);
    char check[64];
    snprintf(check, sizeof(check), "%s-mask", name);
    report(check, sigismember(&now, SIGCHLD), "the wait's mask stayed in force after it");
    close(ends[0]);
    close(ends[1]);
    if (epfd >= 0) close(epfd);
}

int main(void) {
    struct sigaction action = {.sa_handler = on_child};
    sigemptyset(&action.sa_mask);
    sigaction(SIGCHLD, &action, NULL);
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    sigprocmask(SIG_BLOCK, &blocked, NULL);

    round_of(PSELECT, "pselect6", 1);
    round_of(PSELECT, "pselect6-j4", 4);
    round_of(PPOLL, "ppoll", 1);
    round_of(PPOLL, "ppoll-j4", 4);
    round_of(EPOLL_PWAIT, "epoll_pwait", 1);
    round_of(EPOLL_PWAIT, "epoll_pwait-j4", 4);

    // A wait that is not interrupted gives the mask back at once: SIGCHLD stays blocked after it.
    int ends[2];
    char token = '+';
    if (pipe(ends) || write(ends[1], &token, 1) != 1) return 1;
    sigset_t open;
    sigemptyset(&open);
    int ready = wait_readable(PSELECT, ends[0], -1, &open);
    sigset_t now;
    sigprocmask(SIG_SETMASK, NULL, &now);
    report("pselect6-ready-mask", ready == 1 && sigismember(&now, SIGCHLD), "mask after a ready pselect6");

    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures != 0;
}

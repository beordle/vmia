#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <unistd.h>

static int check_writer(int epoll, int writer, int disconnected) {
    struct pollfd pollfd = {.fd = writer, .events = POLLOUT};
    int count = poll(&pollfd, 1, 0);
    if (count != 1 || pollfd.revents != (POLLOUT | (disconnected ? POLLERR : 0))) {
        fprintf(stderr, "disconnected=%d poll count=%d events=%#x\n", disconnected, count, pollfd.revents);
        return 1;
    }
    struct epoll_event event = {0};
    count = epoll_wait(epoll, &event, 1, 0);
    if (count != disconnected || (disconnected && (event.events != EPOLLERR || event.data.u64 != 42))) {
        fprintf(stderr, "disconnected=%d epoll_wait count=%d events=%#x\n", disconnected, count, event.events);
        return 1;
    }
    return 0;
}

int main(void) {
    int fd[2];
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    if (epoll < 0 || pipe(fd)) return 2;
    int reader = dup(fd[0]);
    struct epoll_event watch = {.data.u64 = 42};
    if (reader < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, fd[1], &watch) < 0) return 2;
    if (check_writer(epoll, fd[1], 0) || close(fd[0]) || check_writer(epoll, fd[1], 0)) return 1;
    if (close(reader) || check_writer(epoll, fd[1], 1)) return 1;
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || write(fd[1], "w", 1) != -1 || errno != EPIPE) return 1;
    puts("pipe writer reports error after the last reader closes");
    return 0;
}

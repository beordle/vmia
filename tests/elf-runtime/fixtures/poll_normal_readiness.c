#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

static int expect_events(const char *name, int fd, short requested, short expected, int timeout) {
    struct pollfd pfd = {.fd = fd, .events = requested};
    int count = poll(&pfd, 1, timeout);
    if (count == (expected != 0) && pfd.revents == expected) return 0;
    fprintf(stderr, "%s: requested %#x, got count %d and events %#x, expected %#x\n",
            name, (unsigned)requested, count, (unsigned)pfd.revents, (unsigned)expected);
    return 1;
}

static void *write_pipe(void *context) {
    int fd = *(const int *)context;
    usleep(20000);
    return write(fd, "x", 1) == 1 ? NULL : context;
}

int main(void) {
    int pipefd[2];
    if (pipe(pipefd)) return 1;
    int failed = expect_events("pipe writer", pipefd[1], POLLWRNORM, POLLWRNORM, 1000);
    pthread_t writer;
    if (pthread_create(&writer, NULL, write_pipe, &pipefd[1])) return 1;
    failed |= expect_events("pipe reader", pipefd[0], POLLRDNORM, POLLRDNORM, 1000);
    void *write_error;
    if (pthread_join(writer, &write_error) || write_error) return 1;
    failed |= expect_events("pipe reader with both bits", pipefd[0], POLLIN | POLLRDNORM, POLLIN | POLLRDNORM, 0);
    close(pipefd[1]);
    failed |= expect_events("pipe with queued data and no writer", pipefd[0], POLLRDNORM, POLLRDNORM | POLLHUP, 0);
    char byte;
    if (read(pipefd[0], &byte, 1) != 1 || byte != 'x') return 1;
    failed |= expect_events("empty pipe with no writer", pipefd[0], POLLRDNORM, POLLHUP, 0);
    close(pipefd[0]);

    int counter = eventfd(1, 0);
    if (counter < 0) return 1;
    failed |= expect_events("eventfd normal-only wait", counter, POLLRDNORM | POLLWRNORM, 0, 30);
    failed |= expect_events("eventfd with both forms", counter, POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM,
                            POLLIN | POLLOUT, 0);
    int epoll = epoll_create1(0);
    struct epoll_event watch = {.events = EPOLLIN | EPOLLONESHOT};
    if (epoll < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, counter, &watch)) return 1;
    failed |= expect_events("epoll with ready eventfd", epoll, POLLIN | POLLRDNORM, POLLIN | POLLRDNORM, 0);
    if (epoll_wait(epoll, &watch, 1, 0) != 1 || watch.events != EPOLLIN) {
        fprintf(stderr, "poll consumed the one-shot epoll event\n");
        return 1;
    }
    failed |= expect_events("epoll with disarmed interest", epoll, POLLIN | POLLRDNORM, 0, 0);
    close(epoll);
    close(counter);

    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec alarm = {.it_value = {.tv_nsec = 1000000}};
    if (timer < 0 || timerfd_settime(timer, 0, &alarm, NULL)) return 1;
    failed |= expect_events("timerfd after expiration", timer, POLLIN | POLLRDNORM, POLLIN, 1000);
    failed |= expect_events("timerfd normal-only wait", timer, POLLRDNORM, 0, 30);
    close(timer);

    int null = open("/dev/null", O_RDWR);
    if (null < 0) return 1;
    failed |= expect_events("devnull default readiness", null, POLLRDNORM | POLLWRNORM, POLLRDNORM | POLLWRNORM, 0);
    close(null);
    if (!failed) puts("PASSED: per-file poll readiness masks");
    return failed;
}

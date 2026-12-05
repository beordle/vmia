// Page slots govern writability, and a poll error can coexist with it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096 };

static int expect_poll(int fd, short mask, const char *phase) {
    struct pollfd request = {.fd = fd, .events = POLLOUT};
    int count = poll(&request, 1, 0);
    if (count == !!mask && request.revents == mask) return 0;
    fprintf(stderr, "%s: poll=%d mask=%#x expected=%#x errno=%d\n", phase, count,
            (unsigned short)request.revents, (unsigned short)mask, errno);
    return 1;
}

static int expect_edge(int epfd, uint32_t mask, const char *phase) {
    struct epoll_event event = {0};
    int count = epoll_wait(epfd, &event, 1, 0);
    if (count == !!mask && event.events == mask) return 0;
    fprintf(stderr, "%s: epoll_wait=%d mask=%#x expected=%#x errno=%d\n",
            phase, count, event.events, mask, errno);
    return 1;
}

static int resize_in_reader(int epfd, int ends[2]) {
    pid_t child = fork();
    if (child < 0) return 1;
    if (child == 0) {
        if (close(epfd) || close(ends[1])) _exit(1);
        _exit(fcntl(ends[0], F_SETPIPE_SZ, 2 * PAGE) != 2 * PAGE);
    }
    int status;
    return waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status);
}

static int resize_with_remote_waiter(int epfd, int ends[2]) {
    int ready[2];
    if (pipe(ready)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (child == 0) {
        struct epoll_event event = {0};
        if (close(ends[0]) || close(ends[1]) || close(ready[0]) || write(ready[1], "r", 1) != 1)
            _exit(1);
        _exit(epoll_wait(epfd, &event, 1, 5000) != 1 || event.events != EPOLLOUT);
    }
    char ack;
    int ok = !close(ready[1]) && read(ready[0], &ack, 1) == 1 && ack == 'r' &&
             fcntl(ends[0], F_SETPIPE_SZ, 2 * PAGE) == 2 * PAGE;
    close(ready[0]);
    int status;
    return waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) || !ok;
}

int main(void) {
    int ends[2];
    char bytes[2 * PAGE] = {0};
    if (pipe2(ends, O_NONBLOCK) || fcntl(ends[1], F_SETPIPE_SZ, 2 * PAGE) != 2 * PAGE) return 2;
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event interest = {.events = EPOLLET | EPOLLOUT};
    if (epfd < 0 || epoll_ctl(epfd, EPOLL_CTL_ADD, ends[1], &interest)) return 2;
    if (expect_edge(epfd, EPOLLOUT, "initial") ||
        write(ends[1], bytes, 1) != 1 || read(ends[0], bytes, 1) != 1 ||
        expect_edge(epfd, 0, "read from writable pipe"))
        return 1;
    if (fcntl(ends[0], F_SETPIPE_SZ, 2 * PAGE) != 2 * PAGE ||
        expect_edge(epfd, EPOLLOUT, "resize using the current capacity") ||
        resize_in_reader(epfd, ends) || expect_edge(epfd, EPOLLOUT, "resize in reader process") ||
        resize_with_remote_waiter(epfd, ends) || expect_edge(epfd, 0, "remote waiter consumed edge"))
        return 1;
    if (write(ends[1], bytes, sizeof(bytes)) != sizeof(bytes) ||
        read(ends[0], bytes, 1) != 1 ||
        expect_poll(ends[1], 0, "partially consumed page") ||
        expect_edge(epfd, 0, "partially consumed page") ||
        read(ends[0], bytes, PAGE - 1) != PAGE - 1 ||
        expect_poll(ends[1], POLLOUT, "page freed") ||
        expect_edge(epfd, EPOLLOUT, "page freed") ||
        expect_edge(epfd, 0, "edge consumed"))
        return 1;
    if (close(ends[0]) || expect_poll(ends[1], POLLOUT | POLLERR, "reader closed with room") ||
        expect_edge(epfd, EPOLLOUT | EPOLLERR, "reader closed with room") || close(ends[1]))
        return 1;

    if (pipe2(ends, O_NONBLOCK) || fcntl(ends[1], F_SETPIPE_SZ, PAGE) != PAGE ||
        write(ends[1], bytes, PAGE) != PAGE || close(ends[0]) ||
        expect_poll(ends[1], POLLERR, "reader closed without room"))
        return 1;
    puts("writable notifications follow page slots and resize, with independent reader-close errors");
    return 0;
}

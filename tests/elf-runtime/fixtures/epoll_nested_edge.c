// An edge-triggered parent observes new readiness of an already-readable child.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

static int watch(int epoll, int fd, uint32_t events, uint64_t data) {
    struct epoll_event event = {.events = events, .data.u64 = data};
    return epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event);
}

static int observed(int epoll, uint64_t data) {
    struct epoll_event event = {0};
    int result = epoll_wait(epoll, &event, 1, 0);
    return data ? result == 1 && event.events == EPOLLIN && event.data.u64 == data : result == 0;
}

static int fail(const char *step) {
    fprintf(stderr, "%s\n", step);
    return 1;
}

int main(void) {
    int outer = epoll_create1(EPOLL_CLOEXEC), other = epoll_create1(EPOLL_CLOEXEC);
    int middle = epoll_create1(EPOLL_CLOEXEC), inner = epoll_create1(EPOLL_CLOEXEC);
    int first = eventfd(0, EFD_NONBLOCK), second = eventfd(0, EFD_NONBLOCK);
    int unrelated = eventfd(0, EFD_NONBLOCK);
    if (unrelated < 0 || watch(inner, first, EPOLLIN, 11) || watch(inner, second, EPOLLIN, 12) ||
        watch(middle, inner, EPOLLIN, 31) ||
        watch(outer, middle, EPOLLIN | EPOLLET, 41) || watch(other, middle, EPOLLIN | EPOLLET, 42))
        return fail("register nested epolls");

    uint64_t one = 1, value;
    if (write(first, &one, sizeof(one)) != sizeof(one) ||
        !observed(outer, 41) || !observed(other, 42) || !observed(outer, 0))
        return fail("initial edge for independently watched child");
    if (write(unrelated, &one, sizeof(one)) != sizeof(one) || !observed(outer, 0) || !observed(other, 0))
        return fail("unrelated readiness must not create an edge");
    if (read(first, &value, sizeof(value)) != sizeof(value) || write(first, &one, sizeof(one)) != sizeof(one) ||
        !observed(outer, 41) || !observed(other, 42) || !observed(outer, 0))
        return fail("edge after drain and refill without observing the empty state");
    if (write(second, &one, sizeof(one)) != sizeof(one) ||
        !observed(outer, 41) || !observed(other, 42) || !observed(outer, 0))
        return fail("edge from a second source while the first stays readable");
    if (read(first, &value, sizeof(value)) != sizeof(value) || !observed(outer, 0))
        return fail("draining one source must not create an edge from the other");

    pid_t producer = fork();
    if (producer < 0) return fail("fork event producer");
    if (producer == 0) _exit(write(first, &one, sizeof(one)) == sizeof(one) ? 0 : 1);
    struct epoll_event event = {0};
    int result = epoll_wait(outer, &event, 1, 5000);
    int status;
    if (waitpid(producer, &status, 0) != producer || !WIFEXITED(status) || WEXITSTATUS(status) ||
        result != 1 || event.events != EPOLLIN || event.data.u64 != 41 || !observed(other, 42))
        return fail("nested edge from another process");

    int above = epoll_create1(EPOLL_CLOEXEC), extra = epoll_create1(EPOLL_CLOEXEC);
    int beyond = epoll_create1(EPOLL_CLOEXEC);
    if (beyond < 0 || watch(above, outer, EPOLLIN, 71) || watch(extra, above, EPOLLIN, 72))
        return fail("attach a fifth epoll in the chain");
    if (watch(beyond, extra, EPOLLIN, 73) != -1 || errno != ELOOP ||
        watch(inner, outer, EPOLLIN, 74) != -1 || errno != ELOOP)
        return fail("reject a sixth epoll and a cycle");
    puts("PASSED: nested epoll edges, independent parents, depth and cycle limits");
    return 0;
}

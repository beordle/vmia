#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

static int expect_ready(int epoll, uint32_t flags, uint64_t data) {
    struct epoll_event event = {0};
    int count = epoll_wait(epoll, &event, 1, 0);
    if (count == 1 && event.events == flags && event.data.u64 == data) return 0;
    fprintf(stderr, "epoll_wait count=%d events=%#x data=%llu\n",
            count, event.events, (unsigned long long)event.data.u64);
    return 1;
}

int main(void) {
    const uint32_t unused_event_bit = UINT32_C(1) << 20;
    int counter = eventfd(1, EFD_CLOEXEC);
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    if (counter < 0 || epoll < 0) return 2;

    struct epoll_event event = {.events = EPOLLIN | unused_event_bit, .data.u64 = 1};
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, counter, &event) < 0) {
        perror("ordinary ADD with unused event bit");
        return 1;
    }
    if (expect_ready(epoll, EPOLLIN, 1)) return 1;

    event = (struct epoll_event){.events = EPOLLOUT | unused_event_bit, .data.u64 = 2};
    if (epoll_ctl(epoll, EPOLL_CTL_MOD, counter, &event) < 0) {
        perror("ordinary MOD with unused event bit");
        return 1;
    }
    if (expect_ready(epoll, EPOLLOUT, 2)) return 1;
    puts("ordinary ADD and MOD returned only requested readiness");
    return 0;
}

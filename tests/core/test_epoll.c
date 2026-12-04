// eventfd and epoll on kernel objects only (core/event/epoll.c), no host descriptors involved.

#include "check.h"
#include "event/epoll.h"
#include "errno_map.h"
#include "event/pipe.h"

#include <pthread.h>
#include <string.h>
#include <time.h>

static int no_host_socket(GuestFdResource r, uintptr_t *s) { (void)r; (void)s; return 0; }
static int no_other(GuestFdResource r, uint32_t q, uint32_t *m) { (void)r; (void)q; (void)m; return 0; }
static uint32_t no_poll(GuestFdResource r, uint32_t q) { (void)r; (void)q; return 0; }
static int can_epoll(GuestFdResource r) { (void)r; return 1; }

static GuestFdTable files;

static GuestFdResource at(int fd) { return *guest_fd_get(&files, fd); }

static int64_t add(uint64_t value, int fd) {
    return kernel_file_write(at(fd), &value, sizeof(value), NULL);
}

static void *add_later(void *arg) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000};
    nanosleep(&ts, NULL);
    add(7, (int)(intptr_t)arg);
    return NULL;
}

int main(void) {
    guest_fd_table_init(&files);
    KernelEpollRegistry reg;
    kernel_epoll_registry_init(&reg, &files, (KernelBlockHooks){0},
                               (KernelHostPollOps){.is_host_socket = no_host_socket, .poll_other = no_other,
                                                   .poll_socket_now = no_poll, .can_epoll = can_epoll});

    int efd = (int)kernel_eventfd_create(&files, 0, GUEST_EVENT_NONBLOCK);
    int epfd = (int)kernel_epoll_create(&reg, 0);
    CHECK(efd >= 0 && epfd >= 0);

    uint64_t value = 0;
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), -LINUX_EAGAIN);
    CHECK_EQ(add(2, efd), 8);
    CHECK_EQ(add(3, efd), 8);
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), 8);
    CHECK_EQ(value, 5);
    // Reads and writes must be exactly eight bytes.
    CHECK_EQ(kernel_file_read(at(efd), &value, 4, NULL), -LINUX_EINVAL);

    GuestFdEvent ev = {.flags = GUEST_EVENT_IN | GUEST_EVENT_EDGE, .data = 42};
    CHECK_EQ(kernel_epoll_ctl(&reg, epfd, GUEST_EVENT_ADD, efd, ev), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, epfd, GUEST_EVENT_ADD, efd, ev), -LINUX_EEXIST);

    GuestFdEvent out[4];
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 0), 0);

    // A write from another thread wakes a blocking wait.
    pthread_t thread;
    pthread_create(&thread, NULL, add_later, (void *)(intptr_t)efd);
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 2000), 1);
    CHECK_EQ(out[0].data, 42);
    CHECK(out[0].flags & GUEST_EVENT_IN);
    pthread_join(thread, NULL);

    // Edge-triggered: no new edge, no event, even though the counter is still readable.
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 0), 0);
    CHECK_EQ(add(1, efd), 8);
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 0), 1);

    // Level-triggered after MOD: reported until drained.
    ev.flags = GUEST_EVENT_IN;
    CHECK_EQ(kernel_epoll_ctl(&reg, epfd, GUEST_EVENT_MOD, efd, ev), 0);
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 0), 1);
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 0), 1);
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), 8);
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 0), 0);

    // A timeout is honoured.
    int64_t start = kernel_clock_monotonic_ns();
    CHECK_EQ(kernel_epoll_wait(&reg, epfd, out, 4, 30), 0);
    CHECK(kernel_clock_monotonic_ns() - start >= 30 * INT64_C(1000000));

    // Closing a watched descriptor removes it from the interest list.
    CHECK_EQ(guest_fd_close(&files, efd), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, epfd, GUEST_EVENT_DEL, efd, ev), -LINUX_EBADF);

    // poll() on a pipe reports readiness of each end.
    int fds[2];
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK, fds), 0);
    GuestPollFd pfd[2] = {{.fd = fds[0], .events = GUEST_EVENT_IN}, {.fd = fds[1], .events = GUEST_EVENT_OUT}};
    int64_t remaining = 0;
    CHECK_EQ(kernel_poll_fds(&reg, pfd, 2, &remaining), 1);
    CHECK_EQ(pfd[0].revents, 0);
    CHECK_EQ(pfd[1].revents, GUEST_EVENT_OUT);
    return check_result();
}

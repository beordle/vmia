// poll and epoll over host descriptors and kernel objects together (host/posix/host_events.h):
// a wait in the host's poll ends for a host descriptor, for a kernel object's wake-up, and for a
// signal.

#include "check.h"
#include "errno_map.h"
#include "host_events.h"
#include "host_file.h"
#include "core/task/sys_signal.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { MS = 1000000 };

static GuestFdTable files;
static const KernelBlockHooks no_hooks;
static int host_write_end;
static KernelProcess process;
static KernelTask task = {.process = &process};

static void sleep_ms(int ms) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)ms * MS};
    nanosleep(&ts, NULL);
}

static void *write_pipe_later(void *arg) {
    (void)arg;
    sleep_ms(20);
    CHECK_EQ(write(host_write_end, "x", 1), 1);
    return NULL;
}

static void *add_eventfd_later(void *arg) {
    sleep_ms(20);
    uint64_t one = 1;
    const GuestFdResource *resource = guest_fd_get(&files, (int)(intptr_t)arg);
    CHECK_EQ(resource->ops->write(resource->metadata, &one, sizeof(one), 0), 8);
    return NULL;
}

static void *interrupt_later(void *arg) {
    (void)arg;
    sleep_ms(20);
    kernel_signal_queue_post(&task.pending, &(LinuxSignalfdSiginfo){.ssi_signo = 10, .ssi_code = LINUX_SI_TKILL});
    kernel_task_interrupt(&task);
    return NULL;
}

static int64_t poll_for(GuestPollFd *fds, size_t count, int64_t timeout_ns) {
    return host_events.poll(fds, count, &timeout_ns);
}

int main(void) {
    guest_fd_table_init(&files);
    host_events_init(&files, &no_hooks);
    int ends[2];
    CHECK_EQ(pipe(ends), 0);
    host_write_end = ends[1];
    GuestFdResource reader;
    CHECK_EQ(host_file_open(ends[0], NULL, &no_hooks, &reader), 0);
    int pipe_fd = guest_fd_add(&files, reader, 0);
    int event_fd = (int)host_events.counter(0, 0);
    CHECK(pipe_fd >= 0 && event_fd >= 0);

    // Nothing ready: the wait times out.
    GuestPollFd fds[2] = {{.fd = pipe_fd, .events = GUEST_EVENT_IN}, {.fd = event_fd, .events = GUEST_EVENT_IN}};
    int64_t start = kernel_clock_monotonic_ns();
    CHECK_EQ(poll_for(fds, 2, 20 * MS), 0);
    CHECK(kernel_clock_monotonic_ns() - start >= 20 * MS);

    // The host descriptor ends the wait.
    pthread_t thread;
    pthread_create(&thread, NULL, write_pipe_later, NULL);
    CHECK_EQ(poll_for(fds, 2, 2000 * MS), 1);
    CHECK_EQ(fds[0].revents, GUEST_EVENT_IN);
    pthread_join(thread, NULL);
    char byte;
    CHECK_EQ(read(ends[0], &byte, 1), 1);

    // So does the kernel object, while the thread sleeps in the host's poll.
    pthread_create(&thread, NULL, add_eventfd_later, (void *)(intptr_t)event_fd);
    CHECK_EQ(poll_for(fds, 2, 2000 * MS), 1);
    CHECK_EQ(fds[1].revents, GUEST_EVENT_IN);
    pthread_join(thread, NULL);
    uint64_t value;
    const GuestFdResource *counter = guest_fd_get(&files, event_fd);
    CHECK_EQ(counter->ops->read(counter->metadata, &value, sizeof(value), 0), 8);

    // And a signal for the thread.
    kernel_current = &task;
    pthread_create(&thread, NULL, interrupt_later, NULL);
    CHECK_EQ(poll_for(fds, 2, 2000 * MS), -LINUX_EINTR);
    pthread_join(thread, NULL);
    kernel_current = NULL;

    // epoll watches the host pipe; a regular file cannot be watched (EPERM).
    int epoll_fd = (int)host_events.create(0);
    CHECK(epoll_fd >= 0);
    CHECK_EQ(host_events.control(epoll_fd, GUEST_EVENT_ADD, pipe_fd, (GuestFdEvent){.flags = GUEST_EVENT_IN, .data = 7}), 0);
    GuestFdEvent events[2];
    CHECK_EQ(host_events.wait(epoll_fd, events, 2, 0), 0);
    pthread_create(&thread, NULL, write_pipe_later, NULL);
    CHECK_EQ(host_events.wait(epoll_fd, events, 2, 2000), 1);
    CHECK_EQ(events[0].data, 7);
    pthread_join(thread, NULL);
    char path[] = "/tmp/test_host_events.XXXXXX";
    int regular = mkstemp(path);
    CHECK(regular >= 0);
    unlink(path);
    GuestFdResource file;
    CHECK_EQ(host_file_open(regular, NULL, &no_hooks, &file), 0);
    int file_fd = guest_fd_add(&files, file, 0);
    CHECK_EQ(host_events.control(epoll_fd, GUEST_EVENT_ADD, file_fd, (GuestFdEvent){.flags = GUEST_EVENT_IN}), -LINUX_EPERM);

    guest_fd_table_close_all(&files);
    close(ends[1]);
    return check_result();
}

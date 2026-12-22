// poll and epoll over host descriptors and kernel objects together (host/posix/host_events.h):
// a wait in the host's poll ends for a host descriptor, for a kernel object's wake-up, and for a
// signal.

#include "check.h"
#include "instance.h"
#include "linux_errno.h"
#include "host_events.h"
#include "host_file.h"
#include "core/event/pipe.h"
#include "core/instance/instance.h"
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
    return host_events.poll(host_events_registry()->files, fds, count, &timeout_ns);
}

typedef struct {
    int epoll, writer, native;
    int locked, register_during_write, samples;
} WriteRefresh;

static WriteRefresh *write_refresh;

static void watch_writer(WriteRefresh *check) {
    CHECK_EQ(host_events.control(host_events_registry()->files, check->epoll, GUEST_EVENT_ADD, check->writer,
                                 (GuestFdEvent){.flags = GUEST_EVENT_OUT}), 0);
}

static void unlock_writer(void *context) {
    WriteRefresh *check = context;
    CHECK(check->locked);
    check->locked = 0;
    if (check->register_during_write) {
        check->register_during_write = 0;
        watch_writer(check);
    }
}

static void lock_writer(void *context) {
    WriteRefresh *check = context;
    CHECK(!check->locked);
    check->locked = 1;
}

static uint32_t sample_writer(uintptr_t native, unsigned kind) {
    (void)kind;
    if ((int)native != write_refresh->native) return 0;
    CHECK(!write_refresh->locked);
    ++write_refresh->samples;
    return GUEST_EVENT_OUT;
}

static void check_write_refresh(KernelLocalInstance *instance, int register_during_write) {
    int ends[2];
    CHECK_EQ(pipe(ends), 0);
    WriteRefresh check = {.native = ends[1], .locked = 1, .register_during_write = register_during_write};
    KernelBlockHooks hooks = {.ctx = &check, .unlock_before_sleep = unlock_writer, .lock_after_sleep = lock_writer};
    GuestFdResource writer;
    CHECK_EQ(host_file_open(ends[1], NULL, &hooks, &writer), 0);
    check.writer = guest_fd_add(&files, writer, 0);
    check.epoll = (int)host_events.create(host_events_registry()->files, 0);
    CHECK(check.writer >= 0 && check.epoll >= 0);
    if (!register_during_write) watch_writer(&check);

    write_refresh = &check;
    kernel_host_ready_set_poll(&instance->host_ready, sample_writer);
    GuestFileDescription *file = guest_fd_acquire(&files, check.writer);
    CHECK(file);
    CHECK_EQ(kernel_file_write(*guest_file_resource(file), "x", 1, &hooks), 1);
    CHECK_EQ(check.samples, 1);
    CHECK(check.locked);
    guest_file_release(file);
    kernel_host_ready_set_poll(&instance->host_ready, NULL);
    write_refresh = NULL;
    CHECK_EQ(guest_fd_close(&files, check.epoll), 0);
    CHECK_EQ(guest_fd_close(&files, check.writer), 0);
    close(ends[0]);
}

static int sample_fds[2], sample_counts[2];

static uint32_t sample_readers(uintptr_t native, unsigned kind) {
    (void)kind;
    for (size_t i = 0; i < sizeof(sample_fds) / sizeof(*sample_fds); ++i) {
        if ((int)native == sample_fds[i]) {
            ++sample_counts[i];
            return GUEST_EVENT_IN;
        }
    }
    return 0;
}

static void check_epoll_samples_its_watches(KernelLocalInstance *instance) {
    int epolls[2], readers[2], writers[2];
    for (size_t i = 0; i < sizeof(sample_fds) / sizeof(*sample_fds); ++i) {
        int ends[2];
        CHECK_EQ(pipe(ends), 0);
        sample_fds[i] = ends[0];
        writers[i] = ends[1];
        GuestFdResource reader;
        CHECK_EQ(host_file_open(ends[0], NULL, &no_hooks, &reader), 0);
        readers[i] = guest_fd_add(&files, reader, 0);
        epolls[i] = (int)host_events.create(host_events_registry()->files, 0);
        CHECK_EQ(host_events.control(host_events_registry()->files, epolls[i], GUEST_EVENT_ADD, readers[i],
                                     (GuestFdEvent){.flags = GUEST_EVENT_IN, .data = i + 1}), 0);
    }
    int outer = (int)host_events.create(host_events_registry()->files, 0);
    CHECK_EQ(host_events.control(host_events_registry()->files, outer, GUEST_EVENT_ADD, epolls[1],
                                 (GuestFdEvent){.flags = GUEST_EVENT_IN, .data = 3}), 0);
    kernel_host_ready_set_poll(&instance->host_ready, sample_readers);

    GuestFdEvent event;
    CHECK_EQ(host_events.wait(host_events_registry()->files, epolls[0], &event, 1, 0), 1);
    CHECK_EQ(event.data, 1);
    CHECK_EQ(sample_counts[0], 1);
    CHECK_EQ(sample_counts[1], 0);
    CHECK_EQ(host_events.wait(host_events_registry()->files, outer, &event, 1, 0), 1);
    CHECK_EQ(event.data, 3);
    CHECK_EQ(sample_counts[1], 1);

    kernel_host_ready_set_poll(&instance->host_ready, NULL);
    guest_fd_table_close_all(&files);
    close(writers[0]);
    close(writers[1]);
}

int main(void) {
    static TestInstance own;
    test_instance_start(&own, 1);
    kernel_host_ready_set_poll(&own.local.host_ready, host_events_poll_ready); // as the workers do
    process = (KernelProcess){.pid = 1, .instance = &own.local.instance};
    kernel_current = &task;
    guest_fd_table_init(&files);
    host_events_init(&files, &no_hooks);
    int ends[2];
    CHECK_EQ(pipe(ends), 0);
    host_write_end = ends[1];
    GuestFdResource reader;
    CHECK_EQ(host_file_open(ends[0], NULL, &no_hooks, &reader), 0);
    int pipe_fd = guest_fd_add(&files, reader, 0);
    int event_fd = (int)host_events.counter(host_events_registry()->files, 0, 0);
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
    // Taken: what follows waits without it.
    kernel_signal_queue_clear(&task.pending);

    // epoll watches the host pipe; a regular file cannot be watched (EPERM).
    int epoll_fd = (int)host_events.create(host_events_registry()->files, 0);
    CHECK(epoll_fd >= 0);
    CHECK_EQ(host_events.control(host_events_registry()->files, epoll_fd, GUEST_EVENT_ADD, pipe_fd, (GuestFdEvent){.flags = GUEST_EVENT_IN, .data = 7}), 0);
    GuestFdEvent events[2];
    CHECK_EQ(host_events.wait(host_events_registry()->files, epoll_fd, events, 2, 0), 0);
    pthread_create(&thread, NULL, write_pipe_later, NULL);
    CHECK_EQ(host_events.wait(host_events_registry()->files, epoll_fd, events, 2, kernel_clock_monotonic_ns() + 2000 * MS), 1);
    CHECK_EQ(events[0].data, 7);
    pthread_join(thread, NULL);
    char path[] = "/tmp/test_host_events.XXXXXX";
    int regular = mkstemp(path);
    CHECK(regular >= 0);
    unlink(path);
    GuestFdResource file;
    CHECK_EQ(host_file_open(regular, NULL, &no_hooks, &file), 0);
    int file_fd = guest_fd_add(&files, file, 0);
    CHECK_EQ(host_events.control(host_events_registry()->files, epoll_fd, GUEST_EVENT_ADD, file_fd, (GuestFdEvent){.flags = GUEST_EVENT_IN}), -LINUX_EPERM);

    guest_fd_table_close_all(&files);
    close(ends[1]);

    KernelInstanceShared *shared = test_instance_map();
    if (!shared) return check_result();
    KernelLocalInstance instance = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(kernel_local_instance_init(&instance, shared, 1, NULL, NULL, NULL), 0);
    instance.processes.self = process.pid = 1;
    process.instance = &instance.instance;
    kernel_current = &task;
    check_write_refresh(&instance, 0);
    check_write_refresh(&instance, 1);
    check_epoll_samples_its_watches(&instance);
    process.instance = &own.local.instance;
    kernel_local_instance_destroy(&instance);
    test_instance_unmap(shared);
    return check_result();
}

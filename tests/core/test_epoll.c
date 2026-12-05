// eventfd and epoll on kernel objects only (core/event/epoll.c), no host descriptors involved.

#include "check.h"
#include "core/event/epoll.h"
#include "errno_map.h"
#include "core/event/pipe.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/task/clock.h"
#include "core/task/task.h"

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

static int discard_snapshot_bytes(void *context, const void *data, size_t size) {
    (void)context;
    (void)data;
    (void)size;
    return 0;
}

static int copy_timerfd_from_snapshot(GuestFdTable *table, int fd, uint32_t expected_version) {
    const GuestFdResource *file = guest_fd_get(table, fd);
    SnapshotWriter writer;
    snapshot_writer_init(&writer, discard_snapshot_bytes, NULL);
    snapshot_begin(&writer, 1, 0);
    CHECK_EQ(file->ops->snapshot(file->metadata, &writer), 0);
    CHECK_EQ(writer.error, 0);

    SnapshotReader record = {.data = writer.buffer, .size = writer.used};
    uint32_t kind = snapshot_get_u32(&record);
    CHECK_EQ(kind, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_TIMERFD, expected_version));
    KernelSnapshotRestore restore = {.process = kernel_current->process};
    GuestFdResource reopened;
    int error = kernel_timerfd_snapshot_kind.restore(&restore, kind >> 16, &record, &reopened);
    CHECK_EQ(error, 0);
    CHECK(!snapshot_more(&record));
    snapshot_writer_release(&writer);
    return error ? error : guest_fd_add(table, reopened, 0);
}

static void check_timerfd_clocks(GuestFdTable *table, KernelEpollRegistry *reg) {
    const int64_t second = INT64_C(1000000000);
    int relative = (int)kernel_timerfd_create(table, KERNEL_CLOCK_REALTIME, KOPEN_NONBLOCK);
    int absolute = (int)kernel_timerfd_create(table, KERNEL_CLOCK_REALTIME, KOPEN_NONBLOCK);
    CHECK(relative >= 0 && absolute >= 0);
    if (relative < 0 || absolute < 0) return;
    int64_t wall = kernel_clock_realtime_ns() / second;
    KernelTimespec delay[2] = {{0, 0}, {60, 0}};
    KernelTimespec future[2] = {{0, 0}, {wall + 60, 0}};
    CHECK_EQ(kernel_timerfd_settime(table, relative, 0, delay, NULL), 0);
    CHECK_EQ(kernel_timerfd_settime(table, absolute, TIMER_ABSTIME, future, NULL), 0);
    int restored_relative = copy_timerfd_from_snapshot(table, relative, 1);
    int restored_absolute = copy_timerfd_from_snapshot(table, absolute, 0);
    int ep = (int)kernel_epoll_create(reg, 0);
    CHECK(restored_relative >= 0 && restored_absolute >= 0 && ep >= 0);
    if (restored_relative < 0 || restored_absolute < 0 || ep < 0) return;

    GuestFdEvent event = {.flags = GUEST_EVENT_IN};
    CHECK_EQ(kernel_epoll_ctl(reg, ep, GUEST_EVENT_ADD, restored_relative, event), 0);
    event.data = 1;
    CHECK_EQ(kernel_epoll_ctl(reg, ep, GUEST_EVENT_ADD, restored_absolute, event), 0);
    GuestFdEvent ready = {0};
    CHECK_EQ(kernel_epoll_wait(reg, ep, &ready, 1, 0), 0);

    // Advance only the guest monotonic clock. Relative arms mature while the absolute arm waits.
    int64_t offset = kernel_clock_offset_ns();
    kernel_clock_set_offset_ns(offset + 120 * second);
    CHECK_EQ(kernel_epoll_wait(reg, ep, &ready, 1, 0), 1);
    CHECK_EQ(ready.data, 0);
    uint64_t expirations = 0;
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, restored_relative), &expirations, sizeof(expirations), NULL), 8);
    CHECK_EQ(expirations, 1);
    CHECK_EQ(kernel_epoll_wait(reg, ep, &ready, 1, 0), 0);

    // Switching the arm mode reports the old deadline in its original clock.
    KernelTimespec old[2] = {0};
    CHECK_EQ(kernel_timerfd_settime(table, relative, TIMER_ABSTIME, future, old), 0);
    CHECK_EQ(old[1].sec, 0);
    CHECK_EQ(old[1].nsec, 1);
    KernelTimespec past[2] = {{0, 0}, {wall - 1, 0}};
    CHECK_EQ(kernel_timerfd_settime(table, restored_relative, TIMER_ABSTIME, past, NULL), 0);
    CHECK_EQ(kernel_epoll_wait(reg, ep, &ready, 1, 0), 1);
    CHECK_EQ(ready.data, 0);
    kernel_clock_set_offset_ns(offset);
}

static void check_epoll_queue_lifetime(void) {
    static KernelInstanceShared shared;
    static GuestFdTable table;
    KernelLocalInstance local;
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, NULL, NULL, NULL), 0);
    local.processes.self = 1;
    KernelProcess process = {.pid = 1, .instance = &local.instance};
    KernelTask task = {.process = &process};
    kernel_current = &task;

    guest_fd_table_init(&table);
    KernelEpollRegistry reg;
    kernel_epoll_registry_init(&reg, &table, (KernelBlockHooks){0}, (KernelHostPollOps){0});
    int target = (int)kernel_eventfd_create(&table, 1, GUEST_EVENT_NONBLOCK);
    int ep = (int)kernel_epoll_create(&reg, 0);
    int pipe[2];
    CHECK_EQ(kernel_pipe_create(&table, KOPEN_NONBLOCK, pipe), 0);
    CHECK(target >= 0 && ep >= 0);
    GuestFdEvent interest = {.flags = GUEST_EVENT_IN, .data = 63};
    CHECK_EQ(kernel_epoll_ctl(&reg, ep, GUEST_EVENT_ADD, target, interest), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, ep, GUEST_EVENT_ADD, pipe[0], interest), 0);

    const GuestFdResource *resource = guest_fd_get(&table, ep);
    KernelObjectId id = {0};
    CHECK(kernel_event_file_id(resource, &id));
    KernelUnixCredentials credentials = {.pid = 1};
    KernelUnix *unix_view = local.instance.unix_sockets;
    uint32_t pair[2], wait;
    CHECK_EQ(kernel_unix_pair(unix_view, KERNEL_UNIX_SEQPACKET, &credentials, pair), 0);
    KernelUnixRight right = {.kind = KERNEL_UNIX_RIGHT_EVENT, .description = id};
    char byte = 'e';
    const KernelUnixIovec data = {&byte, 1};

    // A native fork inherits the sender's local-only watch. Removing it from the
    // parent is insufficient until its prospective child reference also goes away.
    CHECK_EQ(resource->ops->fork_prepare(resource->metadata, 2, 0), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, ep, GUEST_EVENT_DEL, pipe[0], interest), 0);
    CHECK_EQ(kernel_unix_send(unix_view, pair[0], NULL, &data, 1, 1, &right, 1, &credentials, 1024, &wait),
             -LINUX_EOPNOTSUPP);
    CHECK_EQ(resource->ops->fork_prepare(resource->metadata, 2, 1), 0);
    CHECK_EQ(kernel_unix_send(unix_view, pair[0], NULL, &data, 1, 1, &right, 1, &credentials, 1024, &wait), 1);
    CHECK_EQ(kernel_epoll_ctl(&reg, ep, GUEST_EVENT_ADD, pipe[0], interest), -LINUX_EOPNOTSUPP);
    kernel_unix_drop(unix_view, pair[1], 1);
    kernel_unix_drop(unix_view, pair[0], 1);
    CHECK_EQ(kernel_epoll_ctl(&reg, ep, GUEST_EVENT_ADD, pipe[0], interest), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, ep, GUEST_EVENT_DEL, pipe[0], interest), 0);

    CHECK_EQ(kernel_unix_pair(unix_view, KERNEL_UNIX_SEQPACKET, &credentials, pair), 0);
    CHECK_EQ(kernel_unix_send(unix_view, pair[0], NULL, &data, 1, 1, &right, 1, &credentials, 1024, &wait), 1);
    uint32_t watch = shared.events.records[id.index].watch_head;
    CHECK(watch != 0);
    CHECK_EQ(guest_fd_close(&table, ep), 0);
    CHECK(kernel_object_live(&local.objects, id));
    CHECK_EQ(shared.events.records[id.index].watch_head, watch);
    kernel_unix_drop(unix_view, pair[1], 1);
    CHECK(!kernel_object_live(&local.objects, id));
    CHECK_EQ(shared.events.records[id.index].watch_head, 0);
    CHECK_EQ(shared.events.watches_free, watch);
    CHECK_EQ(kernel_unix_count(unix_view), 1);
    kernel_unix_drop(unix_view, pair[0], 1);
    check_timerfd_clocks(&table, &reg);
    guest_fd_table_close_all(&table);
    kernel_current = NULL;
    kernel_local_instance_destroy(&local);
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
    guest_fd_table_close_all(&files);
    check_epoll_queue_lifetime();
    return check_result();
}

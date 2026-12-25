// eventfd, epoll and readiness refreshes in core/event/epoll.c.

#include "check.h"
#include "instance.h"
#include "core/event/epoll.h"
#include "core/event/host_ready.h"
#include "linux_errno.h"
#include "core/event/pipe.h"
#include "core/fd/files.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"
#include "host/posix/host_events.h"
#include "host/posix/host_file.h"

#include <pthread.h>
#include <string.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int no_host_socket(GuestFdResource r, uintptr_t *s) { (void)r; (void)s; return 0; }
static int no_other(GuestFdResource r, uint32_t q, uint32_t *m) { (void)r; (void)q; (void)m; return 0; }
static uint32_t no_poll(GuestFdResource r, uint32_t q) { (void)r; (void)q; return 0; }
static int can_epoll(GuestFdResource r) { (void)r; return 1; }

static GuestFdTable files;

static int poll_requested_bits(GuestFdResource resource, uint32_t interest, uint32_t *ready) {
    (void)resource;
    *ready = interest & GUEST_EVENT_DEFAULT_POLL;
    return 1;
}

static void check_poll_normal_interest(void) {
    int fd = guest_fd_add(&files, (GuestFdResource){.kind = GUEST_FILE_NATIVE}, 0);
    CHECK(fd >= 0);
    if (fd < 0) return;
    KernelEpollRegistry reg = {.files = &files, .host_poll = {.poll_other = poll_requested_bits}};
    GuestPollFd fds[] = {{.fd = fd, .events = GUEST_EVENT_RDNORM}, {.fd = fd, .events = GUEST_EVENT_WRNORM}};
    int64_t remaining = 0;
    CHECK_EQ(kernel_poll_fds(&reg, reg.files, fds, 2, &remaining), 2);
    CHECK_EQ(fds[0].revents, GUEST_EVENT_RDNORM);
    CHECK_EQ(fds[1].revents, GUEST_EVENT_WRNORM);
    CHECK_EQ(guest_fd_close(&files, fd), 0);
}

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

static void check_alarm_timerfds(GuestFdTable *table) {
    KernelTask *task = kernel_current;
    KernelCredentials saved = task->cred;
    int had_cred = task->has_cred;
    task->cred = *kernel_task_cred(task);
    task->has_cred = 1;
    const int clocks[] = {KERNEL_CLOCK_REALTIME_ALARM, KERNEL_CLOCK_BOOTTIME_ALARM};
    KernelTimespec past[2] = {{0, 0}, {0, 1}};
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); ++i) {
        task->cred.cap_effective |= KERNEL_CAP_BIT(KERNEL_CAP_WAKE_ALARM);
        int fd = (int)kernel_timerfd_create(table, clocks[i], KOPEN_NONBLOCK);
        CHECK(fd >= 0);
        if (fd < 0) break;
        CHECK_EQ(kernel_timerfd_settime(table, fd, TIMER_ABSTIME, past, NULL), 0);
        int restored = copy_timerfd_from_snapshot(table, fd, 1);
        CHECK(restored >= 0);
        if (restored >= 0) {
            uint64_t ticks = 0;
            CHECK_EQ(kernel_file_read(*guest_fd_get(table, restored), &ticks, sizeof(ticks), NULL), sizeof(ticks));
            CHECK_EQ(ticks, 1);
            CHECK_EQ(guest_fd_close(table, restored), 0);
        }
        task->cred.cap_effective &= ~KERNEL_CAP_BIT(KERNEL_CAP_WAKE_ALARM);
        CHECK_EQ(kernel_timerfd_create(table, clocks[i], KOPEN_NONBLOCK), -LINUX_EPERM);
        CHECK_EQ(kernel_timerfd_settime(table, fd, TIMER_ABSTIME, past, NULL), -LINUX_EPERM);
        CHECK_EQ(guest_fd_close(table, fd), 0);
    }
    task->cred = saved;
    task->has_cred = had_cred;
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
    int ep = (int)kernel_epoll_create(reg, reg->files, 0);
    CHECK(restored_relative >= 0 && restored_absolute >= 0 && ep >= 0);
    if (restored_relative < 0 || restored_absolute < 0 || ep < 0) return;

    GuestFdEvent event = {.flags = GUEST_EVENT_IN};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, restored_relative, event), 0);
    event.data = 1;
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, restored_absolute, event), 0);
    GuestFdEvent ready = {0};
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 0);

    // A far-off wall-clock deadline needs a short recheck in both the file and shared epoll.
    // A relative timer can wait straight through to its monotonic deadline.
    const GuestFdResource *absolute_file = guest_fd_get(table, restored_absolute);
    const GuestFdResource *relative_file = guest_fd_get(table, restored_relative);
    const GuestFdResource *epoll_file = guest_fd_get(table, ep);
    int64_t before = kernel_clock_monotonic_ns();
    int64_t absolute_wait = absolute_file->ops->next_deadline_ns(absolute_file->metadata, GUEST_EVENT_IN);
    int64_t epoll_wait = epoll_file->ops->next_deadline_ns(epoll_file->metadata, GUEST_EVENT_IN);
    int64_t relative_wait = relative_file->ops->next_deadline_ns(relative_file->metadata, GUEST_EVENT_IN);
    CHECK_EQ(absolute_file->ops->next_deadline_ns(absolute_file->metadata, GUEST_EVENT_RDNORM), -1);
    int64_t after = kernel_clock_monotonic_ns();
    CHECK(absolute_wait > before && absolute_wait <= after + second);
    CHECK(epoll_wait > before && epoll_wait <= after + second);
    CHECK(relative_wait > before + 30 * second);

    // Advance only the guest monotonic clock. Relative arms mature while the absolute arm waits.
    int64_t offset = kernel_clock_offset_ns();
    kernel_clock_set_offset_ns(offset + 120 * second);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 1);
    CHECK_EQ(ready.data, 0);
    uint64_t expirations = 0;
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, restored_relative), &expirations, sizeof(expirations), NULL), 8);
    CHECK_EQ(expirations, 1);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 0);

    // Switching the arm mode reports the old deadline in its original clock.
    KernelTimespec old[2] = {0};
    CHECK_EQ(kernel_timerfd_settime(table, relative, TIMER_ABSTIME, future, old), 0);
    CHECK_EQ(old[1].sec, 0);
    CHECK_EQ(old[1].nsec, 0);
    KernelTimespec past[2] = {{0, 0}, {wall - 1, 0}};
    CHECK_EQ(kernel_timerfd_settime(table, restored_relative, TIMER_ABSTIME, past, NULL), 0);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 1);
    CHECK_EQ(ready.data, 0);
    kernel_clock_set_offset_ns(offset);
}

static void check_timerfd_pending_expirations(GuestFdTable *table, KernelEpollRegistry *reg) {
    int one = (int)kernel_timerfd_create(table, KERNEL_CLOCK_MONOTONIC, KOPEN_NONBLOCK);
    int periodic = (int)kernel_timerfd_create(table, KERNEL_CLOCK_MONOTONIC, KOPEN_NONBLOCK);
    int ep = (int)kernel_epoll_create(reg, reg->files, 0);
    CHECK(one >= 0 && periodic >= 0 && ep >= 0);
    if (one < 0 || periodic < 0 || ep < 0) return;

    KernelTimespec delay[2] = {{0, 0}, {60, 0}};
    CHECK_EQ(kernel_timerfd_settime(table, one, 0, delay, NULL), 0);
    delay[0].sec = 600;
    CHECK_EQ(kernel_timerfd_settime(table, periodic, 0, delay, NULL), 0);
    GuestFdEvent interest = {.flags = GUEST_EVENT_IN, .data = 1};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, one, interest), 0);
    interest.data = 2;
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, periodic, interest), 0);

    int64_t offset = kernel_clock_offset_ns();
    kernel_clock_set_offset_ns(offset + INT64_C(1500000000000));
    KernelTimespec value[2] = {0};
    CHECK_EQ(kernel_timerfd_gettime(table, one, value), 0);
    CHECK_EQ(value[1].sec, 0);
    CHECK_EQ(value[1].nsec, 0);
    CHECK_EQ(kernel_timerfd_gettime(table, periodic, value), 0);
    CHECK_EQ(value[0].sec, 600);
    CHECK(value[1].sec >= 300 && value[1].sec <= 360);
    CHECK_EQ(kernel_timerfd_gettime(table, periodic, value), 0);
    CHECK(value[1].sec >= 300 && value[1].sec <= 360);

    GuestFdEvent ready[2] = {0};
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, ready, 2, 0), 2);
    CHECK_EQ(ready[0].data + ready[1].data, 3);
    int restored = copy_timerfd_from_snapshot(table, periodic, 3);
    CHECK(restored >= 0);
    uint64_t count = 0;
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, one), &count, sizeof(count), NULL), sizeof(count));
    CHECK_EQ(count, 1);
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, periodic), &count, sizeof(count), NULL), sizeof(count));
    CHECK_EQ(count, 3);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, ready, 2, 0), 0);
    if (restored >= 0) {
        CHECK_EQ(kernel_file_read(*guest_fd_get(table, restored), &count, sizeof(count), NULL), sizeof(count));
        CHECK_EQ(count, 3);
    }
    kernel_clock_set_offset_ns(offset);
}

static void check_timerfd_disarmed_interval(GuestFdTable *table) {
    int timer = (int)kernel_timerfd_create(table, KERNEL_CLOCK_MONOTONIC, KOPEN_NONBLOCK);
    CHECK(timer >= 0);
    if (timer < 0) return;

    KernelTimespec expired[2] = {{0, 0}, {0, 1}};
    KernelTimespec stopped[2] = {{7, 123}, {0, 0}};
    KernelTimespec current[2] = {0};
    CHECK_EQ(kernel_timerfd_settime(table, timer, TFD_TIMER_ABSTIME, expired, NULL), 0);
    CHECK_EQ(kernel_timerfd_gettime(table, timer, current), 0);
    CHECK_EQ(kernel_timerfd_settime(table, timer, 0, stopped, NULL), 0);

    uint64_t count = 0;
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, timer), &count, sizeof(count), NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_timerfd_gettime(table, timer, current), 0);
    CHECK_EQ(current[0].sec, 7);
    CHECK_EQ(current[0].nsec, 123);
    CHECK_EQ(current[1].sec, 0);
    CHECK_EQ(current[1].nsec, 0);

    KernelTimespec clear[2] = {0}, old[2] = {0};
    CHECK_EQ(kernel_timerfd_settime(table, timer, 0, clear, old), 0);
    CHECK_EQ(old[0].sec, 7);
    CHECK_EQ(old[0].nsec, 123);
    CHECK_EQ(old[1].sec, 0);
    CHECK_EQ(old[1].nsec, 0);
}

static void check_timerfd_cancellation(GuestFdTable *table, KernelEpollRegistry *reg, Instance *instance) {
    kernel_timerfd_monitor_realtime(instance);
    const int flags = TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET;
    int timer = (int)kernel_timerfd_create(table, KERNEL_CLOCK_REALTIME, KOPEN_NONBLOCK);
    int ordinary = (int)kernel_timerfd_create(table, KERNEL_CLOCK_REALTIME, KOPEN_NONBLOCK);
    int ep = (int)kernel_epoll_create(reg, reg->files, 0);
    CHECK(timer >= 0 && ordinary >= 0 && ep >= 0);
    if (timer < 0 || ordinary < 0 || ep < 0) return;
    int alias = guest_fd_dup(table, timer, 0, 0);
    CHECK(alias >= 0);
    if (alias < 0) return;

    int64_t wall = kernel_clock_realtime_ns() / INT64_C(1000000000);
    KernelTimespec future[2] = {{0, 0}, {wall + 60, 0}};
    CHECK_EQ(kernel_timerfd_settime(table, timer, flags, future, NULL), 0);
    CHECK_EQ(kernel_timerfd_settime(table, ordinary, TFD_TIMER_ABSTIME, future, NULL), 0);
    GuestFdEvent interest = {.flags = GUEST_EVENT_IN, .data = 1};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, timer, interest), 0);
    interest.data = 2;
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, ordinary, interest), 0);
    GuestFdEvent ready = {0};
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 0);

    kernel_timerfd_realtime_changed(instance);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 1);
    CHECK_EQ(ready.data, 1);
    int restored = copy_timerfd_from_snapshot(table, timer, 2);
    CHECK(restored >= 0);
    uint64_t count = 0;
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, alias), &count, sizeof(count), NULL), -LINUX_ECANCELED);
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, timer), &count, sizeof(count), NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, &ready, 1, 0), 0);
    if (restored >= 0) {
        CHECK_EQ(kernel_file_read(*guest_fd_get(table, restored), &count, sizeof(count), NULL), -LINUX_ECANCELED);
        CHECK_EQ(kernel_file_read(*guest_fd_get(table, restored), &count, sizeof(count), NULL), -LINUX_EAGAIN);
    }

    kernel_timerfd_realtime_changed(instance);
    KernelTimespec expired[2] = {{0, 0}, {wall - 1, 0}};
    // Rearming consumes the pending cancellation and still installs the new expiration.
    CHECK_EQ(kernel_timerfd_settime(table, timer, flags, expired, NULL), -LINUX_ECANCELED);
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, timer), &count, sizeof(count), NULL), sizeof(count));
    CHECK_EQ(count, 1);
}

typedef struct {
    GuestFdTable *table;
    int epfd;
    int unlocked, relocked;
} EpollRefreshClose;

static void close_epoll_during_refresh(void *context) {
    EpollRefreshClose *close = context;
    ++close->unlocked;
    CHECK_EQ(guest_fd_close(close->table, close->epfd), 0);
}

static void relock_after_refresh(void *context) {
    EpollRefreshClose *close = context;
    CHECK_EQ(close->unlocked, 1);
    ++close->relocked;
}

static void check_epoll_refresh_lifetime(GuestFdTable *table, KernelEpollRegistry *reg) {
    int watched = (int)kernel_eventfd_create(table, 1, GUEST_EVENT_NONBLOCK);
    int epfd = (int)kernel_epoll_create(reg, reg->files, 0);
    CHECK(watched >= 0 && epfd >= 0);
    if (watched < 0 || epfd < 0) return;
    GuestFdEvent interest = {.flags = GUEST_EVENT_IN, .data = 74};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, watched, interest), 0);
    // A watched host descriptor forces a refresh while the kernel eventfd is ready.
    int ends[2];
    CHECK_EQ(pipe(ends), 0);
    GuestFdResource reader;
    CHECK_EQ(host_file_open(ends[0], NULL, NULL, &reader), 0);
    int pipe_fd = guest_fd_add(table, reader, 0);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, pipe_fd,
                             (GuestFdEvent){.flags = GUEST_EVENT_IN}), 0);
    EpollRefreshClose closing = {.table = table, .epfd = epfd};
    reg->hooks = (KernelBlockHooks){.ctx = &closing, .unlock_before_sleep = close_epoll_during_refresh,
                                   .lock_after_sleep = relock_after_refresh};
    GuestFdEvent out = {0};
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, epfd, &out, 1, 0), 1);
    CHECK_EQ(closing.relocked, 1);
    CHECK_EQ(out.data, interest.data);
    CHECK(!guest_fd_get(table, epfd));
    CHECK_EQ(guest_fd_close(table, pipe_fd), 0);
    close(ends[1]);

    // ppoll looks up the descriptor again after refresh, unlike the pinned epoll_wait.
    epfd = (int)kernel_epoll_create(reg, reg->files, 0);
    CHECK(epfd >= 0);
    if (epfd >= 0) {
        closing = (EpollRefreshClose){.table = table, .epfd = epfd};
        GuestPollFd poll = {.fd = epfd, .events = GUEST_EVENT_IN};
        int64_t remaining = 0;
        CHECK_EQ(kernel_poll_fds(reg, reg->files, &poll, 1, &remaining), 1);
        CHECK_EQ(closing.relocked, 1);
        CHECK_EQ(poll.revents, 0x020); // POLLNVAL
    }
    CHECK_EQ(guest_fd_close(table, watched), 0);
    reg->hooks = (KernelBlockHooks){0};
}

static void check_epoll_exclusive_validation(KernelEpollRegistry *reg, int epfd, int fd) {
    const uint32_t epoll_exclusive = UINT32_C(1) << 28;
    const GuestFdEvent ordinary = {.flags = GUEST_EVENT_IN};
    GuestFdEvent exclusive = {.flags = GUEST_EVENT_IN | epoll_exclusive};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_MOD, fd, exclusive), -LINUX_EINVAL);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_MOD, fd, ordinary), -LINUX_ENOENT);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, fd, ordinary), 0);
    exclusive.flags |= GUEST_EVENT_ONESHOT;
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, fd, exclusive), -LINUX_EINVAL);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, fd, ordinary), -LINUX_EEXIST);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_DEL, fd, ordinary), 0);
}

static void check_epoll_regular_file(KernelEpollRegistry *reg, int epfd) {
    static KernelTmpFs fs;
    int error = kernel_tmpfs_init(&fs);
    CHECK_EQ(error, 0);
    if (error) return;

    KernelOpened file;
    const unsigned flags = KOPEN_CREAT | KOPEN_RDWR;
    error = kernel_tmpfs_ops.open(&fs, (KernelFsNode){0}, "plain", flags, 0600, NULL, &file);
    CHECK_EQ(error, 0);
    if (!error) {
        int fd = kernel_files_install(reg->files, &file, flags);
        CHECK(fd >= 0);
        if (fd >= 0) {
            GuestPollFd poll = {.fd = fd, .events = GUEST_EVENT_IN | GUEST_EVENT_OUT};
            int64_t remaining_ns = 0;
            CHECK_EQ(kernel_poll_fds(reg, reg->files, &poll, 1, &remaining_ns), 1);
            CHECK_EQ(poll.revents, poll.events);
            const GuestFdEvent ordinary = {.flags = GUEST_EVENT_IN};
            const GuestFdEvent invalid = {.flags = GUEST_EVENT_IN | GUEST_EVENT_ONESHOT | (UINT32_C(1) << 28)};
            CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, fd, invalid), -LINUX_EPERM);
            CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, fd, ordinary), -LINUX_EPERM);
            CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_MOD, fd, ordinary), -LINUX_EPERM);
            CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_DEL, fd, ordinary), -LINUX_EPERM);
            CHECK_EQ(guest_fd_close(reg->files, fd), 0);
        }
    }
    kernel_tmpfs_process_exit(&fs);
}

static void check_fifo_exclusive_source(KernelEpollRegistry *reg, Instance *instance) {
    GuestFdTable *table = reg->files;
    enum { EXCLUSIVE = 1u << 28 };
    int old = (int)kernel_epoll_create(reg, reg->files, 0);
    int current = (int)kernel_epoll_create(reg, reg->files, 0);
    CHECK(old >= 0 && current >= 0);
    int ends[2];
    CHECK_EQ(kernel_shared_pipe_create(instance, table, KOPEN_NONBLOCK, 1000, 1000, ends), 0);
    GuestFdEvent interest = {.flags = GUEST_EVENT_IN | EXCLUSIVE};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, old, GUEST_EVENT_ADD, ends[0], interest), 0);
    CHECK_EQ(guest_fd_close(table, ends[0]), 0);
    CHECK_EQ(guest_fd_close(table, ends[1]), 0);

    // The next pipe reuses the freed queue slot. Removing the old epoll's interest
    // must leave the new pipe's exclusive writer subscription linked.
    CHECK_EQ(kernel_shared_pipe_create(instance, table, KOPEN_NONBLOCK, 1000, 1000, ends), 0);
    GuestFdResource writer = *guest_fd_get(table, ends[1]);
    CHECK_EQ(writer.ops->pipe_capacity(writer.metadata, KERNEL_PIPE_BUF), KERNEL_PIPE_BUF);
    char page[KERNEL_PIPE_BUF] = {0};
    CHECK_EQ(kernel_file_write(writer, page, sizeof(page), NULL), sizeof(page));
    interest = (GuestFdEvent){.flags = GUEST_EVENT_OUT | GUEST_EVENT_EDGE | EXCLUSIVE, .data = 89};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, current, GUEST_EVENT_ADD, ends[1], interest), 0);
    CHECK_EQ(guest_fd_close(table, old), 0);
    GuestFdEvent observed = {0};
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, current, &observed, 1, 0), 0);
    CHECK_EQ(kernel_file_read(*guest_fd_get(table, ends[0]), page, sizeof(page), NULL), sizeof(page));
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, current, &observed, 1, 0), 1);
    CHECK_EQ(observed.flags, GUEST_EVENT_OUT);
    CHECK_EQ(observed.data, 89);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, current, &observed, 1, 0), 0);
    CHECK_EQ(guest_fd_close(table, current), 0);
    CHECK_EQ(guest_fd_close(table, ends[0]), 0);
    CHECK_EQ(guest_fd_close(table, ends[1]), 0);
}

static void check_epoll_queue_lifetime(void) {
    KernelInstanceShared *shared = test_instance_map();
    if (!shared) return;
    static GuestFdTable table;
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    kernel_host_ready_set_poll(&local.host_ready, host_events_poll_ready);
    local.processes.self = 1;
    KernelProcess process = {.pid = 1, .instance = &local.instance};
    KernelTask task = {.process = &process};
    KernelTask *previous = kernel_current;
    kernel_current = &task;

    guest_fd_table_init(&table);
    KernelEpollRegistry reg;
    kernel_epoll_registry_init(&reg, &table, (KernelBlockHooks){0},
                               (KernelHostPollOps){.can_epoll = can_epoll});
    int target = (int)kernel_eventfd_create(&table, 1, GUEST_EVENT_NONBLOCK);
    int ep = (int)kernel_epoll_create(&reg, reg.files, 0);
    int pipe[2];
    CHECK_EQ(kernel_pipe_create(&table, KOPEN_NONBLOCK, pipe), 0);
    CHECK(target >= 0 && ep >= 0);
    check_epoll_exclusive_validation(&reg, ep, target);
    check_epoll_regular_file(&reg, ep);
    check_fifo_exclusive_source(&reg, &local.instance);
    GuestFdEvent interest = {.flags = GUEST_EVENT_IN, .data = 63};
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, ep, GUEST_EVENT_ADD, target, interest), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, ep, GUEST_EVENT_ADD, pipe[0], interest), 0);

    const GuestFdResource *resource = guest_fd_get(&table, ep);
    KernelObjectId id = {0};
    CHECK(kernel_event_file_id(resource, &id));
    uint32_t event_slot = kernel_object_slot(&local.objects, id);
    CHECK(event_slot > 0 && event_slot <= KERNEL_EVENTS);
    KernelEventRecord *record = event_slot && event_slot <= KERNEL_EVENTS
                                    ? &shared->events.records[event_slot - 1] : NULL;
    CHECK(record && kernel_object_same(record->id, id));
    KernelUnixCredentials credentials = {.pid = 1};
    const KernelUnixSendIdentity identity = {.sender = credentials};
    KernelUnix *unix_view = local.instance.unix_sockets;
    uint32_t pair[2], wait;
    CHECK_EQ(kernel_unix_pair(unix_view, KERNEL_UNIX_SEQPACKET, &credentials, pair), 0);
    KernelFileRight right = {.kind = KERNEL_FILE_RIGHT_EVENT, .description = id};
    char byte = 'e';
    const KernelUnixIovec data = {&byte, 1};

    // A native fork inherits the sender's local-only watch. Removing it from the
    // parent is insufficient until its prospective child reference also goes away.
    CHECK_EQ(resource->ops->fork_prepare(resource->metadata, 2, 0), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, ep, GUEST_EVENT_DEL, pipe[0], interest), 0);
    CHECK_EQ(kernel_unix_send(unix_view, pair[0], NULL, &data, 1, 1, &right, 1, &identity, 1024, &wait),
             -LINUX_EOPNOTSUPP);
    CHECK_EQ(resource->ops->fork_prepare(resource->metadata, 2, 1), 0);
    CHECK_EQ(kernel_unix_send(unix_view, pair[0], NULL, &data, 1, 1, &right, 1, &identity, 1024, &wait), 1);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, ep, GUEST_EVENT_ADD, pipe[0], interest), -LINUX_EOPNOTSUPP);
    kernel_unix_drop(unix_view, pair[1], 1);
    kernel_unix_drop(unix_view, pair[0], 1);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, ep, GUEST_EVENT_ADD, pipe[0], interest), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, ep, GUEST_EVENT_DEL, pipe[0], interest), 0);

    CHECK_EQ(kernel_unix_pair(unix_view, KERNEL_UNIX_SEQPACKET, &credentials, pair), 0);
    CHECK_EQ(kernel_unix_send(unix_view, pair[0], NULL, &data, 1, 1, &right, 1, &identity, 1024, &wait), 1);
    uint32_t watch = record ? record->watch_head : 0;
    CHECK(watch != 0);
    CHECK_EQ(guest_fd_close(&table, ep), 0);
    CHECK(kernel_object_live(&local.objects, id));
    CHECK(record && record->watch_head == watch);
    kernel_unix_drop(unix_view, pair[1], 1);
    CHECK(!kernel_object_live(&local.objects, id));
    CHECK(record && record->watch_head == 0);
    CHECK_EQ(shared->events.watches_free, watch);
    CHECK_EQ(kernel_unix_count(unix_view), 1);
    kernel_unix_drop(unix_view, pair[0], 1);
    check_timerfd_clocks(&table, &reg);
    check_timerfd_pending_expirations(&table, &reg);
    check_timerfd_disarmed_interval(&table);
    check_timerfd_cancellation(&table, &reg, &local.instance);
    check_epoll_refresh_lifetime(&table, &reg);
    guest_fd_table_close_all(&table);
    kernel_current = previous;
    kernel_local_instance_destroy(&local);
    test_instance_unmap(shared);
}

typedef struct {
    KernelEpollRegistry *reg;
    KernelLocalInstance *instance;
    int epfd, efd;
} ForkWaitTest;

// A host fork while the epoll sleeps: the child, whose only thread the forking one is, lets go of
// what the sleep held (kernel_epoll_forked) and of the parent's wake-ups (kernel_local_instance_forked),
// and changes the epoll; the parent's wait still ends when the counter becomes readable.
static void fork_after_epoll_subscribe(void *context) {
    const ForkWaitTest *test = context;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        kernel_local_instance_forked(test->instance);
        kernel_epoll_forked(test->reg);
        CHECK_EQ(kernel_epoll_ctl(test->reg, test->reg->files, test->epfd, GUEST_EVENT_MOD, test->efd,
                                  (GuestFdEvent){.flags = GUEST_EVENT_IN}), 0);
        _exit(check_result());
    }
    if (child > 0) {
        int status = 0;
        CHECK_EQ(waitpid(child, &status, 0), child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    CHECK_EQ(add(1, test->efd), 8);
}

static void check_fork_waiters(KernelEpollRegistry *reg, KernelLocalInstance *instance, int epfd, int efd) {
    ForkWaitTest test = {.reg = reg, .instance = instance, .epfd = epfd, .efd = efd};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_ADD, efd, (GuestFdEvent){.flags = GUEST_EVENT_IN}), 0);
    reg->hooks = (KernelBlockHooks){.unlock_before_sleep = fork_after_epoll_subscribe, .ctx = &test};
    GuestFdEvent event;
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, epfd, &event, 1, kernel_clock_monotonic_ns() + INT64_C(2000000000)), 1);
    reg->hooks = (KernelBlockHooks){0};
    uint64_t value;
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), sizeof(value));
    CHECK_EQ(value, 1);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, epfd, GUEST_EVENT_DEL, efd, (GuestFdEvent){0}), 0);
}

// Many watches on one epoll: one is found, changed and taken off wherever it stands, watched and idle
// ones alike, two descriptors of one file apart, and a short wait reports each ready one in turn.
static void check_many_watches(KernelEpollRegistry *reg) {
    enum { COUNT = 24 };
    int fds[COUNT], ep = (int)kernel_epoll_create(reg, reg->files, 0);
    GuestFdEvent out[COUNT];
    for (int i = 0; i < COUNT; ++i) {
        fds[i] = (int)kernel_eventfd_create(reg->files, 0, GUEST_EVENT_NONBLOCK);
        GuestFdEvent event = {.flags = GUEST_EVENT_IN, .data = (uint64_t)i};
        CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, fds[i], event), 0);
    }
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, out, COUNT, 0), 0); // all of them idle now
    int twin = guest_fd_dup(reg->files, fds[5], 0, 0);
    GuestFdEvent event = {.flags = GUEST_EVENT_IN, .data = 500};
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_MOD, twin, event), -LINUX_ENOENT);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, twin, event), 0);
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_ADD, twin, event), -LINUX_EEXIST);
    // From the idle list: the first added, one in the middle and the last; and one changed.
    const int gone[] = {0, 11, COUNT - 1};
    for (int i = 0; i < 3; ++i) {
        CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_DEL, fds[gone[i]], event), 0);
        CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_DEL, fds[gone[i]], event), -LINUX_ENOENT);
    }
    event.data = 700;
    CHECK_EQ(kernel_epoll_ctl(reg, reg->files, ep, GUEST_EVENT_MOD, fds[7], event), 0);
    for (int i = 0; i < COUNT; ++i) CHECK_EQ(add(1, fds[i]), 8);
    // COUNT - 3 and the twin are ready; five at a time, none is seen again before the others.
    uint64_t seen[COUNT];
    int total = 0;
    while (total < 20) {
        int got = (int)kernel_epoll_wait(reg, reg->files, ep, out, 5, 0);
        CHECK_EQ(got, 5);
        for (int i = 0; i < got; ++i) {
            for (int j = 0; j < total; ++j) CHECK(seen[j] != out[i].data);
            seen[total++] = out[i].data;
        }
    }
    int count = (int)kernel_epoll_wait(reg, reg->files, ep, out, COUNT, 0), changed = 0, twins = 0;
    CHECK_EQ(count, COUNT - 3 + 1);
    for (int i = 0; i < count; ++i) {
        CHECK(out[i].data != 0 && out[i].data != 11 && out[i].data != COUNT - 1 && out[i].data != 7);
        changed += out[i].data == 700;
        twins += out[i].data == 500;
    }
    CHECK_EQ(changed, 1);
    CHECK_EQ(twins, 1);
    CHECK_EQ(guest_fd_close(reg->files, twin), 0);
    for (int i = 0; i < COUNT; ++i) CHECK_EQ(guest_fd_close(reg->files, fds[i]), 0);
    CHECK_EQ(kernel_epoll_wait(reg, reg->files, ep, out, COUNT, 0), 0);
    CHECK_EQ(guest_fd_close(reg->files, ep), 0);
}

int main(void) {
    static TestInstance instance;
    test_instance_start(&instance, 1);
    guest_fd_table_init(&files);
    KernelEpollRegistry reg;
    kernel_epoll_registry_init(&reg, &files, (KernelBlockHooks){0},
                               (KernelHostPollOps){.is_host_socket = no_host_socket, .poll_other = no_other,
                                                   .poll_socket_now = no_poll, .can_epoll = can_epoll});

    int efd = (int)kernel_eventfd_create(&files, 0, GUEST_EVENT_NONBLOCK);
    int epfd = (int)kernel_epoll_create(&reg, reg.files, 0);
    CHECK(efd >= 0 && epfd >= 0);
    check_epoll_exclusive_validation(&reg, epfd, efd);
    check_fork_waiters(&reg, &instance.local, epfd, efd);
    check_alarm_timerfds(&files);
    check_many_watches(&reg);

    uint64_t value = 0;
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), -LINUX_EAGAIN);
    CHECK_EQ(add(2, efd), 8);
    CHECK_EQ(add(3, efd), 8);
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), 8);
    CHECK_EQ(value, 5);
    // Writes take one value. A read can supply a larger buffer.
    CHECK_EQ(kernel_file_read(at(efd), &value, 4, NULL), -LINUX_EINVAL);
    uint64_t oversized[2] = {1, UINT64_MAX};
    CHECK_EQ(kernel_file_write(at(efd), oversized, sizeof(oversized), NULL), -LINUX_EINVAL);
    CHECK_EQ(kernel_file_read(at(efd), oversized, sizeof(oversized), NULL), -LINUX_EAGAIN);
    CHECK_EQ(add(7, efd), 8);
    CHECK_EQ(kernel_file_read(at(efd), oversized, sizeof(oversized), NULL), 8);
    CHECK_EQ(oversized[0], 7);
    CHECK_EQ(oversized[1], UINT64_MAX);

    GuestFdEvent ev = {.flags = GUEST_EVENT_IN | GUEST_EVENT_EDGE, .data = 42};
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, epfd, GUEST_EVENT_ADD, efd, ev), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, epfd, GUEST_EVENT_ADD, efd, ev), -LINUX_EEXIST);

    GuestFdEvent out[4];
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, 0), 0);

    // A write from another thread wakes a blocking wait.
    pthread_t thread;
    pthread_create(&thread, NULL, add_later, (void *)(intptr_t)efd);
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, kernel_clock_monotonic_ns() + INT64_C(2000000000)), 1);
    CHECK_EQ(out[0].data, 42);
    CHECK(out[0].flags & GUEST_EVENT_IN);
    pthread_join(thread, NULL);

    // Edge-triggered: no new edge, no event, even though the counter is still readable.
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, 0), 0);
    CHECK_EQ(add(1, efd), 8);
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, 0), 1);

    // Level-triggered after MOD: reported until drained.
    ev.flags = GUEST_EVENT_IN;
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, epfd, GUEST_EVENT_MOD, efd, ev), 0);
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, 0), 1);
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, 0), 1);
    CHECK_EQ(kernel_file_read(at(efd), &value, sizeof(value), NULL), 8);
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, 0), 0);

    // A timeout is honoured.
    int64_t start = kernel_clock_monotonic_ns();
    CHECK_EQ(kernel_epoll_wait(&reg, reg.files, epfd, out, 4, start + INT64_C(30000000)), 0);
    CHECK(kernel_clock_monotonic_ns() - start >= 30 * INT64_C(1000000));

    // Closing a watched descriptor removes it from the interest list.
    CHECK_EQ(guest_fd_close(&files, efd), 0);
    CHECK_EQ(kernel_epoll_ctl(&reg, reg.files, epfd, GUEST_EVENT_DEL, efd, ev), -LINUX_EBADF);

    // poll() on a pipe reports readiness of each end.
    int fds[2];
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK, fds), 0);
    GuestPollFd pfd[2] = {{.fd = fds[0], .events = GUEST_EVENT_IN}, {.fd = fds[1], .events = GUEST_EVENT_OUT}};
    int64_t remaining = 0;
    CHECK_EQ(kernel_poll_fds(&reg, reg.files, pfd, 2, &remaining), 1);
    CHECK_EQ(pfd[0].revents, 0);
    CHECK_EQ(pfd[1].revents, GUEST_EVENT_OUT);
    check_poll_normal_interest();
    guest_fd_table_close_all(&files);
    check_epoll_queue_lifetime();
    return check_result();
}

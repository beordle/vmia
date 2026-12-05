#include "fd_events.h"
#include "host_file.h"
#include "serial.h"
#include "win_hal.h"
#include "core/event/epoll.h"
#include "core/event/host_ready.h"
#include "core/event/pipe.h"
#include "core/net/socket.h"

// The locks windows_events_init releases around a wait: the ARM64 worker's own process lock, until
// it takes the dispatcher's KernelLocks (refactor/02-context.md, 2.8).
typedef struct {
    SRWLOCK *fd_lock;
    SRWLOCK *memory_lock;
} LegacyLocks;

static LegacyLocks legacy_locks;
static KernelEpollRegistry win_epoll;

struct KernelEpollRegistry *windows_events_registry(void) { return &win_epoll; }

uint32_t windows_events_poll_ready(uintptr_t handle, unsigned kind) {
    if (kind == KERNEL_HOST_READY_SERIAL) return windows_serial_ready((HANDLE)handle);
    if (kind == KERNEL_HOST_READY_FILE || kind == KERNEL_HOST_READY_PIPE_WRITER)
        return guest_poll_with_normal(windows_pipe_ready((HANDLE)handle, kind == KERNEL_HOST_READY_PIPE_WRITER));
    WSAPOLLFD entry = {.fd = (SOCKET)handle, .events = POLLIN | POLLOUT};
    int result = WSAPoll(&entry, 1, 0);
    if (result <= 0) return result < 0 ? GUEST_EVENT_ERR : 0;
    uint32_t ready = 0;
    if (entry.revents & POLLIN) ready |= GUEST_EVENT_IN;
    if (entry.revents & POLLOUT) ready |= GUEST_EVENT_OUT;
    if (entry.revents & POLLPRI) ready |= 0x002u;
    if (entry.revents & (POLLERR | POLLNVAL)) ready |= GUEST_EVENT_ERR;
    if (entry.revents & POLLHUP) ready |= GUEST_EVENT_HUP | GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (kind == KERNEL_HOST_READY_STREAM && (ready & GUEST_EVENT_IN) && !(ready & GUEST_EVENT_ERR)) {
        char byte;
        if (recv(entry.fd, &byte, 1, MSG_PEEK) == 0) ready |= GUEST_EVENT_RDHUP;
    }
    return guest_poll_with_normal(ready);
}

static void legacy_unlock(void *ctx) {
    LegacyLocks *l = ctx;
    if (l->fd_lock) ReleaseSRWLockExclusive(l->fd_lock);
    if (l->memory_lock) ReleaseSRWLockShared(l->memory_lock);
}

static void legacy_lock(void *ctx) {
    LegacyLocks *l = ctx;
    if (l->memory_lock) AcquireSRWLockShared(l->memory_lock);
    if (l->fd_lock) AcquireSRWLockExclusive(l->fd_lock);
}

static int win_is_host_socket(GuestFdResource resource, uintptr_t *out_sock) {
    if (!guest_socket_resource(resource)) return 0;
    if (out_sock) *out_sock = guest_socket_handle(resource);
    return 1;
}

static uint32_t win_poll_socket_now(GuestFdResource resource, uint32_t requested) {
    return guest_socket_poll(resource, requested);
}

static int win_poll_other(GuestFdResource resource, uint32_t requested, uint32_t *out_mask) {
    (void)requested;
    *out_mask = resource.ops && resource.ops->poll_mask ? guest_poll_with_normal(resource.ops->poll_mask(resource.metadata))
                                                         : GUEST_EVENT_DEFAULT_POLL;
    return 1;
}

static int win_can_epoll(GuestFdResource resource) {
    if (guest_socket_resource(resource) || windows_file_is_serial(&resource)) return 1;
    HANDLE handle = windows_file_handle(&resource);
    return handle && GetFileType(handle) == FILE_TYPE_PIPE;
}

static void on_file_destroy_cb(const GuestFileDescription *file) {
    kernel_epoll_on_file_destroy(&win_epoll, file);
}

void windows_events_init_hooks(GuestFdTable *files, KernelBlockHooks hooks) {
    KernelHostPollOps host_poll = {
        .is_host_socket = win_is_host_socket,
        .poll_other = win_poll_other,
        .poll_socket_now = win_poll_socket_now,
        .can_epoll = win_can_epoll,
    };
    kernel_epoll_registry_init(&win_epoll, files, hooks, host_poll);
    files->on_file_destroy = on_file_destroy_cb;
}

void windows_events_init(GuestFdTable *files, SRWLOCK *fd_lock, SRWLOCK *memory_lock) {
    legacy_locks = (LegacyLocks){.fd_lock = fd_lock, .memory_lock = memory_lock};
    KernelBlockHooks hooks = {
        .unlock_before_sleep = legacy_unlock,
        .lock_after_sleep = legacy_lock,
        .ctx = &legacy_locks,
    };
    windows_events_init_hooks(files, hooks);
}

void windows_events_notify(void) {
    // WaiterQueue notifications happen directly at the source object (Level 7).
}

static int64_t ev_create(unsigned flags) {
    return kernel_epoll_create(&win_epoll, flags);
}

static int64_t ev_counter(uint32_t initial, unsigned flags) {
    return kernel_eventfd_create(win_epoll.files, initial, flags);
}

static int64_t ev_control(int epfd, int op, int fd, GuestFdEvent event) {
    return kernel_epoll_ctl(&win_epoll, epfd, op, fd, event);
}

static int64_t ev_wait(int epfd, GuestFdEvent *events, size_t capacity, int64_t deadline_ns) {
    return kernel_epoll_wait(&win_epoll, epfd, events, capacity, deadline_ns);
}

static int64_t ev_poll(GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return kernel_poll_fds(&win_epoll, fds, count, remaining_ns);
}

const GuestFdEventOps windows_fd_events = {
    .create  = ev_create,
    .counter = ev_counter,
    .control = ev_control,
    .wait    = ev_wait,
    .poll    = ev_poll,
};

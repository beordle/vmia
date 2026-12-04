#include "fd_events.h"
#include "rootfs.h"
#include "win_hal.h"
#include "../core/epoll.h"
#include "../core/pipe.h"
#include "../core/socket.h"

typedef struct {
    SRWLOCK *fd_lock;
    SRWLOCK *memory_lock;
} LegacyLocks;

static LegacyLocks legacy_locks;
static KernelEpollRegistry win_epoll;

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

static short win_socket_connect_wait(GuestFdResource resource, int *timeout_ms) {
    short events = guest_socket_connect_events(resource);
    if (events) {
        int timeout = guest_socket_connect_timeout(resource);
        if (*timeout_ms < 0 || timeout < *timeout_ms) *timeout_ms = timeout;
    }
    return events;
}

static int win_poll_other(GuestFdResource resource, uint32_t requested, uint32_t *out_mask) {
    if (windows_rootfs_is_file(resource)) {
        *out_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT;
        return 1;
    }
    HANDLE h = (HANDLE)resource.handle;
    DWORD type = GetFileType(h);
    if (type == FILE_TYPE_PIPE) {
        DWORD avail = 0;
        if (PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL))
            *out_mask = avail ? GUEST_EVENT_IN : 0;
        else {
            DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) *out_mask = GUEST_EVENT_OUT;
            else if (err == ERROR_BROKEN_PIPE) *out_mask = GUEST_EVENT_HUP;
            else *out_mask = GUEST_EVENT_ERR;
        }
        (void)requested;
        return 1;
    }
    *out_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT;
    return 1;
}

static int win_can_epoll(GuestFdResource resource) {
    if (guest_socket_resource(resource)) return 1;
    return !windows_rootfs_is_file(resource) && GetFileType((HANDLE)resource.handle) == FILE_TYPE_PIPE;
}

static void on_file_destroy_cb(const GuestFileDescription *file) {
    kernel_epoll_on_file_destroy(&win_epoll, file);
}

void windows_events_init_hooks(GuestFdTable *files, KernelBlockHooks hooks) {
    KernelHostPollOps host_poll = {
        .is_host_socket = win_is_host_socket,
        .poll_other = win_poll_other,
        .poll_socket_now = win_poll_socket_now,
        .socket_connect_wait = win_socket_connect_wait,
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

int windows_events_is_virtual(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_KERNEL;
}

int64_t windows_events_io(GuestFdResource resource, GuestAddress address, size_t size,
                          int writing, const GuestMemory *memory) {
    return windows_kernel_fd_rw(memory, resource, address, size, writing, &win_epoll.hooks);
}

int64_t windows_events_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    return windows_kernel_fd_fcntl(resource, command, value);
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

static int64_t ev_wait(int epfd, GuestFdEvent *events, size_t capacity, int timeout_ms) {
    return kernel_epoll_wait(&win_epoll, epfd, events, capacity, timeout_ms);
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

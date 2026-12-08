// poll, select, epoll and eventfd on the WebAssembly host (GuestFdEventOps): core's, on the
// instance's kernel files. The host has no files of its own to watch: every guest file is core's.

#include "host/wasm/events.h"
#include "core/event/epoll.h"

static KernelEpollRegistry registry;

static int64_t ev_create(GuestFdTable *files, unsigned flags) { return kernel_epoll_create(&registry, files, flags); }

static int64_t ev_counter(GuestFdTable *files, uint32_t initial, unsigned flags) {
    return kernel_eventfd_create(files, initial, flags);
}

static int64_t ev_control(GuestFdTable *files, int epfd, int op, int fd, GuestFdEvent event) {
    return kernel_epoll_ctl(&registry, files, epfd, op, fd, event);
}

static int64_t ev_wait(GuestFdTable *files, int epfd, GuestFdEvent *events, size_t capacity, int64_t deadline_ns) {
    return kernel_epoll_wait(&registry, files, epfd, events, capacity, deadline_ns);
}

static int64_t ev_poll(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return kernel_poll_fds(&registry, files, fds, count, remaining_ns);
}

const GuestFdEventOps wasm_fd_events = {
    .create = ev_create, .counter = ev_counter, .control = ev_control, .wait = ev_wait, .poll = ev_poll,
};

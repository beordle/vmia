// poll, select, epoll and eventfd on the WebAssembly host (GuestFdEventOps): core's, on the
// instance's kernel files. The host has no files of its own to watch: every guest file is core's,
// but for the streams of a Wisp relay under a socket (host/wasm/host_net.c), which a wait names as
// natives of its park, and which the worker looks at between steps (wasm_net_look).

#include "host/nommu/events.h"
#include "core/event/epoll.h"
#include "core/net/socket.h"

// A wait never sleeps on this host: M:1 parks it (core/event/park.h). Having one makes poll and
// epoll name the sockets they wait on, rather than look again every few milliseconds.
static void wait_native(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    (void)waits, (void)count, (void)blocker, (void)deadline_ns;
}

// A socket says itself when it is ready (core/net/socket.c): a relay's stream by the embedder's
// state, a connection through the relay not before it is made.
static int poll_other(GuestFdResource resource, uint32_t requested, uint32_t *out) {
    if (!guest_socket_resource(resource)) return 0; // core's: always ready
    *out = guest_socket_poll(resource, requested);
    return 1;
}

static int can_epoll(GuestFdResource resource) { return guest_socket_resource(resource); }

static KernelEpollRegistry registry = {
    .host_poll = {.poll_other = poll_other, .can_epoll = can_epoll, .wait_native = wait_native}};

static KernelEpollRegistry *reg_of(GuestFdTable *files) {
    return files && files->epolls ? files->epolls : &registry;
}

void wasm_events_registry_init(KernelEpollRegistry *reg, GuestFdTable *files) {
    KernelBlockHooks hooks = {0};
    kernel_epoll_registry_init(reg, files, hooks, registry.host_poll);
    if (files) files->epolls = reg;
}

static int64_t ev_create(GuestFdTable *files, unsigned flags) { return kernel_epoll_create(reg_of(files), files, flags); }

static int64_t ev_counter(GuestFdTable *files, uint32_t initial, unsigned flags) {
    return kernel_eventfd_create(files, initial, flags);
}

static int64_t ev_control(GuestFdTable *files, int epfd, int op, int fd, GuestFdEvent event) {
    return kernel_epoll_ctl(reg_of(files), files, epfd, op, fd, event);
}

static int64_t ev_wait(GuestFdTable *files, int epfd, GuestFdEvent *events, size_t capacity, int64_t deadline_ns) {
    return kernel_epoll_wait(reg_of(files), files, epfd, events, capacity, deadline_ns);
}

static int64_t ev_wait_gen(GuestFdTable *files, int epfd, GuestFdEvent *events, size_t capacity, int64_t deadline_ns,
                           const uint32_t *wake_gen, uint32_t seen_gen) {
    return kernel_epoll_wait_gen(reg_of(files), files, epfd, events, capacity, deadline_ns, wake_gen, seen_gen);
}

static void ev_wake(GuestFdTable *files, int epfd) { kernel_epoll_wake(reg_of(files), files, epfd); }

static int64_t ev_poll(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return kernel_poll_fds(reg_of(files), files, fds, count, remaining_ns);
}

const GuestFdEventOps wasm_fd_events = {
    .create = ev_create, .counter = ev_counter, .control = ev_control, .wait = ev_wait,
    .wait_gen = ev_wait_gen, .wake = ev_wake, .poll = ev_poll,
};

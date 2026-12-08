// Events of a POSIX host's open files (host_events.h).

#include "host_events.h"
#include "host_file.h"
#include "poll_wait.h"
#include "host/posix/errno_map.h"
#include "core/net/host_net.h"
#include "core/net/socket.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    // The poll bits POSIX hosts share with Linux.
    POLL_SHARED = GUEST_EVENT_IN | 0x002 /* PRI */ | GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP,
};
_Static_assert(POLLIN == GUEST_EVENT_IN && POLLPRI == 0x002 && POLLOUT == GUEST_EVENT_OUT && POLLERR == GUEST_EVENT_ERR &&
                   POLLHUP == GUEST_EVENT_HUP,
               "poll bits");

static KernelEpollRegistry registry;
static int (*file_fd)(const GuestFdResource *);

static short native_poll_events(uint32_t requested) {
    short events = (short)(requested & POLL_SHARED);
    if (requested & GUEST_EVENT_RDNORM) events |= POLLRDNORM;
    if (requested & GUEST_EVENT_WRNORM) events |= POLLWRNORM;
    return events;
}

#ifdef __APPLE__
static uint32_t darwin_pipe_hangup(int fd, uint32_t ready) {
    // Darwin reports a pipe's EOF as readable with a priority event, even when it is empty.
    if (ready & GUEST_EVENT_HUP) {
        struct stat status;
        if (!fstat(fd, &status) && S_ISFIFO(status.st_mode)) {
            int flags = fcntl(fd, F_GETFL);
            if (flags >= 0 && (flags & O_ACCMODE) == O_WRONLY)
                return GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR;
            int bytes = 0;
            if (!ioctl(fd, FIONREAD, &bytes))
                return GUEST_EVENT_HUP | (bytes > 0 ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0);
        }
    }
    return ready;
}
#endif

static uint32_t poll_mask(int fd, short revents) {
    uint32_t ready = (uint32_t)revents & POLL_SHARED;
    if (revents & POLLRDNORM) ready |= GUEST_EVENT_RDNORM;
    if (revents & POLLWRNORM) ready |= GUEST_EVENT_WRNORM;
#ifdef __APPLE__
    ready = darwin_pipe_hangup(fd, ready);
#else
    (void)fd;
#endif
    return ready;
}

uint32_t host_events_poll_ready(uintptr_t handle, unsigned kind) {
    (void)kind;
    struct pollfd entry = {.fd = (int)handle, .events = native_poll_events(GUEST_EVENT_DEFAULT_POLL | GUEST_EVENT_PRI)};
#ifdef POLLRDHUP
    entry.events |= POLLRDHUP;
#endif
    if (poll(&entry, 1, 0) <= 0) return 0;
    uint32_t ready = poll_mask(entry.fd, entry.revents);
    if (entry.revents & POLLNVAL) ready |= GUEST_EVENT_ERR;
#ifdef POLLRDHUP
    if (entry.revents & POLLRDHUP) ready |= GUEST_EVENT_RDHUP;
#endif
    return ready;
}

// ---- What core/event/epoll.c asks of host files (KernelHostPollOps) -----------------------------------

// The host descriptor behind a host file or a guest socket (core/net/socket.h); -1 for anything else.
static int host_fd(const GuestFdResource *resource) {
    if (guest_socket_resource(*resource)) return (int)guest_socket_handle(*resource);
    return file_fd(resource);
}

static int poll_other(GuestFdResource resource, uint32_t requested, uint32_t *out) {
    // A socket says itself when it is ready: a proxied connection is not until the proxy answered.
    if (guest_socket_resource(resource)) {
        *out = guest_socket_poll(resource, requested);
        return 1;
    }
    int fd = file_fd(&resource);
    if (fd < 0) return 0; // not a host file: core/ takes it as always ready
    struct pollfd entry = {.fd = fd, .events = native_poll_events(requested)};
    *out = poll(&entry, 1, 0) > 0 ? poll_mask(fd, entry.revents) : 0;
    return 1;
}

static void poll_batch(KernelHostPollSample *samples, size_t count) {
    struct pollfd local[64];
    struct pollfd *entries = count <= sizeof(local) / sizeof(*local) ? local : calloc(count, sizeof(*entries));
    if (!entries) return;
    size_t native = 0;
    for (size_t i = 0; i < count; ++i) {
        GuestFdResource *resource = &samples[i].resource;
        int fd = -1;
        short events = native_poll_events(samples[i].events);
        if (guest_socket_is_local(*resource)) {
            fd = (int)guest_socket_handle(*resource);
            uint32_t interest = guest_socket_wait_events(*resource, samples[i].events, NULL);
            events = (short)(interest & (POLLIN | POLLOUT)) | (interest & GUEST_EVENT_RDHUP ? POLLIN : 0);
        } else if (resource->kind != GUEST_FILE_KERNEL && !guest_socket_resource(*resource)) {
            fd = file_fd(resource);
        }
        entries[i] = (struct pollfd){.fd = fd, .events = events};
        if (fd >= 0) ++native;
    }
    if (native && poll(entries, (nfds_t)count, 0) >= 0) {
        for (size_t i = 0; i < count; ++i) {
            if (entries[i].fd < 0) continue;
            if (guest_socket_is_local(samples[i].resource))
                samples[i].ready = guest_socket_poll_local_result(
                    samples[i].resource, samples[i].events,
                    ((uint32_t)entries[i].revents & POLL_SHARED) | (entries[i].revents & POLLNVAL ? KERNEL_NET_POLL_NVAL : 0));
            else samples[i].ready = poll_mask(entries[i].fd, entries[i].revents);
        }
    }
    if (entries != local) free(entries);
}

// Linux's epoll refuses regular files and directories (EPERM): they are always ready.
static int can_epoll(GuestFdResource resource) {
    if (guest_socket_resource(resource)) return 1;
    int fd = file_fd(&resource);
    struct stat status;
    return fd >= 0 && !fstat(fd, &status) && !S_ISREG(status.st_mode) && !S_ISDIR(status.st_mode);
}

// KernelHostPollOps.wait_native.
static void wait_native(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
#ifdef __APPLE__
    if (!count) {
        kernel_blocker_wait_interruptible(blocker, deadline_ns);
        return;
    }
#endif
    struct pollfd local[33];
    struct pollfd *entries = count < 33 ? local : malloc((count + 1) * sizeof(*entries));
    if (entries)
        for (size_t i = 0; i < count; ++i)
            entries[i + 1] = (struct pollfd){.fd = host_fd(&waits[i].resource),
                                             .events = native_poll_events(waits[i].events)};
    if (host_posix_poll_wait(entries, (nfds_t)count + 1, blocker, deadline_ns)) {
        for (size_t i = 0; i < count; ++i) {
            const struct pollfd *entry = &entries[i + 1];
            GuestFdResource resource = waits[i].resource;
            if (entry->fd < 0) continue;
            short direct = POLLIN | POLLOUT;
            if (guest_socket_resource(resource)) {
                if (!guest_socket_is_local(resource)) continue;
                // A writable socket may need to finish a pending connect.
                direct = POLLIN;
            }
            // Aliases, EOF and errors go through the full readiness query.
            if (!(waits[i].events & (GUEST_EVENT_RDNORM | GUEST_EVENT_WRNORM)) && !(entry->revents & ~direct))
                waits[i].ready = (uint32_t)entry->revents;
        }
    }
    if (entries != local) free(entries);
}

// ---- GuestFdEventOps ----------------------------------------------------------------------------

static void on_file_destroy(const GuestFileDescription *file) { kernel_epoll_on_file_destroy(&registry, file); }

// The calling process's descriptors are `files`; the registry is the host process's.
static int64_t create(GuestFdTable *files, unsigned flags) { return kernel_epoll_create(&registry, files, flags); }

static int64_t counter(GuestFdTable *files, uint32_t initial, unsigned flags) {
    return kernel_eventfd_create(files, initial, flags);
}

static int64_t control(GuestFdTable *files, int epfd, int operation, int fd, GuestFdEvent event) {
    return kernel_epoll_ctl(&registry, files, epfd, operation, fd, event);
}

static int64_t wait_events(GuestFdTable *files, int epfd, GuestFdEvent *events, size_t capacity, int64_t deadline_ns) {
    return kernel_epoll_wait(&registry, files, epfd, events, capacity, deadline_ns);
}

static int64_t poll_files(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return kernel_poll_fds(&registry, files, fds, count, remaining_ns);
}

const GuestFdEventOps host_events = {
    .create = create, .counter = counter, .control = control, .wait = wait_events, .poll = poll_files};

void host_events_init_with_fd(GuestFdTable *files, const KernelBlockHooks *block,
                              int (*lookup)(const GuestFdResource *)) {
    file_fd = lookup;
    KernelHostPollOps host = {.poll_other = poll_other, .poll_batch = poll_batch,
                              .can_epoll = can_epoll, .wait_native = wait_native};
    kernel_epoll_registry_init(&registry, files, *block, host);
    files->on_file_destroy = on_file_destroy;
}

void host_events_init(GuestFdTable *files, const KernelBlockHooks *block) {
    host_events_init_with_fd(files, block, host_file_fd);
}

KernelEpollRegistry *host_events_registry(void) { return &registry; }

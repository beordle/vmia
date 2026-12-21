// Events of a POSIX host's open files (host_events.h).

#include "host_events.h"
#include "host_file.h"
#include "poll_wait.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_net_offline.h"
#include "core/net/host_net.h"
#include "core/net/socket.h"

#include <assert.h>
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

static struct pollfd ready_entry(uintptr_t handle) {
    struct pollfd entry = {.fd = (int)handle, .events = native_poll_events(GUEST_EVENT_DEFAULT_POLL | GUEST_EVENT_PRI)};
#ifdef POLLRDHUP
    entry.events |= POLLRDHUP;
#endif
    return entry;
}

static uint32_t ready_mask(const struct pollfd *entry) {
    uint32_t ready = poll_mask(entry->fd, entry->revents);
    if (entry->revents & POLLNVAL) ready |= GUEST_EVENT_ERR;
#ifdef POLLRDHUP
    if (entry->revents & POLLRDHUP) ready |= GUEST_EVENT_RDHUP;
#endif
    return ready;
}

uint32_t host_events_poll_ready(uintptr_t handle, unsigned kind) {
    (void)kind;
    struct pollfd entry = ready_entry(handle);
    if (poll(&entry, 1, 0) <= 0) return 0;
    return ready_mask(&entry);
}

void host_events_poll_ready_many(const uintptr_t *handles, const unsigned *kinds, uint32_t *masks, size_t count) {
    (void)kinds;
    struct pollfd local[64];
    struct pollfd *entries = count <= sizeof(local) / sizeof(*local) ? local : malloc(count * sizeof(*entries));
    if (!entries) {
        for (size_t i = 0; i < count; ++i) masks[i] = host_events_poll_ready(handles[i], kinds[i]);
        return;
    }
    for (size_t i = 0; i < count; ++i) entries[i] = ready_entry(handles[i]);
    int found = poll(entries, (nfds_t)count, 0);
    for (size_t i = 0; i < count; ++i) masks[i] = found > 0 ? ready_mask(&entries[i]) : 0;
    if (entries != local) free(entries);
}

// ---- What core/event/epoll.c asks of host files (KernelHostPollOps) -----------------------------------

struct pollfd host_events_wait_entry(const KernelHostWait *wait) {
    // Both direct socket waits and poll/epoll snapshot their transport.
    // Wrapped host files retain their description for the borrow.
    int fd = guest_socket_resource(wait->resource) ? posix_host_socket_fd(wait->resource.handle) : file_fd(&wait->resource);
    return (struct pollfd){.fd = fd, .events = native_poll_events(wait->events)};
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
        if (resource->kind != GUEST_FILE_KERNEL && !guest_socket_resource(*resource)) {
            fd = file_fd(resource);
        }
        entries[i] = (struct pollfd){.fd = fd, .events = events};
        if (fd >= 0) ++native;
    }
    if (native && poll(entries, (nfds_t)count, 0) >= 0) {
        for (size_t i = 0; i < count; ++i) {
            if (entries[i].fd < 0) continue;
            samples[i].ready = poll_mask(entries[i].fd, entries[i].revents);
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
            entries[i + 1] = host_events_wait_entry(&waits[i]);
    if (host_posix_poll_wait(entries, (nfds_t)count + 1, blocker, deadline_ns)) {
        assert(entries); // without them it sleeps, and answers 0
        for (size_t i = 0; i < count; ++i) {
            const struct pollfd *entry = &entries[i + 1];
            GuestFdResource resource = waits[i].resource;
            if (entry->fd < 0) continue;
            short direct = POLLIN | POLLOUT;
            if (guest_socket_resource(resource)) continue;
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

static int64_t wait_events_gen(GuestFdTable *files, int epfd, GuestFdEvent *events, size_t capacity,
                               int64_t deadline_ns, const uint32_t *wake_gen, uint32_t seen_gen) {
    return kernel_epoll_wait_gen(&registry, files, epfd, events, capacity, deadline_ns, wake_gen, seen_gen);
}

static void wake_events(GuestFdTable *files, int epfd) { kernel_epoll_wake(&registry, files, epfd); }

static int64_t poll_files(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return kernel_poll_fds(&registry, files, fds, count, remaining_ns);
}

static int64_t poll_with(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns,
                         const GuestPollSource *source) {
    return kernel_poll_fds_with(&registry, files, fds, count, remaining_ns, source);
}

const GuestFdEventOps host_events = {
    .create = create, .counter = counter, .control = control, .wait = wait_events,
    .wait_gen = wait_events_gen, .wake = wake_events, .poll = poll_files, .poll_with = poll_with};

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

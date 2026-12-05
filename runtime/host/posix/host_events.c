// Events of a POSIX host's open files (host_events.h).

#include "host_events.h"
#include "host_file.h"
#include "../../core/errno_map.h"
#include "core/net/socket.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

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
uint32_t host_events_darwin_pipe_hangup(int fd, uint32_t ready) {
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
    ready = host_events_darwin_pipe_hangup(fd, ready);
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
            uint32_t interest = guest_socket_wait_events(*resource, samples[i].events);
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
                samples[i].ready = guest_socket_poll_local_result(samples[i].resource, samples[i].events,
                                                                  entries[i].revents);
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

// The calling thread's wake-up pipe: a blocker's wake callback writes to it, and a wait polls it
// with the host descriptors. It lives as long as the thread, since a wake-up can come late, after
// the wait it was for. A forked process makes its own: the copy is the parent's pipe.
typedef struct {
    int read, write;
    pid_t owner;
    _Atomic int dirty;
} WakePipe;

static pthread_key_t wake_key;
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;

static void wake_pipe_close(void *value) {
    WakePipe *pipe = value;
    close(pipe->read);
    close(pipe->write);
    free(pipe);
}

static void wake_key_create(void) { pthread_key_create(&wake_key, wake_pipe_close); }

static int nonblocking_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) || fcntl(fd, F_SETFD, FD_CLOEXEC) ? -1 : 0;
}

static WakePipe *wake_pipe(void) {
    pthread_once(&wake_once, wake_key_create);
    WakePipe *wake = pthread_getspecific(wake_key);
    if (wake && wake->owner == getpid()) return wake;
    if (wake) {
        pthread_setspecific(wake_key, NULL);
        wake_pipe_close(wake);
    }
    int ends[2];
    if (pipe(ends)) return NULL;
    wake = malloc(sizeof(*wake));
    if (!wake || nonblocking_cloexec(ends[0]) || nonblocking_cloexec(ends[1]) || pthread_setspecific(wake_key, wake)) {
        close(ends[0]);
        close(ends[1]);
        free(wake);
        return NULL;
    }
    *wake = (WakePipe){.read = ends[0], .write = ends[1], .owner = getpid()};
    return wake;
}

static void wake_up(void *context, uint32_t events) {
    (void)events;
    WakePipe *wake = context;
    char byte = 1;
    ssize_t written;
    do written = write(wake->write, &byte, 1);
    while (written < 0 && errno == EINTR);
    // Publish after the write so a drain racing with a late callback cannot
    // leave an unread byte behind with a clean flag.
    if (written > 0 || (written < 0 && errno == EAGAIN))
        atomic_store_explicit(&wake->dirty, 1, memory_order_release);
}

static void drain(WakePipe *wake) {
    if (!atomic_exchange_explicit(&wake->dirty, 0, memory_order_acquire)) return;
    char bytes[64];
    ssize_t count;
    do count = read(wake->read, bytes, sizeof(bytes));
    while (count > 0 || (count < 0 && errno == EINTR));
}

static void set_wake_callback(KernelThreadBlocker *blocker, KernelWakeCallback callback, void *context,
                              int *signaled) {
    kernel_mutex_lock(&blocker->lock);
    blocker->wake_cb = callback;
    blocker->wake_ctx = context;
    if (signaled) *signaled = blocker->signaled;
    kernel_mutex_unlock(&blocker->lock);
}

// A sleep on `blocker` alone, when the host descriptors cannot be waited on: they are looked at
// again in 5 ms.
static void sleep_briefly(KernelThreadBlocker *blocker, int64_t deadline_ns) {
    int64_t cap = kernel_clock_monotonic_ns() + 5000000;
    kernel_blocker_wait_interruptible(blocker, deadline_ns < 0 || cap < deadline_ns ? cap : deadline_ns);
}

static int wait_poll(struct pollfd *entries, nfds_t count, int64_t deadline_ns) {
    int64_t left = deadline_ns < 0 ? -1 : deadline_ns - kernel_clock_monotonic_ns();
    if (deadline_ns >= 0 && left < 0) left = 0;
#ifdef __linux__
    struct timespec timeout = {.tv_sec = left / 1000000000, .tv_nsec = left % 1000000000};
    struct timespec *limit = left < 0 ? NULL : &timeout;
    KernelTask *task = kernel_current;
    if (task && task->process->host && task->process->host->thread && task->process->host->thread->host_call) {
        // The worker's guarded host call also handles a signal arriving before ppoll sleeps.
        const uint64_t args[6] = {(uintptr_t)entries, count, (uintptr_t)limit};
        return (int)task->process->host->thread->host_call(task, SYS_ppoll, args);
    }
    return ppoll(entries, count, limit, NULL);
#else
    int64_t ms = left < 0 ? -1 : left / 1000000 + (left % 1000000 != 0);
    return poll(entries, count, ms > INT32_MAX ? INT32_MAX : (int)ms);
#endif
}

// KernelHostPollOps.wait_native. The callback goes on the blocker before it is looked at, so a
// wake-up after that writes to the pipe; one before it left the blocker signaled.
static void wait_native(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
#ifdef __APPLE__
    if (!count) {
        kernel_blocker_wait_interruptible(blocker, deadline_ns);
        return;
    }
#endif
    WakePipe *wake = wake_pipe();
    struct pollfd local[33];
    struct pollfd *entries = count < 33 ? local : malloc((count + 1) * sizeof(*entries));
    if (!wake || !entries) {
        if (entries != local) free(entries);
        sleep_briefly(blocker, deadline_ns);
        return;
    }
    entries[0] = (struct pollfd){.fd = wake->read, .events = POLLIN};
    for (size_t i = 0; i < count; ++i)
        entries[i + 1] = (struct pollfd){.fd = host_fd(&waits[i].resource),
                                         .events = native_poll_events(waits[i].events)};
    drain(wake);
    int signaled;
    set_wake_callback(blocker, wake_up, wake, &signaled);
    kernel_blocker_enter_interruptible(blocker);
    if (!signaled && !(kernel_current && kernel_signal_deliverable(kernel_current))) {
        // EINTR: a host signal, which the caller looks for.
        int ready = wait_poll(entries, (nfds_t)count + 1, deadline_ns);
        if (ready > 0 && !entries[0].revents) {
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
    }
    kernel_blocker_leave_interruptible();
    set_wake_callback(blocker, NULL, NULL, NULL);
    if (entries != local) free(entries);
}

// ---- GuestFdEventOps ----------------------------------------------------------------------------

static void on_file_destroy(const GuestFileDescription *file) { kernel_epoll_on_file_destroy(&registry, file); }

static int64_t create(unsigned flags) { return kernel_epoll_create(&registry, flags); }

static int64_t counter(uint32_t initial, unsigned flags) { return kernel_eventfd_create(registry.files, initial, flags); }

static int64_t control(int epfd, int operation, int fd, GuestFdEvent event) {
    return kernel_epoll_ctl(&registry, epfd, operation, fd, event);
}

static int64_t wait_events(int epfd, GuestFdEvent *events, size_t capacity, int64_t deadline_ns) {
    return kernel_epoll_wait(&registry, epfd, events, capacity, deadline_ns);
}

static int64_t poll_files(GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return kernel_poll_fds(&registry, fds, count, remaining_ns);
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

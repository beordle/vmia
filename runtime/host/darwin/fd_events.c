#include "fd_events.h"
#include "darwin_guest.h"
#include "../../core/errno_map.h"
#include "core/task/exec_hooks.h"
#include "core/task/signalfd.h"
#include "core/net/socket.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum EventKind { EVENT_QUEUE, EVENT_COUNTER, EVENT_TIMER };

typedef struct {
    enum EventKind kind;
} EventObject;

typedef struct EventQueue {
    EventObject object;
    struct EventQueue *next;
    GuestFdWatches watches;
    int queue;
} EventQueue;

typedef struct {
    EventObject object;
    GuestEventCounter state;
    pthread_cond_t changed;
    int nonblocking;
    unsigned edge_watches;
    int signals[2][2];
} EventCounter;

typedef struct {
    EventObject object;
    int queue, nonblocking;
    clockid_t clock, deadline_clock;
    uint64_t deadline, interval;
} EventTimer;

typedef struct {
    int descriptors[2];
    int socket, disabled;
    int64_t last_read_avail;
    EventCounter *counter;
    int kernel;
    KernelWaiter waiter;
} NativeWatch;

static int init_signal(int ends[2]);
static void close_pair(const int ends[2]);
static void poll_kernel_wake(void *context, uint32_t events);
static int attach_kernel_watch(EventQueue *queue, const GuestFdWatch *registration,
                               GuestFdResource resource, NativeWatch *watch);

static struct {
    GuestFdTable *files;
    GuestMemory *memory;
    pthread_mutex_t *lock;
    EventQueue *queues;
    unsigned active;
} events;

int darwin_event_resource(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_EVENT;
}

static EventObject *object_at(int fd) {
    const GuestFdResource *file = guest_fd_get(events.files, fd);
    return file && darwin_event_resource(*file) ? file->metadata : NULL;
}

static void remove_file_interests(const GuestFileDescription *file) {
    for (EventQueue *queue = events.queues; queue; queue = queue->next)
        guest_fd_watch_close(&queue->watches, file);
}

void darwin_fd_events_init(GuestFdTable *files, GuestMemory *memory, pthread_mutex_t *process_lock) {
    events.files = files;
    events.memory = memory;
    events.lock = process_lock;
    files->on_file_destroy = remove_file_interests;
}

int darwin_event_fds_active(void) {
    return events.active != 0;
}

void darwin_fd_events_after_fork(void) {
    if (!events.files) return;
    void *seen[64];
    size_t seen_count = 0;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        const GuestFdResource *res = guest_fd_get(events.files, fd);
        if (!res || res->kind != GUEST_FILE_EVENT || !res->metadata) continue;
        int dup = 0;
        for (size_t i = 0; i < seen_count; ++i)
            if (seen[i] == res->metadata) { dup = 1; break; }
        if (dup) continue;
        if (seen_count < 64) seen[seen_count++] = res->metadata;
        EventObject *obj = res->metadata;
        if (obj->kind == EVENT_QUEUE) {
            EventQueue *q = (EventQueue *)obj;
            q->queue = kqueue();
            if (q->queue >= 0) fcntl(q->queue, F_SETFD, FD_CLOEXEC);
            for (GuestFdWatch *registration = q->watches.head; registration; registration = registration->next) {
                NativeWatch *watch = registration->native;
                if (!watch->kernel || watch->disabled) continue;
                // The core wake layer reset this child's waiter queues.
                watch->waiter = (KernelWaiter){0};
                close_pair(watch->descriptors);
                watch->descriptors[0] = watch->descriptors[1] = -1;
                if (q->queue >= 0)
                    attach_kernel_watch(q, registration, *guest_file_resource(registration->file), watch);
            }
        } else if (obj->kind == EVENT_TIMER) {
            EventTimer *t = (EventTimer *)obj;
            t->queue = kqueue();
            if (t->queue >= 0) fcntl(t->queue, F_SETFD, FD_CLOEXEC);
        } else if (obj->kind == EVENT_COUNTER) {
            EventCounter *c = (EventCounter *)obj;
            pthread_cond_init(&c->changed, NULL);
        }
    }
}

static void close_pair(const int ends[2]) {
    if (ends[0] >= 0) close(ends[0]);
    if (ends[1] >= 0) close(ends[1]);
}

static void close_event(GuestFdResource resource) {
    EventObject *object = resource.metadata;
    if (object->kind == EVENT_QUEUE) {
        EventQueue *queue = (EventQueue *)object;
        EventQueue **link = &events.queues;
        while (*link != queue) link = &(*link)->next;
        *link = queue->next;
        guest_fd_watch_close(&queue->watches, 0);
        close(queue->queue);
    } else if (object->kind == EVENT_TIMER) {
        close(((EventTimer *)object)->queue);
    } else {
        EventCounter *counter = (EventCounter *)object;
        close_pair(counter->signals[0]);
        close_pair(counter->signals[1]);
        pthread_cond_destroy(&counter->changed);
    }
    --events.active;
    free(object);
}

// The descriptor's O_NONBLOCK, which only counters and timers keep.
static int *nonblocking_of(EventObject *object) {
    if (object->kind == EVENT_TIMER) return &((EventTimer *)object)->nonblocking;
    return object->kind == EVENT_COUNTER ? &((EventCounter *)object)->nonblocking : NULL;
}

static int event_get_flags(void *object) {
    const int *nonblocking = nonblocking_of(object);
    return KOPEN_RDWR | (nonblocking && *nonblocking ? KOPEN_NONBLOCK : 0);
}

static int event_set_flags(void *object, unsigned flags) {
    int *nonblocking = nonblocking_of(object);
    if (nonblocking) *nonblocking = (flags & KOPEN_NONBLOCK) != 0;
    return 0;
}

static void deactivate_watch(NativeWatch *watch) {
    if (watch->waiter.queue) kernel_wq_remove(watch->waiter.queue, &watch->waiter);
    close_pair(watch->descriptors);
    watch->descriptors[0] = watch->descriptors[1] = -1;
}

static void detach_watch(void *context, GuestFdWatch *registration) {
    (void)context;
    NativeWatch *watch = registration->native;
    if (watch->counter && (registration->event.flags & GUEST_EVENT_EDGE))
        --watch->counter->edge_watches;
    // Closing the private descriptor removes its kevent filters.
    deactivate_watch(watch);
    free(watch);
}

static int epoll_reaches(const EventQueue *from, const EventQueue *target, int depth) {
    if (from == target) return 1;
    if (depth >= 5) return 1;
    for (const GuestFdWatch *w = from->watches.head; w; w = w->next) {
        if (!w->file) continue;
        GuestFdResource res = *guest_file_resource(w->file);
        if (darwin_event_resource(res) && ((const EventObject *)res.metadata)->kind == EVENT_QUEUE) {
            if (epoll_reaches((const EventQueue *)res.metadata, target, depth + 1)) return 1;
        }
    }
    return 0;
}

static int attach_kernel_watch(EventQueue *queue, const GuestFdWatch *registration,
                               GuestFdResource resource, NativeWatch *watch) {
    KernelWaiterQueue *waiters = resource.ops->wait_queue ? resource.ops->wait_queue(resource.metadata, 0) : NULL;
    if (!waiters) return 0;
    int error = init_signal(watch->descriptors);
    if (error) return error;
    struct kevent change;
    EV_SET(&change, watch->descriptors[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0,
           (void *)(registration->token << 1));
    if (kevent(queue->queue, &change, 1, NULL, 0, NULL) < 0) {
        error = -darwin_linux_errno(errno);
        deactivate_watch(watch);
        return error;
    }
    watch->kernel = 1;
    watch->waiter = (KernelWaiter){.wake_cb = poll_kernel_wake, .wake_ctx = &watch->descriptors[1],
                                  .interest_mask = registration->event.flags | GUEST_EVENT_ERR | GUEST_EVENT_HUP};
    kernel_wq_add(waiters, &watch->waiter);
    if (guest_fd_watch_event(registration, resource.ops->poll_mask(resource.metadata)).flags)
        poll_kernel_wake(&watch->descriptors[1], 0);
    return 0;
}

static int attach_watch(void *context, GuestFdWatch *registration, GuestFdResource resource) {
    EventQueue *queue = context;
    struct kevent changes[2];
    int source[2] = {-1, -1}, count = 0;
    int socket = guest_socket_resource(resource);
    EventCounter *counter = NULL;
    if (darwin_event_resource(resource)) {
        EventObject *object = resource.metadata;
        if (object->kind == EVENT_TIMER) {
            if (registration->event.flags & GUEST_EVENT_IN) source[0] = ((EventTimer *)object)->queue;
        } else if (object->kind == EVENT_QUEUE) {
            EventQueue *child = (EventQueue *)object;
            if (child == queue) return -LINUX_EINVAL;
            if (epoll_reaches(child, queue, 0)) return -LINUX_ELOOP;
            if (registration->event.flags & GUEST_EVENT_IN) source[0] = child->queue;
        } else {
            if (object->kind != EVENT_COUNTER) return -22;
            counter = (EventCounter *)object;
            if (registration->event.flags & GUEST_EVENT_IN) source[0] = counter->signals[0][0];
            if (registration->event.flags & GUEST_EVENT_OUT) source[1] = counter->signals[1][0];
        }
    } else if (socket) {
        source[0] = source[1] = (int)guest_socket_handle(resource);
    } else if (kernel_signalfd_is_resource(resource)) {
        if (registration->event.flags & GUEST_EVENT_IN)
            source[0] = kernel_signalfd_notify_fd(resource);
    } else if (resource.kind == GUEST_FILE_KERNEL) {
        // Virtual kernel FDs (e.g. AF_NETLINK sockets watched by Chromium's
        // AddressTrackerLinux) accept epoll registration cleanly.
        NativeWatch *watch = calloc(1, sizeof(*watch));
        if (!watch) return -12;
        watch->descriptors[0] = watch->descriptors[1] = -1;
        int error = resource.ops && resource.ops->poll_mask
                    ? attach_kernel_watch(queue, registration, resource, watch) : 0;
        if (error) {
            free(watch);
            return error;
        }
        registration->native = watch;
        return 0;
    } else {
        int fd = (int)resource.handle;
        struct stat info;
        if (fstat(fd, &info)) return -darwin_linux_errno(errno);
        int terminal = (resource.kind == GUEST_FILE_STREAM && S_ISCHR(info.st_mode) && isatty(fd)) ||
                       resource.kind == GUEST_FILE_PTY_MASTER || resource.kind == GUEST_FILE_PTY_SLAVE;
        if (!terminal && (resource.kind != GUEST_FILE_STREAM || !S_ISFIFO(info.st_mode))) return -1;
        int mode = fcntl(fd, F_GETFL);
        if (mode < 0) return -darwin_linux_errno(errno);
        if (terminal) {
            if ((mode & O_ACCMODE) != O_WRONLY) source[0] = fd;
            if ((mode & O_ACCMODE) != O_RDONLY) source[1] = fd;
        } else {
            source[(mode & O_ACCMODE) == O_WRONLY] = fd;
        }
    }
    NativeWatch *watch = malloc(sizeof(*watch));
    if (!watch) return -12;
    *watch = (NativeWatch){.descriptors = {-1, -1}, .socket = socket, .counter = counter};
    for (int index = 0; index < 2; ++index) {
        if (source[index] < 0) continue;
        int fd = fcntl(source[index], F_DUPFD_CLOEXEC, 0);
        if (fd < 0) goto failed;
        watch->descriptors[index] = fd;
        int direction = index ? GUEST_EVENT_OUT : GUEST_EVENT_IN | (socket ? GUEST_EVENT_RDHUP : 0);
        // Retain closure notifications for pipes with an unrequested direction,
        // while suppressing a continuously ready level in that direction.
        int behavior = (registration->event.flags & GUEST_EVENT_EDGE) ||
                       !(registration->event.flags & direction) ? EV_CLEAR : 0;
        int filter = index && !counter ? EVFILT_WRITE : EVFILT_READ;
        uintptr_t cookie = (registration->token << 1) | (uintptr_t)index;
        EV_SET(&changes[count], fd, filter, EV_ADD | behavior, 0, 0, (void *)cookie);
        ++count;
    }
    if (count && kevent(queue->queue, changes, count, NULL, 0, NULL) < 0) goto failed;
    registration->native = watch;
    if (counter && (registration->event.flags & GUEST_EVENT_EDGE)) ++counter->edge_watches;
    return 0;
failed: {
        int error = errno;
        close_pair(watch->descriptors);
        free(watch);
        return -darwin_linux_errno(error);
    }
}

static const KernelFileOps event_file_ops;

static int64_t install_object(EventObject *object, unsigned flags) {
    ++events.active;
    return guest_fd_add(events.files, (GuestFdResource){
                            .metadata = object, .kind = GUEST_FILE_EVENT, .close = close_event,
                            .ops = &event_file_ops},
                        flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

static int64_t epoll_create(unsigned flags) {
    if (flags & ~GUEST_EVENT_CLOEXEC) return -22;
    int fd = kqueue();
    if (fd < 0) return -darwin_linux_errno(errno);
    EventQueue *queue = calloc(1, sizeof(*queue));
    if (!queue || fcntl(fd, F_SETFD, FD_CLOEXEC)) {
        int error = queue ? errno : ENOMEM;
        free(queue);
        close(fd);
        return -darwin_linux_errno(error);
    }
    queue->object.kind = EVENT_QUEUE;
    queue->queue = fd;
    queue->watches = (GuestFdWatches){.queue = queue, .attach = attach_watch, .detach = detach_watch,
                                      .additional_flags = GUEST_EVENT_EDGE | GUEST_EVENT_ONESHOT};
    queue->next = events.queues;
    events.queues = queue;
    return install_object(&queue->object, flags);
}

static int64_t epoll_control(int fd, int operation, int target, GuestFdEvent event) {
    if (!guest_fd_get(events.files, fd)) return -9;
    if (!guest_fd_get(events.files, target)) return -9;
    EventObject *object = object_at(fd);
    if (!object || object->kind != EVENT_QUEUE || fd == target) return -22;
    return guest_fd_watch_control(&((EventQueue *)object)->watches, events.files, operation, target, event);
}

enum { LINUX_POLLNVAL = 0x020, LINUX_POLLRDNORM = 0x040, LINUX_POLLWRNORM = 0x100 };
enum { POLL_NATIVE, POLL_COUNTER, POLL_KERNEL };

static const struct { uint16_t guest; short native; } poll_bits[] = {
    {GUEST_EVENT_IN, POLLIN}, {0x002, POLLPRI}, {GUEST_EVENT_OUT, POLLOUT},
    {GUEST_EVENT_ERR, POLLERR}, {GUEST_EVENT_HUP, POLLHUP}, {LINUX_POLLNVAL, POLLNVAL},
    {LINUX_POLLRDNORM, POLLRDNORM}, {0x080, POLLRDBAND},
    {LINUX_POLLWRNORM, POLLWRNORM}, {0x200, POLLWRBAND},
};

static void poll_kernel_wake(void *context, uint32_t events) {
    (void)events;
    int fd = *(int *)context;
    char byte = 0;
    ssize_t result;
    do { result = write(fd, &byte, 1); } while (result < 0 && errno == EINTR);
}

static void drain_kernel_notifications(int pipe_fd) {
    char bytes[128];
    while (read(pipe_fd, bytes, sizeof(bytes)) > 0) {}
}

static uint16_t kernel_poll_events(GuestFdResource resource, uint16_t interest) {
    uint32_t ready = resource.ops->poll_mask(resource.metadata);
    if (ready & GUEST_EVENT_IN) ready |= LINUX_POLLRDNORM;
    if (ready & GUEST_EVENT_OUT) ready |= LINUX_POLLWRNORM;
    return (uint16_t)(ready & (interest | GUEST_EVENT_ERR | GUEST_EVENT_HUP));
}

static int64_t poll_files(GuestPollFd *fds, size_t count, int64_t *remaining) {
    struct pollfd stack_native[129];
    GuestFileDescription *stack_files[64];
    unsigned char stack_kinds[64];
    struct pollfd *native = count <= 64 ? stack_native : malloc((2 * count + 1) * sizeof(*native));
    GuestFileDescription **files = count <= 64 ? stack_files : malloc(count * sizeof(*files));
    unsigned char *kinds = count <= 64 ? stack_kinds : calloc(count, 1);
    if (!native || !files || !kinds) {
        if (native != stack_native) free(native);
        if (files != stack_files) free(files);
        if (kinds != stack_kinds) free(kinds);
        return -12;
    }
    if (count <= 64 && count) memset(kinds, 0, count);
    int ready = 0, result = 0, error = 0;
    int bridge[2] = {-1, -1};
    struct pollfd *notification = &native[2 * count];
    *notification = (struct pollfd){.fd = -1};
    KernelWaiter *waiters = NULL;
    for (size_t index = 0; index < count; ++index) {
        GuestPollFd *fd = &fds[index];
        struct pollfd *pair = native + 2 * index;
        pair[0] = pair[1] = (struct pollfd){.fd = -1};
        fd->revents = 0;
        files[index] = guest_fd_acquire(events.files, fd->fd);
        if (!files[index]) {
            if (fd->fd >= 0) {
                fd->revents = LINUX_POLLNVAL;
                ++ready;
            }
            continue;
        }
        GuestFdResource resource = *guest_file_resource(files[index]);
        if (kernel_signalfd_is_resource(resource)) {
            int nfd = kernel_signalfd_notify_fd(resource);
            if (nfd >= 0 && (fd->events & (GUEST_EVENT_IN | LINUX_POLLRDNORM))) {
                pair[0] = (struct pollfd){nfd, POLLIN, 0};
            }
            continue;
        }
        if (resource.kind == GUEST_FILE_KERNEL && resource.ops && resource.ops->poll_mask) {
            kinds[index] = POLL_KERNEL;
            KernelWaiterQueue *queue = resource.ops->wait_queue ? resource.ops->wait_queue(resource.metadata, 0) : NULL;
            if (*remaining && queue && !error) {
                if (!waiters) {
                    waiters = calloc(count, sizeof(*waiters));
                    error = waiters ? init_signal(bridge) : -LINUX_ENOMEM;
                    if (!error) *notification = (struct pollfd){bridge[0], POLLIN, 0};
                }
                if (!error) {
                    unsigned interest = fd->events | GUEST_EVENT_ERR | GUEST_EVENT_HUP;
                    if (fd->events & LINUX_POLLRDNORM) interest |= GUEST_EVENT_IN;
                    if (fd->events & LINUX_POLLWRNORM) interest |= GUEST_EVENT_OUT;
                    waiters[index] = (KernelWaiter){.wake_cb = poll_kernel_wake, .wake_ctx = &bridge[1],
                                                    .interest_mask = interest};
                    kernel_wq_add(queue, &waiters[index]);
                }
            }
            fd->revents = kernel_poll_events(resource, fd->events);
            ready += fd->revents != 0;
            continue;
        }
        if (darwin_event_resource(resource)) {
            EventObject *object = resource.metadata;
            if (object->kind == EVENT_COUNTER) {
                EventCounter *counter = (EventCounter *)object;
                kinds[index] = POLL_COUNTER;
                if (fd->events & (GUEST_EVENT_IN | LINUX_POLLRDNORM))
                    pair[0] = (struct pollfd){counter->signals[0][0], POLLIN, 0};
                if (fd->events & (GUEST_EVENT_OUT | LINUX_POLLWRNORM))
                    pair[1] = (struct pollfd){counter->signals[1][0], POLLIN, 0};
                continue;
            }
            pair[0].fd = object->kind == EVENT_TIMER ? ((EventTimer *)object)->queue
                                                     : ((EventQueue *)object)->queue;
        } else {
            pair[0].fd = guest_socket_resource(resource) ?
                (int)guest_socket_handle(resource) : (int)resource.handle;
        }
        for (size_t bit = 0; bit < sizeof(poll_bits) / sizeof(poll_bits[0]); ++bit)
            if (fd->events & poll_bits[bit].guest) pair[0].events |= poll_bits[bit].native;
    }

    int prep_error = error;
    while (!error) {
        int64_t rounded_ms = *remaining / 1000000 + (*remaining % 1000000 > 0);
        int milliseconds = ready ? 0 : *remaining < 0 ? -1 : rounded_ms > INT_MAX ? INT_MAX : (int)rounded_ms;
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (milliseconds) {
            exec_host_block();
            pthread_mutex_unlock(events.lock);
        }
        result = poll(native, (nfds_t)(2 * count + 1), milliseconds);
        error = errno;
        if (milliseconds) {
            pthread_mutex_lock(events.lock);
            exec_host_unblock();
        }
        if (*remaining > 0) {
            uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
            *remaining = elapsed >= (uint64_t)*remaining ? 0 : *remaining - (int64_t)elapsed;
        }
        if (result < 0) break;
        error = 0;
        if (notification->revents & POLLIN) drain_kernel_notifications(bridge[0]);

        ready = 0;
        for (size_t index = 0; index < count; ++index) {
            GuestPollFd *fd = &fds[index];
            const struct pollfd *pair = native + 2 * index;
            if (kinds[index] == POLL_KERNEL)
                fd->revents = kernel_poll_events(*guest_file_resource(files[index]), fd->events);
            else if (kinds[index] == POLL_COUNTER) {
                if (pair[0].revents & POLLIN) fd->revents |= fd->events & (GUEST_EVENT_IN | LINUX_POLLRDNORM);
                if (pair[1].revents & POLLIN) fd->revents |= fd->events & (GUEST_EVENT_OUT | LINUX_POLLWRNORM);
            } else {
                for (size_t bit = 0; bit < sizeof(poll_bits) / sizeof(poll_bits[0]); ++bit)
                    if (pair[0].revents & poll_bits[bit].native) fd->revents |= poll_bits[bit].guest &
                        (fd->events | GUEST_EVENT_ERR | GUEST_EVENT_HUP | LINUX_POLLNVAL);
            }
            ready += fd->revents != 0;
        }
        if (ready || !*remaining) break;
    }
    for (size_t index = 0; index < count; ++index) {
        if (waiters && waiters[index].queue) kernel_wq_remove(waiters[index].queue, &waiters[index]);
        if (files[index]) guest_file_release(files[index]);
    }
    close_pair(bridge);
    free(waiters);
    if (native != stack_native) free(native);
    if (files != stack_files) free(files);
    if (kinds != stack_kinds) free(kinds);
    return prep_error ? prep_error : result < 0 ? -darwin_linux_errno(error) : ready;
}

static uint32_t translate_poll_event(const struct kevent *native, uintptr_t cookie, int socket) {
    if (native->flags & EV_ERROR) return GUEST_EVENT_ERR;
    if (socket) {
        uint32_t flags = cookie & 1 ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
        if (native->flags & EV_EOF) {
            if (!(cookie & 1)) flags |= GUEST_EVENT_RDHUP;
            if (native->fflags) flags |= GUEST_EVENT_ERR | GUEST_EVENT_HUP;
        }
        return flags;
    }
    if (cookie & 1) {
        return GUEST_EVENT_OUT | ((native->flags & EV_EOF) ? GUEST_EVENT_ERR : 0);
    }
    if (native->flags & EV_EOF)
        return GUEST_EVENT_HUP | (native->data > 0 ? GUEST_EVENT_IN : 0);
    return GUEST_EVENT_IN;
}

static int64_t epoll_wait(int fd, GuestFdEvent *output, size_t capacity, int milliseconds) {
    if (!guest_fd_get(events.files, fd)) return -9;
    EventObject *object = object_at(fd);
    if (!object || object->kind != EVENT_QUEUE) return -22;
    EventQueue *queue = (EventQueue *)object;
    GuestFileDescription *file = guest_fd_acquire(events.files, fd);
    uint64_t deadline = milliseconds < 0 ? 0
        : clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)milliseconds * 1000000;
    int64_t ready = 0;
    struct kevent stack_native[64];
    uintptr_t stack_consumed[64];
    struct kevent *native = capacity <= 64 ? stack_native : malloc(capacity * sizeof(*native));
    uintptr_t *consumed = capacity <= 64 ? stack_consumed : malloc(capacity * sizeof(*consumed));
    if (!native || !consumed) {
        if (native != stack_native) free(native);
        if (consumed != stack_consumed) free(consumed);
        guest_file_release(file);
        return -12;
    }
    while (1) {
        struct timespec timeout;
        if (milliseconds >= 0) {
            uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            uint64_t remaining = deadline > now ? deadline - now : 0;
            timeout = (struct timespec){remaining / 1000000000, remaining % 1000000000};
        }
        exec_host_block();
        pthread_mutex_unlock(events.lock);
        int count = kevent(queue->queue, NULL, 0, native, (int)capacity, milliseconds < 0 ? NULL : &timeout);
        int error = errno;
        pthread_mutex_lock(events.lock);
        exec_host_unblock();
        if (count <= 0) {
            if (count < 0) ready = -darwin_linux_errno(error);
            break;
        }
        for (int index = 0; index < count; ++index) {
            uintptr_t cookie = (uintptr_t)native[index].udata;
            uintptr_t token = cookie >> 1;
            const GuestFdWatch *registration = guest_fd_watch_find(&queue->watches, token);
            if (!registration) continue;
            NativeWatch *watch = registration->native;
            int64_t entry = 0;
            while (entry < ready && consumed[entry] != token) ++entry;
            if (watch->disabled && entry == ready) continue;
            if ((registration->event.flags & GUEST_EVENT_EDGE) && !watch->counter && !watch->socket && !watch->kernel &&
                !(cookie & 1) && !(native[index].flags & EV_EOF)) {
                int64_t avail = native[index].data;
                if (avail > 0 && watch->last_read_avail > 0 && avail < watch->last_read_avail) {
                    watch->last_read_avail = avail;
                    continue;
                }
                watch->last_read_avail = avail;
            }
            uint32_t flags;
            if (watch->kernel) {
                drain_kernel_notifications(watch->descriptors[0]);
                const GuestFdResource *resource = guest_file_resource(registration->file);
                flags = resource->ops->poll_mask(resource->metadata);
            } else flags = watch->counter ? guest_event_counter_ready(watch->counter->state)
                                          : translate_poll_event(&native[index], cookie, watch->socket);
            GuestFdEvent event = guest_fd_watch_event(registration, flags);
            if (!event.flags) continue;
            if (entry < ready) output[entry].flags |= event.flags;
            else {
                consumed[ready] = token;
                output[ready++] = event;
                if (registration->event.flags & GUEST_EVENT_ONESHOT) {
                    // Drop both private filters after this delivery. MOD
                    // replaces the watch and creates a fresh token to rearm it.
                    deactivate_watch(watch);
                    watch->disabled = 1;
                } else if (watch->kernel && !(registration->event.flags & GUEST_EVENT_EDGE)) {
                    poll_kernel_wake(&watch->descriptors[1], 0);
                }
            }
        }
        if (ready || milliseconds == 0 || (deadline && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline))
            break;
    }
    if (native != stack_native) free(native);
    if (consumed != stack_consumed) free(consumed);
    guest_file_release(file);
    return ready;
}

static int signal_pair(const int ends[2], int set) {
    unsigned char byte = 1;
    ssize_t result;
    do {
        result = set ? write(ends[1], &byte, sizeof(byte)) : read(ends[0], &byte, sizeof(byte));
    } while (result < 0 && errno == EINTR);
    return result == 1 ? 0 : (result < 0 ? -darwin_linux_errno(errno) : -5);
}

static int init_signal(int ends[2]) {
    int pair[2];
    if (pipe(pair)) return -darwin_linux_errno(errno);
    for (int index = 0; index < 2; ++index) {
        if (fcntl(pair[index], F_SETFD, FD_CLOEXEC) || fcntl(pair[index], F_SETFL, O_NONBLOCK)) {
            int error = errno;
            close_pair(pair);
            return -darwin_linux_errno(error);
        }
    }
    memcpy(ends, pair, sizeof(pair));
    return 0;
}

static int64_t eventfd_create(uint32_t initial, unsigned flags) {
    if (flags & ~(GUEST_EVENT_CLOEXEC | GUEST_EVENT_NONBLOCK | GUEST_EVENT_SEMAPHORE)) return -22;
    EventCounter *counter = calloc(1, sizeof(*counter));
    if (!counter) return -12;
    counter->object.kind = EVENT_COUNTER;
    counter->state = (GuestEventCounter){initial, !!(flags & GUEST_EVENT_SEMAPHORE)};
    counter->nonblocking = !!(flags & GUEST_EVENT_NONBLOCK);
    memset(counter->signals, -1, sizeof(counter->signals));
    int error = pthread_cond_init(&counter->changed, NULL);
    if (error) {
        free(counter);
        return -darwin_linux_errno(error);
    }
    int result = init_signal(counter->signals[0]);
    if (!result) result = init_signal(counter->signals[1]);
    if (!result && initial) result = signal_pair(counter->signals[0], 1);
    if (!result) result = signal_pair(counter->signals[1], 1);
    if (result) {
        close_pair(counter->signals[0]);
        close_pair(counter->signals[1]);
        pthread_cond_destroy(&counter->changed);
        free(counter);
        return result;
    }
    return install_object(&counter->object, flags);
}

static int replace_counter(EventCounter *counter, GuestEventCounter next, int writing) {
    uint32_t before = guest_event_counter_ready(counter->state);
    uint32_t after = guest_event_counter_ready(next);
    uint32_t notify = writing ? GUEST_EVENT_IN : GUEST_EVENT_OUT;
    if (counter->edge_watches && (before & after & notify)) {
        // Linux eventfd wakes epoll again after a successful write/read even
        // when the eventfd was already readable/writable. Rearm EV_CLEAR.
        const int *ends = counter->signals[!writing];
        int error = signal_pair(ends, 0);
        if (!error) error = signal_pair(ends, 1);
        if (error) return error;
    }
    for (int index = 0; index < 2; ++index) {
        uint32_t bit = index ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
        if (!((before ^ after) & bit)) continue;
        int error = signal_pair(counter->signals[index], !!(after & bit));
        if (error) {
            if (index && ((before ^ after) & GUEST_EVENT_IN))
                signal_pair(counter->signals[0], !!(before & GUEST_EVENT_IN));
            return error;
        }
    }
    if (counter->state.value != next.value) {
        counter->state = next;
        pthread_cond_broadcast(&counter->changed);
    }
    return 0;
}

int64_t darwin_timerfd_create(uint64_t clock, uint64_t flags) {
    if ((clock != 0 && clock != 1 && clock != 7) || flags & ~(uint64_t)(GUEST_EVENT_CLOEXEC | GUEST_EVENT_NONBLOCK))
        return -22;
    int fd = kqueue();
    if (fd < 0) return -darwin_linux_errno(errno);
    EventTimer *timer = calloc(1, sizeof(*timer));
    if (!timer || fcntl(fd, F_SETFD, FD_CLOEXEC)) {
        int error = timer ? errno : ENOMEM;
        free(timer);
        close(fd);
        return -darwin_linux_errno(error);
    }
    *timer = (EventTimer){.object.kind = EVENT_TIMER, .queue = fd, .nonblocking = !!(flags & GUEST_EVENT_NONBLOCK),
                         .clock = clock == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC_RAW};
    return install_object(&timer->object, (unsigned)flags);
}

static EventTimer *timer_at(int fd) {
    EventObject *object = object_at(fd);
    return object && object->kind == EVENT_TIMER ? (EventTimer *)object : NULL;
}

enum { TIMER_SECOND = 1000000000 };
static void timer_to_timespec(uint64_t value, int64_t result[2]) {
    result[0] = value / TIMER_SECOND;
    result[1] = value % TIMER_SECOND;
}

static int timer_from_timespec(const int64_t input[2], uint64_t *value) {
    if (input[0] < 0 || input[1] < 0 || input[1] >= TIMER_SECOND ||
        (uint64_t)input[0] > (INT64_MAX - (uint64_t)input[1]) / TIMER_SECOND) return 0;
    *value = (uint64_t)input[0] * TIMER_SECOND + (uint64_t)input[1];
    return 1;
}

static void timer_state(EventTimer *timer, int64_t state[4]) {
    uint64_t now = clock_gettime_nsec_np(timer->deadline_clock);
    uint64_t remaining = timer->deadline > now ? timer->deadline - now : 0;
    if (!remaining && timer->deadline && timer->interval)
        remaining = timer->interval - (now - timer->deadline) % timer->interval;
    timer_to_timespec(timer->interval, state);
    timer_to_timespec(remaining, state + 2);
}

static int timer_arm(EventTimer *timer, uint64_t deadline, clockid_t clock) {
    uint64_t now = clock_gettime_nsec_np(clock);
    uint64_t delay = deadline > now ? deadline - now : 1;
    struct kevent change;
    EV_SET(&change, 1, EVFILT_TIMER, deadline ? EV_ADD | EV_ONESHOT : EV_DELETE,
           NOTE_NSECONDS, (intptr_t)delay, NULL);
    if (kevent(timer->queue, &change, 1, NULL, 0, NULL) && (deadline || errno != ENOENT))
        return -darwin_linux_errno(errno);
    timer->deadline = deadline;
    timer->deadline_clock = clock;
    return 0;
}

int64_t darwin_timerfd_get(int fd, uint64_t output) {
    EventTimer *timer = timer_at(fd);
    if (!timer) return guest_fd_get(events.files, fd) ? -22 : -9;
    int64_t state[4];
    if (guest_memory_prefix(events.memory, (GuestAddress){output}, sizeof(state), GUEST_WRITE) != sizeof(state)) return -14;
    timer_state(timer, state);
    memcpy(guest_memory_data(events.memory, output), state, sizeof(state));
    return 0;
}

int64_t darwin_timerfd_set(int fd, uint64_t flags, uint64_t input, uint64_t previous) {
    EventTimer *timer = timer_at(fd);
    if (!timer) return guest_fd_get(events.files, fd) ? -22 : -9;
    if (flags & ~UINT64_C(1)) return -22;
    int64_t state[4];
    if (guest_memory_prefix(events.memory, (GuestAddress){input}, sizeof(state), GUEST_READ) != sizeof(state) ||
        (previous && guest_memory_prefix(events.memory, (GuestAddress){previous}, sizeof(state), GUEST_WRITE) != sizeof(state))) return -14;
    memcpy(state, guest_memory_data(events.memory, input), sizeof(state));
    uint64_t interval, deadline;
    if (!timer_from_timespec(state, &interval) || !timer_from_timespec(state + 2, &deadline)) return -22;
    clockid_t clock = flags ? timer->clock : CLOCK_MONOTONIC_RAW;
    if (deadline && !flags) deadline += clock_gettime_nsec_np(clock);
    if (previous) timer_state(timer, state);
    int error = timer_arm(timer, deadline, clock);
    if (error) return error;
    timer->interval = interval;
    if (previous) memcpy(guest_memory_data(events.memory, previous), state, sizeof(state));
    return 0;
}

static int64_t timer_read(EventTimer *timer, void *buffer) {
    for (;;) {
        struct kevent event;
        int ready = kevent(timer->queue, NULL, 0, &event, 1, &(struct timespec){0});
        if (ready < 0) return -darwin_linux_errno(errno);
        if (ready) {
            uint64_t count = 1;
            uint64_t now = clock_gettime_nsec_np(timer->deadline_clock);
            if (timer->interval && timer->deadline) {
                if (now > timer->deadline) count += (now - timer->deadline) / timer->interval;
                int error = timer_arm(timer, timer->deadline + count * timer->interval, timer->deadline_clock);
                if (error) return error;
            } else timer->deadline = 0;
            memcpy(buffer, &count, sizeof(count));
            return sizeof(count);
        }
        if (timer->nonblocking) return -11;
        struct pollfd wait = {timer->queue, POLLIN, 0};
        exec_host_block();
        pthread_mutex_unlock(events.lock);
        int result = poll(&wait, 1, -1);
        int error = errno;
        pthread_mutex_lock(events.lock);
        exec_host_unblock();
        if (result < 0) return -darwin_linux_errno(error);
    }
}

// read and write of a counter or a timer: one 8-byte value; they wait with the process lock
// dropped unless the object is nonblocking.
static int64_t event_io(EventObject *object, void *buffer, size_t size, int writing) {
    if (object->kind == EVENT_TIMER)
        return writing || size < sizeof(uint64_t) ? -22 : timer_read((EventTimer *)object, buffer);
    if (object->kind != EVENT_COUNTER || size < sizeof(uint64_t) || (writing && size != sizeof(uint64_t)))
        return -22;
    EventCounter *counter = (EventCounter *)object;
    uint64_t value;
    if (writing) memcpy(&value, buffer, sizeof(value));
    int result;
    while (1) {
        GuestEventCounter next = counter->state;
        result = writing ? guest_event_counter_write(&next, value) : guest_event_counter_read(&next, &value);
        if (result == -11 && !counter->nonblocking) {
            exec_host_block();
            int error = pthread_cond_wait(&counter->changed, events.lock);
            exec_host_unblock();
            if (error) { result = -darwin_linux_errno(error); break; }
            continue;
        }
        if (!result) result = replace_counter(counter, next, writing);
        if (!result && !writing) memcpy(buffer, &value, sizeof(value));
        break;
    }
    return result ? result : (int64_t)sizeof(value);
}

static int64_t event_read(void *object, void *buffer, size_t size, unsigned flags) {
    (void)flags;
    return event_io(object, buffer, size, 0);
}

static int64_t event_write(void *object, const void *buffer, size_t size, unsigned flags) {
    (void)flags;
    return event_io(object, (void *)buffer, size, 1);
}

// Linux's anonymous event inodes seek nowhere (noop_llseek).
static int64_t event_lseek(void *object, int64_t offset, int whence) {
    (void)object, (void)offset, (void)whence;
    return 0;
}

static const KernelFileOps event_file_ops = {
    .check_empty_read = 1,
    .check_empty_write = 1,
    .read = event_read,
    .write = event_write,
    .lseek = event_lseek,
    .get_flags = event_get_flags,
    .set_flags = event_set_flags,
};

const GuestFdEventOps darwin_fd_events = {
    .create = epoll_create, .counter = eventfd_create, .control = epoll_control, .wait = epoll_wait,
    .poll = poll_files,
};

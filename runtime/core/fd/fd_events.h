#ifndef ELF_RUNTIME_FD_EVENTS_H
#define ELF_RUNTIME_FD_EVENTS_H

#include <stddef.h>
#include "core/fd/fd_table.h"

enum {
    GUEST_EVENT_IN = 0x001, GUEST_EVENT_PRI = 0x002, GUEST_EVENT_OUT = 0x004,
    GUEST_EVENT_ERR = 0x008, GUEST_EVENT_HUP = 0x010, GUEST_EVENT_RDHUP = 0x2000,
    GUEST_EVENT_RDNORM = 0x040, GUEST_EVENT_WRNORM = 0x100, GUEST_EVENT_WRBAND = 0x200,
    GUEST_EVENT_DEFAULT_POLL = GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_OUT | GUEST_EVENT_WRNORM,
    GUEST_EVENT_ADD = 1, GUEST_EVENT_DEL = 2, GUEST_EVENT_MOD = 3,
    GUEST_EVENT_SEMAPHORE = 1, GUEST_EVENT_NONBLOCK = 04000, GUEST_EVENT_CLOEXEC = 02000000,
};

// Providers such as pipes and sockets report normal data readiness in both forms.
static inline uint32_t guest_poll_with_normal(uint32_t ready) {
    if (ready & GUEST_EVENT_IN) ready |= GUEST_EVENT_RDNORM;
    if (ready & GUEST_EVENT_OUT) ready |= GUEST_EVENT_WRNORM;
    return ready;
}

#define GUEST_EVENT_EDGE UINT32_C(0x80000000)
#define GUEST_EVENT_ONESHOT UINT32_C(0x40000000)

typedef struct {
    uint32_t flags;
    uint64_t data;
} GuestFdEvent;

typedef struct {
    int32_t fd;
    uint16_t events, revents;
} GuestPollFd;

// Additional readiness supplied by a guest ABI, e.g. kqueue process
// watches. Scan merges bits into revents and counts newly ready entries.
// With a blocker it also subscribes under the same lock as the scan.
// The caller pairs each such scan with disarm, including on an immediate hit.
struct KernelThreadBlocker;
typedef struct {
    void *context;
    size_t (*scan)(void *context, GuestPollFd *fds, size_t count, struct KernelThreadBlocker *blocker);
    void (*disarm)(void *context);
} GuestPollSource;

// Each works on the descriptors of the calling process, `files` (its KernelProcess.files): where several
// guest processes share a host process, they share these operations, not a descriptor table.
typedef struct GuestFdEventOps {
    int64_t (*create)(GuestFdTable *files, unsigned flags);
    int64_t (*counter)(GuestFdTable *files, uint32_t initial, unsigned flags);
    int64_t (*control)(GuestFdTable *files, int queue, int operation, int fd, GuestFdEvent event);
    // Absolute guest monotonic time in ns, 0 for a nonblocking check or -1 for no deadline.
    int64_t (*wait)(GuestFdTable *files, int queue, GuestFdEvent *events, size_t capacity, int64_t deadline_ns);
    // Optional: same as wait, but returns 0 immediately if *wake_gen != seen_gen (race-free wakeup
    // for virtual filters multiplexed onto an epoll queue, e.g. Darwin kqueue EVFILT_USER).
    int64_t (*wait_gen)(GuestFdTable *files, int queue, GuestFdEvent *events, size_t capacity, int64_t deadline_ns,
                        const uint32_t *wake_gen, uint32_t seen_gen);
    // Optional: wakes waiters sleeping in wait/wait_gen on `queue` (or all queues when queue < 0).
    void (*wake)(GuestFdTable *files, int queue);
    int64_t (*poll)(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns);
    int64_t (*poll_with)(GuestFdTable *files, GuestPollFd *fds, size_t count, int64_t *remaining_ns,
                         const GuestPollSource *source);
} GuestFdEventOps;

typedef struct GuestFdWatch {
    struct GuestFdWatch *next;
    // Borrowed. The file's finalizer removes these interests before releasing the provider.
    const GuestFileDescription *file;
    uintptr_t token;
    int fd;
    GuestFdEvent event;
    void *native;
} GuestFdWatch;

typedef struct {
    GuestFdWatch *head;
    uintptr_t next_token;
    uint32_t additional_flags;
    int (*attach)(void *queue, GuestFdWatch *watch, GuestFdResource resource);
    void (*detach)(void *queue, GuestFdWatch *watch);
    void *queue;
} GuestFdWatches;

// The caller serializes register, remove and event lookup with its FD table.
// A backend must roll back a failed attach and may return readiness by token.
int guest_fd_watch_control(GuestFdWatches *watches, const GuestFdTable *files,
                           int operation, int fd, GuestFdEvent event);
void guest_fd_watch_close(GuestFdWatches *watches, const GuestFileDescription *file);
const GuestFdWatch *guest_fd_watch_find(const GuestFdWatches *watches, uintptr_t token);
GuestFdEvent guest_fd_watch_event(const GuestFdWatch *watch, uint32_t flags);

typedef struct {
    uint64_t value;
    int semaphore;
} GuestEventCounter;

uint32_t guest_event_counter_ready(GuestEventCounter counter);
int guest_event_counter_read(GuestEventCounter *counter, uint64_t *value);
int guest_event_counter_write(GuestEventCounter *counter, uint64_t value);

#endif

#ifndef ELF_RUNTIME_CORE_SHARED_EVENTS_H
#define ELF_RUNTIME_CORE_SHARED_EVENTS_H

#include "core/event/wake.h"
#include "core/event/host_ready.h"
#include "core/fd/fd_events.h"
#include "core/instance/instance_limits.h"
#include "core/instance/slot_pool.h"

enum { KERNEL_EVENT_COUNTER = 1, KERNEL_EVENT_TIMER, KERNEL_EVENT_EPOLL };
enum { KERNEL_EPOLL_EVENT, KERNEL_EPOLL_HOST, KERNEL_EPOLL_FIFO, KERNEL_EPOLL_UNIX };

// The epoll watches of one source (an eventfd or timerfd, a FIFO, a unix endpoint, a host file),
// across every epoll of the instance, chained through KernelSharedEpollWatch.source_prev and
// source_next under the events lock: whom a change of the source wakes. An epoll_wait whose
// watches are all on such lists sleeps on its own epoll's wake point alone, and a change elsewhere
// in the instance does not wake it. `head` is read without the lock to skip a source no one watches.
typedef struct {
    _Atomic uint32_t head;
    uint32_t tail;
} KernelEpollSourceList;

typedef struct {
    int creation_clockid;
    uint8_t armed;
    uint8_t deadline_clockid; // Relative realtime timers use monotonic deadlines.
    uint8_t cancel_on_set;
    uint8_t cancelled;
    int64_t expiry_ns;
    int64_t interval_ns;
    uint64_t pending_expirations;
} KernelSharedTimer;

typedef struct {
    KernelWakePoint wake;
    KernelObjectId id;
    unsigned kind;
    unsigned flags;
    uint32_t watch_head; // its watches, linked by `next` and `prev`
    // Its idle watches (KernelSharedEpollWatch.idle), off `watch_head`, linked the same way.
    // A wait does not look at them; their source's change puts them back.
    uint32_t idle_head;
    KernelEpollSourceList watchers; // the watches of this event as a source
    uint32_t wait_head; // Blocking epoll_wait calls on this epoll description.
    union {
        GuestEventCounter counter;
        KernelSharedTimer timer;
        uint32_t epoll_read_generation;
    };
} KernelEventRecord;

typedef struct {
    uint64_t in, out;
    uint32_t ready;
} KernelEpollObservation;

typedef struct {
    uint32_t next;
    int fd;
    KernelObjectId target;
    GuestFdEvent event;
    KernelEpollObservation delivered;
    KernelEpollObservation nested; // Readiness reported to enclosing epolls.
    KernelObjectId epoll;  // the epoll it belongs to
    uint32_t epoll_slot;   // 1-based slot of `epoll` in KernelSharedEvents.records
    uint32_t target_slot;  // 1-based slot of `target` in KernelSharedEvents.records (for KERNEL_EPOLL_EVENT)
    KernelObjectId source; // the list it is on (KernelEpollSourceList): for a FIFO the queue, else the target
    uint32_t source_prev, source_next;
    uint8_t armed, initial_edge, exclusive, target_kind;
    uint8_t exclusive_queued, exclusive_access;
    uint8_t linked;    // on its source's list: changes of the source wake its epoll
    uint8_t selective; // EPOLLEXCLUSIVE on a source that reports its ready masks (a FIFO, an eventfd)
    // Its epoll_wait found it not ready, and its source has told of no change since: it is on its
    // epoll's idle list (KernelEventRecord.idle_head), which
    // shared_epoll_collect does not walk, until source_notify puts it back on `watch_head`.
    uint8_t idle;
    uint32_t prev; // the one before it on its epoll's watch or idle list
} KernelSharedEpollWatch;

typedef struct {
    uint32_t next;
    int32_t pid;
    uint32_t wake_generation;
} KernelSharedEpollWait;

typedef struct {
    KernelEpollSourceList watchers;
    uint32_t generation;
} KernelEpollFifoSource;

// A unix endpoint's or host file's list, which is valid while `generation` is its target's.
typedef struct {
    KernelEpollSourceList watchers;
    uint32_t generation;
} KernelEpollTargetSource;

typedef struct {
    _Atomic uint32_t lock;
    _Atomic uint8_t realtime_monitored;
    KernelWakePoint changed;
    KernelWakePoint host_requests;
    KernelWakePoint channel_space;
    KernelWakePoint channel_notify; // channel death
    KernelWakePoint channel_writable; // armed send-possible notifications
    uint64_t host_poll_epoch;
    uint32_t watches_used, watches_free;
    uint32_t waits_used, waits_free;
    uint32_t host_ready_used; // high-water mark + 1 of host_ready[] indices touched
    KERNEL_SLOT_POOL_STORAGE(record_pool, KERNEL_EVENTS);
    KernelEventRecord records[KERNEL_EVENTS];
    KernelHostReady host_ready[KERNEL_OBJECTS];
    KernelEpollFifoSource fifo_sources[KERNEL_INSTANCE_FIFOS];
    KernelEpollTargetSource unix_sources[KERNEL_UNIX_ENDPOINTS]; // by endpoint
    KernelEpollTargetSource host_sources[KERNEL_OBJECTS];        // by host_ready index
    KernelSharedEpollWatch watches[KERNEL_INSTANCE_EPOLL_WATCHES];
    KernelSharedEpollWait waits[KERNEL_INSTANCE_EPOLL_WAITERS];
} KernelSharedEvents;

void kernel_shared_epoll_reap(struct Instance *instance);
void kernel_shared_epoll_host_closed(struct Instance *instance, KernelObjectId target);
void kernel_shared_epoll_socket_local(struct Instance *instance, KernelObjectId target, uint32_t ref);
// A shared queue changed after its lock was released. Zero direction refreshes readiness.
void kernel_shared_epoll_fifo_changed(struct Instance *instance, KernelObjectId source, uint32_t direction,
                                      int broadcast);
// Unix endpoint `endpoint`'s readiness rose by `events` (GUEST_EVENT_*): the epolls that watch it
// wake. Without the events lock held.
void kernel_shared_epoll_unix_changed(struct Instance *instance, uint32_t endpoint, uint32_t events);
// The same for a host file's shared readiness (KernelHostReady `id`), with the events lock held.
void kernel_shared_epoll_host_changed_locked(struct Instance *instance, KernelObjectId id, uint32_t events);
// The instance's host broker has subscribed to discontinuous wall-clock changes.
void kernel_timerfd_monitor_realtime(struct Instance *instance);
void kernel_timerfd_realtime_changed(struct Instance *instance);

#endif

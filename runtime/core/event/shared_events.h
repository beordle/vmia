#ifndef ELF_RUNTIME_CORE_SHARED_EVENTS_H
#define ELF_RUNTIME_CORE_SHARED_EVENTS_H

#include "core/event/wake.h"
#include "core/event/host_ready.h"
#include "core/fd/fd_events.h"
#include "core/instance/instance_limits.h"

enum { KERNEL_EVENT_COUNTER = 1, KERNEL_EVENT_TIMER, KERNEL_EVENT_EPOLL };
enum { KERNEL_EPOLL_EVENT, KERNEL_EPOLL_HOST, KERNEL_EPOLL_FIFO, KERNEL_EPOLL_UNIX };

typedef struct {
    _Atomic uint32_t head;
    uint32_t tail;
} KernelEpollExclusiveList;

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
    uint32_t watch_head;
    KernelEpollExclusiveList exclusive_waiters;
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
    KernelObjectId exclusive_epoll;
    KernelObjectId exclusive_source;
    uint32_t exclusive_prev, exclusive_next;
    uint8_t armed, initial_edge, exclusive, target_kind;
    uint8_t exclusive_queued, exclusive_access;
} KernelSharedEpollWatch;

typedef struct {
    uint32_t next;
    int32_t pid;
    uint32_t wake_generation;
} KernelSharedEpollWait;

typedef struct {
    KernelEpollExclusiveList waiters;
    uint32_t generation;
} KernelEpollFifoSource;

typedef struct {
    _Atomic uint32_t lock;
    _Atomic uint8_t realtime_monitored;
    KernelWakePoint changed;
    KernelWakePoint host_requests;
    uint64_t host_poll_epoch;
    uint32_t watches_used, watches_free;
    uint32_t waits_used, waits_free;
    KernelEventRecord records[KERNEL_OBJECTS];
    KernelHostReady host_ready[KERNEL_OBJECTS];
    KernelEpollFifoSource fifo_sources[KERNEL_INSTANCE_FIFOS];
    KernelSharedEpollWatch watches[KERNEL_INSTANCE_EPOLL_WATCHES];
    KernelSharedEpollWait waits[KERNEL_INSTANCE_EPOLL_WAITERS];
} KernelSharedEvents;

void kernel_shared_epoll_reap(struct Instance *instance);
void kernel_shared_epoll_host_closed(struct Instance *instance, KernelObjectId target);
// A shared queue changed after its lock was released. Zero direction refreshes readiness.
void kernel_shared_epoll_fifo_changed(struct Instance *instance, KernelObjectId source, uint32_t direction,
                                      int broadcast);
// The instance's host broker has subscribed to discontinuous wall-clock changes.
void kernel_timerfd_monitor_realtime(struct Instance *instance);
void kernel_timerfd_realtime_changed(struct Instance *instance);

#endif

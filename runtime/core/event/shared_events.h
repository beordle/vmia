#ifndef ELF_RUNTIME_CORE_SHARED_EVENTS_H
#define ELF_RUNTIME_CORE_SHARED_EVENTS_H

#include "core/event/wake.h"
#include "core/event/host_ready.h"
#include "core/fd/fd_events.h"
#include "core/instance/instance_limits.h"

enum { KERNEL_EVENT_COUNTER = 1, KERNEL_EVENT_TIMER, KERNEL_EVENT_EPOLL };
enum { KERNEL_EPOLL_EVENT, KERNEL_EPOLL_HOST, KERNEL_EPOLL_FIFO, KERNEL_EPOLL_UNIX };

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
    union {
        GuestEventCounter counter;
        KernelSharedTimer timer;
    };
} KernelEventRecord;

typedef struct {
    uint32_t next;
    int fd;
    KernelObjectId target;
    GuestFdEvent event;
    uint64_t seen_in, seen_out;
    uint32_t last_ready;
    uint8_t armed, initial_edge, exclusive, target_kind;
} KernelSharedEpollWatch;

typedef struct {
    _Atomic uint32_t lock;
    _Atomic uint8_t realtime_monitored;
    KernelWakePoint changed;
    KernelWakePoint host_requests;
    uint64_t host_poll_epoch;
    uint32_t watches_used, watches_free;
    KernelEventRecord records[KERNEL_OBJECTS];
    KernelHostReady host_ready[KERNEL_OBJECTS];
    KernelSharedEpollWatch watches[KERNEL_INSTANCE_EPOLL_WATCHES];
} KernelSharedEvents;

void kernel_shared_epoll_reap(struct Instance *instance);
void kernel_shared_epoll_host_closed(struct Instance *instance, KernelObjectId target);
// The instance's host broker has subscribed to discontinuous wall-clock changes.
void kernel_timerfd_monitor_realtime(struct Instance *instance);
void kernel_timerfd_realtime_changed(struct Instance *instance);

#endif

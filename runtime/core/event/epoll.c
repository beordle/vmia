#include "epoll.h"
#include "../errno_map.h"
#include "../snapshot.h"
#include "../socket.h"
#include "../sys_signal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <ws2tcpip.h>
#endif

enum {
    EPOLL_NSEC_PER_SEC = 1000000000LL,
    LINUX_TFD_TIMER_ABSTIME = 1,
    LINUX_POLLNVAL = 0x020,
    LINUX_POLLRDNORM = 0x040,
    LINUX_POLLWRNORM = 0x100,
};

// ============================================================================
// 1. Pure Core KernelEventfd (GUEST_FILE_KERNEL)
// ============================================================================

typedef struct {
    KernelMutex lock; // Level 5
    KernelWaiterQueue waiters; // Level 7
    GuestEventCounter state;
    unsigned open_flags;
} KernelEventfd;

// A signal the calling thread can take ends a wait that found nothing, with EINTR.
static int signal_pending(void) { return kernel_current && kernel_signal_deliverable(kernel_current) != 0; }

static int64_t eventfd_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    if (len < sizeof(uint64_t)) return -LINUX_EINVAL;
    KernelEventfd *ev = obj;
    uint64_t value = 0;
    kernel_mutex_lock(&ev->lock);
    int err = guest_event_counter_read(&ev->state, &value);
    kernel_mutex_unlock(&ev->lock);
    if (err) return err;
    memcpy(buf, &value, sizeof(value));
    kernel_wq_notify(&ev->waiters, GUEST_EVENT_OUT);
    return (int64_t)sizeof(value);
}

static int64_t eventfd_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    if (len < sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t value = 0;
    memcpy(&value, buf, sizeof(value));
    KernelEventfd *ev = obj;
    kernel_mutex_lock(&ev->lock);
    int err = guest_event_counter_write(&ev->state, value);
    kernel_mutex_unlock(&ev->lock);
    if (err) return err;
    kernel_wq_notify(&ev->waiters, GUEST_EVENT_IN);
    return (int64_t)sizeof(value);
}

static uint32_t eventfd_poll_mask(void *obj) {
    KernelEventfd *ev = obj;
    kernel_mutex_lock(&ev->lock);
    uint32_t mask = guest_event_counter_ready(ev->state);
    kernel_mutex_unlock(&ev->lock);
    return mask;
}

static KernelWaiterQueue *eventfd_wait_queue(void *obj, int for_write) {
    (void)for_write;
    return &((KernelEventfd *)obj)->waiters;
}

static int eventfd_get_flags(void *obj) {
    return (int)((KernelEventfd *)obj)->open_flags;
}

static int eventfd_set_flags(void *obj, unsigned open_flags) {
    KernelEventfd *ev = obj;
    ev->open_flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    return 0;
}

static int eventfd_stat(void *obj, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = (uint64_t)(uintptr_t)obj;
    out->mode = 0600u;
    out->nlink = 1;
    out->uid = 1000;
    out->gid = 1000;
    out->blksize = 4096;
    return 0;
}

static void eventfd_close(void *obj) {
    KernelEventfd *ev = obj;
    kernel_wq_destroy(&ev->waiters);
    kernel_mutex_destroy(&ev->lock);
    free(ev);
}

static int eventfd_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("eventfd", out, cap);
}

// Snapshot: the counter, whether it counts as a semaphore, and the open flags.
static int eventfd_snapshot(void *obj, SnapshotWriter *out) {
    KernelEventfd *ev = obj;
    kernel_mutex_lock(&ev->lock);
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_EVENTFD);
    snapshot_put_u64(out, ev->state.value);
    snapshot_put_u8(out, (uint8_t)ev->state.semaphore);
    snapshot_put_u32(out, ev->open_flags);
    kernel_mutex_unlock(&ev->lock);
    return 0;
}

static const KernelFileOps eventfd_ops = {
    .scope = KSCOPE_PROCESS,
    .snapshot = eventfd_snapshot,
    .read = eventfd_read,
    .write = eventfd_write,
    .poll_mask = eventfd_poll_mask,
    .wait_queue = eventfd_wait_queue,
    .set_flags = eventfd_set_flags,
    .get_flags = eventfd_get_flags,
    .stat = eventfd_stat,
    .describe = eventfd_describe,
    .close = eventfd_close,
};

static KernelEventfd *eventfd_new(GuestEventCounter state, unsigned open_flags) {
    KernelEventfd *ev = calloc(1, sizeof(*ev));
    if (!ev) return NULL;
    kernel_mutex_init(&ev->lock);
    kernel_wq_init(&ev->waiters);
    ev->state = state;
    ev->open_flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    return ev;
}

int64_t kernel_eventfd_create(GuestFdTable *table, uint32_t initial, unsigned flags) {
    unsigned valid = GUEST_EVENT_SEMAPHORE | KOPEN_NONBLOCK | KOPEN_CLOEXEC;
    if (flags & ~valid) return -LINUX_EINVAL;
    KernelEventfd *ev = eventfd_new((GuestEventCounter){.value = initial, .semaphore = !!(flags & GUEST_EVENT_SEMAPHORE)},
                                    flags);
    if (!ev) return -LINUX_ENOMEM;
    return guest_fd_add(table, (GuestFdResource){.metadata = ev, .kind = GUEST_FILE_KERNEL, .ops = &eventfd_ops},
                        (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

static int eventfd_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    (void)restore;
    GuestEventCounter state = {.value = snapshot_get_u64(in)};
    state.semaphore = snapshot_get_u8(in) != 0;
    unsigned open_flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    KernelEventfd *ev = eventfd_new(state, open_flags);
    if (!ev) return -LINUX_ENOMEM;
    *out = (GuestFdResource){.metadata = ev, .kind = GUEST_FILE_KERNEL, .ops = &eventfd_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_eventfd_snapshot_kind = {KERNEL_SNAPSHOT_FILE_EVENTFD, 0, eventfd_restore, NULL};

// ============================================================================
// 2. Pure Core KernelTimerfd (zero background threads, folds into epoll/poll)
// ============================================================================

typedef struct {
    KernelMutex lock; // Level 5
    KernelWaiterQueue waiters; // Level 7
    int clockid; // 0 = CLOCK_REALTIME, 1 = CLOCK_MONOTONIC
    int armed;
    int64_t expiry_ns;
    int64_t interval_ns;
    unsigned open_flags;
} KernelTimerfd;

static int64_t timer_now_ns(int clockid) {
    return clockid == 0 ? kernel_clock_realtime_ns() : kernel_clock_monotonic_ns();
}

static int64_t timer_to_monotonic_ns(int clockid, int64_t target_ns) {
    if (clockid != 0) return target_ns;
    int64_t now_rt = kernel_clock_realtime_ns();
    int64_t now_mono = kernel_clock_monotonic_ns();
    int64_t delta = target_ns - now_rt;
    if (delta <= 0) return now_mono;
    return (now_mono > INT64_MAX - delta) ? INT64_MAX : now_mono + delta;
}

static int64_t timerfd_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    if (len < sizeof(uint64_t)) return -LINUX_EINVAL;
    KernelTimerfd *t = obj;
    uint64_t expirations = 0;
    kernel_mutex_lock(&t->lock);
    if (!t->armed) {
        kernel_mutex_unlock(&t->lock);
        return -LINUX_EAGAIN;
    }
    int64_t now = timer_now_ns(t->clockid);
    if (now < t->expiry_ns) {
        kernel_mutex_unlock(&t->lock);
        return -LINUX_EAGAIN;
    }
    if (t->interval_ns > 0) {
        int64_t late = now - t->expiry_ns;
        expirations = 1ULL + (uint64_t)(late / t->interval_ns);
        t->expiry_ns += (int64_t)expirations * t->interval_ns;
    } else {
        expirations = 1;
        t->armed = 0;
        t->expiry_ns = 0;
    }
    kernel_mutex_unlock(&t->lock);
    memcpy(buf, &expirations, sizeof(expirations));
    return (int64_t)sizeof(expirations);
}

static uint32_t timerfd_poll_mask(void *obj) {
    KernelTimerfd *t = obj;
    kernel_mutex_lock(&t->lock);
    int ready = t->armed && (timer_now_ns(t->clockid) >= t->expiry_ns);
    kernel_mutex_unlock(&t->lock);
    return ready ? GUEST_EVENT_IN : 0;
}

static KernelWaiterQueue *timerfd_wait_queue(void *obj, int for_write) {
    (void)for_write;
    return &((KernelTimerfd *)obj)->waiters;
}

static int64_t timerfd_next_deadline_ns(void *obj) {
    KernelTimerfd *t = obj;
    kernel_mutex_lock(&t->lock);
    if (!t->armed) {
        kernel_mutex_unlock(&t->lock);
        return -1;
    }
    int64_t dl = timer_to_monotonic_ns(t->clockid, t->expiry_ns);
    kernel_mutex_unlock(&t->lock);
    return dl;
}

static int timerfd_get_flags(void *obj) {
    return (int)((KernelTimerfd *)obj)->open_flags;
}

static int timerfd_set_flags(void *obj, unsigned open_flags) {
    KernelTimerfd *t = obj;
    t->open_flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    return 0;
}

static void timerfd_close(void *obj) {
    KernelTimerfd *t = obj;
    kernel_wq_destroy(&t->waiters);
    kernel_mutex_destroy(&t->lock);
    free(t);
}

static int timerfd_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("timerfd", out, cap);
}

// Snapshot: the clock, the expiry in that clock's time (the guest's monotonic clock, which a
// restore continues: core/clock.h) and the interval, and the open flags.
static int timerfd_snapshot(void *obj, SnapshotWriter *out) {
    KernelTimerfd *t = obj;
    kernel_mutex_lock(&t->lock);
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_TIMERFD);
    snapshot_put_u32(out, (uint32_t)t->clockid);
    snapshot_put_u8(out, (uint8_t)t->armed);
    snapshot_put_u64(out, (uint64_t)t->expiry_ns);
    snapshot_put_u64(out, (uint64_t)t->interval_ns);
    snapshot_put_u32(out, t->open_flags);
    kernel_mutex_unlock(&t->lock);
    return 0;
}

static const KernelFileOps timerfd_ops = {
    .scope = KSCOPE_PROCESS,
    .snapshot = timerfd_snapshot,
    .read = timerfd_read,
    .poll_mask = timerfd_poll_mask,
    .wait_queue = timerfd_wait_queue,
    .next_deadline_ns = timerfd_next_deadline_ns,
    .set_flags = timerfd_set_flags,
    .get_flags = timerfd_get_flags,
    .stat = eventfd_stat,
    .describe = timerfd_describe,
    .close = timerfd_close,
};

static int ts_to_ns(KernelTimespec ts, int64_t *out) {
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= EPOLL_NSEC_PER_SEC) return -LINUX_EINVAL;
    if (ts.sec > (INT64_MAX - ts.nsec) / EPOLL_NSEC_PER_SEC) return -LINUX_EINVAL;
    *out = ts.sec * EPOLL_NSEC_PER_SEC + ts.nsec;
    return 0;
}

static KernelTimespec ns_to_ts(int64_t ns) {
    if (ns <= 0) return (KernelTimespec){0, 0};
    return (KernelTimespec){ns / EPOLL_NSEC_PER_SEC, ns % EPOLL_NSEC_PER_SEC};
}

static KernelTimerfd *timerfd_new(int clockid, unsigned open_flags) {
    KernelTimerfd *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    kernel_mutex_init(&t->lock);
    kernel_wq_init(&t->waiters);
    t->clockid = (clockid == 0) ? 0 : 1;
    t->open_flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    return t;
}

static int timerfd_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    (void)restore;
    int clockid = (int)snapshot_get_u32(in);
    int armed = snapshot_get_u8(in) != 0;
    int64_t expiry_ns = (int64_t)snapshot_get_u64(in);
    int64_t interval_ns = (int64_t)snapshot_get_u64(in);
    unsigned open_flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    KernelTimerfd *t = timerfd_new(clockid, open_flags);
    if (!t) return -LINUX_ENOMEM;
    t->armed = armed;
    t->expiry_ns = expiry_ns;
    t->interval_ns = interval_ns;
    *out = (GuestFdResource){.metadata = t, .kind = GUEST_FILE_KERNEL, .ops = &timerfd_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_timerfd_snapshot_kind = {KERNEL_SNAPSHOT_FILE_TIMERFD, 0, timerfd_restore, NULL};

int64_t kernel_timerfd_create(GuestFdTable *table, int clockid, unsigned flags) {
    if (clockid != 0 && clockid != 1 && clockid != 7) return -LINUX_EINVAL;
    if (flags & ~(unsigned)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    KernelTimerfd *t = timerfd_new(clockid, flags);
    if (!t) return -LINUX_ENOMEM;
    return guest_fd_add(table, (GuestFdResource){.metadata = t, .kind = GUEST_FILE_KERNEL, .ops = &timerfd_ops},
                        (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

int64_t kernel_timerfd_settime(GuestFdTable *table, int fd, int flags,
                               const KernelTimespec new_val[2], KernelTimespec old_val[2]) {
    if (flags & ~LINUX_TFD_TIMER_ABSTIME) return -LINUX_EINVAL;
    const GuestFdResource *res = guest_fd_get(table, fd);
    if (!res) return -LINUX_EBADF;
    if (res->kind != GUEST_FILE_KERNEL || res->ops != &timerfd_ops) return -LINUX_EINVAL;
    int64_t interval_ns = 0, value_ns = 0;
    int err = ts_to_ns(new_val[0], &interval_ns);
    if (!err) err = ts_to_ns(new_val[1], &value_ns);
    if (err) return err;

    KernelTimerfd *t = res->metadata;
    kernel_mutex_lock(&t->lock);
    int64_t now = timer_now_ns(t->clockid);
    if (old_val) {
        old_val[0] = ns_to_ts(t->interval_ns);
        old_val[1] = t->armed ? ns_to_ts(t->expiry_ns > now ? t->expiry_ns - now : 1) : (KernelTimespec){0, 0};
    }
    if (value_ns == 0) {
        t->armed = 0;
        t->expiry_ns = 0;
        t->interval_ns = 0;
    } else {
        t->armed = 1;
        t->interval_ns = interval_ns;
        if (flags & LINUX_TFD_TIMER_ABSTIME) t->expiry_ns = value_ns;
        else t->expiry_ns = (now > INT64_MAX - value_ns) ? INT64_MAX : now + value_ns;
    }
    kernel_mutex_unlock(&t->lock);
    kernel_wq_notify(&t->waiters, GUEST_EVENT_IN);
    return 0;
}

int64_t kernel_timerfd_gettime(GuestFdTable *table, int fd, KernelTimespec cur_val[2]) {
    const GuestFdResource *res = guest_fd_get(table, fd);
    if (!res) return -LINUX_EBADF;
    if (res->kind != GUEST_FILE_KERNEL || res->ops != &timerfd_ops) return -LINUX_EINVAL;
    KernelTimerfd *t = res->metadata;
    kernel_mutex_lock(&t->lock);
    int64_t now = timer_now_ns(t->clockid);
    cur_val[0] = ns_to_ts(t->interval_ns);
    cur_val[1] = t->armed ? ns_to_ts(t->expiry_ns > now ? t->expiry_ns - now : 1) : (KernelTimespec){0, 0};
    kernel_mutex_unlock(&t->lock);
    return 0;
}

int64_t kernel_timerfd_settime_guest(GuestFdTable *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelTimespec new_val[2], old_val[2];
    if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(new_val), GUEST_READ) != sizeof(new_val))
        return -LINUX_EFAULT;
    if (args[3] && guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(old_val), GUEST_WRITE) != sizeof(old_val))
        return -LINUX_EFAULT;
    memcpy(new_val, guest_memory_data(memory, args[2]), sizeof(new_val));
    int64_t rc = kernel_timerfd_settime(files, (int)(uint32_t)args[0], (int)(uint32_t)args[1], new_val,
                                        args[3] ? old_val : NULL);
    if (rc == 0 && args[3])
        memcpy(guest_memory_data(memory, args[3]), old_val, sizeof(old_val));
    return rc;
}

int64_t kernel_timerfd_gettime_guest(GuestFdTable *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelTimespec cur_val[2];
    if (guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(cur_val), GUEST_WRITE) != sizeof(cur_val))
        return -LINUX_EFAULT;
    int64_t rc = kernel_timerfd_gettime(files, (int)(uint32_t)args[0], cur_val);
    if (rc == 0)
        memcpy(guest_memory_data(memory, args[1]), cur_val, sizeof(cur_val));
    return rc;
}

// ============================================================================
// 3. Unified KernelEpoll + Dual-Path Windows Wakeup (CV vs WSAPoll+self-wake)
// ============================================================================

typedef struct EpollWatch {
    struct EpollWatch *next;
    const GuestFileDescription *file;
    int fd;
    GuestFdEvent event;
    int armed;
    int initial_edge;
    uint64_t seen_gen_rd;
    uint64_t seen_gen_wr;
    // Edge-triggered: the events last reported that have stayed ready since (a bit leaves when
    // its event is no longer ready, so that its next readiness is an edge again).
    uint32_t last_delivered_mask;
    // Edge-triggered: the events that were ready but not reported (no edge) when the wait last
    // looked. A host wait for them would return at once, since the host's readiness is level.
    uint32_t suppressed_mask;
    int exclusive; // added with EPOLLEXCLUSIVE, which no EPOLL_CTL_MOD may change
} EpollWatch;

struct KernelEpoll {
    KernelEpoll *next;
    KernelEpollRegistry *reg;
    KernelWaiterQueue ctrl_wq; // Notified on epoll_ctl / watched file destroy
    EpollWatch *watches;
    size_t watch_count;
};

static const KernelFileOps epoll_ops;

// KernelEpollRegistry.destroying.
static void destroy_lock(KernelEpollRegistry *reg) {
    while (__atomic_exchange_n(&reg->destroying, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&reg->destroying, __ATOMIC_RELAXED)) {
        }
}

static void destroy_unlock(KernelEpollRegistry *reg) { __atomic_store_n(&reg->destroying, 0, __ATOMIC_RELEASE); }

static void epoll_close(void *obj) {
    KernelEpoll *ep = obj;
    KernelEpollRegistry *reg = ep->reg;
    destroy_lock(reg);
    KernelEpoll **link = &reg->epolls;
    while (*link) {
        if (*link == ep) { *link = ep->next; break; }
        link = &(*link)->next;
    }
    destroy_unlock(reg);
    EpollWatch *w = ep->watches;
    while (w) {
        EpollWatch *next = w->next;
        free(w);
        w = next;
    }
    kernel_wq_destroy(&ep->ctrl_wq);
    free(ep);
}

static int epoll_get_flags(void *obj) {
    (void)obj;
    return KOPEN_RDWR;
}

static int epoll_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("eventpoll", out, cap);
}

// Snapshot: the interest list, by descriptor (link puts it back once every descriptor is there).
// A watch whose descriptor now names another file (closed and reused) cannot be put back.
static int epoll_snapshot(void *obj, SnapshotWriter *out) {
    KernelEpoll *ep = obj;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_EPOLL);
    snapshot_put_u32(out, (uint32_t)ep->watch_count);
    for (const EpollWatch *w = ep->watches; w; w = w->next) {
        if (guest_fd_file(ep->reg->files, w->fd) != w->file) return -LINUX_ENOTSUP;
        snapshot_put_u32(out, (uint32_t)w->fd);
        snapshot_put_u32(out, w->event.flags);
        snapshot_put_u64(out, w->event.data);
        snapshot_put_u8(out, (uint8_t)w->armed);
    }
    return 0;
}

static const KernelFileOps epoll_ops = {
    .scope = KSCOPE_PROCESS,
    .snapshot = epoll_snapshot,
    .get_flags = epoll_get_flags,
    .stat = eventfd_stat,
    .describe = epoll_describe,
    .close = epoll_close,
};

void kernel_epoll_registry_init(KernelEpollRegistry *reg, GuestFdTable *files,
                                KernelBlockHooks hooks, KernelHostPollOps host_poll) {
    memset(reg, 0, sizeof(*reg));
    reg->files = files;
    reg->hooks = hooks;
    reg->host_poll = host_poll;
#ifdef _WIN32
    reg->self_wake_sock = INVALID_SOCKET;
#endif
}

void kernel_epoll_on_file_destroy(KernelEpollRegistry *reg, const GuestFileDescription *file) {
    destroy_lock(reg);
    for (KernelEpoll *ep = reg->epolls; ep; ep = ep->next) {
        int removed = 0;
        EpollWatch **link = &ep->watches;
        while (*link) {
            if ((*link)->file == file) {
                EpollWatch *dead = *link;
                *link = dead->next;
                free(dead);
                --ep->watch_count;
                removed = 1;
            } else {
                link = &(*link)->next;
            }
        }
        if (removed) kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_HUP);
    }
    destroy_unlock(reg);
}

static KernelEpoll *epoll_new(KernelEpollRegistry *reg) {
    KernelEpoll *ep = calloc(1, sizeof(*ep));
    if (!ep) return NULL;
    ep->reg = reg;
    kernel_wq_init(&ep->ctrl_wq);
    ep->next = reg->epolls;
    reg->epolls = ep;
    return ep;
}

int64_t kernel_epoll_create(KernelEpollRegistry *reg, unsigned flags) {
    if (flags & ~KOPEN_CLOEXEC) return -LINUX_EINVAL;
    KernelEpoll *ep = epoll_new(reg);
    if (!ep) return -LINUX_ENOMEM;
    int fd = guest_fd_add(reg->files,
                          (GuestFdResource){.metadata = ep, .kind = GUEST_FILE_KERNEL, .ops = &epoll_ops},
                          (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
    return fd;
}

static int can_watch_resource(KernelEpollRegistry *reg, GuestFdResource res) {
    if (res.kind == GUEST_FILE_KERNEL) {
        if (res.ops == &epoll_ops) return -LINUX_EINVAL;
        return (res.ops && res.ops->poll_mask) ? 0 : -LINUX_EPERM;
    }
    if (reg->host_poll.can_epoll && reg->host_poll.can_epoll(res)) return 0;
    return -LINUX_EPERM;
}

// The generations an edge-triggered watch compares: a kernel object's wait queues count its
// changes; a host file counts the reads and writes that found it not ready
// (guest_file_note_drained), after which its next readiness is an edge.
static void snapshot_edge_gens(const GuestFileDescription *file, uint64_t *gen_rd, uint64_t *gen_wr) {
    GuestFdResource res = *guest_file_resource(file);
    *gen_rd = 0;
    *gen_wr = 0;
    if (res.kind != GUEST_FILE_KERNEL) {
        *gen_rd = guest_file_drained(file, 0);
        *gen_wr = guest_file_drained(file, 1);
    } else if (res.ops && res.ops->wait_queue) {
        KernelWaiterQueue *rd = res.ops->wait_queue(res.metadata, 0);
        KernelWaiterQueue *wr = res.ops->wait_queue(res.metadata, 1);
        if (rd) *gen_rd = kernel_wq_gen(rd, 0);
        if (wr) *gen_wr = kernel_wq_gen(wr, 1);
    }
}

int64_t kernel_epoll_ctl(KernelEpollRegistry *reg, int epfd, int op, int fd, GuestFdEvent event) {
    const GuestFdResource *ep_res = guest_fd_get(reg->files, epfd);
    if (!ep_res) return -LINUX_EBADF;
    if (ep_res->kind != GUEST_FILE_KERNEL || ep_res->ops != &epoll_ops) return -LINUX_EINVAL;
    if (epfd == fd) return -LINUX_EINVAL;

    const GuestFileDescription *target_file = guest_fd_file(reg->files, fd);
    if (!target_file) return -LINUX_EBADF;
    GuestFdResource target_res = *guest_file_resource(target_file);

    KernelEpoll *ep = ep_res->metadata;
    EpollWatch **link = &ep->watches;
    while (*link && ((*link)->fd != fd || (*link)->file != target_file))
        link = &(*link)->next;

    if (op == GUEST_EVENT_DEL) {
        if (!*link) return -LINUX_ENOENT;
        EpollWatch *dead = *link;
        *link = dead->next;
        free(dead);
        --ep->watch_count;
        kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_HUP);
        return 0;
    }
    if (op != GUEST_EVENT_ADD && op != GUEST_EVENT_MOD) return -LINUX_EINVAL;
    if (op == GUEST_EVENT_ADD && *link) return -LINUX_EEXIST;
    if (op == GUEST_EVENT_MOD && !*link) return -LINUX_ENOENT;

    // EPOLLPRI, the RDNORM/RDBAND/WRNORM/WRBAND/MSG bits, EPOLLWAKEUP and EPOLLEXCLUSIVE are
    // accepted as Linux accepts them. EPOLLEXCLUSIVE (nginx's listening sockets) only keeps a
    // wakeup from reaching every waiter, so every waiter is woken here; EPOLLWAKEUP needs no
    // suspend to hold off.
    enum {
        PRI = 0x002, NORM_BAND_MSG = 0x040 | 0x080 | 0x100 | 0x200 | 0x400,
        WAKEUP = 1u << 29, EXCLUSIVE = 1u << 28,
    };
    uint32_t allowed = GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP |
                       GUEST_EVENT_RDHUP | GUEST_EVENT_EDGE | GUEST_EVENT_ONESHOT | PRI | NORM_BAND_MSG |
                       WAKEUP | EXCLUSIVE;
    if (event.flags & ~allowed) return -LINUX_EINVAL;
    if (event.flags & EXCLUSIVE) {
        uint32_t exclusive_ok = GUEST_EVENT_IN | GUEST_EVENT_OUT | 0x040 | 0x080 | 0x100 | 0x200 |
                                GUEST_EVENT_ERR | GUEST_EVENT_HUP | WAKEUP | GUEST_EVENT_EDGE | EXCLUSIVE;
        if (op == GUEST_EVENT_MOD || (event.flags & ~exclusive_ok) ||
            (target_res.kind == GUEST_FILE_KERNEL && target_res.ops == &epoll_ops))
            return -LINUX_EINVAL;
    }
    if (op == GUEST_EVENT_MOD && (*link)->exclusive) return -LINUX_EINVAL;
    int exclusive = (event.flags & EXCLUSIVE) != 0;
    event.flags &= ~(uint32_t)(WAKEUP | EXCLUSIVE);

    int ok = can_watch_resource(reg, target_res);
    if (ok < 0) return ok;

    EpollWatch *w;
    if (op == GUEST_EVENT_ADD) {
        w = calloc(1, sizeof(*w));
        if (!w) return -LINUX_ENOMEM;
        w->file = target_file;
        w->fd = fd;
        w->exclusive = exclusive;
        w->next = ep->watches;
        ep->watches = w;
        ++ep->watch_count;
    } else {
        w = *link;
    }
    w->event = event;
    w->armed = 1;
    w->initial_edge = 1;
    w->last_delivered_mask = 0;
    snapshot_edge_gens(target_file, &w->seen_gen_rd, &w->seen_gen_wr);
    kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_IN);
    return 0;
}

static int epoll_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    (void)in;
    if (!restore->epolls) return -LINUX_ENOTSUP;
    KernelEpoll *ep = epoll_new(restore->epolls);
    if (!ep) return -LINUX_ENOMEM;
    *out = (GuestFdResource){.metadata = ep, .kind = GUEST_FILE_KERNEL, .ops = &epoll_ops};
    return 0;
}

// The interest list back, once every descriptor is: a watch whose one-shot event was delivered
// stays disarmed; an edge-triggered one reports its file's state once more.
static int epoll_link(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, int epfd) {
    (void)version; // its only version so far
    uint32_t count = snapshot_get_u32(in);
    for (uint32_t i = 0; i < count && !in->error; ++i) {
        int fd = (int)snapshot_get_u32(in);
        GuestFdEvent event = {.flags = snapshot_get_u32(in)};
        event.data = snapshot_get_u64(in);
        int armed = snapshot_get_u8(in) != 0;
        if (in->error) break;
        int64_t error = kernel_epoll_ctl(restore->epolls, epfd, GUEST_EVENT_ADD, fd, event);
        if (error) return (int)error;
        KernelEpoll *ep = guest_fd_get(restore->epolls->files, epfd)->metadata;
        for (EpollWatch *w = ep->watches; w; w = w->next)
            if (w->fd == fd) w->armed = armed;
    }
    return in->error;
}

const KernelSnapshotFileKind kernel_epoll_snapshot_kind = {KERNEL_SNAPSHOT_FILE_EPOLL, 0, epoll_restore, epoll_link};

static uint32_t poll_resource_now(KernelEpollRegistry *reg, GuestFdResource res, uint32_t req_mask) {
    if (res.kind == GUEST_FILE_KERNEL && res.ops && res.ops->poll_mask)
        return res.ops->poll_mask(res.metadata);
    uintptr_t sock = 0;
    if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(res, &sock)) {
        if (reg->host_poll.poll_socket_now) return reg->host_poll.poll_socket_now(res, req_mask);
        return 0;
    }
    uint32_t out = 0;
    if (reg->host_poll.poll_other && reg->host_poll.poll_other(res, req_mask, &out))
        return out;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

#ifdef _WIN32
static int ensure_self_wake_socket(KernelEpollRegistry *reg) {
    if (reg->self_wake_ready) return 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return -1;
    }
    int len = sizeof(addr);
    if (getsockname(s, (struct sockaddr *)&addr, &len) != 0) {
        closesocket(s);
        return -1;
    }
    reg->self_wake_sock = s;
    reg->self_wake_addr = addr;
    reg->self_wake_ready = 1;
    return 0;
}

static void win_self_wake_cb(void *ctx, uint32_t events) {
    (void)events;
    KernelEpollRegistry *reg = ctx;
    if (reg->self_wake_ready && reg->self_wake_sock != INVALID_SOCKET) {
        char b = 1;
        sendto(reg->self_wake_sock, &b, 1, 0,
               (const struct sockaddr *)&reg->self_wake_addr, sizeof(reg->self_wake_addr));
    }
}

static void win_drain_self_wake(KernelEpollRegistry *reg) {
    if (!reg->self_wake_ready || reg->self_wake_sock == INVALID_SOCKET) return;
    char buf[64];
    while (recv(reg->self_wake_sock, buf, sizeof(buf), 0) > 0) {}
}

static short linux_to_wsapoll_events(uint32_t mask) {
    // NEVER pass POLLERR or POLLHUP to WSAPoll().events (causes WSAEINVAL on Windows).
    short ev = 0;
    if (mask & (GUEST_EVENT_IN | LINUX_POLLRDNORM))  ev |= POLLRDNORM;
    if (mask & (GUEST_EVENT_OUT | LINUX_POLLWRNORM)) ev |= POLLWRNORM;
    return ev;
}
#endif

typedef struct {
    KernelWaiter w;
    KernelWaiterQueue *q;
    GuestFileDescription *ref;
} SubscribedWaiter;

static void unsubscribe_all(SubscribedWaiter *subs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (subs[i].q) kernel_wq_remove(subs[i].q, &subs[i].w);
        if (subs[i].ref) guest_file_release(subs[i].ref);
    }
}

// Holds the open file at `fd` for a wait on its host resource and adds that to `natives`, when
// the host can sleep on it (KernelHostPollOps.wait_native). A socket waits for what its host
// handle needs (guest_socket_wait_events).
static void hold_native(KernelEpollRegistry *reg, int fd, GuestFdResource res, uint32_t events,
                        SubscribedWaiter *subs, size_t *nsubs, KernelHostWait *natives, size_t *nnatives) {
    if (!reg->host_poll.wait_native || res.kind == GUEST_FILE_KERNEL) return;
    uintptr_t sock = 0;
    if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(res, &sock)) return;
    subs[*nsubs] = (SubscribedWaiter){.ref = guest_fd_acquire(reg->files, fd)};
    if (!subs[*nsubs].ref) return;
    ++*nsubs;
    if (guest_socket_resource(res)) events = guest_socket_wait_events(res, events);
    natives[(*nnatives)++] = (KernelHostWait){.resource = res, .events = events};
}

#ifndef _WIN32
// The references a sleeping epoll_wait or poll holds (its descriptions in `subs`, and the epoll's
// own), listed while its thread sleeps without the process's locks: a host fork in that time
// copies them into the child, where the thread that would give them back does not run
// (kernel_epoll_forked). The list changes only under the process's locks, which the fork holds.
typedef struct SleepHolds {
    struct SleepHolds *next;
    SubscribedWaiter *subs;
    size_t count;
    GuestFileDescription *ep;
} SleepHolds;

static SleepHolds *sleeping_holds;

void kernel_epoll_forked(void) {
    for (SleepHolds *holds = sleeping_holds; holds; holds = holds->next) {
        for (size_t i = 0; i < holds->count; ++i)
            if (holds->subs[i].ref) guest_file_release(holds->subs[i].ref);
        if (holds->ep) guest_file_release(holds->ep);
    }
    sleeping_holds = NULL;
}

// The sleep of epoll_wait and poll, with the process locks dropped: on `blocker` until
// `deadline_ns`, and on the host resources in `natives` through KernelHostPollOps.wait_native.
// Without it, `has_native` (host resources are watched) caps the sleep at 5 ms. `subs` and `ep`
// are the references the sleep holds (SleepHolds).
static void sleep_on(KernelEpollRegistry *reg, KernelThreadBlocker *blocker, const KernelHostWait *natives,
                     size_t nnatives, int has_native, int64_t deadline_ns, SubscribedWaiter *subs, size_t nsubs,
                     GuestFileDescription *ep) {
    SleepHolds holds = {sleeping_holds, subs, nsubs, ep};
    sleeping_holds = &holds;
    if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
    if (nnatives) {
        reg->host_poll.wait_native(natives, nnatives, blocker, deadline_ns);
    } else {
        if (has_native) {
            int64_t cap = kernel_clock_monotonic_ns() + 5000000LL;
            if (deadline_ns < 0 || cap < deadline_ns) deadline_ns = cap;
        }
        kernel_blocker_wait_interruptible(blocker, deadline_ns);
    }
    if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
    for (SleepHolds **link = &sleeping_holds; *link; link = &(*link)->next)
        if (*link == &holds) {
            *link = holds.next;
            break;
        }
}
#endif

// How long an epoll wait sleeps on host resources whose ready events it left out (edge_wait_events)
// before it looks at them again.
#define EDGE_RECHECK_NS 5000000LL

// The events a wait asks the host for on watch `w`: its interest, without the edge-triggered
// events that are ready but already reported (EpollWatch.suppressed_mask), which the host's level
// readiness would return at once for. Sets *suppressed_host when it leaves any out of a host
// resource's wait; kernel objects wake their waiters on every change and need nothing left out.
static uint32_t edge_wait_events(const EpollWatch *w, GuestFdResource res, int *suppressed_host) {
    uint32_t events = w->event.flags;
    if (!w->suppressed_mask || res.kind == GUEST_FILE_KERNEL) return events;
    *suppressed_host = 1;
    // The host reports a hang-up or an error whatever it is asked for.
    if (w->suppressed_mask & (GUEST_EVENT_HUP | GUEST_EVENT_ERR)) return 0;
    events &= ~w->suppressed_mask;
    return (events & (GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_RDHUP)) ? events : 0;
}

int64_t kernel_epoll_wait(KernelEpollRegistry *reg, int epfd, GuestFdEvent *events,
                          size_t capacity, int timeout_ms) {
    const GuestFdResource *ep_res = guest_fd_get(reg->files, epfd);
    if (!ep_res) return -LINUX_EBADF;
    if (ep_res->kind != GUEST_FILE_KERNEL || ep_res->ops != &epoll_ops) return -LINUX_EINVAL;
    KernelEpoll *ep = ep_res->metadata;
    GuestFileDescription *ep_ref = guest_fd_acquire(reg->files, epfd);

    int64_t user_deadline_ns = -1;
    if (timeout_ms >= 0) {
        int64_t now = kernel_clock_monotonic_ns();
        int64_t add = (int64_t)timeout_ms * 1000000LL;
        user_deadline_ns = (now > INT64_MAX - add) ? INT64_MAX : now + add;
    }

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    int64_t result = 0;

    for (;;) {
        size_t count = 0;
        int64_t effective_deadline_ns = user_deadline_ns;
        size_t host_sock_count = 0;
        int has_other_native = 0;

        for (EpollWatch *w = ep->watches; w; w = w->next) {
            if (!w->armed) continue;
            GuestFdResource res = *guest_file_resource(w->file);
            uint32_t raw_mask = poll_resource_now(reg, res, w->event.flags);
            uint32_t matched = raw_mask & (w->event.flags | GUEST_EVENT_ERR | GUEST_EVENT_HUP);

            w->suppressed_mask = 0;
            if (w->event.flags & GUEST_EVENT_EDGE) {
                uint64_t g_rd = 0, g_wr = 0;
                snapshot_edge_gens(w->file, &g_rd, &g_wr);
                // An event reported before that is not ready now has ended: when it is ready
                // again, that is an edge (a socket that was drained to EAGAIN and is readable
                // again), also while another event of the file stayed ready (writable).
                w->last_delivered_mask &= matched;
                if (!matched) {
                    w->seen_gen_rd = g_rd;
                    w->seen_gen_wr = g_wr;
                } else {
                    int want_rd = (matched & (GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR)) != 0;
                    int want_wr = (matched & (GUEST_EVENT_OUT | GUEST_EVENT_ERR)) != 0;
                    int edge = w->initial_edge ||
                               (want_rd && g_rd != w->seen_gen_rd) ||
                               (want_wr && g_wr != w->seen_gen_wr) ||
                               (matched & ~w->last_delivered_mask) != 0;
                    if (!edge) {
                        w->suppressed_mask = matched;
                        matched = 0;
                    } else if (count < capacity) {
                        w->initial_edge = 0;
                        w->seen_gen_rd = g_rd;
                        w->seen_gen_wr = g_wr;
                        w->last_delivered_mask = matched;
                    }
                }
            }

            if (matched && count < capacity) {
                events[count++] = (GuestFdEvent){.flags = matched, .data = w->event.data};
                if (w->event.flags & GUEST_EVENT_ONESHOT) w->armed = 0;
                continue;
            }

            // Track timers & host pollables in case we need to sleep.
            if (res.kind == GUEST_FILE_KERNEL && res.ops && res.ops->next_deadline_ns) {
                int64_t tdl = res.ops->next_deadline_ns(res.metadata);
                if (tdl >= 0 && (effective_deadline_ns < 0 || tdl < effective_deadline_ns))
                    effective_deadline_ns = tdl;
            }
            uintptr_t sock = 0;
            if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(res, &sock))
                ++host_sock_count;
            else if (res.kind != GUEST_FILE_KERNEL)
                has_other_native = 1;
        }

        if (count > 0 || timeout_ms == 0) {
            result = (int64_t)count;
            break;
        }
        if (user_deadline_ns >= 0 && kernel_clock_monotonic_ns() >= user_deadline_ns) {
            result = 0;
            break;
        }
        if (signal_pending()) {
            result = -LINUX_EINTR;
            break;
        }

        // Subscribe to epoll's ctrl_wq + all watched kernel objects' WaiterQueues, and hold the
        // host resources the host sleeps on.
        size_t max_subs = 1 + ep->watch_count * 2;
        SubscribedWaiter stack_subs[64];
        KernelHostWait stack_natives[32];
        SubscribedWaiter *subs = max_subs <= 64 ? stack_subs : calloc(max_subs, sizeof(*subs));
        KernelHostWait *natives = ep->watch_count <= 32 ? stack_natives : calloc(ep->watch_count, sizeof(*natives));
        if (!subs || !natives) {
            if (subs != stack_subs) free(subs);
            if (natives != stack_natives) free(natives);
            result = -LINUX_ENOMEM;
            break;
        }
        size_t nsubs = 0, nnatives = 0;

        kernel_blocker_reset(&blocker);
#ifdef _WIN32
        int use_wsapoll = (host_sock_count > 0 && ensure_self_wake_socket(reg) == 0);
        blocker.wake_cb = use_wsapoll ? win_self_wake_cb : NULL;
        blocker.wake_ctx = use_wsapoll ? reg : NULL;
#endif
        subs[nsubs] = (SubscribedWaiter){.q = &ep->ctrl_wq, .w = {.blocker = &blocker, .interest_mask = 0}};
        kernel_wq_add(&ep->ctrl_wq, &subs[nsubs].w);
        ++nsubs;

        int any_ready_after_sub = 0;
        int suppressed_host = 0;
        for (EpollWatch *w = ep->watches; w; w = w->next) {
            if (!w->armed) continue;
            GuestFdResource res = *guest_file_resource(w->file);
            uint32_t wait_events = edge_wait_events(w, res, &suppressed_host);
            if (wait_events) hold_native(reg, w->fd, res, wait_events, subs, &nsubs, natives, &nnatives);
            if (res.kind == GUEST_FILE_KERNEL && res.ops && res.ops->wait_queue) {
                KernelWaiterQueue *q_rd = res.ops->wait_queue(res.metadata, 0);
                KernelWaiterQueue *q_wr = res.ops->wait_queue(res.metadata, 1);
                if (q_rd && nsubs < max_subs) {
                    subs[nsubs].q = q_rd;
                    subs[nsubs].ref = guest_fd_acquire(reg->files, w->fd);
                    subs[nsubs].w = (KernelWaiter){.blocker = &blocker, .interest_mask = 0};
                    kernel_wq_add(q_rd, &subs[nsubs].w);
                    ++nsubs;
                }
                if (q_wr && q_wr != q_rd && nsubs < max_subs) {
                    subs[nsubs].q = q_wr;
                    subs[nsubs].ref = guest_fd_acquire(reg->files, w->fd);
                    subs[nsubs].w = (KernelWaiter){.blocker = &blocker, .interest_mask = 0};
                    kernel_wq_add(q_wr, &subs[nsubs].w);
                    ++nsubs;
                }
                // Step 2 of race-free 3-step block: re-check after subscribing!
                if (res.ops->poll_mask) {
                    uint32_t m = res.ops->poll_mask(res.metadata) &
                                 (w->event.flags | GUEST_EVENT_ERR | GUEST_EVENT_HUP);
                    if (m && !(w->event.flags & GUEST_EVENT_EDGE)) any_ready_after_sub = 1;
                    // Edge-triggered: an edge that came between the look above and the
                    // subscription woke nobody, and would be lost until the next one.
                    if (m && (w->event.flags & GUEST_EVENT_EDGE)) {
                        uint64_t g_rd = 0, g_wr = 0;
                        snapshot_edge_gens(w->file, &g_rd, &g_wr);
                        int want_rd = (m & (GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR)) != 0;
                        int want_wr = (m & (GUEST_EVENT_OUT | GUEST_EVENT_ERR)) != 0;
                        if ((want_rd && g_rd != w->seen_gen_rd) || (want_wr && g_wr != w->seen_gen_wr) ||
                            (m & ~w->last_delivered_mask))
                            any_ready_after_sub = 1;
                    }
                }
            }
        }

        // A host resource whose ready events were left out of the wait: the end of their readiness
        // (the guest drains a socket to EAGAIN) is not seen by the host wait, and their next
        // readiness is an edge, so the wait looks again after a short sleep.
        if (suppressed_host) {
            int64_t cap = kernel_clock_monotonic_ns() + EDGE_RECHECK_NS;
            if (effective_deadline_ns < 0 || cap < effective_deadline_ns) effective_deadline_ns = cap;
        }

        if (any_ready_after_sub) {
            unsubscribe_all(subs, nsubs);
            if (subs != stack_subs) free(subs);
            if (natives != stack_natives) free(natives);
            continue;
        }

#ifdef _WIN32
        if (use_wsapoll) {
            WSAPOLLFD stack_pfds[65];
            size_t total_pfds = 1 + host_sock_count;
            WSAPOLLFD *pfds = total_pfds <= 65 ? stack_pfds : calloc(total_pfds, sizeof(*pfds));
            if (pfds) {
                pfds[0] = (WSAPOLLFD){.fd = reg->self_wake_sock, .events = POLLRDNORM, .revents = 0};
                size_t k = 1;
                for (EpollWatch *w = ep->watches; w && k < total_pfds; w = w->next) {
                    if (!w->armed) continue;
                    uintptr_t sock = 0;
                    GuestFdResource res = *guest_file_resource(w->file);
                    uint32_t wait_events = edge_wait_events(w, res, &suppressed_host);
                    if (wait_events && reg->host_poll.is_host_socket(res, &sock)) {
                        pfds[k++] = (WSAPOLLFD){
                            .fd = (SOCKET)sock,
                            .events = linux_to_wsapoll_events(guest_socket_wait_events(res, wait_events)),
                            .revents = 0,
                        };
                    }
                }
                int wait_ms = -1;
                if (effective_deadline_ns >= 0) {
                    int64_t rem = effective_deadline_ns - kernel_clock_monotonic_ns();
                    if (rem <= 0) wait_ms = 0;
                    else {
                        int64_t ms = (rem + 999999LL) / 1000000LL;
                        wait_ms = ms > INT_MAX ? INT_MAX : (int)ms;
                    }
                }
                if (has_other_native && (wait_ms < 0 || wait_ms > 5)) wait_ms = 5;

                if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
                kernel_blocker_enter_interruptible(&blocker);
                if (!signal_pending()) WSAPoll(pfds, (ULONG)k, wait_ms);
                kernel_blocker_leave_interruptible();
                if (pfds[0].revents & (POLLRDNORM | POLLIN)) win_drain_self_wake(reg);
                if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
                if (pfds != stack_pfds) free(pfds);
            }
        } else {
            int64_t sleep_dl = effective_deadline_ns;
            if (has_other_native) {
                int64_t cap = kernel_clock_monotonic_ns() + 5000000LL;
                if (sleep_dl < 0 || cap < sleep_dl) sleep_dl = cap;
            }
            if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
            kernel_blocker_wait_interruptible(&blocker, sleep_dl);
            if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
        }
#else
        sleep_on(reg, &blocker, natives, nnatives, has_other_native || host_sock_count > 0, effective_deadline_ns,
                 subs, nsubs, ep_ref);
#endif

        unsubscribe_all(subs, nsubs);
        if (subs != stack_subs) free(subs);
        if (natives != stack_natives) free(natives);
    }

    kernel_blocker_destroy(&blocker);
    guest_file_release(ep_ref);
    return result;
}

int64_t kernel_poll_fds(KernelEpollRegistry *reg, GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    int64_t start_ns = kernel_clock_monotonic_ns();
    int64_t user_deadline_ns = -1;
    if (remaining_ns && *remaining_ns >= 0) {
        user_deadline_ns = (start_ns > INT64_MAX - *remaining_ns) ? INT64_MAX : start_ns + *remaining_ns;
    }

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    int64_t ready_count = 0;

    for (;;) {
        ready_count = 0;
        int64_t effective_deadline_ns = user_deadline_ns;
        size_t host_sock_count = 0;
        int has_other_native = 0;

        for (size_t i = 0; i < count; ++i) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            const GuestFdResource *res = guest_fd_get(reg->files, fds[i].fd);
            if (!res) {
                fds[i].revents = LINUX_POLLNVAL;
                ++ready_count;
                continue;
            }
            uint32_t req = fds[i].events;
            uint32_t raw = poll_resource_now(reg, *res, req);
            uint16_t ev = (uint16_t)(raw & (req | GUEST_EVENT_ERR | GUEST_EVENT_HUP));
            if ((req & LINUX_POLLRDNORM) && (raw & GUEST_EVENT_IN)) ev |= LINUX_POLLRDNORM;
            if ((req & LINUX_POLLWRNORM) && (raw & GUEST_EVENT_OUT)) ev |= LINUX_POLLWRNORM;
            fds[i].revents = ev;
            if (ev) ++ready_count;

            if (res->kind == GUEST_FILE_KERNEL && res->ops && res->ops->next_deadline_ns) {
                int64_t tdl = res->ops->next_deadline_ns(res->metadata);
                if (tdl >= 0 && (effective_deadline_ns < 0 || tdl < effective_deadline_ns))
                    effective_deadline_ns = tdl;
            }
            uintptr_t sock = 0;
            if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(*res, &sock))
                ++host_sock_count;
            else if (res->kind != GUEST_FILE_KERNEL)
                has_other_native = 1;
        }

        if (ready_count > 0 || (remaining_ns && *remaining_ns == 0)) break;
        if (user_deadline_ns >= 0 && kernel_clock_monotonic_ns() >= user_deadline_ns) break;
        if (signal_pending()) {
            ready_count = -LINUX_EINTR;
            break;
        }

        size_t max_subs = count * 2 + 1;
        SubscribedWaiter stack_subs[64];
        KernelHostWait stack_natives[32];
        SubscribedWaiter *subs = max_subs <= 64 ? stack_subs : calloc(max_subs, sizeof(*subs));
        KernelHostWait *natives = count <= 32 ? stack_natives : calloc(count, sizeof(*natives));
        if (!subs || !natives) {
            if (subs != stack_subs) free(subs);
            if (natives != stack_natives) free(natives);
            ready_count = -LINUX_ENOMEM;
            break;
        }
        size_t nsubs = 0, nnatives = 0;

        kernel_blocker_reset(&blocker);
#ifdef _WIN32
        int use_wsapoll = (host_sock_count > 0 && ensure_self_wake_socket(reg) == 0);
        blocker.wake_cb = use_wsapoll ? win_self_wake_cb : NULL;
        blocker.wake_ctx = use_wsapoll ? reg : NULL;
#endif
        int any_ready_after_sub = 0;
        for (size_t i = 0; i < count; ++i) {
            if (fds[i].fd < 0) continue;
            const GuestFdResource *res = guest_fd_get(reg->files, fds[i].fd);
            if (res) hold_native(reg, fds[i].fd, *res, fds[i].events, subs, &nsubs, natives, &nnatives);
            if (!res || res->kind != GUEST_FILE_KERNEL || !res->ops || !res->ops->wait_queue) continue;
            KernelWaiterQueue *q_rd = res->ops->wait_queue(res->metadata, 0);
            KernelWaiterQueue *q_wr = res->ops->wait_queue(res->metadata, 1);
            if (q_rd && nsubs < max_subs) {
                subs[nsubs].q = q_rd;
                subs[nsubs].ref = guest_fd_acquire(reg->files, fds[i].fd);
                subs[nsubs].w = (KernelWaiter){.blocker = &blocker, .interest_mask = 0};
                kernel_wq_add(q_rd, &subs[nsubs].w);
                ++nsubs;
            }
            if (q_wr && q_wr != q_rd && nsubs < max_subs) {
                subs[nsubs].q = q_wr;
                subs[nsubs].ref = guest_fd_acquire(reg->files, fds[i].fd);
                subs[nsubs].w = (KernelWaiter){.blocker = &blocker, .interest_mask = 0};
                kernel_wq_add(q_wr, &subs[nsubs].w);
                ++nsubs;
            }
            if (res->ops->poll_mask &&
                (res->ops->poll_mask(res->metadata) & (fds[i].events | GUEST_EVENT_ERR | GUEST_EVENT_HUP)))
                any_ready_after_sub = 1;
        }

        if (any_ready_after_sub) {
            unsubscribe_all(subs, nsubs);
            if (subs != stack_subs) free(subs);
            if (natives != stack_natives) free(natives);
            continue;
        }

#ifdef _WIN32
        if (use_wsapoll) {
            WSAPOLLFD stack_pfds[65];
            size_t total_pfds = 1 + host_sock_count;
            WSAPOLLFD *pfds = total_pfds <= 65 ? stack_pfds : calloc(total_pfds, sizeof(*pfds));
            if (pfds) {
                pfds[0] = (WSAPOLLFD){.fd = reg->self_wake_sock, .events = POLLRDNORM, .revents = 0};
                size_t k = 1;
                for (size_t i = 0; i < count && k < total_pfds; ++i) {
                    if (fds[i].fd < 0) continue;
                    const GuestFdResource *res = guest_fd_get(reg->files, fds[i].fd);
                    uintptr_t sock = 0;
                    if (res && reg->host_poll.is_host_socket(*res, &sock)) {
                        pfds[k++] = (WSAPOLLFD){
                            .fd = (SOCKET)sock,
                            .events = linux_to_wsapoll_events(guest_socket_wait_events(*res, fds[i].events)),
                            .revents = 0,
                        };
                    }
                }
                int wait_ms = -1;
                if (effective_deadline_ns >= 0) {
                    int64_t rem = effective_deadline_ns - kernel_clock_monotonic_ns();
                    if (rem <= 0) wait_ms = 0;
                    else {
                        int64_t ms = (rem + 999999LL) / 1000000LL;
                        wait_ms = ms > INT_MAX ? INT_MAX : (int)ms;
                    }
                }
                if (has_other_native && (wait_ms < 0 || wait_ms > 5)) wait_ms = 5;
                if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
                kernel_blocker_enter_interruptible(&blocker);
                if (!signal_pending()) WSAPoll(pfds, (ULONG)k, wait_ms);
                kernel_blocker_leave_interruptible();
                if (pfds[0].revents & (POLLRDNORM | POLLIN)) win_drain_self_wake(reg);
                if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
                if (pfds != stack_pfds) free(pfds);
            }
        } else {
            int64_t sleep_dl = effective_deadline_ns;
            if (has_other_native) {
                int64_t cap = kernel_clock_monotonic_ns() + 5000000LL;
                if (sleep_dl < 0 || cap < sleep_dl) sleep_dl = cap;
            }
            if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
            kernel_blocker_wait_interruptible(&blocker, sleep_dl);
            if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
        }
#else
        sleep_on(reg, &blocker, natives, nnatives, has_other_native || host_sock_count > 0, effective_deadline_ns,
                 subs, nsubs, NULL);
#endif

        unsubscribe_all(subs, nsubs);
        if (subs != stack_subs) free(subs);
        if (natives != stack_natives) free(natives);
    }

    if (remaining_ns && *remaining_ns > 0) {
        int64_t elapsed = kernel_clock_monotonic_ns() - start_ns;
        *remaining_ns = elapsed >= *remaining_ns ? 0 : *remaining_ns - elapsed;
    }
    kernel_blocker_destroy(&blocker);
    return ready_count;
}

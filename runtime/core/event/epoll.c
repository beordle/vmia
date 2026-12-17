#include "core/event/epoll.h"
#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/net/socket.h"
#include "core/net/unix_socket.h"
#include "core/task/call_memory.h"
#include "core/event/park.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_signal.h"

#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <ws2tcpip.h>
#endif

enum {
    EPOLL_NSEC_PER_SEC = 1000000000LL,
    LINUX_TFD_TIMER_ABSTIME = 1,
    LINUX_TFD_TIMER_CANCEL_ON_SET = 2,
    TIMERFD_SNAPSHOT_DEADLINE_CLOCK = 1,
    TIMERFD_SNAPSHOT_CANCEL_STATE = 2,
    TIMERFD_SNAPSHOT_EXPIRATIONS = 3,
    LINUX_POLLNVAL = 0x020,
    EPOLL_NEST_LIMIT = 5,
    EPOLL_EXCLUSIVE = 1u << 28,
};

// ============================================================================
// 1. Pure Core KernelEventfd (GUEST_FILE_KERNEL)
// ============================================================================

typedef struct {
    Instance *instance;
    KernelObjectId id;
    uint32_t event_slot; // 1-based slot in KernelSharedEvents.records
    KernelEventRecord *record;
    GuestFileDescription *wrapper;
    KernelWakeWatch watch;
    KernelWakeWatch epoll_wake;
} KernelEvent;

static uint32_t event_slot_of(Instance *instance, KernelObjectId id) {
    uint32_t slot = kernel_object_slot(instance->objects, id);
    if (!slot || slot > KERNEL_EVENTS) return 0;
    const KernelEventRecord *record = &instance->events->records[slot - 1u];
    return record->kind && kernel_object_same(record->id, id) ? slot : 0;
}

static Instance *event_instance(void) { return kernel_current->process->instance; }

static void events_lock(Instance *instance) {
    kernel_ptable_lock_word(instance->processes, &instance->events->lock);
}

static void events_unlock(Instance *instance) { kernel_ptable_unlock_word(&instance->events->lock); }

static void event_lock(KernelEvent *event) { events_lock(event->instance); }
static void event_unlock(KernelEvent *event) { events_unlock(event->instance); }
static void event_arm(KernelEvent *event) { kernel_wake_arm(event->instance->wake, &event->record->wake); }

static void event_source_notify(KernelEvent *event, uint32_t direction);

// The event's readiness rose by `ready`: its own waiters, the epolls that watch it
// (event_source_notify), and what still waits on any change in the instance wake.
static void event_notify(KernelEvent *event, uint32_t ready) {
    kernel_wake_notify(event->instance->wake, &event->record->wake, ready);
    event_source_notify(event, ready);
    kernel_wake_notify(event->instance->wake, &event->instance->events->changed, ready);
}

static void event_bind(KernelEvent *event, Instance *instance, KernelObjectId id, uint32_t slot,
                       KernelEventRecord *record) {
    event->instance = instance;
    event->id = id;
    event->event_slot = slot;
    event->record = record;
    KernelWakePoint *point = record->kind == KERNEL_EVENT_EPOLL ? &instance->events->changed : &record->wake;
    kernel_wake_watch(instance->wake, &event->watch, point);
    if (record->kind == KERNEL_EVENT_EPOLL)
        kernel_wake_watch(instance->wake, &event->epoll_wake, &record->wake);
}

// ---- Sources and their watches (shared_events.h, KernelEpollSourceList) -------------------------

// The list of `watch`'s source, or NULL when the source is gone (its slot was reused: the list was
// emptied then, and the watch is on none).
static KernelEpollSourceList *source_list(KernelSharedEvents *events, const KernelSharedEpollWatch *watch) {
    KernelObjectId source = watch->source;
    switch (watch->target_kind) {
    case KERNEL_EPOLL_FIFO: {
        KernelEpollFifoSource *fifo = &events->fifo_sources[source.index - 1];
        return fifo->generation == source.generation ? &fifo->watchers : NULL;
    }
    case KERNEL_EPOLL_UNIX: {
        KernelEpollTargetSource *endpoint = &events->unix_sources[source.index];
        return endpoint->generation == source.generation ? &endpoint->watchers : NULL;
    }
    case KERNEL_EPOLL_HOST: {
        KernelEpollTargetSource *host = &events->host_sources[source.index];
        return host->generation == source.generation ? &host->watchers : NULL;
    }
    default: {
        if (!watch->target_slot || watch->target_slot > KERNEL_EVENTS) return NULL;
        KernelEventRecord *event = &events->records[watch->target_slot - 1u];
        return kernel_object_same(event->id, source) ? &event->watchers : NULL;
    }
    }
}

// A target source's list for `generation`, emptied when the slot holds a new target now.
static KernelEpollSourceList *target_list(KernelEpollTargetSource *source, uint32_t generation) {
    if (source->generation != generation) {
        source->generation = generation;
        source->watchers.head = source->watchers.tail = 0;
    }
    return &source->watchers;
}

static void unlink_source(KernelSharedEvents *events, KernelSharedEpollWatch *watch) {
    KernelEpollSourceList *list = watch->linked ? source_list(events, watch) : NULL;
    if (list) {
        uint32_t prev = watch->source_prev, next = watch->source_next;
        if (prev) events->watches[prev - 1].source_next = next;
        else list->head = next;
        if (next) events->watches[next - 1].source_prev = prev;
        else list->tail = prev;
    }
    watch->linked = 0;
}

static inline uint32_t shared_watch_bucket(uint32_t epoll_slot, int fd, uint32_t target_index) {
    uint64_t h = ((uint64_t)epoll_slot * UINT64_C(0x9e3779b97f4a7c15)) ^
                 ((uint64_t)(uint32_t)fd * UINT64_C(0xbf58476d1ce4e5b9)) ^
                 ((uint64_t)target_index * UINT64_C(0x94d049bb133111eb));
    return (uint32_t)((h >> 32) ^ h) & (KERNEL_EPOLL_HASH_BUCKETS - 1u);
}

static void shared_watch_hash_link(KernelSharedEvents *events, uint32_t index) {
    KernelSharedEpollWatch *w = &events->watches[index - 1];
    uint32_t b = shared_watch_bucket(w->epoll_slot, w->fd, w->target.index);
    w->hash_next = events->watch_hash[b];
    events->watch_hash[b] = index;
}

static void shared_watch_hash_unlink(KernelSharedEvents *events, uint32_t index) {
    KernelSharedEpollWatch *w = &events->watches[index - 1];
    if (!w->epoll_slot) return;
    uint32_t b = shared_watch_bucket(w->epoll_slot, w->fd, w->target.index);
    uint32_t *hp = &events->watch_hash[b];
    while (*hp) {
        if (*hp == index) {
            *hp = w->hash_next;
            w->hash_next = 0;
            return;
        }
        hp = &events->watches[*hp - 1].hash_next;
    }
}

static void shared_watch_list_insert(KernelSharedEvents *events, KernelEventRecord *record, uint32_t index) {
    KernelSharedEpollWatch *w = &events->watches[index - 1];
    w->prev = record->watch_tail;
    w->next = 0;
    if (record->watch_tail) events->watches[record->watch_tail - 1].next = index;
    else record->watch_head = index;
    record->watch_tail = index;
}

static void free_shared_watch_index(KernelSharedEvents *events, uint32_t index) {
    KernelSharedEpollWatch *watch = &events->watches[index - 1];
    unlink_source(events, watch);
    shared_watch_hash_unlink(events, index);
    if (watch->target_kind == KERNEL_EPOLL_HOST) {
        KernelHostReady *ready = &events->host_ready[watch->target.index];
        uint32_t w = atomic_load_explicit(&ready->watchers, memory_order_relaxed);
        if (ready->generation == watch->target.generation && w) {
            atomic_store_explicit(&ready->watchers, w - 1u, memory_order_release);
            if (w == 1u) {
                ready->mask = 0;
                ready->sampled = ++events->host_poll_epoch;
            }
        }
    }
    if (watch->epoll_slot) {
        KernelEventRecord *record = &events->records[watch->epoll_slot - 1u];
        if (watch->prev) events->watches[watch->prev - 1].next = watch->next;
        else record->watch_head = watch->next;
        if (watch->next) events->watches[watch->next - 1].prev = watch->prev;
        else record->watch_tail = watch->prev;
    }
    watch->prev = 0;
    watch->epoll_slot = 0;
    watch->next = events->watches_free;
    events->watches_free = index;
}

static void free_shared_watch(KernelSharedEvents *events, uint32_t *link) {
    free_shared_watch_index(events, *link);
}

static void free_shared_wait(KernelSharedEvents *events, uint32_t *link) {
    uint32_t index = *link;
    KernelSharedEpollWait *wait = &events->waits[index - 1];
    *link = wait->next;
    wait->next = events->waits_free;
    events->waits_free = index;
}

static void retire_event_record_locked(KernelSharedEvents *events, uint32_t slot) {
    KernelEventRecord *record = &events->records[slot - 1u];
    while (record->watch_head) free_shared_watch(events, &record->watch_head);
    while (record->wait_head) free_shared_wait(events, &record->wait_head);
    *record = (KernelEventRecord){0};
    KERNEL_SLOT_POOL_FREE(events, record_pool, slot);
}

void kernel_shared_epoll_reap(Instance *instance) {
    if (!instance || !instance->events) return;
    events_lock(instance);
    KernelSharedEvents *events = instance->events;
    KERNEL_SLOT_POOL_FOR_EACH(events, record_pool, slot) {
        KernelEventRecord *record = &events->records[slot - 1u];
        int alive = kernel_object_live(instance->objects, record->id);
        if (!alive) {
            retire_event_record_locked(events, slot);
            continue;
        }
        if (!record->watch_head && !record->wait_head) continue;
        for (uint32_t *link = &record->wait_head; *link;) {
            KernelSharedEpollWait *wait = &events->waits[*link - 1];
            if (!kernel_object_held(instance->objects, record->id, wait->pid))
                free_shared_wait(events, link);
            else link = &wait->next;
        }
        for (uint32_t *link = &record->watch_head; *link;) {
            KernelSharedEpollWatch *watch = &events->watches[*link - 1];
            if (watch->target_kind != KERNEL_EPOLL_UNIX &&
                !kernel_object_live(instance->objects, watch->target)) free_shared_watch(events, link);
            else link = &watch->next;
        }
    }
    events_unlock(instance);
}

void kernel_shared_epoll_host_closed(Instance *instance, KernelObjectId target) {
    if (!instance || !instance->events || !kernel_object_valid(target) ||
        kernel_object_live(instance->objects, target))
        return;
    KernelSharedEvents *events = instance->events;
    if (!atomic_load_explicit(&events->host_ready[target.index].watchers, memory_order_acquire)) return;
    int removed = 0;
    events_lock(instance);
    KernelHostReady *ready = &events->host_ready[target.index];
    if (ready->generation == target.generation &&
        atomic_load_explicit(&ready->watchers, memory_order_relaxed)) {
        KernelEpollTargetSource *src = &events->host_sources[target.index];
        if (src->generation == target.generation) {
            uint32_t head;
            while ((head = atomic_load_explicit(&src->watchers.head, memory_order_relaxed)) != 0) {
                free_shared_watch_index(events, head);
                removed = 1;
            }
        }
    }
    events_unlock(instance);
    if (removed) kernel_wake_notify(instance->wake, &events->changed, GUEST_EVENT_IN);
}

static KernelEvent *event_new(Instance *instance, unsigned kind, unsigned flags) {
    KernelEvent *event = calloc(1, sizeof(*event));
    if (!event) return NULL;
    KernelObjectId id;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_EVENT};
    if (kernel_object_get(instance->objects, &key, &id)) {
        free(event);
        return NULL;
    }
    KernelSharedEvents *events = instance->events;
    events_lock(instance);
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(events, record_pool, KERNEL_EVENTS);
    if (!slot) {
        // Reclaim any dead event records whose owners exited before reap ran.
        KERNEL_SLOT_POOL_FOR_EACH(events, record_pool, s) {
            if (!kernel_object_live(instance->objects, events->records[s - 1u].id))
                retire_event_record_locked(events, s);
        }
        slot = KERNEL_SLOT_POOL_ALLOC(events, record_pool, KERNEL_EVENTS);
    }
    KernelEventRecord *record = slot ? &events->records[slot - 1u] : NULL;
    if (record) {
        *record = (KernelEventRecord){.id = id, .kind = kind, .flags = flags};
        kernel_object_set_slot(instance->objects, id, slot);
    }
    events_unlock(instance);
    if (!record) {
        kernel_object_put(instance->objects, id);
        free(event);
        return NULL;
    }
    event_bind(event, instance, id, slot, record);
    return event;
}

static int event_fork_prepare(void *obj, int32_t child, int undo) {
    KernelEvent *event = obj;
    return kernel_object_hold(event->instance->objects, event->id, child, undo);
}

static void event_description_created(void *obj, GuestFileDescription *wrapper) {
    KernelEvent *event = obj;
    event->wrapper = wrapper;
    if (event->instance->description_files)
        guest_description_publish(event->instance->description_files, event->id.index, wrapper);
}

static void event_close(void *obj) {
    KernelEvent *event = obj;
    Instance *instance = event->instance;
    KernelObjectId id = event->id;
    uint32_t slot = event->event_slot;
    if (event->epoll_wake.point) kernel_wake_unwatch(instance->wake, &event->epoll_wake);
    kernel_wake_unwatch(instance->wake, &event->watch);
    guest_description_put(instance->description_files, instance->objects, id, event->wrapper);
    if (!kernel_object_live(instance->objects, id)) {
        events_lock(instance);
        if (slot && slot <= KERNEL_EVENTS && kernel_object_same(instance->events->records[slot - 1u].id, id))
            retire_event_record_locked(instance->events, slot);
        events_unlock(instance);
    }
    kernel_wake_notify(instance->wake, &instance->events->changed, GUEST_EVENT_IN);
    free(event);
}

static KernelWaiterQueue *event_wait_queue(void *obj, int for_write) {
    (void)for_write;
    return &((KernelEvent *)obj)->watch.queue;
}

static int event_get_flags(void *obj) {
    KernelEvent *event = obj;
    event_lock(event);
    int flags = (int)event->record->flags;
    event_unlock(event);
    return flags;
}

static int event_set_flags(void *obj, unsigned open_flags) {
    KernelEvent *event = obj;
    event_lock(event);
    event->record->flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    event_unlock(event);
    return 0;
}

// A signal the calling thread can take ends a wait that found nothing, with EINTR.
static int signal_pending(void) { return kernel_current && kernel_signal_deliverable(kernel_current) != 0; }

static int epoll_has_waiter(Instance *instance, const KernelEventRecord *epoll) {
    uint32_t generation = atomic_load(&epoll->wake.in);
    for (uint32_t link = epoll->wait_head; link;) {
        const KernelSharedEpollWait *wait = &instance->events->waits[link - 1];
        if (wait->wake_generation == generation &&
            kernel_object_held(instance->objects, epoll->id, wait->pid)) return 1;
        link = wait->next;
    }
    return 0;
}

// Wakes the epolls whose watches on `source` care for `direction`, the events whose readiness rose
// (0 only refreshes what the exclusive watches have queued), under the events lock. An ordinary
// watch wakes its epoll, which then looks at what is ready. EPOLLEXCLUSIVE watches go by the
// source's ready masks (`ready`, indexed by read and write access; NULL treats them as ordinary):
// idle epolls may receive an event along the way, and a matching sleeper ends a selective wake.
static void source_notify_depth(Instance *instance, KernelEpollSourceList *source, uint32_t direction,
                                const uint32_t ready[2], int broadcast, unsigned depth);

// Wakes the waiters of `epoll`, and the epolls that watch it in turn: what makes it readable may
// make them so. As deep as Linux nests epolls (EP_MAX_NESTS), under the events lock.
static void wake_epoll(Instance *instance, KernelEventRecord *epoll, unsigned depth) {
    enum { MAX_NESTS = 4 };
    kernel_wake_notify(instance->wake, &epoll->wake, GUEST_EVENT_IN);
    if (depth < MAX_NESTS && atomic_load_explicit(&epoll->watchers.head, memory_order_relaxed))
        source_notify_depth(instance, &epoll->watchers, GUEST_EVENT_IN, NULL, 0, depth + 1);
}

static void source_notify(Instance *instance, KernelEpollSourceList *source, uint32_t direction,
                          const uint32_t ready[2], int broadcast) {
    source_notify_depth(instance, source, direction, ready, broadcast, 0);
}

static void source_notify_depth(Instance *instance, KernelEpollSourceList *source, uint32_t direction,
                                const uint32_t ready[2], int broadcast, unsigned depth) {
    KernelSharedEvents *events = instance->events;
    int selective = !broadcast && (events->waits_used < KERNEL_INSTANCE_EPOLL_WAITERS || events->waits_free);
    int delivered = 0;
    direction = guest_poll_with_normal(direction);
    for (uint32_t link = source->head; link;) {
        KernelSharedEpollWatch *watch = &events->watches[link - 1];
        link = watch->source_next;
        if (!watch->epoll_slot || watch->epoll_slot > KERNEL_EVENTS) continue;
        KernelEventRecord *epoll = &events->records[watch->epoll_slot - 1u];
        uint32_t interest = watch->event.flags | GUEST_EVENT_HUP | GUEST_EVENT_ERR;
        if (!watch->exclusive || !ready) {
            if ((direction & interest) && watch->armed && kernel_object_same(epoll->id, watch->epoll))
                wake_epoll(instance, epoll, depth);
            continue;
        }
        uint32_t mask = (watch->exclusive_access != KOPEN_WRONLY ? ready[0] : 0) |
                        (watch->exclusive_access != KOPEN_RDONLY ? ready[1] : 0);
        mask &= interest;
        if (!mask) watch->exclusive_queued = 0;
        if (delivered || !(mask & direction) || !kernel_object_live(instance->objects, watch->target)) continue;
        if (!kernel_object_same(epoll->id, watch->epoll)) continue;
        watch->exclusive_queued = 1;
        delivered = selective && epoll_has_waiter(instance, epoll);
        wake_epoll(instance, epoll, depth);
    }
}

// An event's readiness rose by `direction`: the epolls that watch it wake. Without the lock.
static void event_source_notify(KernelEvent *event, uint32_t direction) {
    KernelEpollSourceList *source = &event->record->watchers;
    if (!atomic_load_explicit(&source->head, memory_order_relaxed)) return;
    events_lock(event->instance);
    uint32_t mask = event->record->kind == KERNEL_EVENT_COUNTER ? guest_event_counter_ready(event->record->counter)
                                                                : GUEST_EVENT_IN;
    source_notify(event->instance, source, direction, (uint32_t[2]){mask, mask}, 0);
    events_unlock(event->instance);
}

void kernel_shared_epoll_socket_local(Instance *instance, KernelObjectId target, uint32_t ref) {
    if (!instance || !instance->events || !kernel_object_valid(target) || !ref) return;
    KernelSharedEvents *events = instance->events;
    KernelHostReady *ready = &events->host_ready[target.index];
    if (ready->generation != target.generation || !ready->watchers) return;
    uint32_t generation, endpoint = kernel_unix_ref_endpoint(ref, &generation);
    if (endpoint >= KERNEL_UNIX_ENDPOINTS) return;
    events_lock(instance);
    if (ready->generation == target.generation && ready->watchers) {
        KernelEpollTargetSource *host_src = &events->host_sources[target.index];
        if (host_src->generation == target.generation) {
            KernelEpollSourceList *dst = target_list(&events->unix_sources[endpoint], generation);
            uint32_t index = host_src->watchers.head;
            while (index) {
                KernelSharedEpollWatch *watch = &events->watches[index - 1];
                uint32_t next = watch->source_next;
                unlink_source(events, watch);
                if (ready->watchers) --ready->watchers;
                watch->target_kind = KERNEL_EPOLL_UNIX;
                watch->target = (KernelObjectId){.index = ref};
                watch->source = (KernelObjectId){.index = endpoint, .generation = generation};
                watch->source_next = 0;
                watch->source_prev = dst->tail;
                if (dst->tail) events->watches[dst->tail - 1].source_next = index;
                else atomic_store_explicit(&dst->head, index, memory_order_relaxed);
                dst->tail = index;
                watch->linked = 1;
                if (watch->epoll_slot && watch->epoll_slot <= KERNEL_EVENTS &&
                    kernel_object_same(events->records[watch->epoll_slot - 1u].id, watch->epoll))
                    wake_epoll(instance, &events->records[watch->epoll_slot - 1u], 0);
                index = next;
            }
        }
    }
    events_unlock(instance);
}

void kernel_shared_epoll_unix_changed(Instance *instance, uint32_t endpoint, uint32_t events) {
    if (!instance || !instance->events || endpoint >= KERNEL_UNIX_ENDPOINTS) return;
    KernelEpollTargetSource *source = &instance->events->unix_sources[endpoint];
    if (!atomic_load_explicit(&source->watchers.head, memory_order_relaxed)) return;
    events_lock(instance);
    source_notify(instance, &source->watchers, events, NULL, 0);
    events_unlock(instance);
}

void kernel_shared_epoll_host_changed_locked(Instance *instance, KernelObjectId id, uint32_t events) {
    KernelEpollTargetSource *source = &instance->events->host_sources[id.index];
    if (source->generation == id.generation) source_notify(instance, &source->watchers, events, NULL, 0);
}

void kernel_shared_epoll_fifo_changed(Instance *instance, KernelObjectId source, uint32_t direction, int broadcast) {
    if (!kernel_object_valid(source)) return;
    KernelEpollFifoSource *fifo = &instance->events->fifo_sources[source.index - 1];
    if (!atomic_load_explicit(&fifo->watchers.head, memory_order_relaxed)) return;
    events_lock(instance);
    uint32_t ready[2];
    if (fifo->generation == source.generation && kernel_shared_fifo_source_ready(instance, source, ready))
        source_notify(instance, &fifo->watchers, direction, ready, broadcast);
    events_unlock(instance);
}

static int64_t eventfd_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    if (len < sizeof(uint64_t)) return -LINUX_EINVAL;
    KernelEvent *ev = obj;
    uint64_t value = 0;
    event_lock(ev);
    int err = guest_event_counter_read(&ev->record->counter, &value);
    if (err == -LINUX_EAGAIN) event_arm(ev);
    event_unlock(ev);
    if (err) return err;
    memcpy(buf, &value, sizeof(value));
    event_notify(ev, GUEST_EVENT_OUT);
    return (int64_t)sizeof(value);
}

static int64_t eventfd_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    if (len != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t value = 0;
    memcpy(&value, buf, sizeof(value));
    KernelEvent *ev = obj;
    event_lock(ev);
    int err = guest_event_counter_write(&ev->record->counter, value);
    if (err == -LINUX_EAGAIN) event_arm(ev);
    event_unlock(ev);
    if (err) return err;
    event_notify(ev, GUEST_EVENT_IN);
    return (int64_t)sizeof(value);
}

static uint32_t eventfd_poll_mask(void *obj) {
    KernelEvent *ev = obj;
    event_arm(ev);
    event_lock(ev);
    uint32_t mask = guest_event_counter_ready(ev->record->counter);
    event_unlock(ev);
    return mask;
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

static int eventfd_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("eventfd", out, cap);
}

// Snapshot: the counter, whether it counts as a semaphore, and the open flags.
static int eventfd_snapshot(void *obj, SnapshotWriter *out) {
    KernelEvent *ev = obj;
    event_lock(ev);
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_EVENTFD);
    snapshot_put_u64(out, ev->record->counter.value);
    snapshot_put_u8(out, (uint8_t)ev->record->counter.semaphore);
    snapshot_put_u32(out, ev->record->flags);
    event_unlock(ev);
    return 0;
}

// eventfd and timerfd keep their state under the instance's event lock (or KernelEvent.local_lock),
// so threads of a process read and write them beside each other (KernelFileOps.concurrent).
static const KernelFileOps eventfd_ops = {
    .scope = KSCOPE_INSTANCE,
    .concurrent = 1,
    .fixed_write_size = sizeof(uint64_t),
    .write_each_iovec = 1,
    .check_empty_read = 1,
    .check_empty_write = 1,
    .description_created = event_description_created,
    .snapshot = eventfd_snapshot,
    .read = eventfd_read,
    .write = eventfd_write,
    .poll_mask = eventfd_poll_mask,
    .wait_queue = event_wait_queue,
    .set_flags = event_set_flags,
    .get_flags = event_get_flags,
    .stat = eventfd_stat,
    .describe = eventfd_describe,
    .close = event_close,
    .fork_prepare = event_fork_prepare,
};

int64_t kernel_eventfd_create(GuestFdTable *table, uint32_t initial, unsigned flags) {
    unsigned valid = GUEST_EVENT_SEMAPHORE | KOPEN_NONBLOCK | KOPEN_CLOEXEC;
    if (flags & ~valid) return -LINUX_EINVAL;
    KernelEvent *ev = event_new(event_instance(), KERNEL_EVENT_COUNTER, KOPEN_RDWR | (flags & KOPEN_NONBLOCK));
    if (!ev) return -LINUX_ENOMEM;
    ev->record->counter = (GuestEventCounter){.value = initial, .semaphore = !!(flags & GUEST_EVENT_SEMAPHORE)};
    return guest_fd_add(table, (GuestFdResource){.metadata = ev, .kind = GUEST_FILE_KERNEL, .ops = &eventfd_ops},
                        (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

static int eventfd_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    GuestEventCounter state = {.value = snapshot_get_u64(in)};
    state.semaphore = snapshot_get_u8(in) != 0;
    unsigned open_flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    KernelEvent *ev = event_new(restore->process->instance, KERNEL_EVENT_COUNTER,
                                KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK));
    if (!ev) return -LINUX_ENOMEM;
    ev->record->counter = state;
    *out = (GuestFdResource){.metadata = ev, .kind = GUEST_FILE_KERNEL, .ops = &eventfd_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_eventfd_snapshot_kind = {KERNEL_SNAPSHOT_FILE_EVENTFD, 0, eventfd_restore, NULL};

// ============================================================================
// 2. Pure Core KernelTimerfd (zero background threads, folds into epoll/poll)
// ============================================================================

// The guest has no suspend state of its own. Alarm clocks use the same expiry queue as
// other timerfds and keep their clock and CAP_WAKE_ALARM checks.
static int timerfd_clock(int clockid) {
    switch (clockid) {
        case KERNEL_CLOCK_REALTIME_ALARM: return KERNEL_CLOCK_REALTIME;
        case KERNEL_CLOCK_BOOTTIME_ALARM: return KERNEL_CLOCK_BOOTTIME;
        case KERNEL_CLOCK_REALTIME:
        case KERNEL_CLOCK_MONOTONIC:
        case KERNEL_CLOCK_BOOTTIME: return clockid;
        default: return -LINUX_EINVAL;
    }
}

static int timerfd_permitted(int clockid) {
    if (clockid != KERNEL_CLOCK_REALTIME_ALARM && clockid != KERNEL_CLOCK_BOOTTIME_ALARM) return 1;
    return kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_WAKE_ALARM);
}

static int64_t timer_now_ns(int clockid) {
    if (clockid == KERNEL_CLOCK_REALTIME) return kernel_clock_realtime_ns();
    if (clockid == KERNEL_CLOCK_BOOTTIME) return kernel_clock_boottime_ns();
    return kernel_clock_monotonic_ns();
}

static int64_t timer_wait_deadline_ns(int clockid, int64_t target_ns) {
    if (clockid == KERNEL_CLOCK_MONOTONIC) return target_ns;
    return kernel_clock_recheck_deadline_ns(target_ns, timer_now_ns(clockid));
}

void kernel_timerfd_monitor_realtime(Instance *instance) {
    atomic_store(&instance->events->realtime_monitored, 1);
}

void kernel_timerfd_realtime_changed(Instance *instance) {
    KernelSharedEvents *events = instance->events;
    int changed = 0;
    events_lock(instance);
    KERNEL_SLOT_POOL_FOR_EACH(events, record_pool, slot) {
        KernelEventRecord *record = &events->records[slot - 1u];
        if (record->kind != KERNEL_EVENT_TIMER || !record->timer.cancel_on_set || record->timer.cancelled ||
            !kernel_object_live(instance->objects, record->id)) continue;
        record->timer.cancelled = 1;
        kernel_wake_notify(instance->wake, &record->wake, GUEST_EVENT_IN);
        source_notify(instance, &record->watchers, GUEST_EVENT_IN, NULL, 0);
        changed = 1;
    }
    events_unlock(instance);
    if (changed) kernel_wake_notify(instance->wake, &events->changed, GUEST_EVENT_IN);
}

static void timerfd_account_expirations(KernelSharedTimer *timer, int64_t now) {
    if (!timer->armed || now < timer->expiry_ns) return;

    uint64_t overruns = 0;
    if (timer->interval_ns > 0 && now < INT64_MAX) {
        uint64_t late = (uint64_t)now - (uint64_t)timer->expiry_ns;
        uint64_t interval = (uint64_t)timer->interval_ns;
        overruns = late / interval;
        int64_t until_next = (int64_t)(interval - late % interval);
        timer->expiry_ns = now > INT64_MAX - until_next ? INT64_MAX : now + until_next;
    } else {
        timer->armed = 0;
        timer->expiry_ns = 0;
    }
    uint64_t room = UINT64_MAX - timer->pending_expirations;
    timer->pending_expirations += overruns < room ? overruns + 1 : room;
}

static int64_t timerfd_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    if (len < sizeof(uint64_t)) return -LINUX_EINVAL;
    KernelEvent *t = obj;
    event_lock(t);
    KernelSharedTimer *timer = &t->record->timer;
    if (timer->cancelled) {
        timer->cancelled = 0;
        timer->pending_expirations = 0;
        // Discard an expiration already reached at cancellation. A deadline still in the future
        // can fire normally, for example after a backward wall-clock step.
        if (timer->armed && kernel_clock_realtime_ns() >= timer->expiry_ns) {
            timer->armed = 0;
            timer->expiry_ns = 0;
        }
        event_unlock(t);
        return -LINUX_ECANCELED;
    }
    if (timer->armed) timerfd_account_expirations(timer, timer_now_ns(timer->deadline_clockid));
    uint64_t expirations = timer->pending_expirations;
    if (!expirations) {
        event_arm(t);
        event_unlock(t);
        return -LINUX_EAGAIN;
    }
    timer->pending_expirations = 0;
    event_unlock(t);
    event_notify(t, GUEST_EVENT_IN);
    memcpy(buf, &expirations, sizeof(expirations));
    return (int64_t)sizeof(expirations);
}

static uint32_t timerfd_poll_mask(void *obj) {
    KernelEvent *t = obj;
    event_arm(t);
    event_lock(t);
    const KernelSharedTimer *timer = &t->record->timer;
    int ready = timer->cancelled || timer->pending_expirations ||
                (timer->armed && timer_now_ns(timer->deadline_clockid) >= timer->expiry_ns);
    event_unlock(t);
    return ready ? GUEST_EVENT_IN : 0;
}

static int64_t timerfd_next_deadline_ns(void *obj, uint32_t interest) {
    if (!(interest & GUEST_EVENT_IN)) return -1;
    KernelEvent *t = obj;
    event_lock(t);
    if (t->record->timer.cancelled || t->record->timer.pending_expirations) {
        event_unlock(t);
        return kernel_clock_monotonic_ns();
    }
    if (!t->record->timer.armed) {
        event_unlock(t);
        return -1;
    }
    int64_t dl = timer_wait_deadline_ns(t->record->timer.deadline_clockid, t->record->timer.expiry_ns);
    event_unlock(t);
    return dl;
}

static int timerfd_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("timerfd", out, cap);
}

// Version 0 uses the creation clock for the expiry. Version 1 records a separate deadline clock;
// version 2 also preserves cancellation eligibility and any unread cancellation. Version 3
// records unread expiration counts independently of the next deadline.
// Restore continues the guest monotonic clock (core/task/clock.h).
static int timerfd_snapshot(void *obj, SnapshotWriter *out) {
    KernelEvent *t = obj;
    event_lock(t);
    const KernelSharedTimer *timer = &t->record->timer;
    int separate_clock = timer->armed && timer->deadline_clockid != timer->creation_clockid;
    unsigned version = timer->cancel_on_set ? TIMERFD_SNAPSHOT_CANCEL_STATE
        : separate_clock ? TIMERFD_SNAPSHOT_DEADLINE_CLOCK : 0;
    if (timer->pending_expirations) version = TIMERFD_SNAPSHOT_EXPIRATIONS;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_TIMERFD, version));
    snapshot_put_u32(out, (uint32_t)timer->creation_clockid);
    snapshot_put_u8(out, timer->armed);
    snapshot_put_u64(out, (uint64_t)timer->expiry_ns);
    snapshot_put_u64(out, (uint64_t)timer->interval_ns);
    snapshot_put_u32(out, t->record->flags);
    if (version >= TIMERFD_SNAPSHOT_DEADLINE_CLOCK) snapshot_put_u8(out, timer->deadline_clockid);
    if (version >= TIMERFD_SNAPSHOT_CANCEL_STATE) snapshot_put_u8(out, timer->cancelled);
    if (version >= TIMERFD_SNAPSHOT_EXPIRATIONS) {
        snapshot_put_u8(out, timer->cancel_on_set);
        snapshot_put_u64(out, timer->pending_expirations);
    }
    event_unlock(t);
    return 0;
}

static const KernelFileOps timerfd_ops = {
    .scope = KSCOPE_INSTANCE,
    .concurrent = 1,
    .check_empty_read = 1,
    .no_stream_write = 1,
    .description_created = event_description_created,
    .snapshot = timerfd_snapshot,
    .read = timerfd_read,
    .poll_mask = timerfd_poll_mask,
    .wait_queue = event_wait_queue,
    .next_deadline_ns = timerfd_next_deadline_ns,
    .set_flags = event_set_flags,
    .get_flags = event_get_flags,
    .stat = eventfd_stat,
    .describe = timerfd_describe,
    .close = event_close,
    .fork_prepare = event_fork_prepare,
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

static int timerfd_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    int clockid = (int)snapshot_get_u32(in);
    int base_clock = timerfd_clock(clockid);
    int armed = snapshot_get_u8(in) != 0;
    int64_t expiry_ns = (int64_t)snapshot_get_u64(in);
    int64_t interval_ns = (int64_t)snapshot_get_u64(in);
    unsigned open_flags = snapshot_get_u32(in);
    int deadline_clockid = version >= TIMERFD_SNAPSHOT_DEADLINE_CLOCK ? snapshot_get_u8(in) : base_clock;
    int cancelled = version >= TIMERFD_SNAPSHOT_CANCEL_STATE && snapshot_get_u8(in) != 0;
    int cancel_on_set = version == TIMERFD_SNAPSHOT_CANCEL_STATE;
    uint64_t pending_expirations = 0;
    if (version >= TIMERFD_SNAPSHOT_EXPIRATIONS) {
        cancel_on_set = snapshot_get_u8(in) != 0;
        pending_expirations = snapshot_get_u64(in);
    }
    if (in->error) return in->error;
    if (base_clock < 0 || timerfd_clock(deadline_clockid) != deadline_clockid || deadline_clockid < 0)
        return -LINUX_EINVAL;
    if (cancelled && !cancel_on_set) return -LINUX_EINVAL;
    Instance *instance = restore->process->instance;
    if (cancel_on_set) {
        if (base_clock != KERNEL_CLOCK_REALTIME || deadline_clockid != KERNEL_CLOCK_REALTIME) return -LINUX_EINVAL;
        if (!atomic_load(&instance->events->realtime_monitored)) return -LINUX_ENOTSUP;
    }
    KernelEvent *t = event_new(instance, KERNEL_EVENT_TIMER,
                               KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK));
    if (!t) return -LINUX_ENOMEM;
    event_lock(t);
    t->record->timer = (KernelSharedTimer){.creation_clockid = clockid, .deadline_clockid = deadline_clockid,
        .armed = armed, .expiry_ns = expiry_ns, .interval_ns = interval_ns,
        .cancel_on_set = cancel_on_set, .cancelled = cancelled, .pending_expirations = pending_expirations};
    event_unlock(t);
    *out = (GuestFdResource){.metadata = t, .kind = GUEST_FILE_KERNEL, .ops = &timerfd_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_timerfd_snapshot_kind = {
    KERNEL_SNAPSHOT_FILE_TIMERFD, TIMERFD_SNAPSHOT_EXPIRATIONS, timerfd_restore, NULL,
};

int64_t kernel_timerfd_create(GuestFdTable *table, int clockid, unsigned flags) {
    if (timerfd_clock(clockid) < 0 || (flags & ~(unsigned)(KOPEN_NONBLOCK | KOPEN_CLOEXEC))) return -LINUX_EINVAL;
    if (!timerfd_permitted(clockid)) return -LINUX_EPERM;
    KernelEvent *t = event_new(event_instance(), KERNEL_EVENT_TIMER, KOPEN_RDWR | (flags & KOPEN_NONBLOCK));
    if (!t) return -LINUX_ENOMEM;
    t->record->timer.creation_clockid = clockid;
    return guest_fd_add(table, (GuestFdResource){.metadata = t, .kind = GUEST_FILE_KERNEL, .ops = &timerfd_ops},
                        (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

static void timerfd_get_spec(KernelSharedTimer *timer, KernelTimespec value[2]) {
    value[0] = ns_to_ts(timer->interval_ns);
    value[1] = (KernelTimespec){0, 0};
    if (timer->armed) {
        int64_t now = timer_now_ns(timer->deadline_clockid);
        timerfd_account_expirations(timer, now);
        if (timer->armed) {
            uint64_t remaining = (uint64_t)timer->expiry_ns - (uint64_t)now;
            value[1] = ns_to_ts(remaining > INT64_MAX ? INT64_MAX : (int64_t)remaining);
        }
    }
}

int64_t kernel_timerfd_settime(GuestFdTable *table, int fd, int flags,
                               const KernelTimespec new_val[2], KernelTimespec old_val[2]) {
    const int cancel_flags = LINUX_TFD_TIMER_ABSTIME | LINUX_TFD_TIMER_CANCEL_ON_SET;
    if (flags & ~cancel_flags) return -LINUX_EINVAL;
    const GuestFdResource *res = guest_fd_get(table, fd);
    if (!res) return -LINUX_EBADF;
    if (res->kind != GUEST_FILE_KERNEL || res->ops != &timerfd_ops) return -LINUX_EINVAL;
    int64_t interval_ns = 0, value_ns = 0;
    int err = ts_to_ns(new_val[0], &interval_ns);
    if (!err) err = ts_to_ns(new_val[1], &value_ns);
    if (err) return err;

    KernelEvent *t = res->metadata;
    event_lock(t);
    KernelSharedTimer *timer = &t->record->timer;
    int clockid = timer->creation_clockid;
    if (!timerfd_permitted(clockid)) {
        event_unlock(t);
        return -LINUX_EPERM;
    }
    int base_clock = timerfd_clock(clockid);
    int cancel_on_set = base_clock == KERNEL_CLOCK_REALTIME && (flags & cancel_flags) == cancel_flags;
    if (cancel_on_set && !atomic_load(&t->instance->events->realtime_monitored)) {
        event_unlock(t);
        return -LINUX_ENOTSUP;
    }
    if (old_val) timerfd_get_spec(timer, old_val);
    int cancelled = cancel_on_set && timer->cancelled && value_ns != 0;
    timer->cancel_on_set = cancel_on_set;
    if (!cancel_on_set || value_ns) timer->cancelled = 0;
    timer->pending_expirations = 0;
    timer->armed = value_ns != 0;
    timer->interval_ns = interval_ns;
    timer->expiry_ns = value_ns;
    timer->deadline_clockid = base_clock;
    if (timer->armed && !(flags & LINUX_TFD_TIMER_ABSTIME)) {
        if (clockid == KERNEL_CLOCK_REALTIME) timer->deadline_clockid = KERNEL_CLOCK_MONOTONIC;
        int64_t now = timer_now_ns(timer->deadline_clockid);
        timer->expiry_ns = (now > INT64_MAX - value_ns) ? INT64_MAX : now + value_ns;
    }
    event_unlock(t);
    event_notify(t, GUEST_EVENT_IN);
    return cancelled ? -LINUX_ECANCELED : 0;
}

int64_t kernel_timerfd_gettime(GuestFdTable *table, int fd, KernelTimespec cur_val[2]) {
    const GuestFdResource *res = guest_fd_get(table, fd);
    if (!res) return -LINUX_EBADF;
    if (res->kind != GUEST_FILE_KERNEL || res->ops != &timerfd_ops) return -LINUX_EINVAL;
    KernelEvent *t = res->metadata;
    event_lock(t);
    timerfd_get_spec(&t->record->timer, cur_val);
    event_unlock(t);
    return 0;
}

int64_t kernel_timerfd_settime_guest(GuestFdTable *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelTimespec new_val[2], old_val[2];
    if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(new_val), GUEST_READ) != sizeof(new_val))
        return -LINUX_EFAULT;
    if (args[3] && guest_memory_prefix(memory, (GuestAddress){args[3]}, sizeof(old_val), GUEST_WRITE) != sizeof(old_val))
        return -LINUX_EFAULT;
    guest_memory_read(memory, args[2], new_val, sizeof(new_val));
    int64_t rc = kernel_timerfd_settime(files, (int)(uint32_t)args[0], (int)(uint32_t)args[1], new_val,
                                        args[3] ? old_val : NULL);
    if (rc == 0 && args[3])
        guest_memory_write(memory, args[3], old_val, sizeof(old_val));
    return rc;
}

int64_t kernel_timerfd_gettime_guest(GuestFdTable *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelTimespec cur_val[2];
    if (guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(cur_val), GUEST_WRITE) != sizeof(cur_val))
        return -LINUX_EFAULT;
    int64_t rc = kernel_timerfd_gettime(files, (int)(uint32_t)args[0], cur_val);
    if (rc == 0)
        guest_memory_write(memory, args[1], cur_val, sizeof(cur_val));
    return rc;
}

// ============================================================================
// 3. Unified KernelEpoll + Dual-Path Windows Wakeup (CV vs WSAPoll+self-wake)
// ============================================================================

typedef struct EpollWatch {
    struct EpollWatch *next;
    struct EpollWatch *prev;
    struct EpollWatch *file_next;
    GuestFileDescription *file;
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
    KernelEpollObservation nested;
    int exclusive; // added with EPOLLEXCLUSIVE, which no EPOLL_CTL_MOD may change
} EpollWatch;

enum { EPOLL_BUCKETS_INIT = 64 };

struct KernelEpoll {
    KernelEpoll *next;
    KernelEpollRegistry *reg;
    KernelWaiterQueue ctrl_wq; // Notified on epoll_ctl / watched file destroy
    EpollWatch *watches;
    EpollWatch **file_buckets;
    size_t file_bucket_mask;
    size_t watch_count;
    KernelEvent *shared;
};

static inline size_t epoll_file_hash(const GuestFileDescription *file) {
    uintptr_t v = (uintptr_t)file;
    return (size_t)((v >> 4) ^ (v >> 13) ^ (v >> 22));
}

static EpollWatch *epoll_watch_find(const KernelEpoll *ep, int fd, const GuestFileDescription *file) {
    if (!ep->file_buckets) return NULL;
    size_t b = epoll_file_hash(file) & ep->file_bucket_mask;
    for (EpollWatch *w = ep->file_buckets[b]; w; w = w->file_next)
        if (w->file == file && w->fd == fd) return w;
    return NULL;
}

static void epoll_watch_unlink(KernelEpoll *ep, EpollWatch *w) {
    if (w->prev) w->prev->next = w->next;
    else ep->watches = w->next;
    if (w->next) w->next->prev = w->prev;
    if (ep->file_buckets) {
        size_t b = epoll_file_hash(w->file) & ep->file_bucket_mask;
        EpollWatch **link = &ep->file_buckets[b];
        while (*link) {
            if (*link == w) {
                *link = w->file_next;
                break;
            }
            link = &(*link)->file_next;
        }
    }
    --ep->watch_count;
}

static void epoll_watch_insert(KernelEpoll *ep, EpollWatch *w) {
    guest_file_mark_epoll_watched((GuestFileDescription *)w->file);
    w->prev = NULL;
    w->next = ep->watches;
    if (ep->watches) ep->watches->prev = w;
    ep->watches = w;
    if (ep->file_buckets) {
        size_t b = epoll_file_hash(w->file) & ep->file_bucket_mask;
        w->file_next = ep->file_buckets[b];
        ep->file_buckets[b] = w;
    }
    ++ep->watch_count;
}

static void epoll_buckets_rehash(KernelEpoll *ep, EpollWatch **new_buckets, size_t new_cap) {
    size_t mask = new_cap - 1;
    for (EpollWatch *w = ep->watches; w; w = w->next) {
        size_t b = epoll_file_hash(w->file) & mask;
        w->file_next = new_buckets[b];
        new_buckets[b] = w;
    }
    ep->file_buckets = new_buckets;
    ep->file_bucket_mask = mask;
}

static const KernelFileOps epoll_ops;
static uint32_t epoll_poll_mask(void *obj);
static int64_t epoll_poll_deadline(void *obj, uint32_t interest);

static KernelWaiterQueue *epoll_poll_queue(void *obj, int for_write) {
    (void)for_write;
    KernelEpoll *ep = obj;
    kernel_wake_arm(ep->shared->instance->wake, &ep->shared->instance->events->changed);
    return &ep->shared->watch.queue;
}

static void epoll_description_created(void *obj, GuestFileDescription *wrapper) {
    KernelEpoll *ep = obj;
    event_description_created(ep->shared, wrapper);
}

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
    free(ep->file_buckets);
    kernel_wq_destroy(&ep->ctrl_wq);
    event_close(ep->shared);
    free(ep);
}

static int epoll_fork_prepare(void *obj, int32_t child, int undo) {
    KernelEpoll *ep = obj;
    int error = event_fork_prepare(ep->shared, child, undo);
    if (!error && !undo && ep->watch_count) {
        KernelEvent *event = ep->shared;
        error = kernel_object_local_only(event->instance->objects, event->id, child, 1);
        if (error) event_fork_prepare(event, child, 1);
    }
    return error;
}

static void epoll_local_queue_empty(KernelEpoll *ep) {
    if (!ep->watch_count) {
        KernelEvent *event = ep->shared;
        kernel_object_local_only(event->instance->objects, event->id, event->instance->processes->self, 0);
    }
}

static int epoll_get_flags(void *obj) {
    (void)obj;
    return KOPEN_RDWR;
}

static int epoll_describe(void *obj, char *out, size_t cap) {
    (void)obj;
    return kernel_file_anon_name("eventpoll", out, cap);
}

static int watch_target(const GuestFdResource *resource, int create, KernelObjectId *id, int *kind) {
    *kind = KERNEL_EPOLL_EVENT;
    if (!resource) return 0;
    if (resource->kind == GUEST_FILE_KERNEL) {
        if (kernel_event_file_id(resource, id)) return 1;
        *kind = KERNEL_EPOLL_FIFO;
        if (kernel_shared_fifo_file_id(resource, id)) return 1;
        uint32_t endpoint;
        if (kernel_unix_file(resource, &endpoint, NULL)) {
            *kind = KERNEL_EPOLL_UNIX;
            *id = (KernelObjectId){.index = endpoint};
            return 1;
        }
        return 0;
    }
    uint32_t endpoint;
    if (guest_socket_local_endpoint(resource, &endpoint)) {
        *kind = KERNEL_EPOLL_UNIX;
        *id = (KernelObjectId){.index = endpoint};
        return 1;
    }
    *kind = KERNEL_EPOLL_HOST;
    return resource->ops && resource->ops->poll_description ?
           resource->ops->poll_description(resource->metadata, create, id) : 0;
}

static void shared_watch_sweep(KernelEvent *ep) {
    KernelSharedEvents *events = ep->instance->events;
    uint32_t cur = ep->record->watch_head;
    while (cur) {
        KernelSharedEpollWatch *watch = &events->watches[cur - 1];
        uint32_t next = watch->next;
        uint32_t ready;
        int live = watch->target_kind == KERNEL_EPOLL_UNIX ?
                   kernel_unix_poll_state(ep->instance->unix_sockets, watch->target.index, &ready, NULL, NULL) :
                   kernel_object_live(ep->instance->objects, watch->target);
        if (!live) free_shared_watch_index(events, cur);
        cur = next;
    }
}

static uint32_t shared_watch_find(KernelEvent *ep, KernelObjectId target, int fd) {
    KernelSharedEvents *events = ep->instance->events;
    uint32_t b = shared_watch_bucket(ep->event_slot, fd, target.index);
    uint32_t cur = events->watch_hash[b];
    while (cur) {
        KernelSharedEpollWatch *watch = &events->watches[cur - 1];
        uint32_t hnext = watch->hash_next;
        if (watch->epoll_slot == ep->event_slot && watch->fd == fd &&
            kernel_object_same(watch->target, target)) {
            uint32_t ready;
            int live = watch->target_kind == KERNEL_EPOLL_UNIX ?
                       kernel_unix_poll_state(ep->instance->unix_sockets, watch->target.index, &ready, NULL, NULL) :
                       kernel_object_live(ep->instance->objects, watch->target);
            if (live) return cur;
            free_shared_watch_index(events, cur);
        }
        cur = hnext;
    }
    return 0;
}

// Check the new edge and any ancestors of its parent while holding the events
// lock. Each node caches the longest path from it, counting itself.
static int shared_epoll_depth(Instance *instance, uint32_t from_slot, uint32_t parent_slot,
                               uint32_t child_slot, int8_t *depths, uint32_t limit) {
    if (!from_slot || from_slot > limit) return 1;
    int depth = depths[from_slot];
    if (depth) return depth;
    depths[from_slot] = -1;
    depth = 1;
    KernelSharedEvents *events = instance->events;
    if (from_slot == parent_slot) {
        int next = shared_epoll_depth(instance, child_slot, parent_slot, child_slot, depths, limit);
        if (next < 0 || next == EPOLL_NEST_LIMIT) return -1;
        depth = next + 1;
    }
    for (uint32_t link = events->records[from_slot - 1u].watch_head; link; link = events->watches[link - 1].next) {
        const KernelSharedEpollWatch *watch = &events->watches[link - 1];
        if (watch->target_kind != KERNEL_EPOLL_EVENT || !watch->target_slot || watch->target_slot > limit ||
            events->records[watch->target_slot - 1u].kind != KERNEL_EVENT_EPOLL ||
            !kernel_object_live(instance->objects, watch->target)) continue;
        int next = shared_epoll_depth(instance, watch->target_slot, parent_slot, child_slot, depths, limit);
        if (next < 0 || next == EPOLL_NEST_LIMIT) return -1;
        if (depth <= next) depth = next + 1;
    }
    depths[from_slot] = (int8_t)depth;
    return depth;
}

static int shared_epoll_can_nest(KernelEvent *parent, KernelObjectId child) {
    Instance *instance = parent->instance;
    KernelSharedEvents *events = instance->events;
    uint32_t child_slot = event_slot_of(instance, child);
    if (!child_slot) return 0;
    uint32_t limit = events->record_pool.used;
    int8_t inline_depths[65] = {0};
    int8_t *depths = limit < 65u ? inline_depths : calloc(limit + 1u, sizeof(*depths));
    if (!depths) return 0;
    int ok = 1;
    KERNEL_SLOT_POOL_FOR_EACH(events, record_pool, slot) {
        KernelEventRecord *record = &events->records[slot - 1u];
        if (record->kind == KERNEL_EVENT_EPOLL && kernel_object_live(instance->objects, record->id) &&
            shared_epoll_depth(instance, slot, parent->event_slot, child_slot, depths, limit) < 0) {
            ok = 0;
            break;
        }
    }
    if (depths != inline_depths) free(depths);
    return ok;
}

static int resolve_shared_watch_fd(const GuestFdTable *files, int hint_fd, KernelObjectId target) {
    KernelObjectId found;
    int host;
    const GuestFdResource *res = guest_fd_get(files, hint_fd);
    if (res && watch_target(res, 0, &found, &host) > 0 && kernel_object_same(found, target)) return hint_fd;
    for (int fd = guest_fd_next(files, 0); fd >= 0; fd = guest_fd_next(files, fd + 1)) {
        res = guest_fd_get(files, fd);
        if (res && watch_target(res, 0, &found, &host) > 0 && kernel_object_same(found, target)) return fd;
    }
    return -1;
}

static int resolve_local_watch_fd(const GuestFdTable *files, int hint_fd, const GuestFileDescription *file) {
    if (guest_fd_file(files, hint_fd) == file) return hint_fd;
    for (int fd = guest_fd_next(files, 0); fd >= 0; fd = guest_fd_next(files, fd + 1))
        if (guest_fd_file(files, fd) == file) return fd;
    return -1;
}

static int shared_snapshot(KernelEpoll *ep, SnapshotWriter *out) {
    KernelEvent *shared = ep->shared;
    KernelSharedEvents *events = shared->instance->events;
    event_lock(shared);
    shared_watch_sweep(shared); // remove departed targets before counting
    uint32_t count = 0;
    for (const EpollWatch *w = ep->watches; w; w = w->next)
        if (resolve_local_watch_fd(ep->reg->files, w->fd, w->file) >= 0) ++count;
    for (uint32_t link = shared->record->watch_head; link; link = events->watches[link - 1].next) {
        KernelSharedEpollWatch *watch = &events->watches[link - 1];
        if (resolve_shared_watch_fd(ep->reg->files, watch->fd, watch->target) >= 0) ++count;
    }
    snapshot_put_u32(out, count);
    for (uint32_t link = shared->record->watch_head; link; link = events->watches[link - 1].next) {
        const KernelSharedEpollWatch *watch = &events->watches[link - 1];
        int fd = resolve_shared_watch_fd(ep->reg->files, watch->fd, watch->target);
        if (fd < 0) continue;
        snapshot_put_u32(out, (uint32_t)fd);
        snapshot_put_u32(out, watch->event.flags | (watch->exclusive ? EPOLL_EXCLUSIVE : 0));
        snapshot_put_u64(out, watch->event.data);
        snapshot_put_u8(out, watch->armed);
    }
    event_unlock(shared);
    return 0;
}

// Snapshot: the interest list, by descriptor (link puts it back once every descriptor is there).
static int epoll_snapshot(void *obj, SnapshotWriter *out) {
    KernelEpoll *ep = obj;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_EPOLL);
    int error = shared_snapshot(ep, out);
    if (error) return error;
    for (const EpollWatch *w = ep->watches; w; w = w->next) {
        int fd = resolve_local_watch_fd(ep->reg->files, w->fd, w->file);
        if (fd < 0) continue;
        snapshot_put_u32(out, (uint32_t)fd);
        snapshot_put_u32(out, w->event.flags | (w->exclusive ? EPOLL_EXCLUSIVE : 0));
        snapshot_put_u64(out, w->event.data);
        snapshot_put_u8(out, (uint8_t)w->armed);
    }
    return 0;
}

static const KernelFileOps epoll_ops = {
    .scope = KSCOPE_INSTANCE,
    .description_created = epoll_description_created,
    .snapshot = epoll_snapshot,
    .get_flags = epoll_get_flags,
    .stat = eventfd_stat,
    .describe = epoll_describe,
    .poll_mask = epoll_poll_mask,
    .next_deadline_ns = epoll_poll_deadline,
    .wait_queue = epoll_poll_queue,
    .close = epoll_close,
    .fork_prepare = epoll_fork_prepare,
};

void kernel_epoll_registry_init(KernelEpollRegistry *reg, GuestFdTable *files,
                                KernelBlockHooks hooks, KernelHostPollOps host_poll) {
    memset(reg, 0, sizeof(*reg));
    reg->files = files;
    files->epolls = reg;
    reg->hooks = hooks;
    reg->host_poll = host_poll;
#ifdef _WIN32
    reg->self_wake_sock = INVALID_SOCKET;
#endif
}

void kernel_epoll_on_file_destroy(KernelEpollRegistry *reg, const GuestFileDescription *file) {
    if (!guest_file_epoll_watched(file)) return;
    destroy_lock(reg);
    for (KernelEpoll *ep = reg->epolls; ep; ep = ep->next) {
        if (!ep->watch_count || !ep->file_buckets) continue;
        int removed = 0;
        size_t b = epoll_file_hash(file) & ep->file_bucket_mask;
        EpollWatch **link = &ep->file_buckets[b];
        while (*link) {
            if ((*link)->file == file) {
                EpollWatch *dead = *link;
                *link = dead->file_next;
                if (dead->prev) dead->prev->next = dead->next;
                else ep->watches = dead->next;
                if (dead->next) dead->next->prev = dead->prev;
                free(dead);
                --ep->watch_count;
                removed = 1;
            } else {
                link = &(*link)->file_next;
            }
        }
        if (removed) {
            epoll_local_queue_empty(ep);
            kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_HUP);
        }
    }
    destroy_unlock(reg);
}

static KernelEpoll *epoll_new(KernelEpollRegistry *reg, KernelEvent *shared) {
    KernelEpoll *ep = calloc(1, sizeof(*ep));
    if (!ep) return NULL;
    ep->reg = reg;
    ep->shared = shared;
    kernel_wq_init(&ep->ctrl_wq);
    // Under the list's lock: another thread's last reference to some file may walk it meanwhile
    // (kernel_epoll_on_file_destroy), in a call that holds the process's files only for reading.
    destroy_lock(reg);
    ep->next = reg->epolls;
    reg->epolls = ep;
    destroy_unlock(reg);
    return ep;
}

int64_t kernel_epoll_create(KernelEpollRegistry *reg, GuestFdTable *files, unsigned flags) {
    if (flags & ~KOPEN_CLOEXEC) return -LINUX_EINVAL;
    KernelEvent *shared = event_new(event_instance(), KERNEL_EVENT_EPOLL, KOPEN_RDWR);
    if (!shared) return -LINUX_ENOMEM;
    KernelEpoll *ep = epoll_new(reg, shared);
    if (!ep) {
        event_close(shared);
        return -LINUX_ENOMEM;
    }
    int fd = guest_fd_add(files,
                          (GuestFdResource){.metadata = ep, .kind = GUEST_FILE_KERNEL, .ops = &epoll_ops},
                          (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
    return fd;
}

int kernel_event_file_id(const GuestFdResource *resource, KernelObjectId *id) {
    KernelEvent *event;
    if (!resource) return 0;
    if (resource->ops == &eventfd_ops || resource->ops == &timerfd_ops) event = resource->metadata;
    else if (resource->ops == &epoll_ops) event = ((KernelEpoll *)resource->metadata)->shared;
    else return 0;
    *id = event->id;
    return 1;
}

int kernel_event_file_adopt(Instance *instance, KernelEpollRegistry *reg, KernelObjectId id, GuestFdResource *out) {
    KernelObjectKey key;
    if (!instance || !instance->events || kernel_object_key(instance->objects, id, &key) ||
        key.kind != KERNEL_OBJECT_EVENT || !kernel_object_held(instance->objects, id, instance->processes->self))
        return -LINUX_ESTALE;
    events_lock(instance);
    uint32_t slot = event_slot_of(instance, id);
    KernelEventRecord *record = slot ? &instance->events->records[slot - 1u] : NULL;
    unsigned kind = record ? record->kind : 0;
    events_unlock(instance);
    if (!record) return -LINUX_ESTALE;
    if (kind == KERNEL_EVENT_EPOLL && !reg) return -LINUX_EINVAL;
    KernelEvent *event = calloc(1, sizeof(*event));
    if (!event) return -LINUX_ENOMEM;
    KernelEpoll *ep = NULL;
    if (kind == KERNEL_EVENT_EPOLL) {
        ep = epoll_new(reg, event);
        if (!ep) {
            free(event);
            return -LINUX_ENOMEM;
        }
    }
    event_bind(event, instance, id, slot, record);
    const KernelFileOps *ops = kind == KERNEL_EVENT_TIMER ? &timerfd_ops : &eventfd_ops;
    void *object = event;
    if (ep) {
        // A new worker adopts the instance watch list. Native fork keeps
        // the existing wrapper and its process-local list instead.
        epoll_local_queue_empty(ep);
        object = ep;
        ops = &epoll_ops;
    }
    *out = (GuestFdResource){.metadata = object, .kind = GUEST_FILE_KERNEL, .ops = ops};
    return 0;
}

static int resource_can_epoll(KernelEpollRegistry *reg, GuestFdResource res) {
    if (res.kind == GUEST_FILE_KERNEL) return res.ops && res.ops->poll_mask;
    return reg->host_poll.can_epoll && reg->host_poll.can_epoll(res);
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

static int validate_epoll_event(int op, GuestFdResource target, GuestFdEvent *event, int *exclusive) {
    enum { WAKEUP = 1u << 29 };
    *exclusive = (event->flags & EPOLL_EXCLUSIVE) != 0;
    // Ordinary registrations keep their interest mask and only report bits the source signals.
    // Linux restricts the mask for exclusive registrations.
    if (*exclusive) {
        uint32_t exclusive_ok = GUEST_EVENT_IN | GUEST_EVENT_OUT |
                                GUEST_EVENT_ERR | GUEST_EVENT_HUP | WAKEUP | GUEST_EVENT_EDGE | EPOLL_EXCLUSIVE;
        if (op == GUEST_EVENT_MOD || (event->flags & ~exclusive_ok) ||
            (target.kind == GUEST_FILE_KERNEL && target.ops == &epoll_ops))
            return -LINUX_EINVAL;
    }
    // EPOLLWAKEUP needs no suspend to hold off.
    event->flags &= ~(uint32_t)(WAKEUP | EPOLL_EXCLUSIVE);
    return 0;
}

// Puts watch `index` of `epoll` on its source's list (shared_events.h, KernelEpollSourceList), so
// that the source's changes wake the epoll. A nested epoll's list hears what wakes it (wake_epoll);
// its process-local watches, which no list sees, the enclosing wait looks at again after a short
// sleep (shared_epoll_readable), as it did before.
static void link_shared_source(KernelEvent *epoll, uint32_t index) {
    KernelSharedEvents *events = epoll->instance->events;
    KernelSharedEpollWatch *watch = &events->watches[index - 1];
    KernelEpollSourceList *list;
    uint32_t ready = 0;
    unsigned access = KOPEN_RDWR;
    int selective = 0;
    watch->epoll = epoll->id;
    watch->epoll_slot = epoll->event_slot;
    switch (watch->target_kind) {
    case KERNEL_EPOLL_FIFO: {
        if (!kernel_shared_fifo_watch_source(epoll->instance, watch->target, &watch->source, &access, &ready)) return;
        KernelEpollFifoSource *fifo = &events->fifo_sources[watch->source.index - 1];
        list = &fifo->watchers;
        if (fifo->generation != watch->source.generation) {
            fifo->generation = watch->source.generation;
            list->head = list->tail = 0;
        }
        selective = 1;
        break;
    }
    case KERNEL_EPOLL_UNIX: {
        uint32_t generation, endpoint = kernel_unix_ref_endpoint(watch->target.index, &generation);
        if (endpoint >= KERNEL_UNIX_ENDPOINTS) return;
        watch->source = (KernelObjectId){.index = endpoint, .generation = generation};
        list = target_list(&events->unix_sources[endpoint], generation);
        break;
    }
    case KERNEL_EPOLL_HOST:
        watch->source = watch->target;
        list = target_list(&events->host_sources[watch->target.index], watch->target.generation);
        break;
    default: {
        uint32_t tslot = event_slot_of(epoll->instance, watch->target);
        if (!tslot) return;
        watch->target_slot = tslot;
        KernelEventRecord *record = &events->records[tslot - 1u];
        watch->source = watch->target;
        list = &record->watchers;
        if (record->kind == KERNEL_EVENT_COUNTER) {
            ready = guest_event_counter_ready(record->counter);
            selective = 1;
        }
        break;
    }
    }
    if (watch->exclusive && selective) {
        watch->selective = 1;
        watch->exclusive_access = (uint8_t)access;
        watch->exclusive_queued = (ready & (watch->event.flags | GUEST_EVENT_HUP | GUEST_EVENT_ERR)) != 0;
    }
    watch->source_next = 0;
    watch->source_prev = list->tail;
    if (list->tail) events->watches[list->tail - 1].source_next = index;
    else atomic_store_explicit(&list->head, index, memory_order_relaxed);
    list->tail = index;
    watch->linked = 1;
}

static int shared_epoll_ctl(KernelEvent *ep, int op, int fd, GuestFdResource resource,
                            KernelObjectId target, int kind, GuestFdEvent event, int exclusive) {
    KernelSharedEvents *events = ep->instance->events;
    event_lock(ep);
    uint32_t found = shared_watch_find(ep, target, fd);
    int result = 0;
    if (op == GUEST_EVENT_ADD && found) result = -LINUX_EEXIST;
    else if (op != GUEST_EVENT_ADD && !found) result = -LINUX_ENOENT;
    else if (op == GUEST_EVENT_DEL) free_shared_watch_index(events, found);
    else if (op == GUEST_EVENT_MOD && events->watches[found - 1].exclusive) result = -LINUX_EINVAL;
    else {
        if (!found && resource.ops == &epoll_ops && !shared_epoll_can_nest(ep, target)) result = -LINUX_ELOOP;
        uint32_t index = found;
        if (!index && !result) {
            if (!events->watches_free && events->watches_used == KERNEL_INSTANCE_EPOLL_WATCHES) {
                KERNEL_SLOT_POOL_FOR_EACH(events, record_pool, slot) {
                    KernelEventRecord *record = &events->records[slot - 1u];
                    if (!kernel_object_live(ep->instance->objects, record->id))
                        retire_event_record_locked(events, slot);
                }
            }
            if (events->watches_free) {
                index = events->watches_free;
                events->watches_free = events->watches[index - 1].next;
            } else if (events->watches_used < KERNEL_INSTANCE_EPOLL_WATCHES) {
                index = ++events->watches_used;
            } else {
                result = -LINUX_ENOSPC;
            }
        }
        if (!result) {
            KernelSharedEpollWatch *watch = &events->watches[index - 1];
            uint32_t next = op == GUEST_EVENT_MOD ? watch->next : 0;
            uint32_t prev = op == GUEST_EVENT_MOD ? watch->prev : 0;
            uint32_t hash_next = op == GUEST_EVENT_MOD ? watch->hash_next : 0;
            if (op == GUEST_EVENT_MOD) unlink_source(events, watch); // linked again below
            *watch = (KernelSharedEpollWatch){.next = next, .prev = prev, .hash_next = hash_next,
                                             .target = target, .fd = fd, .event = event,
                                             .epoll_slot = ep->event_slot,
                                             .armed = 1, .initial_edge = 1, .exclusive = (uint8_t)exclusive,
                                             .target_kind = (uint8_t)kind};
            if (op == GUEST_EVENT_ADD) {
                shared_watch_list_insert(events, ep->record, index);
                shared_watch_hash_link(events, index);
            }
            link_shared_source(ep, index);
            if (kind == KERNEL_EPOLL_HOST && op == GUEST_EVENT_ADD) {
                KernelHostReady *ready = &events->host_ready[target.index];
                if (events->host_ready_used <= target.index) events->host_ready_used = target.index + 1u;
                if (ready->generation != target.generation) kernel_host_ready_reset(ready, target.generation);
                uint32_t w = atomic_load_explicit(&ready->watchers, memory_order_relaxed);
                atomic_store_explicit(&ready->watchers, w + 1u, memory_order_release);
            }
        }
    }
    // Its waiters look again, and the epolls that watch it: the new watch may make it readable.
    if (!result) wake_epoll(ep->instance, ep->record, 0);
    event_unlock(ep);
    if (!result) {
        kernel_wake_notify(ep->instance->wake, &events->changed, GUEST_EVENT_IN);
        if (kind == KERNEL_EPOLL_HOST)
            kernel_wake_notify(ep->instance->wake, &events->host_requests, GUEST_EVENT_IN);
    }
    return result;
}

int64_t kernel_epoll_ctl(KernelEpollRegistry *reg, GuestFdTable *files, int epfd, int op, int fd, GuestFdEvent event) {
    const GuestFdResource *ep_res = guest_fd_get(files, epfd);
    if (!ep_res) return -LINUX_EBADF;

    GuestFileDescription *target_file = guest_fd_file(files, fd);
    if (!target_file) return -LINUX_EBADF;
    GuestFdResource target_res = *guest_file_resource(target_file);
    if (!resource_can_epoll(reg, target_res)) return -LINUX_EPERM;
    if (ep_res->kind != GUEST_FILE_KERNEL || ep_res->ops != &epoll_ops) return -LINUX_EINVAL;

    KernelEpoll *ep = ep_res->metadata;
    if (target_res.ops == &epoll_ops && target_res.metadata == ep) return -LINUX_EINVAL;
    if (op != GUEST_EVENT_ADD && op != GUEST_EVENT_DEL && op != GUEST_EVENT_MOD) return -LINUX_EINVAL;

    // Event validation precedes interest lookup for both local and shared epolls.
    int exclusive = 0;
    if (op != GUEST_EVENT_DEL) {
        int error = validate_epoll_event(op, target_res, &event, &exclusive);
        if (error) return error;
    }
    destroy_lock(reg);
    EpollWatch *found = epoll_watch_find(ep, fd, target_file);
    destroy_unlock(reg);
    // A socket may have acquired a shared description after this local watch was registered.
    if (!found && ep->shared) {
        KernelObjectId target;
        int host;
        int shared = watch_target(&target_res, op == GUEST_EVENT_ADD, &target, &host);
        if (shared < 0) return shared;
        if (shared) return shared_epoll_ctl(ep->shared, op, fd, target_res, target, host, event, exclusive);
    }
    if (op == GUEST_EVENT_DEL) {
        if (!found) return -LINUX_ENOENT;
        destroy_lock(reg);
        found = epoll_watch_find(ep, fd, target_file);
        if (found) epoll_watch_unlink(ep, found);
        destroy_unlock(reg);
        if (!found) return -LINUX_ENOENT;
        free(found);
        epoll_local_queue_empty(ep);
        kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_HUP);
        return 0;
    }
    if (op == GUEST_EVENT_ADD && found) return -LINUX_EEXIST;
    if (op == GUEST_EVENT_MOD && !found) return -LINUX_ENOENT;
    if (op == GUEST_EVENT_MOD && found->exclusive) return -LINUX_EINVAL;

    // Nested epoll requires the shared interest table's graph.
    if (target_res.ops == &epoll_ops) return -LINUX_EINVAL;

    EpollWatch *w;
    if (op == GUEST_EVENT_ADD) {
        w = calloc(1, sizeof(*w));
        if (!w) return -LINUX_ENOMEM;
        size_t need_cap = 0;
        if (!ep->file_buckets) need_cap = EPOLL_BUCKETS_INIT;
        else if (ep->watch_count + 1 > (ep->file_bucket_mask + 1) * 2) need_cap = (ep->file_bucket_mask + 1) * 2;
        EpollWatch **new_buckets = need_cap ? calloc(need_cap, sizeof(*new_buckets)) : NULL;
        if (!ep->file_buckets && !new_buckets) {
            free(w);
            return -LINUX_ENOMEM;
        }
        if (!ep->watch_count) {
            KernelEvent *shared = ep->shared;
            assert(shared); // every epoll has its description (epoll_new's callers)
            Instance *instance = shared->instance;
            int error = kernel_object_local_only(instance->objects, shared->id, instance->processes->self, 1);
            if (error) {
                free(new_buckets);
                free(w);
                return error;
            }
        }
        w->file = target_file;
        w->fd = fd;
        w->exclusive = exclusive;
        w->event = event;
        w->armed = 1;
        w->initial_edge = 1;
        w->last_delivered_mask = 0;
        w->nested = (KernelEpollObservation){0};
        snapshot_edge_gens(target_file, &w->seen_gen_rd, &w->seen_gen_wr);
        EpollWatch **old_buckets = NULL;
        destroy_lock(reg);
        if (new_buckets) {
            old_buckets = ep->file_buckets;
            epoll_buckets_rehash(ep, new_buckets, need_cap);
        }
        epoll_watch_insert(ep, w);
        destroy_unlock(reg);
        free(old_buckets);
    } else {
        w = found;
        w->event = event;
        w->armed = 1;
        w->initial_edge = 1;
        w->last_delivered_mask = 0;
        w->nested = (KernelEpollObservation){0};
        snapshot_edge_gens(target_file, &w->seen_gen_rd, &w->seen_gen_wr);
    }
    kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_IN);
    return 0;
}

static int epoll_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    (void)in;
    if (!restore->epolls) return -LINUX_ENOTSUP;
    Instance *instance = restore->process->instance;
    KernelEvent *shared = event_new(instance, KERNEL_EVENT_EPOLL, KOPEN_RDWR);
    if (!shared) return -LINUX_ENOMEM;
    KernelEpoll *ep = epoll_new(restore->epolls, shared);
    if (!ep) {
        if (shared) event_close(shared);
        return -LINUX_ENOMEM;
    }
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
        int64_t error = kernel_epoll_ctl(restore->epolls, restore->epolls->files, epfd, GUEST_EVENT_ADD, fd, event);
        if (error) return (int)error;
        KernelEpoll *ep = guest_fd_get(restore->epolls->files, epfd)->metadata;
        KernelObjectId target;
        int host;
        if (watch_target(guest_fd_get(restore->epolls->files, fd), 0, &target, &host) > 0) {
            event_lock(ep->shared);
            uint32_t link = shared_watch_find(ep->shared, target, fd);
            if (link) ep->shared->instance->events->watches[link - 1].armed = (uint8_t)armed;
            event_unlock(ep->shared);
        } else {
            for (EpollWatch *w = ep->watches; w; w = w->next)
                if (w->fd == fd) w->armed = armed;
        }
    }
    return in->error;
}

const KernelSnapshotFileKind kernel_epoll_snapshot_kind = {KERNEL_SNAPSHOT_FILE_EPOLL, 0, epoll_restore, epoll_link};

static uint32_t poll_resource_now(KernelEpollRegistry *reg, GuestFdResource res, uint32_t req_mask) {
    if (res.kind == GUEST_FILE_KERNEL)
        return res.ops && res.ops->poll_mask ? res.ops->poll_mask(res.metadata) : GUEST_EVENT_DEFAULT_POLL;
    uintptr_t sock = 0;
    if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(res, &sock)) {
        if (reg->host_poll.poll_socket_now) return reg->host_poll.poll_socket_now(res, req_mask);
        return 0;
    }
    uint32_t out = 0;
    if (reg->host_poll.poll_other && reg->host_poll.poll_other(res, req_mask, &out))
        return out;
    return GUEST_EVENT_DEFAULT_POLL;
}

static KernelHostPollSample *sample_watches(KernelEpollRegistry *reg, const KernelEpoll *ep,
                                           KernelHostPollSample *local, size_t capacity) {
    if (!reg->host_poll.poll_batch || ep->watch_count < 2) return NULL;
    KernelHostPollSample *samples = ep->watch_count <= capacity ? local : calloc(ep->watch_count, sizeof(*samples));
    if (!samples) return NULL;
    size_t count = 0;
    for (EpollWatch *w = ep->watches; w; w = w->next) {
        if (!w->armed) continue;
        samples[count++] = (KernelHostPollSample){
            .resource = *guest_file_resource(w->file), .events = w->event.flags, .ready = UINT32_MAX,
        };
    }
    reg->host_poll.poll_batch(samples, count);
    return samples;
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
    if (mask & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))  ev |= POLLRDNORM;
    if (mask & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM)) ev |= POLLWRNORM;
    return ev;
}
#endif

// What epoll_wait and poll wait on: a queue each, with the open file that keeps it (the park's
// record, core/event/park.h, which a wait that parks fills in place).
typedef KernelParkWait SubscribedWaiter;

static void release_file(void *file) { guest_file_release(file); }

static void subscribe(SubscribedWaiter *sub, KernelWaiterQueue *queue, GuestFileDescription *ref,
                      KernelThreadBlocker *blocker) {
    *sub = (SubscribedWaiter){.waiter = {.blocker = blocker}, .queue = queue, .kept = ref,
                              .release = ref ? release_file : NULL};
    if (queue) kernel_wq_add(queue, &sub->waiter);
}

static void unsubscribe_all(SubscribedWaiter *subs, size_t count) { kernel_park_drop(subs, count); }

// Holds the open file description for a wait on its host resource and adds that to `natives`, when
// the host can sleep on it (KernelHostPollOps.wait_native). A socket waits for what its host
// handle needs (guest_socket_wait_events).
static void hold_native(KernelEpollRegistry *reg, GuestFileDescription *file, GuestFdResource res, uint32_t events,
                        SubscribedWaiter *subs, size_t *nsubs, KernelHostWait *natives, size_t *nnatives,
                        int *recheck) {
    if (guest_socket_resource(res)) events = guest_socket_wait_events(res, events, recheck);
    if (!file || !reg->host_poll.wait_native || res.kind == GUEST_FILE_KERNEL) return;
    uintptr_t sock = 0;
    if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(res, &sock)) return;
    // Resolve the transport while the caller still owns the file. A guest
    // socket's resource.handle is not its native fd. In particular a local
    // stream has no native handle and must wait on its instance queue.
    if (guest_socket_resource(res)) res.handle = guest_socket_handle(res);
    subscribe(&subs[(*nsubs)++], NULL, guest_file_retain(file), NULL);
    natives[(*nnatives)++] = (KernelHostWait){.resource = res, .file = file,
                                            .events = events, .ready = UINT32_MAX};
}


#ifndef _WIN32
// The references epoll_wait or poll holds (its descriptions in `subs`, and the epoll's own),
// listed in its registry (KernelEpollRegistry.sleeping) while its thread works without the
// process's locks: a host fork in that time copies them into the child, where the thread that
// would give them back does not run (kernel_epoll_forked). The list changes under the process's
// locks, which the fork holds, and under the registry's spin lock (link_sleep_holds).
typedef struct SleepHolds {
    struct SleepHolds *next;
    SubscribedWaiter *subs;
    size_t count;
    GuestFileDescription *ep;
} SleepHolds;

void kernel_epoll_before_fork(KernelEpollRegistry *reg) {
    if (reg) destroy_lock(reg);
}

void kernel_epoll_after_fork_parent(KernelEpollRegistry *reg) {
    if (reg) destroy_unlock(reg);
}

void kernel_epoll_forked(KernelEpollRegistry *reg) {
    if (!reg) return;
    __atomic_store_n(&reg->destroying, 0, __ATOMIC_RELAXED);
    for (KernelEpoll *ep = reg->epolls; ep; ep = ep->next) kernel_wq_forked(&ep->ctrl_wq);
    for (SleepHolds *holds = reg->sleeping; holds; holds = holds->next) {
        for (size_t i = 0; i < holds->count; ++i)
            if (holds->subs[i].kept) holds->subs[i].release(holds->subs[i].kept);
        if (holds->ep) guest_file_release(holds->ep);
    }
    reg->sleeping = NULL;
}

// The list is the host process's, and the guest processes it holds have locks of their own: it
// changes under the registry's spin lock too.
static void link_sleep_holds(KernelEpollRegistry *reg, SleepHolds *holds) {
    destroy_lock(reg);
    holds->next = reg->sleeping;
    reg->sleeping = holds;
    destroy_unlock(reg);
}

static void unlink_sleep_holds(KernelEpollRegistry *reg, SleepHolds *holds) {
    destroy_lock(reg);
    SleepHolds **link = &reg->sleeping;
    while (*link && *link != holds) link = &(*link)->next;
    if (*link) *link = holds->next;
    destroy_unlock(reg);
}

// The sleep of epoll_wait and poll, with the process locks dropped: on `blocker` until
// `deadline_ns`, and on the host resources in `natives` through KernelHostPollOps.wait_native.
// Without it, `has_native` (host resources are watched) caps the sleep at 5 ms. `subs` and `ep`
// are the references the sleep holds (SleepHolds).
static void sleep_on(KernelEpollRegistry *reg, KernelThreadBlocker *blocker, KernelHostWait *natives,
                     size_t nnatives, int has_native, int64_t deadline_ns, SubscribedWaiter *subs, size_t nsubs,
                     GuestFileDescription *ep) {
    SleepHolds holds = {NULL, subs, nsubs, ep};
    link_sleep_holds(reg, &holds);
    if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
    if (!nnatives && has_native) {
        int64_t cap = kernel_clock_monotonic_ns() + 5000000LL;
        if (deadline_ns < 0 || cap < deadline_ns) deadline_ns = cap;
    }
    if (reg->host_poll.wait_native) reg->host_poll.wait_native(natives, nnatives, blocker, deadline_ns);
    else kernel_blocker_wait_interruptible(blocker, deadline_ns);
    if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
    unlink_sleep_holds(reg, &holds);
}
#endif

// Host readiness sampling owns its source list and shared event table locks, as when the
// instance's wake service calls it. An epoll wait pins its description across the sample.
// Poll has no pinned description here and looks up its descriptors after reacquiring the locks.
static void refresh_host_ready(KernelEpollRegistry *reg, KernelHostReadyLocal *local, GuestFileDescription *ep,
                               const KernelHostReadySet *targets) {
    if (!reg->hooks.unlock_before_sleep || !reg->hooks.lock_after_sleep) {
        kernel_host_ready_sample_selected(local, targets);
        return;
    }
#ifndef _WIN32
    SleepHolds holds = {.ep = ep};
    link_sleep_holds(reg, &holds);
#else
    (void)ep;
#endif
    reg->hooks.unlock_before_sleep(reg->hooks.ctx);
    kernel_host_ready_sample_selected(local, targets);
    reg->hooks.lock_after_sleep(reg->hooks.ctx);
#ifndef _WIN32
    unlink_sleep_holds(reg, &holds);
#endif
}

static void refresh_epoll_host_ready(KernelEpollRegistry *reg, KernelEvent *ep, GuestFileDescription *ref) {
    KernelHostReadyLocal *local = ep->instance->host_ready;
    if (!local) return;

    KernelSharedEvents *events = ep->instance->events;
    KernelHostReadySet targets = {0};
    int has_host = 0, nested = 0;
    event_lock(ep);
    for (uint32_t link = ep->record->watch_head; link; link = events->watches[link - 1].next) {
        const KernelSharedEpollWatch *watch = &events->watches[link - 1];
        if (!watch->armed) continue;
        if (watch->target_kind == KERNEL_EPOLL_HOST) {
            kernel_host_ready_set_add(&targets, watch->target);
            has_host = 1;
        } else if (watch->target_kind == KERNEL_EPOLL_EVENT && (watch->event.flags & GUEST_EVENT_IN) &&
                   watch->target_slot && watch->target_slot <= KERNEL_EVENTS &&
                   events->records[watch->target_slot - 1u].kind == KERNEL_EVENT_EPOLL) {
            nested = 1;
            break;
        }
    }
    event_unlock(ep);
    // Nested epolls can observe host readiness through their children. The relay also
    // samples every registered source, including watches added while this wait samples.
    if (nested || has_host) refresh_host_ready(reg, local, ref, nested ? NULL : &targets);
}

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
    return (events & (GUEST_EVENT_DEFAULT_POLL | GUEST_EVENT_RDHUP)) ? events : 0;
}

typedef struct {
    Instance *instance;
    int64_t *deadline;
    uint32_t state_limit;
    uint8_t *nested_state;
    uint8_t inline_state[65];
} SharedEpollScan;

static void shared_epoll_scan_init(SharedEpollScan *scan, Instance *instance, int64_t *deadline, uint32_t used) {
    scan->instance = instance;
    scan->deadline = deadline;
    scan->state_limit = used;
    scan->nested_state = NULL;
}

static uint8_t *shared_epoll_scan_nested_state(SharedEpollScan *scan) {
    if (scan->nested_state) return scan->nested_state;
    if (scan->state_limit < sizeof(scan->inline_state)) {
        memset(scan->inline_state, 0, scan->state_limit + 1u);
        scan->nested_state = scan->inline_state;
    } else {
        scan->nested_state = calloc(scan->state_limit + 1u, sizeof(*scan->nested_state));
    }
    return scan->nested_state;
}

static void shared_epoll_scan_destroy(SharedEpollScan *scan) {
    if (scan->nested_state && scan->nested_state != scan->inline_state) free(scan->nested_state);
}

enum { EPOLL_SCAN_VISITED = 1, EPOLL_SCAN_READY = 2, EPOLL_SCAN_OBSERVED = 4 };

static int shared_epoll_readable(SharedEpollScan *scan, uint32_t slot, KernelObjectId id, int observe);

static uint32_t readiness_edges(KernelEpollObservation *previous, uint32_t ready, uint64_t in, uint64_t out,
                                int remember) {
    uint32_t edge = ready & ~previous->ready;
    if (in != previous->in) edge |= ready & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM);
    if (out != previous->out) edge |= ready & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM);
    if (remember) *previous = (KernelEpollObservation){.in = in, .out = out, .ready = ready};
    return edge;
}

// Enclosing epolls sample readiness and its changes without consuming the child's interests.
static int shared_watch_ready(SharedEpollScan *scan, KernelSharedEpollWatch *watch, int consume, uint32_t *mask,
                              int *changed) {
    Instance *instance = scan->instance;
    KernelSharedEvents *events = instance->events;
    uint32_t ready = 0, generation_in = 0, generation_out = 0;
    int live = watch->target_kind == KERNEL_EPOLL_UNIX ?
               kernel_unix_poll_state(instance->unix_sockets, watch->target.index, &ready,
                                      &generation_in, &generation_out) :
               kernel_object_live(instance->objects, watch->target);
    *mask = 0;
    if (!live || !watch->armed) return live;
    KernelEventRecord *target = (watch->target_kind == KERNEL_EPOLL_EVENT && watch->target_slot &&
                                 watch->target_slot <= KERNEL_EVENTS)
                                    ? &events->records[watch->target_slot - 1u]
                                    : NULL;
    int edge_triggered = (watch->event.flags & GUEST_EVENT_EDGE) != 0;
    if (watch->target_kind == KERNEL_EPOLL_UNIX) {
        ready = guest_poll_with_normal(ready);
    } else if (watch->target_kind == KERNEL_EPOLL_HOST) {
        const KernelHostReady *host = &events->host_ready[watch->target.index];
        if (host->generation == watch->target.generation) {
            ready = host->mask | host->synthetic;
            generation_in = host->read_generation;
            generation_out = host->write_generation;
        }
    } else if (watch->target_kind == KERNEL_EPOLL_FIFO) {
        ready = kernel_shared_fifo_ready(instance, watch->target, &generation_in, &generation_out);
    } else if (target && target->kind == KERNEL_EVENT_COUNTER) {
        ready = guest_event_counter_ready(target->counter);
    } else if (target && target->kind == KERNEL_EVENT_TIMER &&
               (target->timer.cancelled || target->timer.pending_expirations)) {
        ready = GUEST_EVENT_IN;
    } else if (target && target->kind == KERNEL_EVENT_TIMER && target->timer.armed) {
        int64_t expiry = target->timer.expiry_ns;
        if (timer_now_ns(target->timer.deadline_clockid) >= expiry) ready = GUEST_EVENT_IN;
        else if (watch->event.flags & GUEST_EVENT_IN) {
            int64_t mono = timer_wait_deadline_ns(target->timer.deadline_clockid, expiry);
            if (*scan->deadline < 0 || mono < *scan->deadline) *scan->deadline = mono;
        }
    } else if (target && target->kind == KERNEL_EVENT_EPOLL &&
               (watch->event.flags & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) {
        if (shared_epoll_readable(scan, watch->target_slot, watch->target, edge_triggered || changed != NULL))
            ready = GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
        generation_in = target->epoll_read_generation;
    }
    if (target && target->kind != KERNEL_EVENT_EPOLL && (edge_triggered || changed)) {
        generation_in = atomic_load(&target->wake.in);
        generation_out = atomic_load(&target->wake.out);
    }
    ready &= watch->event.flags | GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    if (watch->selective) {
        if (!watch->exclusive_queued) ready = 0;
        if (consume && (watch->event.flags & GUEST_EVENT_EDGE)) watch->exclusive_queued = 0;
    } else if (edge_triggered) {
        uint32_t edge = readiness_edges(&watch->delivered, ready, generation_in, generation_out, consume || !ready);
        if (!watch->initial_edge) ready = edge;
    }
    if (changed && readiness_edges(&watch->nested, ready, generation_in, generation_out, 1)) *changed = 1;
    *mask = ready;
    return 1;
}

// Inspect a process-local interest list without consuming its ready events.
static int local_epoll_readable(KernelEpoll *ep, int64_t *deadline, int *changed) {
    int ready = 0;
    for (EpollWatch *watch = ep->watches; watch; watch = watch->next) {
        if (!watch->armed) continue;
        GuestFdResource resource = *guest_file_resource(watch->file);
        uint32_t mask = poll_resource_now(ep->reg, resource, watch->event.flags);
        mask &= watch->event.flags | GUEST_EVENT_ERR | GUEST_EVENT_HUP;
        uint64_t rd = 0, wr = 0;
        int edge = (watch->event.flags & GUEST_EVENT_EDGE) && !watch->initial_edge;
        if (mask && (changed || edge)) snapshot_edge_gens(watch->file, &rd, &wr);
        if (edge && rd == watch->seen_gen_rd && wr == watch->seen_gen_wr) mask &= ~watch->last_delivered_mask;
        if (changed && readiness_edges(&watch->nested, mask, rd, wr, 1)) *changed = 1;
        if (mask) {
            if (!changed) return 1;
            ready = 1;
            continue;
        }
        // This epoll's wait queue does not receive all of its local sources' transitions.
        int64_t check = kernel_clock_monotonic_ns() + EDGE_RECHECK_NS;
        if (*deadline < 0 || check < *deadline) *deadline = check;
    }
    return ready;
}

static int shared_epoll_readable(SharedEpollScan *scan, uint32_t slot, KernelObjectId id, int observe) {
    if (!slot || slot > scan->state_limit) return 0;
    uint8_t *states = shared_epoll_scan_nested_state(scan);
    if (!states) return 0;
    uint8_t *state = &states[slot];
    if (*state && (!observe || (*state & EPOLL_SCAN_OBSERVED))) return (*state & EPOLL_SCAN_READY) != 0;
    *state = EPOLL_SCAN_VISITED | (observe ? EPOLL_SCAN_OBSERVED : 0);
    KernelSharedEvents *events = scan->instance->events;
    KernelEventRecord *epoll = &events->records[slot - 1u];
    int changed = 0;
    // A second source may supply an edge while the first one remains readable.
    for (uint32_t link = epoll->watch_head; link; link = events->watches[link - 1].next) {
        uint32_t mask;
        if (shared_watch_ready(scan, &events->watches[link - 1], 0, &mask, observe ? &changed : NULL) && mask) {
            *state |= EPOLL_SCAN_READY;
            if (!observe) return 1;
        }
    }
    // A locally watched resource (for example, an unshared Darwin socket) can
    // also make this epoll readable for waiters in the same process.
    GuestFileDescription *file =
        scan->instance->description_files ? guest_description_peek(scan->instance->description_files, id.index) : NULL;
    if (file && local_epoll_readable(guest_file_resource(file)->metadata, scan->deadline, observe ? &changed : NULL))
        *state |= EPOLL_SCAN_READY;
    if (changed) ++epoll->epoll_read_generation;
    return (*state & EPOLL_SCAN_READY) != 0;
}

static int epoll_poll_ready(KernelEpoll *ep, int64_t *deadline, KernelHostReadyLocal *sampled) {
    Instance *instance = ep->shared->instance;
    if (instance->host_ready && instance->host_ready != sampled)
        kernel_host_ready_sample(instance->host_ready);
    SharedEpollScan scan;
    event_lock(ep->shared);
    shared_epoll_scan_init(&scan, instance, deadline, instance->events->record_pool.used);
    int ready = shared_epoll_readable(&scan, ep->shared->event_slot, ep->shared->id, 0);
    event_unlock(ep->shared);
    shared_epoll_scan_destroy(&scan);
    return ready;
}

static uint32_t epoll_poll_mask(void *obj) {
    int64_t deadline = -1;
    return epoll_poll_ready(obj, &deadline, NULL) ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0;
}

static int64_t epoll_poll_deadline(void *obj, uint32_t interest) {
    if (!(interest & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) return -1;
    int64_t deadline = -1;
    return epoll_poll_ready(obj, &deadline, NULL) ? kernel_clock_monotonic_ns() : deadline;
}

// What a wait's shared watches need to wake it: their sources' lists, which wake the epoll itself
// (PRECISE); any change in the instance (BROADCAST: a watch on no list); and, for EPOLLEXCLUSIVE
// watches on a FIFO or an eventfd, the waiter registered so that one wake is delivered once.
enum { EPOLL_WAIT_PRECISE = 1, EPOLL_WAIT_BROADCAST = 2, EPOLL_WAIT_SELECTIVE = 4 };

static size_t shared_epoll_collect(KernelEpoll *epoll, GuestFdEvent *out, size_t capacity, int64_t *deadline,
                                   unsigned *wait_sources) {
    KernelEvent *ep = epoll->shared;
    KernelSharedEvents *events = ep->instance->events;
    SharedEpollScan scan;
    size_t count = 0;
    event_lock(ep);
    shared_epoll_scan_init(&scan, ep->instance, deadline, events->record_pool.used);
    uint32_t cur = ep->record->watch_head;
    while (cur && count < capacity) {
        KernelSharedEpollWatch *watch = &events->watches[cur - 1];
        uint32_t next = watch->next;
        uint32_t ready;
        if (!shared_watch_ready(&scan, watch, 1, &ready, NULL)) {
            free_shared_watch_index(events, cur);
            cur = next;
            continue;
        }
        *wait_sources |= (watch->linked ? EPOLL_WAIT_PRECISE : EPOLL_WAIT_BROADCAST) |
                         (watch->selective ? EPOLL_WAIT_SELECTIVE : 0);
        if (ready) {
            out[count++] = (GuestFdEvent){.flags = ready, .data = watch->event.data};
            watch->initial_edge = 0;
            if (watch->event.flags & GUEST_EVENT_ONESHOT) watch->armed = 0;
        }
        cur = next;
    }
    if (count == capacity && cur && cur != ep->record->watch_head) {
        uint32_t first = ep->record->watch_head;
        uint32_t last = ep->record->watch_tail;
        uint32_t new_tail = events->watches[cur - 1].prev;
        events->watches[new_tail - 1].next = 0;
        events->watches[cur - 1].prev = 0;
        events->watches[last - 1].next = first;
        events->watches[first - 1].prev = last;
        ep->record->watch_head = cur;
        ep->record->watch_tail = new_tail;
    }
    event_unlock(ep);
    shared_epoll_scan_destroy(&scan);
    return count;
}

static uint32_t shared_epoll_begin_wait(KernelEvent *epoll, uint32_t generation) {
    KernelSharedEvents *events = epoll->instance->events;
    event_lock(epoll);
    uint32_t index = events->waits_free;
    if (index) events->waits_free = events->waits[index - 1].next;
    else if (events->waits_used < KERNEL_INSTANCE_EPOLL_WAITERS) index = ++events->waits_used;
    if (index) {
        events->waits[index - 1] = (KernelSharedEpollWait){
            .next = epoll->record->wait_head,
            .pid = epoll->instance->processes->self,
            .wake_generation = generation,
        };
        epoll->record->wait_head = index;
    }
    event_unlock(epoll);
    return index;
}

// The wait's record goes, in the process that made it: the child of a fork lets go of the other
// threads' parked waits (core/event/park.h), and one of them is still the parent's.
static void shared_epoll_end_wait(KernelEvent *epoll, uint32_t index) {
    if (!index) return;
    KernelSharedEvents *events = epoll->instance->events;
    event_lock(epoll);
    uint32_t *link = &epoll->record->wait_head;
    while (*link && *link != index) link = &events->waits[*link - 1].next;
    if (*link && events->waits[index - 1].pid == epoll->instance->processes->self) free_shared_wait(events, link);
    event_unlock(epoll);
}

// Whether a wait of epoll_wait or poll parks (core/event/park.h): where the call may, but not on
// Windows, whose host sleeps in WSAPoll with a wake socket of its own (not yet a wait_native).
static int may_park(const KernelTask *task) {
#ifdef _WIN32
    (void)task;
    return 0;
#else
    return kernel_park_may(task);
#endif
}

static void end_shared_wait(void *epoll, uint64_t index) { shared_epoll_end_wait(epoll, (uint32_t)index); }

void kernel_epoll_wake(KernelEpollRegistry *reg, GuestFdTable *files, int epfd) {
    if (!reg) return;
    if (epfd >= 0 && files) {
        GuestFileDescription *ep_ref = guest_fd_acquire(files, epfd);
        if (ep_ref) {
            const GuestFdResource *ep_res = guest_file_resource(ep_ref);
            if (ep_res && ep_res->kind == GUEST_FILE_KERNEL && ep_res->ops == &epoll_ops) {
                KernelEpoll *ep = ep_res->metadata;
                kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_IN);
            }
            guest_file_release(ep_ref);
            return;
        }
    }
    destroy_lock(reg);
    for (KernelEpoll *ep = reg->epolls; ep; ep = ep->next)
        kernel_wq_notify(&ep->ctrl_wq, GUEST_EVENT_IN);
    destroy_unlock(reg);
}

int64_t kernel_epoll_wait_gen(KernelEpollRegistry *reg, GuestFdTable *files, int epfd, GuestFdEvent *events,
                              size_t capacity, int64_t user_deadline_ns,
                              const uint32_t *wake_gen, uint32_t seen_gen) {
    const GuestFdResource *ep_res = guest_fd_get(files, epfd);
    if (!ep_res) return -LINUX_EBADF;
    if (ep_res->kind != GUEST_FILE_KERNEL || ep_res->ops != &epoll_ops) return -LINUX_EINVAL;
    KernelEpoll *ep = ep_res->metadata;
    GuestFileDescription *ep_ref = guest_fd_acquire(files, epfd);

    // Where the call may, the wait parks (core/event/park.h), as poll's (kernel_poll_fds).
    KernelTask *task = kernel_current;
    int parking = may_park(task);
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelThreadBlocker *waiting = parking ? kernel_park_blocker(task) : &blocker;
    int64_t result = 0;

    for (;;) {
        size_t count = 0;
        int64_t effective_deadline_ns = user_deadline_ns;
        KernelWakePoint *changed = &ep->shared->instance->events->changed;
        KernelWakePoint *epoll_wake = &ep->shared->record->wake;
        uint32_t seen_in = atomic_load(&changed->in);
        uint32_t seen_out = atomic_load(&changed->out);
        uint32_t epoll_seen = atomic_load(&epoll_wake->in);
        unsigned wait_sources = 0;
        refresh_epoll_host_ready(reg, ep->shared, ep_ref);
        count = shared_epoll_collect(ep, events, capacity, &effective_deadline_ns, &wait_sources);
        // Any change in the instance wakes the wait only where a watch is on no source's list.
        if (!(wait_sources & EPOLL_WAIT_BROADCAST)) changed = NULL;
        size_t host_sock_count = 0;
        int has_other_native = 0;

        KernelHostPollSample local_samples[64];
        KernelHostPollSample *samples = sample_watches(reg, ep, local_samples,
                                                       sizeof(local_samples) / sizeof(*local_samples));
        size_t sample_index = 0;
        for (EpollWatch *w = ep->watches; w; w = w->next) {
            if (!w->armed) continue;
            GuestFdResource res = *guest_file_resource(w->file);
            uint32_t raw_mask = samples ? samples[sample_index++].ready : UINT32_MAX;
            if (raw_mask == UINT32_MAX) raw_mask = poll_resource_now(reg, res, w->event.flags);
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
                    int want_rd = (matched & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP |
                                              GUEST_EVENT_ERR)) != 0;
                    int want_wr = (matched & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR)) != 0;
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
                int64_t tdl = res.ops->next_deadline_ns(res.metadata, w->event.flags);
                if (tdl >= 0 && (effective_deadline_ns < 0 || tdl < effective_deadline_ns))
                    effective_deadline_ns = tdl;
            }
            uintptr_t sock = 0;
            if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(res, &sock))
                ++host_sock_count;
            else if (res.kind != GUEST_FILE_KERNEL)
                has_other_native = 1;
        }
        if (samples && samples != local_samples) free(samples);

        if (count > 0 || user_deadline_ns == 0) {
            result = (int64_t)count;
            break;
        }
        if (wake_gen && __atomic_load_n(wake_gen, __ATOMIC_ACQUIRE) != seen_gen) {
            result = 0;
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
        size_t max_subs = 1 + (changed != NULL) + (epoll_wake != NULL) + ep->watch_count * 2;
        SubscribedWaiter stack_subs[64];
        KernelHostWait stack_natives[32];
        SubscribedWaiter *subs = parking ? kernel_park_reserve(task, max_subs)
                               : max_subs <= 64 ? stack_subs : kernel_call_calloc(max_subs, sizeof(*subs));
        KernelHostWait *natives = parking ? kernel_park_reserve_native(task, ep->watch_count)
                                : ep->watch_count <= 32 ? stack_natives
                                                        : kernel_call_calloc(ep->watch_count, sizeof(*natives));
        if (!subs || !natives) {
            if (subs != stack_subs && !parking) kernel_call_free(subs);
            if (natives != stack_natives && !parking) kernel_call_free(natives);
            result = -LINUX_ENOMEM;
            break;
        }
        size_t nsubs = 0, nnatives = 0;

        if (!parking) kernel_blocker_reset(&blocker);
#ifdef _WIN32
        int use_wsapoll = (host_sock_count > 0 && ensure_self_wake_socket(reg) == 0);
        blocker.wake_cb = use_wsapoll ? win_self_wake_cb : NULL;
        blocker.wake_ctx = use_wsapoll ? reg : NULL;
#endif
        // A parked wait keeps the epoll, whose queue this is, itself; a sleeping one holds ep_ref.
        subscribe(&subs[nsubs++], &ep->ctrl_wq, parking ? guest_file_retain(ep_ref) : NULL, waiting);

        int any_ready_after_sub = 0;
        {
            KernelWaiterQueue *queue = &ep->shared->epoll_wake.queue;
            subscribe(&subs[nsubs++], queue, NULL, waiting);
            kernel_wake_arm(ep->shared->instance->wake, epoll_wake);
        }
        if (changed) {
            KernelWaiterQueue *queue = &ep->shared->watch.queue;
            subscribe(&subs[nsubs++], queue, NULL, waiting);
            kernel_wake_arm(ep->shared->instance->wake, changed);
            any_ready_after_sub = seen_in != atomic_load(&changed->in) || seen_out != atomic_load(&changed->out);
        }
        int suppressed_host = 0;
        for (EpollWatch *w = ep->watches; w; w = w->next) {
            if (!w->armed) continue;
            GuestFdResource res = *guest_file_resource(w->file);
            uint32_t wait_events = edge_wait_events(w, res, &suppressed_host);
            if (wait_events)
                hold_native(reg, w->file, res, wait_events, subs, &nsubs, natives, &nnatives, &suppressed_host);
            if ((res.kind == GUEST_FILE_KERNEL || guest_socket_resource(res)) && res.ops && res.ops->wait_queue) {
                KernelWaiterQueue *q_rd = res.ops->wait_queue(res.metadata, 0);
                KernelWaiterQueue *q_wr = res.ops->wait_queue(res.metadata, 1);
                if (q_rd && nsubs < max_subs) {
                    subscribe(&subs[nsubs++], q_rd, guest_file_retain(w->file), waiting);
                }
                if (q_wr && q_wr != q_rd && nsubs < max_subs) {
                    subscribe(&subs[nsubs++], q_wr, guest_file_retain(w->file), waiting);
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
                        int want_rd = (m & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP |
                                            GUEST_EVENT_ERR)) != 0;
                        int want_wr = (m & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR)) != 0;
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

        uint32_t shared_wait = 0;
        if (!any_ready_after_sub && (wait_sources & EPOLL_WAIT_SELECTIVE))
            shared_wait = shared_epoll_begin_wait(ep->shared, epoll_seen);
        if (epoll_seen != atomic_load(&epoll_wake->in)) any_ready_after_sub = 1;
        if (wake_gen && __atomic_load_n(wake_gen, __ATOMIC_ACQUIRE) != seen_gen) any_ready_after_sub = 1;
        if (any_ready_after_sub) {
            shared_epoll_end_wait(ep->shared, shared_wait);
            unsubscribe_all(subs, nsubs);
            if (subs != stack_subs && !parking) kernel_call_free(subs);
            if (natives != stack_natives && !parking) kernel_call_free(natives);
            continue;
        }
        // The call parks on what it subscribed to, and the shared instance's record of the wait
        // goes when the wait ends (kernel_park_finally).
        if (parking) {
            int64_t deadline = effective_deadline_ns;
            if (!nnatives && (has_other_native || host_sock_count > 0)) {
                int64_t cap = kernel_clock_monotonic_ns() + 5000000LL;
                if (deadline < 0 || cap < deadline) deadline = cap;
            }
            result = kernel_park_hold(task, nsubs, nnatives, reg->host_poll.wait_native, deadline);
            if (result == KERNEL_PARK) kernel_park_finally(task, end_shared_wait, ep->shared, shared_wait);
            else shared_epoll_end_wait(ep->shared, shared_wait);
            break;
        }

#ifdef _WIN32
        if (use_wsapoll) {
            WSAPOLLFD stack_pfds[65];
            size_t total_pfds = 1 + host_sock_count;
            WSAPOLLFD *pfds = total_pfds <= 65 ? stack_pfds : kernel_call_calloc(total_pfds, sizeof(*pfds));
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
                            .events = linux_to_wsapoll_events(guest_socket_wait_events(res, wait_events, &suppressed_host)),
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
                if ((has_other_native || suppressed_host) && (wait_ms < 0 || wait_ms > 5)) wait_ms = 5;

                if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
                kernel_blocker_enter_interruptible(&blocker);
                if (!signal_pending()) WSAPoll(pfds, (ULONG)k, wait_ms);
                kernel_blocker_leave_interruptible();
                if (pfds[0].revents & (POLLRDNORM | POLLIN)) win_drain_self_wake(reg);
                if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
                if (pfds != stack_pfds) kernel_call_free(pfds);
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

        shared_epoll_end_wait(ep->shared, shared_wait);
        unsubscribe_all(subs, nsubs);
        if (subs != stack_subs) kernel_call_free(subs);
        if (natives != stack_natives) kernel_call_free(natives);
        if (count) {
            result = (int64_t)count;
            break;
        }
    }

    kernel_blocker_destroy(&blocker);
    guest_file_release(ep_ref);
    return result;
}

int64_t kernel_epoll_wait(KernelEpollRegistry *reg, GuestFdTable *files, int epfd, GuestFdEvent *events,
                          size_t capacity, int64_t user_deadline_ns) {
    return kernel_epoll_wait_gen(reg, files, epfd, events, capacity, user_deadline_ns, NULL, 0);
}

// A poll of an epoll description also needs current host readiness. Sample once, then use the
// published readiness for both the readiness and deadline queries against the live FD table.
static KernelHostReadyLocal *refresh_poll_host_ready(KernelEpollRegistry *reg, GuestFdTable *files,
                                                    const GuestPollFd *fds, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const GuestFdResource *res = guest_fd_get(files, fds[i].fd);
        if (!res || res->ops != &epoll_ops) continue;
        const KernelEpoll *ep = res->metadata;
        KernelHostReadyLocal *local = ep->shared->instance->host_ready;
        if (!local) continue;
        refresh_host_ready(reg, local, NULL, NULL);
        return local;
    }
    return NULL;
}

int64_t kernel_poll_fds(KernelEpollRegistry *reg, GuestFdTable *files, GuestPollFd *fds, size_t count,
                        int64_t *remaining_ns) {
    return kernel_poll_fds_with(reg, files, fds, count, remaining_ns, NULL);
}

int64_t kernel_poll_fds_with(KernelEpollRegistry *reg, GuestFdTable *files, GuestPollFd *fds, size_t count,
                             int64_t *remaining_ns, const GuestPollSource *source) {
    // A supplemental subscription is scoped to this call, never to a parked task.
    KernelTask *task = kernel_current;
    int parking = !source && may_park(task);
    int64_t start_ns = kernel_clock_monotonic_ns();
    int64_t user_deadline_ns = -1;
    if (remaining_ns && *remaining_ns >= 0) {
        user_deadline_ns = parking ? kernel_park_timeout(task, *remaining_ns)
                         : start_ns > INT64_MAX - *remaining_ns ? INT64_MAX : start_ns + *remaining_ns;
    }

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelThreadBlocker *waiting = parking ? kernel_park_blocker(task) : &blocker;
    int64_t ready_count = 0;

    for (;;) {
        ready_count = 0;
        int64_t effective_deadline_ns = user_deadline_ns;
        size_t host_sock_count = 0;
        int has_other_native = 0;
        KernelHostReadyLocal *sampled = refresh_poll_host_ready(reg, files, fds, count);

        for (size_t i = 0; i < count; ++i) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            const GuestFdResource *res = guest_fd_get(files, fds[i].fd);
            if (!res) {
                fds[i].revents = LINUX_POLLNVAL;
                ++ready_count;
                continue;
            }
            uint32_t req = fds[i].events;
            int64_t next_deadline = -1;
            uint32_t raw;
            if (res->ops == &epoll_ops) {
                int readable = epoll_poll_ready(res->metadata, &next_deadline, sampled);
                raw = readable ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0;
                if (readable) next_deadline = kernel_clock_monotonic_ns();
            } else {
                raw = poll_resource_now(reg, *res, req);
                if (res->kind == GUEST_FILE_KERNEL && res->ops && res->ops->next_deadline_ns)
                    next_deadline = res->ops->next_deadline_ns(res->metadata, req);
            }
            if (next_deadline >= 0 && (effective_deadline_ns < 0 || next_deadline < effective_deadline_ns))
                effective_deadline_ns = next_deadline;
            uint16_t ev = (uint16_t)(raw & (req | GUEST_EVENT_ERR | GUEST_EVENT_HUP));
            fds[i].revents = ev;
            if (ev) ++ready_count;

            uintptr_t sock = 0;
            if (reg->host_poll.is_host_socket && reg->host_poll.is_host_socket(*res, &sock))
                ++host_sock_count;
            else if (res->kind != GUEST_FILE_KERNEL)
                has_other_native = 1;
        }

        if (source) ready_count += source->scan(source->context, fds, count, NULL);
        if (ready_count > 0 || (remaining_ns && *remaining_ns == 0)) break;
        if (user_deadline_ns >= 0 && kernel_clock_monotonic_ns() >= user_deadline_ns) break;
        if (signal_pending()) {
            ready_count = -LINUX_EINTR;
            break;
        }

        size_t max_subs = count * 2 + 1;
        SubscribedWaiter stack_subs[64];
        KernelHostWait stack_natives[32];
        SubscribedWaiter *subs = parking ? kernel_park_reserve(task, max_subs)
                               : max_subs <= 64 ? stack_subs : kernel_call_calloc(max_subs, sizeof(*subs));
        KernelHostWait *natives = parking ? kernel_park_reserve_native(task, count)
                                : count <= 32 ? stack_natives : kernel_call_calloc(count, sizeof(*natives));
        if (!subs || !natives) {
            if (subs != stack_subs && !parking) kernel_call_free(subs);
            if (natives != stack_natives && !parking) kernel_call_free(natives);
            ready_count = -LINUX_ENOMEM;
            break;
        }
        size_t nsubs = 0, nnatives = 0;

        if (!parking) kernel_blocker_reset(&blocker);
#ifdef _WIN32
        int use_wsapoll = (host_sock_count > 0 && ensure_self_wake_socket(reg) == 0);
        blocker.wake_cb = use_wsapoll ? win_self_wake_cb : NULL;
        blocker.wake_ctx = use_wsapoll ? reg : NULL;
#endif
        int any_ready_after_sub = 0, recheck_host = 0;
        for (size_t i = 0; i < count; ++i) {
            if (fds[i].fd < 0) continue;
            const GuestFdResource *res = guest_fd_get(files, fds[i].fd);
            uint32_t interest = fds[i].events;
            if (res) hold_native(reg, guest_fd_file(files, fds[i].fd), *res, interest,
                                 subs, &nsubs, natives, &nnatives, &recheck_host);
            if (!res || !res->ops || !res->ops->wait_queue) continue;
            KernelWaiterQueue *q_rd = res->ops->wait_queue(res->metadata, 0);
            KernelWaiterQueue *q_wr = res->ops->wait_queue(res->metadata, 1);
            if (q_rd && nsubs < max_subs) {
                subscribe(&subs[nsubs++], q_rd, guest_fd_acquire(files, fds[i].fd), waiting);
            }
            if (q_wr && q_wr != q_rd && nsubs < max_subs) {
                subscribe(&subs[nsubs++], q_wr, guest_fd_acquire(files, fds[i].fd), waiting);
            }
            uint32_t raw = 0;
            if (res->ops == &epoll_ops) {
                int64_t deadline = -1;
                if (epoll_poll_ready(res->metadata, &deadline, sampled)) raw = GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
            } else if (res->ops->poll_mask) {
                raw = res->ops->poll_mask(res->metadata);
            }
            if (raw & (fds[i].events | GUEST_EVENT_ERR | GUEST_EVENT_HUP))
                any_ready_after_sub = 1;
        }

        if (recheck_host) {
            int64_t cap = kernel_clock_monotonic_ns() + EDGE_RECHECK_NS;
            if (effective_deadline_ns < 0 || cap < effective_deadline_ns) effective_deadline_ns = cap;
        }
        // Register and recheck under the source lock so a notification
        // during descriptor setup cannot get lost before the wait.
        if (!any_ready_after_sub && source && source->scan(source->context, fds, count, &blocker)) {
            source->disarm(source->context);
            any_ready_after_sub = 1;
        }
        if (any_ready_after_sub) {
            unsubscribe_all(subs, nsubs);
            if (subs != stack_subs && !parking) kernel_call_free(subs);
            if (natives != stack_natives && !parking) kernel_call_free(natives);
            continue;
        }
        // The call parks on what it subscribed to: kernel_park_wait sleeps as sleep_on would.
        if (parking) {
            int64_t deadline = effective_deadline_ns;
            if (!nnatives && (has_other_native || host_sock_count > 0)) {
                int64_t cap = kernel_clock_monotonic_ns() + 5000000LL;
                if (deadline < 0 || cap < deadline) deadline = cap;
            }
            ready_count = kernel_park_hold(task, nsubs, nnatives, reg->host_poll.wait_native, deadline);
            break;
        }

#ifdef _WIN32
        if (use_wsapoll) {
            WSAPOLLFD stack_pfds[65];
            size_t total_pfds = 1 + host_sock_count;
            WSAPOLLFD *pfds = total_pfds <= 65 ? stack_pfds : kernel_call_calloc(total_pfds, sizeof(*pfds));
            if (pfds) {
                pfds[0] = (WSAPOLLFD){.fd = reg->self_wake_sock, .events = POLLRDNORM, .revents = 0};
                size_t k = 1;
                for (size_t i = 0; i < count && k < total_pfds; ++i) {
                    if (fds[i].fd < 0) continue;
                    const GuestFdResource *res = guest_fd_get(files, fds[i].fd);
                    uintptr_t sock = 0;
                    if (res && reg->host_poll.is_host_socket(*res, &sock)) {
                        uint32_t interest = fds[i].events;
                        pfds[k++] = (WSAPOLLFD){
                            .fd = (SOCKET)sock,
                            .events = linux_to_wsapoll_events(guest_socket_wait_events(*res, interest, &recheck_host)),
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
                if ((has_other_native || recheck_host) && (wait_ms < 0 || wait_ms > 5)) wait_ms = 5;
                if (reg->hooks.unlock_before_sleep) reg->hooks.unlock_before_sleep(reg->hooks.ctx);
                kernel_blocker_enter_interruptible(&blocker);
                if (!signal_pending()) WSAPoll(pfds, (ULONG)k, wait_ms);
                kernel_blocker_leave_interruptible();
                if (pfds[0].revents & (POLLRDNORM | POLLIN)) win_drain_self_wake(reg);
                if (reg->hooks.lock_after_sleep) reg->hooks.lock_after_sleep(reg->hooks.ctx);
                if (pfds != stack_pfds) kernel_call_free(pfds);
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
        if (source) source->disarm(source->context);
        unsubscribe_all(subs, nsubs);
        if (subs != stack_subs) kernel_call_free(subs);
        if (natives != stack_natives) kernel_call_free(natives);
    }

    if (remaining_ns && *remaining_ns > 0 && ready_count != KERNEL_PARK) {
        int64_t left = user_deadline_ns - kernel_clock_monotonic_ns();
        *remaining_ns = left <= 0 ? 0 : left;
    }
    kernel_blocker_destroy(&blocker);
    return ready_count;
}

int64_t kernel_guest_poll(const GuestMemory *memory, const GuestFdEventOps *events, GuestFdTable *files,
                          uint64_t fds_addr, uint32_t count, int64_t *remaining_ns,
                          const GuestPollSource *source) {
    if (!events || !events->poll) return -LINUX_ENOSYS;
    _Static_assert(sizeof(GuestPollFd) == 8, "Linux/Darwin pollfd layout");
    if (count > GUEST_FD_LIMIT) return -LINUX_EINVAL;
    GuestAddress address = {fds_addr};
    size_t bytes = (size_t)count * sizeof(GuestPollFd);
    GuestPollFd stack_fds[64];
    GuestPollFd *fds = count <= 64 ? stack_fds : kernel_call_alloc(bytes);
    if (!fds) return -LINUX_ENOMEM;
    if (bytes) {
        if (guest_memory_prefix(memory, address, bytes, GUEST_READ) != bytes) {
            if (fds != stack_fds) kernel_call_free(fds);
            return -LINUX_EFAULT;
        }
        guest_memory_read(memory, address.value, fds, bytes);
    }
    int64_t result = (source && count && events->poll_with)
                         ? events->poll_with(files, fds, count, remaining_ns, source)
                         : events->poll(files, fds, count, remaining_ns);
    if (result >= 0 && bytes) {
        // Only revents needs write access. Earlier entries stay written if a later store faults.
        size_t prefix = guest_memory_prefix(memory, address, bytes, GUEST_WRITE) / sizeof(GuestPollFd);
        if (prefix) {
            unsigned char *span = guest_memory_span(memory, address.value, prefix * sizeof(GuestPollFd));
            if (span) {
                for (size_t i = 0; i < prefix; ++i)
                    memcpy(span + i * sizeof(GuestPollFd) + offsetof(GuestPollFd, revents),
                           &fds[i].revents, sizeof(fds[i].revents));
            } else {
                for (size_t i = 0; i < prefix; ++i)
                    guest_memory_write(memory,
                                       address.value + i * sizeof(GuestPollFd) + offsetof(GuestPollFd, revents),
                                       &fds[i].revents, sizeof(fds[i].revents));
            }
        }
        for (size_t i = prefix; i < count; ++i) {
            uint64_t field = address.value + i * sizeof(GuestPollFd) + offsetof(GuestPollFd, revents);
            int error = guest_copy_out(memory, field, &fds[i].revents, sizeof(fds[i].revents));
            if (error) {
                result = error;
                break;
            }
        }
    }
    if (fds != stack_fds) kernel_call_free(fds);
    return result;
}

int64_t kernel_guest_select(const GuestMemory *memory, const GuestFdEventOps *events, GuestFdTable *files,
                            int32_t nfds, uint64_t raddr, uint64_t waddr, uint64_t eaddr,
                            size_t set_bytes, int64_t *remaining_ns, const GuestPollSource *source) {
    if (!events || !events->poll) return -LINUX_ENOSYS;
    if (nfds < 0) return -LINUX_EINVAL;
    if (nfds > GUEST_FD_LIMIT) nfds = GUEST_FD_LIMIT;
    size_t words = (set_bytes + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
    if (words > GUEST_FD_BITMAP_WORDS) return -LINUX_EINVAL;

    uint64_t in_sets[3][GUEST_FD_BITMAP_WORDS];
    uint64_t out_sets[3][GUEST_FD_BITMAP_WORDS];
    const uint64_t addrs[3] = {raddr, waddr, eaddr};
    if (words) {
        for (int s = 0; s < 3; ++s) {
            if (addrs[s] && set_bytes) {
                in_sets[s][words - 1] = 0;
                int error = guest_copy_in(memory, addrs[s], in_sets[s], set_bytes);
                if (error) return error;
            } else {
                memset(in_sets[s], 0, words * sizeof(uint64_t));
            }
        }
        unsigned tail_bits = (unsigned)nfds & 63u;
        if (tail_bits) {
            uint64_t tail_mask = (UINT64_C(1) << tail_bits) - 1u;
            size_t last_word = (size_t)nfds >> 6;
            for (int s = 0; s < 3; ++s) in_sets[s][last_word] &= tail_mask;
        }
    }

    uint32_t active = 0;
    for (size_t w = 0; w < words; ++w) {
        uint64_t any = in_sets[0][w] | in_sets[1][w] | in_sets[2][w];
        if (any) active += (uint32_t)__builtin_popcountll(any);
    }

    GuestPollFd stack_fds[64];
    GuestPollFd *fds = active <= 64 ? stack_fds : kernel_call_alloc((size_t)active * sizeof(*fds));
    if (!fds) return -LINUX_ENOMEM;
    uint32_t count = 0;
    for (size_t w = 0; w < words; ++w) {
        uint64_t r = in_sets[0][w], wr = in_sets[1][w], e = in_sets[2][w];
        uint64_t any = r | wr | e;
        while (any) {
            unsigned bit_idx = (unsigned)__builtin_ctzll(any);
            uint64_t bit = UINT64_C(1) << bit_idx;
            any &= any - 1u;
            uint16_t ev = 0;
            if (r & bit) ev |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
            if (wr & bit) ev |= GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
            if (e & bit) ev |= GUEST_EVENT_PRI;
            fds[count++] = (GuestPollFd){.fd = (int32_t)(w * 64u + bit_idx), .events = ev, .revents = 0};
        }
    }

    int64_t result = (source && count && events->poll_with)
                         ? events->poll_with(files, fds, count, remaining_ns, source)
                         : events->poll(files, fds, count, remaining_ns);
    if (result < 0) {
        if (fds != stack_fds) kernel_call_free(fds);
        return result;
    }

    if (words) {
        for (int s = 0; s < 3; ++s)
            if (addrs[s]) memset(out_sets[s], 0, words * sizeof(uint64_t));
    }
    int64_t ready_bits = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t rev = fds[i].revents;
        if (rev & LINUX_POLLNVAL) {
            if (fds != stack_fds) kernel_call_free(fds);
            return -LINUX_EBADF;
        }
        int32_t fd = fds[i].fd;
        uint64_t bit = UINT64_C(1) << ((unsigned)fd & 63u);
        size_t word = (size_t)fd >> 6;
        if (raddr && (fds[i].events & GUEST_EVENT_IN) &&
            (rev & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_HUP | GUEST_EVENT_ERR))) {
            out_sets[0][word] |= bit;
            ++ready_bits;
        }
        if (waddr && (fds[i].events & GUEST_EVENT_OUT) &&
            (rev & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR))) {
            out_sets[1][word] |= bit;
            ++ready_bits;
        }
        if (eaddr && (fds[i].events & GUEST_EVENT_PRI) && (rev & GUEST_EVENT_PRI)) {
            out_sets[2][word] |= bit;
            ++ready_bits;
        }
    }
    if (fds != stack_fds) kernel_call_free(fds);
    for (int s = 0; s < 3; ++s) {
        if (!addrs[s] || !set_bytes) continue;
        int error = guest_copy_out(memory, addrs[s], out_sets[s], set_bytes);
        if (error) return error;
    }
    return ready_bits;
}

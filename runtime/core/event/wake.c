// Waking a thread of another process of the instance (core/event/wake.h).

#include "core/event/wake.h"
#include "core/fd/fd_events.h"

#include "core/host_sync.h" // the clocks
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <assert.h>
#include <stddef.h>
#include <string.h>

enum {
    WAKE_IN = GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR,
    WAKE_OUT = GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_ERR,
};

void kernel_wake_init(KernelWake *wake, KernelWakeArea *area, KernelProcessTable *table, const KernelWakeHost *host,
                      void *context) {
    memset(wake, 0, sizeof(*wake));
    wake->area = area;
    wake->table = table;
    wake->host = host;
    wake->context = context;
    atomic_store(&wake->doorbell, -1);
    kernel_rwlock_init(&wake->lock);
    kernel_mutex_init(&wake->armed_lock);
}

void kernel_wake_forked(KernelWake *wake) {
    wake->pid = 0;
    kernel_rwlock_init(&wake->lock);
    // The parent's points were armed under its doorbell; the child arms its own.
    kernel_mutex_init(&wake->armed_lock);
    memset(wake->armed, 0, sizeof(wake->armed));
    wake->armed_count = 0;
    wake->armed_full = 0;
    atomic_store(&wake->doorbell, -1);
    wake->relay = 0;
    wake->notify_sched = NULL;
    memset(wake->direct_sleeps, 0, sizeof(wake->direct_sleeps));
    for (size_t i = 0; i < KERNEL_WAKE_BUCKETS; ++i) {
        // A call's watch is another thread's here (the forking thread is in fork, not in a wait):
        // unlinked without a look at its memory past the links, and with no disarm, since the
        // doorbell it was armed under is the parent's.
        KernelWakeWatch **link = &wake->watches[i], *prev = NULL;
        while (*link) {
            KernelWakeWatch *watch = *link;
            if (watch->call) {
                *link = watch->next;
                if (watch->next) watch->next->prev = prev;
                continue;
            }
            kernel_wq_init(&watch->queue);
            watch->queue.wake_point = watch->point;
            prev = watch;
            link = &watch->next;
        }
    }
}

void kernel_wake_set_self(KernelWake *wake, int32_t pid, int64_t host) {
    wake->self = pid;
    wake->self_host = host;
}

void kernel_wake_rebind_pid(KernelWake *wake) {
    int index = atomic_load(&wake->doorbell);
    if (index < 0 || !wake->area || !wake->table) return; // First arm will read the new PID.
    int32_t old = wake->pid, pid = wake->table->self;
    if (old <= 0 || pid <= 0 || pid == old) return;
    KernelWakeArea *area = wake->area;
    if (!atomic_compare_exchange_strong(&area->doorbells[index].pid, &old, pid)) return;
    if (old < KERNEL_PID_MAX) {
        int16_t slot = (int16_t)(index + 1);
        atomic_compare_exchange_strong(&area->pid_doorbell[old], &slot, 0);
    }
    if (pid < KERNEL_PID_MAX)
        atomic_store_explicit(&area->pid_doorbell[pid], (int16_t)(index + 1), memory_order_release);
    wake->pid = pid;
}

void kernel_wake_destroy(KernelWake *wake) {
    if (wake->sched) {
        kernel_sched_watch_cancel(wake->sched, &wake->relay_watch);
        kernel_sched_timer_cancel(wake->sched, &wake->relay_timer);
    }
    int index = atomic_load(&wake->doorbell);
    if (index >= 0 && wake->area) {
        int32_t pid = wake->pid;
        atomic_compare_exchange_strong(&wake->area->doorbells[index].pid, &pid, 0);
    }
    kernel_rwlock_destroy(&wake->lock);
    kernel_mutex_destroy(&wake->armed_lock);
}

static size_t bucket(const KernelWakePoint *point) {
    uint32_t hash = (uint32_t)((uintptr_t)point >> 3) * UINT32_C(2654435769);
    return hash >> (32 - KERNEL_WAKE_BUCKET_BITS);
}

static KernelWakeWatch *first_watch(KernelWake *wake, const KernelWakePoint *point) {
    KernelWakeWatch *watch = wake->watches[bucket(point)];
    while (watch && watch->point != point) watch = watch->next;
    return watch;
}

// `point` is armed under this process's doorbell now: the relay's pass looks at it.
static void note_armed(KernelWake *wake, KernelWakePoint *point) {
    kernel_mutex_lock(&wake->armed_lock);
    if (!wake->armed_full) {
        uint32_t slot = ((uint32_t)((uintptr_t)point >> 3) * UINT32_C(2654435769)) % KERNEL_WAKE_ARMED_SLOTS;
        while (wake->armed[slot] && wake->armed[slot] != point) slot = (slot + 1) % KERNEL_WAKE_ARMED_SLOTS;
        if (!wake->armed[slot]) {
            if (wake->armed_count < KERNEL_WAKE_ARMED) {
                wake->armed[slot] = point;
                ++wake->armed_count;
            } else wake->armed_full = 1;
        }
    }
    kernel_mutex_unlock(&wake->armed_lock);
}

static void watch_point(KernelWake *wake, KernelWakeWatch *watch, KernelWakePoint *point, int call) {
    watch->point = point;
    watch->call = (uint8_t)call;
    watch->in_seen = atomic_load(&point->in);
    watch->out_seen = atomic_load(&point->out);
    kernel_wq_init(&watch->queue);
    watch->queue.wake_point = point;
    kernel_rwlock_write_lock(&wake->lock);
    // Insert before the first watch for this point, or start a new group.
    KernelWakeWatch **head = &wake->watches[bucket(point)];
    KernelWakeWatch *next = first_watch(wake, point);
    if (!next) next = *head;
    watch->prev = next ? next->prev : NULL;
    watch->next = next;
    if (watch->prev) watch->prev->next = watch;
    else *head = watch;
    if (next) next->prev = watch;
    // Armed before it was watched: a pass dropped it from the list, finding no watch.
    int index = atomic_load(&wake->doorbell);
    if (index >= 0 && (atomic_load(&point->watchers[index / 64]) & (UINT64_C(1) << (index % 64))))
        note_armed(wake, point);
    kernel_rwlock_write_unlock(&wake->lock);
}

void kernel_wake_watch(KernelWake *wake, KernelWakeWatch *watch, KernelWakePoint *point) {
    watch_point(wake, watch, point, 0);
}

void kernel_wake_watch_call(KernelWake *wake, KernelWakeWatch *watch, KernelWakePoint *point) {
    watch_point(wake, watch, point, 1);
}

static void unwatch(KernelWake *wake, KernelWakeWatch *watch, int disarm_last) {
    kernel_rwlock_write_lock(&wake->lock);
    if (watch->prev) watch->prev->next = watch->next;
    else wake->watches[bucket(watch->point)] = watch->next;
    if (watch->next) watch->next->prev = watch->prev;
    if (disarm_last) {
        // Once the final watch is unlinked, fan_out cannot find this point to
        // clear its bit. Serialize the check and clear with new registrations.
        if ((!watch->prev || watch->prev->point != watch->point) &&
            (!watch->next || watch->next->point != watch->point))
            kernel_wake_disarm(wake, watch->point);
    }
    kernel_rwlock_write_unlock(&wake->lock);
    kernel_wq_destroy(&watch->queue);
}

void kernel_wake_unwatch(KernelWake *wake, KernelWakeWatch *watch) { unwatch(wake, watch, 0); }

void kernel_wake_unwatch_and_disarm(KernelWake *wake, KernelWakeWatch *watch) { unwatch(wake, watch, 1); }

static int queue_busy(KernelWaiterQueue *queue) {
    kernel_mutex_lock(&queue->lock);
    int busy = queue->head != NULL;
    kernel_mutex_unlock(&queue->lock);
    return busy;
}

// All watches in [first, end) refer to one point, under the local index lock.
static int point_busy(KernelWakeWatch *first, KernelWakeWatch *end) {
    for (KernelWakeWatch *watch = first; watch != end; watch = watch->next)
        if (queue_busy(&watch->queue)) return 1;
    return 0;
}

// Concurrent local senders share the read lock. Each watch consumes its own
// changes, including when another watch was added after the count moved.
// A watch whose point did not move costs two loads: the relay's pass looks at every watch of the
// process (fan_out), and a process may watch thousands of points (a server's pipes).
static uint32_t notify_watch(KernelWakeWatch *watch, uint32_t *events_seen) {
    uint32_t in = atomic_load(&watch->point->in), out = atomic_load(&watch->point->out);
    if (in == atomic_load_explicit(&watch->in_seen, memory_order_relaxed) &&
        out == atomic_load_explicit(&watch->out_seen, memory_order_relaxed))
        return 0;
    uint32_t events = (in != atomic_exchange(&watch->in_seen, in) ? WAKE_IN : 0) |
                      (out != atomic_exchange(&watch->out_seen, out) ? WAKE_OUT : 0);
    if (!events) return 0;
    ++*events_seen;
    return kernel_wq_notify(&watch->queue, events);
}

static uint32_t notify_local(KernelWake *wake, const KernelWakePoint *point) {
    uint32_t seen = 0, signaled = 0;
    kernel_rwlock_read_lock(&wake->lock);
    for (KernelWakeWatch *w = first_watch(wake, point); w && w->point == point; w = w->next)
        signaled += notify_watch(w, &seen);
    kernel_rwlock_read_unlock(&wake->lock);
    return signaled;
}

// One point's watches, [first, end), at a pass of the relay: their queues hear of what moved.
// Only the relay clears idle subscriptions here, under the write lock. A waiter can enqueue and
// arm without that lock, so recheck after clearing and wake the entire group if the waiter raced
// with the clear. Whether the point stays armed.
static int fan_out_point(KernelWakeWatch *first, KernelWakeWatch *end, int index, uint32_t *events_seen,
                         uint32_t *waiters_signaled) {
    KernelWakePoint *point = first->point;
    uint64_t bit = UINT64_C(1) << (index % 64);
    for (KernelWakeWatch *w = first; w != end; w = w->next) *waiters_signaled += notify_watch(w, events_seen);
    _Atomic uint64_t *word = &point->watchers[index / 64];
    if (!(atomic_load(word) & bit)) return 0;
    if (point_busy(first, end)) return 1;
    atomic_fetch_and(word, ~bit);
    if (!point_busy(first, end)) return 0;
    atomic_fetch_or(word, bit);
    for (KernelWakeWatch *w = first; w != end; w = w->next) {
        *waiters_signaled += kernel_wq_notify(&w->queue, WAKE_IN | WAKE_OUT);
        ++*events_seen;
    }
    return 1;
}

static KernelWakeWatch *group_end(KernelWakeWatch *first) {
    KernelWakeWatch *next = first;
    while (next && next->point == first->point) next = next->next;
    return next;
}

// The relay sees a doorbell, not a particular point: it looks at the points this process armed
// (KernelWake.armed), each once, and lists again those that stay armed. A point not watched here
// is not looked at (its memory may be gone). When the list was full, every watch is looked at.
static void fan_out(KernelWake *wake, int index) {
    uint32_t events_seen = 0, waiters_signaled = 0;
    KernelWakePoint *taken[KERNEL_WAKE_ARMED];
    kernel_rwlock_write_lock(&wake->lock);
    kernel_mutex_lock(&wake->armed_lock);
    uint32_t count = 0;
    int full = wake->armed_full;
    if (wake->armed_count) {
        for (size_t slot = 0; slot < KERNEL_WAKE_ARMED_SLOTS; ++slot)
            if (wake->armed[slot]) taken[count++] = wake->armed[slot];
        memset(wake->armed, 0, sizeof(wake->armed));
    }
    wake->armed_count = 0;
    wake->armed_full = 0;
    kernel_mutex_unlock(&wake->armed_lock);
    if (full) {
        for (size_t i = 0; i < KERNEL_WAKE_BUCKETS; ++i) {
            for (KernelWakeWatch *first = wake->watches[i], *end; first; first = end) {
                end = group_end(first);
                if (fan_out_point(first, end, index, &events_seen, &waiters_signaled)) note_armed(wake, first->point);
            }
        }
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            KernelWakeWatch *first = first_watch(wake, taken[i]);
            if (first && fan_out_point(first, group_end(first), index, &events_seen, &waiters_signaled))
                note_armed(wake, taken[i]);
        }
    }
    kernel_rwlock_write_unlock(&wake->lock);
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    atomic_fetch_add(&bell->fanouts, 1);
    atomic_fetch_add(&bell->events_seen, events_seen);
    atomic_fetch_add(&bell->waiters_signaled, waiters_signaled);
}

// What the relay does each time it wakes: the signals queued for the host process's processes, the
// queues of the watches that moved, the service. How long until the service is to run again (ms),
// or -1.
static int relay_pass(KernelWake *wake, int index) {
    if (wake->receive) wake->receive(wake->receive_context);
    fan_out(wake, index);
    // A cross-process notice can move a word wait without moving any watched
    // point. The host relay must ask the M:N scheduler to rescan both kinds.
    if (wake->notify_sched) {
        atomic_fetch_add(&wake->area->doorbells[index].scheduler_notifies, 1);
        kernel_sched_notify(wake->notify_sched);
    }
    return wake->service ? wake->service(wake->service_context) : -1;
}

static void relay_main(void *argument) {
    KernelWake *wake = argument;
    int index = atomic_load(&wake->doorbell);
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    for (;;) {
        uint32_t seen = atomic_load(&bell->ring);
        // Read the ring first so a concurrent stop either ends this pass
        // or changes the expected word before the host can sleep.
        if (atomic_load(&wake->relay) < 0) return;
        int timeout = relay_pass(wake, index);
        atomic_store(&bell->sleeping, 1);
        if (atomic_load(&bell->ring) == seen) wake->host->wait(wake->context, &bell->ring, seen, timeout);
        atomic_store(&bell->sleeping, 0);
    }
}

// The relay under M:1 (kernel_wake_use_sched): one pass, between two slices, with no task of the
// slice's current; then the watch again from the ring it saw, and the service's time.
static void relay_moved(KernelSchedWatch *watch);
static void relay_due(KernelSchedTimer *timer);

static void relay_sched(KernelWake *wake) {
    int index = atomic_load(&wake->doorbell);
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    KernelTask *caller = kernel_current;
    kernel_current = NULL;
    uint32_t seen = atomic_load(&bell->ring);
    int timeout = relay_pass(wake, index);
    kernel_current = caller;
    kernel_sched_watch_add(wake->sched, &wake->relay_watch, &bell->ring, seen, relay_moved);
    if (timeout >= 0)
        kernel_sched_timer_add(wake->sched, &wake->relay_timer, kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000,
                               relay_due);
    else kernel_sched_timer_cancel(wake->sched, &wake->relay_timer);
}

static void relay_moved(KernelSchedWatch *watch) {
    relay_sched((KernelWake *)((char *)watch - offsetof(KernelWake, relay_watch)));
}

static void relay_due(KernelSchedTimer *timer) {
    relay_sched((KernelWake *)((char *)timer - offsetof(KernelWake, relay_timer)));
}

void kernel_wake_use_sched(KernelWake *wake, KernelSched *sched) { wake->sched = sched; }

void kernel_wake_notify_scheduler(KernelWake *wake, KernelSched *sched) { wake->notify_sched = sched; }

// This process's doorbell, taken at its first arm, with the relay that listens to it.
static int doorbell(KernelWake *wake) {
    int index = atomic_load(&wake->doorbell);
    if (index >= 0) return index;
    int32_t pid = wake->table ? wake->table->self : wake->self;
    KernelPidRecord record = {.host = wake->self_host};
    if (!wake->area || pid <= 0 || (wake->table && kernel_ptable_get(wake->table, pid, &record))) return -1;
    kernel_rwlock_write_lock(&wake->lock);
    // Another thread of this process took it while this one waited for the lock (a process's
    // first arm and its receiver can come at once, kernel_wake_set_receiver): it is set up, and
    // its relay may already sleep on it. Setting it up again would clear `sleeping` under that
    // relay, after which a ring would not wake it and what it was to take would wait forever.
    index = atomic_load(&wake->doorbell);
    if (index >= 0) {
        kernel_rwlock_write_unlock(&wake->lock);
        return index;
    }
    wake->pid = pid;
    for (int slot = 0; index < 0 && slot < KERNEL_WAKE_DOORBELLS; ++slot) { // an execve keeps its own
        if (atomic_load(&wake->area->doorbells[slot].pid) == wake->pid) index = slot;
    }
    int claimed_new = 0;
    for (int slot = 0; index < 0 && slot < KERNEL_WAKE_DOORBELLS; ++slot) {
        int32_t free_pid = 0;
        if (atomic_compare_exchange_strong(&wake->area->doorbells[slot].pid, &free_pid, -1)) {
            index = slot;
            claimed_new = 1;
        }
    }
    if (index >= 0) {
        KernelWakeDoorbell *bell = &wake->area->doorbells[index];
        // A previous holder may have exited without disarming its service.
        if (wake->service_point) {
            uint64_t bit = UINT64_C(1) << (index % 64);
            atomic_fetch_and(&wake->service_point->watchers[index / 64], ~bit);
        }
        atomic_store_explicit(&bell->host, record.host, memory_order_relaxed);
        atomic_store_explicit(&bell->sleeping, 0, memory_order_relaxed);
        atomic_store_explicit(&bell->channel, 0, memory_order_relaxed);
        // A process that held it before may have left a direct sleep's claim, or a notifier's.
        for (int slot = 0; slot < KERNEL_WAKE_DIRECT; ++slot) atomic_store(&bell->direct[slot].key, 0);
        if (claimed_new) atomic_store_explicit(&bell->pid, wake->pid, memory_order_release);
        if (wake->pid > 0 && wake->pid < KERNEL_PID_MAX)
            atomic_store_explicit(&wake->area->pid_doorbell[wake->pid], (int16_t)(index + 1), memory_order_release);
        atomic_store(&wake->doorbell, index);
        // The table may have moved the process to another host process since it was read (a vfork
        // child's execve tells its new one late): either that move found this doorbell, published
        // above (kernel_wake_rehost), or this reads the new host.
        KernelPidRecord now;
        if (wake->table && !kernel_ptable_get(wake->table, pid, &now) && now.host && now.host != record.host)
            atomic_store_explicit(&bell->host, now.host, memory_order_release);
        if (!wake->relay && wake->sched) {
            // Its first pass at the next step: the watch sees a ring other than the one it has.
            uint32_t ring = atomic_load(&bell->ring);
            kernel_sched_watch_add(wake->sched, &wake->relay_watch, &bell->ring, ring - 1, relay_moved);
            wake->relay = 1;
        } else if (!wake->relay && wake->host && wake->host->thread && wake->host->wait) {
            wake->relay_start = (KernelWakeThread){relay_main, wake};
            wake->relay = !wake->host->thread(wake->context, &wake->relay_start);
        }
    }
    kernel_rwlock_write_unlock(&wake->lock);
    return index;
}

void kernel_wake_arm(KernelWake *wake, KernelWakePoint *point) {
    int index = doorbell(wake);
    if (index < 0) return;
    uint64_t bit = (uint64_t)1 << (index % 64);
    if (!(atomic_load(&point->watchers[index / 64]) & bit)) atomic_fetch_or(&point->watchers[index / 64], bit);
    note_armed(wake, point);
}

void kernel_wake_disarm(KernelWake *wake, KernelWakePoint *point) {
    if (!wake || !point) return;
    int index = atomic_load(&wake->doorbell);
    if (index < 0) return;
    uint64_t bit = UINT64_C(1) << (index % 64);
    if (atomic_load(&point->watchers[index / 64]) & bit) atomic_fetch_and(&point->watchers[index / 64], ~bit);
}

void kernel_wake_set_service(KernelWake *wake, KernelWakePoint *point, int (*service)(void *), void *context) {
    wake->service_point = point;
    wake->service = service;
    wake->service_context = context;
}

static void ring_doorbell(KernelWake *wake, int index) {
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    if (atomic_load_explicit(&bell->pid, memory_order_acquire) <= 0) return;
    atomic_fetch_add(&bell->ring, 1);
    if (atomic_load(&bell->sleeping) && wake->host && wake->host->wake)
        wake->host->wake(wake->context, atomic_load_explicit(&bell->host, memory_order_relaxed), &bell->ring);
}

void kernel_wake_set_receiver(KernelWake *wake, void (*receive)(void *), void *context) {
    wake->receive_context = context;
    wake->receive = receive;
    int index = doorbell(wake);
    if (index >= 0) ring_doorbell(wake, index);
}

void kernel_wake_stop_relay(KernelWake *wake) {
    int index = atomic_load(&wake->doorbell);
    if (index < 0 || wake->sched || !atomic_load(&wake->relay)) return;
    atomic_store(&wake->relay, -1);
    // Exit can have already cleared the guest pid. Wake this host's
    // listener even if ordinary delivery to that pid is no longer possible.
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    atomic_fetch_add(&bell->ring, 1);
    if (wake->host->wake) wake->host->wake(wake->context, atomic_load(&bell->host), &bell->ring);
}

void kernel_wake_ring_self(KernelWake *wake) {
    int index = atomic_load(&wake->doorbell);
    if (wake->area && index >= 0) ring_doorbell(wake, index);
}

static int pid_slot(KernelWake *wake, int32_t pid) {
    if (!wake || !wake->area || pid <= 0) return -1;
    // Native IDs can exceed the allocator's range. They have a doorbell but
    // no entry in pid_doorbell. Match the full ID, never a truncated index.
    if (pid >= KERNEL_PID_MAX) {
        for (int index = 0; index < KERNEL_WAKE_DOORBELLS; ++index) {
            if (atomic_load_explicit(&wake->area->doorbells[index].pid, memory_order_acquire) == pid) return index;
        }
        return -1;
    }
    int slot = (int)atomic_load_explicit(&wake->area->pid_doorbell[pid], memory_order_acquire) - 1;
    if (slot >= 0 && slot < KERNEL_WAKE_DOORBELLS &&
        atomic_load_explicit(&wake->area->doorbells[slot].pid, memory_order_acquire) == pid)
        return slot;
    return -1;
}

void kernel_wake_ring_pid(KernelWake *wake, int32_t pid) {
    int slot = pid_slot(wake, pid);
    if (slot >= 0) ring_doorbell(wake, slot);
}

int kernel_wake_channel_arm(KernelWake *wake, uint32_t channel, KernelChannelWait *wait) {
    if (!wake || !wake->area || !wake->host || !wake->host->wait_ns || !wake->host->wake ||
        wake->sched || !channel || channel == UINT32_MAX) return 0;
    int slot = atomic_load(&wake->doorbell);
    if (slot < 0) return 0;
    KernelWakeDoorbell *bell = &wake->area->doorbells[slot];
    uint32_t idle = 0;
    if (!atomic_compare_exchange_strong(&bell->channel, &idle, channel)) return 0;
    *wait = (KernelChannelWait){wake, bell, channel};
    return 1;
}

static int notify_channel(KernelWake *wake, KernelWakeDoorbell *bell, uint32_t channel) {
    // Keep the slot reserved until its owner has left the host wait. Otherwise
    // a second waiter on the same channel could restore the old value (ABA).
    if (!atomic_compare_exchange_strong(&bell->channel, &channel, UINT32_MAX)) return 0;
    wake->host->wake(wake->context, atomic_load(&bell->host), &bell->channel);
    return 1;
}

int kernel_wake_channel_notify(KernelWake *wake, int32_t pid, uint32_t channel) {
    int slot = pid_slot(wake, pid);
    if (slot < 0 || !wake->host || !wake->host->wake || !channel || channel == UINT32_MAX) return 0;
    return notify_channel(wake, &wake->area->doorbells[slot], channel);
}

void kernel_wake_channel_interrupt(void *context, uint32_t events) {
    (void)events;
    KernelChannelWait *wait = context;
    notify_channel(wait->wake, wait->bell, wait->channel);
}

void kernel_wake_channel_wait(KernelChannelWait *wait, int64_t deadline_ns) {
    if (atomic_load(&wait->bell->channel) != wait->channel) return;
    int64_t duration = deadline_ns < 0 ? -1 : deadline_ns - kernel_clock_monotonic_ns();
    if (deadline_ns >= 0 && duration <= 0) return;
    wait->wake->host->wait_ns(wait->wake->context, &wait->bell->channel, wait->channel, duration);
}

void kernel_wake_channel_disarm(KernelChannelWait *wait) {
    atomic_store(&wait->bell->channel, 0);
}

void kernel_wake_ring_host(KernelWake *wake, int64_t host) {
    if (!wake->area || !host) return;
    for (int slot = 0; slot < KERNEL_WAKE_DOORBELLS; ++slot) {
        KernelWakeDoorbell *bell = &wake->area->doorbells[slot];
        if (atomic_load_explicit(&bell->pid, memory_order_acquire) > 0 &&
            atomic_load_explicit(&bell->host, memory_order_relaxed) == host) {
            ring_doorbell(wake, slot);
            return;
        }
    }
}

void kernel_wake_rehost(KernelWake *wake, int32_t pid, int64_t host) {
    int slot = pid_slot(wake, pid);
    if (slot < 0 || !host) return;
    // Before the ring: a sender that read the new host from the table either finds the bell under
    // it, or queued before this ring, whose pass takes what it queued.
    atomic_store_explicit(&wake->area->doorbells[slot].host, host, memory_order_release);
    ring_doorbell(wake, slot);
}

void kernel_wake_service_arm(KernelWake *wake, int enabled) {
    if (!wake->service_point) return;
    int index = enabled ? doorbell(wake) : atomic_load(&wake->doorbell);
    if (index < 0) return;
    _Atomic uint64_t *word = &wake->service_point->watchers[index / 64];
    uint64_t bit = UINT64_C(1) << (index % 64);
    if (enabled) atomic_fetch_or(word, bit);
    else atomic_fetch_and(word, ~bit);
    ring_doorbell(wake, index);
}

// ---- Direct sleeps (kernel_wake_direct_wait) -----------------------------------------------------
//
// A guest thread that waits for one point of the instance (a blocking read of a pipe or a socket
// whose writer is another process), or for several (epoll, poll), claims a slot of its process's
// doorbell with the point's key, or with KERNEL_WAKE_DIRECT_ANY, and sleeps on the slot's `seq`. A
// notifier of a point that finds its key in a watcher's slots, or else an ANY, takes the slot
// (KERNEL_WAKE_DIRECT_TAKEN with the point's key) and wakes the sleeper, and does not ring the
// doorbell: the sleeper does for the point what the relay's pass would have (notify_local), so
// that every queue of the point in its process hears of it, its own blocker's among them. Anything
// else that ends the sleep (a local notification, a signal, kernel_task_interrupt) comes through
// the blocker's wake callback, which wakes the slot. Without a slot to take the notifier rings, as
// before. A key is the point's offset in the instance's memory, the same in every process.
//
// Whoever takes a hand-off owns what the ring would have brought the relay's pass (relay_pass):
// the signals and remote requests queued for the process come with rings of their own
// (kernel_wake_ring_pid), never through a point; the fan-out of the point is notify_local; the
// scheduler's notice has no direct sleeps (direct_usable); and the service, whose timer is the
// relay's own sleep and whose arming rings, is asked for by notifications of its point
// (events->host_requests): a sleeper that takes one of those rings its own doorbell, so that the
// relay samples the host descriptors this process holds for the others.

enum { DIRECT_SPAN_NS = 4 * 1000 * 1000 }; // how long one claim of a slot lasts at most

void kernel_wake_set_shared(KernelWake *wake, const void *base, size_t size) {
    wake->shared_base = base;
    wake->shared_size = base ? size : 0;
}

static int direct_usable(const KernelWake *wake) {
    return wake && wake->area && wake->shared_size && wake->host && wake->host->direct && wake->host->wait_ns &&
           wake->host->wake && !wake->sched && !wake->notify_sched;
}

static uint32_t direct_key(const KernelWake *wake, const KernelWakePoint *point) {
    const char *at = (const char *)point;
    if (!wake->shared_size || at < wake->shared_base || at + sizeof(*point) > wake->shared_base + wake->shared_size)
        return 0;
    size_t offset = (size_t)(at - wake->shared_base);
    return offset + 1 < KERNEL_WAKE_DIRECT_ANY ? (uint32_t)offset + 1 : 0;
}

static void direct_rouse(KernelWake *wake, KernelWakeDoorbell *bell, KernelWakeDirect *slot) {
    atomic_fetch_add(&slot->seq, 1);
    if (atomic_load(&slot->sleeping))
        wake->host->wake(wake->context, atomic_load_explicit(&bell->host, memory_order_relaxed), &slot->seq);
}

// A notifier of the point `key` hands its notification to a direct sleeper of process `index`:
// one that sleeps for the point, else one that sleeps for any. Whether one took it.
static int direct_hand(KernelWake *wake, int index, uint32_t key) {
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t wanted = pass ? KERNEL_WAKE_DIRECT_ANY : key;
        for (int i = 0; i < KERNEL_WAKE_DIRECT; ++i) {
            KernelWakeDirect *slot = &bell->direct[i];
            uint32_t expected = wanted;
            if (atomic_load_explicit(&slot->key, memory_order_relaxed) != wanted ||
                !atomic_compare_exchange_strong(&slot->key, &expected, KERNEL_WAKE_DIRECT_TAKEN | key))
                continue;
            direct_rouse(wake, bell, slot);
            atomic_fetch_add_explicit(&bell->direct_wakes, 1, memory_order_relaxed);
            return 1;
        }
    }
    return 0;
}

typedef KernelWakeDirectSleep DirectSleep;

static void direct_interrupt(void *context, uint32_t events) {
    (void)events;
    DirectSleep *sleep = context;
    direct_rouse(sleep->wake, sleep->bell, sleep->slot);
}

int kernel_wake_direct_wait(KernelWake *wake, KernelWakePoint *point, KernelThreadBlocker *blocker,
                            int64_t deadline_ns) {
    KernelTask *task = kernel_current;
    if (!task || !blocker || !direct_usable(wake) || atomic_load(&wake->relay) <= 0) return 0;
    uint32_t key = point ? direct_key(wake, point) : KERNEL_WAKE_DIRECT_ANY;
    int index = atomic_load(&wake->doorbell);
    if (!key || index < 0) return 0;
    KernelWakeDoorbell *bell = &wake->area->doorbells[index];
    int64_t until = kernel_clock_monotonic_ns() + DIRECT_SPAN_NS;
    if (deadline_ns >= 0 && deadline_ns < until) until = deadline_ns;
    int over = 0, claimed = 0, kicked = 0;
    while (!over) {
        KernelWakeDirect *slot = NULL;
        DirectSleep *sleep = NULL;
        for (int i = 0; i < KERNEL_WAKE_DIRECT && !slot; ++i) {
            uint32_t idle = 0;
            if (atomic_compare_exchange_strong(&bell->direct[i].key, &idle, key)) {
                slot = &bell->direct[i];
                sleep = &wake->direct_sleeps[i];
            }
        }
        if (!slot) break; // every slot is another sleeper's: the relay's way
        claimed = 1;
        if (sleep->slot != slot) *sleep = (DirectSleep){wake, bell, slot}; // the same once set
        kernel_mutex_lock(&blocker->lock);
        int signaled = atomic_load(&blocker->signaled);
        if (!signaled) {
            blocker->wake_cb = direct_interrupt;
            blocker->wake_ctx = sleep;
        }
        kernel_mutex_unlock(&blocker->lock);
        kernel_blocker_enter_interruptible(blocker);
        while (!signaled) {
            uint32_t seen = atomic_load(&slot->seq);
            if (atomic_load(&blocker->signaled) || atomic_load(&slot->key) != key || kernel_signal_deliverable(task) ||
                kernel_clock_monotonic_ns() >= until)
                break;
            atomic_store(&slot->sleeping, 1);
            if (atomic_load(&slot->seq) == seen) {
                int64_t left = until - kernel_clock_monotonic_ns();
                // A kick (the engine wants the thread at a safe point, a freeze, a signal another
                // thread is to take) ends the wait as it ends kernel_blocker_wait_interruptible's:
                // the thread goes back through its call's return, and the call parks again.
                if (left > 0 && wake->host->wait_ns(wake->context, &slot->seq, seen, left)) kicked = 1;
            }
            atomic_store(&slot->sleeping, 0);
            if (kicked) break;
        }
        kernel_blocker_leave_interruptible();
        kernel_mutex_lock(&blocker->lock);
        if (blocker->wake_ctx == sleep) {
            blocker->wake_cb = NULL;
            blocker->wake_ctx = NULL;
        }
        kernel_mutex_unlock(&blocker->lock);
        // A notifier took the slot: what the relay's pass would have done for its ring is this
        // thread's. For a point, the fan-out of its local queues; for the service's point, the
        // service too, which runs on the relay (it samples the host descriptors this process holds
        // for every process of the instance): the relay hears of it by a ring of its own doorbell.
        uint32_t left_key = atomic_exchange(&slot->key, 0);
        if (left_key & KERNEL_WAKE_DIRECT_TAKEN) {
            const KernelWakePoint *taken =
                (const KernelWakePoint *)(wake->shared_base + (left_key & ~KERNEL_WAKE_DIRECT_TAKEN) - 1);
            notify_local(wake, taken);
            if (taken == wake->service_point) ring_doorbell(wake, index);
        }
        if (kicked || atomic_load(&blocker->signaled) || kernel_signal_deliverable(task)) over = 1;
        else if (kernel_clock_monotonic_ns() >= until) break;
    }
    if (!over && deadline_ns >= 0 && kernel_clock_monotonic_ns() >= deadline_ns) over = 1;
    return claimed && over;
}

void kernel_wake_notify(KernelWake *wake, KernelWakePoint *point, uint32_t events) {
    if (events & WAKE_IN) atomic_fetch_add(&point->in, 1);
    if (events & WAKE_OUT) atomic_fetch_add(&point->out, 1);
    int own = wake ? atomic_load(&wake->doorbell) : -1;
    uint32_t key = direct_usable(wake) ? direct_key(wake, point) : 0;
    int local = 0;
    for (int word = 0; word < KERNEL_WAKE_DOORBELLS / 64; ++word) {
        uint64_t bits = atomic_load(&point->watchers[word]);
        while (bits) {
            // A watcher's doorbell is a process's of the instance's wake: a point has none without one.
            assert(wake);
            int bit = __builtin_ctzll(bits);
            bits &= bits - 1;
            int index = word * 64 + bit;
            if (index == own) {
                local = 1;
                if (point == wake->service_point) ring_doorbell(wake, index);
                continue;
            }
            if (!key || !direct_hand(wake, index, key)) ring_doorbell(wake, index);
        }
    }
    // Without a doorbell this process has no relay either: its own waiters are woken here.
    if (wake && (local || own < 0)) {
        uint32_t signaled = notify_local(wake, point);
        // A local producer can signal a parked guest thread without ringing a
        // doorbell. Let the relay notify the M:N scheduler after this call.
        if (signaled && wake->notify_sched) {
            if (own >= 0) ring_doorbell(wake, own);
            else kernel_sched_notify(wake->notify_sched);
        }
    }
}

void kernel_wake_process_gone(KernelWakeArea *area, int32_t pid) {
    if (!area || pid <= 0) return;
    if (pid < KERNEL_PID_MAX) atomic_store_explicit(&area->pid_doorbell[pid], 0, memory_order_release);
    for (int slot = 0; slot < KERNEL_WAKE_DOORBELLS; ++slot) {
        int32_t expected = pid;
        if (atomic_compare_exchange_strong(&area->doorbells[slot].pid, &expected, 0)) return;
    }
}

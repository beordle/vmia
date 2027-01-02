#include "personality/darwin/workqueue.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/waiter.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/mm/mm.h"
#include "core/net/socket.h"
#include "personality/darwin/state.h"
#include "core/task/task.h"
#include "core/task/sys_cred.h"

#include <stdio.h>

enum {
    PTHREAD_FEATURE_DISPATCHFUNC = 1, PTHREAD_FEATURE_FINEPRIO = 2, PTHREAD_FEATURE_BSDTHREADCTL = 4,
    PTHREAD_FEATURE_SETSELF = 8, PTHREAD_FEATURE_QOS_MAINTENANCE = 0x10, PTHREAD_FEATURE_KEVENT = 0x40,
    PTHREAD_FEATURE_WORKLOOP = 0x80,
    PTHREAD_FEATURE_QOS_DEFAULT = 0x40000000,
    BSDTHREAD_CTL_SET_QOS = 0x10, BSDTHREAD_CTL_GET_QOS = 0x20,
    BSDTHREAD_CTL_QOS_OVERRIDE_START = 0x40, BSDTHREAD_CTL_QOS_OVERRIDE_END = 0x80,
    SET_SELF = 0x100, SET_SELF_QOS = 1, SET_SELF_VOUCHER = 2, SET_SELF_FIXEDPRIORITY = 4,
    SET_SELF_TIMESHARE = 8, SET_SELF_WQ_KEVENT_UNBIND = 0x10, SET_SELF_WORKQ_COOPERATIVE = 0x20,
    BSDTHREAD_CTL_QOS_OVERRIDE_RESET = 0x200, BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH = 0x400,
    BSDTHREAD_CTL_QOS_DISPATCH_ASYNC_ADD = 0x401, BSDTHREAD_CTL_QOS_DISPATCH_ASYNC_RESET = 0x402,
    WORKQ_ALLOW_KILLSIGS = 0x1000, BSDTHREAD_CTL_DISPATCH_APPLY_ATTR = 0x2000,
    WORKQ_RETURN = 4, WORKQ_NEW_SPI = 0x10, WORKQ_REQUEST = 0x20, WORKQ_REQUEST_COOPERATIVE = 0x30,
    WORKQ_KEVENT_RETURN = 0x40,
    WORKQ_WORKLOOP_RETURN = 0x100, WORKQ_SETUP_DISPATCH = 0x400,
    WORKQ_THREAD_PRIORITY_QOS = 0x4000, WORKQ_THREAD_OVERCOMMIT = 0x10000, WORKQ_THREAD_REUSE = 0x20000,
    WORKQ_THREAD_NEW_SPI = 0x40000, WORKQ_THREAD_KEVENT = 0x80000, WORKQ_THREAD_EVENT_MANAGER = 0x100000,
    WORKQ_THREAD_TSD_BASE_SET = 0x200000, WORKQ_THREAD_WORKLOOP = 0x400000,
    WORKQ_THREAD_COOPERATIVE = 0x01000000,
    PTHREAD_PRIORITY_EVENT_MANAGER_FLAG = 0x02000000,
    PRIORITY_OVERCOMMIT = 0x80000000u, PRIORITY_QOS_MASK = 0x3f00,
    WORKQ_STACK = 512 * 1024, PTHREAD_OFFSET = 12 * 1024, WORKQ_WORKERS_MAX = 64,
    WORKQ_MAX_EVENTS = 16,
    KEVENT_IMMEDIATE = 1, KEVENT_ERROR_EVENTS = 2, KEVENT_STACK_DATA = 8, KEVENT_WORKQ = 0x20,
    KEVENT_WORKLOOP = 0x400, KEVENT_MUST_EXIST = 0x20000, KEVENT_MUST_NOT_EXIST = 0x40000,
    EVFILT_READ = -1, EVFILT_WRITE = -2, EVFILT_VNODE = -4,
    EVFILT_PROC = -5, EVFILT_SIGNAL = -6, EVFILT_TIMER = -7, EVFILT_MACHPORT = -8, EVFILT_FS = -9, EVFILT_USER = -10,
    EVFILT_VM = -12, EVFILT_SOCK = -13, EVFILT_MEMORYSTATUS = -14, EVFILT_WORKLOOP = -17,
    NOTE_SOCK_CONNRESET = 0x0001u, NOTE_SOCK_READCLOSED = 0x0002u, NOTE_SOCK_WRITECLOSED = 0x0004u,
    NOTE_SOCK_CONNECTED = 0x0800u, NOTE_SOCK_DISCONNECTED = 0x1000u,
    MEMORY_PRESSURE_NOTES = 7,
    EV_ADD = 1, EV_DELETE = 2, EV_ENABLE = 4, EV_DISABLE = 8, EV_ONESHOT = 0x10, EV_CLEAR = 0x20,
    EV_RECEIPT = 0x40, EV_DISPATCH = 0x80, EV_UDATA_SPECIFIC = 0x100, EV_ERROR = 0x4000,
    EV_EOF = 0x8000, NOTE_EXITSTATUS = 0x04000000, NOTE_EXEC = 0x20000000,
    NOTE_FORK = 0x40000000, NOTE_EXIT = 0x80000000u,
    NOTE_TRIGGER = 0x1000000, NOTE_FFLAGS = 0xffffff,
    NOTE_SECONDS = 0x1, NOTE_USECONDS = 0x2, NOTE_NSECONDS = 0x4, NOTE_ABSOLUTE = 0x8,
    NOTE_MACH_CONTINUOUS_TIME = 0x80, NOTE_MACHTIME = 0x100,
    NOTE_WL_COMMANDS = 0x8000000f, NOTE_WL_REQUEST = 1, NOTE_WL_SYNC_WAIT = 4, NOTE_WL_SYNC_WAKE = 8,
    NOTE_WL_SYNC_IPC = 0x80000000u, NOTE_WL_UPDATE_QOS = 0x10,
    NOTE_WL_END_OWNERSHIP = 0x20, NOTE_WL_DISCOVER_OWNER = 0x80, NOTE_WL_IGNORE_ESTALE = 0x100,
};

typedef struct DarwinWorkqueueWait {
    struct DarwinWorkqueueWait *next;
    KernelThreadBlocker blocker;
    int woken;
} DarwinWorkqueueWait;

static uint64_t count_woken_idle_workers(const DarwinWorkqueue *queue) {
    uint64_t woken = 0;
    for (const DarwinWorkqueueWait *wait = queue->idle; wait; wait = wait->next)
        if (wait->woken) ++woken;
    return woken;
}

static int wake_idle_worker(DarwinWorkqueue *queue) {
    for (DarwinWorkqueueWait *wait = queue->idle; wait; wait = wait->next) {
        if (wait->woken) continue;
        wait->woken = 1;
        kernel_blocker_signal(&wait->blocker, 0);
        return 1;
    }
    return 0;
}

static unsigned priority_qos(uint32_t priority) {
    uint32_t qos = (priority & PRIORITY_QOS_MASK) >> 8;
    if (!qos || (qos & (qos - 1))) return 0;
    return (unsigned)__builtin_ctz(qos) + 1;
}

// The ABI lock serializes queue state, but sibling mapping edits run without it.
// Protect validation through the copy, preserving a caller's existing read or write
// lock. Never extend this scope across a sync wait, Mach receive or worker spawn.
static int workqueue_copy_in(KernelTask *task, uint64_t address, void *dst, size_t size) {
    unsigned held = task->locks_held;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int result = guest_copy_in(task->process->memory, address, dst, size);
    kernel_lock_narrow(task, held);
    return result;
}

static int workqueue_copy_out(KernelTask *task, uint64_t address, const void *src, size_t size) {
    unsigned held = task->locks_held;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int result = guest_copy_out(task->process->memory, address, src, size);
    kernel_lock_narrow(task, held);
    return result;
}

static int64_t register_pthread(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    DarwinPthreadRegistration registration;
    if (queue->pthread_size || !args[0] || !args[1] || ((args[0] | args[1]) & 3) ||
        args[2] < sizeof(uint64_t) || args[2] > 64 * 1024 || args[4] < sizeof(registration))
        return -LINUX_EINVAL;
    if (guest_memory_prefix(memory, (GuestAddress){args[0]}, 4, GUEST_EXEC) != 4 ||
        guest_memory_prefix(memory, (GuestAddress){args[1]}, 4, GUEST_EXEC) != 4 ||
        guest_copy_in(memory, args[3], &registration, sizeof(registration)))
        return -LINUX_EFAULT;
    if (registration.version != args[4] || (registration.tsd_offset & 7) ||
        registration.tsd_offset > args[2] - sizeof(uint64_t))
        return -LINUX_EINVAL;
    uint64_t tsd_limit = args[2] - registration.tsd_offset - sizeof(uint64_t);
    if (registration.mach_thread_self_offset > tsd_limit || registration.return_to_kernel_offset > tsd_limit ||
        registration.dispatch_queue_offset > tsd_limit || registration.quantum_offset > tsd_limit)
        return -LINUX_EINVAL;
    registration.version = sizeof(registration);
    enum { PTHREAD_PRIORITY_USER_INTERACTIVE_DEFAULT = 0x20ffu, PTHREAD_PRIORITY_QOS_CLASS_MASK = 0x3f00u };
    if (!(kernel_darwin_thread(task)->priority & PTHREAD_PRIORITY_QOS_CLASS_MASK))
        kernel_darwin_thread(task)->priority = PTHREAD_PRIORITY_USER_INTERACTIVE_DEFAULT;
    registration.main_qos = kernel_darwin_thread(task)->priority;
    for (size_t i = 0; i < sizeof(registration.stack_hint); ++i) registration.stack_hint[i] = 0;
    registration.mutex_policy = 0;
    if (guest_copy_out(memory, args[3], &registration, sizeof(registration))) return -LINUX_EFAULT;
    queue->registration = registration;
    queue->pthread_entry = args[0];
    queue->workqueue_entry = args[1];
    queue->pthread_size = (unsigned)args[2];
    if (!darwin->thread_start) return 0;
    return PTHREAD_FEATURE_DISPATCHFUNC | PTHREAD_FEATURE_FINEPRIO | PTHREAD_FEATURE_BSDTHREADCTL |
           PTHREAD_FEATURE_SETSELF | PTHREAD_FEATURE_QOS_MAINTENANCE | PTHREAD_FEATURE_QOS_DEFAULT |
           PTHREAD_FEATURE_KEVENT | PTHREAD_FEATURE_WORKLOOP;
}

static int64_t create_pthread(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum { CUSTOM = 0x01000000, SETSCHED = 0x02000000, DETACHED = 0x04000000,
           QOSCLASS = 0x08000000, TSD_BASE_SET = 0x10000000, QOS_MASK = 0x00ffffff };
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const DarwinWorkqueue *queue = &state->workqueue;
    const GuestMemory *memory = task->process->memory;
    uint64_t stack = args[2], pthread = args[3];
    uint32_t flags = (uint32_t)args[4];
    if (!darwin->thread_start) return -LINUX_ENOSYS;
    if (!queue->pthread_size || !(flags & CUSTOM) || (flags & ~(CUSTOM | SETSCHED | DETACHED | QOSCLASS | QOS_MASK)) ||
        stack < 16 || ((stack | pthread) & 15) || pthread > UINT64_MAX - queue->pthread_size)
        return -LINUX_EINVAL;
    unsigned held = task->locks_held;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int valid = guest_memory_prefix(memory, (GuestAddress){stack - 16}, 16, GUEST_WRITE) == 16 &&
                guest_memory_prefix(memory, (GuestAddress){pthread}, queue->pthread_size, GUEST_WRITE) == queue->pthread_size;
    kernel_lock_narrow(task, held);
    if (!valid) return -LINUX_EFAULT;

    DarwinAbiThread thread = {.pthread = pthread, .priority = flags & QOSCLASS ? flags & QOS_MASK : 0};
    thread.self_port = kernel_darwin_thread_port(state);
    if (!thread.self_port) return -LINUX_EMFILE;
    uint64_t tls = pthread + queue->registration.tsd_offset;
    uint64_t port_slot = tls + queue->registration.mach_thread_self_offset;
    uint64_t previous_port = 0, port = thread.self_port;
    int wrote_port = 0, result = 0;
    if (queue->registration.mach_thread_self_offset) {
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        result = guest_copy_in(memory, port_slot, &previous_port, sizeof(previous_port));
        if (!result) result = guest_copy_out(memory, port_slot, &port, sizeof(port));
        kernel_lock_narrow(task, held);
        wrote_port = !result;
    }
    if (!result) {
        DarwinThreadStart start = {.pc = queue->pthread_entry, .sp = stack, .tls = tls,
                                   .registers = {pthread, port, args[0], args[1], stack, flags | TSD_BASE_SET}};
        result = darwin->thread_start(task, &start, &thread);
    }
    if (result) {
        if (wrote_port) workqueue_copy_out(task, port_slot, &previous_port, sizeof(previous_port));
        kernel_darwin_discard_thread_port(state, thread.self_port);
        return result;
    }
    return (int64_t)pthread;
}

static int64_t workqueue_configure(KernelTask *task, const uint64_t args[6]) {
    DarwinWorkqueueConfig config = {0};
    size_t size = args[2] < sizeof(config) ? (size_t)args[2] : sizeof(config);
    if (size < offsetof(DarwinWorkqueueConfig, label_offset)) return -LINUX_EINVAL;
    if (workqueue_copy_in(task, args[1], &config, size)) return -LINUX_EFAULT;
    if (!config.version || config.flags || (config.version >= 2 && size < sizeof(config)))
        return -LINUX_EOPNOTSUPP;
    kernel_darwin_state(task->process)->workqueue.config = config;
    return 0;
}

// libdispatch selects a different root queue for each pool, even at the
// same QoS. Cooperative requests use a separate operation, while
// overcommit requests use a flag in the incoming pthread priority.
static const uint32_t pool_flags[DARWIN_WORKQ_POOLS] = {
    [DARWIN_WORKQ_OVERCOMMIT] = WORKQ_THREAD_OVERCOMMIT,
    [DARWIN_WORKQ_COOPERATIVE] = WORKQ_THREAD_COOPERATIVE,
};

static uint32_t take_job(DarwinWorkqueue *queue) {
    for (unsigned qos = 6; qos; --qos) {
        for (unsigned pool = 0; pool < DARWIN_WORKQ_POOLS; ++pool) {
            uint32_t *jobs = &queue->pending[pool][qos];
            if (!*jobs) continue;
            --*jobs;
            return qos | pool_flags[pool];
        }
    }
    return 0;
}

static inline size_t event_hash_bucket(uint64_t workloop, int16_t filter, uint64_t ident) {
    uint64_t h = workloop ^ ((uint64_t)(uint16_t)filter * UINT64_C(0x9e3779b97f4a7c15)) ^
                 (ident * UINT64_C(0xbf58476d1ce4e5b9));
    h ^= h >> 30;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    return (size_t)(h & (DARWIN_WORKQ_HASH_SIZE - 1));
}

static inline size_t mach_hash_bucket(uint64_t ident) {
    uint64_t h = ident * UINT64_C(0x9e3779b97f4a7c15);
    h ^= h >> 32;
    return (size_t)(h & (DARWIN_WORKQ_HASH_SIZE - 1));
}

static inline void hash_insert(uint16_t table[DARWIN_WORKQ_HASH_SIZE], size_t bucket, uint16_t val) {
    const size_t mask = DARWIN_WORKQ_HASH_SIZE - 1;
    for (size_t i = bucket;; i = (i + 1) & mask) {
        if (!table[i] || table[i] == val) {
            table[i] = val;
            return;
        }
    }
}

static void event_hash_remove(DarwinWorkqueue *queue, uint16_t val, size_t bucket) {
    const size_t mask = DARWIN_WORKQ_HASH_SIZE - 1;
    size_t i = bucket;
    while (queue->event_hash[i] && queue->event_hash[i] != val) i = (i + 1) & mask;
    if (queue->event_hash[i] != val) return;
    size_t hole = i;
    for (size_t next = (hole + 1) & mask; queue->event_hash[next]; next = (next + 1) & mask) {
        const DarwinWorkqueueEvent *ev = &queue->events[queue->event_hash[next] - 1];
        size_t ideal = event_hash_bucket(ev->workloop, ev->event.filter, ev->event.ident);
        if (((next - ideal) & mask) >= ((next - hole) & mask)) {
            queue->event_hash[hole] = queue->event_hash[next];
            hole = next;
        }
    }
    queue->event_hash[hole] = 0;
}

static void mach_hash_remove(DarwinWorkqueue *queue, uint16_t val, size_t bucket) {
    const size_t mask = DARWIN_WORKQ_HASH_SIZE - 1;
    size_t i = bucket;
    while (queue->mach_hash[i] && queue->mach_hash[i] != val) i = (i + 1) & mask;
    if (queue->mach_hash[i] != val) return;
    size_t hole = i;
    for (size_t next = (hole + 1) & mask; queue->mach_hash[next]; next = (next + 1) & mask) {
        const DarwinWorkqueueEvent *ev = &queue->events[queue->mach_hash[next] - 1];
        size_t ideal = mach_hash_bucket(ev->event.ident);
        if (((next - ideal) & mask) >= ((next - hole) & mask)) {
            queue->mach_hash[hole] = queue->mach_hash[next];
            hole = next;
        }
    }
    queue->mach_hash[hole] = 0;
}

static inline void event_trim_high_water(DarwinWorkqueue *queue) {
    while (queue->event_high_water && !queue->events[queue->event_high_water - 1].event.filter)
        --queue->event_high_water;
}

// Lookup is speculative: EV_DELETE can miss and EV_ADD can fail validation.
// Only event_index_add commits a free slot, under the same ABI lock.
static DarwinWorkqueueEvent *event_free_slot(DarwinWorkqueue *queue) {
    while (queue->free_count) {
        uint16_t idx = queue->free_slots[queue->free_count - 1];
        if (idx < DARWIN_WORKQ_EVENTS_MAX && !queue->events[idx].event.filter)
            return &queue->events[idx];
        --queue->free_count; // discard stale entries only
    }
    if (queue->event_high_water < DARWIN_WORKQ_EVENTS_MAX)
        return &queue->events[queue->event_high_water];
    return NULL;
}

static inline size_t workloop_bucket(uint64_t id) {
    uint64_t h = id * UINT64_C(0x9e3779b97f4a7c15);
    return (size_t)((h ^ (h >> 32)) & (DARWIN_WORKQ_WORKLOOPS_MAX - 1u));
}

static DarwinWorkloop *workloop_find(DarwinWorkqueue *queue, uint64_t id) {
    if (!id) return NULL;
    for (uint16_t cur = queue->workloop_head[workloop_bucket(id)]; cur;) {
        DarwinWorkloop *wl = &queue->workloops[cur - 1u];
        if (wl->id == id) return wl;
        cur = wl->hash_next;
    }
    return NULL;
}

static void workloop_clear(DarwinWorkqueue *queue, DarwinWorkloop *wl) {
    size_t slot = (size_t)(wl - queue->workloops);
    uint16_t target = (uint16_t)(slot + 1u);
    uint16_t *pp = &queue->workloop_head[workloop_bucket(wl->id)];
    while (*pp) {
        if (*pp == target) {
            *pp = wl->hash_next;
            break;
        }
        pp = &queue->workloops[*pp - 1u].hash_next;
    }
    *wl = (DarwinWorkloop){.hash_next = queue->workloop_free_head};
    queue->workloop_free_head = target;
}

static inline void wq_sync_slot_bits(DarwinWorkqueue *queue, const DarwinWorkqueueEvent *slot) {
    size_t idx = (size_t)(slot - queue->events);
    if (idx >= DARWIN_WORKQ_EVENTS_MAX) return;
    size_t w = idx >> 6;
    uint64_t m = UINT64_C(1) << (idx & 63);
    int want_p = (slot->event.filter && slot->pending) ? 1 : 0;
    int had_p = (queue->pending_bits[w] & m) ? 1 : 0;
    if (want_p != had_p) {
        if (want_p) { queue->pending_bits[w] |= m; ++queue->pending_count; }
        else { queue->pending_bits[w] &= ~m; if (queue->pending_count) --queue->pending_count; }
    }
    int want_t = (slot->event.filter == EVFILT_TIMER && slot->enabled) ? 1 : 0;
    int had_t = (queue->timer_bits[w] & m) ? 1 : 0;
    if (want_t != had_t) {
        if (want_t) { queue->timer_bits[w] |= m; ++queue->timer_count; }
        else { queue->timer_bits[w] &= ~m; if (queue->timer_count) --queue->timer_count; }
    }
    if (want_t || had_t) queue->earliest_timer_ns = 0;
    int want_pw = (slot->event.filter && slot->process_watch) ? 1 : 0;
    int had_pw = (queue->proc_watch_bits[w] & m) ? 1 : 0;
    if (want_pw != had_pw) {
        if (want_pw) { queue->proc_watch_bits[w] |= m; ++queue->proc_watch_count; }
        else { queue->proc_watch_bits[w] &= ~m; if (queue->proc_watch_count) --queue->proc_watch_count; }
    }
    int want_fd = ((slot->event.filter == EVFILT_READ || slot->event.filter == EVFILT_WRITE ||
                    slot->event.filter == EVFILT_SOCK) && slot->enabled) ? 1 : 0;
    int had_fd = (queue->fd_watch_bits[w] & m) ? 1 : 0;
    if (want_fd != had_fd) {
        if (want_fd) { queue->fd_watch_bits[w] |= m; ++queue->fd_watch_count; }
        else { queue->fd_watch_bits[w] &= ~m; if (queue->fd_watch_count) --queue->fd_watch_count; }
    }
    int want_sup = (slot->event.filter && slot->suppressed) ? 1 : 0;
    int had_sup = (queue->suppressed_bits[w] & m) ? 1 : 0;
    if (want_sup != had_sup) {
        if (want_sup) { queue->suppressed_bits[w] |= m; ++queue->suppressed_count; }
        else { queue->suppressed_bits[w] &= ~m; if (queue->suppressed_count) --queue->suppressed_count; }
    }
    int want_sw = (slot->event.filter == EVFILT_WORKLOOP &&
                   (slot->event.fflags & NOTE_WL_COMMANDS) == NOTE_WL_SYNC_WAIT) ? 1 : 0;
    int had_sw = (queue->sync_wait_bits[w] & m) ? 1 : 0;
    if (want_sw != had_sw) {
        if (want_sw) { queue->sync_wait_bits[w] |= m; ++queue->sync_wait_count; }
        else { queue->sync_wait_bits[w] &= ~m; if (queue->sync_wait_count) --queue->sync_wait_count; }
    }
}

static inline void wq_set_suppressed(DarwinWorkqueue *queue, DarwinWorkqueueEvent *slot, unsigned val) {
    slot->suppressed = val ? 1u : 0u;
    wq_sync_slot_bits(queue, slot);
}

static inline void wq_set_pending(DarwinWorkqueue *queue, DarwinWorkqueueEvent *slot, unsigned val) {
    slot->pending = val ? 1u : 0u;
    wq_sync_slot_bits(queue, slot);
}

static int is_event_manager_event(const DarwinKevent *ev, uint64_t workloop);

static void event_index_add(DarwinWorkqueue *queue, const DarwinWorkqueueEvent *slot, int is_new) {
    uint16_t idx = (uint16_t)(slot - queue->events);
    uint16_t val = (uint16_t)(idx + 1);
    if (is_new && queue->free_count && queue->free_slots[queue->free_count - 1] == idx)
        --queue->free_count;
    if ((size_t)idx + 1 > queue->event_high_water) queue->event_high_water = (size_t)idx + 1;
    hash_insert(queue->event_hash, event_hash_bucket(slot->workloop, slot->event.filter, slot->event.ident), val);
    if (slot->event.filter == EVFILT_MACHPORT)
        hash_insert(queue->mach_hash, mach_hash_bucket(slot->event.ident), val);
    if (is_new && slot->workloop) {
        DarwinWorkloop *wl = workloop_find(queue, slot->workloop);
        if (wl) ++wl->event_count;
    }
    wq_sync_slot_bits(queue, slot);
}

static void event_clear_slot(DarwinWorkqueue *queue, DarwinWorkqueueEvent *slot) {
    if (!slot->event.filter) return;
    uint16_t idx = (uint16_t)(slot - queue->events);
    uint16_t val = (uint16_t)(idx + 1);
    if (slot->dispatching && is_event_manager_event(&slot->event, slot->workloop) &&
        queue->event_manager_dispatching)
        --queue->event_manager_dispatching;
    event_hash_remove(queue, val, event_hash_bucket(slot->workloop, slot->event.filter, slot->event.ident));
    if (slot->event.filter == EVFILT_MACHPORT)
        mach_hash_remove(queue, val, mach_hash_bucket(slot->event.ident));
    if (slot->workloop) {
        DarwinWorkloop *wl = workloop_find(queue, slot->workloop);
        if (wl && wl->event_count) --wl->event_count;
    }
    *slot = (DarwinWorkqueueEvent){0};
    wq_sync_slot_bits(queue, slot);
    if (queue->free_count < DARWIN_WORKQ_EVENTS_MAX)
        queue->free_slots[queue->free_count++] = idx;
    event_trim_high_water(queue);
}

static DarwinWorkqueueEvent *event_hash_find(DarwinWorkqueue *queue, uint64_t workloop,
                                             int16_t filter, uint64_t ident, uint64_t udata) {
    const size_t mask = DARWIN_WORKQ_HASH_SIZE - 1;
    for (size_t i = event_hash_bucket(workloop, filter, ident); queue->event_hash[i]; i = (i + 1) & mask) {
        DarwinWorkqueueEvent *slot = &queue->events[queue->event_hash[i] - 1];
        if (slot->workloop == workloop && slot->event.filter == filter && slot->event.ident == ident &&
            (!(slot->event.flags & EV_UDATA_SPECIFIC) || slot->event.udata == udata))
            return slot;
    }
    return NULL;
}

static void refresh_process_watch(KernelProcess *process, DarwinWorkqueueEvent *event) {
    if (!event->process_watch) return;
    KernelProcessTable *table = kernel_cred_table(process);
    // Pending local state may need clearing after the interest mask changed.
    if (!event->pending && !kernel_ptable_watch_ready(table, event->process_watch)) return;
    KernelProcessLifecycle pending;
    if (kernel_ptable_process_events(table, process->pid, event->process_watch, &pending)) return;
    event->lifecycle = pending;
    wq_set_pending(&kernel_darwin_state(process)->workqueue, event, pending.events != 0);
    if (pending.ended && !pending.events) {
        kernel_ptable_unwatch(table, process->pid, event->process_watch);
        event_clear_slot(&kernel_darwin_state(process)->workqueue, event);
    }
}

int kernel_darwin_proc_watch(KernelTask *task, uint64_t pid, uint32_t notes, unsigned previous) {
    if (!pid || pid > INT32_MAX) return -LINUX_ESRCH;
    if (notes & ~(NOTE_FORK | NOTE_EXEC | NOTE_EXIT | NOTE_EXITSTATUS)) return -LINUX_EOPNOTSUPP;
    uint32_t interest = (notes & NOTE_FORK ? KERNEL_PROC_FORK : 0) |
                        (notes & NOTE_EXEC ? KERNEL_PROC_EXEC : 0) |
                        (notes & (NOTE_EXIT | NOTE_EXITSTATUS) ? KERNEL_PROC_EXIT : 0);
    const KernelCredentials *cred = notes & NOTE_EXITSTATUS ? kernel_task_cred(task) : NULL;
    return kernel_ptable_watch(kernel_cred_table(task->process), task->process->pid, (int32_t)pid,
                               interest, cred, previous);
}

void kernel_darwin_proc_event(const KernelProcessLifecycle *lifecycle, DarwinKevent *ready) {
    uint32_t notes = ready->fflags;
    ready->fflags = (lifecycle->events & KERNEL_PROC_FORK ? NOTE_FORK : 0) |
                    (lifecycle->events & KERNEL_PROC_EXEC ? NOTE_EXEC : 0);
    ready->data = 0;
    if (lifecycle->ended) {
        ready->flags |= EV_EOF | EV_ONESHOT;
        ready->fflags |= notes & NOTE_EXIT;
        if (notes & NOTE_EXITSTATUS) {
            ready->fflags |= NOTE_EXITSTATUS;
            ready->data = kernel_darwin_wait_status(lifecycle->status);
        }
    }
}

static void arm_timer(DarwinWorkqueueEvent *slot, const DarwinHost *darwin, const DarwinKevent *event) {
    int64_t now_mono = kernel_clock_monotonic_ns();
    if (now_mono <= 0) now_mono = 1;
    uint32_t fflags = event->fflags;
    uint32_t timebase[2] = {1, 1};
    int has_timebase = (darwin->timebase && darwin->absolute_ticks && !darwin->timebase(timebase) && timebase[1]);
    // Without one (a failed call may have written a zero denominator), ticks are nanoseconds.
    if (!has_timebase) timebase[0] = timebase[1] = 1;
    slot->timer_deadline_ns = 0;
    slot->timer_interval_ns = 0;
    slot->pending = 0;

    if (fflags & NOTE_ABSOLUTE) {
        if (fflags & NOTE_MACHTIME) {
            uint64_t target = (uint64_t)event->data;
            uint64_t now_ticks = (uint64_t)now_mono;
            if (has_timebase) {
                if ((fflags & NOTE_MACH_CONTINUOUS_TIME) && darwin->continuous_ticks)
                    now_ticks = darwin->continuous_ticks();
                else
                    now_ticks = darwin->absolute_ticks();
            }
            if (target <= now_ticks) {
                slot->pending = 1;
                return;
            }
            __int128 delta = (__int128)(target - now_ticks) * timebase[0] / timebase[1];
            if (delta > INT64_MAX - now_mono) delta = INT64_MAX - now_mono;
            slot->timer_deadline_ns = now_mono + (int64_t)delta;
        } else {
            if (event->data < 0) return;
            __int128 scale = 1000000;
            if (fflags & NOTE_SECONDS) scale = 1000000000;
            else if (fflags & NOTE_USECONDS) scale = 1000;
            else if (fflags & NOTE_NSECONDS) scale = 1;
            __int128 target_real = (__int128)event->data * scale;
            int64_t now_real = kernel_clock_realtime_ns();
            if (target_real <= now_real) {
                slot->pending = 1;
                return;
            }
            __int128 delta = target_real - now_real;
            if (delta > INT64_MAX - now_mono) delta = INT64_MAX - now_mono;
            slot->timer_deadline_ns = now_mono + (int64_t)delta;
        }
        return;
    }

    if (event->data <= 0) {
        slot->pending = 1;
        return;
    }
    __int128 delta = 0;
    if (fflags & NOTE_MACHTIME) {
        delta = (__int128)event->data * timebase[0] / timebase[1];
    } else {
        __int128 scale = 1000000;
        if (fflags & NOTE_SECONDS) scale = 1000000000;
        else if (fflags & NOTE_USECONDS) scale = 1000;
        else if (fflags & NOTE_NSECONDS) scale = 1;
        delta = (__int128)event->data * scale;
    }
    if (delta <= 0) {
        slot->pending = 1;
        return;
    }
    if (delta > INT64_MAX - now_mono) delta = INT64_MAX - now_mono;
    slot->timer_deadline_ns = now_mono + (int64_t)delta;
    slot->timer_interval_ns = (event->flags & EV_ONESHOT) ? 0 : (int64_t)delta;
}

static void refresh_timer(DarwinWorkqueue *queue, DarwinWorkqueueEvent *event, int64_t now_mono) {
    if (event->event.filter != EVFILT_TIMER || !event->enabled || event->pending) return;
    if (event->timer_deadline_ns > 0 && now_mono >= event->timer_deadline_ns) {
        wq_set_pending(queue, event, 1);
    }
}

static void refresh_fd_watch(KernelProcess *process, DarwinWorkqueueEvent *slot) {
    if ((slot->event.filter != EVFILT_READ && slot->event.filter != EVFILT_WRITE &&
         slot->event.filter != EVFILT_SOCK) ||
        !slot->enabled || slot->pending || !process->files || !process->files->table) return;
    const GuestFdResource *res = guest_fd_get(process->files->table, (int)slot->event.ident);
    if (!res) {
        slot->event.flags |= EV_EOF;
        slot->event.data = 0;
        if (slot->event.filter == EVFILT_SOCK)
            slot->event.fflags |= slot->subscribed_notes & (NOTE_SOCK_DISCONNECTED | NOTE_SOCK_READCLOSED | NOTE_SOCK_WRITECLOSED);
        wq_set_pending(&kernel_darwin_state(process)->workqueue, slot, 1);
        return;
    }
    uint32_t mask = (res->ops && res->ops->poll_mask) ? res->ops->poll_mask(res->metadata) : GUEST_EVENT_IN | GUEST_EVENT_OUT;
    if (slot->event.filter == EVFILT_SOCK) {
        uint32_t fired = 0;
        // Only fire NOTE_CONNECTED when the stream socket has actually completed connect()
        // (brand-new unconnected IPv6 sockets report POLLOUT without HUP/ERR on Darwin hosts).
        if (guest_socket_is_connected(*res))
            fired |= slot->subscribed_notes & NOTE_SOCK_CONNECTED;
        if (mask & GUEST_EVENT_ERR)
            fired |= slot->subscribed_notes & NOTE_SOCK_CONNRESET;
        if ((mask & GUEST_EVENT_HUP) && !(slot->subscribed_notes & NOTE_SOCK_CONNECTED))
            fired |= slot->subscribed_notes & (NOTE_SOCK_DISCONNECTED | NOTE_SOCK_READCLOSED | NOTE_SOCK_WRITECLOSED);
        if (fired) {
            slot->event.fflags |= fired;
            slot->event.data = 0;
            // NOTE_CONNECTED is a one-shot edge transition when connect() completes.
            slot->subscribed_notes &= ~(fired & NOTE_SOCK_CONNECTED);
            if ((mask & GUEST_EVENT_HUP) && !(slot->subscribed_notes & NOTE_SOCK_CONNECTED))
                slot->event.flags |= EV_EOF;
            wq_set_pending(&kernel_darwin_state(process)->workqueue, slot, 1);
        }
        return;
    }
    // On Linux hosts, poll() on a brand-new unconnected SOCK_STREAM socket reports
    // POLLOUT | POLLHUP (which socket_poll_result also promotes to GUEST_EVENT_IN).
    // Darwin kqueue does not fire EVFILT_READ (EV_EOF) or EVFILT_WRITE until connected or error.
    if ((mask & GUEST_EVENT_HUP) && !(mask & GUEST_EVENT_ERR) &&
        guest_socket_resource(*res) && !guest_socket_is_connected(*res)) {
        return;
    }
    int ready = slot->event.filter == EVFILT_READ
                    ? (mask & (GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_ERR)) != 0
                    : (mask & (GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_ERR)) != 0;
    if (ready) {
        slot->event.data = 1;
        if (mask & GUEST_EVENT_HUP) slot->event.flags |= EV_EOF;
        wq_set_pending(&kernel_darwin_state(process)->workqueue, slot, 1);
    }
}

static int64_t next_timer_deadline(const KernelProcess *process, int check_fd) {
    const DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    int64_t earliest = -1;
    if (queue->timer_count) {
        if (queue->earliest_timer_ns == INT64_MAX) {
            earliest = -1;
        } else if (queue->earliest_timer_ns > 0) {
            earliest = queue->earliest_timer_ns;
        } else {
            size_t max_w = (queue->event_high_water + 63) >> 6;
            if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
            for (size_t w = 0; w < max_w; ++w) {
                uint64_t bits = queue->timer_bits[w];
                while (bits) {
                    unsigned bit = (unsigned)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    const DarwinWorkqueueEvent *event = &queue->events[(w << 6) | bit];
                    if (event->event.filter != EVFILT_TIMER || !event->enabled || event->pending) continue;
                    if (event->timer_deadline_ns > 0 && (earliest < 0 || event->timer_deadline_ns < earliest))
                        earliest = event->timer_deadline_ns;
                }
            }
        }
    }
    if (check_fd && queue->fd_watch_count) {
        int64_t poll_at = kernel_clock_monotonic_ns() + 20000000LL; // 20ms FD readiness poll (timer_waiter only)
        if (earliest < 0 || poll_at < earliest) earliest = poll_at;
    }
    return earliest;
}

static void ensure_timer_waiter_deadline(KernelProcess *process, int64_t wanted_deadline) {
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    if (wanted_deadline <= 0 || !queue->idle) return;
    if (queue->timer_waiter) {
        if (queue->timer_waiter_deadline > 0 && queue->timer_waiter_deadline <= wanted_deadline)
            return;
        if (!queue->timer_waiter->woken) {
            queue->timer_waiter->woken = 1;
            kernel_blocker_signal(&queue->timer_waiter->blocker, 0);
        }
        return;
    }
    if (!queue->idle->woken) {
        queue->idle->woken = 1;
        kernel_blocker_signal(&queue->idle->blocker, 0);
    }
}

static int is_event_manager_event(const DarwinKevent *ev, uint64_t workloop) {
    if (workloop) return 0;
    if (ev->qos & PTHREAD_PRIORITY_EVENT_MANAGER_FLAG) return 1;
    return ev->filter == EVFILT_TIMER && !ev->qos;
}

static uint32_t thread_name(const KernelTask *task) {
    return kernel_darwin_thread(task)->self_port ? kernel_darwin_thread(task)->self_port : DARWIN_THREAD_SELF;
}

static void workloop_gc(KernelProcess *process) {
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    for (size_t i = 0; i < queue->workloop_high; ++i) {
        DarwinWorkloop *wl = &queue->workloops[i];
        if (!wl->id || wl->spawning || wl->event_count) continue;
        int in_use = 0;
        for (KernelTask *t = process->tasks; t; t = t->next_task)
            if (kernel_darwin_thread(t)->workloop == wl->id) { in_use = 1; break; }
        if (!in_use) workloop_clear(queue, wl);
    }
}

static void workloop_gc_one(KernelProcess *process, uint64_t id) {
    if (!id) return;
    DarwinWorkloop *wl = workloop_find(&kernel_darwin_state(process)->workqueue, id);
    if (!wl || wl->spawning || wl->event_count) return;
    for (KernelTask *t = process->tasks; t; t = t->next_task)
        if (kernel_darwin_thread(t)->workloop == id) return;
    workloop_clear(&kernel_darwin_state(process)->workqueue, wl);
}

static DarwinWorkloop *workloop_get(KernelProcess *process, uint64_t id) {
    if (!id) return NULL;
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    DarwinWorkloop *existing = workloop_find(queue, id);
    if (existing) return existing;
    if (!queue->workloop_free_head && queue->workloop_high >= DARWIN_WORKQ_WORKLOOPS_MAX)
        workloop_gc(process);
    size_t slot;
    if (queue->workloop_free_head) {
        slot = (size_t)(queue->workloop_free_head - 1u);
        queue->workloop_free_head = queue->workloops[slot].hash_next;
    } else if (queue->workloop_high < DARWIN_WORKQ_WORKLOOPS_MAX) {
        slot = queue->workloop_high++;
    } else {
        return NULL;
    }
    DarwinWorkloop *wl = &queue->workloops[slot];
    size_t b = workloop_bucket(id);
    *wl = (DarwinWorkloop){.id = id, .hash_next = queue->workloop_head[b]};
    queue->workloop_head[b] = (uint16_t)(slot + 1u);
    return wl;
}

static int workloop_is_busy(KernelProcess *process, uint64_t id) {
    if (!id) return 0;
    for (KernelTask *thread = process->tasks; thread; thread = thread->next_task)
        if (kernel_darwin_thread(thread)->workloop == id) return 1;
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    DarwinWorkloop *wl = workloop_find(queue, id);
    if (wl && wl->spawning) return 1;
    // Respect an active NOTE_WL_SYNC_WAIT synchronous owner (woken/returned, sync_waiter == NULL).
    if (queue->sync_wait_count) {
        size_t max_w = (queue->event_high_water + 63) >> 6;
        if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
        for (size_t w = 0; w < max_w; ++w) {
            uint64_t bits = queue->sync_wait_bits[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                const DarwinWorkqueueEvent *ev = &queue->events[(w << 6) | bit];
                if (ev->workloop == id && ev->event.filter == EVFILT_WORKLOOP &&
                    (ev->event.fflags & NOTE_WL_COMMANDS) == NOTE_WL_SYNC_WAIT && !ev->sync_waiter)
                    return 1;
            }
        }
    }
    return 0;
}

static void workloop_unsuppress(KernelProcess *process, uint64_t workloop) {
    if (!workloop) return;
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    if (queue->suppressed_count) {
        size_t max_w = (queue->event_high_water + 63) >> 6;
        if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
        for (size_t w = 0; w < max_w; ++w) {
            uint64_t bits = queue->suppressed_bits[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                DarwinWorkqueueEvent *slot = &queue->events[(w << 6) | bit];
                if (slot->workloop != workloop) continue;
                if ((slot->event.flags & EV_ONESHOT) || slot->vanished) {
                    if (slot->process_watch)
                        kernel_ptable_unwatch(kernel_cred_table(process), process->pid, slot->process_watch);
                    event_clear_slot(queue, slot);
                } else {
                    wq_set_suppressed(queue, slot, 0);
                }
            }
        }
    }
    workloop_gc_one(process, workloop);
}

static DarwinWorkqueueEvent *pending_event(KernelTask *task) {
    KernelProcess *process = task->process;
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    if (atomic_load_explicit(&queue->signal_pending_bits, memory_order_acquire))
        kernel_darwin_workqueue_flush_signals(process);
    size_t max_w = (queue->event_high_water + 63) >> 6;
    if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
    if (queue->proc_watch_count) {
        DarwinAbiState *state = kernel_darwin_state(process);
        KernelProcessTable *ptable = kernel_cred_table(process);
        uint64_t pw_seq = ptable && ptable->records ? kernel_ptable_watch_seq(ptable) + 1 : 0;
        if (!pw_seq || pw_seq != state->last_proc_watch_seq) {
            for (size_t w = 0; w < max_w; ++w) {
                uint64_t bits = queue->proc_watch_bits[w];
                while (bits) {
                    unsigned bit = (unsigned)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    refresh_process_watch(process, &queue->events[(w << 6) | bit]);
                }
            }
            if (pw_seq) state->last_proc_watch_seq = pw_seq;
        }
    }
    if (queue->timer_count && queue->earliest_timer_ns != INT64_MAX) {
        int64_t now_mono = kernel_clock_monotonic_ns();
        if (queue->earliest_timer_ns <= 0 || now_mono >= queue->earliest_timer_ns) {
            int64_t earliest = -1;
            for (size_t w = 0; w < max_w; ++w) {
                uint64_t bits = queue->timer_bits[w];
                while (bits) {
                    unsigned bit = (unsigned)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    DarwinWorkqueueEvent *tev = &queue->events[(w << 6) | bit];
                    refresh_timer(queue, tev, now_mono);
                    if (tev->enabled && !tev->pending && tev->timer_deadline_ns > 0 &&
                        (earliest < 0 || tev->timer_deadline_ns < earliest))
                        earliest = tev->timer_deadline_ns;
                }
            }
            queue->earliest_timer_ns = (earliest > 0) ? earliest : INT64_MAX;
        }
    }
    if (queue->fd_watch_count) {
        for (size_t w = 0; w < max_w; ++w) {
            uint64_t bits = queue->fd_watch_bits[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                refresh_fd_watch(process, &queue->events[(w << 6) | bit]);
            }
        }
    }
    if (!queue->pending_count) return NULL;
    int mgr_busy = queue->event_manager_dispatching > 0;
    for (KernelTask *thread = process->tasks; !mgr_busy && thread; thread = thread->next_task)
        if (kernel_darwin_thread(thread)->event_manager) { mgr_busy = 1; break; }
    for (size_t w = 0; w < max_w; ++w) {
        uint64_t bits = queue->pending_bits[w];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            DarwinWorkqueueEvent *ev = &queue->events[(w << 6) | bit];
            if (!ev->enabled || !ev->pending || ev->dispatching || ev->suppressed) continue;
            if (ev->event.filter == EVFILT_MACHPORT) {
                if (!kernel_darwin_machport_has_messages(kernel_darwin_state(process), (uint32_t)ev->event.ident)) {
                    wq_set_pending(queue, ev, 0);
                    continue;
                }
            }
            uint64_t workloop = ev->workloop;
            if (mgr_busy && is_event_manager_event(&ev->event, workloop)) continue;
            if (workloop_is_busy(process, workloop)) continue;
            if (ev->event.filter == EVFILT_WORKLOOP && ev->event.ext[1]) {
                const uint64_t enqueued = 1, role = UINT64_C(3) << 37, owner = UINT64_C(0xfffffffc);
                uint64_t guard = ev->event.ext[2] & (enqueued | role);
                uint64_t current;
                if (guard && !workqueue_copy_in(task, ev->event.ext[1], &current, sizeof(current))) {
                    // The enqueue bit or queue role changed since registration. QoS and
                    // waiter bits may change without invalidating the request.
                    if ((current ^ ev->event.ext[3]) & guard) {
                        wq_set_pending(queue, ev, 0);
                        continue;
                    }
                    // A synchronous drainer need not be a bound workqueue thread. Leave
                    // its request pending until the owner releases or deletes it.
                    if ((guard & current & enqueued) && (current & owner)) continue;
                }
            }
            return ev;
        }
    }
    return NULL;
}

static void receive_event(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                          DarwinKevent *event, uint64_t data, uint32_t capacity) {
    if (!(event->fflags & 2)) {
        // A readiness event carries the ready member receiver name in data, with no receive status.
        event->fflags = 0;
        event->data = port ? (int64_t)port->name : (int64_t)event->ident;
        return;
    }
    uint32_t options = event->fflags, size = 0;
    uint64_t orig_ext0 = event->ext[0];
    if (!orig_ext0) {
        event->ext[0] = data;
        event->ext[1] = capacity;
    }
    event->fflags = port ? (uint32_t)kernel_darwin_receive_message(task, darwin, port, event->ext[0],
                                                                 (uint32_t)event->ext[1], options, &size) : 0x10004002;
    if (event->fflags && !orig_ext0) event->ext[0] = 0;
    event->ext[1] = size;
    event->ext[3] = 0;
    event->data = event->fflags == 0x10004004 && (options & 8) ? (port ? (int64_t)port->name : (int64_t)event->ident) : 0;
}

static int workqueue_entry(KernelTask *task, const DarwinHost *darwin,
                           const DarwinWorkqueue *queue, DarwinAbiThread *thread,
                           uint32_t job, unsigned reused, const DarwinWorkqueueEvent *event, DarwinThreadStart *start) {
    if (task->record.log)
        record_ipc(task, REC_WORKQUEUE, thread->self_port, 0, 0, 0, 0, job, (int)reused, 0);
    *start = (DarwinThreadStart){
        .pc = queue->workqueue_entry, .sp = thread->pthread, .tls = thread->pthread + queue->registration.tsd_offset,
        .registers = {thread->pthread, thread->self_port, thread->stack_bottom, 0,
                      job | WORKQ_THREAD_PRIORITY_QOS | WORKQ_THREAD_NEW_SPI | WORKQ_THREAD_TSD_BASE_SET | reused, 0},
    };
    if (!event) {
        thread->event_manager = 0;
        return 0;
    }
    DarwinKevent ready = event->event;
    if (ready.filter == EVFILT_PROC) kernel_darwin_proc_event(&event->lifecycle, &ready);
    if (ready.filter == EVFILT_TIMER) {
        ready.data = 1;
    }
    // libdispatch reuses this array to return up to WORKQ_MAX_EVENTS changes, even
    // when the kernel initially delivers a single event.
    const uint64_t address = (thread->pthread - WORKQ_MAX_EVENTS * sizeof(ready)) & ~UINT64_C(15);
    uint64_t stack = address;
    if (event->workloop) {
        if (workqueue_copy_out(task, address - sizeof(event->workloop), &event->workloop, sizeof(event->workloop)))
            return -LINUX_EFAULT;
        stack -= 16;
        start->registers[4] |= WORKQ_THREAD_WORKLOOP;
    }
    thread->workloop = event->workloop;
    thread->event_manager = is_event_manager_event(&ready, event->workloop);
    if (ready.filter == EVFILT_MACHPORT) {
        DarwinPort *ready_port = kernel_darwin_machport_ready(kernel_darwin_state(task->process), (uint32_t)ready.ident);
        uint32_t capacity = 0;
        if ((ready.fflags & 2) && !ready.ext[0]) {
            uint32_t msg_size = kernel_darwin_peek_message_size(ready_port, ready.fflags);
            if (msg_size && msg_size <= 32 * 1024) {
                uint64_t top = stack;
                stack = (top - msg_size) & ~UINT64_C(15);
                capacity = (uint32_t)(top - stack);
            }
        }
        receive_event(task, darwin, ready_port, &ready, stack, capacity);
    }
    int result = workqueue_copy_out(task, address, &ready, sizeof(ready));
    if (result) {
        thread->workloop = 0;
        thread->event_manager = 0;
        return result;
    }
    start->sp = stack;
    start->registers[3] = address;
    start->registers[4] |= WORKQ_THREAD_KEVENT;
    if (thread->event_manager)
        start->registers[4] |= WORKQ_THREAD_EVENT_MANAGER;
    start->registers[5] = 1;
    return 0;
}

static void darwin_wq_stats_note(KernelProcess *process, const DarwinWorkqueueEvent *event) {
    int64_t period = linux_syscall_stats_period();
    if (!period || !process || !event) return;
    enum { WQSTATS_SLOTS = 24 };
    typedef struct {
        int16_t filter;
        uint16_t flags;
        uint64_t ident;
        uint32_t count;
    } WqStatEntry;
    typedef struct {
        int32_t pid;
        int64_t since;
        uint64_t total;
        WqStatEntry e[WQSTATS_SLOTS];
        unsigned used;
    } WqStats;
    static _Thread_local WqStats s;
    int32_t pid = process->pid;
    int64_t now = kernel_clock_monotonic_ns();
    if (s.pid != pid || !s.since) {
        memset(&s, 0, sizeof(s));
        s.pid = pid;
        s.since = now;
    }
    int16_t filter = event->event.filter;
    uint16_t flags = event->event.flags;
    uint64_t ident = event->event.ident;
    unsigned slot = s.used;
    for (unsigned i = 0; i < s.used; ++i) {
        if (s.e[i].filter == filter && s.e[i].ident == ident) { slot = i; break; }
    }
    if (slot == s.used) {
        if (s.used < WQSTATS_SLOTS) {
            s.e[slot] = (WqStatEntry){.filter = filter, .flags = flags, .ident = ident, .count = 0};
            ++s.used;
        } else {
            slot = WQSTATS_SLOTS - 1;
        }
    }
    ++s.e[slot].count;
    ++s.total;
    if (now - s.since < period) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "darwin-wq: pid %d in %.2fs (%llu events):",
                     pid, (double)(now - s.since) / 1e9, (unsigned long long)s.total);
    unsigned shown[6];
    for (unsigned k = 0; k < 6 && k < s.used; ++k) {
        unsigned best = s.used;
        for (unsigned i = 0; i < s.used; ++i) {
            int taken = 0;
            for (unsigned j = 0; j < k; ++j) taken |= shown[j] == i;
            if (!taken && (best == s.used || s.e[i].count > s.e[best].count)) best = i;
        }
        if (best == s.used) break;
        shown[k] = best;
        if (n > 0 && (size_t)n < sizeof(line))
            n += snprintf(line + n, sizeof(line) - (size_t)n, " f=%d/id=0x%llx/fl=0x%x(%u)",
                          (int)s.e[best].filter, (unsigned long long)s.e[best].ident,
                          (unsigned)s.e[best].flags, s.e[best].count);
    }
    if (n > 0) {
        if ((size_t)n >= sizeof(line) - 1) n = (int)sizeof(line) - 2;
        line[n] = '\n';
        line[n + 1] = 0;
        fputs(line, stderr);
    }
    memset(&s, 0, sizeof(s));
    s.pid = pid;
    s.since = now;
}

static void consume_event(KernelProcess *process, DarwinWorkqueueEvent *event) {
    if (linux_syscall_stats_period()) darwin_wq_stats_note(process, event);
    if (event->process_watch) {
        KernelProcessTable *table = kernel_cred_table(process);
        if (event->lifecycle.ended || (event->event.flags & EV_ONESHOT)) {
            kernel_ptable_unwatch(table, process->pid, event->process_watch);
            event_clear_slot(&kernel_darwin_state(process)->workqueue, event);
            return;
        }
        kernel_ptable_ack_process_events(table, process->pid, event->process_watch, event->lifecycle.revision);
        wq_set_pending(&kernel_darwin_state(process)->workqueue, event, 0);
    }
    if (event->event.flags & EV_ONESHOT) {
        if (event->workloop) {
            event->enabled = 0;
            event->suppressed = 1;
            wq_set_pending(&kernel_darwin_state(process)->workqueue, event, 0);
            wq_sync_slot_bits(&kernel_darwin_state(process)->workqueue, event);
        } else {
            event_clear_slot(&kernel_darwin_state(process)->workqueue, event);
        }
    } else {
        if (event->workloop) wq_set_suppressed(&kernel_darwin_state(process)->workqueue, event, 1);
        // FD readiness is a sample. Recheck it after delivery, including when
        // EV_DISPATCH is re-enabled after the handler drained the descriptor.
        if ((event->event.flags & EV_CLEAR) || event->event.filter == EVFILT_MEMORYSTATUS ||
            event->event.filter == EVFILT_READ || event->event.filter == EVFILT_WRITE ||
            event->event.filter == EVFILT_SOCK || event->event.filter == EVFILT_WORKLOOP)
            wq_set_pending(&kernel_darwin_state(process)->workqueue, event, 0);
        if (event->event.filter == EVFILT_MEMORYSTATUS || event->event.filter == EVFILT_SOCK ||
            event->event.filter == EVFILT_VNODE)
            event->event.fflags = 0;
        if (event->event.filter == EVFILT_SIGNAL) event->event.data = 0;
        if (event->event.filter == EVFILT_MACHPORT) {
            wq_set_pending(&kernel_darwin_state(process)->workqueue, event,
                           kernel_darwin_machport_has_messages(kernel_darwin_state(process), (uint32_t)event->event.ident));
        }
        if (event->event.filter == EVFILT_TIMER) {
            if (event->timer_interval_ns > 0) {
                int64_t now_mono = kernel_clock_monotonic_ns();
                int64_t next = event->timer_deadline_ns + event->timer_interval_ns;
                if (next <= now_mono) next = now_mono + event->timer_interval_ns;
                event->timer_deadline_ns = next;
            } else {
                event->timer_deadline_ns = 0;
            }
        }
        if (event->event.flags & EV_DISPATCH) event->enabled = 0;
        wq_sync_slot_bits(&kernel_darwin_state(process)->workqueue, event);
    }
}

static int spawn_worker(KernelTask *parent, const DarwinHost *darwin, uint32_t job,
                        const DarwinWorkqueueEvent *event) {
    if (atomic_load_explicit(&parent->process->freezing, memory_order_acquire)) return -LINUX_EAGAIN;
    DarwinAbiState *state = kernel_darwin_state(parent->process);
    DarwinWorkqueue *queue = &state->workqueue;
    const int16_t saved_filter = event ? event->event.filter : 0;
    const uint64_t saved_ident = event ? event->event.ident : 0;
    const uint64_t saved_workloop = event ? event->workloop : 0;
    ++queue->workers;
    const uint64_t page = parent->process->memory->page_size;
    const uint64_t stack_tail = (PTHREAD_OFFSET + queue->pthread_size + page - 1) & ~(page - 1);
    const uint64_t size = page + WORKQ_STACK + stack_tail;
    GuestSyscall map = {.number = 222, .args = {0, size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t base = kernel_darwin_linux_syscall(parent, &map).value;
    if (base < 0) {
        --queue->workers;
        return (int)base;
    }
    GuestSyscall guard = {.number = 226, .args = {(uint64_t)base, page, 0}};
    int result = (int)kernel_darwin_linux_syscall(parent, &guard).value;
    if (!result && atomic_load_explicit(&parent->process->freezing, memory_order_acquire))
        result = -LINUX_EAGAIN;
    // mmap/mprotect release abi_lock; if EV_DELETE cleared or replaced this event concurrently,
    // abort the spawn rather than delivering a zeroed/stale kevent (which faults in _dispatch_kevent_merge).
    if (!result && event && (!event->dispatching || !event->enabled || event->event.filter != saved_filter ||
                             event->event.ident != saved_ident || event->workloop != saved_workloop))
        result = -LINUX_ENOENT;
    if (!result && event && saved_filter == EVFILT_MACHPORT) {
        if (!kernel_darwin_machport_has_messages(state, (uint32_t)saved_ident)) result = -LINUX_ENOENT;
    }
    DarwinAbiThread thread = {
        .stack_bottom = (uint64_t)base + page, .pthread = (uint64_t)base + page + WORKQ_STACK + PTHREAD_OFFSET,
    };
    if (!result) {
        thread.self_port = kernel_darwin_thread_port(state);
        if (!thread.self_port) result = -LINUX_ENOMEM;
        else {
            DarwinThreadStart start;
            result = workqueue_entry(parent, darwin, queue, &thread, job, 0, event, &start);
            if (!result) {
                // Ensure newly spawned workqueue workers inherit the process's real credentials
                // even when spawn_worker is driven by a synthetic relay/holder KernelTask.
                KernelTask *cred_parent = parent;
                if (!cred_parent->has_cred) {
                    for (KernelTask *t = parent->process->tasks; t; t = t->next_task) {
                        if (t->has_cred) { cred_parent = t; break; }
                    }
                }
                result = darwin->thread_start(cred_parent, &start, &thread);
            }
        }
    }
    if (result) {
        kernel_darwin_discard_thread_port(state, thread.self_port);
        GuestSyscall unmap = {.number = 215, .args = {(uint64_t)base, size}};
        kernel_darwin_linux_syscall(parent, &unmap);
        --queue->workers;
    }
    return result;
}

static int64_t request_workers(KernelTask *task, const DarwinHost *darwin,
                               const uint64_t args[6]) {
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    uint32_t priority = (uint32_t)args[3];
    unsigned qos = priority_qos(priority);
    if (!queue->opened || !darwin->thread_start || !qos || !args[2] || args[2] > UINT16_MAX)
        return -LINUX_EINVAL;
    unsigned pool = priority & PRIORITY_OVERCOMMIT ? DARWIN_WORKQ_OVERCOMMIT : DARWIN_WORKQ_NORMAL;
    if (args[0] == WORKQ_REQUEST_COOPERATIVE) {
        if (args[2] != 1) return -LINUX_ENOTSUP;
        if (pool == DARWIN_WORKQ_OVERCOMMIT) return -LINUX_EINVAL;
        pool = DARWIN_WORKQ_COOPERATIVE;
    }
    uint32_t *pending = &queue->pending[pool][qos];
    uint32_t count = (uint32_t)args[2];
    if (count > UINT32_MAX - *pending) return -LINUX_EAGAIN;

    unsigned woken = 0;
    while (woken < count && wake_idle_worker(queue)) ++woken;
    *pending += woken;

    unsigned start = count - woken;
    while (start && queue->workers < WORKQ_WORKERS_MAX) {
        uint32_t flags = qos | pool_flags[pool];
        // Do not place spawned jobs in *pending before spawn_worker(): spawn_worker()
        // releases abi_lock around mmap/mprotect, and a returning worker calling take_job()
        // would steal the pending slot while spawn_worker() still launches a second thread,
        // double-delivering a worker and driving libdispatch's dgq_pending negative (-1).
        int error = spawn_worker(task, darwin, flags, NULL);
        if (error) {
            if (queue->workers) break;
            return error;
        }
        --start;
    }
    if (start) {
        if (start > UINT32_MAX - *pending) return -LINUX_EAGAIN;
        *pending += start;
        while (start && wake_idle_worker(queue)) --start;
    }
    return 0;
}

static int dispatch_pending_event_from(KernelTask *task, const DarwinHost *darwin, DarwinWorkqueueEvent *first);
static int dispatch_pending_event(KernelTask *task, const DarwinHost *darwin);

static uint64_t total_pending_jobs(const DarwinWorkqueue *queue) {
    uint64_t total = 0;
    for (unsigned o = 0; o < DARWIN_WORKQ_POOLS; ++o)
        for (unsigned q = 1; q <= 6; ++q)
            total += queue->pending[o][q];
    return total;
}

static void dispatch_pending_jobs(KernelTask *task, const DarwinHost *darwin) {
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    uint64_t need = total_pending_jobs(queue);
    uint64_t already = count_woken_idle_workers(queue);
    if (need <= already) return;
    need -= already;
    while (need && wake_idle_worker(queue)) --need;
    while (need && queue->opened && darwin->thread_start && queue->workers < WORKQ_WORKERS_MAX) {
        uint32_t job = take_job(queue);
        if (!job) return;
        if (spawn_worker(task, darwin, job, NULL)) {
            unsigned pool = DARWIN_WORKQ_NORMAL;
            if (job & WORKQ_THREAD_OVERCOMMIT) pool = DARWIN_WORKQ_OVERCOMMIT;
            else if (job & WORKQ_THREAD_COOPERATIVE) pool = DARWIN_WORKQ_COOPERATIVE;
            unsigned qos = job & 7;
            if (qos >= 1 && qos <= 6) ++queue->pending[pool][qos];
            return;
        }
        --need;
    }
}

static int64_t return_worker(KernelTask *task, const DarwinHost *darwin,
                             DarwinThreadStart *continuation) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    if (!thread->stack_bottom || !darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EINVAL;

    uint64_t prev_workloop = thread->workloop;
    if (prev_workloop) workloop_unsuppress(task->process, prev_workloop);
    thread->workloop = 0;
    thread->event_manager = 0;
    DarwinWorkqueueEvent *event = pending_event(task);
    uint32_t job = event ? 4 : take_job(queue);
    if (!job) {
        DarwinWorkqueueWait wait = {.next = queue->idle};
        kernel_blocker_init(&wait.blocker);
        queue->idle = &wait;
        int frozen_out = 0;
        do {
            wait.woken = 0;
            kernel_blocker_reset(&wait.blocker);
            if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) || task->exiting) {
                frozen_out = 1;
                break;
            }
            int64_t deadline = -1;
            if (!queue->timer_waiter || queue->timer_waiter == &wait) {
                deadline = next_timer_deadline(task->process, 1);
                if (deadline > 0) {
                    // Never busy-spin on an already-expired timer whose workloop/manager is busy.
                    int64_t min_dl = kernel_clock_monotonic_ns() + 1000000LL;
                    if (deadline < min_dl) deadline = min_dl;
                    queue->timer_waiter = &wait;
                    queue->timer_waiter_deadline = deadline;
                } else if (queue->timer_waiter == &wait) {
                    queue->timer_waiter = NULL;
                    queue->timer_waiter_deadline = -1;
                }
            }
            kernel_darwin_wait_unlock(task, darwin);
            // WORKQ_RETURN has no EINTR return. A pending signal would otherwise
            // send every idle worker around the ABI lock until another thread drains it.
            kernel_blocker_wait_control(&wait.blocker, deadline);
            kernel_darwin_wait_lock(task, darwin);
            wait.woken = 1;
            if (queue->timer_waiter == &wait) queue->timer_waiter_deadline = -1;
            if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) || task->exiting) {
                frozen_out = 1;
                break;
            }
            kernel_darwin_poll_mach(task, darwin);
            event = pending_event(task);
            job = event ? 4 : take_job(queue);
        } while (!job);
        DarwinWorkqueueWait **entry = &queue->idle;
        // Process teardown can reset the whole ABI state while this worker
        // sleeps. A detached waiter must not splice its old list back in.
        while (*entry && *entry != &wait) entry = &(*entry)->next;
        if (!*entry) {
            kernel_blocker_destroy(&wait.blocker);
            return -LINUX_ERESTARTNOINTR;
        }
        *entry = wait.next;
        kernel_blocker_destroy(&wait.blocker);
        // If we were the sole timer/FD polling worker and another idle worker remains,
        // hand off polling to it so timers/FDs are not orphaned with deadline == -1.
        if (queue->timer_waiter == &wait) {
            queue->timer_waiter = NULL;
            queue->timer_waiter_deadline = -1;
            if (queue->idle)
                ensure_timer_waiter_deadline(task->process, next_timer_deadline(task->process, 1));
        }
        if (frozen_out) return -LINUX_ERESTARTNOINTR;
    }
    thread->voucher = 0;
    int is_mgr = event && is_event_manager_event(&event->event, event->workloop);
    int16_t saved_filter = event ? event->event.filter : 0;
    uint64_t saved_ident = event ? event->event.ident : 0;
    uint64_t saved_workloop = event ? event->workloop : 0;
    if (event) {
        event->dispatching = 1;
        if (is_mgr) ++queue->event_manager_dispatching;
    }
    int result = workqueue_entry(task, darwin, queue, thread, job, WORKQ_THREAD_REUSE, event, continuation);
    if (event && event->event.filter == saved_filter && event->workloop == saved_workloop &&
        event->event.ident == saved_ident) {
        if (event->dispatching && is_mgr && queue->event_manager_dispatching)
            --queue->event_manager_dispatching;
        event->dispatching = 0;
        if (!result) consume_event(task->process, event);
    }
    if (result) {
        continuation->pc = 0;
    } else {
        DarwinWorkqueueEvent *next_ev = pending_event(task);
        if (next_ev) (void)dispatch_pending_event_from(task, darwin, next_ev);
        if (total_pending_jobs(queue)) dispatch_pending_jobs(task, darwin);
    }
    return result;
}

static int change_sync_waiter(KernelTask *task, const DarwinHost *darwin, uint64_t workloop,
                              const DarwinKevent *event, DarwinWorkqueueEvent *slot, DarwinWorkqueueEvent *empty) {
    if (event->flags & EV_DELETE) {
        if (!slot) return -LINUX_ENOENT;
        if (slot->sync_waiter) kernel_blocker_signal(slot->sync_waiter, 0);
        event_clear_slot(&kernel_darwin_state(task->process)->workqueue, slot);
        workloop_gc_one(task->process, workloop);
        return 0;
    }
    if ((event->flags & (EV_ADD | EV_DISABLE)) != (EV_ADD | EV_DISABLE)) return -LINUX_EINVAL;
    int wait = (event->fflags & NOTE_WL_COMMANDS) == NOTE_WL_SYNC_WAIT;
    if (wait && event->ident != thread_name(task)) return -LINUX_EINVAL;
    if (!slot) {
        if (!empty) return -LINUX_ENOSPC;
        slot = empty;
        *slot = (DarwinWorkqueueEvent){.event = *event, .workloop = workloop};
        if (workloop) (void)workloop_get(task->process, workloop);
        event_index_add(&kernel_darwin_state(task->process)->workqueue, slot, 1);
    }
    if (!wait) {
        slot->event.fflags |= NOTE_WL_SYNC_WAKE;
        wq_sync_slot_bits(&kernel_darwin_state(task->process)->workqueue, slot);
        if (slot->sync_waiter) kernel_blocker_signal(slot->sync_waiter, 0);
        return 0;
    }
    if (slot->event.fflags & NOTE_WL_SYNC_WAKE) return 0;
    if (slot->sync_waiter || !darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EOPNOTSUPP;
    int result = 0;
    DarwinWorkqueueEvent *ev = pending_event(task);
    if (ev) {
        result = dispatch_pending_event_from(task, darwin, ev);
        if (result) return result;
    }
    // dispatch_pending_event -> spawn_worker releases abi_lock around mmap/mprotect.
    // Re-check whether a concurrent NOTE_WL_SYNC_WAKE or EV_DELETE already completed this wait.
    if (slot->event.filter != EVFILT_WORKLOOP || slot->workloop != workloop || slot->event.ident != event->ident ||
        (slot->event.fflags & NOTE_WL_SYNC_WAKE))
        return 0;
    if (slot->sync_waiter) return -LINUX_EOPNOTSUPP;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    slot->sync_waiter = &blocker;
    kernel_darwin_wait_unlock(task, darwin);
    result = kernel_blocker_wait_interruptible(&blocker, -1);
    kernel_darwin_wait_lock(task, darwin);
    if (slot->sync_waiter == &blocker) slot->sync_waiter = NULL;
    kernel_blocker_destroy(&blocker);
    return result;
}

// Classify the first inaccessible byte under the same lock as the read.
// By the time the guest reports an error its mappings may have changed.
static int read_guard(KernelTask *task, uint64_t address, uint64_t *value, DarwinGuardFault *fault) {
    const GuestMemory *memory = task->process->memory;
    unsigned held = task->locks_held;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    size_t n = guest_memory_prefix(memory, (GuestAddress){address}, sizeof(*value), GUEST_READ);
    if (n == sizeof(*value)) {
        guest_memory_read(memory, address, value, sizeof(*value));
    } else {
        uint64_t at = address + n;
        size_t index = 0;
        int mapped = at - memory->stack.start.value < memory->stack.size ||
                     guest_memory_region_near(memory, at, &index);
        *fault = (DarwinGuardFault){.failed = 1, .readable = (uint8_t)n, .mapped = mapped};
    }
    kernel_lock_narrow(task, held);
    return n == sizeof(*value) ? 0 : -LINUX_EFAULT;
}

static int change_sync_ipc(KernelTask *task, uint64_t workloop, DarwinKevent *event, DarwinGuardFault *fault) {
    if (!workloop) return -LINUX_EOPNOTSUPP;
    if ((event->flags & EV_DELETE) || !(event->flags & EV_ADD)) return -LINUX_ENOENT;
    if (!(event->flags & EV_DISABLE) || (event->fflags & (NOTE_WL_UPDATE_QOS | NOTE_WL_DISCOVER_OWNER)))
        return -LINUX_EINVAL;
    if (event->ext[1]) {
        uint64_t value;
        if (read_guard(task, event->ext[1], &value, fault)) return -LINUX_EFAULT;
        uint64_t expected = event->ext[3];
        event->ext[3] = value;
        if ((value ^ expected) & event->ext[2])
            return event->fflags & NOTE_WL_IGNORE_ESTALE ? 0 : -LINUX_ESTALE;
    }
    // A sync IPC knote can extend an existing priority-inheritance chain only.
    // VMIA's Mach transport does not establish such chains yet.
    return -LINUX_ENOENT;
}

static int workqueue_event_change(KernelTask *task, const DarwinHost *darwin,
                                  uint64_t workloop, DarwinKevent *change, DarwinGuardFault *fault) {
    DarwinKevent event = *change;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinWorkqueue *queue = &state->workqueue;
    const DarwinPort *port = NULL;
    int sync = 0;
    if (event.filter == EVFILT_WORKLOOP) {
        uint32_t command = event.fflags & NOTE_WL_COMMANDS;
        if (command == NOTE_WL_SYNC_IPC) return change_sync_ipc(task, workloop, change, fault);
        sync = command == NOTE_WL_SYNC_WAIT || command == NOTE_WL_SYNC_WAKE;
        if (!workloop || (sync ? !event.ident || event.ident == workloop || event.ident > UINT32_MAX :
                                   event.ident != workloop || command != NOTE_WL_REQUEST))
            return -LINUX_EOPNOTSUPP;
        if (event.ext[1]) {
            DarwinWorkloop *wl = workloop_get(task->process, workloop);
            if (wl) wl->dq_addr = event.ext[1];
            uint64_t current;
            if (read_guard(task, event.ext[1], &current, fault)) return -LINUX_EFAULT;
            change->ext[3] = current;
            if (((current ^ event.ext[3]) & event.ext[2]) != 0) {
                return (event.fflags & NOTE_WL_IGNORE_ESTALE) ? 0 : -LINUX_ESTALE;
            }
        }
        event.flags |= EV_CLEAR;
    } else if (event.filter == EVFILT_MACHPORT) {
        if (event.ident > UINT32_MAX) return -LINUX_ENOENT;
        port = kernel_darwin_machport_target(state, (uint32_t)event.ident);
        if (!port && !(event.flags & EV_DELETE)) return -LINUX_ENOENT;
    } else if (event.filter == EVFILT_PROC) {
        if (!event.ident || event.ident > INT32_MAX) return -LINUX_ESRCH;
        if (event.fflags & ~(NOTE_FORK | NOTE_EXEC | NOTE_EXIT | NOTE_EXITSTATUS)) return -LINUX_EOPNOTSUPP;
        event.flags |= EV_CLEAR;
    } else if (event.filter == EVFILT_TIMER) {
        event.flags |= EV_CLEAR;
    } else if (event.filter == EVFILT_SIGNAL) {
        if (event.ident < 1 || event.ident > 31) return -LINUX_EINVAL;
        event.flags |= EV_CLEAR;
    } else if (event.filter == EVFILT_VNODE) {
        if (event.ident > INT32_MAX) return -LINUX_EBADF;
        if (!(event.flags & EV_DELETE) &&
            (!task->process->files || !task->process->files->table ||
             !guest_fd_get(task->process->files->table, (int)event.ident)))
            return -LINUX_EBADF;
        event.flags |= EV_CLEAR;
    } else if (event.filter == EVFILT_READ || event.filter == EVFILT_WRITE || event.filter == EVFILT_SOCK) {
        if (event.ident > INT32_MAX) return -LINUX_EBADF;
        if (!(event.flags & EV_DELETE) &&
            (!task->process->files || !task->process->files->table ||
             !guest_fd_get(task->process->files->table, (int)event.ident)))
            return -LINUX_EBADF;
    } else if (event.filter != EVFILT_USER && event.filter != EVFILT_MEMORYSTATUS &&
               event.filter != EVFILT_FS && event.filter != EVFILT_VM) {
        return -LINUX_EOPNOTSUPP;
    }
    DarwinWorkqueueEvent *found = event_hash_find(queue, workloop, event.filter, event.ident, event.udata);
    DarwinWorkqueueEvent *empty = !found && (event.flags & (EV_ADD | EV_DELETE)) == EV_ADD
                                      ? event_free_slot(queue) : NULL;
    if (sync) return change_sync_waiter(task, darwin, workloop, &event, found, empty);
    if (event.flags & EV_DELETE) {
        if (!found) return (workloop && ((event.flags & EV_ADD) || event.filter == EVFILT_MACHPORT)) ? 0 : -LINUX_ENOENT;
        if (found->suppressed && workloop && kernel_darwin_thread(task)->workloop != workloop)
            return -LINUX_EINPROGRESS;
        if (found->process_watch)
            kernel_ptable_unwatch(kernel_cred_table(task->process), task->process->pid, found->process_watch);
        event_clear_slot(queue, found);
        if (workloop) workloop_gc_one(task->process, workloop);
        return 0;
    }
    if (event.flags & EV_ADD) {
        int is_new = !found;
        if (!found) found = empty;
        if (!found) return -LINUX_ENOSPC;
        if (event.filter == EVFILT_PROC) {
            int watch = kernel_darwin_proc_watch(task, event.ident, event.fflags, found->process_watch);
            if (watch < 0) return watch;
            found->process_watch = (unsigned)watch;
        }
        if (event.filter == EVFILT_MEMORYSTATUS && !queue->memory_pressure_started) {
            if (darwin->memory_pressure_subscribe) {
                int error = darwin->memory_pressure_subscribe();
                if (error) return error;
            }
            queue->memory_pressure_started = 1;
        }
        const uint32_t user_notes = found->event.fflags;
        found->event = event;
        found->workloop = workloop;
        found->event.flags &= EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC;
        if (event.filter == EVFILT_USER) found->event.fflags = user_notes;
        found->enabled = 1;
        found->suppressed = 0;
        found->vanished = 0;
        if (is_new && workloop) (void)workloop_get(task->process, workloop);
        event_index_add(queue, found, is_new);
    }
    if (!found) return -LINUX_ENOENT;
    if (event.flags & EV_ENABLE) { found->enabled = 1; found->suppressed = 0; found->vanished = 0; }
    if (event.flags & EV_DISABLE) found->enabled = 0;
    wq_sync_slot_bits(queue, found);
    if (event.filter == EVFILT_WORKLOOP || event.filter == EVFILT_MACHPORT) {
        wq_set_pending(queue, found, event.filter == EVFILT_WORKLOOP ||
                       kernel_darwin_machport_has_messages(state, (uint32_t)event.ident));
        return 0;
    }
    if (event.filter == EVFILT_PROC) {
        refresh_process_watch(task->process, found);
        return 0;
    }
    if (event.filter == EVFILT_READ || event.filter == EVFILT_WRITE || event.filter == EVFILT_SOCK) {
        if (event.filter == EVFILT_SOCK && (event.flags & EV_ADD)) {
            found->subscribed_notes = event.fflags;
            found->event.fflags = 0;
        }
        refresh_fd_watch(task->process, found);
        if (!found->pending && found->enabled && queue->idle) {
            ensure_timer_waiter_deadline(task->process, kernel_clock_monotonic_ns() + 20000000LL);
        }
        return 0;
    }
    if (event.filter == EVFILT_SIGNAL || event.filter == EVFILT_VNODE ||
        event.filter == EVFILT_FS || event.filter == EVFILT_VM) {
        return 0;
    }
    if (event.filter == EVFILT_MEMORYSTATUS) {
        if (event.flags & EV_ADD) {
            found->subscribed_notes = event.fflags & MEMORY_PRESSURE_NOTES;
            found->event.fflags = 0;
        }
        return 0;
    }
    if (event.filter == EVFILT_TIMER) {
        if (event.flags & EV_ADD) {
            arm_timer(found, darwin, &event);
            wq_sync_slot_bits(queue, found);
            if (!found->pending && found->timer_deadline_ns > 0 && queue->idle) {
                ensure_timer_waiter_deadline(task->process, found->timer_deadline_ns);
            }
        }
        return 0;
    }
    if (event.fflags & NOTE_TRIGGER) wq_set_pending(queue, found, 1);
    uint32_t bits = event.fflags & NOTE_FFLAGS;
    switch (event.fflags >> 30) {
    case 1: found->event.fflags &= bits; break;
    case 2: found->event.fflags |= bits; break;
    case 3: found->event.fflags = bits; break;
    }
    return 0;
}

static int kevent_fault(KernelTask *task, const char *stage) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    thread->kevent_fault_pos = thread->trace_ring_pos;
    size_t i = 0;
    while (stage[i] && i + 1 < sizeof(thread->kevent_fault_stage)) {
        thread->kevent_fault_stage[i] = stage[i];
        ++i;
    }
    thread->kevent_fault_stage[i] = 0;
    return -LINUX_EFAULT;
}

static int workqueue_changes(KernelTask *task, const DarwinHost *darwin,
                             uint64_t workloop, uint64_t changes, uint64_t count,
                             uint64_t receipts, uint64_t capacity, int *touched_non_sync) {
    if (count > 256 || capacity > INT32_MAX ||
        !guest_user_range((GuestAddress){changes}, count * sizeof(DarwinKevent)) ||
        !guest_user_range((GuestAddress){receipts}, capacity * sizeof(DarwinKevent)))
        return -LINUX_EINVAL;
    if (!count) return 0;
    enum { BATCH_MAX = 16 };
    DarwinKevent in_buf[BATCH_MAX], out_buf[BATCH_MAX];
    const int batch_in = count <= BATCH_MAX;
    if (batch_in && workqueue_copy_in(task, changes, in_buf, (size_t)count * sizeof(DarwinKevent)))
        return kevent_fault(task, "change-read");
    int written = 0, buffered = 0;
    for (uint64_t i = 0; i < count; ++i) {
        DarwinKevent event;
        if (batch_in) {
            event = in_buf[i];
        } else if (workqueue_copy_in(task, changes + i * sizeof(event), &event, sizeof(event))) {
            return kevent_fault(task, "change-read");
        }
        if (touched_non_sync) {
            uint32_t cmd = event.fflags & NOTE_WL_COMMANDS;
            int is_sync = event.filter == EVFILT_WORKLOOP && !(event.flags & EV_DELETE) &&
                          (cmd == NOTE_WL_SYNC_WAIT || cmd == NOTE_WL_SYNC_WAKE || cmd == NOTE_WL_SYNC_IPC);
            if (!is_sync) *touched_non_sync = 1;
        }
        DarwinGuardFault fault = {0};
        int result = workqueue_event_change(task, darwin, workloop, &event, &fault);
        if (!result && !(event.flags & EV_RECEIPT)) continue;
        if ((uint64_t)written == capacity) {
            if (buffered && workqueue_copy_out(task, receipts + (uint64_t)(written - buffered) * sizeof(event),
                                               out_buf, (size_t)buffered * sizeof(event)))
                return kevent_fault(task, "receipt-write");
            if (result == -LINUX_EFAULT) return kevent_fault(task, "apply-change");
            return result ? result : -LINUX_ENOMEM;
        }
        event.flags |= EV_ERROR;
        event.data = result ? darwin_abi_errno(-result) : 0;
        if (buffered < BATCH_MAX) {
            out_buf[buffered++] = event;
        } else {
            if (workqueue_copy_out(task, receipts + (uint64_t)(written - buffered) * sizeof(event),
                                   out_buf, (size_t)buffered * sizeof(event)))
                return kevent_fault(task, "receipt-write");
            buffered = 0;
            out_buf[buffered++] = event;
        }
        if (result) {
            DarwinAbiThread *thread = kernel_darwin_thread(task);
            thread->receipt_filter = event.filter;
            thread->receipt_flags = event.flags;
            thread->receipt_fflags = event.fflags;
            thread->receipt_error = (int)event.data;
            thread->receipt_guard = fault;
            thread->receipt_pos = thread->trace_ring_pos;
            if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
                char kb[160];
                int kn = snprintf(kb, sizeof(kb), "vmia kevent-err pid=%d wl=%#llx flt=%d flags=%#x fflags=%#x err=%d\n",
                                  task->process->pid, (unsigned long long)workloop,
                                  event.filter, event.flags, event.fflags, (int)event.data);
                if (kn > 0) darwin->trace_stderr(kb, (size_t)kn);
            }
        }
        ++written;
    }
    if (buffered && workqueue_copy_out(task, receipts + (uint64_t)(written - buffered) * sizeof(DarwinKevent),
                                       out_buf, (size_t)buffered * sizeof(DarwinKevent)))
        return kevent_fault(task, "receipt-write");
    return written;
}

static int return_with_changes(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8],
                               DarwinThreadStart *continuation) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    if (thread->event_manager == 2) {
        thread->event_manager = 0;
        int rc = return_worker(task, darwin, continuation);
        if (rc == -LINUX_ERESTARTNOINTR) thread->event_manager = 2;
        return rc;
    }
    uint64_t workloop = thread->workloop;
    if (!thread->pthread || ((args[0] == WORKQ_WORKLOOP_RETURN) != (workloop != 0)) ||
        args[2] > WORKQ_MAX_EVENTS) return -LINUX_EINVAL;
    uint64_t address = (thread->pthread - WORKQ_MAX_EVENTS * sizeof(DarwinKevent)) & ~UINT64_C(15);
    int count = workqueue_changes(task, darwin, workloop, args[1], args[2], address, WORKQ_MAX_EVENTS, NULL);
    kernel_darwin_poll_mach(task, darwin);
    if (count <= 0) {
        if (count) return count;
        int rc = return_worker(task, darwin, continuation);
        if (rc == -LINUX_ERESTARTNOINTR) thread->event_manager = 2;
        return rc;
    }
    if (workloop) workloop_unsuppress(task->process, workloop);
    (void)dispatch_pending_event(task, darwin);
    const DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    unsigned was_mgr = thread->event_manager;
    int result = workqueue_entry(task, darwin, queue, thread, 4, WORKQ_THREAD_REUSE, NULL, continuation);
    if (result) return result;
    if (was_mgr) {
        thread->event_manager = 1;
        continuation->registers[4] |= WORKQ_THREAD_EVENT_MANAGER;
    }
    continuation->sp = address;
    if (workloop) {
        if (workqueue_copy_out(task, address - sizeof(workloop), &workloop, sizeof(workloop))) {
            continuation->pc = 0;
            return -LINUX_EFAULT;
        }
        continuation->sp -= 16;
        continuation->registers[4] |= WORKQ_THREAD_WORKLOOP;
    }
    continuation->registers[3] = address;
    continuation->registers[4] |= WORKQ_THREAD_KEVENT;
    continuation->registers[5] = count;
    return 0;
}

static int dispatch_pending_event(KernelTask *task, const DarwinHost *darwin) {
    return dispatch_pending_event_from(task, darwin, NULL);
}

static int dispatch_pending_event_from(KernelTask *task, const DarwinHost *darwin, DarwinWorkqueueEvent *first) {
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    for (;;) {
        DarwinWorkqueueEvent *event = first ? first : pending_event(task);
        first = NULL;
        if (!event) {
            if (queue->idle)
                ensure_timer_waiter_deadline(task->process, next_timer_deadline(task->process, 1));
            return 0;
        }
        if (count_woken_idle_workers(queue) > 0) return 0;
        if (wake_idle_worker(queue)) return 0;
        if (queue->workers >= WORKQ_WORKERS_MAX) return 0;
        // Reserve this event and its workloop across spawn_worker's mmap/mprotect unlock.
        unsigned saved_pending = event->pending;
        uint64_t saved_workloop = event->workloop;
        int16_t saved_filter = event->event.filter;
        uint64_t saved_ident = event->event.ident;
        DarwinWorkloop *wl = saved_workloop ? workloop_get(task->process, saved_workloop) : NULL;
        if (wl) wl->spawning = 1;
        int is_mgr = is_event_manager_event(&event->event, saved_workloop);
        event->dispatching = 1;
        if (is_mgr) ++queue->event_manager_dispatching;
        wq_set_pending(queue, event, 0);
        int error = spawn_worker(task, darwin, 4, event);
        if (wl && wl->id == saved_workloop) wl->spawning = 0;
        if (event->event.filter == saved_filter && event->workloop == saved_workloop &&
            event->event.ident == saved_ident) {
            if (event->dispatching && is_mgr && queue->event_manager_dispatching)
                --queue->event_manager_dispatching;
            event->dispatching = 0;
            if (error) {
                wq_set_pending(queue, event, event->pending | saved_pending);
                if (saved_filter == EVFILT_MACHPORT && error == -LINUX_ENOENT) {
                    wq_set_pending(queue, event,
                                   kernel_darwin_machport_has_messages(kernel_darwin_state(task->process), (uint32_t)saved_ident));
                    continue;
                }
                // Do not leak -EAGAIN (e.g. process->freezing during concurrent fork/posix_spawn)
                // back to libdispatch's kevent_qos(), which aborts on EAGAIN. The event remains
                // pending and will be picked up once an existing worker returns or after unfreeze.
                if (error == -LINUX_EAGAIN) return 0;
                return error;
            }
            unsigned concurrent_pending = event->pending;
            wq_set_pending(queue, event, saved_pending);
            consume_event(task->process, event);
            if (concurrent_pending && event->event.filter == saved_filter)
                wq_set_pending(queue, event, 1);
        } else if (error && error != -LINUX_ENOENT) {
            return error;
        }
    }
}

void kernel_darwin_workqueue_thread_exit(KernelTask *task, const DarwinHost *darwin) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    uint64_t prev_workloop = thread->workloop;
    if (prev_workloop) workloop_unsuppress(task->process, prev_workloop);
    thread->workloop = 0;
    thread->event_manager = 0;
    if (thread->stack_bottom && queue->workers) --queue->workers;
    if (queue->opened && darwin->thread_start) {
        (void)dispatch_pending_event(task, darwin);
        if (total_pending_jobs(queue)) dispatch_pending_jobs(task, darwin);
    }
}

void kernel_darwin_workqueue_proc_ready(KernelTask *task, const DarwinHost *darwin) {
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    size_t max_w = (queue->event_high_water + 63) >> 6;
    if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
    for (size_t w = 0; w < max_w; ++w)
        if (queue->proc_watch_bits[w]) {
            dispatch_pending_event(task, darwin);
            break;
        }
}

void kernel_darwin_workqueue_proc_reset(KernelProcess *process) {
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    size_t max_w = (queue->event_high_water + 63) >> 6;
    if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
    for (size_t w = 0; w < max_w; ++w) {
        uint64_t bits = queue->proc_watch_bits[w];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            DarwinWorkqueueEvent *ev = &queue->events[(w << 6) | bit];
            if (ev->process_watch)
                kernel_ptable_unwatch(kernel_cred_table(process), process->pid, ev->process_watch);
        }
    }
}

void kernel_darwin_workqueue_mach_mark_pending(DarwinAbiState *state, uint32_t name) {
    if (!state) return;
    DarwinWorkqueue *queue = &state->workqueue;
    const size_t mask = DARWIN_WORKQ_HASH_SIZE - 1;
    for (size_t i = mach_hash_bucket(name); queue->mach_hash[i]; i = (i + 1) & mask) {
        DarwinWorkqueueEvent *slot = &queue->events[queue->mach_hash[i] - 1];
        if (slot->event.filter == EVFILT_MACHPORT && slot->event.ident == name)
            wq_set_pending(queue, slot, 1);
    }
}

void kernel_darwin_workqueue_mach_ready(KernelTask *task, const DarwinHost *darwin,
                                       uint32_t name) {
    kernel_darwin_workqueue_mach_mark_pending(kernel_darwin_state(task->process), name);
    dispatch_pending_event(task, darwin);
}

void kernel_darwin_workqueue_mach_removed(DarwinAbiState *state, uint32_t name) {
    DarwinWorkqueue *queue = &state->workqueue;
    const size_t mask = DARWIN_WORKQ_HASH_SIZE - 1;
    const size_t start = mach_hash_bucket(name);
    for (;;) {
        DarwinWorkqueueEvent *match = NULL;
        for (size_t i = start; queue->mach_hash[i]; i = (i + 1) & mask) {
            DarwinWorkqueueEvent *slot = &queue->events[queue->mach_hash[i] - 1];
            if (slot->event.filter == EVFILT_MACHPORT && slot->event.ident == name && !slot->vanished) {
                if (slot->suppressed) {
                    slot->enabled = 0;
                    slot->vanished = 1;
                    wq_set_pending(queue, slot, 0);
                    continue;
                }
                match = slot;
                break;
            }
        }
        if (!match) break;
        event_clear_slot(queue, match);
    }
}

void kernel_darwin_memory_pressure(KernelTask *task, const DarwinHost *darwin,
                                   uint32_t notes) {
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    for (size_t i = 0; i < queue->event_high_water; ++i) {
        DarwinWorkqueueEvent *event = &queue->events[i];
        uint32_t ready = notes & event->subscribed_notes;
        if (event->event.filter != EVFILT_MEMORYSTATUS || !ready) continue;
        event->event.fflags |= ready;
        wq_set_pending(queue, event, 1);
    }
    dispatch_pending_event(task, darwin);
}

static int64_t workqueue_kevent(KernelTask *task, const DarwinHost *darwin,
                                int64_t number, const uint64_t args[8]) {
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    uint64_t options = args[7], workloop = number == 375 ? args[0] : 0;
    if (workloop == UINT64_C(0xfffffffffffffffc)) workloop = 0; // DISPATCH_WLH_ANON
    uint64_t allowed = KEVENT_IMMEDIATE | KEVENT_ERROR_EVENTS | KEVENT_STACK_DATA;
    allowed |= workloop ? KEVENT_WORKLOOP | KEVENT_MUST_EXIST | KEVENT_MUST_NOT_EXIST : KEVENT_WORKQ;
    if (!queue->opened || !darwin->thread_start || (number == 375 && (!workloop || workloop == UINT64_MAX)) ||
        !(options & (workloop ? KEVENT_WORKLOOP : KEVENT_WORKQ)) || (options & ~allowed))
        return -LINUX_EOPNOTSUPP;
    if (workloop && (options & (KEVENT_MUST_EXIST | KEVENT_MUST_NOT_EXIST))) {
        int exists = 0;
        for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task)
            if (kernel_darwin_thread(thread)->workloop == workloop) { exists = 1; break; }
        if (!exists) {
            const DarwinWorkloop *wl = workloop_find(queue, workloop);
            if (wl && wl->event_count) exists = 1;
        }
        if (exists && (options & KEVENT_MUST_NOT_EXIST)) return -LINUX_EEXIST;
        if (!exists && (options & KEVENT_MUST_EXIST)) return -LINUX_ENOENT;
    }
    const int polling = workloop && args[4] && !(options & KEVENT_ERROR_EVENTS);
    if (polling && kernel_darwin_thread(task)->workloop != workloop) return -LINUX_EXDEV;
    int touched_non_sync = 0;
    int changes = workqueue_changes(task, darwin, workloop, args[1], args[2], args[3], args[4], &touched_non_sync);
    if (changes < 0) return changes;
    if (polling || touched_non_sync) kernel_darwin_poll_mach(task, darwin);
    if (polling && !changes) {
        workloop_unsuppress(task->process, workloop);
        DarwinAbiState *state = kernel_darwin_state(task->process);
        KernelProcessTable *ptable = kernel_cred_table(task->process);
        uint64_t pw_seq = ptable && ptable->records ? kernel_ptable_watch_seq(ptable) + 1 : 0;
        int check_proc = !pw_seq || pw_seq != state->last_proc_watch_seq;
        int64_t now_mono = 0;
        size_t max_w = (queue->event_high_water + 63) >> 6;
        if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
        for (size_t w = 0; w < max_w; ++w) {
            uint64_t pbits = check_proc ? queue->proc_watch_bits[w] : 0;
            while (pbits) {
                unsigned bit = (unsigned)__builtin_ctzll(pbits);
                pbits &= pbits - 1;
                refresh_process_watch(task->process, &queue->events[(w << 6) | bit]);
            }
            uint64_t tbits = queue->timer_bits[w];
            while (tbits) {
                unsigned bit = (unsigned)__builtin_ctzll(tbits);
                tbits &= tbits - 1;
                DarwinWorkqueueEvent *ev = &queue->events[(w << 6) | bit];
                if (ev->workloop != workloop) continue;
                if (!now_mono) now_mono = kernel_clock_monotonic_ns();
                refresh_timer(queue, ev, now_mono);
            }
        }
        if (check_proc && pw_seq) state->last_proc_watch_seq = pw_seq;
        for (size_t w = 0; w < max_w; ++w) {
            uint64_t bits = queue->pending_bits[w];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctzll(bits);
                bits &= bits - 1;
                DarwinWorkqueueEvent *pending = &queue->events[(w << 6) | bit];
                if (pending->workloop != workloop || !pending->pending || !pending->enabled || pending->suppressed) continue;
                if (pending->event.filter == EVFILT_MACHPORT) {
                    if (!kernel_darwin_machport_has_messages(state, (uint32_t)pending->event.ident)) {
                        wq_set_pending(queue, pending, 0);
                        continue;
                    }
                }
                DarwinKevent ready = pending->event;
                if (ready.filter == EVFILT_PROC) kernel_darwin_proc_event(&pending->lifecycle, &ready);
                if (ready.filter == EVFILT_TIMER) {
                    ready.data = 1;
                    ready.fflags = 0;
                }
                if (ready.filter == EVFILT_MACHPORT) {
                    DarwinPort *ready_port = kernel_darwin_machport_ready(state, (uint32_t)ready.ident);
                    uint64_t available = 0;
                    if (args[6] && workqueue_copy_in(task, args[6], &available, sizeof(available))) return kevent_fault(task, "size-read");
                    if (available > UINT32_MAX) return -LINUX_EINVAL;
                    uint64_t dst = args[5];
                    uint32_t cap = (uint32_t)available;
                    uint64_t next_available = available;
                    int use_data_out = !pending->event.ext[0] && (pending->event.fflags & 2);
                    if (use_data_out) {
                        uint32_t msg_size = kernel_darwin_peek_message_size(ready_port, ready.fflags);
                        if (msg_size && msg_size <= available) {
                            if (options & KEVENT_STACK_DATA) {
                                uint64_t top = args[5] + available;
                                dst = (top - msg_size) & ~UINT64_C(7);
                                if (dst < args[5]) dst = top - msg_size;
                                cap = (uint32_t)(top - dst);
                                next_available = dst - args[5];
                            } else {
                                next_available = available - msg_size;
                            }
                        } else if (msg_size > available) {
                            dst = 0;
                            cap = 0;
                        }
                    }
                    receive_event(task, darwin, ready_port, &ready, dst, cap);
                    if (args[6] && use_data_out && !ready.fflags && next_available <= available) {
                        if (workqueue_copy_out(task, args[6], &next_available, sizeof(next_available))) return kevent_fault(task, "size-write");
                    }
                }
                if (workqueue_copy_out(task, args[3], &ready, sizeof(ready))) return kevent_fault(task, "event-write");
                consume_event(task->process, pending);
                return 1;
            }
        }
    }
    int result = (polling || touched_non_sync) ? dispatch_pending_event(task, darwin) : 0;
    if (result == -LINUX_EFAULT) return kevent_fault(task, "dispatch");
    return result ? result : changes;
}

int darwin_workqueue_ctl_try_fast(KernelTask *task, const uint64_t args[8], int64_t *out_ret) {
    switch (args[0]) {
    case BSDTHREAD_CTL_SET_QOS:
        kernel_darwin_thread(task)->priority = (uint32_t)args[1];
        *out_ret = 0;
        return 1;
    case BSDTHREAD_CTL_GET_QOS:
        *out_ret = (int64_t)kernel_darwin_thread(task)->priority;
        return 1;
    case BSDTHREAD_CTL_QOS_OVERRIDE_START:
    case BSDTHREAD_CTL_QOS_OVERRIDE_END:
    case BSDTHREAD_CTL_QOS_OVERRIDE_RESET:
    case BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH:
    case BSDTHREAD_CTL_QOS_DISPATCH_ASYNC_ADD:
    case BSDTHREAD_CTL_QOS_DISPATCH_ASYNC_RESET:
    case WORKQ_ALLOW_KILLSIGS:
    case BSDTHREAD_CTL_DISPATCH_APPLY_ATTR:
        *out_ret = 0;
        return 1;
    case SET_SELF: {
        const uint64_t allowed = SET_SELF_QOS | SET_SELF_VOUCHER | SET_SELF_FIXEDPRIORITY |
                                 SET_SELF_TIMESHARE | SET_SELF_WQ_KEVENT_UNBIND | SET_SELF_WORKQ_COOPERATIVE;
        if (args[3] & ~allowed) {
            *out_ret = -LINUX_EOPNOTSUPP;
            return 1;
        }
        if (args[3] & (SET_SELF_VOUCHER | SET_SELF_WQ_KEVENT_UNBIND)) return 0; // needs abi_lock
        if ((args[3] & SET_SELF_QOS) && !priority_qos((uint32_t)args[1])) {
            *out_ret = -LINUX_EINVAL;
            return 1;
        }
        if (args[3] & SET_SELF_QOS) kernel_darwin_thread(task)->priority = (uint32_t)args[1];
        *out_ret = 0;
        return 1;
    }
    default:
        return 0;
    }
}

static int64_t set_thread_self(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6]) {
    switch (args[0]) {
    case BSDTHREAD_CTL_SET_QOS:
        kernel_darwin_thread(task)->priority = (uint32_t)args[1];
        return 0;
    case BSDTHREAD_CTL_GET_QOS:
        return (int64_t)kernel_darwin_thread(task)->priority;
    case BSDTHREAD_CTL_QOS_OVERRIDE_START:
    case BSDTHREAD_CTL_QOS_OVERRIDE_END:
    case BSDTHREAD_CTL_QOS_OVERRIDE_RESET:
    case BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH:
    case BSDTHREAD_CTL_QOS_DISPATCH_ASYNC_ADD:
    case BSDTHREAD_CTL_QOS_DISPATCH_ASYNC_RESET:
    case WORKQ_ALLOW_KILLSIGS:
    case BSDTHREAD_CTL_DISPATCH_APPLY_ATTR:
        return 0;
    case SET_SELF:
        break;
    default:
        return -LINUX_EOPNOTSUPP;
    }
    if (args[3] & ~(uint64_t)(SET_SELF_QOS | SET_SELF_VOUCHER | SET_SELF_FIXEDPRIORITY |
                              SET_SELF_TIMESHARE | SET_SELF_WQ_KEVENT_UNBIND | SET_SELF_WORKQ_COOPERATIVE))
        return -LINUX_EOPNOTSUPP;
    if ((args[3] & SET_SELF_QOS) && !priority_qos((uint32_t)args[1])) return -LINUX_EINVAL;
    if ((args[3] & SET_SELF_VOUCHER) && !kernel_darwin_voucher_valid(kernel_darwin_state(task->process), (uint32_t)args[2]))
        return -LINUX_EINVAL;
    if (args[3] & SET_SELF_QOS) kernel_darwin_thread(task)->priority = (uint32_t)args[1];
    if (args[3] & SET_SELF_VOUCHER) kernel_darwin_thread(task)->voucher = (uint32_t)args[2];
    if (args[3] & SET_SELF_WQ_KEVENT_UNBIND) {
        uint64_t prev_workloop = kernel_darwin_thread(task)->workloop;
        unsigned prev_mgr = kernel_darwin_thread(task)->event_manager;
        if (prev_workloop) workloop_unsuppress(task->process, prev_workloop);
        kernel_darwin_thread(task)->workloop = 0;
        kernel_darwin_thread(task)->event_manager = 0;
        if (prev_workloop || prev_mgr) {
            kernel_darwin_poll_mach(task, darwin);
            (void)dispatch_pending_event(task, darwin);
        }
    }
    return 0;
}

int64_t kernel_darwin_workqueue(KernelTask *task, const DarwinHost *darwin,
                                int64_t number, const uint64_t args[8], DarwinThreadStart *continuation) {
    __atomic_store_n(&kernel_darwin_state(task->process)->workqueue_signal, kernel_darwin_workqueue_signal, __ATOMIC_RELEASE);
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    if (number == 360) return create_pthread(task, darwin, args);
    if (number == 366) {
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int64_t result = register_pthread(task, darwin, args);
        kernel_lock_narrow(task, held);
        return result;
    }
    if (!queue->pthread_size) return -LINUX_EINVAL;
    if (number == 478) return set_thread_self(task, darwin, args);
    if (number == 374 || number == 375) return workqueue_kevent(task, darwin, number, args);
    if (number == 530) { // kqueue_workloop_ctl(cmd, options, addr, sz)
        enum { KQWL_CTL_ALLOC = 1, KQWL_CTL_DESTROY = 2 };
        uint64_t cmd = args[0], addr = args[2], sz = args[3];
        if (!addr || sz < 16) return -LINUX_EINVAL;
        struct { uint32_t version, flags; uint64_t id; } params;
        if (workqueue_copy_in(task, addr, &params, sizeof(params))) return -LINUX_EFAULT;
        if (!params.id) return -LINUX_EINVAL;
        if (cmd == KQWL_CTL_ALLOC) {
            if (sz < 36) return -LINUX_EINVAL;
            return workloop_get(task->process, params.id) ? 0 : -LINUX_ENOMEM;
        }
        if (cmd == KQWL_CTL_DESTROY) {
            workloop_gc(task->process);
            return 0;
        }
        return -LINUX_EINVAL;
    }
    if (number == 367) {
        if (!darwin->thread_start) return -LINUX_ENOSYS;
        queue->opened = 1;
        return 0;
    }
    switch (args[0]) {
    case WORKQ_NEW_SPI:
        queue->config.serial_number_offset = args[2];
        return 0;
    case WORKQ_SETUP_DISPATCH: return workqueue_configure(task, args);
    case WORKQ_REQUEST: case WORKQ_REQUEST_COOPERATIVE: return request_workers(task, darwin, args);
    case WORKQ_KEVENT_RETURN: case WORKQ_WORKLOOP_RETURN:
        return return_with_changes(task, darwin, args, continuation);
    case WORKQ_RETURN: return return_worker(task, darwin, continuation);
    default: return -LINUX_EOPNOTSUPP;
    }
}

void kernel_darwin_workqueue_flush_signals(KernelProcess *process) {
    if (!process) return;
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    if (!queue->opened) return;
    int woke = 0;
    for (;;) {
        uint64_t pending_bits = atomic_exchange_explicit(&queue->signal_pending_bits, 0, memory_order_acq_rel);
        if (!pending_bits) break;
        size_t hw = queue->event_high_water;
        if (hw > DARWIN_WORKQ_EVENTS_MAX) hw = DARWIN_WORKQ_EVENTS_MAX;
        while (pending_bits) {
            unsigned idx = (unsigned)__builtin_ctzll(pending_bits);
            pending_bits &= pending_bits - 1;
            uint32_t count = atomic_exchange_explicit(&queue->signal_pending_counts[idx], 0, memory_order_acq_rel);
            if (!count) continue;
            uint64_t dsig = (uint64_t)idx + 1;
            for (size_t i = 0; i < hw; ++i) {
                DarwinWorkqueueEvent *slot = &queue->events[i];
                if (slot->event.filter != EVFILT_SIGNAL || slot->event.ident != dsig || !slot->enabled)
                    continue;
                slot->event.data += count;
                wq_set_pending(queue, slot, 1);
                woke = 1;
            }
        }
    }
    if (woke) (void)wake_idle_worker(queue);
}

void kernel_darwin_workqueue_signal(KernelProcess *process, int linux_signal) {
    if (!process || linux_signal < 1 || linux_signal > 64) return;
    DarwinAbiState *state = kernel_darwin_state(process);
    DarwinWorkqueue *queue = &state->workqueue;
    if (!queue->opened) return;
    uint64_t bit = kernel_darwin_signal_mask(UINT64_C(1) << (linux_signal - 1), 1);
    if (!bit) return;
    unsigned idx = (unsigned)__builtin_ctzll(bit);
    if (idx >= 64) return;
    // Never block on abi_lock here: signal callers can hold locks->signals or locks->mm,
    // while abi_lock holders acquire locks->mm. Stage lock-free and flush when uncontended;
    // any current abi_lock holder flushes staged signals before releasing abi_lock.
    atomic_fetch_add_explicit(&queue->signal_pending_counts[idx], 1, memory_order_relaxed);
    atomic_fetch_or_explicit(&queue->signal_pending_bits, UINT64_C(1) << idx, memory_order_seq_cst);
    if (!state->abi_lock_ready) return;
    if (kernel_current && kernel_current->process == process && kernel_darwin_thread(kernel_current) &&
        kernel_darwin_thread(kernel_current)->abi_lock_held) return;
    if (!kernel_mutex_trylock(&state->abi_lock)) return;
    for (;;) {
        kernel_darwin_workqueue_flush_signals(process);
        kernel_mutex_unlock(&state->abi_lock);
        if (!atomic_load_explicit(&queue->signal_pending_bits, memory_order_seq_cst) ||
            !kernel_mutex_trylock(&state->abi_lock))
            break;
    }
}

void kernel_darwin_workqueue_rebuild_index(DarwinWorkqueue *queue) {
    if (!queue) return;
    memset(queue->event_hash, 0, sizeof(queue->event_hash));
    memset(queue->mach_hash, 0, sizeof(queue->mach_hash));
    memset(queue->pending_bits, 0, sizeof(queue->pending_bits));
    memset(queue->timer_bits, 0, sizeof(queue->timer_bits));
    memset(queue->fd_watch_bits, 0, sizeof(queue->fd_watch_bits));
    memset(queue->proc_watch_bits, 0, sizeof(queue->proc_watch_bits));
    memset(queue->suppressed_bits, 0, sizeof(queue->suppressed_bits));
    memset(queue->sync_wait_bits, 0, sizeof(queue->sync_wait_bits));
    queue->pending_count = 0;
    queue->timer_count = 0;
    queue->proc_watch_count = 0;
    queue->fd_watch_count = 0;
    queue->suppressed_count = 0;
    queue->sync_wait_count = 0;
    queue->earliest_timer_ns = 0;
    queue->event_high_water = 0;
    queue->free_count = 0;
    queue->event_manager_dispatching = 0;
    memset(queue->workloop_head, 0, sizeof(queue->workloop_head));
    queue->workloop_free_head = 0;
    queue->workloop_high = 0;
    for (size_t i = 0; i < DARWIN_WORKQ_WORKLOOPS_MAX; ++i) {
        DarwinWorkloop *wl = &queue->workloops[i];
        wl->event_count = 0;
        wl->hash_next = 0;
        if (wl->id) {
            size_t b = workloop_bucket(wl->id);
            wl->hash_next = queue->workloop_head[b];
            queue->workloop_head[b] = (uint16_t)(i + 1u);
            queue->workloop_high = (uint16_t)(i + 1u);
        }
    }
    for (size_t i = 0; i < queue->workloop_high; ++i) {
        if (!queue->workloops[i].id) {
            queue->workloops[i].hash_next = queue->workloop_free_head;
            queue->workloop_free_head = (uint16_t)(i + 1u);
        }
    }
    for (size_t i = 0; i < DARWIN_WORKQ_EVENTS_MAX; ++i) {
        DarwinWorkqueueEvent *slot = &queue->events[i];
        if (!slot->event.filter) continue;
        slot->dispatching = 0; // no mid-spawn worker across snapshot
        slot->suppressed = 0;
        slot->vanished = 0;
        event_index_add(queue, slot, 1);
    }
    for (size_t i = 0; i < queue->event_high_water; ++i) {
        if (!queue->events[i].event.filter && queue->free_count < DARWIN_WORKQ_EVENTS_MAX)
            queue->free_slots[queue->free_count++] = (uint16_t)i;
    }
}

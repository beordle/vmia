#include "core/task/darwin_workqueue.h"
#include "core/errno_map.h"
#include "core/event/waiter.h"
#include "core/mm/mm.h"
#include "core/task/task.h"

enum {
    PTHREAD_FEATURE_DISPATCHFUNC = 1, PTHREAD_FEATURE_FINEPRIO = 2, PTHREAD_FEATURE_BSDTHREADCTL = 4,
    PTHREAD_FEATURE_SETSELF = 8, PTHREAD_FEATURE_QOS_MAINTENANCE = 0x10, PTHREAD_FEATURE_KEVENT = 0x40,
    PTHREAD_FEATURE_QOS_DEFAULT = 0x40000000,
    SET_SELF = 0x100, SET_SELF_QOS = 1, SET_SELF_VOUCHER = 2,
    WORKQ_RETURN = 4, WORKQ_NEW_SPI = 0x10, WORKQ_REQUEST = 0x20, WORKQ_KEVENT_RETURN = 0x40,
    WORKQ_SETUP_DISPATCH = 0x400,
    WORKQ_THREAD_PRIORITY_QOS = 0x4000, WORKQ_THREAD_OVERCOMMIT = 0x10000, WORKQ_THREAD_REUSE = 0x20000,
    WORKQ_THREAD_NEW_SPI = 0x40000, WORKQ_THREAD_KEVENT = 0x80000, WORKQ_THREAD_TSD_BASE_SET = 0x200000,
    PRIORITY_OVERCOMMIT = 0x80000000u, PRIORITY_QOS_MASK = 0x3f00,
    WORKQ_STACK = 512 * 1024, PTHREAD_OFFSET = 12 * 1024, WORKQ_WORKERS_MAX = 8,
    KEVENT_IMMEDIATE = 1, KEVENT_ERROR_EVENTS = 2, KEVENT_WORKQ = 0x20,
    EVFILT_USER = -10, EVFILT_MEMORYSTATUS = -14, MEMORY_PRESSURE_NOTES = 7,
    EV_ADD = 1, EV_DELETE = 2, EV_ENABLE = 4, EV_DISABLE = 8, EV_ONESHOT = 0x10, EV_CLEAR = 0x20,
    EV_RECEIPT = 0x40, EV_DISPATCH = 0x80, EV_UDATA_SPECIFIC = 0x100, EV_ERROR = 0x4000,
    NOTE_TRIGGER = 0x1000000, NOTE_FFLAGS = 0xffffff,
};

typedef struct DarwinWorkqueueWait {
    struct DarwinWorkqueueWait *next;
    KernelThreadBlocker blocker;
} DarwinWorkqueueWait;

static unsigned priority_qos(uint32_t priority) {
    uint32_t qos = (priority & PRIORITY_QOS_MASK) >> 8;
    if (!qos || (qos & (qos - 1))) return 0;
    return (unsigned)__builtin_ctz(qos) + 1;
}

static int64_t register_pthread(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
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
    registration.main_qos = 0; // default guest policy, with no explicit override for the main thread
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
           PTHREAD_FEATURE_KEVENT;
}

static int64_t workqueue_configure(KernelTask *task, const uint64_t args[6]) {
    DarwinWorkqueueConfig config = {0};
    size_t size = args[2] < sizeof(config) ? (size_t)args[2] : sizeof(config);
    if (size < offsetof(DarwinWorkqueueConfig, label_offset)) return -LINUX_EINVAL;
    if (guest_copy_in(task->process->memory, args[1], &config, size)) return -LINUX_EFAULT;
    if (!config.version || config.flags || (config.version >= 2 && size < sizeof(config)))
        return -LINUX_EOPNOTSUPP;
    task->process->darwin.workqueue.config = config;
    return 0;
}

static uint32_t take_job(DarwinWorkqueue *queue) {
    for (unsigned qos = 6; qos; --qos) {
        for (unsigned overcommit = 0; overcommit < 2; ++overcommit) {
            uint32_t *jobs = &queue->pending[overcommit][qos];
            if (!*jobs) continue;
            --*jobs;
            return qos | (overcommit ? WORKQ_THREAD_OVERCOMMIT : 0);
        }
    }
    return 0;
}

static DarwinWorkqueueEvent *pending_event(DarwinWorkqueue *queue) {
    for (size_t i = 0; i < sizeof(queue->events) / sizeof(queue->events[0]); ++i)
        if (queue->events[i].enabled && queue->events[i].pending) return &queue->events[i];
    return NULL;
}

static int workqueue_entry(const GuestMemory *memory, const DarwinWorkqueue *queue, const DarwinAbiThread *thread,
                           uint32_t job, unsigned reused, const DarwinWorkqueueEvent *event, DarwinThreadStart *start) {
    *start = (DarwinThreadStart){
        .pc = queue->workqueue_entry, .sp = thread->pthread, .tls = thread->pthread + queue->registration.tsd_offset,
        .registers = {thread->pthread, thread->self_port, thread->stack_bottom, 0,
                      job | WORKQ_THREAD_PRIORITY_QOS | WORKQ_THREAD_NEW_SPI | WORKQ_THREAD_TSD_BASE_SET | reused, 0},
    };
    if (!event) return 0;
    uint64_t address = (thread->pthread - sizeof(event->event)) & ~UINT64_C(15);
    int result = guest_copy_out(memory, address, &event->event, sizeof(event->event));
    if (result) return result;
    start->sp = address;
    start->registers[3] = address;
    start->registers[4] |= WORKQ_THREAD_KEVENT;
    start->registers[5] = 1;
    return 0;
}

static void consume_event(DarwinWorkqueueEvent *event) {
    if (event->event.flags & EV_ONESHOT) *event = (DarwinWorkqueueEvent){0};
    else {
        if (event->event.flags & EV_CLEAR || event->event.filter == EVFILT_MEMORYSTATUS) event->pending = 0;
        if (event->event.filter == EVFILT_MEMORYSTATUS) event->event.fflags = 0;
        if (event->event.flags & EV_DISPATCH) event->enabled = 0;
    }
}

static int spawn_worker(KernelTask *parent, const GuestHost *host, const DarwinHost *darwin, uint32_t job,
                        const DarwinWorkqueueEvent *event) {
    DarwinAbiState *state = &parent->process->darwin;
    DarwinWorkqueue *queue = &state->workqueue;
    const uint64_t page = parent->process->memory->page_size;
    const uint64_t stack_tail = (PTHREAD_OFFSET + queue->pthread_size + page - 1) & ~(page - 1);
    const uint64_t size = page + WORKQ_STACK + stack_tail;
    GuestSyscall map = {.number = 222, .args = {0, size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t base = linux_aarch64_syscall(parent, host, &map).value;
    if (base < 0) return (int)base;
    GuestSyscall guard = {.number = 226, .args = {(uint64_t)base, page, 0}};
    int result = (int)linux_aarch64_syscall(parent, host, &guard).value;
    DarwinAbiThread thread = {
        .stack_bottom = (uint64_t)base + page, .pthread = (uint64_t)base + page + WORKQ_STACK + PTHREAD_OFFSET,
    };
    if (!result) {
        thread.self_port = kernel_darwin_thread_port(state);
        if (!thread.self_port) result = -LINUX_ENOMEM;
        else {
            DarwinThreadStart start;
            result = workqueue_entry(parent->process->memory, queue, &thread, job, 0, event, &start);
            if (!result) result = darwin->thread_start(parent, &start, &thread);
        }
    }
    if (result) {
        kernel_darwin_discard_thread_port(state, thread.self_port);
        GuestSyscall unmap = {.number = 215, .args = {(uint64_t)base, size}};
        linux_aarch64_syscall(parent, host, &unmap);
    } else {
        ++queue->workers;
    }
    return result;
}

static int64_t request_workers(KernelTask *task, const GuestHost *host, const DarwinHost *darwin,
                               const uint64_t args[6]) {
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
    uint32_t priority = (uint32_t)args[3];
    unsigned qos = priority_qos(priority), overcommit = (priority & PRIORITY_OVERCOMMIT) != 0;
    if (!queue->opened || !darwin->thread_start || !qos || !args[2] || args[2] > INT32_MAX)
        return -LINUX_EINVAL;
    uint32_t *pending = &queue->pending[overcommit][qos];
    if (args[2] > UINT32_MAX - *pending) return -LINUX_EAGAIN;
    *pending += (uint32_t)args[2];

    unsigned idle = 0;
    for (DarwinWorkqueueWait *wait = queue->idle; wait; wait = wait->next) {
        kernel_blocker_signal(&wait->blocker, 0);
        ++idle;
    }
    unsigned start = args[2] > idle ? (unsigned)args[2] - idle : 0;
    while (start && queue->workers < WORKQ_WORKERS_MAX) {
        uint32_t flags = qos | (overcommit ? WORKQ_THREAD_OVERCOMMIT : 0);
        int error = spawn_worker(task, host, darwin, flags, NULL);
        if (error) {
            if (queue->workers) break;
            *pending -= (uint32_t)args[2];
            return error;
        }
        --*pending;
        --start;
    }
    return 0;
}

static int64_t return_worker(KernelTask *task, const DarwinHost *darwin, DarwinThreadStart *continuation) {
    DarwinAbiThread *thread = &task->darwin;
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
    if (!thread->pthread || !darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EINVAL;

    DarwinWorkqueueEvent *event = pending_event(queue);
    uint32_t job = event ? 4 : take_job(queue);
    if (!job) {
        DarwinWorkqueueWait wait = {.next = queue->idle};
        kernel_blocker_init(&wait.blocker);
        queue->idle = &wait;
        do {
            kernel_blocker_reset(&wait.blocker);
            darwin->unlock_before_wait();
            kernel_blocker_wait_until(&wait.blocker, -1);
            darwin->lock_after_wait();
            event = pending_event(queue);
            job = event ? 4 : take_job(queue);
        } while (!job);
        DarwinWorkqueueWait **entry = &queue->idle;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        kernel_blocker_destroy(&wait.blocker);
    }
    thread->voucher = 0;
    int result = workqueue_entry(task->process->memory, queue, thread, job, WORKQ_THREAD_REUSE, event, continuation);
    if (!result && event) consume_event(event);
    if (result) continuation->pc = 0;
    return result;
}

static int workqueue_event_change(DarwinWorkqueue *queue, const DarwinHost *darwin, DarwinKevent event) {
    if (event.filter != EVFILT_USER && event.filter != EVFILT_MEMORYSTATUS) return -LINUX_EOPNOTSUPP;
    DarwinWorkqueueEvent *found = NULL, *empty = NULL;
    for (size_t i = 0; i < sizeof(queue->events) / sizeof(queue->events[0]); ++i) {
        DarwinWorkqueueEvent *slot = &queue->events[i];
        if (!slot->event.filter) {
            if (!empty) empty = slot;
        } else if (slot->event.filter == event.filter && slot->event.ident == event.ident &&
                   (!(slot->event.flags & EV_UDATA_SPECIFIC) || slot->event.udata == event.udata)) {
            found = slot;
            break;
        }
    }
    if (event.flags & EV_ADD) {
        if (!found) found = empty;
        if (!found) return -LINUX_ENOSPC;
        if (event.filter == EVFILT_MEMORYSTATUS && !queue->memory_pressure_started) {
            if (!darwin->memory_pressure_subscribe) return -LINUX_EOPNOTSUPP;
            int error = darwin->memory_pressure_subscribe();
            if (error) return error;
            queue->memory_pressure_started = 1;
        }
        uint32_t fflags = found->event.fflags;
        found->event = event;
        found->event.flags &= EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC;
        found->event.fflags = fflags;
        found->enabled = 1;
    }
    if (!found) return -LINUX_ENOENT;
    if (event.flags & EV_DELETE) {
        *found = (DarwinWorkqueueEvent){0};
        return 0;
    }
    if (event.flags & EV_ENABLE) found->enabled = 1;
    if (event.flags & EV_DISABLE) found->enabled = 0;
    if (event.filter == EVFILT_MEMORYSTATUS) {
        if (event.flags & EV_ADD) found->subscribed_notes = event.fflags & MEMORY_PRESSURE_NOTES;
        return 0;
    }
    if (event.fflags & NOTE_TRIGGER) found->pending = 1;
    uint32_t bits = event.fflags & NOTE_FFLAGS;
    switch (event.fflags >> 30) {
    case 1: found->event.fflags &= bits; break;
    case 2: found->event.fflags |= bits; break;
    case 3: found->event.fflags = bits; break;
    }
    return 0;
}

static int workqueue_changes(KernelTask *task, const DarwinHost *darwin, uint64_t changes, uint64_t count,
                             uint64_t receipts, uint64_t capacity) {
    if (count > 256 || capacity > INT32_MAX ||
        !guest_user_range((GuestAddress){changes}, count * sizeof(DarwinKevent)) ||
        !guest_user_range((GuestAddress){receipts}, capacity * sizeof(DarwinKevent)))
        return -LINUX_EINVAL;
    int written = 0;
    for (uint64_t i = 0; i < count; ++i) {
        DarwinKevent event;
        if (guest_copy_in(task->process->memory, changes + i * sizeof(event), &event, sizeof(event)))
            return -LINUX_EFAULT;
        int result = workqueue_event_change(&task->process->darwin.workqueue, darwin, event);
        if (!result && !(event.flags & EV_RECEIPT)) continue;
        if ((uint64_t)written == capacity) return result ? result : -LINUX_ENOMEM;
        event.flags = EV_ERROR;
        event.data = result ? darwin_abi_errno(-result) : 0;
        if (guest_copy_out(task->process->memory, receipts + (uint64_t)written * sizeof(event), &event, sizeof(event)))
            return -LINUX_EFAULT;
        ++written;
    }
    return written;
}

static int dispatch_pending_event(KernelTask *task, const GuestHost *host, const DarwinHost *darwin) {
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
    DarwinWorkqueueEvent *event = pending_event(queue);
    if (!event) return 0;
    if (queue->idle) {
        kernel_blocker_signal(&queue->idle->blocker, 0);
    } else if (queue->workers < WORKQ_WORKERS_MAX) {
        int error = spawn_worker(task, host, darwin, 4, event);
        if (error) return error;
        consume_event(event);
    }
    return 0;
}

void kernel_darwin_memory_pressure(KernelTask *task, const GuestHost *host, const DarwinHost *darwin,
                                   uint32_t notes) {
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
    for (size_t i = 0; i < sizeof(queue->events) / sizeof(queue->events[0]); ++i) {
        DarwinWorkqueueEvent *event = &queue->events[i];
        uint32_t ready = notes & event->subscribed_notes;
        if (event->event.filter != EVFILT_MEMORYSTATUS || !ready) continue;
        event->event.fflags |= ready;
        event->pending = 1;
    }
    dispatch_pending_event(task, host, darwin);
}

static int64_t workqueue_kevent(KernelTask *task, const GuestHost *host, const DarwinHost *darwin,
                                const uint64_t args[8]) {
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
    if (!queue->opened || !darwin->thread_start || !(args[7] & KEVENT_WORKQ) ||
        args[7] & ~(uint64_t)(KEVENT_IMMEDIATE | KEVENT_ERROR_EVENTS | KEVENT_WORKQ))
        return -LINUX_EOPNOTSUPP;
    int changes = workqueue_changes(task, darwin, args[1], args[2], args[3], args[4]);
    if (changes < 0) return changes;
    int result = dispatch_pending_event(task, host, darwin);
    return result ? result : changes;
}

static int64_t set_thread_self(KernelTask *task, const uint64_t args[6]) {
    if (args[0] != SET_SELF || args[3] & ~(uint64_t)(SET_SELF_QOS | SET_SELF_VOUCHER))
        return -LINUX_EOPNOTSUPP;
    if ((args[3] & SET_SELF_QOS) && !priority_qos((uint32_t)args[1])) return -LINUX_EINVAL;
    if ((args[3] & SET_SELF_VOUCHER) && !kernel_darwin_voucher_valid(&task->process->darwin, (uint32_t)args[2]))
        return -LINUX_EINVAL;
    if (args[3] & SET_SELF_QOS) task->darwin.priority = (uint32_t)args[1];
    if (args[3] & SET_SELF_VOUCHER) task->darwin.voucher = (uint32_t)args[2];
    return 0;
}

int64_t kernel_darwin_workqueue(KernelTask *task, const GuestHost *host, const DarwinHost *darwin,
                                int64_t number, const uint64_t args[8], DarwinThreadStart *continuation) {
    DarwinWorkqueue *queue = &task->process->darwin.workqueue;
    if (number == 366) return register_pthread(task, darwin, args);
    if (!queue->pthread_size) return -LINUX_EINVAL;
    if (number == 478) return set_thread_self(task, args);
    if (number == 374) return workqueue_kevent(task, host, darwin, args);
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
    case WORKQ_REQUEST: return request_workers(task, host, darwin, args);
    case WORKQ_KEVENT_RETURN: {
        if (!task->darwin.pthread) return -LINUX_EINVAL;
        int result = workqueue_changes(task, darwin, args[1], args[2], 0, 0);
        return result ? result : return_worker(task, darwin, continuation);
    }
    case WORKQ_RETURN: return return_worker(task, darwin, continuation);
    default: return -LINUX_EOPNOTSUPP;
    }
}

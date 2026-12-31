// Mach semaphores: the count and waiters of a port in one process, or the shared count of a backing
// object once the instance holds it, and the traps and requests over them.

#include "personality/darwin/mach.h"
#include "core/linux_errno.h"
#include "core/event/waiter.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/task/clock.h"
#include "core/task/task.h"

typedef struct DarwinSemaphoreWait {
    struct DarwinSemaphoreWait *next;
    KernelThreadBlocker blocker;
    int result;
} DarwinSemaphoreWait;

void darwin_semaphore_finish(DarwinPort *port, int result) {
    DarwinSemaphoreWait *wait = port->waiters;
    port->waiters = wait->next;
    wait->result = result;
    kernel_blocker_signal(&wait->blocker, 0);
}

static _Atomic int32_t *darwin_semaphore_shared_view(Instance *instance, DarwinPort *port) {
    if (port->semaphore_view) return (_Atomic int32_t *)port->semaphore_view;
    if (!instance || !instance->objects || !instance->fetch_handle || !kernel_object_valid(port->object)) return NULL;
    KernelObjectKey key;
    if (kernel_object_key(instance->objects, port->object, &key) || key.kind != KERNEL_OBJECT_BACKED_SEMAPHORE) return NULL;
    int64_t fd = -1;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &fd)) return NULL;
    size_t sz = (size_t)key.key[1];
    void *view = host_memory_map(fd, sz);
    host_memory_close(fd);
    if (!view) return NULL;
    port->semaphore_view = view;
    port->semaphore_size = sz;
    return (_Atomic int32_t *)view;
}

static int darwin_semaphore_shared_try_take(Instance *instance, DarwinPort *port, int32_t *out_taken) {
    *out_taken = 0;
    _Atomic int32_t *view = darwin_semaphore_shared_view(instance, port);
    if (!view) return 0;
    int32_t cur = atomic_load_explicit(view, memory_order_acquire);
    while (cur > 0) {
        if (atomic_compare_exchange_weak_explicit(view, &cur, cur - 1, memory_order_acq_rel, memory_order_acquire)) {
            *out_taken = 1;
            break;
        }
    }
    return 1;
}

static int darwin_semaphore_shared_signal(Instance *instance, DarwinPort *port) {
    _Atomic int32_t *view = darwin_semaphore_shared_view(instance, port);
    if (!view) return 0;
    int32_t cur = atomic_load_explicit(view, memory_order_acquire);
    while (cur < INT32_MAX &&
           !atomic_compare_exchange_weak_explicit(view, &cur, cur + 1, memory_order_acq_rel, memory_order_acquire)) {}
    return 1;
}

static int darwin_semaphore_wait(const DarwinHost *darwin, DarwinAbiState *state, DarwinPort *port, int64_t deadline) {
shared_retry:
    if (kernel_object_valid(port->object) && state && state->memory_instance) {
        int64_t poll_ns = 1000000; // 1ms initial cross-process poll, backing off to 10ms
        for (;;) {
            int32_t taken = 0;
            if (!darwin_semaphore_shared_try_take(state->memory_instance, port, &taken)) break;
            if (taken) return DARWIN_KERN_SUCCESS;
            if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;
            int64_t now = kernel_clock_monotonic_ns();
            if (deadline >= 0 && now >= deadline) return DARWIN_KERN_OPERATION_TIMED_OUT;
            int64_t slice = now + poll_ns;
            if (poll_ns < 10000000) poll_ns = poll_ns * 2 > 10000000 ? 10000000 : poll_ns * 2;
            if (deadline >= 0 && deadline < slice) slice = deadline;
            DarwinSemaphoreWait wait = {.result = -1};
            kernel_blocker_init(&wait.blocker);
            DarwinSemaphoreWait **tail = &port->waiters;
            while (*tail) tail = &(*tail)->next;
            *tail = &wait;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            int status = kernel_blocker_wait_interruptible(&wait.blocker, slice);
            kernel_darwin_wait_lock(kernel_current, darwin);
            if (wait.result == -1) {
                DarwinSemaphoreWait **entry = &port->waiters;
                while (*entry && *entry != &wait) entry = &(*entry)->next;
                if (*entry) *entry = wait.next;
                kernel_blocker_destroy(&wait.blocker);
                if (status != -LINUX_ETIMEDOUT) {
                    return (kernel_current && atomic_load_explicit(&kernel_current->process->freezing, memory_order_acquire))
                               ? -LINUX_ERESTARTNOINTR
                               : DARWIN_KERN_ABORTED;
                }
                continue;
            }
            kernel_blocker_destroy(&wait.blocker);
            return wait.result;
        }
    }
    if (port->count) {
        --port->count;
        return DARWIN_KERN_SUCCESS;
    }
    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;

    DarwinSemaphoreWait wait = {.result = -1};
    kernel_blocker_init(&wait.blocker);
    DarwinSemaphoreWait **tail = &port->waiters;
    while (*tail) tail = &(*tail)->next;
    *tail = &wait;
    kernel_darwin_wait_unlock(kernel_current, darwin);
    int status = kernel_blocker_wait_interruptible(&wait.blocker, deadline);
    kernel_darwin_wait_lock(kernel_current, darwin);
    if (wait.result == -1) {
        DarwinSemaphoreWait **entry = &port->waiters;
        while (*entry && *entry != &wait) entry = &(*entry)->next;
        if (*entry) *entry = wait.next;
        wait.result = status == -LINUX_ETIMEDOUT ? DARWIN_KERN_OPERATION_TIMED_OUT
                    : (kernel_current && atomic_load_explicit(&kernel_current->process->freezing, memory_order_acquire))
                          ? -LINUX_ERESTARTNOINTR
                          : DARWIN_KERN_ABORTED;
    }
    kernel_blocker_destroy(&wait.blocker);
    if (wait.result == -2) goto shared_retry; // promoted to shared while sleeping
    return wait.result;
}

int darwin_semaphore_trap(const DarwinHost *darwin, DarwinAbiState *state,
                                 int64_t number, const uint64_t args[8]) {
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_SEMAPHORE) return DARWIN_KERN_INVALID_NAME;
    if (number == -33) {
        if (port->waiters) {
            darwin_semaphore_finish(port, DARWIN_KERN_SUCCESS);
        } else if (kernel_object_valid(port->object) && state->memory_instance) {
            darwin_semaphore_shared_signal(state->memory_instance, port);
        } else {
            if (port->count == INT32_MAX) return DARWIN_KERN_NO_SPACE;
            ++port->count;
        }
        return DARWIN_KERN_SUCCESS;
    }

    int64_t deadline = -1;
    if (number == -38) {
        uint32_t sec = (uint32_t)args[1];
        int32_t nsec = (int32_t)args[2];
        if (nsec < 0 || nsec >= 1000000000) return DARWIN_KERN_INVALID_ARGUMENT;
        int64_t duration = (int64_t)sec * 1000000000 + (int64_t)nsec;
        int64_t now = kernel_clock_monotonic_ns();
        deadline = now > INT64_MAX - duration ? INT64_MAX : now + duration;
    }
    return darwin_semaphore_wait(darwin, state, port, deadline);
}

int darwin_semwait_signal(const DarwinHost *darwin, DarwinAbiState *state, const uint64_t args[8]) {
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_SEMAPHORE) return -LINUX_EINVAL;
    const int64_t sec = (int64_t)args[4];
    const int32_t nsec = (int32_t)args[5];
    const int64_t billion = 1000000000;
    int64_t deadline = -1;
    if (args[2]) {
        if (sec < 0 || nsec < 0 || nsec >= billion) return -LINUX_EINVAL;
        int64_t limit = sec > (INT64_MAX - nsec) / billion ? INT64_MAX : sec * billion + nsec;
        if (!args[3]) {
            int64_t wall = kernel_clock_realtime_ns();
            limit = limit > wall ? limit - wall : 0;
        }
        int64_t now = kernel_clock_monotonic_ns();
        deadline = limit > INT64_MAX - now ? INT64_MAX : now + limit;
    }
    if (args[1]) {
        uint64_t unlock[8] = {args[1]};
        if (darwin_semaphore_trap(darwin, state, -33, unlock)) return -LINUX_EINVAL;
    }
    switch (darwin_semaphore_wait(darwin, state, port, deadline)) {
    case DARWIN_KERN_SUCCESS: return 0;
    case DARWIN_KERN_OPERATION_TIMED_OUT: return -LINUX_ETIMEDOUT;
    case DARWIN_KERN_ABORTED: return -LINUX_EINTR;
    default: return -LINUX_EINVAL;
    }
}

// Lazily promote a process-local semaphore to a cross-process shared-memory backing
// only when its send right is actually exported over a Mach channel. Keeping the
// mapped view cached avoids a follow-up broker fetch_handle + mmap on first use.
int darwin_semaphore_promote_shared(KernelTask *task, DarwinAbiState *state, DarwinPort *port) {
    if (!port || port->kind != DARWIN_PORT_SEMAPHORE) return MACH_SEND_INVALID_RIGHT;
    if (kernel_object_valid(port->object)) return DARWIN_KERN_SUCCESS;
    Instance *instance = task ? task->process->instance : NULL;
    if (!instance || !instance->objects || !instance->hold_handle || !instance->fetch_handle)
        return DARWIN_KERN_NO_SPACE;
    const GuestMemory *memory = task->process->memory;
    size_t page_size = memory ? (size_t)memory->page_size : 16384u;
    int64_t handle = -1;
    if (host_memory_create(page_size, &handle)) return DARWIN_KERN_NO_SPACE;
    _Atomic int32_t *view = host_memory_map(handle, page_size);
    int err = view ? host_memory_grow(handle, view, 0, page_size) : -LINUX_ENOMEM;
    if (!err) atomic_store_explicit(view, (int32_t)port->count, memory_order_release);
    KernelObjectKey key;
    KernelObjectId obj_id = {0};
    if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_SEMAPHORE,
                                                     handle, page_size, &key, &obj_id);
    host_memory_close(handle);
    if (!err && !kernel_object_backing_reference(instance->objects, obj_id)) {
        kernel_object_put(instance->objects, obj_id);
        port->object = obj_id;
        port->semaphore_view = (void *)view;
        port->semaphore_size = page_size;
        state->memory_instance = instance;
        while (port->waiters) darwin_semaphore_finish(port, -2);
        return DARWIN_KERN_SUCCESS;
    }
    if (view) host_memory_unmap((void *)view, page_size);
    if (kernel_object_valid(obj_id)) kernel_object_put(instance->objects, obj_id);
    return DARWIN_KERN_NO_SPACE;
}

int darwin_semaphore_create(KernelTask *task, const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                            uint32_t local, uint32_t sent, uint32_t capacity) {
    (void)task;
    if (sent != sizeof(DarwinSemaphoreRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinSemaphoreRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinMachPortReply), GUEST_WRITE) !=
            sizeof(DarwinMachPortReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if ((request.policy & ~0x87) || request.value < 0) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    int error = darwin_port_reply(memory, address, local, name, 3518);
    if (error) {
        darwin_port_clear(state, port);
        return error;
    }
    darwin_port_set_kind(state, port, DARWIN_PORT_SEMAPHORE);
    port->send_refs = 1;
    port->count = request.value;
    return DARWIN_KERN_SUCCESS;
}

int darwin_semaphore_destroy(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                             uint32_t local, uint32_t sent, uint32_t capacity) {
    struct { DarwinMachHeader header; uint32_t count; DarwinMachPortDescriptor semaphore; } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinPort *port = darwin_port(state, request.semaphore.name);
    if (request.count != 1 || request.semaphore.type || request.semaphore.disposition != MACH_MOVE_SEND ||
        !port || port->kind != DARWIN_PORT_SEMAPHORE || !port->send_refs) return MACH_SEND_INVALID_RIGHT;
    DarwinMachStatusReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (guest_copy_out(memory, address, &response, sizeof(response))) return DARWIN_KERN_INVALID_ADDRESS;
    while (port->waiters) darwin_semaphore_finish(port, DARWIN_KERN_TERMINATED);
    if (darwin_object_port(port)) darwin_object_port_drop(state, port);
    else darwin_port_clear(state, port);
    return DARWIN_KERN_SUCCESS;
}

#include "fd_events.h"
#include "rootfs.h"
#include "../core/socket.h"

#include <stdlib.h>
#include <string.h>

typedef struct EventObject {
    struct EventObject *next;
    unsigned flags;
    int queue;
    GuestEventCounter counter;
    GuestFdWatches watches;
} EventObject;

static struct {
    GuestFdTable *files;
    SRWLOCK *fd_lock, *memory_lock;
    CONDITION_VARIABLE ready;
    EventObject *queues;
} events;

int windows_events_is_virtual(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_EVENT;
}

static void close_event(GuestFdResource resource) {
    EventObject *object = resource.metadata;
    if (object->queue) {
        EventObject **link = &events.queues;
        while (*link != object) link = &(*link)->next;
        *link = object->next;
        guest_fd_watch_close(&object->watches, 0);
    }
    free(object);
}

void windows_events_notify(void) {
    WakeAllConditionVariable(&events.ready);
}

static void remove_file_interests(const GuestFileDescription *file) {
    for (EventObject *object = events.queues; object; object = object->next)
        guest_fd_watch_close(&object->watches, file);
    windows_events_notify();
}

void windows_events_init(GuestFdTable *files, SRWLOCK *fd_lock, SRWLOCK *memory_lock) {
    events.files = files;
    events.fd_lock = fd_lock;
    events.memory_lock = memory_lock;
    InitializeConditionVariable(&events.ready);
    files->on_file_destroy = remove_file_interests;
}

static int attach(void *queue, GuestFdWatch *watch, GuestFdResource source) {
    (void)queue;
    (void)watch;
    if (windows_events_is_virtual(source)) return ((EventObject *)source.metadata)->queue ? -22 : 0;
    if (guest_socket_resource(source)) return 0;
    return !windows_rootfs_is_file(source) && GetFileType((HANDLE)source.handle) == FILE_TYPE_PIPE ? 0 : -1;
}

static int64_t add_object(uint32_t initial, unsigned flags, int queue) {
    unsigned valid = GUEST_EVENT_CLOEXEC;
    if (!queue) valid |= GUEST_EVENT_NONBLOCK | GUEST_EVENT_SEMAPHORE;
    if (flags & ~valid) return -22;
    EventObject *object = calloc(1, sizeof(*object));
    if (!object) return -12;
    object->flags = flags;
    object->queue = queue;
    object->counter = (GuestEventCounter){initial, !!(flags & GUEST_EVENT_SEMAPHORE)};
    if (queue) {
        object->watches = (GuestFdWatches){.attach = attach, .queue = object};
        object->next = events.queues;
        events.queues = object;
    }
    return guest_fd_add(events.files, (GuestFdResource){
                            .metadata = object, .kind = GUEST_FILE_EVENT, .close = close_event},
                        flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

static int64_t create(unsigned flags) { return add_object(0, flags, 1); }
static int64_t counter(uint32_t initial, unsigned flags) { return add_object(initial, flags, 0); }

static int queue_for(int fd, EventObject **queue) {
    const GuestFdResource *value = guest_fd_get(events.files, fd);
    if (!value) return -9;
    if (!windows_events_is_virtual(*value) || !((EventObject *)value->metadata)->queue) return -22;
    *queue = value->metadata;
    return 0;
}

static int64_t control(int fd, int operation, int source, GuestFdEvent event) {
    EventObject *queue;
    int error = queue_for(fd, &queue);
    if (error) return error;
    error = guest_fd_watch_control(&queue->watches, events.files, operation, source, event);
    if (!error) windows_events_notify();
    return error;
}

static uint32_t readiness(const GuestFdWatch *watch) {
    const GuestFdResource *source = guest_file_resource(watch->file);
    if (windows_events_is_virtual(*source))
        return guest_event_counter_ready(((EventObject *)source->metadata)->counter);
    if (guest_socket_resource(*source)) return guest_socket_poll(*source, watch->event.flags);
    DWORD available;
    if (PeekNamedPipe((HANDLE)source->handle, NULL, 0, NULL, &available, NULL))
        return available ? GUEST_EVENT_IN : 0;
    DWORD error = GetLastError();
    if (error == ERROR_ACCESS_DENIED) return GUEST_EVENT_OUT;
    return error == ERROR_BROKEN_PIPE ? GUEST_EVENT_HUP : GUEST_EVENT_ERR;
}

static int wait_for_change(DWORD milliseconds) {
    ReleaseSRWLockShared(events.memory_lock);
    BOOL ok = SleepConditionVariableSRW(&events.ready, events.fd_lock, milliseconds, 0);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    ReleaseSRWLockExclusive(events.fd_lock);
    AcquireSRWLockShared(events.memory_lock);
    AcquireSRWLockExclusive(events.fd_lock);
    return error && error != ERROR_TIMEOUT ? -5 : 0;
}

static int64_t wait_events(int fd, GuestFdEvent *output, size_t capacity, int milliseconds) {
    EventObject *queue;
    int error = queue_for(fd, &queue);
    if (error) return error;
    GuestFileDescription *file = guest_fd_acquire(events.files, fd);
    uint64_t deadline = milliseconds < 0 ? UINT64_MAX : GetTickCount64() + (unsigned)milliseconds;
    size_t count = 0;
    for (;;) {
        int poll_native = 0;
        for (const GuestFdWatch *watch = queue->watches.head; watch && count < capacity; watch = watch->next) {
            const GuestFdResource *source = guest_file_resource(watch->file);
            if (!windows_events_is_virtual(*source)) poll_native = 1;
            GuestFdEvent ready = guest_fd_watch_event(watch, readiness(watch));
            if (ready.flags) output[count++] = ready;
        }
        uint64_t now = GetTickCount64();
        if (count || now >= deadline) break;
        DWORD duration = deadline == UINT64_MAX ? INFINITE : (DWORD)(deadline - now);
        if (poll_native && duration > 5) duration = 5;
        error = wait_for_change(duration);
        if (error) break;
    }
    guest_file_release(file);
    return error ? error : (int64_t)count;
}

int64_t windows_events_io(GuestFdResource resource, GuestAddress address, size_t size,
                          int writing, const GuestMemory *memory) {
    EventObject *object = resource.metadata;
    uint64_t value;
    if (object->queue || size < sizeof(value)) return -22;
    void *buffer = (void *)(uintptr_t)address.value;
    if (writing) memcpy(&value, buffer, sizeof(value));
    int error;
    for (;;) {
        if (!writing && guest_memory_prefix(memory, address, sizeof(value), GUEST_WRITE) != sizeof(value)) {
            error = -14;
            break;
        }
        error = writing ? guest_event_counter_write(&object->counter, value) :
                          guest_event_counter_read(&object->counter, &value);
        if (error != -11 || (object->flags & GUEST_EVENT_NONBLOCK)) break;
        error = wait_for_change(INFINITE);
        if (error) break;
    }
    if (!error) {
        if (!writing) memcpy(buffer, &value, sizeof(value));
        windows_events_notify();
    }
    return error ? error : (int64_t)sizeof(value);
}

int64_t windows_events_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    EventObject *object = resource.metadata;
    if (command == 3) return object->queue ? 2 : 2 | (object->flags & GUEST_EVENT_NONBLOCK);
    if (command != 4 || object->queue) return -22;
    object->flags = (object->flags & ~GUEST_EVENT_NONBLOCK) | (value & GUEST_EVENT_NONBLOCK);
    windows_events_notify();
    return 0;
}

const GuestFdEventOps windows_fd_events = {.create = create, .counter = counter, .control = control, .wait = wait_events};

#include "core/fd/fd_events.h"

#include <stdlib.h>

enum { LINUX_ENOENT = 2, LINUX_EBADF = 9, LINUX_EAGAIN = 11, LINUX_ENOMEM = 12,
       LINUX_EEXIST = 17, LINUX_EINVAL = 22 };

static void remove_watch(GuestFdWatches *watches, GuestFdWatch **link) {
    GuestFdWatch *watch = *link;
    *link = watch->next;
    if (watches->detach) watches->detach(watches->queue, watch);
    free(watch);
}

int guest_fd_watch_control(GuestFdWatches *watches, const GuestFdTable *files,
                           int operation, int fd, GuestFdEvent event) {
    const GuestFileDescription *file = guest_fd_file(files, fd);
    if (!file) return -LINUX_EBADF;
    GuestFdWatch **link = &watches->head;
    while (*link && ((*link)->fd != fd || (*link)->file != file))
        link = &(*link)->next;
    if (operation == GUEST_EVENT_ADD) {
        if (*link) return -LINUX_EEXIST;
    } else if (operation == GUEST_EVENT_MOD || operation == GUEST_EVENT_DEL) {
        if (!*link) return -LINUX_ENOENT;
        if (operation == GUEST_EVENT_DEL) {
            remove_watch(watches, link);
            return 0;
        }
    } else {
        return -LINUX_EINVAL;
    }
    uint32_t allowed = GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP |
                       GUEST_EVENT_RDHUP | watches->additional_flags;
    if (event.flags & ~allowed)
        return -LINUX_EINVAL;
    GuestFdWatch *watch = malloc(sizeof(*watch));
    if (!watch) return -LINUX_ENOMEM;
    *watch = (GuestFdWatch){.fd = fd, .file = file, .event = event,
                           .token = ++watches->next_token};
    int error = watches->attach(watches->queue, watch, *guest_file_resource(file));
    if (error) {
        free(watch);
        return error;
    }
    if (*link) remove_watch(watches, link);
    watch->next = watches->head;
    watches->head = watch;
    return 0;
}

void guest_fd_watch_close(GuestFdWatches *watches, const GuestFileDescription *file) {
    GuestFdWatch **link = &watches->head;
    while (*link) {
        if (!file || (*link)->file == file) remove_watch(watches, link);
        else link = &(*link)->next;
    }
}

const GuestFdWatch *guest_fd_watch_find(const GuestFdWatches *watches, uintptr_t token) {
    for (const GuestFdWatch *watch = watches->head; watch; watch = watch->next)
        if (watch->token == token) return watch;
    return NULL;
}

GuestFdEvent guest_fd_watch_event(const GuestFdWatch *watch, uint32_t flags) {
    return (GuestFdEvent){
        .flags = flags & (watch->event.flags | GUEST_EVENT_ERR | GUEST_EVENT_HUP),
        .data = watch->event.data,
    };
}

uint32_t guest_event_counter_ready(GuestEventCounter counter) {
    return (counter.value ? GUEST_EVENT_IN : 0) |
           (counter.value < UINT64_MAX - 1 ? GUEST_EVENT_OUT : 0);
}

int guest_event_counter_read(GuestEventCounter *counter, uint64_t *value) {
    if (!counter->value) return -LINUX_EAGAIN;
    *value = counter->semaphore ? 1 : counter->value;
    counter->value -= *value;
    return 0;
}

int guest_event_counter_write(GuestEventCounter *counter, uint64_t value) {
    if (value == UINT64_MAX) return -LINUX_EINVAL;
    if (value > UINT64_MAX - 1 - counter->value) return -LINUX_EAGAIN;
    counter->value += value;
    return 0;
}

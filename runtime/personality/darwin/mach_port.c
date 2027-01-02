// The Mach port name space of a process: the table of names (DarwinAbiState.port_pages) and every index
// over it (by name, channel, kind and set; the free slots; the ready, armed-timer and active-channel
// marks), and finding or making the name of a right the process is given. The other Mach files change the
// indices through this one; fork, exec and exit (syscall.c) take the whole table down. What a guest may
// do to a right is mach_right.c's.

#include "personality/darwin/mach.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

DarwinPort *darwin_port_at(DarwinAbiState *state, size_t index) {
    return &state->port_pages[index / DARWIN_PORT_PAGE][index % DARWIN_PORT_PAGE];
}

// Port names advance by four, independently of slot reuse. A hint avoids
// scanning all pages for a hot name. A stale hint or hash collision has
// no authority: the live port must still have the complete requested name.
static size_t darwin_port_bucket(const DarwinAbiState *state, uint32_t name) {
    _Static_assert(DARWIN_PORTS < UINT16_MAX, "1-based port index must fit in uint16_t");
    return (size_t)(((name >> 2) * 0x9e3779b1u) >> 21) &
           ((sizeof(state->port_name_head) / sizeof(state->port_name_head[0])) - 1);
}

static inline void darwin_port_link_name(DarwinAbiState *state, DarwinPort *port) {
    size_t bucket = darwin_port_bucket(state, port->name);
    port->name_next = state->port_name_head[bucket];
    state->port_name_head[bucket] = (uint16_t)(port->slot + 1u);
}

static inline void darwin_port_unlink_name(DarwinAbiState *state, DarwinPort *port) {
    if (!port->name) return;
    size_t bucket = darwin_port_bucket(state, port->name);
    uint16_t target = (uint16_t)(port->slot + 1u);
    uint16_t *link = &state->port_name_head[bucket];
    while (*link) {
        if (*link == target) {
            *link = port->name_next;
            port->name_next = 0;
            return;
        }
        link = &darwin_port_at(state, *link - 1u)->name_next;
    }
}

void darwin_port_link_set(DarwinAbiState *state, DarwinPort *set) {
    set->set_next = state->port_set_head;
    state->port_set_head = (uint16_t)(set->slot + 1u);
}

void darwin_port_unlink_set(DarwinAbiState *state, DarwinPort *set) {
    uint16_t target = (uint16_t)(set->slot + 1u);
    uint16_t *link = &state->port_set_head;
    while (*link) {
        if (*link == target) {
            *link = set->set_next;
            set->set_next = 0;
            return;
        }
        link = &darwin_port_at(state, *link - 1u)->set_next;
    }
}

static inline size_t darwin_channel_bucket(const DarwinAbiState *state, uint32_t channel) {
    return (size_t)((channel * 0x9e3779b1u) >> 24) &
           ((sizeof(state->channel_head) / sizeof(state->channel_head[0])) - 1);
}

static inline void darwin_port_link_channel(DarwinAbiState *state, DarwinPort *port) {
    if (!state || !port->channel) return;
    size_t bucket = darwin_channel_bucket(state, port->channel);
    port->channel_next = state->channel_head[bucket];
    state->channel_head[bucket] = (uint16_t)(port->slot + 1u);
}

static inline void darwin_port_unlink_channel(DarwinAbiState *state, DarwinPort *port) {
    if (!port->channel) return;
    size_t bucket = darwin_channel_bucket(state, port->channel);
    uint16_t target = (uint16_t)(port->slot + 1u);
    uint16_t *link = &state->channel_head[bucket];
    while (*link) {
        if (*link == target) {
            *link = port->channel_next;
            port->channel_next = 0;
            return;
        }
        link = &darwin_port_at(state, *link - 1u)->channel_next;
    }
}

static inline uint16_t *darwin_port_kind_head(DarwinAbiState *state, uint32_t kind) {
    switch (kind) {
    case DARWIN_PORT_SURFACE:
    case DARWIN_PORT_MEMORY_ENTRY:
    case DARWIN_PORT_FILEPORT:
    case DARWIN_PORT_SEMAPHORE: return &state->object_port_head;
    case DARWIN_PORT_SERVICE: return &state->service_port_head;
    case DARWIN_PORT_IOKIT: return &state->iokit_port_head;
    case DARWIN_PORT_TASK_NAME: return &state->task_port_head;
    default: return NULL;
    }
}

static inline void darwin_port_unlink_kind(DarwinAbiState *state, DarwinPort *port) {
    uint16_t *head = darwin_port_kind_head(state, port->kind);
    if (!head) return;
    uint16_t target = (uint16_t)(port->slot + 1u);
    uint16_t *link = head;
    while (*link) {
        if (*link == target) {
            *link = port->kind_next;
            port->kind_next = 0;
            return;
        }
        link = &darwin_port_at(state, *link - 1u)->kind_next;
    }
}

void darwin_port_set_kind(DarwinAbiState *state, DarwinPort *port, uint32_t kind) {
    if (port->kind == kind) return;
    darwin_port_cache_evict(state, port->name);
    darwin_port_unlink_kind(state, port);
    port->kind = kind;
    uint16_t *head = darwin_port_kind_head(state, kind);
    if (head) {
        port->kind_next = *head;
        *head = (uint16_t)(port->slot + 1u);
    }
}

void darwin_port_mark_ready(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->ready_ports[slot >> 6];
    if (!(*w & bit)) {
        *w |= bit;
        ++state->ready_port_count;
    }
}

void darwin_port_clear_ready(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->ready_ports[slot >> 6];
    if (*w & bit) {
        *w &= ~bit;
        if (state->ready_port_count) --state->ready_port_count;
    }
}

void darwin_port_mark_timer_armed(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->armed_timers[slot >> 6];
    if (!(*w & bit)) {
        *w |= bit;
        ++state->armed_timer_count;
    }
}

void darwin_port_clear_timer_armed(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->armed_timers[slot >> 6];
    if (*w & bit) {
        *w &= ~bit;
        if (state->armed_timer_count) --state->armed_timer_count;
    }
}

static inline void darwin_bind_channel_owner(DarwinAbiState *state, const DarwinPort *port) {
    if (!state || !port || !port->channel || !port->channel_owner) return;
    uint32_t cidx = (port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
    if (cidx < KERNEL_CHANNELS) state->channel_owner_slot[cidx] = (uint16_t)(port->slot + 1u);
}

static inline void darwin_unbind_channel_owner(DarwinAbiState *state, const DarwinPort *port) {
    if (!state || !port || !port->channel) return;
    uint32_t cidx = (port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
    if (cidx < KERNEL_CHANNELS && state->channel_owner_slot[cidx] == (uint16_t)(port->slot + 1u))
        state->channel_owner_slot[cidx] = 0;
}

void darwin_track_channel_port(DarwinAbiState *state, DarwinPort *port) {
    if (!port) return;
    darwin_bind_channel_owner(state, port);
    if (port->active_channel_pos) return;
    if (state->active_channel_count == state->active_channel_cap) {
        size_t next_cap = state->active_channel_cap ? state->active_channel_cap * 2 : 32;
        uint32_t *next = realloc(state->active_channel_ports, next_cap * sizeof(*next));
        if (!next) {
            state->mach_poll_dirty = 1;
            return;
        }
        state->active_channel_ports = next;
        state->active_channel_cap = next_cap;
    }
    state->active_channel_ports[state->active_channel_count] = port->slot;
    port->active_channel_pos = (uint16_t)(++state->active_channel_count);
}

// Takes entry `pos` out of active_channel_ports: the last one moves into its place.
void darwin_drop_active_channel(DarwinAbiState *state, size_t pos) {
    const size_t last = --state->active_channel_count;
    if (pos == last) return;
    const uint32_t moved = state->active_channel_ports[last];
    state->active_channel_ports[pos] = moved;
    if (moved < state->port_slots) darwin_port_at(state, moved)->active_channel_pos = (uint16_t)(pos + 1u);
}

void darwin_untrack_channel_port(DarwinAbiState *state, DarwinPort *port) {
    if (!port) return;
    darwin_unbind_channel_owner(state, port);
    if (!port->active_channel_pos) return;
    size_t pos = (size_t)(port->active_channel_pos - 1u);
    port->active_channel_pos = 0;
    if (pos < state->active_channel_count) darwin_drop_active_channel(state, pos);
}

void darwin_port_clear(DarwinAbiState *state, DarwinPort *port) {
    if (!port || !port->name) return;
    darwin_port_cache_evict(state, port->name);
    if (port->semaphore_view) {
        host_memory_unmap(port->semaphore_view, port->semaphore_size);
        port->semaphore_view = NULL;
        port->semaphore_size = 0;
    }
    uint32_t slot = port->slot;
    darwin_untrack_channel_port(state, port);
    darwin_port_clear_ready(state, slot);
    darwin_port_clear_timer_armed(state, slot);
    darwin_port_unlink_name(state, port);
    darwin_port_unlink_channel(state, port);
    if (port->members) darwin_port_unlink_set(state, port);
    darwin_port_unlink_kind(state, port);
    *port = (DarwinPort){0};
    port->name_next = state->free_port_head;
    state->free_port_head = (uint16_t)(slot + 1u);
}

void darwin_port_replace_keep_name(DarwinAbiState *state, DarwinPort *port, DarwinPort replacement) {
    darwin_port_cache_evict(state, port->name);
    uint16_t saved_name_next = port->name_next;
    uint32_t old_channel = port->channel;
    uint16_t saved_channel_next = port->channel_next;
    darwin_untrack_channel_port(state, port);
    darwin_port_clear_ready(state, port->slot);
    darwin_port_clear_timer_armed(state, port->slot);
    if (port->members) darwin_port_unlink_set(state, port);
    darwin_port_unlink_kind(state, port);
    if (old_channel && replacement.channel != old_channel) darwin_port_unlink_channel(state, port);
    replacement.name_next = saved_name_next;
    replacement.active_channel_pos = 0;
    if (old_channel && replacement.channel == old_channel) replacement.channel_next = saved_channel_next;
    *port = replacement;
    if (port->messages) darwin_port_mark_ready(state, port->slot);
    if (port->timer == DARWIN_TIMER_ARMED) darwin_port_mark_timer_armed(state, port->slot);
    if (replacement.channel && replacement.channel != old_channel) darwin_port_link_channel(state, port);
    if (port->channel_owner || port->dead_name_notify || port->send_possible_notify ||
        port->send_possible_armed || port->no_senders_notify)
        darwin_track_channel_port(state, port);
    uint16_t *head = darwin_port_kind_head(state, port->kind);
    if (head) {
        port->kind_next = *head;
        *head = (uint16_t)(port->slot + 1u);
    }
}

void darwin_rebuild_port_indices(DarwinAbiState *state) {
    memset(state->port_name_head, 0, sizeof(state->port_name_head));
    memset(state->channel_head, 0, sizeof(state->channel_head));
    memset(state->channel_owner_slot, 0, sizeof(state->channel_owner_slot));
    state->free_port_head = 0;
    state->port_set_head = 0;
    state->object_port_head = 0;
    state->service_port_head = 0;
    state->iokit_port_head = 0;
    state->task_port_head = 0;
    state->active_channel_count = 0;
    state->notify_watch_count = 0;
    memset(state->ready_ports, 0, sizeof(state->ready_ports));
    memset(state->armed_timers, 0, sizeof(state->armed_timers));
    memset(state->live_thread_cache, 0, sizeof(state->live_thread_cache));
    memset(state->ulock_waiters, 0, sizeof(state->ulock_waiters));
    memset(state->sink_port_cache, 0, sizeof(state->sink_port_cache));
    memset(state->receive_port_cache, 0, sizeof(state->receive_port_cache));
    state->ready_port_count = 0;
    state->armed_timer_count = 0;
    for (uint32_t i = state->port_slots; i > 0; --i) {
        uint32_t slot = i - 1u;
        DarwinPort *port = darwin_port_at(state, slot);
        port->name_next = port->channel_next = port->set_next = port->kind_next = port->active_channel_pos = 0;
        if (port->name) {
            port->slot = slot;
            if (port->messages) darwin_port_mark_ready(state, slot);
            if (port->timer == DARWIN_TIMER_ARMED) darwin_port_mark_timer_armed(state, slot);
            darwin_port_link_name(state, port);
            darwin_port_link_channel(state, port);
            darwin_bind_channel_owner(state, port);
            if (port->channel_owner || port->dead_name_notify || port->send_possible_notify ||
                port->send_possible_armed || port->no_senders_notify)
                darwin_track_channel_port(state, port);
            if (port->dead_name_notify || port->send_possible_notify || port->send_possible_armed ||
                port->no_senders_notify)
                ++state->notify_watch_count;
            if (port->members) darwin_port_link_set(state, port);
            if (port->kind == DARWIN_PORT_THREAD)
                __atomic_store_n(&state->live_thread_cache[(port->name >> 2) & 63u], port->name, __ATOMIC_RELEASE);
            uint16_t *head = darwin_port_kind_head(state, port->kind);
            if (head) {
                port->kind_next = *head;
                *head = (uint16_t)(slot + 1u);
            }
        } else {
            port->name_next = state->free_port_head;
            state->free_port_head = (uint16_t)(slot + 1u);
        }
    }
}

DarwinPort *darwin_port(DarwinAbiState *state, uint32_t name) {
    if (!name) return NULL;
    uint16_t cur = state->port_name_head[darwin_port_bucket(state, name)];
    while (cur) {
        DarwinPort *port = darwin_port_at(state, (size_t)(cur - 1u));
        if (port->name == name) return port;
        cur = port->name_next;
    }
    return NULL;
}

uint32_t darwin_receive_port(DarwinAbiState *state, uint32_t options, uint32_t limit, uint64_t guard) {
    if (state->next_port >= (UINT32_MAX - 0x110u) / 4) return DARWIN_MACH_PORT_NULL;
    uint32_t index;
    if (state->free_port_head) {
        index = (uint32_t)(state->free_port_head - 1u);
        state->free_port_head = darwin_port_at(state, index)->name_next;
    } else {
        index = state->port_slots;
        if (index == DARWIN_PORTS) return DARWIN_MACH_PORT_NULL;
        if (!state->port_pages[index / DARWIN_PORT_PAGE]) {
            DarwinPort *page = calloc(DARWIN_PORT_PAGE, sizeof(*page));
            if (!page) return DARWIN_MACH_PORT_NULL;
            state->port_pages[index / DARWIN_PORT_PAGE] = page;
        }
        ++state->port_slots;
    }
    // libpthread and os_unfair_lock reserve the low two bits of a thread port name.
    uint32_t name = 0x10f + 4 * ++state->next_port;
    DarwinPort *port = darwin_port_at(state, index);
    *port = (DarwinPort){.guard = guard, .name = name, .slot = index, .options = options,
                         .queue_limit = limit, .send_refs = (options & 0x10u) != 0};
    darwin_port_link_name(state, port);
    return name;
}

DarwinPort *kernel_darwin_receive_port(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    return port && port->kind == DARWIN_PORT_RECEIVE ? port : NULL;
}

DarwinPort *kernel_darwin_machport_target(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    return port && (port->kind == DARWIN_PORT_RECEIVE || port->kind == DARWIN_PORT_SET) ? port : NULL;
}

int darwin_mach_export(KernelTask *task, DarwinPort *port) {
    if (port->channel) return DARWIN_KERN_SUCCESS;
    Instance *instance = task->process->instance;
    if (!instance || !instance->channels || !instance->wake || !instance->events)
        return DARWIN_KERN_NOT_SUPPORTED;
    KernelChannels *channels = instance->channels;
    int32_t pid = task->process->pid;
    KernelPidRecord record;
    if (kernel_ptable_get(channels->table, pid, &record)) return DARWIN_KERN_FAILURE;
    int64_t channel = kernel_channel_open_message(channels, pid, record.host);
    if (channel < 0) return DARWIN_KERN_NO_SPACE;
    kernel_darwin_state(task->process)->channels = channels;
    kernel_darwin_state(task->process)->memory_instance = instance;
    port->channel = (uint32_t)channel;
    port->channel_owner = pid;
    darwin_port_link_channel(kernel_darwin_state(task->process), port);
    darwin_track_channel_port(kernel_darwin_state(task->process), port);
    return DARWIN_KERN_SUCCESS;
}

uint32_t darwin_mach_import(DarwinAbiState *state, uint32_t channel, int once) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (port) {
        port->kind = DARWIN_PORT_REMOTE;
        port->channel = channel;
        port->send_once_refs = once;
        darwin_port_link_channel(state, port);
    }
    return name;
}

void darwin_mach_forget_unreferenced(DarwinAbiState *state, DarwinPort *port) {
    if (port->kind != DARWIN_PORT_REMOTE || port->send_refs || port->send_once_refs) return;
    for (size_t i = 0; i < 3; ++i)
        if (state->registered_ports[i] == port->name) return;
    if (port->counted_sender && port->channel && state->channels)
        kernel_channel_sender_drop(state->channels, port->channel);
    darwin_port_clear(state, port);
}

DarwinPort *darwin_mach_send_alias(DarwinAbiState *state, uint32_t channel) {
    if (!channel) return NULL;
    uint16_t cur = state->channel_head[darwin_channel_bucket(state, channel)];
    while (cur) {
        DarwinPort *port = darwin_port_at(state, (size_t)(cur - 1u));
        if (port->channel == channel && !port->send_once_refs) return port;
        cur = port->channel_next;
    }
    return NULL;
}

uint32_t darwin_mach_import_send(DarwinAbiState *state, uint32_t channel) {
    DarwinPort *port = darwin_mach_send_alias(state, channel);
    if (port) {
        if (port->send_refs == UINT16_MAX) return 0;
        ++port->send_refs;
        return port->name;
    }
    uint32_t name = darwin_mach_import(state, channel, 0);
    if (name) {
        DarwinPort *p = darwin_port(state, name);
        p->send_refs = 1;
        if (state->channels) {
            p->counted_sender = 1;
            kernel_channel_sender_add(state->channels, channel);
        }
    }
    return name;
}

int darwin_object_port(const DarwinPort *port) {
    return port->kind == DARWIN_PORT_SURFACE || port->kind == DARWIN_PORT_MEMORY_ENTRY ||
           port->kind == DARWIN_PORT_FILEPORT ||
           (port->kind == DARWIN_PORT_SEMAPHORE && kernel_object_valid(port->object));
}

uint32_t darwin_import_object_port(DarwinAbiState *state, Instance *instance, KernelObjectId object) {
    KernelObjectKey key;
    if (!instance || kernel_object_key(instance->objects, object, &key) ||
        (key.kind != KERNEL_OBJECT_BACKED_SURFACE && key.kind != KERNEL_OBJECT_BACKED_MEMORY &&
         key.kind != KERNEL_OBJECT_BACKED_PORT && key.kind != KERNEL_OBJECT_BACKED_SEMAPHORE)) return 0;
    for (uint16_t cur = state->object_port_head; cur;) {
        DarwinPort *port = darwin_port_at(state, (size_t)(cur - 1u));
        cur = port->kind_next;
        if (darwin_object_port(port) && kernel_object_same(port->object, object)) {
            if (port->send_refs == UINT16_MAX) return 0;
            ++port->send_refs;
            return port->name;
        }
    }
    if (kernel_object_backing_reference(instance->objects, object)) return 0;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) {
        kernel_object_receipt_drop(instance->objects, object);
        return 0;
    }
    DarwinPort *port = darwin_port(state, name);
    darwin_port_set_kind(state, port,
                         key.kind == KERNEL_OBJECT_BACKED_SURFACE   ? DARWIN_PORT_SURFACE :
                         key.kind == KERNEL_OBJECT_BACKED_MEMORY    ? DARWIN_PORT_MEMORY_ENTRY :
                         key.kind == KERNEL_OBJECT_BACKED_SEMAPHORE ? DARWIN_PORT_SEMAPHORE : DARWIN_PORT_FILEPORT);
    port->object = object;
    port->send_refs = 1;
    state->memory_instance = instance;
    return name;
}

void darwin_object_port_drop(DarwinAbiState *state, DarwinPort *port) {
    kernel_object_receipt_drop(state->memory_instance->objects, port->object);
    darwin_port_clear(state, port);
    kernel_instance_reap_backings(state->memory_instance);
}

// A task name denotes one port within the receiving space. Neither PID reuse
// nor distinct identity tokens may collapse into an existing send right.
DarwinPort *darwin_task_send_right(DarwinAbiState *state, uint32_t kind, int32_t pid, uint64_t identity) {
    if (kind == DARWIN_PORT_TASK_NAME && identity) {
        for (uint16_t cur = state->task_port_head; cur;) {
            DarwinPort *port = darwin_port_at(state, (size_t)(cur - 1u));
            cur = port->kind_next;
            if (port->kind != kind || !port->send_refs || port->watch_pid != pid ||
                port->watch_identity != identity) continue;
            if (port->send_refs == UINT16_MAX) return NULL;
            ++port->send_refs;
            return port;
        }
    }
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return NULL;
    DarwinPort *port = darwin_port(state, name);
    darwin_port_set_kind(state, port, kind);
    port->watch_pid = pid;
    port->watch_identity = identity;
    port->send_refs = 1;
    return port;
}

void darwin_task_send_rollback(DarwinAbiState *state, DarwinPort *port) {
    if (!--port->send_refs) darwin_port_clear(state, port);
}

void darwin_rebuild_active_channel_ports(DarwinAbiState *state, int32_t pid) {
    state->active_channel_count = 0;
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        port->active_channel_pos = 0;
        if (port->channel_owner != pid && !port->dead_name_notify && !port->send_possible_notify &&
            !port->send_possible_armed && !port->no_senders_notify)
            continue;
        darwin_track_channel_port(state, port);
    }
}

uint32_t kernel_darwin_thread_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (port) {
        port->kind = DARWIN_PORT_THREAD;
        port->send_refs = 1;
        __atomic_store_n(&state->live_thread_cache[(name >> 2) & 63u], name, __ATOMIC_RELEASE);
    }
    return name;
}

void kernel_darwin_discard_thread_port(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    if (!port || port->kind != DARWIN_PORT_THREAD) return;
    uint32_t slot = (name >> 2) & 63u;
    if (__atomic_load_n(&state->live_thread_cache[slot], __ATOMIC_RELAXED) == name)
        __atomic_store_n(&state->live_thread_cache[slot], 0, __ATOMIC_RELEASE);
    // The thread owns one reference. Outstanding copies in task_threads
    // replies remain deallocatable after the thread has terminated.
    uint32_t copies = port->send_refs ? port->send_refs - 1 : 0;
    if (copies)
        darwin_port_replace_keep_name(state, port,
                                      (DarwinPort){.name = name, .slot = port->slot, .kind = DARWIN_PORT_DEAD,
                                                   .dead_refs = copies});
    else darwin_port_clear(state, port);
}

int kernel_darwin_voucher_valid(DarwinAbiState *state, uint32_t name) {
    const DarwinPort *port = darwin_port(state, name);
    return !name || (port && port->kind == DARWIN_PORT_VOUCHER && port->send_refs);
}

uint32_t *darwin_system_send_refs(DarwinAbiState *state, uint32_t name) {
    switch (name) {
    case DARWIN_BOOTSTRAP: return &state->bootstrap_refs;
    case DARWIN_AUDIT_SESSION: return &state->audit_refs;
    case DARWIN_HOST_SELF: return &state->host_refs;
    case DARWIN_SYSTEM_CLOCK: case DARWIN_CALENDAR_CLOCK:
        return &state->clock_refs[name - DARWIN_SYSTEM_CLOCK];
    default: return NULL;
    }
}

int darwin_port_reply(const GuestMemory *memory, uint64_t address, uint32_t local,
                             uint32_t port, int32_t id) {
    DarwinMachPortReply reply = {
        .header = {.bits = 0x80000000u | (18u << 8), .size = offsetof(DarwinMachPortReply, trailer_type),
                   .local_port = local, .id = id},
        .descriptors = 1, .port = port, .disposition = 17, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

int darwin_channel_reply(KernelTask *task, uint64_t address, uint32_t local, int32_t id,
                         uint32_t channel) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (!channel) return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, id);
    Instance *instance = task->process->instance;
    if (!instance || !instance->channels || kernel_channel_aborted(instance->channels, channel))
        return darwin_port_reply(memory, address, local, UINT32_MAX, id); // MACH_PORT_DEAD
    state->channels = instance->channels;
    state->memory_instance = instance;
    uint32_t name = darwin_mach_import_send(state, channel);
    if (!name) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, name, id);
    if (result) {
        DarwinPort *port = darwin_port(state, name);
        --port->send_refs;
        darwin_mach_forget_unreferenced(state, port);
    }
    return result;
}

DarwinPort *darwin_import_service(DarwinAbiState *state, const DarwinHost *darwin,
                                         uint32_t service_flags, uint32_t endpoint) {
    for (uint16_t cur = state->service_port_head; cur;) {
        DarwinPort *port = darwin_port_at(state, (size_t)(cur - 1u));
        cur = port->kind_next;
        if (port->kind != DARWIN_PORT_SERVICE || port->endpoint != endpoint || port->service_flags != service_flags)
            continue;
        darwin->service_release(endpoint);
        return port->send_refs < UINT16_MAX ? port : NULL;
    }
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) {
        darwin->service_release(endpoint);
        return NULL;
    }
    DarwinPort *port = darwin_port(state, name);
    darwin_port_set_kind(state, port, DARWIN_PORT_SERVICE);
    port->service_flags = service_flags;
    port->endpoint = endpoint;
    return port;
}

// The initial thread has a reserved name. Give it the same port accounting
// as pthread and workqueue threads without changing the name seen by libpthread.
DarwinPort *darwin_thread_right(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    if (!port && name == DARWIN_THREAD_SELF) {
        uint32_t allocated = kernel_darwin_thread_port(state);
        if (!allocated) return NULL;
        port = darwin_port(state, allocated);
        if (!port) return NULL;
        darwin_port_unlink_name(state, port);
        port->name = name;
        darwin_port_link_name(state, port);
    }
    return port && port->kind == DARWIN_PORT_THREAD ? port : NULL;
}

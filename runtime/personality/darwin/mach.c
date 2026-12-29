// Darwin Mach ports, channel IPC transport, local messaging, semaphores/timers, and Mach VM/Task RPCs.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "abi/darwin/bootstrap.h"
#include "abi/darwin/iokit.h"
#include "personality/darwin/surface.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/workqueue.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/shared.h"
#include "core/linux_errno.h"
#include "core/event/futex.h"
#include "core/event/kernel_lock.h"
#include "core/event/waiter.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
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

static inline void darwin_port_link_set(DarwinAbiState *state, DarwinPort *set) {
    set->set_next = state->port_set_head;
    state->port_set_head = (uint16_t)(set->slot + 1u);
}

static inline void darwin_port_unlink_set(DarwinAbiState *state, DarwinPort *set) {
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
    darwin_port_unlink_kind(state, port);
    port->kind = kind;
    uint16_t *head = darwin_port_kind_head(state, kind);
    if (head) {
        port->kind_next = *head;
        *head = (uint16_t)(port->slot + 1u);
    }
}

enum { DARWIN_TIMER_IDLE = 1, DARWIN_TIMER_ARMED };

static inline void darwin_port_mark_ready(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->ready_ports[slot >> 6];
    if (!(*w & bit)) {
        *w |= bit;
        ++state->ready_port_count;
    }
}

static inline void darwin_port_clear_ready(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->ready_ports[slot >> 6];
    if (*w & bit) {
        *w &= ~bit;
        if (state->ready_port_count) --state->ready_port_count;
    }
}

static inline void darwin_port_mark_timer_armed(DarwinAbiState *state, uint32_t slot) {
    uint64_t bit = UINT64_C(1) << (slot & 63u);
    uint64_t *w = &state->armed_timers[slot >> 6];
    if (!(*w & bit)) {
        *w |= bit;
        ++state->armed_timer_count;
    }
}

static inline void darwin_port_clear_timer_armed(DarwinAbiState *state, uint32_t slot) {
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

static void darwin_track_channel_port(DarwinAbiState *state, DarwinPort *port) {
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
static void darwin_drop_active_channel(DarwinAbiState *state, size_t pos) {
    const size_t last = --state->active_channel_count;
    if (pos == last) return;
    const uint32_t moved = state->active_channel_ports[last];
    state->active_channel_ports[pos] = moved;
    if (moved < state->port_slots) darwin_port_at(state, moved)->active_channel_pos = (uint16_t)(pos + 1u);
}

static void darwin_untrack_channel_port(DarwinAbiState *state, DarwinPort *port) {
    if (!port) return;
    darwin_unbind_channel_owner(state, port);
    if (!port->active_channel_pos) return;
    size_t pos = (size_t)(port->active_channel_pos - 1u);
    port->active_channel_pos = 0;
    if (pos < state->active_channel_count) darwin_drop_active_channel(state, pos);
}

void darwin_port_clear(DarwinAbiState *state, DarwinPort *port) {
    if (!port || !port->name) return;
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

static void darwin_port_replace_keep_name(DarwinAbiState *state, DarwinPort *port, DarwinPort replacement) {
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

int darwin_receive_port_create(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                       uint32_t options, uint32_t limit, uint64_t guard, int kind) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t name = darwin_receive_port(state, options, limit, guard);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    if (guest_copy_out(memory, address, &name, sizeof(name))) {
        darwin_port_clear(state, port);
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    darwin_port_set_kind(state, port, kind);
    return DARWIN_KERN_SUCCESS;
}


static int darwin_manages_service_ports(KernelTask *task) {
    return kernel_getpid(task) == 1 && kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_ADMIN);
}

int darwin_port_construct(KernelTask *task, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    enum { CONTEXT_AS_GUARD = 1, QLIMIT = 2, TEMP_OWNER = 4, IMPORTANCE_RECEIVER = 8, INSERT_SEND_RIGHT = 0x10,
           STRICT = 0x20, DENAP_RECEIVER = 0x40, WORK_INTERVAL_PORT = 0x200, CONNECTION_PORT = 0x800, REPLY_PORT = 0x1000,
           PROVISIONAL_REPLY_PORT = 0x4000, CONNECTION_PORT_WITH_PORT_ARRAY = 0x10000 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t options[2];
    if (guest_copy_in(memory, args[1], options, sizeof(options))) return DARWIN_KERN_INVALID_ADDRESS;
    const uint32_t supported = CONTEXT_AS_GUARD | QLIMIT | TEMP_OWNER | IMPORTANCE_RECEIVER | INSERT_SEND_RIGHT |
                               STRICT | DENAP_RECEIVER | DARWIN_MPO_IMMOVABLE_RECEIVE | WORK_INTERVAL_PORT |
                               DARWIN_MPO_SERVICE_PORT | CONNECTION_PORT | REPLY_PORT | DARWIN_MPO_ENFORCE_REPLY_PORT |
                               PROVISIONAL_REPLY_PORT | CONNECTION_PORT_WITH_PORT_ARRAY;
    const uint32_t kind = options[0] & DARWIN_MPO_PORT_TYPE;
    if ((options[0] & ~supported) ||
        (kind && kind != REPLY_PORT && kind != CONNECTION_PORT && kind != DARWIN_MPO_SERVICE_PORT &&
         kind != PROVISIONAL_REPLY_PORT && kind != CONNECTION_PORT_WITH_PORT_ARRAY) ||
        ((options[0] & QLIMIT) && options[1] > DARWIN_MACH_PORT_QLIMIT_MAX))
        return DARWIN_KERN_NOT_SUPPORTED;
    if (kind == DARWIN_MPO_SERVICE_PORT) {
        if (!darwin_manages_service_ports(task)) return DARWIN_KERN_DENIED;
        if ((options[0] & CONTEXT_AS_GUARD) && !(options[0] & STRICT)) return DARWIN_KERN_INVALID_ARGUMENT;
        uint64_t info_address;
        struct { char name[255]; uint8_t domain; } info;
        if (guest_copy_in(memory, args[1] + sizeof(options), &info_address, sizeof(info_address)) ||
            guest_copy_in(memory, info_address, &info, sizeof(info)))
            return DARWIN_KERN_INVALID_ADDRESS;
        if (!memchr(info.name, 0, sizeof(info.name))) return DARWIN_KERN_INVALID_ARGUMENT;
    }
    return darwin_receive_port_create(memory, state, args[3], options[0], options[0] & QLIMIT ? options[1] : 5,
                                       args[2], DARWIN_PORT_RECEIVE);
}

DarwinPort *kernel_darwin_receive_port(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    return port && port->kind == DARWIN_PORT_RECEIVE ? port : NULL;
}


// Channel messages have no host pointers or guest-local port names. The receiving
// space assigns those names and supplies its own receive name and sequence number.
// Messages whose body exceeds MACH_INLINE_MAX spill their body into a shared-memory
// object referenced by 1-based ext_body_obj in the channel slot's objects[] table.
typedef struct {
    DarwinMachHeader header;
    uint32_t audit[8], reply_channel;
    uint32_t backup_name;
    uint64_t backup_guard;
    uint32_t ext_body_obj; // 0 = inline body follows envelope; >0 = 1-based objects[] index
    uint32_t ext_objs_obj; // 0 = no overflow objects; >0 = 1-based objects[] index of KernelObjectId[]
} DarwinMachEnvelope;

// Reserve 2 slots in KernelChannelSlot.objects[] for control objects (ext_objs_obj, ext_body_obj).
enum { MACH_CHANNEL_INLINE_OBJS = MACH_CHANNEL_DESCRIPTORS - 2 };

typedef struct {
    uint32_t count;
    uint32_t pad;
} DarwinMachExtObjsHeader;

static int darwin_mach_packet_object(const DarwinMachPacket *packet, uint32_t idx, KernelObjectId *out) {
    if (idx < MACH_CHANNEL_INLINE_OBJS) {
        if (idx >= packet->objects.count) return -1;
        *out = packet->objects.ids[idx];
        return 0;
    }
    uint32_t ext_idx = idx - MACH_CHANNEL_INLINE_OBJS;
    if (ext_idx >= packet->ext_obj_count || !packet->ext_objects) return -1;
    *out = packet->ext_objects[ext_idx];
    return 0;
}

// Bit 63 in an in-transit OOL descriptor's address marks a packed slice inside a
// coalesced shared-memory arena: bits [62:48] = objects[] index, bits [47:0] = byte offset.
static const uint64_t DARWIN_OOL_PACKED_BIT = UINT64_C(1) << 63;
static const uint64_t DARWIN_OOL_OFFSET_MASK = (UINT64_C(1) << 48) - 1u;


enum { DARWIN_MACH_PKT_POOL_BODY = 512, DARWIN_MACH_PKT_POOL_MAX = 32 };

DarwinMachPacket *darwin_mach_packet_alloc(DarwinAbiState *state, size_t body_bytes) {
    if (body_bytes <= DARWIN_MACH_PKT_POOL_BODY) {
        if (state && state->pkt_pool) {
            DarwinMachPacket *p = state->pkt_pool;
            state->pkt_pool = p->next;
            --state->pkt_pool_count;
            memset(p, 0, sizeof(*p));
            p->pooled = 1;
            return p;
        }
        DarwinMachPacket *p = calloc(1, sizeof(*p) + DARWIN_MACH_PKT_POOL_BODY);
        if (p) p->pooled = 1;
        return p;
    }
    return calloc(1, sizeof(DarwinMachPacket) + body_bytes);
}

static void darwin_mach_packet_free(DarwinAbiState *state, DarwinMachPacket *packet) {
    if (!packet) return;
    if (packet->pooled && state && state->pkt_pool_count < DARWIN_MACH_PKT_POOL_MAX) {
        packet->next = state->pkt_pool;
        state->pkt_pool = packet;
        ++state->pkt_pool_count;
        return;
    }
    free(packet);
}

KernelThreadBlocker *darwin_task_blocker(KernelTask *task) {
    if (!task) return NULL;
    KernelThreadBlocker *b = kernel_darwin_thread(task)->wait_blocker;
    if (!b) {
        b = malloc(sizeof(*b));
        if (!b) return NULL;
        kernel_blocker_init(b);
        kernel_darwin_thread(task)->wait_blocker = b;
    } else {
        b->wake_cb = NULL;
        b->wake_ctx = NULL;
        kernel_blocker_reset(b);
    }
    return b;
}

typedef struct DarwinMachWait {
    struct DarwinMachWait *next;
    KernelThreadBlocker *blocker;
    int result;
} DarwinMachWait;

void darwin_mach_forget_unreferenced(DarwinAbiState *state, DarwinPort *port);
static int darwin_mach_descriptor_count(const void *body, size_t size, uint32_t *count);


static void darwin_mach_release_objects(DarwinAbiState *state, const KernelChannelObjects *objects) {
    if (!objects->count) return;
    assert(state->channels); // objects arrive only through the channels, set before the first one
    for (uint32_t i = 0; i < objects->count; ++i)
        kernel_object_receipt_drop(state->channels->objects, objects->ids[i]);
    kernel_instance_reap_backings(state->memory_instance);
}

static void darwin_mach_pop(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    DarwinMachPacket *packet = port->messages;
    port->messages = packet->next;
    if (!port->messages) {
        port->last_message = NULL;
        darwin_port_clear_ready(state, port->slot);
    }
    --port->message_count;
    if (port->senders) kernel_blocker_signal(port->senders->blocker, 0);
    // Removing a packet only creates queue capacity. Mark just this channel's bit in the
    // per-PID ready bitmap instead of setting mach_refill (which forces an O(N) full scan).
    if (port->channel_owner && port->channel && state->channels &&
        (port->no_senders_notify || kernel_channel_may_receive(state->channels, port->channel))) {
        size_t cidx = (port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
        kernel_channels_pid_ready_set(state->channels, port->channel_owner, cidx);
        state->mach_bitmap_dirty = 1;
    }
    darwin_mach_release_objects(state, &packet->objects);
    if (packet->ext_objects) {
        if (state->channels && state->channels->objects) {
            for (uint32_t i = 0; i < packet->ext_obj_count; ++i)
                kernel_object_receipt_drop(state->channels->objects, packet->ext_objects[i]);
            kernel_instance_reap_backings(state->memory_instance);
        }
        free(packet->ext_objects);
        packet->ext_objects = NULL;
        packet->ext_obj_count = 0;
    }
    if (packet->forwarded) {
        if (darwin->service_discard) darwin->service_discard(packet->forwarded);
        free(packet->forwarded);
    }
    darwin_mach_packet_free(state, packet);
}

static void darwin_mach_send_once_notify_channel(KernelChannels *channels, uint32_t channel) {
    if (!channels || !channel) return;
    DarwinMachEnvelope notify = {
        .header = {.bits = 18u << 8, .size = sizeof(DarwinMachHeader), .id = 71 /* MACH_NOTIFY_SEND_ONCE */},
    };
    KernelChannelPart part = {&notify, sizeof(notify)};
    (void)kernel_channel_try_send_urgent(channels, channel, &part, 1, 0);
}

void darwin_mach_send_once_notify(DarwinAbiState *state, DarwinPort *port) {
    if (!port || !state->channels || port->kind != DARWIN_PORT_REMOTE || !port->channel) return;
    darwin_mach_send_once_notify_channel(state->channels, port->channel);
}

static void darwin_mach_drop_reply(DarwinAbiState *state, const DarwinMachHeader *header, int notify) {
    DarwinPort *reply = darwin_port(state, header->remote_port);
    if (!reply) return;
    if ((header->bits & 255) == MACH_MOVE_SEND_ONCE && reply->send_once_refs) {
        if (notify) darwin_mach_send_once_notify(state, reply);
        --reply->send_once_refs;
        darwin_mach_forget_unreferenced(state, reply);
    } else if ((header->bits & 255) == MACH_MOVE_SEND && reply->send_refs) {
        --reply->send_refs;
        darwin_mach_forget_unreferenced(state, reply);
    }
}

static void darwin_mach_stage_moves(DarwinAbiState *state, uint32_t carrier, const void *body, size_t length) {
    uint32_t count;
    if (!darwin_mach_descriptor_count(body, length, &count)) return;
    uint32_t stack_handles[MACH_CHANNEL_DESCRIPTORS];
    uint32_t *handles = count <= MACH_CHANNEL_DESCRIPTORS ? stack_handles : malloc((size_t)count * sizeof(*handles));
    if (!handles) return;
    size_t receives = 0;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count && offset + sizeof(DarwinMachPortDescriptor) <= length; ++i) {
        const unsigned char *at = (const unsigned char *)body + offset;
        uint8_t type = at[11];
        if (type == 1 || type == 2 || type == 3) {
            if (offset + sizeof(DarwinMachOolDescriptor) > length) break;
            offset += sizeof(DarwinMachOolDescriptor);
            continue;
        }
        if (type == 4) {
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) break;
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            if (guarded.disposition == MACH_MOVE_RECEIVE && guarded.name && guarded.name != UINT32_MAX &&
                receives < count)
                handles[receives++] = guarded.name;
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        if (!descriptor.type && descriptor.disposition == MACH_MOVE_RECEIVE && descriptor.name &&
            descriptor.name != UINT32_MAX && receives < count)
            handles[receives++] = descriptor.name;
        offset += sizeof(descriptor);
    }
    if (receives) kernel_channel_stage_moves(state->channels, carrier, handles, receives);
    if (handles != stack_handles) free(handles);
}

static void darwin_mach_discard_moves(DarwinAbiState *state, uint32_t carrier, const void *body, size_t length) {
    uint32_t count;
    if (!darwin_mach_descriptor_count(body, length, &count)) return;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count && offset + sizeof(DarwinMachPortDescriptor) <= length; ++i) {
        const unsigned char *at = (const unsigned char *)body + offset;
        uint8_t type = at[11];
        if (type == 1 || type == 2 || type == 3) {
            if (offset + sizeof(DarwinMachOolDescriptor) > length) break;
            offset += sizeof(DarwinMachOolDescriptor);
            continue;
        }
        if (type == 4) {
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) break;
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            if (guarded.disposition == MACH_MOVE_RECEIVE)
                kernel_channel_discard_move(state->channels, carrier, guarded.name);
            else if (guarded.disposition == MACH_MOVE_SEND_ONCE && guarded.name && guarded.name != UINT32_MAX)
                darwin_mach_send_once_notify_channel(state->channels, guarded.name);
            else if (guarded.disposition == MACH_MOVE_SEND && guarded.name && guarded.name != UINT32_MAX)
                kernel_channel_sender_drop(state->channels, guarded.name);
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        if (!descriptor.type && descriptor.disposition == MACH_MOVE_RECEIVE)
            kernel_channel_discard_move(state->channels, carrier, descriptor.name);
        else if (!descriptor.type && descriptor.disposition == MACH_MOVE_SEND_ONCE && descriptor.name &&
                 descriptor.name != UINT32_MAX)
            darwin_mach_send_once_notify_channel(state->channels, descriptor.name);
        else if (!descriptor.type && descriptor.disposition == MACH_MOVE_SEND && descriptor.name &&
                 descriptor.name != UINT32_MAX)
            kernel_channel_sender_drop(state->channels, descriptor.name);
        offset += sizeof(descriptor);
    }
}

static void darwin_mach_discard_packet(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    DarwinMachPacket *packet = port->messages;
    if (packet->from_channel && (packet->header.bits & 0x80000000u))
        darwin_mach_discard_moves(state, port->channel, packet->body, packet->header.size - sizeof(packet->header));
    darwin_mach_drop_reply(state, &packet->header, 1);
    darwin_mach_pop(state, darwin, port);
}

static void darwin_mach_drain_channel_send_once(DarwinAbiState *state, uint32_t channel) {
    if (!state->channels || !channel || !kernel_channel_ready(state->channels, channel)) return;
    unsigned char *buffer = malloc(KERNEL_CHANNEL_PAYLOAD);
    if (!buffer) return;
    for (unsigned drained = 0; drained < KERNEL_CHANNEL_SLOTS; ++drained) {
        KernelChannelObjects objects = {0};
        int64_t length = kernel_channel_receive_objects(state->channels, channel, buffer, KERNEL_CHANNEL_PAYLOAD,
                                                        NULL, &objects);
        if (length >= (int64_t)sizeof(DarwinMachEnvelope)) {
            DarwinMachEnvelope env_ext;
            memcpy(&env_ext, buffer, sizeof(env_ext));
            if (env_ext.ext_objs_obj > 0 && env_ext.ext_objs_obj <= objects.count &&
                state->memory_instance && state->memory_instance->fetch_handle) {
                KernelObjectKey key;
                int64_t handle = -1;
                if (!kernel_object_key(state->memory_instance->objects, objects.ids[env_ext.ext_objs_obj - 1u], &key) &&
                    key.kind == KERNEL_OBJECT_BACKED_MEMORY && key.key[1] >= sizeof(DarwinMachExtObjsHeader) &&
                    !state->memory_instance->fetch_handle(state->memory_instance, (int64_t)key.key[0], 0, &handle)) {
                    void *view = host_memory_map(handle, key.key[1]);
                    if (view) {
                        DarwinMachExtObjsHeader hdr;
                        memcpy(&hdr, view, sizeof(hdr));
                        if (hdr.count <= MACH_DESCRIPTORS_MAX &&
                            sizeof(hdr) + (uint64_t)hdr.count * sizeof(KernelObjectId) <= key.key[1]) {
                            const KernelObjectId *ids = (const KernelObjectId *)((const unsigned char *)view + sizeof(hdr));
                            for (uint32_t j = 0; j < hdr.count; ++j)
                                kernel_object_inflight_drop(state->channels->objects, ids[j]);
                        }
                        host_memory_unmap(view, key.key[1]);
                    }
                    host_memory_close(handle);
                }
            }
        }
        for (uint32_t i = 0; i < objects.count; ++i)
            kernel_object_receipt_drop(state->channels->objects, objects.ids[i]);
        if (length < (int64_t)sizeof(DarwinMachEnvelope)) break;
        DarwinMachEnvelope envelope;
        memcpy(&envelope, buffer, sizeof(envelope));
        if ((envelope.header.bits & 0x80000000u) && (size_t)length > sizeof(envelope))
            darwin_mach_discard_moves(state, channel, buffer + sizeof(envelope), (size_t)length - sizeof(envelope));
        if ((envelope.header.bits & 255u) == MACH_MOVE_SEND_ONCE && envelope.reply_channel)
            darwin_mach_send_once_notify_channel(state->channels, envelope.reply_channel);
        else if ((envelope.header.bits & 255u) == MACH_MOVE_SEND && envelope.reply_channel)
            kernel_channel_sender_drop(state->channels, envelope.reply_channel);
    }
    free(buffer);
}

void darwin_mach_clear(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    if (port->receiver && darwin->service_receiver_close) darwin->service_receiver_close(port->receiver);
    while (port->messages) darwin_mach_discard_packet(state, darwin, port);
    if (port->channel_owner && state->channels && port->channel_owner == state->channels->table->self) {
        darwin_mach_drain_channel_send_once(state, port->channel);
        kernel_channel_release(state->channels, port->channel, port->channel_owner);
    }
    kernel_instance_reap_backings(state->memory_instance);
    if (port->members) {
        for (size_t word = 0; word < DARWIN_PORT_WORDS; ++word)
            for (uint64_t members = port->members[word]; members; members &= members - 1)
                --darwin_port_at(state, 64 * word + __builtin_ctzll(members))->sets;
        darwin_port_unlink_set(state, port);
        free(port->members);
        port->members = NULL;
    } else if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (uint16_t cur = state->port_set_head; cur;) {
            DarwinPort *set = darwin_port_at(state, (size_t)(cur - 1u));
            cur = set->set_next;
            if (set->members) set->members[slot / 64] &= ~member;
        }
    }
    for (DarwinMachWait *wait = port->receivers; wait; wait = wait->next) {
        wait->result = MACH_RECEIVE_PORT_DIED;
        kernel_blocker_signal(wait->blocker, 0);
    }
    for (DarwinMachWait *wait = port->senders; wait; wait = wait->next) {
        wait->result = DARWIN_MACH_SEND_INVALID_DEST;
        kernel_blocker_signal(wait->blocker, 0);
    }
    kernel_darwin_workqueue_mach_removed(state, port->name);
    int had_kevent = 0;
    if (state->kevent_virtual_count) {
        uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(port->name)];
        while (cur) {
            size_t s = (size_t)(cur - 1);
            cur = state->kevents[s].ident_next;
            if (state->kevents[s].active && state->kevents[s].filter == -8 /* EVFILT_MACHPORT */ &&
                state->kevents[s].ident == port->name) {
                kevent_deactivate(state, s);
                had_kevent = 1;
            }
        }
    }
    if (had_kevent) darwin_kevent_wake_all(state, -1);
}

int darwin_port_set_member(DarwinAbiState *state, const uint64_t args[8], int insert) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    DarwinPort *set = darwin_port(state, (uint32_t)args[2]);
    if (!port || !set) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE || set->kind != DARWIN_PORT_SET) return DARWIN_KERN_INVALID_RIGHT;
    if (!set->members) {
        if (!insert) return DARWIN_KERN_NOT_IN_SET;
        set->members = calloc(DARWIN_PORT_WORDS, sizeof(*set->members));
        if (!set->members) return DARWIN_KERN_NO_SPACE;
        darwin_port_link_set(state, set);
    }
    size_t slot = port->slot;
    uint64_t member = UINT64_C(1) << (slot % 64);
    uint64_t *members = &set->members[slot / 64];
    if (!insert) {
        if (!(*members & member)) return DARWIN_KERN_NOT_IN_SET;
        *members &= ~member;
        --port->sets;
        return DARWIN_KERN_SUCCESS;
    }
    if (*members & member) return DARWIN_KERN_ALREADY_IN_SET;
    *members |= member;
    ++port->sets;
    if (set->receivers) kernel_blocker_signal(set->receivers->blocker, 0);
    for (DarwinMachWait *wait = port->receivers; wait; wait = wait->next) {
        wait->result = MACH_RECEIVE_PORT_CHANGED;
        kernel_blocker_signal(wait->blocker, 0);
    }
    return DARWIN_KERN_SUCCESS;
}

static void darwin_mach_remove_receive(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port,
                                       uint32_t remaining_sends) {
    uint32_t name = port->name, slot = port->slot;
    uint32_t channel = port->channel;
    darwin_mach_clear(state, darwin, port);
    if (remaining_sends && channel && !kernel_channel_aborted(state->channels, channel)) {
        darwin_port_replace_keep_name(state, port,
                                      (DarwinPort){.name = name, .slot = slot, .kind = DARWIN_PORT_REMOTE,
                                                   .channel = channel, .send_refs = remaining_sends});
        if (state->channels) {
            port->counted_sender = 1;
            kernel_channel_sender_add(state->channels, channel);
        }
    } else if (remaining_sends) {
        darwin_port_replace_keep_name(state, port,
                                      (DarwinPort){.name = name, .slot = slot, .kind = DARWIN_PORT_DEAD,
                                                   .dead_refs = remaining_sends});
    } else {
        darwin_port_clear(state, port);
    }
}

int darwin_port_destruct(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[8]) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = kernel_darwin_receive_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if ((port->options & 1) && port->guard != args[3]) return DARWIN_KERN_INVALID_ARGUMENT;
    int32_t delta = (int32_t)args[2];
    int64_t remaining = (int64_t)port->send_refs + delta;
    if (delta > 0 || remaining < 0) return DARWIN_KERN_INVALID_ARGUMENT;
    darwin_mach_remove_receive(state, darwin, port, (uint32_t)remaining);
    return DARWIN_KERN_SUCCESS;
}

int darwin_port_guard(DarwinAbiState *state, const uint64_t args[8], int guard) {
    enum { GUARDED = 1, STRICT = 0x20 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    if (guard) {
        if (port->options & GUARDED) return DARWIN_KERN_INVALID_ARGUMENT;
        port->options |= GUARDED | (args[3] ? STRICT : 0);
        port->guard = args[2];
    } else {
        if (!(port->options & GUARDED) || port->guard != args[2]) return DARWIN_KERN_INVALID_ARGUMENT;
        port->options &= ~(unsigned)(GUARDED | STRICT);
        port->guard = 0;
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_get_refs(KernelTask *task, uint64_t address, uint32_t local,
                                uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct { DarwinMachHeader header; uint8_t ndr[8]; uint32_t name, right; } request;
    struct { DarwinMachHeader header; uint8_t ndr[8]; int32_t result; uint32_t refs;
             uint32_t trailer_type, trailer_size; } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    reply.header = (DarwinMachHeader){.bits = 18u << 8, .size = sizeof(reply) - 8, .local_port = local, .id = 3307};
    reply.ndr[4] = 1;
    reply.trailer_size = 8;
    // XNU mach_port_get_refs: !MACH_PORT_VALID(name) (MACH_PORT_NULL or MACH_PORT_DEAD)
    // returns KERN_SUCCESS with *refs = 0 for any valid right.
    if (request.name == 0 || request.name == UINT32_MAX) {
        if (request.right > 4) {
            DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
            error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
            error.result = DARWIN_KERN_INVALID_ARGUMENT;
            return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        }
        reply.refs = 0;
        return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    DarwinPort *port = darwin_port(state, request.name);
    if (!port) {
        const uint32_t *sys_refs = darwin_system_send_refs(state, request.name);
        if ((sys_refs && *sys_refs) || request.name == DARWIN_TASK_SELF || request.name == DARWIN_THREAD_SELF) {
            if (request.right == 0) {
                reply.refs = sys_refs ? *sys_refs : 1u;
            } else if (request.right <= 4) {
                reply.refs = 0;
            } else {
                DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
                error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
                error.result = DARWIN_KERN_INVALID_ARGUMENT;
                return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
            }
            return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        }
        DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
        error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
        error.result = DARWIN_KERN_INVALID_NAME;
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    switch (request.right) {
    case 0: reply.refs = port->send_refs; break; // MACH_PORT_RIGHT_SEND
    case 1: reply.refs = port->kind == DARWIN_PORT_RECEIVE ? 1 : 0; break; // MACH_PORT_RIGHT_RECEIVE
    case 2: reply.refs = port->send_once_refs; break; // MACH_PORT_RIGHT_SEND_ONCE
    case 3: reply.refs = port->kind == DARWIN_PORT_SET ? 1 : 0; break; // MACH_PORT_RIGHT_PORT_SET
    case 4: reply.refs = port->kind == DARWIN_PORT_DEAD ? port->dead_refs : 0; break; // MACH_PORT_RIGHT_DEAD_NAME
    default: {
        DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
        error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
        error.result = DARWIN_KERN_INVALID_ARGUMENT;
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    }
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_peek(KernelTask *task, uint64_t address, uint32_t local,
                            uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name, trailer_type, seqno, trailer_count;
    } request;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t seqno, msg_size;
        int32_t msg_id;
        uint32_t trailer_count;
        uint8_t trailer_info[68];
        uint32_t trailer_type, trailer_size;
    } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *port = darwin_port(state, request.name);
    DarwinMachStatusReply status = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 3309},
        .ndr = {[4] = 1},
        .trailer_size = 8,
    };
    if (!port) {
        status.result = DARWIN_KERN_INVALID_NAME;
        return guest_copy_out(memory, address, &status, sizeof(status)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (port->kind != DARWIN_PORT_RECEIVE) {
        status.result = DARWIN_KERN_INVALID_RIGHT;
        return guest_copy_out(memory, address, &status, sizeof(status)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    const int has_msg = port->messages != NULL ||
                        (port->channel && state->channels && kernel_channel_ready(state->channels, port->channel));
    if (!has_msg) {
        status.result = DARWIN_KERN_FAILURE;
        return guest_copy_out(memory, address, &status, sizeof(status)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    uint32_t tcnt = request.trailer_count > 68u ? 68u : request.trailer_count;
    uint32_t padded = (tcnt + 3u) & ~3u;
    size_t body_size = offsetof(__typeof__(reply), trailer_info) + padded;
    if (capacity < body_size + 8u) return DARWIN_KERN_INVALID_ARGUMENT;
    reply.header = (DarwinMachHeader){.bits = 18u << 8, .size = (uint32_t)body_size, .local_port = local, .id = 3309};
    reply.ndr[4] = 1;
    reply.result = DARWIN_KERN_SUCCESS;
    reply.seqno = request.seqno ? request.seqno : 1u;
    reply.msg_size = port->messages ? port->messages->header.size : (uint32_t)sizeof(DarwinMachHeader);
    reply.msg_id = port->messages ? port->messages->header.id : 0;
    reply.trailer_count = tcnt;
    if (tcnt >= 8u) {
        uint32_t tr[2] = {0u, 8u};
        memcpy(reply.trailer_info, tr, sizeof(tr));
    }
    uint32_t msg_trailer[2] = {0u, 8u};
    if (guest_copy_out(memory, address, &reply, body_size) ||
        guest_copy_out(memory, address + body_size, msg_trailer, sizeof(msg_trailer)))
        return DARWIN_KERN_INVALID_ADDRESS;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_extract_right(KernelTask *task, uint64_t address, uint32_t local,
                                     uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct { DarwinMachHeader header; uint8_t ndr[8]; uint32_t name, msgt_name; } request;
    struct {
        DarwinMachHeader header;
        uint32_t descriptor_count;
        uint32_t port_name;
        uint32_t pad1;
        uint16_t pad2;
        uint8_t disposition;
        uint8_t type;
        uint32_t trailer_type, trailer_size;
    } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *port = darwin_port(state, request.name);
    int32_t err = 0;
    uint8_t out_disp = 0;
    if (!port) {
        err = DARWIN_KERN_INVALID_NAME;
    } else {
        switch (request.msgt_name) {
        case MACH_MAKE_SEND_ONCE:
            if (port->kind != DARWIN_PORT_RECEIVE || port->send_once_refs == UINT16_MAX)
                err = DARWIN_KERN_INVALID_RIGHT;
            else { ++port->send_once_refs; out_disp = MACH_MOVE_SEND_ONCE; }
            break;
        case MACH_MAKE_SEND:
            if (port->kind != DARWIN_PORT_RECEIVE || port->send_refs == UINT16_MAX)
                err = DARWIN_KERN_INVALID_RIGHT;
            else { ++port->send_refs; out_disp = MACH_MOVE_SEND; }
            break;
        case MACH_COPY_SEND:
            if (!port->send_refs || port->send_refs == UINT16_MAX)
                err = DARWIN_KERN_INVALID_RIGHT;
            else { ++port->send_refs; out_disp = MACH_MOVE_SEND; }
            break;
        case MACH_MOVE_SEND:
            if (!port->send_refs) err = DARWIN_KERN_INVALID_RIGHT;
            else out_disp = MACH_MOVE_SEND;
            break;
        case MACH_MOVE_SEND_ONCE:
            if (!port->send_once_refs) err = DARWIN_KERN_INVALID_RIGHT;
            else out_disp = MACH_MOVE_SEND_ONCE;
            break;
        case MACH_MOVE_RECEIVE:
            if (port->kind != DARWIN_PORT_RECEIVE) err = DARWIN_KERN_INVALID_RIGHT;
            else out_disp = MACH_MOVE_RECEIVE;
            break;
        default:
            err = DARWIN_KERN_INVALID_ARGUMENT;
            break;
        }
    }
    if (err) {
        DarwinMachStatusReply error = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = 3315},
            .ndr = {[4] = 1},
            .result = err,
            .trailer_size = 8,
        };
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    reply.header = (DarwinMachHeader){
        .bits = UINT32_C(0x80000000) | (18u << 8),
        .size = sizeof(reply) - 8,
        .local_port = local,
        .id = 3315,
    };
    reply.descriptor_count = 1;
    reply.port_name = request.name;
    reply.disposition = out_disp;
    reply.type = 0; // MACH_MSG_PORT_DESCRIPTOR
    reply.trailer_size = 8;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_context_reply(KernelTask *task, uint64_t address, uint32_t local,
                                      uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct { DarwinMachHeader header; uint8_t ndr[8]; int32_t result; uint64_t context;
             uint32_t trailer_type, trailer_size; } reply = {0};
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    DarwinMachIntRequest request;
    if (sent != sizeof(request) || capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinPort *port = darwin_port(kernel_darwin_state(task->process), (uint32_t)request.value);
    reply.header = (DarwinMachHeader){.bits = 18u << 8, .size = sizeof(reply) - 8, .local_port = local, .id = 3328};
    reply.ndr[4] = 1;
    reply.trailer_size = 8;
    if (!port || port->kind != DARWIN_PORT_RECEIVE) {
        DarwinMachStatusReply error = {.header = reply.header, .ndr = {[4] = 1}, .trailer_size = 8};
        error.header.size = offsetof(DarwinMachStatusReply, trailer_type);
        error.result = port ? DARWIN_KERN_INVALID_RIGHT : DARWIN_KERN_INVALID_NAME;
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (!(port->options & 0x20u)) reply.context = port->guard;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_set_context(KernelTask *task, uint64_t address, uint32_t local,
                                   uint32_t sent, uint32_t capacity) {
#pragma pack(push, 4)
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name;
        uint64_t context;
    } request;
#pragma pack(pop)
    const GuestMemory *memory = task->process->memory;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinPort *port = darwin_port(kernel_darwin_state(task->process), request.name);
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 3329},
        .ndr = {[4] = 1},
        .trailer_size = 8,
    };
    if (!port || port->kind != DARWIN_PORT_RECEIVE)
        reply.result = port ? DARWIN_KERN_INVALID_RIGHT : DARWIN_KERN_INVALID_NAME;
    else if (port->options & 0x20u)
        reply.result = DARWIN_KERN_INVALID_ARGUMENT;
    else
        port->guard = request.context;
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_mach_copyout_channel(KernelTask *task, const DarwinHost *darwin, uint32_t carrier, DarwinMachPacket *packet,
                                        uint64_t address, uint32_t padded, const uint32_t *trailer);

int kernel_darwin_receive_message(KernelTask *task, const DarwinHost *darwin,
                                   DarwinPort *port, uint64_t address,
                                   uint32_t capacity, uint32_t options, uint32_t *size) {
    assert(darwin); // the host's table: kernel_darwin_syscall's caller always passes one
    DarwinMachPacket *packet = port->messages;
    if (!packet) return MACH_RECEIVE_TIMED_OUT;
    const GuestMemory *memory = task->process->memory;
    uint32_t aligned = (packet->header.size + 3) & ~3u;
    uint32_t trailer[17] = {0, 8, port->sequence, 0, 0};
    switch ((options >> 24) & 15) {
    case 1: trailer[1] = 12; break;
    case 2: trailer[1] = 20; break;
    case 3: trailer[1] = 52; break;
    case 4: trailer[1] = 60; break;
    case 5: trailer[1] = 64; break;
    case 6: case 7: trailer[1] = 68; break;
    }
    memcpy(trailer + 5, packet->audit, sizeof(packet->audit));
    memcpy(trailer + 13, &port->guard, sizeof(port->guard));
    if (packet->forwarded) memcpy(&trailer[1], packet->forwarded + aligned + 4, sizeof(trailer[1]));
    *size = aligned + trailer[1];
    if (capacity < *size) {
        if (options & MACH_RECEIVE_LARGE) {
            DarwinMachHeader header = {.size = packet->header.size};
            if (options & 8) header.local_port = port->name;
            if (capacity >= sizeof(header)) {
                unsigned held = task->locks_held;
                kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
                int error = guest_copy_out(memory, address, &header, sizeof(header));
                kernel_lock_narrow(task, held);
                if (error) return MACH_RECEIVE_INVALID_DATA;
            }
        } else {
            darwin_mach_discard_packet(kernel_darwin_state(task->process), darwin, port);
        }
        return MACH_RECEIVE_TOO_LARGE;
    }
    if (packet->forwarded) {
        // Mapping out-of-line data may drop the ABI lock. Claim the packet
        // before copyout so another receiver cannot destroy its host mappings.
        unsigned char *forwarded = packet->forwarded;
        packet->forwarded = NULL;
        uint32_t name = port->name, flags = port->service_flags;
        darwin_mach_pop(kernel_darwin_state(task->process), darwin, port);
        int result = darwin_service_reply(task, darwin, flags, forwarded, name, address, capacity);
        if (darwin->service_discard) darwin->service_discard(forwarded);
        free(forwarded);
        if (!result && port->name == name) ++port->sequence;
        return result;
    }
    if (packet->from_channel && (packet->header.bits & 0x80000000u)) {
        if (guest_memory_prefix(memory, (GuestAddress){address}, *size, GUEST_WRITE) != *size)
            return MACH_RECEIVE_INVALID_DATA;
        int error = darwin_mach_copyout_channel(task, darwin, port->channel, packet, address,
                                               aligned - sizeof(packet->header), trailer);
        if (error) return error;
    } else {
        // The ABI lock pins the queued packet, not the region table. Keep
        // validation and all three inline copies in one MM read transaction.
        // Never hold this extra lock while waiting, mapping OOL data or polling.
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int error = guest_memory_prefix(memory, (GuestAddress){address}, *size, GUEST_WRITE) != *size ||
                    guest_copy_out(memory, address, &packet->header, sizeof(packet->header)) ||
                    guest_copy_out(memory, address + sizeof(packet->header), packet->body, aligned - sizeof(packet->header)) ||
                    guest_copy_out(memory, address + aligned, trailer, trailer[1]);
        kernel_lock_narrow(task, held);
        if (error) return MACH_RECEIVE_INVALID_DATA;
    }
    if (task->record.log)
        record_ipc(task, REC_MACH_RECEIVE, port->channel, packet->record_sequence,
                   port->name, 0, 0, (uint32_t)packet->header.id, 0, 0);
    ++port->sequence;
    darwin_mach_pop(kernel_darwin_state(task->process), darwin, port);
    if (port->channel_owner) kernel_darwin_poll_mach(task, darwin);
    return DARWIN_KERN_SUCCESS;
}

static void darwin_mach_signal_receivers(DarwinAbiState *state, DarwinPort *port) {
    if (port->receivers) kernel_blocker_signal(port->receivers->blocker, 0);
    if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (uint16_t cur = state->port_set_head; cur;) {
            DarwinPort *set = darwin_port_at(state, (size_t)(cur - 1u));
            cur = set->set_next;
            if (set->members && (set->members[slot / 64] & member) && set->receivers)
                kernel_blocker_signal(set->receivers->blocker, 0);
        }
    }
}



void darwin_mach_enqueue(KernelTask *task, const DarwinHost *darwin,
                                DarwinPort *port, DarwinMachPacket *packet) {
    // Polling a channel moves a message into the port. The receiver can be
    // a different thread and is known only after a successful copyout.
    if (task && task->record.log) {
        if (!packet->from_channel)
            packet->record_sequence = (UINT64_C(1) << 62) |
                __atomic_add_fetch(&task->record.log->local_mach, 1, __ATOMIC_RELAXED);
        record_ipc(task, packet->from_channel ? REC_MACH_ROUTE : REC_MACH_SEND,
                   port->channel, packet->record_sequence, port->name, task->process->pid,
                   0, (uint32_t)packet->header.id, 0, 0);
    }
    if (port->last_message) port->last_message->next = packet;
    else {
        port->messages = packet;
        darwin_port_mark_ready(kernel_darwin_state(task->process), port->slot);
    }
    port->last_message = packet;
    ++port->message_count;
    darwin_mach_signal_receivers(kernel_darwin_state(task->process), port);
    darwin_kevent_wake_machport(kernel_darwin_state(task->process), port);
    kernel_darwin_workqueue_mach_ready(task, darwin, port->name);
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

static int darwin_mach_descriptor_count(const void *body, size_t size, uint32_t *count) {
    if (size < sizeof(*count)) return 0;
    memcpy(count, body, sizeof(*count));
    return *count <= MACH_DESCRIPTORS_MAX &&
           sizeof(*count) + (size_t)(*count) * sizeof(DarwinMachPortDescriptor) <= size;
}

static DarwinPort *darwin_mach_send_alias(DarwinAbiState *state, uint32_t channel) {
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

int darwin_port_mod_refs(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[6]);

// Private receive-right metadata in the shared Mach queue's descriptor padding.
static const uint32_t MACH_CHANNEL_SERVICE_RECEIVE = UINT32_C(0x80000000);
static const uint32_t MACH_CHANNEL_ENFORCE_REPLY = UINT32_C(0x40000000);
static const uint32_t MACH_CHANNEL_SERVICE_RETURN = UINT32_C(0x20000000);

static void darwin_deliver_no_senders(KernelTask *task, const DarwinHost *darwin,
                                      DarwinPort *port, uint32_t mscount) {
    if (!port || !port->no_senders_notify) return;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    uint32_t notify = port->no_senders_notify;
    port->no_senders_notify = 0;
    DarwinPort *target = darwin_port(state, notify);
    if (!target || target->kind != DARWIN_PORT_RECEIVE) return;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, 12);
    if (!packet) return;
    memset(packet->body, 0, 12);
    packet->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND_ONCE << 8,
        .size = sizeof(DarwinMachHeader) + 12,
        .local_port = target->name,
        .id = 70, // MACH_NOTIFY_NO_SENDERS
    };
    packet->body[4] = 1; // NDR_record
    memcpy(packet->body + 8, &mscount, sizeof(mscount));
    darwin_mach_enqueue(task, darwin, target, packet);
}

static void darwin_deliver_send_possible(KernelTask *task, const DarwinHost *darwin, DarwinPort *port) {
    if (!port || !port->send_possible_notify) return;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    uint32_t notify = port->send_possible_notify;
    port->send_possible_notify = 0;
    port->send_possible_armed = 0;
    DarwinPort *target = darwin_port(state, notify);
    if (!target || target->kind != DARWIN_PORT_RECEIVE) return;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, 12);
    if (!packet) return;
    memset(packet->body, 0, 12);
    packet->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND_ONCE << 8,
        .size = sizeof(DarwinMachHeader) + 12,
        .local_port = target->name,
        .id = 66, // MACH_NOTIFY_SEND_POSSIBLE
    };
    packet->body[4] = 1; // NDR_record
    memcpy(packet->body + 8, &port->name, sizeof(port->name));
    darwin_mach_enqueue(task, darwin, target, packet);
}

static void darwin_send_dead_name_msg(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint32_t notify) {
    if (!port || !notify) return;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *target = darwin_port(state, notify);
    if (!target) return;
    if (target->kind == DARWIN_PORT_RECEIVE) {
        DarwinMachPacket *packet = darwin_mach_packet_alloc(state, 12);
        if (!packet) return;
        memset(packet->body, 0, 12);
        // XNU ipc_notify_dead_name grants +1 dead-name uref for each local dead-name notification.
        if (port->kind == DARWIN_PORT_DEAD && port->dead_refs < UINT16_MAX) ++port->dead_refs;
        packet->header = (DarwinMachHeader){
            .bits = MACH_MOVE_SEND_ONCE << 8,
            .size = sizeof(DarwinMachHeader) + 12,
            .local_port = target->name,
            .id = 72, // MACH_NOTIFY_DEAD_NAME
        };
        packet->body[4] = 1; // NDR_record
        memcpy(packet->body + 8, &port->name, sizeof(port->name));
        darwin_mach_enqueue(task, darwin, target, packet);
    } else if (target->kind == DARWIN_PORT_REMOTE && target->channel && state->channels) {
        struct {
            DarwinMachEnvelope env;
            uint8_t ndr[8];
            uint32_t not_port;
        } msg = {
            .env = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = sizeof(DarwinMachHeader) + 12, .id = 72}},
            .ndr = {[4] = 1},
            .not_port = port->name,
        };
        KernelChannelPart part = {&msg, sizeof(msg)};
        (void)kernel_channel_try_send(state->channels, target->channel, &part, 1);
        if (target->send_once_refs) {
            --target->send_once_refs;
            darwin_mach_forget_unreferenced(state, target);
        }
    }
}

// Send-possible registration also watches for death, but queue space matters only
// after a failed nonblocking send. Arm before checking capacity to avoid missing a drain.
static void darwin_watch_writable(KernelTask *task, DarwinAbiState *state, int enable) {
    Instance *inst = task->process->instance;
    if (!inst || !inst->wake || !inst->events || state->channel_writable_armed == enable) return;
    if (enable) kernel_wake_arm(inst->wake, &inst->events->channel_writable);
    else kernel_wake_disarm(inst->wake, &inst->events->channel_writable);
    state->channel_writable_armed = enable;
}

static void darwin_sync_channel_notify_arm(KernelTask *task, DarwinAbiState *state) {
    Instance *inst = task && task->process ? task->process->instance : NULL;
    if (!inst || !inst->wake || !inst->events) return;
    if (state->notify_watch_count > 0) {
        if (!state->channel_notify_armed) {
            kernel_wake_arm(inst->wake, &inst->events->channel_notify);
            state->channel_notify_armed = 1;
        }
    } else if (state->channel_notify_armed) {
        kernel_wake_disarm(inst->wake, &inst->events->channel_notify);
        state->channel_notify_armed = 0;
    }
}

static void darwin_deliver_dead_name(KernelTask *task, const DarwinHost *darwin, DarwinPort *port) {
    if (!port || (!port->dead_name_notify && !port->send_possible_notify)) return;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    uint32_t dead_notify = port->dead_name_notify;
    uint32_t sp_notify = port->send_possible_notify;
    port->dead_name_notify = 0;
    port->send_possible_notify = 0;
    port->send_possible_armed = 0;
    if (port->counted_sender && port->channel && state->channels) {
        kernel_channel_sender_drop(state->channels, port->channel);
        port->counted_sender = 0;
    }
    if (port->kind == DARWIN_PORT_REMOTE) {
        port->kind = DARWIN_PORT_DEAD;
        uint32_t converted = port->send_refs + port->send_once_refs;
        port->dead_refs += converted ? converted : 1;
        port->send_refs = 0;
        port->send_once_refs = 0;
    }
    if (dead_notify) darwin_send_dead_name_msg(task, darwin, port, dead_notify);
    if (sp_notify && sp_notify != dead_notify) darwin_send_dead_name_msg(task, darwin, port, sp_notify);
}

int darwin_port_request_notification(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum {
        MACH_NOTIFY_SEND_POSSIBLE = 0100 + 002,
        MACH_NOTIFY_PORT_DESTROYED = 0100 + 005,
        MACH_NOTIFY_NO_SENDERS = 0100 + 006,
        MACH_NOTIFY_DEAD_NAME = 0100 + 010,
        KERN_INVALID_VALUE = 18,
        KERN_INVALID_CAPABILITY = 20,
    };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t msgid = (uint32_t)args[2];
    if (msgid != MACH_NOTIFY_PORT_DESTROYED && msgid != MACH_NOTIFY_SEND_POSSIBLE &&
        msgid != MACH_NOTIFY_NO_SENDERS && msgid != MACH_NOTIFY_DEAD_NAME)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (msgid != MACH_NOTIFY_NO_SENDERS && msgid != MACH_NOTIFY_DEAD_NAME &&
        msgid != MACH_NOTIFY_SEND_POSSIBLE && (uint32_t)args[3])
        return KERN_INVALID_VALUE;
    uint32_t notify = (uint32_t)args[4], name = (uint32_t)args[1], disposition = (uint32_t)args[5];
    if (disposition != MACH_MAKE_SEND_ONCE && disposition != MACH_MOVE_SEND_ONCE)
        return DARWIN_MACH_SEND_INVALID_DEST;
    if (notify == UINT32_MAX) return KERN_INVALID_CAPABILITY;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    const GuestMemory *memory = task->process->memory;
    if (guest_memory_prefix(memory, (GuestAddress){args[6]}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (msgid == MACH_NOTIFY_SEND_POSSIBLE || msgid == MACH_NOTIFY_NO_SENDERS || msgid == MACH_NOTIFY_DEAD_NAME) {
        if (msgid == MACH_NOTIFY_DEAD_NAME ? (!port->send_refs && port->kind != DARWIN_PORT_DEAD)
            : msgid == MACH_NOTIFY_SEND_POSSIBLE ? !port->send_refs : port->kind != DARWIN_PORT_RECEIVE)
            return DARWIN_KERN_INVALID_RIGHT;
        DarwinPort *target = notify ? darwin_port(state, notify) : NULL;
        if (notify && (!target ||
            (disposition == MACH_MAKE_SEND_ONCE ? target->kind != DARWIN_PORT_RECEIVE : !target->send_once_refs)))
            return DARWIN_KERN_INVALID_RIGHT;
        const uint32_t previous = msgid == MACH_NOTIFY_DEAD_NAME ? port->dead_name_notify
            : msgid == MACH_NOTIFY_NO_SENDERS ? port->no_senders_notify
            : port->send_possible_notify;
        if (guest_copy_out(memory, args[6], &previous, sizeof(previous))) return DARWIN_KERN_INVALID_ADDRESS;
        if (previous) {
            DarwinPort *prev_port = darwin_port(state, previous);
            if (prev_port && prev_port->kind == DARWIN_PORT_RECEIVE && prev_port->send_once_refs < UINT16_MAX)
                ++prev_port->send_once_refs;
        }
        if (msgid == MACH_NOTIFY_DEAD_NAME) {
            port->dead_name_notify = notify;
            if (notify) {
                ++state->notify_watch_count;
                darwin_track_channel_port(state, port);
                if (port->channel && state->channels) kernel_channel_mark_dead_watch(state->channels, port->channel);
                darwin_sync_channel_notify_arm(task, state);
            }
            if (notify && (port->kind == DARWIN_PORT_DEAD ||
                           (port->kind == DARWIN_PORT_REMOTE && port->channel && state->channels &&
                            kernel_channel_is_dead(state->channels, port->channel))))
                darwin_deliver_dead_name(task, darwin, port);
        } else if (msgid == MACH_NOTIFY_NO_SENDERS) {
            port->no_senders_notify = notify;
            port->no_senders_sync = (uint32_t)args[3];
            if (notify) {
                darwin_track_channel_port(state, port);
            }
            uint32_t mscount = 0;
            if (notify && !port->send_refs && !port->message_count && port->channel && state->channels &&
                !kernel_channel_ready(state->channels, port->channel) &&
                kernel_channel_no_senders(state->channels, port->channel, &mscount))
                darwin_deliver_no_senders(task, darwin, port, mscount);
        } else if (msgid == MACH_NOTIFY_SEND_POSSIBLE) {
            port->send_possible_notify = notify;
            port->send_possible_armed = 0;
            if (notify) {
                ++state->notify_watch_count;
                darwin_track_channel_port(state, port);
                if (port->channel && state->channels) kernel_channel_mark_dead_watch(state->channels, port->channel);
                darwin_sync_channel_notify_arm(task, state);
            }
            if (notify && (port->kind == DARWIN_PORT_DEAD ||
                           (port->kind == DARWIN_PORT_REMOTE && port->channel && state->channels &&
                            kernel_channel_is_dead(state->channels, port->channel)))) {
                darwin_deliver_dead_name(task, darwin, port);
            } else if (notify && (uint32_t)args[3] &&
                       (!port->channel || !state->channels || kernel_channel_can_send(state->channels, port->channel))) {
                darwin_deliver_send_possible(task, darwin, port);
            }
        }
        if (target && disposition == MACH_MOVE_SEND_ONCE && target->kind != DARWIN_PORT_REMOTE) {
            --target->send_once_refs;
            darwin_mach_forget_unreferenced(state, target);
        }
        return DARWIN_KERN_SUCCESS;
    }
    unsigned type = port->options & DARWIN_MPO_PORT_TYPE;
    if (port->kind != DARWIN_PORT_RECEIVE || port->receiver || port->timer ||
        (port->options & DARWIN_MPO_IMMOVABLE_RECEIVE) || name == kernel_darwin_thread(task)->special_reply_port ||
        (type && (type != DARWIN_MPO_SERVICE_PORT || !darwin_manages_service_ports(task))))
        return DARWIN_KERN_INVALID_RIGHT;

    DarwinPort *target = notify ? darwin_port(state, notify) : NULL;
    if (notify && (!target || target == port ||
        (disposition == MACH_MAKE_SEND_ONCE ? target->kind != DARWIN_PORT_RECEIVE : !target->send_once_refs)))
        return DARWIN_KERN_INVALID_RIGHT;
    if (target && type == DARWIN_MPO_SERVICE_PORT && target->kind != DARWIN_PORT_RECEIVE)
        return DARWIN_KERN_INVALID_RIGHT;
    int error = darwin_mach_export(task, port);
    if (!error && target) error = darwin_mach_export(task, target);
    if (error) return error;
    const uint32_t previous = 0;
    if (guest_copy_out(memory, args[6], &previous, sizeof(previous))) return DARWIN_KERN_INVALID_ADDRESS;

    DarwinMachEnvelope envelope = {.header = {.bits = 0x80000000u | (MACH_MOVE_SEND_ONCE << 8),
        .size = sizeof(DarwinMachHeader) + sizeof(uint32_t) + sizeof(DarwinMachPortDescriptor),
        .id = MACH_NOTIFY_PORT_DESTROYED}};
    const uint32_t count = 1;
    DarwinMachPortDescriptor right = {.name = port->channel, .pad = port->queue_limit, .disposition = MACH_MOVE_RECEIVE};
    if (port->options & DARWIN_MPO_ENFORCE_REPLY_PORT) right.pad |= MACH_CHANNEL_ENFORCE_REPLY;
    if (type == DARWIN_MPO_SERVICE_PORT) {
        right.pad |= MACH_CHANNEL_SERVICE_RECEIVE | MACH_CHANNEL_SERVICE_RETURN;
        if (port->options & DARWIN_MPO_CONTEXT_AS_GUARD) {
            envelope.backup_name = port->name;
            envelope.backup_guard = port->guard;
        }
    }
    unsigned char packet[sizeof(envelope) + sizeof(count) + sizeof(right)];
    _Static_assert(sizeof(packet) <= KERNEL_CHANNEL_BACKUP_MAX, "receive backup fits in its channel record");
    memcpy(packet, &envelope, sizeof(envelope));
    memcpy(packet + sizeof(envelope), &count, sizeof(count));
    memcpy(packet + sizeof(envelope) + sizeof(count), &right, sizeof(right));
    error = kernel_channel_set_backup(state->channels, port->channel, target ? target->channel : 0,
                                      packet, sizeof(packet));
    if (error) return error == -LINUX_EBUSY ? DARWIN_KERN_FAILURE : DARWIN_KERN_INVALID_RIGHT;
    if (target && disposition == MACH_MOVE_SEND_ONCE) {
        --target->send_once_refs;
        darwin_mach_forget_unreferenced(state, target);
    }
    return DARWIN_KERN_SUCCESS;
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

static int darwin_mach_copyout_channel(KernelTask *task, const DarwinHost *darwin, uint32_t carrier, DarwinMachPacket *packet,
                                       uint64_t address, uint32_t padded, const uint32_t *trailer) {
    enum { MACH_DEAD = UINT32_MAX };
    uint32_t count;
    size_t length = packet->header.size - sizeof(packet->header);
    if (!darwin_mach_descriptor_count(packet->body, length, &count)) return MACH_RECEIVE_INVALID_DATA;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    unsigned char stack_body[4096];
    unsigned char *body = padded <= sizeof(stack_body) ? stack_body : malloc(padded);
    if (!body) return DARWIN_KERN_NO_SPACE;
    memcpy(body, packet->body, padded);
    typedef struct { uint32_t name, metadata; } DarwinMachReceivedRight;
    uint32_t stack_imported[MACH_CHANNEL_DESCRIPTORS];
    uint32_t stack_imported_once[MACH_CHANNEL_DESCRIPTORS];
    uint32_t stack_handles[MACH_CHANNEL_DESCRIPTORS];
    uint32_t stack_inflight_sends[MACH_CHANNEL_DESCRIPTORS];
    DarwinMachReceivedRight stack_received[MACH_CHANNEL_DESCRIPTORS];
    uint32_t *imported = count <= MACH_CHANNEL_DESCRIPTORS ? stack_imported : malloc((size_t)count * sizeof(*imported));
    uint32_t *imported_once = count <= MACH_CHANNEL_DESCRIPTORS ? stack_imported_once : malloc((size_t)count * sizeof(*imported_once));
    uint32_t *handles = count <= MACH_CHANNEL_DESCRIPTORS ? stack_handles : malloc((size_t)count * sizeof(*handles));
    uint32_t *inflight_sends = stack_inflight_sends;
    uint32_t inflight_send_count = 0, inflight_send_cap = MACH_CHANNEL_DESCRIPTORS;
    DarwinMachReceivedRight *received =
        count <= MACH_CHANNEL_DESCRIPTORS ? stack_received : malloc((size_t)count * sizeof(*received));
    if (!imported || !imported_once || !handles || !received) {
        if (imported != stack_imported) free(imported);
        if (imported_once != stack_imported_once) free(imported_once);
        if (handles != stack_handles) free(handles);
        if (received != stack_received) free(received);
        if (body != stack_body) free(body);
        return DARWIN_KERN_NO_SPACE;
    }
    uint32_t imports = 0, imports_once = 0, self_right = 0;
    size_t receives = 0;
    int result = DARWIN_KERN_SUCCESS;
    uint32_t cached_ool_idx = UINT32_MAX;
    int64_t cached_ool_handle = -1;
    KernelObjectKey cached_ool_key = {0};
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (offset + sizeof(DarwinMachPortDescriptor) > length) {
            result = MACH_RECEIVE_INVALID_DATA;
            break;
        }
        unsigned char *at = body + offset;
        uint8_t dtype = at[11];
        if (dtype == 1 || dtype == 3) { // MACH_MSG_OOL_DESCRIPTOR / MACH_MSG_OOL_VOLATILE_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            if (ool.size) {
                int packed = (ool.address & DARWIN_OOL_PACKED_BIT) != 0;
                uint32_t obj_idx = packed ? (uint32_t)((ool.address >> 48) & 0x7FFFu) : (uint32_t)ool.address;
                uint64_t slice_off = packed ? (ool.address & DARWIN_OOL_OFFSET_MASK) : 0u;
                Instance *instance = task->process->instance;
                KernelObjectId ool_obj_id;
                if (darwin_mach_packet_object(packet, obj_idx, &ool_obj_id) || !instance || !instance->fetch_handle ||
                    !darwin->map_shared_object) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                if (obj_idx != cached_ool_idx) {
                    if (cached_ool_handle >= 0) {
                        host_memory_close(cached_ool_handle);
                        cached_ool_handle = -1;
                        cached_ool_idx = UINT32_MAX;
                    }
                    KernelObjectKey key;
                    if (kernel_object_key(instance->objects, ool_obj_id, &key) ||
                        key.kind != KERNEL_OBJECT_BACKED_MEMORY) {
                        result = MACH_RECEIVE_INVALID_DATA;
                        break;
                    }
                    int64_t handle;
                    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) {
                        result = MACH_RECEIVE_INVALID_DATA;
                        break;
                    }
                    cached_ool_idx = obj_idx;
                    cached_ool_handle = handle;
                    cached_ool_key = key;
                }
                const uint64_t page = task->process->memory->page_size;
                uint64_t map_size = packed ? (((uint64_t)ool.size + page - 1u) & ~(page - 1u)) : cached_ool_key.key[1];
                if (slice_off > cached_ool_key.key[1] || map_size > cached_ool_key.key[1] - slice_off) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                const MmSource source = {.host_file = cached_ool_handle, .writable = 1, .object = cached_ool_key};
                int64_t mapped = darwin->map_shared_object(&source, slice_off, map_size, DARWIN_PROT_DEFAULT);
                if (mapped < 0) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                ool.address = (uint64_t)mapped;
            } else {
                ool.address = 0;
            }
            ool.deallocate = 1;
            ool.copy = 0;
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 2) { // MACH_MSG_OOL_PORTS_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            if (ool.size) {
                uint32_t obj_idx = (uint32_t)ool.address;
                Instance *instance = task->process->instance;
                KernelObjectId ool_obj_id;
                KernelObjectKey key;
                if (darwin_mach_packet_object(packet, obj_idx, &ool_obj_id) || !instance || !instance->fetch_handle ||
                    !darwin->map_shared_object ||
                    kernel_object_key(instance->objects, ool_obj_id, &key) ||
                    key.kind != KERNEL_OBJECT_BACKED_MEMORY ||
                    (uint64_t)ool.size * sizeof(uint32_t) > key.key[1]) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                int64_t handle;
                if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                uint32_t *ports = host_memory_map(handle, key.key[1]);
                if (!ports) {
                    host_memory_close(handle);
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                int is_so = ool.pad == MACH_MOVE_SEND_ONCE;
                for (uint32_t k = 0; k < ool.size; ++k) {
                    uint32_t ch = ports[k];
                    if (!ch || ch == MACH_DEAD) continue;
                    if (!is_so) {
                        if (inflight_send_count >= inflight_send_cap) {
                            uint32_t ncap = inflight_send_cap * 2u;
                            uint32_t *next = inflight_sends == stack_inflight_sends
                                ? malloc((size_t)ncap * sizeof(*next))
                                : realloc(inflight_sends, (size_t)ncap * sizeof(*next));
                            if (!next) {
                                result = DARWIN_KERN_NO_SPACE;
                                break;
                            }
                            if (inflight_sends == stack_inflight_sends)
                                memcpy(next, stack_inflight_sends, (size_t)inflight_send_count * sizeof(*next));
                            inflight_sends = next;
                            inflight_send_cap = ncap;
                        }
                        inflight_sends[inflight_send_count++] = ch;
                    }
                    if (kernel_channel_aborted(state->channels, ch)) {
                        ports[k] = MACH_DEAD;
                    } else {
                        uint32_t name = is_so ? darwin_mach_import(state, ch, 1) : darwin_mach_import_send(state, ch);
                        if (!name) {
                            result = DARWIN_KERN_NO_SPACE;
                            break;
                        }
                        ports[k] = name;
                    }
                }
                host_memory_unmap(ports, key.key[1]);
                if (result) {
                    host_memory_close(handle);
                    break;
                }
                const MmSource source = {.host_file = handle, .writable = 1, .object = key};
                int64_t mapped = darwin->map_shared_object(&source, 0, key.key[1], DARWIN_PROT_DEFAULT);
                host_memory_close(handle);
                if (mapped < 0) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                ool.address = (uint64_t)mapped;
            } else {
                ool.address = 0;
            }
            ool.deallocate = 1;
            ool.copy = 0;
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 4) { // MACH_MSG_GUARDED_PORT_DESCRIPTOR
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            if (guarded.disposition != MACH_MOVE_SEND && guarded.disposition != MACH_MOVE_SEND_ONCE &&
                guarded.disposition != MACH_MOVE_RECEIVE) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            if (guarded.disposition == MACH_MOVE_RECEIVE && guarded.name && guarded.name != MACH_DEAD) {
                DarwinPort *alias = darwin_mach_send_alias(state, guarded.name);
                if (alias && alias->kind != DARWIN_PORT_REMOTE) {
                    result = MACH_RECEIVE_INVALID_DATA;
                    break;
                }
                uint32_t name = alias ? alias->name : darwin_mach_import(state, guarded.name, 0);
                if (!name) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                handles[receives] = guarded.name;
                received[receives].name = name;
                received[receives++].metadata = (uint32_t)guarded.context;
                guarded.name = name;
            } else if (guarded.disposition == MACH_MOVE_SEND_ONCE && guarded.name && guarded.name != MACH_DEAD) {
                if (kernel_channel_aborted(state->channels, guarded.name)) guarded.name = MACH_DEAD;
                else {
                    guarded.name = darwin_mach_import(state, guarded.name, 1);
                    if (!guarded.name) {
                        result = DARWIN_KERN_NO_SPACE;
                        break;
                    }
                    imported_once[imports_once++] = guarded.name;
                }
            } else if (guarded.name && guarded.name != MACH_DEAD) {
                uint32_t send_ch = guarded.name;
                if (inflight_send_count >= inflight_send_cap) {
                    uint32_t ncap = inflight_send_cap * 2u;
                    uint32_t *next = inflight_sends == stack_inflight_sends
                        ? malloc((size_t)ncap * sizeof(*next))
                        : realloc(inflight_sends, (size_t)ncap * sizeof(*next));
                    if (!next) {
                        result = DARWIN_KERN_NO_SPACE;
                        break;
                    }
                    if (inflight_sends == stack_inflight_sends)
                        memcpy(next, stack_inflight_sends, (size_t)inflight_send_count * sizeof(*next));
                    inflight_sends = next;
                    inflight_send_cap = ncap;
                }
                inflight_sends[inflight_send_count++] = send_ch;
                if (kernel_channel_aborted(state->channels, send_ch)) guarded.name = MACH_DEAD;
                else {
                    guarded.name = darwin_mach_import_send(state, send_ch);
                    if (!guarded.name) {
                        result = DARWIN_KERN_NO_SPACE;
                        break;
                    }
                    imported[imports++] = guarded.name;
                }
            }
            guarded.context = 0;
            memcpy(at, &guarded, sizeof(guarded));
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        offset += sizeof(descriptor);
        if (descriptor.type == MACH_CHANNEL_IOKIT && descriptor.disposition == MACH_MOVE_SEND) {
            uint32_t name = darwin_iokit_import_port(state, darwin, (uint16_t)descriptor.name);
            if (!name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            imported[imports++] = name;
            descriptor.name = name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.type == MACH_CHANNEL_SERVICE_PROXY && descriptor.disposition == MACH_MOVE_SEND) {
            uint32_t name = darwin_receive_port(state, 0, 0, 0);
            if (!name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            DarwinPort *sp = darwin_port(state, name);
            darwin_port_set_kind(state, sp, DARWIN_PORT_SERVICE);
            sp->service_flags = descriptor.name;
            sp->endpoint = 0;
            sp->send_refs = 1;
            imported[imports++] = name;
            descriptor.name = name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.type == MACH_CHANNEL_BOOTSTRAP && descriptor.disposition == MACH_MOVE_SEND) {
            ++state->bootstrap_refs;
            imported[imports++] = DARWIN_BOOTSTRAP;
            descriptor.name = DARWIN_BOOTSTRAP;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if ((descriptor.type == MACH_CHANNEL_TASK_SELF || descriptor.type == MACH_CHANNEL_TASK_NAME ||
             descriptor.type == MACH_CHANNEL_TASK_ID_TOKEN ||
             descriptor.type == MACH_CHANNEL_AUDIT_SESSION) &&
            descriptor.disposition == MACH_MOVE_SEND) {
            uint32_t kind = descriptor.type == MACH_CHANNEL_AUDIT_SESSION ? DARWIN_PORT_AUDIT_SESSION :
                            descriptor.type == MACH_CHANNEL_TASK_ID_TOKEN ? DARWIN_PORT_TASK_ID_TOKEN : DARWIN_PORT_TASK_NAME;
            int32_t pid = (int32_t)descriptor.name;
            uint64_t identity = 0;
            int direct = 0;
            if (kind != DARWIN_PORT_AUDIT_SESSION) {
                KernelProcessTable *table = kernel_cred_table(task->process);
                KernelPidRecord rec;
                KernelDarwinRecord rec_darwin;
                if (table && !kernel_ptable_darwin_pidinfo(table, task->process->pid, pid, 0, NULL, &rec, &rec_darwin)) {
                    identity = rec.identity;
                    direct = descriptor.type == MACH_CHANNEL_TASK_SELF && pid > 0 &&
                             packet->audit[5] == (uint32_t)pid && packet->audit[7] == kernel_darwin_process_version(&rec, &rec_darwin);
                }
            }
            DarwinPort *tp = darwin_task_send_right(state, kind, pid, identity);
            if (!tp) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            if (direct) self_right = tp->name;
            imported[imports++] = tp->name;
            descriptor.name = tp->name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.type == MACH_CHANNEL_OBJECT && descriptor.disposition == MACH_MOVE_SEND) {
            KernelObjectId obj_id;
            if (darwin_mach_packet_object(packet, descriptor.name, &obj_id)) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            descriptor.name = darwin_import_object_port(state, task->process->instance, obj_id);
            if (!descriptor.name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            imported[imports++] = descriptor.name;
            descriptor.type = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.type || (descriptor.disposition != MACH_MOVE_SEND &&
                                descriptor.disposition != MACH_MOVE_SEND_ONCE &&
                                descriptor.disposition != MACH_MOVE_RECEIVE)) {
            result = MACH_RECEIVE_INVALID_DATA;
            break;
        }
        if (descriptor.disposition == MACH_MOVE_RECEIVE && descriptor.name && descriptor.name != MACH_DEAD) {
            DarwinPort *alias = darwin_mach_send_alias(state, descriptor.name);
            if (alias && alias->kind != DARWIN_PORT_REMOTE) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            if ((descriptor.pad & MACH_CHANNEL_SERVICE_RETURN) &&
                (!darwin_manages_service_ports(task) ||
                 (packet->backup_name && (!alias || alias->name != packet->backup_name)))) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            uint32_t name = alias ? alias->name : darwin_mach_import(state, descriptor.name, 0);
            if (!name) {
                result = DARWIN_KERN_NO_SPACE;
                break;
            }
            handles[receives] = descriptor.name;
            received[receives].name = name;
            received[receives++].metadata = descriptor.pad;
            descriptor.name = name;
        } else if (descriptor.disposition == MACH_MOVE_SEND_ONCE && descriptor.name && descriptor.name != MACH_DEAD) {
            if (kernel_channel_aborted(state->channels, descriptor.name)) descriptor.name = MACH_DEAD;
            else {
                descriptor.name = darwin_mach_import(state, descriptor.name, 1);
                if (!descriptor.name) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                imported_once[imports_once++] = descriptor.name;
            }
        } else if (descriptor.name && descriptor.name != MACH_DEAD) {
            uint32_t send_ch = descriptor.name;
            if (inflight_send_count >= inflight_send_cap) {
                uint32_t ncap = inflight_send_cap * 2u;
                uint32_t *next = inflight_sends == stack_inflight_sends
                    ? malloc((size_t)ncap * sizeof(*next))
                    : realloc(inflight_sends, (size_t)ncap * sizeof(*next));
                if (!next) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                if (inflight_sends == stack_inflight_sends)
                    memcpy(next, stack_inflight_sends, (size_t)inflight_send_count * sizeof(*next));
                inflight_sends = next;
                inflight_send_cap = ncap;
            }
            inflight_sends[inflight_send_count++] = send_ch;
            if (kernel_channel_aborted(state->channels, send_ch)) {
                descriptor.name = MACH_DEAD;
            } else {
                descriptor.name = darwin_mach_import_send(state, send_ch);
                if (!descriptor.name) {
                    result = DARWIN_KERN_NO_SPACE;
                    break;
                }
                imported[imports++] = descriptor.name;
            }
        }
        descriptor.pad = 0;
        memcpy(at, &descriptor, sizeof(descriptor));
    }
    const GuestMemory *memory = task->process->memory;
    if (!result && (guest_copy_out(memory, address, &packet->header, sizeof(packet->header)) ||
        guest_copy_out(memory, address + sizeof(packet->header), body, padded) ||
        guest_copy_out(memory, address + sizeof(packet->header) + padded, trailer, trailer[1])))
        result = MACH_RECEIVE_INVALID_DATA;
    if (!result && receives && kernel_channel_claim_moves(state->channels, carrier, handles, receives))
        result = MACH_RECEIVE_INVALID_DATA;
    if (result) {
        while (imports) {
            uint64_t drop[6] = {DARWIN_TASK_SELF, imported[--imports], 0, UINT32_MAX};
            darwin_port_mod_refs(state, darwin, drop);
        }
        while (imports_once) {
            uint64_t drop[6] = {DARWIN_TASK_SELF, imported_once[--imports_once], 2, UINT32_MAX};
            darwin_port_mod_refs(state, darwin, drop);
        }
        for (size_t i = 0; i < receives; ++i) {
            DarwinPort *port = darwin_port(state, received[i].name);
            if (port) darwin_mach_forget_unreferenced(state, port);
        }
    } else {
        // No new authority on a failed copyout, including a reused name.
        if (self_right) {
            DarwinPort *port = darwin_port(state, self_right);
            if (port) port->task_policy_version = packet->audit[7];
        }
        for (size_t i = 0; i < receives; ++i) {
            DarwinPort *port = darwin_port(state, received[i].name);
            port->kind = DARWIN_PORT_RECEIVE;
            port->channel_owner = task->process->pid;
            darwin_track_channel_port(state, port);
            if (port->channel && state->channels) {
                size_t cidx = (port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
                kernel_channels_pid_ready_set(state->channels, port->channel_owner, cidx);
                state->mach_bitmap_dirty = 1;
            }
            port->queue_limit = received[i].metadata &
                ~(MACH_CHANNEL_SERVICE_RECEIVE | MACH_CHANNEL_ENFORCE_REPLY | MACH_CHANNEL_SERVICE_RETURN);
            port->options = (received[i].metadata & MACH_CHANNEL_ENFORCE_REPLY) ? DARWIN_MPO_ENFORCE_REPLY_PORT : 0;
            if (received[i].metadata & MACH_CHANNEL_SERVICE_RECEIVE) {
                port->options |= DARWIN_MPO_SERVICE_PORT;
                if (!(received[i].metadata & MACH_CHANNEL_SERVICE_RETURN)) port->options |= DARWIN_MPO_IMMOVABLE_RECEIVE;
                // The returned service right regains its original manager's strict guard.
                if ((received[i].metadata & MACH_CHANNEL_SERVICE_RETURN) && packet->backup_name) {
                    port->options |= DARWIN_MPO_CONTEXT_AS_GUARD | DARWIN_MPO_STRICT;
                    port->guard = packet->backup_guard;
                }
            }
        }
        for (uint32_t i = 0; i < inflight_send_count; ++i)
            kernel_channel_sender_drop(state->channels, inflight_sends[i]);
    }
    if (cached_ool_handle >= 0) host_memory_close(cached_ool_handle);
    if (imported != stack_imported) free(imported);
    if (imported_once != stack_imported_once) free(imported_once);
    if (inflight_sends != stack_inflight_sends) free(inflight_sends);
    if (handles != stack_handles) free(handles);
    if (received != stack_received) free(received);
    if (body != stack_body) free(body);
    return result;
}


static void darwin_rebuild_active_channel_ports(DarwinAbiState *state, int32_t pid) {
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

int kernel_darwin_needs_mach_poll(KernelProcess *process) {
    if (!process) return 0;
    const DarwinAbiState *state = kernel_darwin_state(process);
    KernelProcessTable *table = kernel_cred_table(process);
    if (table && table->records &&
        atomic_load_explicit(&kernel_ptable_darwin_area(table->records)->remote_map_pending, memory_order_relaxed))
        return 1;
    if (__atomic_load_n(&state->hid_queues[0].queue_addr, __ATOMIC_RELAXED) ||
        __atomic_load_n(&state->hid_queues[1].queue_addr, __ATOMIC_RELAXED))
        return 1;
    if (__atomic_load_n(&state->mach_poll_dirty, __ATOMIC_RELAXED) ||
        __atomic_load_n(&state->mach_refill, __ATOMIC_RELAXED) ||
        __atomic_load_n(&state->mach_bitmap_dirty, __ATOMIC_RELAXED))
        return 1;
    if (state->channels) {
        uint64_t pseq = kernel_channels_pid_activity_seq(state->channels, process->pid) + 1;
        if (pseq != __atomic_load_n(&state->last_mach_poll_seq, __ATOMIC_RELAXED))
            return 1;
        if (__atomic_load_n(&state->notify_watch_count, __ATOMIC_RELAXED)) {
            uint64_t nseq = (__atomic_load_n(&state->channel_writable_armed, __ATOMIC_RELAXED)
                                 ? kernel_channels_notify_seq(state->channels)
                                 : kernel_channels_dead_seq(state->channels)) + 1;
            if (nseq != __atomic_load_n(&state->last_mach_notify_seq, __ATOMIC_RELAXED))
                return 1;
        }
    }
    if (table && table->records &&
        kernel_ptable_watch_seq(table) + 1 != __atomic_load_n(&state->last_proc_watch_seq, __ATOMIC_RELAXED)) {
        if (__atomic_load_n(&state->kevent_proc_count, __ATOMIC_RELAXED))
            return 1;
        const DarwinWorkqueue *wq = &state->workqueue;
        size_t max_w = (__atomic_load_n(&wq->event_high_water, __ATOMIC_RELAXED) + 63) >> 6;
        if (max_w > DARWIN_WORKQ_BITSET_WORDS) max_w = DARWIN_WORKQ_BITSET_WORDS;
        for (size_t w = 0; w < max_w; ++w)
            if (__atomic_load_n(&wq->proc_watch_bits[w], __ATOMIC_RELAXED))
                return 1;
    }
    return 0;
}

// Decode one channel message into a DarwinMachPacket, handling both inline bodies
// (<= MACH_INLINE_MAX) and XNU-style external shared-memory bodies (envelope.ext_body_obj > 0,
// up to MACH_MESSAGE_MAX). Returns 1 if enqueued, 0 to continue draining, -1 to stop draining.
static int darwin_mach_decode_channel_packet(KernelTask *task, const DarwinHost *darwin,
                                             DarwinAbiState *state, DarwinPort *port,
                                             const unsigned char *message, size_t length,
                                             KernelChannelObjects *objects, uint64_t sequence) {
    DarwinMachEnvelope envelope;
    memcpy(&envelope, message, sizeof(envelope));
    if (objects->count) state->memory_instance = task->process->instance;
    size_t body = 0;
    const unsigned char *inline_body = message + sizeof(envelope);
    int external_body = envelope.ext_body_obj > 0;
    if (external_body) {
        if (length != sizeof(envelope) ||
            envelope.header.size < sizeof(DarwinMachHeader) ||
            envelope.header.size > MACH_MESSAGE_MAX ||
            envelope.ext_body_obj > objects->count) {
            if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, envelope.reply_channel);
            darwin_mach_release_objects(state, objects);
            return 0;
        }
        body = (size_t)envelope.header.size - sizeof(DarwinMachHeader);
    } else {
        body = length - sizeof(envelope);
        if (envelope.header.size != sizeof(DarwinMachHeader) + body) {
            if (envelope.header.bits & 0x80000000u)
                darwin_mach_discard_moves(state, port->channel, inline_body, body);
            if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, envelope.reply_channel);
            darwin_mach_release_objects(state, objects);
            return 0;
        }
    }
    size_t padded_body = (body + 3) & ~(size_t)3;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, padded_body);
    if (!packet) {
        if (!external_body && (envelope.header.bits & 0x80000000u))
            darwin_mach_discard_moves(state, port->channel, inline_body, body);
        if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
            kernel_channel_sender_drop(state->channels, envelope.reply_channel);
        darwin_mach_release_objects(state, objects);
        return -1;
    }
    if (padded_body > body) memset(packet->body + body, 0, padded_body - body);
    if (external_body) {
        Instance *instance = task->process->instance;
        KernelObjectKey key;
        int64_t handle = -1;
        int ok = 0;
        if (instance && instance->fetch_handle &&
            !kernel_object_key(instance->objects, objects->ids[envelope.ext_body_obj - 1u], &key) &&
            key.kind == KERNEL_OBJECT_BACKED_MEMORY && body <= key.key[1] &&
            !instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) {
            void *view = host_memory_map(handle, key.key[1]);
            if (view) {
                memcpy(packet->body, view, body);
                host_memory_unmap(view, key.key[1]);
                ok = 1;
            }
            host_memory_close(handle);
        }
        if (!ok) {
            if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, envelope.reply_channel);
            darwin_mach_release_objects(state, objects);
            darwin_mach_packet_free(state, packet);
            return 0;
        }
    } else if (body) {
        memcpy(packet->body, inline_body, body);
    }
    packet->ext_objects = NULL;
    packet->ext_obj_count = 0;
    if (envelope.ext_objs_obj > 0) {
        Instance *instance = task->process->instance;
        KernelObjectKey key;
        int64_t handle = -1;
        int ok = 0;
        if (envelope.ext_objs_obj <= objects->count && instance && instance->fetch_handle &&
            !kernel_object_key(instance->objects, objects->ids[envelope.ext_objs_obj - 1u], &key) &&
            key.kind == KERNEL_OBJECT_BACKED_MEMORY && key.key[1] >= sizeof(DarwinMachExtObjsHeader) &&
            !instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) {
            void *view = host_memory_map(handle, key.key[1]);
            if (view) {
                DarwinMachExtObjsHeader hdr;
                memcpy(&hdr, view, sizeof(hdr));
                if (hdr.count > 0 && hdr.count <= MACH_DESCRIPTORS_MAX &&
                    sizeof(hdr) + (uint64_t)hdr.count * sizeof(KernelObjectId) <= key.key[1]) {
                    KernelObjectId *ext_ids = malloc((size_t)hdr.count * sizeof(*ext_ids));
                    if (ext_ids) {
                        memcpy(ext_ids, (const unsigned char *)view + sizeof(hdr), (size_t)hdr.count * sizeof(*ext_ids));
                        uint32_t taken = 0;
                        int err = 0;
                        for (uint32_t j = 0; j < hdr.count; ++j) {
                            if (kernel_object_receipt_take(state->channels->objects, ext_ids[j])) {
                                err = 1;
                                break;
                            }
                            ++taken;
                        }
                        for (uint32_t j = 0; j < hdr.count; ++j)
                            kernel_object_inflight_drop(state->channels->objects, ext_ids[j]);
                        if (err) {
                            for (uint32_t j = 0; j < taken; ++j)
                                kernel_object_receipt_drop(state->channels->objects, ext_ids[j]);
                            free(ext_ids);
                        } else {
                            packet->ext_objects = ext_ids;
                            packet->ext_obj_count = hdr.count;
                            ok = 1;
                        }
                    }
                }
                host_memory_unmap(view, key.key[1]);
            }
            host_memory_close(handle);
        }
        if (!ok) {
            if (envelope.header.bits & 0x80000000u)
                darwin_mach_discard_moves(state, port->channel, packet->body, body);
            if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, envelope.reply_channel);
            darwin_mach_release_objects(state, objects);
            darwin_mach_packet_free(state, packet);
            return 0;
        }
    }
    packet->from_channel = 1;
    packet->record_sequence = sequence;
    packet->objects = *objects;
    packet->header = envelope.header;
    packet->header.local_port = port->name;
    if (envelope.reply_channel) {
        int reply_so = (envelope.header.bits & 255u) == MACH_MOVE_SEND_ONCE;
        packet->header.remote_port = reply_so
            ? darwin_mach_import(state, envelope.reply_channel, 1)
            : darwin_mach_import_send(state, envelope.reply_channel);
        if (!reply_so) kernel_channel_sender_drop(state->channels, envelope.reply_channel);
        if (!packet->header.remote_port) {
            if (envelope.header.bits & 0x80000000u)
                darwin_mach_discard_moves(state, port->channel, packet->body, body);
            if (packet->ext_objects) {
                for (uint32_t j = 0; j < packet->ext_obj_count; ++j)
                    kernel_object_receipt_drop(state->channels->objects, packet->ext_objects[j]);
                free(packet->ext_objects);
                packet->ext_objects = NULL;
                packet->ext_obj_count = 0;
            }
            darwin_mach_release_objects(state, objects);
            darwin_mach_packet_free(state, packet);
            return -1;
        }
    }
    memcpy(packet->audit, envelope.audit, sizeof(packet->audit));
    packet->backup_name = envelope.backup_name;
    packet->backup_guard = envelope.backup_guard;
    if (envelope.header.bits & 0x80000000u)
        darwin_mach_stage_moves(state, port->channel, packet->body, body);
    darwin_mach_enqueue(task, darwin, port, packet);
    return 1;
}

void kernel_darwin_poll_mach(KernelTask *task, const DarwinHost *darwin) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    darwin_process_remote_maps(task, darwin);
    if (state->hid_queues[0].queue_addr || state->hid_queues[1].queue_addr || state->hid_queues[2].queue_addr)
        darwin_hid_poll(task, darwin);
    darwin_windowserver_poll_events(task, darwin);
    if (!state->channels) return;
    if (state->polling_mach) {
        state->poll_mach_again = 1;
        return;
    }
    uint64_t pseq = kernel_channels_pid_activity_seq(state->channels, task->process->pid) + 1;
    uint64_t nseq = state->notify_watch_count
                        ? ((state->channel_writable_armed ? kernel_channels_notify_seq(state->channels)
                                                          : kernel_channels_dead_seq(state->channels)) + 1)
                        : 0;
    if (!state->mach_poll_dirty && !state->mach_refill && !state->mach_bitmap_dirty &&
        pseq == state->last_mach_poll_seq && nseq == state->last_mach_notify_seq) return;
    state->polling_mach = 1;
    unsigned char *message = state->poll_mach_buf;
    size_t capacity = sizeof(DarwinMachEnvelope) + MACH_INLINE_MAX;
    const int32_t self_pid = task->process->pid;
    // O(1) lock-free bitmap fast path: when only channel receive/no-senders activity occurred
    // (no mach_poll_dirty, no mach_refill, no dead_seq/writable notify_seq change), scan the 32-word
    // (256-byte) per-PID-bucket ready bitmap instead of linearly scanning all active_channel_ports.
    if (!state->mach_poll_dirty && !state->mach_refill && state->last_mach_poll_seq != 0 &&
        nseq == state->last_mach_notify_seq) {
        int fallback_full = 0;
        do {
            state->poll_mach_again = 0;
            state->mach_bitmap_dirty = 0;
            pseq = kernel_channels_pid_activity_seq(state->channels, self_pid) + 1;
            state->last_mach_poll_seq = pseq;
            const _Atomic uint64_t *ready_words = kernel_channels_pid_ready_words(state->channels, self_pid);
            for (size_t w = 0; ready_words && w < KERNEL_CHANNEL_WORDS; ++w) {
                uint64_t bits = atomic_load_explicit(&ready_words[w], memory_order_acquire);
                while (bits) {
                    unsigned bit = (unsigned)__builtin_ctzll(bits);
                    bits &= bits - 1;
                    size_t cidx = (w << 6) | bit;
                    uint16_t slot1 = state->channel_owner_slot[cidx];
                    if (!slot1 || slot1 > state->port_slots) continue;
                    DarwinPort *port = darwin_port_at(state, slot1 - 1u);
                    if (port->channel_owner != self_pid || !port->channel ||
                        ((port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u) != cidx)
                        continue;
                    // Clear the ready bit BEFORE draining so any concurrent send after this clear
                    // re-sets the bit and bumps pid_activity_seq, guaranteeing zero lost wakeups.
                    kernel_channels_pid_ready_clear(state->channels, self_pid, cidx);
                    uint32_t mscount = 0;
                    if (port->no_senders_notify && port->kind == DARWIN_PORT_RECEIVE && !port->send_refs &&
                        !port->message_count && !kernel_channel_ready(state->channels, port->channel) &&
                        kernel_channel_no_senders(state->channels, port->channel, &mscount)) {
                        darwin_deliver_no_senders(task, darwin, port, mscount);
                        continue;
                    }
                    uint32_t limit = port->queue_limit ? port->queue_limit : 1;
                    if (port->message_count >= limit) {
                        if (kernel_channel_may_receive(state->channels, port->channel))
                            kernel_channels_pid_ready_set(state->channels, self_pid, cidx);
                        continue;
                    }
                    if (!kernel_channel_may_receive(state->channels, port->channel)) continue;
                    if (!message) {
                        message = malloc(capacity);
                        state->poll_mach_buf = message;
                    }
                    if (!message) {
                        kernel_channels_pid_ready_set(state->channels, self_pid, cidx);
                        state->poll_mach_again = 0;
                        break;
                    }
                    uint32_t saved_name = port->name;
                    uint32_t saved_channel = port->channel;
                    do {
                        KernelChannelObjects objects = {0};
                        uint64_t sequence;
                        int64_t length = kernel_channel_receive_tracked(state->channels, port->channel, message,
                                                                         capacity, task, &objects, &sequence);
                        if (length < (int64_t)sizeof(DarwinMachEnvelope)) {
                            darwin_mach_release_objects(state, &objects);
                            if (length == -LINUX_EINVAL) kernel_instance_reap_backings(state->memory_instance);
                            break;
                        }
                        int dec = darwin_mach_decode_channel_packet(task, darwin, state, port, message,
                                                                    (size_t)length, &objects, sequence);
                        if (dec < 0) {
                            state->poll_mach_again = 0;
                            break;
                        }
                        if (dec == 0) continue;
                        if (port->name != saved_name || port->channel != saved_channel || port->channel_owner != self_pid)
                            break;
                    } while (port->message_count < limit && kernel_channel_may_receive(state->channels, port->channel));
                    // If the port filled up with more messages still queued on the channel, re-set the bit.
                    if (port->name == saved_name && port->channel == saved_channel && port->channel_owner == self_pid &&
                        port->message_count >= limit && kernel_channel_may_receive(state->channels, port->channel))
                        kernel_channels_pid_ready_set(state->channels, self_pid, cidx);
                }
            }
            if (state->mach_poll_dirty || state->mach_refill) {
                fallback_full = 1;
                break;
            }
            if (kernel_channels_pid_activity_seq(state->channels, self_pid) + 1 != state->last_mach_poll_seq)
                state->poll_mach_again = 1;
        } while (state->poll_mach_again);
        if (!fallback_full) {
            state->polling_mach = 0;
            return;
        }
    }
    do {
        state->poll_mach_again = 0;
        if (state->mach_poll_dirty) {
            state->mach_poll_dirty = 0;
            darwin_rebuild_active_channel_ports(state, self_pid);
        }
        pseq = kernel_channels_pid_activity_seq(state->channels, self_pid) + 1;
        nseq = state->notify_watch_count
                   ? ((state->channel_writable_armed ? kernel_channels_notify_seq(state->channels)
                                                     : kernel_channels_dead_seq(state->channels)) + 1)
                   : 0;
        state->mach_refill = 0;
        state->mach_bitmap_dirty = 0;
        state->last_mach_poll_seq = pseq;
        state->last_mach_notify_seq = nseq;
        uint32_t watches = 0;
        int waiting_for_space = 0;
        for (size_t idx = 0; idx < state->active_channel_count;) {
            uint32_t i = state->active_channel_ports[idx];
            if (i >= state->port_slots) {
                darwin_drop_active_channel(state, idx);
                continue;
            }
            DarwinPort *port = darwin_port_at(state, i);
            const int still_active = (port->channel_owner == self_pid || port->dead_name_notify ||
                                      port->send_possible_notify || port->send_possible_armed ||
                                      port->no_senders_notify);
            if (!still_active) {
                if (port->active_channel_pos == (uint16_t)(idx + 1u)) {
                    darwin_untrack_channel_port(state, port);
                } else { // an entry the port does not know of
                    darwin_drop_active_channel(state, idx);
                }
                continue;
            }
            ++idx;
            if (!port->channel && !port->send_possible_armed) continue;
            if ((port->dead_name_notify || port->send_possible_notify) && port->kind == DARWIN_PORT_REMOTE && port->channel) {
                if (kernel_channel_is_dead(state->channels, port->channel)) {
                    darwin_deliver_dead_name(task, darwin, port);
                    continue;
                }
                ++watches;
            }
            if (port->send_possible_notify && port->send_possible_armed) {
                darwin_watch_writable(task, state, 1);
                if (!port->channel || kernel_channel_can_send(state->channels, port->channel)) {
                    darwin_deliver_send_possible(task, darwin, port);
                } else {
                    waiting_for_space = 1;
                    ++watches;
                }
            }
            uint32_t mscount = 0;
            if (port->no_senders_notify && port->kind == DARWIN_PORT_RECEIVE && !port->send_refs &&
                !port->message_count && port->channel &&
                !kernel_channel_ready(state->channels, port->channel) &&
                kernel_channel_no_senders(state->channels, port->channel, &mscount)) {
                darwin_deliver_no_senders(task, darwin, port, mscount);
                continue;
            }
            // XNU allows send-once replies to bypass MACH_PORT_QLIMIT_ZERO (0).
            uint32_t limit = port->queue_limit ? port->queue_limit : 1;
            if (port->channel_owner != task->process->pid || port->message_count >= limit ||
                !kernel_channel_may_receive(state->channels, port->channel)) continue;
            if (!message) {
                message = malloc(capacity);
                state->poll_mach_buf = message;
            }
            if (!message) {
                state->poll_mach_again = 0;
                break;
            }
            uint32_t saved_name = port->name;
            uint32_t saved_channel = port->channel;
            size_t saved_cidx = (saved_channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
            kernel_channels_pid_ready_clear(state->channels, self_pid, saved_cidx);
            // The nonblocking receive below does the definitive check under the
            // lock. After draining the last packet, skip a final empty receive.
            do {
                KernelChannelObjects objects = {0};
                uint64_t sequence;
                int64_t length = kernel_channel_receive_tracked(state->channels, port->channel, message,
                                                                 capacity, task, &objects, &sequence);
                if (length < (int64_t)sizeof(DarwinMachEnvelope)) {
                    darwin_mach_release_objects(state, &objects);
                    if (length == -LINUX_EINVAL) kernel_instance_reap_backings(state->memory_instance);
                    break;
                }
                int dec = darwin_mach_decode_channel_packet(task, darwin, state, port, message,
                                                            (size_t)length, &objects, sequence);
                if (dec < 0) {
                    state->poll_mach_again = 0;
                    break;
                }
                if (dec == 0) continue;
                // darwin_mach_enqueue -> workqueue spawn_worker can drop/reacquire abi_lock;
                // re-verify the port slot was not destroyed or reassigned while unlocked.
                if (port->name != saved_name || port->channel != saved_channel || port->channel_owner != self_pid)
                    break;
            } while (port->message_count < limit && kernel_channel_may_receive(state->channels, port->channel));
        }
        // A worker spawn may have dropped the ABI lock and armed another port.
        if (!waiting_for_space && !state->mach_poll_dirty && !state->mach_refill) darwin_watch_writable(task, state, 0);
        state->notify_watch_count = watches;
        darwin_sync_channel_notify_arm(task, state);
    } while (state->poll_mach_again);
    state->polling_mach = 0;
}

typedef struct {
    DarwinPort **receive;
    DarwinPort **send;
    DarwinPort **send_once;
    KernelObjectId *ool_created;
    DarwinPort *inline_receive[MACH_CHANNEL_DESCRIPTORS];
    DarwinPort *inline_send[MACH_CHANNEL_DESCRIPTORS];
    DarwinPort *inline_send_once[MACH_CHANNEL_DESCRIPTORS];
    KernelObjectId inline_ool_created[MACH_CHANNEL_DESCRIPTORS];
    KernelChannelObjects objects;
    KernelObjectId *ext_objects;
    uint32_t ext_obj_count, ext_obj_cap;
    uint32_t *inflight_sends;
    uint32_t inline_inflight_sends[MACH_CHANNEL_DESCRIPTORS];
    uint32_t inflight_send_count, inflight_send_cap;
    uint32_t cap;
    uint32_t receives, sends, send_onces, ool_count;
    uint32_t desc_reply_channel;
} DarwinMachMoves;

static int darwin_mach_moves_add_inflight_send(DarwinMachMoves *m, uint32_t channel) {
    if (!channel || channel == UINT32_MAX) return 0;
    if (m->inflight_send_count >= m->inflight_send_cap) {
        uint32_t ncap = m->inflight_send_cap * 2u;
        uint32_t *next = m->inflight_sends == m->inline_inflight_sends
            ? malloc((size_t)ncap * sizeof(*next))
            : realloc(m->inflight_sends, (size_t)ncap * sizeof(*next));
        if (!next) return DARWIN_KERN_NO_SPACE;
        if (m->inflight_sends == m->inline_inflight_sends)
            memcpy(next, m->inline_inflight_sends, (size_t)m->inflight_send_count * sizeof(*next));
        m->inflight_sends = next;
        m->inflight_send_cap = ncap;
    }
    m->inflight_sends[m->inflight_send_count++] = channel;
    return 0;
}

static int darwin_mach_moves_add_object(DarwinMachMoves *m, KernelObjectId id, uint32_t *idx_out) {
    if (!m->ext_obj_count && m->objects.count < MACH_CHANNEL_INLINE_OBJS) {
        *idx_out = m->objects.count;
        m->objects.ids[m->objects.count++] = id;
        return 0;
    }
    if (m->ext_obj_count >= MACH_DESCRIPTORS_MAX) return MACH_SEND_INVALID_RIGHT;
    if (m->ext_obj_count >= m->ext_obj_cap) {
        uint32_t ncap = m->ext_obj_cap ? m->ext_obj_cap * 2u : 128u;
        if (ncap > MACH_DESCRIPTORS_MAX) ncap = MACH_DESCRIPTORS_MAX;
        KernelObjectId *next = realloc(m->ext_objects, (size_t)ncap * sizeof(*next));
        if (!next) return DARWIN_KERN_NO_SPACE;
        m->ext_objects = next;
        m->ext_obj_cap = ncap;
    }
    *idx_out = MACH_CHANNEL_INLINE_OBJS + m->ext_obj_count;
    m->ext_objects[m->ext_obj_count++] = id;
    return 0;
}

static void darwin_mach_moves_init(DarwinMachMoves *m) {
    memset(m, 0, sizeof(*m));
    m->receive = m->inline_receive;
    m->send = m->inline_send;
    m->send_once = m->inline_send_once;
    m->ool_created = m->inline_ool_created;
    m->inflight_sends = m->inline_inflight_sends;
    m->inflight_send_cap = MACH_CHANNEL_DESCRIPTORS;
    m->cap = MACH_CHANNEL_DESCRIPTORS;
}

static int darwin_mach_moves_ensure(DarwinMachMoves *m, uint32_t need) {
    if (need <= m->cap) return 0;
    if (need > MACH_DESCRIPTORS_MAX + 1u) return -LINUX_EINVAL;
    DarwinPort **nrec = malloc((size_t)need * sizeof(*nrec));
    DarwinPort **nsnd = malloc((size_t)need * sizeof(*nsnd));
    DarwinPort **nso = malloc((size_t)need * sizeof(*nso));
    KernelObjectId *nool = malloc((size_t)need * sizeof(*nool));
    if (!nrec || !nsnd || !nso || !nool) {
        free(nrec);
        free(nsnd);
        free(nso);
        free(nool);
        return -LINUX_ENOMEM;
    }
    if (m->receives) memcpy(nrec, m->receive, (size_t)m->receives * sizeof(*nrec));
    if (m->sends) memcpy(nsnd, m->send, (size_t)m->sends * sizeof(*nsnd));
    if (m->send_onces) memcpy(nso, m->send_once, (size_t)m->send_onces * sizeof(*nso));
    if (m->ool_count) memcpy(nool, m->ool_created, (size_t)m->ool_count * sizeof(*nool));
    if (m->receive != m->inline_receive) free(m->receive);
    if (m->send != m->inline_send) free(m->send);
    if (m->send_once != m->inline_send_once) free(m->send_once);
    if (m->ool_created != m->inline_ool_created) free(m->ool_created);
    m->receive = nrec;
    m->send = nsnd;
    m->send_once = nso;
    m->ool_created = nool;
    m->cap = need;
    return 0;
}

static void darwin_mach_moves_destroy(DarwinMachMoves *m) {
    if (m->receive != m->inline_receive) free(m->receive);
    if (m->send != m->inline_send) free(m->send);
    if (m->send_once != m->inline_send_once) free(m->send_once);
    if (m->ool_created != m->inline_ool_created) free(m->ool_created);
    if (m->inflight_sends != m->inline_inflight_sends) free(m->inflight_sends);
    free(m->ext_objects);
}

static int darwin_mach_copyin_channel(KernelTask *task, DarwinPort *destination, unsigned destination_disposition,
                                      int32_t msg_id, void *body, size_t length, DarwinMachMoves *moves) {
    uint32_t count;
    if (!darwin_mach_descriptor_count(body, length, &count)) return MACH_SEND_INVALID_DATA;
    if (count + 1u > moves->cap) {
        int gerr = darwin_mach_moves_ensure(moves, count + 1u);
        if (gerr) return gerr == -LINUX_ENOMEM ? DARWIN_KERN_NO_SPACE : MACH_SEND_INVALID_DATA;
    }
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    const uint64_t page = memory->page_size;

    // Pre-scan non-empty OOL descriptors and coalesce them into a single page-aligned
    // shared-memory arena (1 KernelObjectId, 1 host_memory_create/map/fetch_handle).
    uint64_t total_ool_bytes = 0;
    uint32_t ool_descs = 0;
    {
        size_t scan_off = sizeof(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (scan_off + sizeof(DarwinMachPortDescriptor) > length) return MACH_SEND_INVALID_DATA;
            const unsigned char *at = (const unsigned char *)body + scan_off;
            uint8_t dtype = at[11];
            if (dtype == 1 || dtype == 3) {
                if (scan_off + sizeof(DarwinMachOolDescriptor) > length) return MACH_SEND_INVALID_DATA;
                DarwinMachOolDescriptor ool;
                memcpy(&ool, at, sizeof(ool));
                if (ool.size) {
                    if (!instance || ool.size > (64u << 20)) return MACH_SEND_INVALID_DATA;
                    uint64_t aligned = ((uint64_t)ool.size + page - 1u) & ~(page - 1u);
                    if (total_ool_bytes > (128u << 20) - aligned) return MACH_SEND_INVALID_DATA;
                    total_ool_bytes += aligned;
                    ++ool_descs;
                }
                scan_off += sizeof(DarwinMachOolDescriptor);
            } else if (dtype == 2) {
                if (scan_off + sizeof(DarwinMachOolDescriptor) > length) return MACH_SEND_INVALID_DATA;
                scan_off += sizeof(DarwinMachOolDescriptor);
            } else if (dtype == 4) {
                if (scan_off + sizeof(DarwinMachGuardedPortDescriptor) > length) return MACH_SEND_INVALID_DATA;
                scan_off += sizeof(DarwinMachGuardedPortDescriptor);
            } else {
                scan_off += sizeof(DarwinMachPortDescriptor);
            }
        }
    }
    uint32_t arena_obj_idx = 0;
    if (ool_descs) {
        int64_t handle;
        if (host_memory_create(total_ool_bytes, &handle)) return DARWIN_KERN_NO_SPACE;
        void *view = host_memory_map(handle, total_ool_bytes);
        int err = view ? host_memory_grow(handle, view, 0, total_ool_bytes) : -LINUX_ENOMEM;
        if (!err) {
            size_t copy_off = sizeof(count);
            uint64_t arena_off = 0;
            for (uint32_t i = 0; i < count; ++i) {
                const unsigned char *at = (const unsigned char *)body + copy_off;
                uint8_t dtype = at[11];
                if (dtype == 1 || dtype == 3) {
                    DarwinMachOolDescriptor ool;
                    memcpy(&ool, at, sizeof(ool));
                    if (ool.size) {
                        if (guest_copy_in(memory, ool.address, (unsigned char *)view + arena_off, ool.size)) {
                            err = -LINUX_EFAULT;
                            break;
                        }
                        arena_off += ((uint64_t)ool.size + page - 1u) & ~(page - 1u);
                    }
                    copy_off += sizeof(DarwinMachOolDescriptor);
                } else if (dtype == 2) {
                    copy_off += sizeof(DarwinMachOolDescriptor);
                } else if (dtype == 4) {
                    copy_off += sizeof(DarwinMachGuardedPortDescriptor);
                } else {
                    copy_off += sizeof(DarwinMachPortDescriptor);
                }
            }
        }
        if (view) host_memory_unmap(view, total_ool_bytes);
        KernelObjectKey source_obj;
        KernelObjectId obj_id = {0};
        if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                         total_ool_bytes, &source_obj, &obj_id);
        host_memory_close(handle);
        if (err) {
            if (kernel_object_valid(obj_id)) kernel_object_put(state->channels->objects, obj_id);
            return err == -LINUX_EFAULT ? MACH_SEND_INVALID_DATA : DARWIN_KERN_NO_SPACE;
        }
        int add_err = darwin_mach_moves_add_object(moves, obj_id, &arena_obj_idx);
        if (add_err) {
            kernel_object_put(state->channels->objects, obj_id);
            return add_err;
        }
        moves->ool_created[moves->ool_count++] = obj_id;
    }

    uint64_t arena_off = 0;
    size_t offset = sizeof(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (offset + sizeof(DarwinMachPortDescriptor) > length) return MACH_SEND_INVALID_DATA;
        unsigned char *at = (unsigned char *)body + offset;
        uint8_t dtype = at[11];
        if (dtype == 1 || dtype == 3) { // MACH_MSG_OOL_DESCRIPTOR / MACH_MSG_OOL_VOLATILE_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) return MACH_SEND_INVALID_DATA;
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            if (ool.size) {
                ool.address = DARWIN_OOL_PACKED_BIT | ((uint64_t)arena_obj_idx << 48) | arena_off;
                arena_off += ((uint64_t)ool.size + page - 1u) & ~(page - 1u);
            } else {
                ool.address = 0;
            }
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 2) { // MACH_MSG_OOL_PORTS_DESCRIPTOR
            if (offset + sizeof(DarwinMachOolDescriptor) > length) return MACH_SEND_INVALID_DATA;
            DarwinMachOolDescriptor ool;
            memcpy(&ool, at, sizeof(ool));
            uint8_t pdisp = ool.pad;
            const int p_make_so = pdisp == MACH_MAKE_SEND_ONCE;
            const int p_move_so = pdisp == MACH_MOVE_SEND_ONCE;
            const int p_so = p_make_so || p_move_so;
            if (!p_so && pdisp != MACH_COPY_SEND && pdisp != MACH_MOVE_SEND && pdisp != MACH_MAKE_SEND)
                return MACH_SEND_INVALID_RIGHT;
            if (ool.size) {
                if (!instance || ool.size > 4096) return MACH_SEND_INVALID_DATA;
                uint64_t byte_size = (uint64_t)ool.size * sizeof(uint32_t);
                const uint64_t page = memory->page_size;
                uint64_t alloc_size = (byte_size + page - 1) & ~(page - 1);
                int64_t handle;
                if (host_memory_create(alloc_size, &handle)) return DARWIN_KERN_NO_SPACE;
                uint32_t *view = host_memory_map(handle, alloc_size);
                int err = view ? host_memory_grow(handle, view, 0, alloc_size) : -LINUX_ENOMEM;
                if (!err && guest_copy_in(memory, ool.address, view, byte_size)) err = -LINUX_EFAULT;
                int port_err = 0;
                if (!err) {
                    for (uint32_t k = 0; k < ool.size; ++k) {
                        uint32_t pname = view[k];
                        if (!pname || pname == UINT32_MAX) continue;
                        DarwinPort *p = darwin_port(state, pname);
                        if (p && p->kind == DARWIN_PORT_DEAD && p->dead_refs &&
                            (pdisp == MACH_COPY_SEND || pdisp == MACH_MOVE_SEND || p_move_so)) {
                            view[k] = UINT32_MAX;
                            continue;
                        }
                        if (!p || (p->kind != DARWIN_PORT_RECEIVE && p->kind != DARWIN_PORT_REMOTE)) {
                            port_err = MACH_SEND_INVALID_RIGHT;
                            break;
                        }
                        if (p_make_so || pdisp == MACH_MAKE_SEND) {
                            if (p->kind != DARWIN_PORT_RECEIVE) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                        } else if (p_move_so) {
                            if (!p->send_once_refs || moves->send_onces >= moves->cap) {
                                port_err = MACH_SEND_INVALID_RIGHT;
                                break;
                            }
                            uint32_t used = 1 + (destination == p && destination_disposition == MACH_MOVE_SEND_ONCE);
                            for (uint32_t j = 0; j < moves->send_onces; ++j) used += moves->send_once[j] == p;
                            if (used > p->send_once_refs) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                            moves->send_once[moves->send_onces++] = p;
                        } else {
                            if (!p->send_refs) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                            if (pdisp == MACH_MOVE_SEND) {
                                if (moves->sends >= moves->cap) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                                uint32_t used = 1 + (destination == p && destination_disposition == MACH_MOVE_SEND);
                                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == p;
                                if (used > p->send_refs) { port_err = MACH_SEND_INVALID_RIGHT; break; }
                                moves->send[moves->sends++] = p;
                            }
                        }
                        port_err = darwin_mach_export(task, p);
                        if (port_err) break;
                        view[k] = p->channel;
                        if (!p_so) {
                            port_err = darwin_mach_moves_add_inflight_send(moves, p->channel);
                            if (port_err) break;
                        }
                    }
                }
                if (view) host_memory_unmap(view, alloc_size);
                KernelObjectKey source_obj;
                KernelObjectId obj_id = {0};
                if (!err && !port_err)
                    err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                                  alloc_size, &source_obj, &obj_id);
                host_memory_close(handle);
                if (port_err) return port_err;
                if (err) {
                    if (kernel_object_valid(obj_id)) kernel_object_put(state->channels->objects, obj_id);
                    return err == -LINUX_EFAULT ? MACH_SEND_INVALID_DATA : DARWIN_KERN_NO_SPACE;
                }
                uint32_t ool_obj_idx = 0;
                int add_err = darwin_mach_moves_add_object(moves, obj_id, &ool_obj_idx);
                if (add_err) {
                    kernel_object_put(state->channels->objects, obj_id);
                    return add_err;
                }
                ool.address = ool_obj_idx;
                moves->ool_created[moves->ool_count++] = obj_id;
            } else {
                ool.address = 0;
            }
            ool.pad = p_so ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
            memcpy(at, &ool, sizeof(ool));
            offset += sizeof(ool);
            continue;
        }
        if (dtype == 4) { // MACH_MSG_GUARDED_PORT_DESCRIPTOR
            if (offset + sizeof(DarwinMachGuardedPortDescriptor) > length) return MACH_SEND_INVALID_DATA;
            DarwinMachGuardedPortDescriptor guarded;
            memcpy(&guarded, at, sizeof(guarded));
            const int g_recv = guarded.disposition == MACH_MOVE_RECEIVE;
            const int g_make_so = guarded.disposition == MACH_MAKE_SEND_ONCE;
            const int g_move_so = guarded.disposition == MACH_MOVE_SEND_ONCE;
            const int g_so = g_make_so || g_move_so;
            if (!g_recv && !g_so && guarded.disposition != MACH_COPY_SEND &&
                guarded.disposition != MACH_MOVE_SEND && guarded.disposition != MACH_MAKE_SEND)
                return MACH_SEND_INVALID_RIGHT;
            if (guarded.name && guarded.name != UINT32_MAX) {
                DarwinPort *port = darwin_port(state, guarded.name);
                if (port && port->kind == DARWIN_PORT_DEAD && port->dead_refs &&
                    (guarded.disposition == MACH_COPY_SEND || guarded.disposition == MACH_MOVE_SEND || g_move_so)) {
                    guarded.name = UINT32_MAX;
                    guarded.disposition = g_so ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
                    memcpy(at, &guarded, sizeof(guarded));
                    offset += sizeof(guarded);
                    continue;
                }
                if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE))
                    return MACH_SEND_INVALID_RIGHT;
                if (g_recv) {
                    if (port->kind != DARWIN_PORT_RECEIVE || port == destination || port->receiver || port->timer)
                        return MACH_SEND_INVALID_RIGHT;
                    if (moves->receives >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                    for (uint32_t j = 0; j < moves->receives; ++j)
                        if (moves->receive[j] == port) return MACH_SEND_INVALID_RIGHT;
                    moves->receive[moves->receives++] = port;
                    guarded.context = port->queue_limit;
                    if (port->options & DARWIN_MPO_ENFORCE_REPLY_PORT) guarded.context |= MACH_CHANNEL_ENFORCE_REPLY;
                } else if (g_make_so || guarded.disposition == MACH_MAKE_SEND) {
                    if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
                } else if (g_move_so) {
                    if (!port->send_once_refs || moves->send_onces >= moves->cap)
                        return MACH_SEND_INVALID_RIGHT;
                    uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND_ONCE);
                    for (uint32_t j = 0; j < moves->send_onces; ++j) used += moves->send_once[j] == port;
                    if (used > port->send_once_refs) return MACH_SEND_INVALID_RIGHT;
                    moves->send_once[moves->send_onces++] = port;
                } else {
                    if (!port->send_refs) return MACH_SEND_INVALID_RIGHT;
                    if (guarded.disposition == MACH_MOVE_SEND) {
                        if (moves->sends >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                        uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND);
                        for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == port;
                        if (used > port->send_refs) return MACH_SEND_INVALID_RIGHT;
                        moves->send[moves->sends++] = port;
                    }
                }
                int result = darwin_mach_export(task, port);
                if (result) return result;
                guarded.name = port->channel;
                if (g_so && !moves->desc_reply_channel) moves->desc_reply_channel = port->channel;
                if (!g_recv && !g_so) {
                    result = darwin_mach_moves_add_inflight_send(moves, port->channel);
                    if (result) return result;
                }
            }
            guarded.disposition = g_recv ? MACH_MOVE_RECEIVE : g_so ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
            memcpy(at, &guarded, sizeof(guarded));
            offset += sizeof(guarded);
            continue;
        }
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, at, sizeof(descriptor));
        offset += sizeof(descriptor);
        const int moving_receive = descriptor.disposition == MACH_MOVE_RECEIVE;
        const int making_send_once = descriptor.disposition == MACH_MAKE_SEND_ONCE;
        const int moving_send_once = descriptor.disposition == MACH_MOVE_SEND_ONCE;
        const int send_once = making_send_once || moving_send_once;
        if (descriptor.type || (!moving_receive && !send_once && descriptor.disposition != MACH_COPY_SEND &&
                                descriptor.disposition != MACH_MOVE_SEND && descriptor.disposition != MACH_MAKE_SEND))
            return MACH_SEND_INVALID_RIGHT;
        descriptor.pad = 0;
        if (!moving_receive && !send_once && descriptor.name == DARWIN_BOOTSTRAP && state->bootstrap_refs) {
            if (descriptor.disposition == MACH_MAKE_SEND) return MACH_SEND_INVALID_RIGHT;
            descriptor.type = MACH_CHANNEL_BOOTSTRAP;
            descriptor.name = 0;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (!moving_receive && !send_once && ((descriptor.name == DARWIN_AUDIT_SESSION && state->audit_refs) ||
            (descriptor.name && descriptor.name != UINT32_MAX &&
             darwin_port(state, descriptor.name) &&
             darwin_port(state, descriptor.name)->kind == DARWIN_PORT_AUDIT_SESSION))) {
            int32_t target_asid = descriptor.name == DARWIN_AUDIT_SESSION
                ? darwin_audit_info(task).session : darwin_port(state, descriptor.name)->watch_pid;
            if (descriptor.name != DARWIN_AUDIT_SESSION) {
                DarwinPort *ap = darwin_port(state, descriptor.name);
                if (!ap->send_refs) return MACH_SEND_INVALID_RIGHT;
                if (descriptor.disposition == MACH_MOVE_SEND) {
                    if (moves->sends >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                    uint32_t used = 1 + (destination == ap && destination_disposition == MACH_MOVE_SEND);
                    for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == ap;
                    if (used > ap->send_refs) return MACH_SEND_INVALID_RIGHT;
                    moves->send[moves->sends++] = ap;
                }
            }
            descriptor.type = MACH_CHANNEL_AUDIT_SESSION;
            descriptor.name = (uint32_t)target_asid;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        const KernelProcessTable *table = task->process->instance ? task->process->instance->processes : NULL;
        const KernelDarwinProcessArea *area = table && table->records ? kernel_ptable_darwin_area(table->records) : NULL;
        int32_t init_pid = area && area->init ? area->init : 1;
        int32_t recv_pid = (msg_id == 70000 && destination && destination->channel && state->channels)
                           ? kernel_channel_receiver_pid(state->channels, destination->channel) : 0;
        DarwinPort *task_port = darwin_port(state, descriptor.name);
        if (!moving_receive && !send_once &&
            ((descriptor.name == DARWIN_TASK_SELF &&
              !(msg_id == 70000 && (recv_pid == init_pid || recv_pid == task->process->pid))) ||
             (task_port && (task_port->kind == DARWIN_PORT_TASK_NAME || task_port->kind == DARWIN_PORT_TASK_ID_TOKEN)))) {
            int32_t target_pid = descriptor.name == DARWIN_TASK_SELF
                ? kernel_getpid(task) : task_port->watch_pid;
            if (descriptor.name != DARWIN_TASK_SELF) {
                DarwinPort *tp = darwin_port(state, descriptor.name);
                if (!tp->send_refs) return MACH_SEND_INVALID_RIGHT;
                if (descriptor.disposition == MACH_MOVE_SEND) {
                    if (moves->sends >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                    uint32_t used = 1 + (destination == tp && destination_disposition == MACH_MOVE_SEND);
                    for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == tp;
                    if (used > tp->send_refs) return MACH_SEND_INVALID_RIGHT;
                    moves->send[moves->sends++] = tp;
                }
            }
            descriptor.type = descriptor.name == DARWIN_TASK_SELF ? MACH_CHANNEL_TASK_SELF :
                              task_port && task_port->kind == DARWIN_PORT_TASK_ID_TOKEN ?
                              MACH_CHANNEL_TASK_ID_TOKEN : MACH_CHANNEL_TASK_NAME;
            descriptor.name = (uint32_t)target_pid;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (!moving_receive && !send_once && descriptor.name && descriptor.name != UINT32_MAX &&
            darwin_port(state, descriptor.name) &&
            (darwin_port(state, descriptor.name)->kind == DARWIN_PORT_IOKIT ||
             (darwin_port(state, descriptor.name)->kind == DARWIN_PORT_SERVICE &&
              darwin_port(state, descriptor.name)->iokit_object))) {
            DarwinPort *ip = darwin_port(state, descriptor.name);
            if (!ip->send_refs) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_SEND) {
                if (moves->sends >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == ip && destination_disposition == MACH_MOVE_SEND);
                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == ip;
                if (used > ip->send_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send[moves->sends++] = ip;
            }
            descriptor.type = MACH_CHANNEL_IOKIT;
            descriptor.name = ip->iokit_object;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (!moving_receive && !send_once && descriptor.name && descriptor.name != UINT32_MAX &&
            darwin_port(state, descriptor.name) &&
            darwin_port(state, descriptor.name)->kind == DARWIN_PORT_SERVICE) {
            DarwinPort *sp = darwin_port(state, descriptor.name);
            if (!sp->send_refs) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_SEND) {
                if (moves->sends >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == sp && destination_disposition == MACH_MOVE_SEND);
                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == sp;
                if (used > sp->send_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send[moves->sends++] = sp;
            }
            descriptor.type = MACH_CHANNEL_SERVICE_PROXY;
            descriptor.name = sp->service_flags;
            descriptor.disposition = MACH_MOVE_SEND;
            descriptor.reserved = 0;
            descriptor.pad = 0;
            memcpy(at, &descriptor, sizeof(descriptor));
            continue;
        }
        if (descriptor.name && descriptor.name != UINT32_MAX) {
            DarwinPort *port = darwin_port(state, descriptor.name);
            if (port && port->kind == DARWIN_PORT_DEAD && port->dead_refs &&
                (descriptor.disposition == MACH_COPY_SEND || descriptor.disposition == MACH_MOVE_SEND || moving_send_once)) {
                descriptor.name = UINT32_MAX;
                descriptor.disposition = send_once ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
                descriptor.reserved = 0;
                descriptor.pad = 0;
                memcpy(at, &descriptor, sizeof(descriptor));
                continue;
            }
            if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE &&
                          !darwin_object_port(port))) return MACH_SEND_INVALID_RIGHT;
            if (moving_receive) {
                uint32_t type = port->options & DARWIN_MPO_PORT_TYPE;
                const int service = type == DARWIN_MPO_SERVICE_PORT;
                const int connection = type == DARWIN_MPO_CONNECTION_PORT ||
                                       type == DARWIN_MPO_CONNECTION_PORT_WITH_PORT_ARRAY;
                // Ordinary moves clear the old receiver's guard. The initial process may
                // hand off a service port once, after which the receive right is immovable.
                // Reply enforcement constrains replies, not transfer of the receive right.
                if (port->kind != DARWIN_PORT_RECEIVE || port == destination ||
                    (port->options & DARWIN_MPO_IMMOVABLE_RECEIVE) ||
                    (type && !connection && (!service || !darwin_manages_service_ports(task))) ||
                    port->receiver || port->timer) return MACH_SEND_INVALID_RIGHT;
                if (moves->receives >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                for (uint32_t j = 0; j < moves->receives; ++j)
                    if (moves->receive[j] == port) return MACH_SEND_INVALID_RIGHT;
                moves->receive[moves->receives++] = port;
                descriptor.pad = port->queue_limit;
                if (service) descriptor.pad |= MACH_CHANNEL_SERVICE_RECEIVE;
                if (port->options & DARWIN_MPO_ENFORCE_REPLY_PORT) descriptor.pad |= MACH_CHANNEL_ENFORCE_REPLY;
            } else if (making_send_once) {
                if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
            } else if (moving_send_once) {
                if (!port->send_once_refs || darwin_object_port(port) || moves->send_onces >= moves->cap)
                    return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND_ONCE);
                for (uint32_t j = 0; j < moves->send_onces; ++j) used += moves->send_once[j] == port;
                if (used > port->send_once_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send_once[moves->send_onces++] = port;
            } else if (descriptor.disposition == MACH_MAKE_SEND) {
                if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
            } else if (!port->send_refs) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_SEND) {
                if (moves->sends >= moves->cap) return MACH_SEND_INVALID_RIGHT;
                uint32_t used = 1 + (destination == port && destination_disposition == MACH_MOVE_SEND);
                for (uint32_t j = 0; j < moves->sends; ++j) used += moves->send[j] == port;
                if (used > port->send_refs) return MACH_SEND_INVALID_RIGHT;
                moves->send[moves->sends++] = port;
            }
            if (darwin_object_port(port)) {
                uint32_t obj_idx = 0;
                int add_err = darwin_mach_moves_add_object(moves, port->object, &obj_idx);
                if (add_err) return add_err;
                descriptor.type = MACH_CHANNEL_OBJECT;
                descriptor.name = obj_idx;
            } else {
                int result = darwin_mach_export(task, port);
                if (result) return result;
                descriptor.name = port->channel;
                if (send_once && !moves->desc_reply_channel) moves->desc_reply_channel = port->channel;
                if (!moving_receive && !send_once) {
                    result = darwin_mach_moves_add_inflight_send(moves, port->channel);
                    if (result) return result;
                }
            }
        }
        descriptor.disposition = moving_receive ? MACH_MOVE_RECEIVE :
            send_once ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
        descriptor.reserved = 0;
        memcpy(at, &descriptor, sizeof(descriptor));
    }
    return DARWIN_KERN_SUCCESS;
}

typedef struct {
    DarwinMachEnvelope envelope;
    KernelChannelPart parts[2];
} DarwinMachQueuedMessage;

static int darwin_mach_prepare_prefix(KernelTask *task, const DarwinPort *port, DarwinMachQueuedMessage *queued,
                                      KernelChannelMessage *messages) {
    assert((queued && messages) || !port->messages); // the caller made room for the port's message_count
    for (const DarwinMachPacket *packet = port->messages; packet; packet = packet->next, ++queued, ++messages) {
        queued->envelope = (DarwinMachEnvelope){.header = packet->header};
        queued->envelope.header.remote_port = queued->envelope.header.local_port = 0;
        memcpy(queued->envelope.audit, packet->audit, sizeof(packet->audit));
        queued->envelope.backup_name = packet->backup_name;
        queued->envelope.backup_guard = packet->backup_guard;
        if (packet->header.remote_port) {
            DarwinPort *reply = darwin_port(kernel_darwin_state(task->process), packet->header.remote_port);
            const unsigned rdisp = packet->header.bits & 255u;
            const int has_right = rdisp == MACH_MOVE_SEND_ONCE ? (reply && reply->send_once_refs)
                                : rdisp == MACH_MOVE_SEND ? (reply && reply->send_refs) : 0;
            if (!has_right) return MACH_SEND_INVALID_RIGHT;
            int error = darwin_mach_export(task, reply);
            if (error) return error;
            queued->envelope.reply_channel = reply->channel;
        }
        queued->parts[0] = (KernelChannelPart){&queued->envelope, sizeof(queued->envelope)};
        queued->parts[1] = (KernelChannelPart){packet->body, packet->header.size - sizeof(packet->header)};
        *messages = (KernelChannelMessage){.parts = queued->parts, .count = 2, .objects = &packet->objects};
    }
    return 0;
}

static int darwin_mach_send_moves(KernelTask *task, uint32_t carrier, KernelChannelMessage message,
                                   const DarwinMachMoves *moves) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    size_t total = 0;
    for (uint32_t i = 0; i < moves->receives; ++i) total += moves->receive[i]->message_count;
    if (total >= KERNEL_CHANNEL_SLOTS) return MACH_SEND_TIMED_OUT;
    DarwinMachQueuedMessage *queued = total ? malloc(total * sizeof(*queued)) : NULL;
    KernelChannelMessage *prefix = total ? malloc(total * sizeof(*prefix)) : NULL;
    if (total && (!queued || !prefix)) {
        free(queued);
        free(prefix);
        return DARWIN_KERN_NO_SPACE;
    }
    KernelChannelMove stack_transfers[MACH_CHANNEL_DESCRIPTORS];
    KernelChannelMove *transfers = moves->receives <= MACH_CHANNEL_DESCRIPTORS
        ? stack_transfers : malloc((size_t)moves->receives * sizeof(*transfers));
    if (!transfers) {
        free(queued);
        free(prefix);
        return DARWIN_KERN_NO_SPACE;
    }
    size_t offset = 0;
    for (uint32_t i = 0; i < moves->receives; ++i) {
        DarwinPort *port = moves->receive[i];
        int error = darwin_mach_prepare_prefix(task, port, queued + offset, prefix + offset);
        if (error) {
            if (transfers != stack_transfers) free(transfers);
            free(queued);
            free(prefix);
            return error;
        }
        transfers[i] = (KernelChannelMove){.channel = port->channel, .prefix = prefix + offset,
                                           .count = port->message_count};
        offset += port->message_count;
    }
    for (size_t j = 0; j < offset; ++j) {
        if (queued[j].envelope.reply_channel && (queued[j].envelope.header.bits & 255u) == MACH_MOVE_SEND)
            kernel_channel_sender_add(state->channels, queued[j].envelope.reply_channel);
    }
    int error = kernel_channel_send_moves(state->channels, carrier, message, transfers, moves->receives);
    if (error) {
        for (size_t j = 0; j < offset; ++j) {
            if (queued[j].envelope.reply_channel && (queued[j].envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, queued[j].envelope.reply_channel);
        }
    }
    if (transfers != stack_transfers) free(transfers);
    free(queued);
    free(prefix);
    if (error == -LINUX_EAGAIN) return error;
    if (error == -LINUX_EINVAL || error == -LINUX_EPERM) return MACH_SEND_INVALID_RIGHT;
    return error ? DARWIN_MACH_SEND_INVALID_DEST : 0;
}

static void darwin_mach_finish_move(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    // The shared carrier owns the receive right and queued packets. Drop only
    // the old private packet wrappers and task-local reply references.
    port->channel_owner = 0;
    while (port->messages) {
        darwin_mach_drop_reply(state, &port->messages->header, 0);
        darwin_mach_pop(state, darwin, port);
    }
    darwin_mach_clear(state, darwin, port);
    darwin_port_replace_keep_name(state, port,
                                  (DarwinPort){.name = port->name, .slot = port->slot, .kind = DARWIN_PORT_REMOTE,
                                               .channel = port->channel, .send_refs = port->send_refs,
                                               .send_once_refs = port->send_once_refs});
    if (port->send_refs && port->channel && state->channels) {
        port->counted_sender = 1;
        kernel_channel_sender_add(state->channels, port->channel);
    }
    darwin_mach_forget_unreferenced(state, port);
}

static int darwin_mach_send_channel(KernelTask *task, const DarwinHost *darwin,
                                    DarwinPort *port, DarwinMachHeader header, void *body, size_t length) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    unsigned disposition = header.bits & 255;
    if (port->kind == DARWIN_PORT_DEAD) {
        if ((disposition == MACH_COPY_SEND || disposition == MACH_MOVE_SEND || disposition == MACH_MOVE_SEND_ONCE) &&
            port->dead_refs)
            return DARWIN_MACH_SEND_INVALID_DEST;
        return MACH_SEND_INVALID_RIGHT;
    }
    if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
        if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
    } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
        (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
        return MACH_SEND_INVALID_RIGHT;
    if (port->kind == DARWIN_PORT_RECEIVE) {
        int error = darwin_mach_export(task, port);
        if (error) return error;
    }
    if (!state->channels || !port->channel) return DARWIN_MACH_SEND_INVALID_DEST;
    if (!kernel_darwin_voucher_valid(state, header.voucher)) return MACH_SEND_INVALID_DATA;

    const uint32_t complex = header.bits & 0x80000000u;
    DarwinMachEnvelope envelope = {.header = {.bits = complex | (((disposition == MACH_MOVE_SEND_ONCE ||
        disposition == MACH_MAKE_SEND_ONCE) ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND) << 8),
        .size = header.size, .id = header.id}};
    DarwinMachMoves moves;
    darwin_mach_moves_init(&moves);
    if (header.local_port) {
        unsigned reply_disp = (header.bits >> 8) & 255;
        if (reply_disp == MACH_MAKE_SEND_ONCE || reply_disp == MACH_MAKE_SEND) {
            DarwinPort *reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply) return MACH_SEND_INVALID_RIGHT;
            int error = darwin_mach_export(task, reply);
            if (error) return error;
            envelope.reply_channel = reply->channel;
            envelope.header.bits |= (reply_disp == MACH_MAKE_SEND_ONCE ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND);
            if (reply_disp != MACH_MAKE_SEND_ONCE) {
                error = darwin_mach_moves_add_inflight_send(&moves, reply->channel);
                if (error) return error;
            }
        } else if (reply_disp == MACH_COPY_SEND || reply_disp == MACH_MOVE_SEND) {
            if (header.local_port != UINT32_MAX) {
                DarwinPort *reply = darwin_port(state, header.local_port);
                if (reply && reply->kind == DARWIN_PORT_DEAD && reply->dead_refs) {
                    // XNU marshals a dead reply port in msgh_local_port without failing the send.
                } else {
                    uint32_t needed = (reply_disp == MACH_MOVE_SEND) ? (1u + (reply == port && disposition == MACH_MOVE_SEND)) : 1u;
                    if (!reply || reply->send_refs < needed) return MACH_SEND_INVALID_RIGHT;
                    if (reply_disp == MACH_MOVE_SEND && moves.sends >= moves.cap) return MACH_SEND_INVALID_RIGHT;
                    int error = darwin_mach_export(task, reply);
                    if (error) return error;
                    envelope.reply_channel = reply->channel;
                    envelope.header.bits |= MACH_MOVE_SEND;
                    error = darwin_mach_moves_add_inflight_send(&moves, reply->channel);
                    if (error) return error;
                    if (reply_disp == MACH_MOVE_SEND) moves.send[moves.sends++] = reply;
                }
            }
        } else {
            return MACH_SEND_INVALID_RIGHT;
        }
    }
    int parsed = complex ? darwin_mach_copyin_channel(task, port, disposition, header.id, body, length, &moves) : 0;
    if (parsed) {
        for (uint32_t i = 0; i < moves.ool_count; ++i)
            kernel_object_put(state->channels->objects, moves.ool_created[i]);
        darwin_mach_moves_destroy(&moves);
        return parsed;
    }
    // XNU-style dynamic overflow object table: when a message carries >62 KernelObjectIds
    // (e.g. >64 IOSurface ports in a CoreAnimation commit), spill the extra IDs into a
    // shared-memory object with per-object inflight holds.
    uint32_t ext_inflight_taken = 0;
    if (moves.ext_obj_count) {
        Instance *instance = task->process->instance;
        if (!instance || moves.objects.count >= MACH_CHANNEL_DESCRIPTORS ||
            (moves.ool_count >= moves.cap && darwin_mach_moves_ensure(&moves, moves.ool_count + 2u))) {
            for (uint32_t i = 0; i < moves.ool_count; ++i)
                kernel_object_put(state->channels->objects, moves.ool_created[i]);
            darwin_mach_moves_destroy(&moves);
            return DARWIN_KERN_NO_SPACE;
        }
        int err = 0;
        for (uint32_t j = 0; j < moves.ext_obj_count; ++j) {
            if (kernel_object_inflight_take(state->channels->objects, moves.ext_objects[j])) {
                err = -LINUX_EINVAL;
                break;
            }
            ++ext_inflight_taken;
        }
        const uint64_t page = task->process->memory->page_size;
        uint64_t raw_bytes = sizeof(DarwinMachExtObjsHeader) + (uint64_t)moves.ext_obj_count * sizeof(KernelObjectId);
        uint64_t alloc_size = (raw_bytes + page - 1u) & ~(page - 1u);
        int64_t handle = -1;
        if (!err && host_memory_create(alloc_size, &handle)) err = -LINUX_ENOMEM;
        void *view = !err ? host_memory_map(handle, alloc_size) : NULL;
        if (!err) err = view ? host_memory_grow(handle, view, 0, alloc_size) : -LINUX_ENOMEM;
        if (!err) {
            DarwinMachExtObjsHeader hdr = {.count = moves.ext_obj_count, .pad = 0};
            memcpy(view, &hdr, sizeof(hdr));
            memcpy((unsigned char *)view + sizeof(hdr), moves.ext_objects,
                   (size_t)moves.ext_obj_count * sizeof(KernelObjectId));
        }
        if (view) host_memory_unmap(view, alloc_size);
        KernelObjectKey source_obj;
        KernelObjectId obj_id = {0};
        if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                         alloc_size, &source_obj, &obj_id);
        if (handle >= 0) host_memory_close(handle);
        if (err) {
            if (kernel_object_valid(obj_id)) kernel_object_put(state->channels->objects, obj_id);
            for (uint32_t j = 0; j < ext_inflight_taken; ++j)
                kernel_object_inflight_drop(state->channels->objects, moves.ext_objects[j]);
            for (uint32_t i = 0; i < moves.ool_count; ++i)
                kernel_object_put(state->channels->objects, moves.ool_created[i]);
            darwin_mach_moves_destroy(&moves);
            return err == -LINUX_EINVAL ? MACH_SEND_INVALID_RIGHT : DARWIN_KERN_NO_SPACE;
        }
        envelope.ext_objs_obj = moves.objects.count + 1u;
        moves.objects.ids[moves.objects.count++] = obj_id;
        moves.ool_created[moves.ool_count++] = obj_id;
    }
    // XNU-style dynamic large message spill: when body exceeds MACH_INLINE_MAX (up to
    // MACH_MESSAGE_MAX = 16 MiB), transfer the body via a shared-memory object instead of
    // bloating KernelChannelPayloads.
    size_t inline_length = length;
    if (length > MACH_INLINE_MAX) {
        Instance *instance = task->process->instance;
        if (!instance || moves.objects.count >= MACH_CHANNEL_DESCRIPTORS ||
            (moves.ool_count >= moves.cap && darwin_mach_moves_ensure(&moves, moves.ool_count + 1u))) {
            for (uint32_t j = 0; j < ext_inflight_taken; ++j)
                kernel_object_inflight_drop(state->channels->objects, moves.ext_objects[j]);
            for (uint32_t i = 0; i < moves.ool_count; ++i)
                kernel_object_put(state->channels->objects, moves.ool_created[i]);
            darwin_mach_moves_destroy(&moves);
            return DARWIN_KERN_NO_SPACE;
        }
        const uint64_t page = task->process->memory->page_size;
        uint64_t alloc_size = ((uint64_t)length + page - 1u) & ~(page - 1u);
        int64_t handle = -1;
        int err = host_memory_create(alloc_size, &handle) ? -LINUX_ENOMEM : 0;
        void *view = !err ? host_memory_map(handle, alloc_size) : NULL;
        if (!err) err = view ? host_memory_grow(handle, view, 0, alloc_size) : -LINUX_ENOMEM;
        if (!err) memcpy(view, body, length);
        if (view) host_memory_unmap(view, alloc_size);
        KernelObjectKey source_obj;
        KernelObjectId obj_id = {0};
        if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                         alloc_size, &source_obj, &obj_id);
        if (handle >= 0) host_memory_close(handle);
        if (err) {
            if (kernel_object_valid(obj_id)) kernel_object_put(state->channels->objects, obj_id);
            for (uint32_t j = 0; j < ext_inflight_taken; ++j)
                kernel_object_inflight_drop(state->channels->objects, moves.ext_objects[j]);
            for (uint32_t i = 0; i < moves.ool_count; ++i)
                kernel_object_put(state->channels->objects, moves.ool_created[i]);
            darwin_mach_moves_destroy(&moves);
            return DARWIN_KERN_NO_SPACE;
        }
        envelope.ext_body_obj = moves.objects.count + 1u;
        moves.objects.ids[moves.objects.count++] = obj_id;
        moves.ool_created[moves.ool_count++] = obj_id;
        inline_length = 0;
    }
    darwin_audit_token(task, envelope.audit);
    const KernelChannelPart parts[] = {{&envelope, sizeof(envelope)}, {body, inline_length}};
    const size_t part_count = inline_length ? 2 : 1;
    const uint32_t send_once_reply = envelope.reply_channel ? envelope.reply_channel : moves.desc_reply_channel;
    // Hold an in-flight sender reference on every send right serialized into this
    // message so MOVE_SEND handoffs between processes cannot transiently drop
    // send_count to 0 and trigger a spurious MACH_NOTIFY_NO_SENDERS.
    for (uint32_t i = 0; i < moves.inflight_send_count; ++i)
        kernel_channel_sender_add(state->channels, moves.inflight_sends[i]);
    int result;
    if (moves.receives || moves.objects.count) {
        const KernelChannelMessage message = {.parts = parts, .count = part_count, .objects = &moves.objects,
                                              .reply_channel = send_once_reply};
        result = darwin_mach_send_moves(task, port->channel, message, &moves);
    } else {
        int error = disposition == MACH_MOVE_SEND_ONCE
            ? kernel_channel_try_send_urgent(state->channels, port->channel, parts, part_count, send_once_reply)
            : kernel_channel_try_send_reply(state->channels, port->channel, parts, part_count, send_once_reply);
        result = error == -LINUX_EAGAIN ? error : error ? DARWIN_MACH_SEND_INVALID_DEST : 0;
    }
    for (uint32_t i = 0; i < moves.ool_count; ++i)
        kernel_object_put(state->channels->objects, moves.ool_created[i]);
    if (result) {
        for (uint32_t i = 0; i < moves.inflight_send_count; ++i)
            kernel_channel_sender_drop(state->channels, moves.inflight_sends[i]);
        for (uint32_t j = 0; j < ext_inflight_taken; ++j)
            kernel_object_inflight_drop(state->channels->objects, moves.ext_objects[j]);
        if (result == DARWIN_MACH_SEND_INVALID_DEST && (port->dead_name_notify || port->send_possible_notify) &&
            kernel_channel_is_dead(state->channels, port->channel))
            darwin_deliver_dead_name(task, darwin, port);
        darwin_mach_moves_destroy(&moves);
        return result;
    }
    for (uint32_t i = 0; i < moves.sends; ++i) --moves.send[i]->send_refs;
    for (uint32_t i = 0; i < moves.send_onces; ++i) --moves.send_once[i]->send_once_refs;
    if (disposition == MACH_MOVE_SEND) --port->send_refs;
    if (disposition == MACH_MOVE_SEND_ONCE) --port->send_once_refs;
    for (uint32_t i = 0; i < moves.sends; ++i) {
        DarwinPort *moved = moves.send[i];
        if (darwin_object_port(moved) && !moved->send_refs) darwin_object_port_drop(state, moved);
        else darwin_mach_forget_unreferenced(state, moved);
    }
    for (uint32_t i = 0; i < moves.send_onces; ++i) darwin_mach_forget_unreferenced(state, moves.send_once[i]);
    for (uint32_t i = 0; i < moves.receives; ++i) {
        darwin_mach_finish_move(state, darwin, moves.receive[i]);
        state->mach_refill = 1;
    }
    darwin_mach_moves_destroy(&moves);
    if (port->kind == DARWIN_PORT_RECEIVE) kernel_darwin_poll_mach(task, darwin);
    darwin_mach_forget_unreferenced(state, port);
    // Both queue_message and kernel_channel_send_moves already ring the receiving
    // holders after publishing the packet. Do not wake every worker's service relay.
    return DARWIN_KERN_SUCCESS;
}

static int darwin_mach_send_wait(KernelTask *task, const DarwinHost *darwin,
                                 DarwinPort *port, uint64_t address, DarwinMachHeader header,
                                 uint32_t options, uint32_t timeout) {
    if (header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX) return MACH_SEND_INVALID_DATA;
    size_t length = header.size - sizeof(header);
    int complex = length && (header.bits & 0x80000000u);
    size_t need = complex ? 2 * length : length;
    unsigned char stack_buf[4096];
    unsigned char *heap_buf = NULL;
    // Copy the user message once. A complex body needs scratch space to translate its descriptors.
    unsigned char *original = NULL;
    if (length) {
        if (need <= sizeof(stack_buf)) {
            original = stack_buf;
        } else {
            heap_buf = malloc(need);
            if (!heap_buf) return DARWIN_KERN_NO_SPACE;
            original = heap_buf;
        }
    }
    if (length && guest_copy_in(task->process->memory, address + sizeof(header), original, length)) {
        free(heap_buf);
        return MACH_SEND_INVALID_DATA;
    }
    void *body = complex ? memcpy(original + length, original, length) : original;
    int result = darwin_mach_send_channel(task, darwin, port, header, body, length);
    if (result != -LINUX_EAGAIN) goto out;
    Instance *instance = task->process->instance;
    if (!instance || !instance->events || !instance->wake || !darwin || !darwin->unlock_before_wait || !darwin->lock_after_wait)
        goto out;

    // XNU semantics: MACH_SEND_TIMEOUT with timeout=0 returns MACH_SEND_TIMED_OUT
    // immediately on full queues (e.g. non-blocking os_log) instead of stalling callers;
    // when MACH_SEND_NOTIFY (0x80) is set, arm MACH_NOTIFY_SEND_POSSIBLE on the port.
    if ((options & MACH_SEND_TIMEOUT) && !timeout) {
        if ((options & 0x80u) && port->send_possible_notify) {
            port->send_possible_armed = 1;
            darwin_watch_writable(task, kernel_darwin_state(task->process), 1);
            ++kernel_darwin_state(task->process)->notify_watch_count;
            darwin_track_channel_port(kernel_darwin_state(task->process), port);
            kernel_darwin_state(task->process)->mach_refill = 1;
            darwin_sync_channel_notify_arm(task, kernel_darwin_state(task->process));
        }
        goto out;
    }
    const int64_t deadline = options & MACH_SEND_TIMEOUT ? kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000 : -1;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_OUT};
    KernelWakePoint *space = &instance->events->channel_space;
    KernelWakeWatch watch;
    kernel_wake_watch_call(instance->wake, &watch, space);
    kernel_wq_add(&watch.queue, &waiter);
    for (;;) {
        kernel_blocker_reset(&blocker);
        kernel_wake_arm(instance->wake, space);
        // Another thread may have moved or dropped the destination while this sender slept.
        port = darwin_port(kernel_darwin_state(task->process), header.remote_port);
        if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE)) {
            result = DARWIN_MACH_SEND_INVALID_DEST;
            break;
        }
        if (complex) memcpy(body, original, length);
        result = darwin_mach_send_channel(task, darwin, port, header, body, length);
        if (result != -LINUX_EAGAIN) break;
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) break;
        kernel_darwin_wait_unlock(kernel_current, darwin);
        int woke = (options & MACH_SEND_INTERRUPT)
                       ? kernel_blocker_wait_interruptible(&blocker, deadline)
                       : kernel_blocker_wait_control(&blocker, deadline);
        if (woke == -LINUX_EINTR && !(options & MACH_SEND_INTERRUPT))
            kernel_signal_recalc(task);
        kernel_darwin_wait_lock(kernel_current, darwin);
        if (woke) {
            if (woke == -LINUX_ETIMEDOUT) { result = MACH_SEND_TIMED_OUT; break; }
            if (options & MACH_SEND_INTERRUPT) { result = MACH_SEND_INTERRUPTED; break; }
            if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
                __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                result = -LINUX_ERESTARTNOINTR;
                break;
            }
        }
    }
    kernel_wq_remove(&watch.queue, &waiter);
    kernel_wake_unwatch_and_disarm(instance->wake, &watch);
    kernel_blocker_destroy(&blocker);
out:
    free(heap_buf);
    return result == -LINUX_EAGAIN ? MACH_SEND_TIMED_OUT : result;
}

int kernel_darwin_ingest_mach(KernelTask *task, const DarwinHost *darwin,
                              uint32_t name, uintptr_t receiver, const void *raw, uint32_t capacity) {
    DarwinPort *port = kernel_darwin_receive_port(kernel_darwin_state(task->process), name);
    if (!port || port->receiver != receiver) return 0;
    DarwinMachHeader header;
    if (capacity < sizeof(header)) return 0;
    memcpy(&header, raw, sizeof(header));
    // XNU ipc_mqueue_send semantics: send-once replies (e.g. libxpc async replies to
    // MPO_QLIMIT=0 reply ports) always bypass queue_limit.
    int bypass_qlimit = (((header.bits >> 8) & 255u) == MACH_MOVE_SEND_ONCE);
    if (!bypass_qlimit && port->message_count >= port->queue_limit) return 0;
    unsigned rdisp = header.bits & 255u;
    if (header.size < sizeof(header) || header.size > capacity || header.size > MACH_MESSAGE_MAX) return 0;
    if (header.remote_port && rdisp != MACH_MOVE_SEND && rdisp != MACH_MOVE_SEND_ONCE) return 0;
    header.local_port = name;
    size_t length = header.size - sizeof(header);
    size_t padded = (length + 3) & ~(size_t)3;
    const unsigned char *bytes = raw;
    size_t trailer = sizeof(header) + padded;
    uint32_t trailer_size;
    if (trailer + 8 > capacity) return 0;
    memcpy(&trailer_size, bytes + trailer + 4, sizeof(trailer_size));
    if (trailer_size < 8 || trailer_size > 128 || trailer + trailer_size > capacity) return 0;
    if ((header.bits & 0x80000000u) || header.remote_port || header.voucher) {
        DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), 0);
        if (!packet) return 0;
        packet->forwarded = malloc(trailer + trailer_size);
        if (!packet->forwarded) { darwin_mach_packet_free(kernel_darwin_state(task->process), packet); return 0; }
        memcpy(packet->forwarded, raw, trailer + trailer_size);
        packet->header = header;
        darwin_mach_enqueue(task, darwin, port, packet);
        return 1;
    }
    DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), padded);
    if (!packet) return 0;
    packet->header = header;
    memcpy(packet->body, bytes + sizeof(header), length);
    if (padded > length) memset(packet->body + length, 0, padded - length);
    if (trailer_size >= 52) memcpy(packet->audit, bytes + trailer + 20, sizeof(packet->audit));
    darwin_mach_enqueue(task, darwin, port, packet);
    return 0;
}

static int darwin_mach_send_local(KernelTask *task, const DarwinHost *darwin,
                                  DarwinPort *port, uint64_t address, DarwinMachHeader header,
                                  uint32_t options, uint32_t timeout) {
    unsigned disposition = header.bits & 255;
    if (port->kind == DARWIN_PORT_DEAD) {
        if ((disposition == MACH_COPY_SEND || disposition == MACH_MOVE_SEND || disposition == MACH_MOVE_SEND_ONCE) &&
            port->dead_refs)
            return DARWIN_MACH_SEND_INVALID_DEST;
        return MACH_SEND_INVALID_RIGHT;
    }
    if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
        if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
    } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
        (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
        return MACH_SEND_INVALID_RIGHT;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if ((header.bits & 0x80000000u) || !kernel_darwin_voucher_valid(state, header.voucher) ||
        header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX) return MACH_SEND_INVALID_DATA;

    // XNU ipc_mqueue_send semantics: send-once rights and MACH_SEND_ALWAYS bypass qlimit.
    int bypass_qlimit = (disposition == MACH_MOVE_SEND_ONCE || disposition == MACH_MAKE_SEND_ONCE ||
                         (options & 0x10000u /* MACH_SEND_ALWAYS */));
    if (!bypass_qlimit && port->message_count >= port->queue_limit) {
        if ((options & MACH_SEND_TIMEOUT) && !timeout) {
            if ((options & 0x80u /* MACH_SEND_NOTIFY */) && port->send_possible_notify) {
                port->send_possible_armed = 1;
                darwin_watch_writable(task, state, 1);
                ++state->notify_watch_count;
                darwin_track_channel_port(state, port);
                state->mach_refill = 1;
                darwin_sync_channel_notify_arm(task, state);
            }
            return MACH_SEND_TIMED_OUT;
        }
        if (!darwin || !darwin->unlock_before_wait || !darwin->lock_after_wait) return MACH_SEND_TIMED_OUT;
        const int64_t deadline = (options & MACH_SEND_TIMEOUT)
                                     ? kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000
                                     : -1;
        KernelThreadBlocker *send_blocker = darwin_task_blocker(task);
        if (!send_blocker) return DARWIN_KERN_NO_SPACE;
        DarwinMachWait wait = {.blocker = send_blocker};
        int wait_err = 0;
        for (;;) {
            if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                wait_err = MACH_SEND_INTERRUPTED;
                break;
            }
            port = kernel_darwin_receive_port(state, header.remote_port);
            if (!port) { wait_err = DARWIN_MACH_SEND_INVALID_DEST; break; }
            if (port->message_count < port->queue_limit) break;
            if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) {
                wait_err = MACH_SEND_TIMED_OUT;
                break;
            }
            kernel_blocker_reset(send_blocker);
            wait.result = 0;
            wait.next = port->senders;
            port->senders = &wait;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            int woke = (options & MACH_SEND_INTERRUPT)
                           ? kernel_blocker_wait_interruptible(send_blocker, deadline)
                           : kernel_blocker_wait_control(send_blocker, deadline);
            if (woke == -LINUX_EINTR && !(options & MACH_SEND_INTERRUPT))
                kernel_signal_recalc(task);
            kernel_darwin_wait_lock(kernel_current, darwin);
            DarwinPort *still = kernel_darwin_receive_port(state, header.remote_port);
            if (still) {
                DarwinMachWait **link = &still->senders;
                while (*link && *link != &wait) link = &(*link)->next;
                if (*link == &wait) *link = wait.next;
            }
            if (wait.result) { wait_err = wait.result; break; }
            if (woke) {
                if (woke == -LINUX_ETIMEDOUT) { wait_err = MACH_SEND_TIMED_OUT; break; }
                if (options & MACH_SEND_INTERRUPT) { wait_err = MACH_SEND_INTERRUPTED; break; }
                if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
                    __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                    wait_err = -LINUX_ERESTARTNOINTR;
                    break;
                }
            }
        }
        if (wait_err) return wait_err;
        if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
            if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
        } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
            (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
            return MACH_SEND_INVALID_RIGHT;
    }

    unsigned reply_disposition = (header.bits >> 8) & 255;
    DarwinPort *reply = NULL;
    unsigned local_out_disp = 0;
    if (header.local_port) {
        if (reply_disposition == MACH_MAKE_SEND_ONCE) {
            reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply || reply->send_once_refs == UINT16_MAX) return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND_ONCE;
        } else if (reply_disposition == MACH_MAKE_SEND) {
            reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply || reply->send_refs == UINT16_MAX) return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND;
        } else if (reply_disposition == MACH_COPY_SEND || reply_disposition == MACH_MOVE_SEND) {
            reply = darwin_port(state, header.local_port);
            if (!reply || !reply->send_refs || (reply_disposition == MACH_COPY_SEND && reply->send_refs == UINT16_MAX))
                return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND;
        } else {
            return MACH_SEND_INVALID_RIGHT;
        }
    }
    size_t length = header.size - sizeof(header);
    size_t padded = (length + 3) & ~(size_t)3;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, padded);
    if (!packet) return DARWIN_KERN_NO_SPACE;
    if (length && guest_copy_in(task->process->memory, address + sizeof(header), packet->body, length)) {
        darwin_mach_packet_free(state, packet);
        return MACH_SEND_INVALID_DATA;
    }
    if (padded > length) memset(packet->body + length, 0, padded - length);
    unsigned recv_disp = (disposition == MACH_MOVE_SEND_ONCE || disposition == MACH_MAKE_SEND_ONCE)
                             ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
    packet->header = (DarwinMachHeader){.bits = recv_disp << 8, .size = header.size,
                                        .local_port = port->name, .id = header.id};
    if (disposition == MACH_COPY_SEND) packet->header.bits = MACH_MOVE_SEND << 8;
    if (reply) {
        if (local_out_disp == MACH_MOVE_SEND_ONCE) ++reply->send_once_refs;
        else if (reply_disposition != MACH_MOVE_SEND) ++reply->send_refs;
        packet->header.remote_port = reply->name;
        packet->header.bits |= local_out_disp;
    }
    darwin_audit_token(task, packet->audit);
    if (disposition == MACH_MOVE_SEND) --port->send_refs;
    if (disposition == MACH_MOVE_SEND_ONCE) --port->send_once_refs;
    darwin_mach_enqueue(task, darwin, port, packet);
    return DARWIN_KERN_SUCCESS;
}

static void darwin_timer_check(KernelTask *task, const DarwinHost *darwin,
                               DarwinPort *port, int64_t now, int64_t *deadline) {
    if (port->timer != DARWIN_TIMER_ARMED) return;
    if (port->timer_deadline > now) {
        if (*deadline < 0 || port->timer_deadline < *deadline) *deadline = port->timer_deadline;
        return;
    }
    port->timer = DARWIN_TIMER_IDLE;
    darwin_port_clear_timer_armed(kernel_darwin_state(task->process), port->slot);
    if (port->messages) return;
    enum { TIMER_MESSAGE_BODY = 3 * sizeof(uint64_t) };
    DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), TIMER_MESSAGE_BODY);
    if (!packet) return;
    memset(packet->body, 0, TIMER_MESSAGE_BODY);
    packet->header = (DarwinMachHeader){.bits = MACH_MOVE_SEND << 8,
                                        .size = sizeof(DarwinMachHeader) + TIMER_MESSAGE_BODY,
                                        .local_port = port->name};
    packet->audit[0] = UINT32_MAX;
    darwin_mach_enqueue(task, darwin, port, packet);
}

int64_t darwin_timer_trap(KernelTask *task, const DarwinHost *darwin,
                                  int64_t number, const uint64_t args[8]) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (number == -91) {
        uint32_t name = darwin_receive_port(state, 0, 1, 0);
        DarwinPort *port = kernel_darwin_receive_port(state, name);
        if (port) port->timer = DARWIN_TIMER_IDLE;
        return name;
    }
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    if (!port->timer) return DARWIN_KERN_INVALID_ARGUMENT;
    if (number == -92) {
        darwin_mach_clear(state, darwin, port);
        darwin_port_clear(state, port);
        return DARWIN_KERN_SUCCESS;
    }
    int64_t now = kernel_clock_monotonic_ns(), deadline = -1;
    darwin_timer_check(task, darwin, port, now, &deadline);
    if (number == -94) {
        uint64_t expiration = port->timer == DARWIN_TIMER_ARMED ? port->timer_expiration : 0;
        port->timer = DARWIN_TIMER_IDLE;
        darwin_port_clear_timer_armed(state, port->slot);
        return args[1] && guest_copy_out(task->process->memory, args[1], &expiration, sizeof(expiration)) ?
               DARWIN_KERN_FAILURE : DARWIN_KERN_SUCCESS;
    }
    uint32_t timebase[2];
    if (number == -95 && args[1] > 1) return DARWIN_KERN_INVALID_ARGUMENT;
    if (!darwin->absolute_ticks || !darwin->timebase || darwin->timebase(timebase) || !timebase[1])
        return DARWIN_KERN_NOT_SUPPORTED;
    // The guest's tick counter and the core's monotonic clock can have different epochs.
    uint64_t expiration = args[number == -95 ? 2 : 1];
    uint64_t ticks = darwin->absolute_ticks();
    int64_t arm_time = kernel_clock_monotonic_ns();
    uint64_t remaining = expiration > ticks ? expiration - ticks : 0;
    __int128 ns = (__int128)remaining * timebase[0] / timebase[1] + arm_time;
    port->timer_expiration = expiration;
    port->timer_deadline = ns > INT64_MAX ? INT64_MAX : (int64_t)ns;
    port->timer = DARWIN_TIMER_ARMED;
    darwin_port_mark_timer_armed(state, port->slot);
    darwin_mach_signal_receivers(state, port);
    return DARWIN_KERN_SUCCESS;
}

DarwinPort *darwin_mach_ready_port(DarwinAbiState *state, DarwinPort *port) {
    if (port->kind == DARWIN_PORT_RECEIVE) return port->messages ? port : NULL;
    if (!port->members || !state->port_slots || !state->ready_port_count) return NULL;
    size_t total_words = (state->port_slots + 63) / 64;
    if (total_words > DARWIN_PORT_WORDS) total_words = DARWIN_PORT_WORDS;
    size_t start_slot = port->sequence % state->port_slots;
    size_t start_word = start_slot / 64;
    size_t start_bit = start_slot % 64;
    for (size_t pass = 0; pass <= total_words; ++pass) {
        size_t word = (start_word + pass) % total_words;
        uint64_t members = port->members[word] & state->ready_ports[word];
        if (!members) continue;
        if (pass == 0 && start_bit) members &= ~((UINT64_C(1) << start_bit) - 1);
        else if (pass == total_words) {
            if (!start_bit) break;
            members &= (UINT64_C(1) << start_bit) - 1;
        }
        for (; members; members &= members - 1) {
            size_t slot = 64 * word + (size_t)__builtin_ctzll(members);
            if (slot >= state->port_slots) break;
            DarwinPort *member = darwin_port_at(state, slot);
            if (member->messages) {
                port->sequence = (uint32_t)((slot + 1) % state->port_slots);
                return member;
            }
        }
    }
    return NULL;
}

static int64_t darwin_mach_check_timers(KernelTask *task, const DarwinHost *darwin,
                                        DarwinPort *port, int64_t deadline) {
    if (port->kind == DARWIN_PORT_RECEIVE) {
        if (port->timer != DARWIN_TIMER_ARMED) return deadline;
        int64_t now = kernel_clock_monotonic_ns();
        darwin_timer_check(task, darwin, port, now, &deadline);
    } else if (port->members) {
        DarwinAbiState *state = kernel_darwin_state(task->process);
        if (!state->armed_timer_count) return deadline;
        size_t total_words = (state->port_slots + 63) / 64;
        if (total_words > DARWIN_PORT_WORDS) total_words = DARWIN_PORT_WORDS;
        int64_t now = -1;
        for (size_t word = 0; word < total_words; ++word) {
            for (uint64_t members = port->members[word] & state->armed_timers[word]; members; members &= members - 1) {
                DarwinPort *m = darwin_port_at(state, 64 * word + (size_t)__builtin_ctzll(members));
                if (m->timer == DARWIN_TIMER_ARMED) {
                    if (now < 0) now = kernel_clock_monotonic_ns();
                    darwin_timer_check(task, darwin, m, now, &deadline);
                }
            }
        }
    }
    return deadline;
}


// The ABI lock protects the receiver list and local delivery. Publish the
// interrupt callback before dropping it, and leave the task's sleeping slot
// before clearing the callback. A sender can win before the host wait starts.
// Distinguish returning from the host wait from resuming under the ABI
// lock. Keep the original wait identity and never dereference a port
// while unlocked. The existing sched.unblock marks entry to the ABI lock.
static void darwin_mach_relock(KernelTask *task, const DarwinHost *darwin, uint32_t channel, int direct) {
    if (task->record.log) record_ipc(task, REC_MACH_WAKE, channel, 0, 0, 0, 0, direct, 0, 0);
    kernel_darwin_wait_lock(task, darwin);
    if (task->record.log) record_ipc(task, REC_MACH_LOCKED, channel, 0, 0, 0, 0, direct, 0, 0);
}

static int darwin_mach_wait_channel(KernelTask *task, const DarwinHost *darwin, KernelThreadBlocker *blocker,
                                    KernelChannelWait *direct, int64_t deadline) {
    blocker->wake_cb = kernel_wake_channel_interrupt;
    blocker->wake_ctx = direct;
    kernel_blocker_enter_interruptible(blocker);
    // An arrival before arming went to the relay. Recheck the shared queue
    // while the private port queue is still protected by the ABI lock.
    int ready = kernel_channel_ready(kernel_darwin_state(task->process)->channels, direct->channel);
    kernel_darwin_wait_unlock(kernel_current, darwin);
    if (!ready && !kernel_signal_deliverable(task)) {
        // Bound the race with a host signal delivered just before sleeping.
        // A long or interrupted receive resumes on the ordinary blocker.
        int64_t limit = kernel_clock_monotonic_ns() + 100000000;
        kernel_wake_channel_wait(direct, deadline < 0 || deadline > limit ? limit : deadline);
    }
    int interrupted = kernel_signal_deliverable(task) != 0;
    kernel_blocker_leave_interruptible();
    darwin_mach_relock(kernel_current, darwin, direct->channel, 1);
    kernel_wake_channel_disarm(direct);
    blocker->wake_cb = NULL;
    blocker->wake_ctx = NULL;
    if (interrupted) return -LINUX_EINTR;
    return deadline >= 0 && kernel_clock_monotonic_ns() >= deadline ? -LINUX_ETIMEDOUT : 0;
}

int darwin_mach_receive_wait(KernelTask *task, const DarwinHost *darwin,
                                    uint32_t name, uint64_t address,
                                    uint32_t capacity, uint32_t options, uint32_t timeout) {
    assert(darwin); // the host's table: kernel_darwin_syscall's caller always passes one
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *port = darwin_port(state, name);
    if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_SET)) return MACH_RECEIVE_INVALID_NAME;
    // Modern XNU allows receiving directly from a member port even while it belongs to a
    // port set (MACH_RCV_IN_SET is no longer returned). QuartzCore's CA::Render::Server
    // relies on this after MACH_RCV_TOO_LARGE | MACH_RCV_LARGE_IDENTITY hands back the
    // member port name and it immediately retries mach_msg directly on that member port.
    uint32_t size = 0;
    int64_t deadline = -1;
    if (options & MACH_RECEIVE_TIMEOUT) deadline = kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000;
    int64_t wake_at = darwin_mach_check_timers(task, darwin, port, deadline);
    kernel_darwin_poll_mach(task, darwin);
    DarwinPort *ready = darwin_mach_ready_port(state, port);
    if (ready) return kernel_darwin_receive_message(task, darwin, ready, address, capacity, options, &size);
    if ((options & MACH_RECEIVE_TIMEOUT) && !timeout) return MACH_RECEIVE_TIMED_OUT;
    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t port_name = port->name;
    if (task->record.log)
        record_ipc(task, REC_MACH_WAIT, port->channel, 0, 0, 0, 0, port_name, 0, 0);
    KernelThreadBlocker *recv_blocker = darwin_task_blocker(task);
    if (!recv_blocker) return DARWIN_KERN_NO_SPACE;
    DarwinMachWait wait = {.next = port->receivers, .blocker = recv_blocker};
    port->receivers = &wait;
    Instance *instance = task->process->instance;
    // Only the first waiter on a single exported receive right (not in a port set) can
    // take over the relay's poll. Other threads and port sets keep using it.
    int try_direct = !wait.next && port->kind == DARWIN_PORT_RECEIVE && !port->sets && state->channels &&
                     port->channel_owner == task->process->pid && instance && instance->wake &&
                     instance->wake->pid == task->process->pid;
    int result;
    for (;;) {
        darwin_process_remote_maps(task, darwin);
        recv_blocker->wake_cb = NULL;
        recv_blocker->wake_ctx = NULL;
        kernel_blocker_reset(recv_blocker);
        int64_t sleep_at = wake_at;
        if (darwin_windowserver_has_event_port(state)) {
            int64_t vws_poll = kernel_clock_monotonic_ns() + 8000000LL;
            if (sleep_at < 0 || sleep_at > vws_poll) sleep_at = vws_poll;
        }
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
            __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        KernelChannelWait direct;
        int woke;
        int armed = try_direct && kernel_wake_channel_arm(instance->wake, port->channel, &direct);
        if (armed) {
            woke = darwin_mach_wait_channel(task, darwin, recv_blocker, &direct, sleep_at);
        } else {
            uint32_t channel = port->channel;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            woke = (options & MACH_RECEIVE_INTERRUPT)
                       ? kernel_blocker_wait_interruptible(recv_blocker, sleep_at)
                       : kernel_blocker_wait_control(recv_blocker, sleep_at);
            if (woke == -LINUX_EINTR && !(options & MACH_RECEIVE_INTERRUPT))
                kernel_signal_recalc(task);
            darwin_mach_relock(kernel_current, darwin, channel, 0);
        }
        try_direct = 0;
        if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
            if (armed) kernel_wake_ring_self(instance->wake);
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        darwin_process_remote_maps(task, darwin);
        if (wait.result) { result = wait.result; break; }
        kernel_darwin_poll_mach(task, darwin);
        // poll_mach may drop/reacquire abi_lock via workqueue spawn_worker; re-check port liveness.
        if (wait.result) { result = wait.result; break; }
        if (darwin_port(state, port_name) != port) { result = MACH_RECEIVE_PORT_DIED; break; }
        wake_at = darwin_mach_check_timers(task, darwin, port, deadline);
        ready = darwin_mach_ready_port(state, port);
        if (ready) {
            result = kernel_darwin_receive_message(task, darwin, ready, address, capacity, options, &size);
            break;
        }
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire)) {
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        if (woke == -LINUX_ETIMEDOUT && deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) {
            result = MACH_RECEIVE_TIMED_OUT;
            break;
        }
        if (woke && woke != -LINUX_ETIMEDOUT) {
            if (options & MACH_RECEIVE_INTERRUPT) { result = MACH_RECEIVE_INTERRUPTED; break; }
        }
    }
    if (wait.result != MACH_RECEIVE_PORT_DIED) {
        DarwinMachWait **entry = &port->receivers;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        if (port->receivers && darwin_mach_ready_port(state, port)) kernel_blocker_signal(port->receivers->blocker, 0);
    }
    return result;
}

uint32_t kernel_darwin_thread_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (port) {
        port->kind = DARWIN_PORT_THREAD;
        port->send_refs = 1;
    }
    return name;
}

void kernel_darwin_discard_thread_port(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = darwin_port(state, name);
    if (!port || port->kind != DARWIN_PORT_THREAD) return;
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

typedef struct DarwinSemaphoreWait {
    struct DarwinSemaphoreWait *next;
    KernelThreadBlocker blocker;
    int result;
} DarwinSemaphoreWait;

static void darwin_semaphore_finish(DarwinPort *port, int result) {
    DarwinSemaphoreWait *wait = port->waiters;
    port->waiters = wait->next;
    wait->result = result;
    kernel_blocker_signal(&wait->blocker, 0);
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

int darwin_port_move_member(DarwinAbiState *state, const uint64_t args[8]) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_NAME;
    if (port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
    DarwinPort *after = args[2] ? darwin_port(state, (uint32_t)args[2]) : NULL;
    if (args[2]) {
        if (!after) return DARWIN_KERN_INVALID_NAME;
        if (after->kind != DARWIN_PORT_SET) return DARWIN_KERN_INVALID_RIGHT;
    }
    size_t slot = port->slot;
    uint64_t member = UINT64_C(1) << (slot % 64);
    for (uint16_t cur = state->port_set_head; cur;) {
        DarwinPort *set = darwin_port_at(state, (size_t)(cur - 1u));
        cur = set->set_next;
        if (set->kind == DARWIN_PORT_SET && set->members && (set->members[slot / 64] & member)) {
            set->members[slot / 64] &= ~member;
            if (port->sets) --port->sets;
        }
    }
    if (!after) return DARWIN_KERN_SUCCESS;
    return darwin_port_set_member(state, args, 1);
}

int darwin_port_insert_send(DarwinAbiState *state, const uint64_t args[8]) {
    enum { KERN_INVALID_CAPABILITY = 20 };
    if (args[0] != DARWIN_TASK_SELF || args[1] != args[2]) return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t name = (uint32_t)args[1], disposition = (uint32_t)args[3];
    if (disposition != MACH_MAKE_SEND && disposition != MACH_COPY_SEND) return DARWIN_KERN_NOT_SUPPORTED;
    DarwinPort *port = darwin_port(state, name);
    uint32_t *refs = port ? &port->send_refs : darwin_system_send_refs(state, name);
    if (!refs || (!port && !*refs)) return DARWIN_KERN_INVALID_NAME;
    if (disposition == MACH_MAKE_SEND) {
        if (!port || port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
        if (*refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    } else {
        if (port && port->kind == DARWIN_PORT_REMOTE && kernel_channel_aborted(state->channels, port->channel))
            return KERN_INVALID_CAPABILITY;
        if (!*refs) return DARWIN_KERN_INVALID_RIGHT;
    }
    // A send right already in the space takes one more user reference, up to the Mach limit.
    if (*refs < UINT16_MAX) ++*refs;
    return DARWIN_KERN_SUCCESS;
}

int darwin_port_type(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]) {
    enum { TYPE_SEND = 1u << 16, TYPE_RECEIVE = 1u << 17, TYPE_SEND_ONCE = 1u << 18, TYPE_SET = 1u << 19,
           TYPE_DEAD = 1u << 20 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t name = (uint32_t)args[1];
    const DarwinPort *port = darwin_port(state, name);
    const uint32_t *refs = darwin_system_send_refs(state, name);
    uint32_t type = 0;
    if (port) {
        if (port->kind == DARWIN_PORT_RECEIVE) type |= TYPE_RECEIVE;
        if (port->kind == DARWIN_PORT_SET) type |= TYPE_SET;
        if (port->kind == DARWIN_PORT_DEAD) type |= TYPE_DEAD;
        if (port->send_refs) type |= TYPE_SEND;
        if (port->send_once_refs) type |= TYPE_SEND_ONCE;
    } else if ((refs && *refs) || name == DARWIN_TASK_SELF || name == DARWIN_THREAD_SELF) {
        type = TYPE_SEND;
    }
    if (!type) return DARWIN_KERN_INVALID_NAME;
    return guest_copy_out(memory, args[2], &type, sizeof(type)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

int darwin_port_mod_refs(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[6]) {
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    uint32_t name = (uint32_t)args[1];
    DarwinPort *port = darwin_port(state, name);
    uint32_t *refs = port ? &port->send_refs : darwin_system_send_refs(state, name);
    int32_t delta = (int32_t)args[3];
    if (!refs && !port) {
        if (name == DARWIN_TASK_SELF || name == DARWIN_THREAD_SELF) {
            if (args[2] != 0) return DARWIN_KERN_INVALID_RIGHT;
            return delta >= -1 && delta <= UINT16_MAX ? DARWIN_KERN_SUCCESS : DARWIN_KERN_INVALID_ARGUMENT;
        }
        return DARWIN_KERN_INVALID_NAME;
    }
    if (!port && !*refs) return DARWIN_KERN_INVALID_NAME;
    if (port && port->kind == DARWIN_PORT_DEAD) {
        if (args[2] != 4) return DARWIN_KERN_INVALID_RIGHT;
        int64_t total = (int64_t)port->dead_refs + delta;
        if (total < 0 || total > UINT16_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
        if (total) port->dead_refs = (uint32_t)total;
        else darwin_port_clear(state, port);
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 3) {
        if (!port || port->kind != DARWIN_PORT_SET) return DARWIN_KERN_INVALID_RIGHT;
        if (delta == -1) {
            darwin_mach_clear(state, darwin, port);
            darwin_port_clear(state, port);
        }
        return delta == -1 || !delta ? DARWIN_KERN_SUCCESS : DARWIN_KERN_INVALID_ARGUMENT;
    }
    if (args[2] == 2) {
        if (!port || !port->send_once_refs) return DARWIN_KERN_INVALID_RIGHT;
        if (!delta) return DARWIN_KERN_SUCCESS;
        if (delta != -1) return DARWIN_KERN_INVALID_ARGUMENT;
        darwin_mach_send_once_notify(state, port);
        --port->send_once_refs;
        darwin_mach_forget_unreferenced(state, port);
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 1) {
        if (!port || port->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
        if (!delta) return DARWIN_KERN_SUCCESS;
        if (port->options & 1) {
            if (darwin && darwin->diag_log)
                darwin->diag_log("port_mod_refs_unsup", (int64_t)args[1], (int64_t)args[2],
                                 (int64_t)port->kind);
            return DARWIN_KERN_NOT_SUPPORTED;
        }
        if (delta != -1) return DARWIN_KERN_INVALID_ARGUMENT;
        darwin_mach_remove_receive(state, darwin, port, port->send_refs);
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 0) {
        if (!*refs) return DARWIN_KERN_INVALID_RIGHT;
        int64_t total = (int64_t)*refs + delta;
        if (total < 0 || total > UINT16_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
        *refs = (uint32_t)total;
        if (port && port->kind != DARWIN_PORT_RECEIVE && !*refs) {
            if (port->kind == DARWIN_PORT_REMOTE) {
                darwin_mach_forget_unreferenced(state, port);
                return DARWIN_KERN_SUCCESS;
            }
            if (darwin_object_port(port)) {
                darwin_object_port_drop(state, port);
                return DARWIN_KERN_SUCCESS;
            }
            while (port->waiters) darwin_semaphore_finish(port, DARWIN_KERN_TERMINATED);
            if (port->endpoint && darwin->service_release) darwin->service_release(port->endpoint);
            darwin_port_clear(state, port);
        }
        return DARWIN_KERN_SUCCESS;
    }
    if (args[2] == 4) return DARWIN_KERN_INVALID_RIGHT;
    return DARWIN_KERN_INVALID_VALUE;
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
    if (kernel_object_valid(port->object) && state && state->memory_instance) {
        for (;;) {
            int32_t taken = 0;
            if (!darwin_semaphore_shared_try_take(state->memory_instance, port, &taken)) break;
            if (taken) return DARWIN_KERN_SUCCESS;
            if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;
            int64_t now = kernel_clock_monotonic_ns();
            if (deadline >= 0 && now >= deadline) return DARWIN_KERN_OPERATION_TIMED_OUT;
            int64_t slice = now + 15000000; // 15ms cross-process wake poll (same-process wakes immediately)
            if (deadline >= 0 && deadline < slice) slice = deadline;
            DarwinSemaphoreWait wait = {.result = -1};
            kernel_blocker_init(&wait.blocker);
            DarwinSemaphoreWait **tail = &port->waiters;
            while (*tail) tail = &(*tail)->next;
            *tail = &wait;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            int status = kernel_blocker_wait_interruptible(&wait.blocker, slice);
            kernel_darwin_wait_lock(kernel_current, darwin);
            if (wait.result < 0) {
                DarwinSemaphoreWait **entry = &port->waiters;
                while (*entry != &wait) entry = &(*entry)->next;
                *entry = wait.next;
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
    if (wait.result < 0) {
        DarwinSemaphoreWait **entry = &port->waiters;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        wait.result = status == -LINUX_ETIMEDOUT ? DARWIN_KERN_OPERATION_TIMED_OUT
                    : (kernel_current && atomic_load_explicit(&kernel_current->process->freezing, memory_order_acquire))
                          ? -LINUX_ERESTARTNOINTR
                          : DARWIN_KERN_ABORTED;
    }
    kernel_blocker_destroy(&wait.blocker);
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

int64_t darwin_identitysvc(const DarwinHost *darwin, const uint64_t args[8]) {
    enum {
        KAUTH_EXTLOOKUP_REGISTER = 0,
        KAUTH_EXTLOOKUP_RESULT = 1,
        KAUTH_EXTLOOKUP_WORKER = 2,
        KAUTH_EXTLOOKUP_DEREGISTER = 4,
    };
    int opcode = (int)args[0];
    if (opcode == KAUTH_EXTLOOKUP_REGISTER || opcode == KAUTH_EXTLOOKUP_DEREGISTER) return 0;
    if (opcode & (KAUTH_EXTLOOKUP_WORKER | KAUTH_EXTLOOKUP_RESULT)) {
        if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EOPNOTSUPP;
        KernelThreadBlocker blocker;
        kernel_blocker_init(&blocker);
        kernel_darwin_wait_unlock(kernel_current, darwin);
        int status = kernel_blocker_wait_interruptible(&blocker, -1);
        kernel_darwin_wait_lock(kernel_current, darwin);
        kernel_blocker_destroy(&blocker);
        return status < 0 ? status : -LINUX_EINTR;
    }
    return -LINUX_EINVAL;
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

static int darwin_channel_reply(KernelTask *task, uint64_t address, uint32_t local, int32_t id,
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

static int darwin_semaphore_create(KernelTask *task, const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                   uint32_t local, uint32_t sent, uint32_t capacity) {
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
    Instance *instance = task ? task->process->instance : NULL;
    if (instance && instance->objects && instance->hold_handle && instance->fetch_handle) {
        size_t page_size = memory ? (size_t)memory->page_size : 16384u;
        int64_t handle = -1;
        if (!host_memory_create(page_size, &handle)) {
            _Atomic int32_t *view = host_memory_map(handle, page_size);
            int err = view ? host_memory_grow(handle, view, 0, page_size) : -LINUX_ENOMEM;
            if (!err) atomic_store_explicit(view, request.value, memory_order_release);
            if (view) host_memory_unmap(view, page_size);
            KernelObjectKey key;
            KernelObjectId obj_id = {0};
            if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_SEMAPHORE,
                                                                    handle, page_size, &key, &obj_id);
            host_memory_close(handle);
            if (!err && !kernel_object_backing_reference(instance->objects, obj_id)) {
                kernel_object_put(instance->objects, obj_id);
                port->object = obj_id;
                state->memory_instance = instance;
            } else if (kernel_object_valid(obj_id)) {
                kernel_object_put(instance->objects, obj_id);
            }
        }
    }
    return DARWIN_KERN_SUCCESS;
}

// A notification right belongs to the instance, not the registrant's name
// space. Generation-tagged channel handles survive a receive-right transfer.
static int darwin_calendar_watch(Instance *instance, uint32_t channel, unsigned type) {
    KernelDarwinShared *shared = kernel_darwin_shared(instance);
    KernelDarwinHostPorts *ports = shared ? &shared->host_ports : NULL;
    if (!ports || !(atomic_load(&ports->calendar_mask) & (1u << type))) return DARWIN_KERN_NOT_SUPPORTED;
    unsigned slot = KERNEL_DARWIN_CALENDAR_WATCHES;
    kernel_channel_lock(instance->channels);
    for (unsigned i = 0; i < KERNEL_DARWIN_CALENDAR_WATCHES; ++i) {
        uint32_t other = ports->calendar[i].channel;
        if (other == channel) {
            kernel_channel_unlock(instance->channels);
            return DARWIN_KERN_INVALID_CAPABILITY;
        }
        if (slot == KERNEL_DARWIN_CALENDAR_WATCHES && (!other || kernel_channel_is_dead(instance->channels, other)))
            slot = i;
    }
    if (slot < KERNEL_DARWIN_CALENDAR_WATCHES) {
        ports->calendar[slot].type = type;
        ports->calendar[slot].channel = channel;
    }
    kernel_channel_unlock(instance->channels);
    return slot < KERNEL_DARWIN_CALENDAR_WATCHES ? 0 : DARWIN_KERN_NO_SPACE;
}

void kernel_darwin_calendar_changed(Instance *instance, unsigned type) {
    KernelDarwinShared *shared = kernel_darwin_shared(instance);
    KernelDarwinHostPorts *ports = shared ? &shared->host_ports : NULL;
    if (type > 1 || !ports || !instance->channels) return;
    uint32_t destinations[KERNEL_DARWIN_CALENDAR_WATCHES];
    unsigned count = 0;
    // Detach the whole batch before delivery. A receiver may immediately rearm.
    kernel_channel_lock(instance->channels);
    for (unsigned i = 0; i < KERNEL_DARWIN_CALENDAR_WATCHES; ++i) {
        if (!ports->calendar[i].channel || ports->calendar[i].type != type) continue;
        destinations[count++] = ports->calendar[i].channel;
        ports->calendar[i].channel = 0;
    }
    kernel_channel_unlock(instance->channels);
    DarwinMachEnvelope message = {
        .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = sizeof(DarwinMachHeader), .id = 950 + (int)type},
    };
    KernelChannelPart part = {&message, sizeof(message)};
    for (unsigned i = 0; i < count; ++i)
        (void)kernel_channel_try_send_urgent(instance->channels, destinations[i], &part, 1, 0);
}

static int darwin_calendar_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address,
                               uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port;
        uint8_t ndr[8];
        uint32_t type;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, send_address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 || request.port.type ||
        request.port.disposition != MACH_MAKE_SEND_ONCE) return MACH_SEND_INVALID_RIGHT;
    DarwinPort *port = kernel_darwin_receive_port(kernel_darwin_state(task->process), request.port.name);
    if (!port && request.port.name && request.port.name != UINT32_MAX) return MACH_SEND_INVALID_RIGHT;
    int status = request.type > 1 ? DARWIN_KERN_INVALID_ARGUMENT : DARWIN_KERN_INVALID_CAPABILITY;
    if (port) {
        int error = darwin_mach_export(task, port);
        if (error) return error;
        if (request.type <= 1) status = darwin_calendar_watch(task->process->instance, port->channel, request.type);
        if (status) darwin_mach_send_once_notify_channel(kernel_darwin_state(task->process)->channels, port->channel);
    }
    DarwinMachStatusReply reply = {
        .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 317},
        .ndr = {[4] = 1}, .result = status, .trailer_size = 8,
    };
    return guest_copy_out(memory, receive_address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

int darwin_port_get_attributes_trap(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[6]) {
    enum { LIMITS_INFO = 1, RECEIVE_STATUS = 2, DNREQUESTS_SIZE = 3, INFO_EXT = 5 };
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    const DarwinPort *port = kernel_darwin_receive_port(state, (uint32_t)args[1]);
    if (!port) return DARWIN_KERN_INVALID_RIGHT;
    uint32_t count = 0;
    if (guest_copy_in(memory, args[4], &count, sizeof(count))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t words[17] = {0};
    uint32_t needed = 0;
    if (args[2] == LIMITS_INFO) {
        needed = 1;
        words[0] = port->queue_limit ? port->queue_limit : 5;
    } else if (args[2] == RECEIVE_STATUS) {
        needed = 10;
        words[0] = port->sets ? 1u : 0u;
        words[2] = port->make_send_count;
        words[3] = port->queue_limit ? port->queue_limit : 5;
        words[4] = port->message_count;
        words[5] = port->send_once_refs;
        // A queued send-once message still owns its destination right until receive.
        for (DarwinMachPacket *packet = port->messages; packet; packet = packet->next)
            if (((packet->header.bits >> 8) & 255u) == MACH_MOVE_SEND_ONCE) ++words[5];
        Instance *instance = state->memory_instance;
        if (port->channel && instance && kernel_darwin_shared(instance)) {
            kernel_channel_lock(instance->channels);
            for (unsigned i = 0; i < KERNEL_DARWIN_CALENDAR_WATCHES; ++i)
                if (kernel_darwin_shared(instance)->host_ports.calendar[i].channel == port->channel) ++words[5];
            kernel_channel_unlock(instance->channels);
        }
        words[6] = port->send_refs ? 1u : 0u;
    } else if (args[2] == DNREQUESTS_SIZE) {
        needed = 1;
    } else if (args[2] == INFO_EXT) {
        needed = 17;
        words[3] = port->queue_limit ? port->queue_limit : 5;
        words[4] = port->message_count;
    } else {
        return DARWIN_KERN_INVALID_ARGUMENT;
    }
    if (count < needed) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_out(memory, args[3], words, needed * sizeof(uint32_t)) ||
        guest_copy_out(memory, args[4], &needed, sizeof(needed)))
        return DARWIN_KERN_INVALID_ADDRESS;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_set_attributes(KernelTask *task, const DarwinHost *darwin,
                                      uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    enum {
        MACH_PORT_LIMITS_INFO = 1, MACH_PORT_DNREQUESTS_SIZE = 3,
        MACH_PORT_TEMPOWNER = 4, MACH_PORT_IMPORTANCE_RECEIVER = 5,
        MACH_PORT_DENAP_RECEIVER = 6, MACH_PORT_SERVICE_THROTTLED = 9,
        KERN_INVALID_VALUE = 18, MAX_INFO_WORDS = 17,
    };
    struct PortLimitsRequest {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name, flavor, count, limit;
    } request = {0};
    const size_t prefix = offsetof(struct PortLimitsRequest, limit);
    const GuestMemory *memory = task->process->memory;
    if (sent < prefix || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, prefix)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.count > MAX_INFO_WORDS || sent != prefix + sizeof(uint32_t) * request.count)
        return DARWIN_KERN_INVALID_ARGUMENT;

    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    DarwinPort *port = darwin_port(kernel_darwin_state(task->process), request.name);
    if (request.name == 0 || request.name == UINT32_MAX) reply.result = DARWIN_KERN_INVALID_RIGHT;
    else if (!port) reply.result = DARWIN_KERN_INVALID_NAME;
    else if (port->kind != DARWIN_PORT_RECEIVE) reply.result = DARWIN_KERN_INVALID_RIGHT;
    else if (request.flavor == MACH_PORT_LIMITS_INFO) {
        if (!request.count) reply.result = DARWIN_KERN_FAILURE;
        else if (guest_copy_in(memory, address + prefix, &request.limit, sizeof(request.limit)))
            return DARWIN_KERN_INVALID_ADDRESS;
        else if (request.limit > DARWIN_MACH_PORT_QLIMIT_MAX) reply.result = KERN_INVALID_VALUE;
    } else if (request.flavor == MACH_PORT_DNREQUESTS_SIZE ||
               request.flavor == MACH_PORT_TEMPOWNER ||
               request.flavor == MACH_PORT_IMPORTANCE_RECEIVER ||
               request.flavor == MACH_PORT_DENAP_RECEIVER ||
               request.flavor == MACH_PORT_SERVICE_THROTTLED) {
        reply.result = DARWIN_KERN_SUCCESS;
    } else {
        reply.result = DARWIN_KERN_NOT_SUPPORTED;
    }
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    if (!reply.result && request.flavor == MACH_PORT_LIMITS_INFO) {
        // Lowering the limit constrains future sends. It never discards already queued messages.
        port->queue_limit = request.limit;
        if (port->channel_owner) {
            DarwinAbiState *st = kernel_darwin_state(task->process);
            darwin_track_channel_port(st, port);
            if (port->channel && st->channels) {
                size_t cidx = (port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
                kernel_channels_pid_ready_set(st->channels, port->channel_owner, cidx);
                st->mach_bitmap_dirty = 1;
            }
            kernel_darwin_poll_mach(task, darwin);
        }
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_port_is_connection_for_service(const GuestMemory *memory, DarwinAbiState *state,
                                                 uint64_t address, uint32_t local, uint32_t sent,
                                                 uint32_t capacity) {
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t filter_policy_low, filter_policy_high;
        uint32_t trailer_type, trailer_size;
    } ConnectionReply;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t connection_port, service_port;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(ConnectionReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    const DarwinPort *connection = darwin_port(state, request.connection_port);
    const DarwinPort *service = darwin_port(state, request.service_port);
    ConnectionReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(ConnectionReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1},
        .result = (connection && service) ? DARWIN_KERN_SUCCESS : DARWIN_KERN_INVALID_NAME,
        .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &response, sizeof(response)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_port_assert_guard(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t name, flavor, count, guard_low, guard_high;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    enum { GUARDED = 1, STRICT = 0x20, MACH_PORT_GUARD_INFO = 8 };
    const DarwinPort *port = kernel_darwin_receive_port(state, request.name);
    uint64_t guard = (uint64_t)request.guard_high << 32 | request.guard_low;
    DarwinMachStatusReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (request.flavor != MACH_PORT_GUARD_INFO || request.count != 2) response.result = DARWIN_KERN_INVALID_ARGUMENT;
    else if (!port) response.result = DARWIN_KERN_INVALID_RIGHT;
    else if ((port->options & (GUARDED | STRICT)) != (GUARDED | STRICT) || port->guard != guard)
        response.result = DARWIN_KERN_INVALID_ARGUMENT;
    return guest_copy_out(memory, address, &response, sizeof(response)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_semaphore_destroy(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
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

static int darwin_host_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
                                uint64_t receive_address, uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, send_address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t count;
    switch (request.flavor) {
    case 1: count = request.count >= 12 ? 12 : 5; break; // HOST_BASIC_INFO or its legacy prefix
    case 3: count = 2; break;                            // HOST_SCHED_INFO
    case 5: count = 8; break;                            // HOST_PRIORITY_INFO
    case 12: count = 2; break;                           // HOST_PREFERRED_USER_ARCH
    default:
        kernel_darwin_state(task->process)->unsupported_host_flavor = request.flavor;
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (request.count < count) {
        DarwinMachStatusReply error = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = 300},
            .ndr = {[4] = 1}, .result = DARWIN_KERN_FAILURE, .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    uint32_t size = offsetof(DarwinHostInfoReply, words) + count * sizeof(int32_t);
    if (capacity < size + 8) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinHostInfoReply reply = {
        .header = {.bits = 18u << 8, .size = size, .local_port = local, .id = 300},
        .ndr = {[4] = 1}, .count = count,
    };
    if (!darwin->read_host_info || darwin->read_host_info(request.flavor, reply.words))
        return DARWIN_KERN_NOT_SUPPORTED;
    reply.words[count] = 0;
    reply.words[count + 1] = 8;
    return guest_copy_out(memory, receive_address, &reply, size + 8) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

// mach_host.defs 204: host_processor_info(host, flavor, &out_processor_count, &out_processor_info, &cnt)
static int darwin_host_processor_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
                                          uint64_t receive_address, uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t flavor;
    } request;
    if (sent != sizeof(request) || capacity < 68u) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, send_address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t words_per_cpu = 0;
    if (request.flavor == 1) words_per_cpu = 5u;      // PROCESSOR_BASIC_INFO
    else if (request.flavor == 2) words_per_cpu = 4u; // PROCESSOR_CPU_LOAD_INFO
    else return DARWIN_KERN_INVALID_ARGUMENT;

    uint32_t ncpus = 4u;
    int32_t basic[12] = {0};
    if (darwin && darwin->read_host_info && darwin->read_host_info(1, basic) == 0 && basic[1] > 0) {
        ncpus = (uint32_t)basic[1];
        if (ncpus > 64u) ncpus = 64u;
    }
    uint32_t total_words = ncpus * words_per_cpu;
    uint32_t data_bytes = total_words * (uint32_t)sizeof(int32_t);
    int32_t data[64 * 5];
    memset(data, 0, data_bytes);
    uint32_t seq = (request.flavor == 2)
                       ? (atomic_fetch_add_explicit(&kernel_darwin_state(task->process)->cpu_sample_sequence, 1u, memory_order_relaxed) + 1u)
                       : 0u;
    for (uint32_t i = 0; i < ncpus; ++i) {
        int32_t *p = &data[i * words_per_cpu];
        if (request.flavor == 1) {
            p[0] = basic[3] ? basic[3] : 0x0100000C; // CPU_TYPE_ARM64
            p[1] = basic[4] ? basic[4] : 2;          // CPU_SUBTYPE_ARM64E
            p[2] = 1;                                // running
            p[3] = (int32_t)i;                       // slot_num
            p[4] = (i == 0) ? 1 : 0;                 // is_master
        } else {
            p[0] = (int32_t)(seq * 100u); // CPU_STATE_USER (~10%)
            p[1] = (int32_t)(seq * 50u);  // CPU_STATE_SYSTEM (~5%)
            p[2] = (int32_t)(seq * 850u); // CPU_STATE_IDLE (~85%)
            p[3] = 0;                     // CPU_STATE_NICE
        }
    }
    uint64_t map_size = ((uint64_t)data_bytes + memory->page_size - 1u) & ~(uint64_t)(memory->page_size - 1u);
    GuestSyscall map = {.number = 222, .args = {0, map_size, DARWIN_PROT_DEFAULT,
                                                2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
    if (mapped < 0) return DARWIN_KERN_NO_SPACE;
    if (guest_copy_out(memory, (uint64_t)mapped, data, data_bytes)) {
        darwin_mach_unmap(task, (uint64_t)mapped, map_size);
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    unsigned char reply[68];
    memset(reply, 0, sizeof(reply));
    DarwinMachHeader hdr = {
        .bits = 0x80000000u | (18u << 8),
        .size = 60u,
        .local_port = local,
        .id = 304,
    };
    uint32_t desc_cnt = 1u;
    DarwinMachOolDescriptor ool = {
        .address = (uint64_t)mapped,
        .deallocate = 0,
        .copy = 1, // MACH_MSG_VIRTUAL_COPY
        .pad = 0,
        .type = 1, // MACH_MSG_OOL_DESCRIPTOR
        .size = data_bytes,
    };
    uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    uint32_t trailer_size = 8u;
    memcpy(reply + 0, &hdr, 24);
    memcpy(reply + 24, &desc_cnt, 4);
    memcpy(reply + 28, &ool, 16);
    memcpy(reply + 44, ndr, 8);
    memcpy(reply + 52, &ncpus, 4);
    memcpy(reply + 56, &total_words, 4);
    memcpy(reply + 64, &trailer_size, 4);
    return guest_copy_out(memory, receive_address, reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

// mach_host.defs 216 and 219 share a request format. The host chooses
// the revision based on the word count (not the receive buffer size).
static int darwin_host_statistics_rpc(const GuestMemory *memory, const DarwinHost *darwin,
                                      uint64_t address, uint64_t receive_address, uint32_t local, uint32_t sent,
                                      uint32_t capacity, int32_t id) {
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    int wide = id == 219;
    uint32_t limit = wide ? 256 : 68;
    if (request.count < limit) limit = request.count;
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t count;
        int32_t words[256 + 2];
    } reply = {
        .header = {.bits = 18u << 8, .local_port = local, .id = id + 100},
        .ndr = {[4] = 1}, .count = limit,
    };
    int status = DARWIN_KERN_INVALID_ARGUMENT;
    // Load averages, VM and CPU counters, plus the two 64-bit extensions.
    if (request.flavor >= 1 && request.flavor <= (wide ? 5 : 3)) {
        if (!darwin->read_host_statistics) return DARWIN_KERN_NOT_SUPPORTED;
        status = darwin->read_host_statistics(wide, request.flavor, reply.words, &reply.count);
    }
    if (status) {
        DarwinMachStatusReply error = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = id + 100},
            .ndr = {[4] = 1}, .result = status, .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (reply.count > limit) return DARWIN_KERN_FAILURE;
    uint32_t size = offsetof(DarwinHostInfoReply, words) + reply.count * sizeof(int32_t);
    if (capacity < size + 8) return DARWIN_KERN_INVALID_ARGUMENT;
    reply.header.size = size;
    reply.words[reply.count + 1] = 8;
    return guest_copy_out(memory, receive_address, &reply, size + 8) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

static int darwin_host_clock_rpc(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                 uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinMachIntRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t clock_id = (uint32_t)request.value;
    if (clock_id >= 2) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t *refs = &state->clock_refs[clock_id];
    if (*refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_SYSTEM_CLOCK + clock_id, 306);
    if (!result) ++*refs;
    return result;
}

_Static_assert((int)DARWIN_HOST_LAST_USER_PORT < (int)KERNEL_DARWIN_HOST_PORTS, "Darwin host special port table");

static uint32_t darwin_host_port_channel(const KernelTask *task, unsigned which) {
    const Instance *instance = task->process->instance;
    return instance && kernel_darwin_shared(instance) ? atomic_load(&kernel_darwin_shared(instance)->host_ports.channels[which]) : 0;
}

static int darwin_host_special_port(KernelTask *task, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinHostInfoRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor != DARWIN_HOST_LOCAL_NODE) return DARWIN_KERN_NOT_SUPPORTED;
    if (request.count >= DARWIN_HOST_FIRST_USER_PORT && request.count <= DARWIN_HOST_LAST_USER_PORT)
        return darwin_channel_reply(task, address, local, 512, darwin_host_port_channel(task, request.count));
    if (request.count != DARWIN_HOST_PORT) return DARWIN_KERN_NOT_SUPPORTED;
    if (state->host_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_HOST_SELF, 512);
    if (!result) ++state->host_refs;
    return result;
}

static int darwin_exception_ports_get(const GuestMemory *memory, uint64_t address,
                                      uint32_t local, uint32_t sent, uint32_t capacity, uint32_t id) {
    enum { EXCEPTION_PORT_SLOTS = 32 };
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor handlers[EXCEPTION_PORT_SLOTS];
        uint8_t ndr[8];
        uint32_t masks;
        uint32_t trailer_type, trailer_size;
    } ExceptionPortsReply;
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(ExceptionPortsReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    // This guest has no active exception handlers installed on host/task/thread.
    ExceptionPortsReply reply = {
        .header = {.bits = 0x80000000u | 18u << 8, .size = offsetof(ExceptionPortsReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .descriptors = EXCEPTION_PORT_SLOTS, .ndr = {[4] = 1}, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_exception_ports_set(const GuestMemory *memory, uint64_t address,
                                      uint32_t local, uint32_t capacity, uint32_t id) {
    if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    const DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
        DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

int darwin_task_voucher(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]) {
    enum { MACH_VOUCHER_ATTR_KEY_BANK = 3, MACH_VOUCHER_BANK_TASK = 610 };
    uint32_t recipe[4];
    if (args[0] != DARWIN_HOST_SELF || !state->host_refs) return DARWIN_MACH_SEND_INVALID_DEST;
    if (args[2] != sizeof(recipe)) return DARWIN_KERN_NOT_SUPPORTED;
    if (guest_copy_in(memory, args[1], recipe, sizeof(recipe))) return DARWIN_KERN_INVALID_ADDRESS;
    if (recipe[0] != MACH_VOUCHER_ATTR_KEY_BANK || recipe[1] != MACH_VOUCHER_BANK_TASK || recipe[2] || recipe[3])
        return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    if (guest_copy_out(memory, args[3], &name, sizeof(name))) {
        darwin_port_clear(state, port);
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    port->kind = DARWIN_PORT_VOUCHER;
    port->send_refs = 1;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_voucher_rpc(const GuestMemory *memory, uint64_t address,
                              uint32_t local, uint32_t sent, uint32_t capacity) {
    enum { MACH_VOUCHER_ATTR_KEY_BANK = 3, BANK_CAN_USE_ARBITRARY_PERSONAS = 4 };
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t key, command, in_cnt;
    } req_head;
    if (sent < sizeof(req_head) + 4 || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &req_head, sizeof(req_head))) return DARWIN_KERN_INVALID_ADDRESS;
    if (req_head.in_cnt > sent - sizeof(req_head) - 4) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t padded_in = (req_head.in_cnt + 3u) & ~3u;
    if (padded_in > sent - sizeof(req_head) - 4) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t out_max = 0;
    if (guest_copy_in(memory, address + sizeof(req_head) + padded_in, &out_max, sizeof(out_max)))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (req_head.key == MACH_VOUCHER_ATTR_KEY_BANK && req_head.command == BANK_CAN_USE_ARBITRARY_PERSONAS) {
        typedef struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            int32_t ret_code;
            uint32_t out_cnt;
            uint32_t value;
        } VoucherCmdReply;
        if (out_max < sizeof(uint32_t) || capacity < sizeof(VoucherCmdReply)) return DARWIN_KERN_NO_SPACE;
        VoucherCmdReply reply = {
            .header = {.bits = 18u << 8, .size = sizeof(VoucherCmdReply), .local_port = local, .id = 5503},
            .ndr = {[4] = 1}, .out_cnt = sizeof(uint32_t), .value = 0,
        };
        return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    DarwinMachStatusReply err = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 5503},
        .ndr = {[4] = 1}, .result = DARWIN_KERN_NOT_SUPPORTED, .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &err, sizeof(err))
        ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

// Register send rights to three task-local ports. A stored right is separate from the sender's
// user references. Destroying its receive right invalidates the stored right as well.
static int darwin_register_ports(KernelTask *task, uint64_t address,
                                 uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port[3];
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 3) return MACH_SEND_INVALID_DATA;
    uint32_t names[3];
    for (size_t i = 0; i < 3; ++i) {
        const DarwinMachPortDescriptor *descriptor = &request.port[i];
        if (descriptor->type || descriptor->disposition != MACH_COPY_SEND) return MACH_SEND_INVALID_RIGHT;
        names[i] = descriptor->name;
        if (!names[i]) continue;
        DarwinPort *port = darwin_port(state, names[i]);
        if (!port || !port->send_refs || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE))
            return MACH_SEND_INVALID_RIGHT;
    }
    if (task->process->instance && task->process->instance->channels) {
        for (size_t i = 0; i < 3; ++i) {
            DarwinPort *port = kernel_darwin_receive_port(state, names[i]);
            if (!port) continue;
            int error = darwin_mach_export(task, port);
            if (error) return error;
        }
    }
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    uint32_t previous[3];
    memcpy(previous, state->registered_ports, sizeof(previous));
    memcpy(state->registered_ports, names, sizeof(names));
    for (size_t i = 0; i < 3; ++i) {
        DarwinPort *port = darwin_port(state, previous[i]);
        if (port) darwin_mach_forget_unreferenced(state, port);
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_lookup_registered_ports(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                          uint32_t local, uint32_t sent, uint32_t capacity) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port[3];
        uint32_t trailer_type, trailer_size;
    } RegisteredPortsReply;
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(RegisteredPortsReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    RegisteredPortsReply reply = {
        .header = {.bits = 0x80000000u | 18u << 8, .size = offsetof(RegisteredPortsReply, trailer_type),
                   .local_port = local, .id = 3504},
        .descriptors = 3, .trailer_size = 8,
    };
    DarwinPort *ports[3];
    for (size_t i = 0; i < 3; ++i) {
        uint32_t name = state->registered_ports[i];
        ports[i] = darwin_port(state, name);
        if (ports[i] && ports[i]->kind == DARWIN_PORT_REMOTE && kernel_channel_aborted(state->channels, ports[i]->channel))
            ports[i] = NULL;
        if (ports[i]) {
            // Each returned descriptor contributes one user reference, even for repeated names.
            uint32_t added = 1;
            for (size_t j = 0; j < i; ++j) added += ports[j] == ports[i];
            if (ports[i]->send_refs > UINT16_MAX - added) return DARWIN_KERN_NO_SPACE;
        }
        reply.port[i] = (DarwinMachPortDescriptor){.name = !name || ports[i] ? name : UINT32_MAX,
                                                   .disposition = MACH_MOVE_SEND};
    }
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    for (size_t i = 0; i < 3; ++i)
        if (ports[i]) ++ports[i]->send_refs;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_task_identity_token_rpc(KernelTask *task, const DarwinPort *server, uint64_t address,
                                          uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    uint32_t expected = id == 3457 ? sizeof(DarwinMachHeader) : sizeof(DarwinMachIntRequest);
    if (sent != expected || capacity < sizeof(DarwinMachPortReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    int32_t target_pid = server ? server->watch_pid : kernel_getpid(task);
    uint64_t identity = server ? server->watch_identity : 0;
    if (!identity) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        KernelPidRecord rec;
        KernelDarwinRecord rec_darwin;
        if (table && !kernel_ptable_darwin_pidinfo(table, task->process->pid, target_pid, 0, NULL, &rec, &rec_darwin))
            identity = rec.identity;
    }
    uint32_t kind = id == 3457 ? DARWIN_PORT_TASK_ID_TOKEN : DARWIN_PORT_TASK_NAME;
    DarwinPort *tp = darwin_task_send_right(state, kind, target_pid, identity);
    if (!tp) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, tp->name, id + 100);
    if (result) darwin_task_send_rollback(state, tp);
    return result;
}

static int darwin_task_special_port(KernelTask *task, uint64_t address,
                                    uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (sent != sizeof(DarwinMachIntRequest) || capacity < sizeof(DarwinMachPortReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinMachIntRequest request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.value == DARWIN_TASK_DEBUG_CONTROL_PORT)
        return darwin_channel_reply(task, address, local, 3509, state->debug_control_channel);
    uint32_t channel;
    switch (request.value) {
    case DARWIN_TASK_BOOTSTRAP_PORT: {
        if (state->bootstrap.cleared) return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, 3509);
        channel = state->bootstrap.channel;
        if (!channel) channel = darwin_host_port_channel(task, DARWIN_HOST_LAUNCHCTL_PORT);
        // In 25A362 launchd publishes its root server in the coalition slot
        // during boot, before enabling the launchctl slot for the same port.
        KernelProcessTable *table = kernel_cred_table(task->process);
        if (!channel && kernel_ptable_darwin_sandbox_schema(table) == DARWIN_SANDBOX_MACOS_25A362)
            channel = darwin_host_port_channel(task, DARWIN_HOST_COALITION_PORT);
        break;
    }
    case DARWIN_TASK_ACCESS_PORT:
        channel = state->task_access_channel;
        if (!channel) return darwin_port_reply(memory, address, local, DARWIN_MACH_PORT_NULL, 3509);
        break;
    default:
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (channel) return darwin_channel_reply(task, address, local, 3509, channel);
    if (state->bootstrap_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(memory, address, local, DARWIN_BOOTSTRAP, 3509);
    if (!result) ++state->bootstrap_refs;
    return result;
}

int darwin_resolve_special_channel(KernelTask *task, uint32_t name, uint32_t *channel) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    *channel = 0;
    if (name == DARWIN_MACH_PORT_NULL) return DARWIN_KERN_SUCCESS;
    DarwinPort *port = darwin_port(state, name);
    if (!port || !port->send_refs || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE))
        return MACH_SEND_INVALID_RIGHT;
    if (port->kind == DARWIN_PORT_RECEIVE) {
        int error = darwin_mach_export(task, port);
        if (error) return error;
    } else if (kernel_channel_aborted(state->channels, port->channel)) {
        return MACH_SEND_INVALID_RIGHT;
    }
    *channel = port->channel;
    return DARWIN_KERN_SUCCESS;
}

static int darwin_set_host_special_port(KernelTask *task, uint64_t address,
                                       uint32_t local, uint32_t sent, uint32_t capacity) {
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port;
        uint8_t ndr[8];
        int32_t which;
    } request;
    KernelProcess *process = task->process;
    const GuestMemory *memory = process->memory;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 ||
        request.port.type || request.port.disposition != MACH_COPY_SEND) return MACH_SEND_INVALID_RIGHT;
    if (request.which < DARWIN_HOST_FIRST_USER_PORT || request.which > DARWIN_HOST_LAST_USER_PORT)
        return DARWIN_KERN_INVALID_ARGUMENT;
    KernelProcessTable *table = kernel_cred_table(process);
    Instance *instance = process->instance;
    if (!instance || !kernel_darwin_shared(instance) || !instance->channels) return DARWIN_KERN_NOT_SUPPORTED;
    if (kernel_task_cred(task)->euid ||
        kernel_ptable_darwin_sandbox_host_port(table, process->pid)) return DARWIN_KERN_NO_ACCESS;

    uint32_t channel;
    int result = darwin_resolve_special_channel(task, request.port.name, &channel);
    if (result) return result;
    if (channel && kernel_channel_reference(instance->channels, channel)) return MACH_SEND_INVALID_RIGHT;
    const DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = 513},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    uint32_t release = channel;
    if (guest_copy_out(memory, address, &reply, sizeof(reply))) result = DARWIN_KERN_INVALID_ADDRESS;
    else {
        release = atomic_exchange(&kernel_darwin_shared(instance)->host_ports.channels[request.which], channel);
        if (request.which == DARWIN_HOST_SYSPOLICY_PORT && channel && !release) {
            // Model XNU AppleSystemPolicy.kext early-boot upcall on HOST_SYSPOLICY_PORT (29)
            // so launchd activates syspolicyd before lsd holds LSDBExecutionContext write lock
            // while calling SecAssessmentTicketRegisterXPC -> com.apple.security.syspolicy.
            DarwinMachEnvelope ping = {
                .header = {.bits = MACH_MOVE_SEND << 8, .size = sizeof(DarwinMachHeader), .id = 0},
            };
            KernelChannelPart part = {.data = &ping, .length = sizeof(ping)};
            (void)kernel_channel_try_send(instance->channels, channel, &part, 1);
        }
    }
    if (release) kernel_channel_unreference(instance->channels, release);
    return result;
}

int darwin_resolve_bootstrap(KernelTask *task, uint32_t name, DarwinBootstrapPort *bootstrap) {
    *bootstrap = (DarwinBootstrapPort){.cleared = name == DARWIN_MACH_PORT_NULL};
    if (name == DARWIN_BOOTSTRAP && kernel_darwin_state(task->process)->bootstrap_refs) return DARWIN_KERN_SUCCESS;
    return darwin_resolve_special_channel(task, name, &bootstrap->channel);
}

static int darwin_set_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor port;
        uint8_t ndr[8];
        int32_t which;
    } request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.port.type || request.port.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    DarwinBootstrapPort bootstrap = {0};
    uint32_t access = 0;
    int error = 0, status = DARWIN_KERN_SUCCESS;
    switch (request.which) {
    case DARWIN_TASK_BOOTSTRAP_PORT:
        error = darwin_resolve_bootstrap(task, request.port.name, &bootstrap);
        break;
    case DARWIN_TASK_DEBUG_CONTROL_PORT:
        error = darwin_resolve_special_channel(task, request.port.name, &access);
        break;
    case DARWIN_TASK_ACCESS_PORT:
        if (state->task_access_channel) status = DARWIN_KERN_NO_ACCESS;
        else error = darwin_resolve_special_channel(task, request.port.name, &access);
        break;
    default:
        state->unsupported_task_port = request.which;
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (error) return error;
    DarwinMachStatusReply response = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .result = status, .trailer_size = 8,
    };
    if (guest_copy_out(memory, address, &response, sizeof(response))) return DARWIN_KERN_INVALID_ADDRESS;
    if (status == DARWIN_KERN_SUCCESS) {
        if (request.which == DARWIN_TASK_BOOTSTRAP_PORT) state->bootstrap = bootstrap;
        else if (request.which == DARWIN_TASK_ACCESS_PORT) state->task_access_channel = access;
        else if (state->debug_control_channel != access) {
            // Hold a guest send right independently of the caller's port name.
            if (access) kernel_channel_sender_add(state->channels, access);
            if (state->debug_control_channel)
                kernel_channel_sender_drop(state->channels, state->debug_control_channel);
            state->debug_control_channel = access;
        }
    }
    return DARWIN_KERN_SUCCESS;
}

int darwin_activity_ids(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    // The display server correlates transactions across clients. A process-local
    // counter would reuse the same serials on every independent guest launch.
    if (darwin_external_service_allowed(task) && darwin->service_activity_ids && args[1] && args[1] <= INT32_MAX) {
        uint64_t first;
        int error = darwin->service_activity_ids((int)args[1], &first);
        if (!error) return guest_copy_out(task->process->memory, args[2], &first, sizeof(first)) ?
                            DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        if (error != DARWIN_KERN_NOT_SUPPORTED) return error;
    }
    if (!args[1] || args[1] > UINT32_MAX - state->last_activity_id) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t version = darwin_process_version(kernel_cred_table(task->process), task->process->pid);
    uint64_t first = ((uint64_t)version << 32) | (state->last_activity_id + 1);
    if (guest_copy_out(task->process->memory, args[2], &first, sizeof(first))) return DARWIN_KERN_INVALID_ADDRESS;
    state->last_activity_id += (uint32_t)args[1];
    return DARWIN_KERN_SUCCESS;
}

static int darwin_task_info(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
                            uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinHostInfoRequest request;
    if (sent != sizeof(request))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.flavor == 17) { // TASK_DYLD_INFO
        typedef struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            int32_t result;
            uint32_t count;
            uint32_t info[5]; // all_image_info_addr(8), all_image_info_size(8), all_image_info_format(4)
            uint32_t trailer_type, trailer_size;
        } DarwinTaskDyldReply;
        if (request.count < 5 || capacity < sizeof(DarwinTaskDyldReply))
            return DARWIN_KERN_INVALID_ARGUMENT;
        DarwinTaskDyldReply reply = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinTaskDyldReply, trailer_type),
                       .local_port = local, .id = 3505},
            .ndr = {[4] = 1}, .count = 5,
            .info = {0, 0, 0, 0, 1u}, // TASK_DYLD_ALL_IMAGE_INFO_64 = 1
            .trailer_size = 8,
        };
        return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
               DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (request.flavor != 15 || request.count < 8) return DARWIN_KERN_NOT_SUPPORTED; // TASK_AUDIT_TOKEN
    if (capacity < sizeof(DarwinTaskAuditReply)) return DARWIN_KERN_INVALID_ARGUMENT;

    DarwinTaskAuditReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinTaskAuditReply, trailer_type),
                   .local_port = local, .id = 3505},
        .ndr = {[4] = 1}, .count = 8, .trailer_size = 8,
    };
    if (target && target->kind == DARWIN_PORT_TASK_NAME) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        KernelPidRecord rec;
        KernelDarwinRecord rec_darwin;
        if (!table || kernel_ptable_darwin_pidinfo(table, task->process->pid, target->watch_pid, 0, NULL, &rec, &rec_darwin) ||
            (target->watch_identity && rec.identity != target->watch_identity))
            return DARWIN_KERN_FAILURE;
        DarwinAuditInfo info = darwin_audit_info(task);
        reply.token[0] = info.uid;
        reply.token[1] = rec.cred.euid;
        reply.token[2] = rec.cred.egid;
        reply.token[3] = rec.cred.uid;
        reply.token[4] = rec.cred.gid;
        reply.token[5] = (uint32_t)target->watch_pid;
        reply.token[6] = (uint32_t)info.session;
        reply.token[7] = kernel_darwin_process_version(&rec, &rec_darwin);
    } else {
        darwin_audit_token(task, reply.token);
    }
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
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


static int darwin_task_policy(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
                              uint32_t sent, uint32_t capacity, uint32_t id) {
    enum { TASK_POLICY_SET = 3420, TASK_CATEGORY_POLICY = 1, TASK_SUPPRESSION_POLICY = 3,
           TASK_BASE_QOS_POLICY = 8, QOS_COUNT = 2, MAX_WORDS = 16,
           FOREGROUND = 1, BACKGROUND = 2, DEFAULT_APP = 7 };
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t flavor, count;
        uint32_t info[MAX_WORDS];
    } PolicyRequest;
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t count;
        // The default flag and two trailer words immediately follow count words.
        uint32_t words[MAX_WORDS + 3];
    } PolicyReply;
    const GuestMemory *memory = task->process->memory;
    const int set = id == TASK_POLICY_SET;
    const size_t prefix = offsetof(PolicyRequest, info);
    if (sent < prefix || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    PolicyRequest request = {0};
    if (guest_copy_in(memory, address, &request, prefix)) return DARWIN_KERN_INVALID_ADDRESS;
    size_t info_bytes = set ? (uint64_t)request.count * sizeof(uint32_t) : sizeof(uint32_t);
    if (info_bytes != sent - prefix) return DARWIN_KERN_INVALID_ARGUMENT;
    const int category = request.flavor == TASK_CATEGORY_POLICY;
    const int suppression = request.flavor == TASK_SUPPRESSION_POLICY;
    unsigned required = category ? 1 : suppression ? MAX_WORDS : QOS_COUNT;
    int result = DARWIN_KERN_SUCCESS;
    if ((!category && !suppression && request.flavor != TASK_BASE_QOS_POLICY) || request.count < required ||
        (set && request.count > MAX_WORDS))
        result = DARWIN_KERN_INVALID_ARGUMENT;
    if (!result && guest_copy_in(memory, address + prefix, request.info,
                                 (set ? required : 1) * sizeof(uint32_t)))
        return DARWIN_KERN_INVALID_ADDRESS;
    if (set && !result && category) {
        uint32_t role = request.info[0];
        if (role != FOREGROUND && role != BACKGROUND && role != DEFAULT_APP)
            result = DARWIN_KERN_INVALID_ARGUMENT;
    } else if (set && !result) {
        const uint32_t tag[QOS_COUNT] = {0xff0000, 0xfe0000};
        const unsigned suppression_tier[QOS_COUNT] = {2, 6};
        for (size_t i = 0; i < QOS_COUNT; ++i) {
            uint32_t tier = request.info[suppression ? suppression_tier[i] : i];
            if (tier && (tier <= tag[i] || tier > tag[i] + 6)) result = DARWIN_KERN_INVALID_ARGUMENT;
        }
    }
    KernelDarwinTaskPolicy policy = {0};
    if (target && (!target->task_policy_version || !target->watch_identity || target->watch_pid <= 0 ||
                   (!category && !suppression)))
        result = DARWIN_KERN_INVALID_ARGUMENT;
    if (!result && (category || suppression)) {
        if (set && category) policy.role = request.info[0];
        if (set && suppression) {
            // CPU limit, suspend hint and reserved words read back as zero.
            uint32_t *v = request.info;
            policy = (KernelDarwinTaskPolicy){.suppression = {
                !!v[0], !!v[1], v[2], !!v[3], 0, 0, v[6], !!v[7], !!v[8]}};
        }
        KernelProcessTable *table = kernel_cred_table(task->process);
        if (table) {
            if (kernel_ptable_darwin_task_policy(table, task->process->pid, target ? target->watch_pid : 0,
                    target ? target->watch_identity : 0, target ? target->task_policy_version : 0,
                    suppression, set, &policy))
                result = DARWIN_KERN_INVALID_ARGUMENT;
        } else if (target) result = DARWIN_KERN_INVALID_ARGUMENT;
        else {
            KernelDarwinTaskPolicy *stored = &kernel_darwin_state(task->process)->local_policy;
            if (!set) policy = *stored;
            else if (category) stored->role = policy.role;
            else memcpy(stored->suppression, policy.suppression, sizeof(policy.suppression));
        }
    }
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = (int32_t)id + 100};
    if (set || result) {
        header.size = offsetof(DarwinMachStatusReply, trailer_type);
        DarwinMachStatusReply reply = {.header = header, .ndr = {[4] = 1}, .result = result, .trailer_size = 8};
        if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
        if (!result && request.flavor == TASK_BASE_QOS_POLICY)
            memcpy(kernel_darwin_state(task->process)->task_qos, request.info, sizeof(kernel_darwin_state(task->process)->task_qos));
    } else {
        // Darwin preserves a larger category output count, up to the MIG array limit.
        unsigned count = category ? (request.count < MAX_WORDS ? request.count : MAX_WORDS) : required;
        header.size = offsetof(PolicyReply, words) + (count + 1) * sizeof(uint32_t);
        size_t bytes = header.size + 8;
        if (capacity < bytes) return DARWIN_KERN_INVALID_ARGUMENT;
        PolicyReply reply = {.header = header, .ndr = {[4] = 1}, .count = count};
        reply.words[count] = request.info[0] != 0;
        reply.words[count + 2] = 8;
        if (!reply.words[count]) {
            if (category) reply.words[0] = policy.role;
            else if (suppression)
                memcpy(reply.words, policy.suppression, sizeof(policy.suppression));
            else memcpy(reply.words, kernel_darwin_state(task->process)->task_qos, sizeof(kernel_darwin_state(task->process)->task_qos));
        }
        if (guest_copy_out(memory, address, &reply, bytes)) return DARWIN_KERN_INVALID_ADDRESS;
    }
    return DARWIN_KERN_SUCCESS;
}

static int darwin_thread_policy(KernelTask *task, uint64_t address, uint32_t local,
                                uint32_t sent, uint32_t capacity, uint32_t id) {
    enum {
        THREAD_POLICY_SET = 3617,
        THREAD_EXTENDED_POLICY = 1,
        THREAD_TIME_CONSTRAINT_POLICY = 2,
        THREAD_PRECEDENCE_POLICY = 3,
        THREAD_AFFINITY_POLICY = 4,
        THREAD_BACKGROUND_POLICY = 5,
        THREAD_LATENCY_QOS_POLICY = 7,
        THREAD_THROUGHPUT_QOS_POLICY = 8,
        MAX_WORDS = 16,
    };
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t flavor, count;
        uint32_t info[MAX_WORDS];
    } PolicyRequest;
    typedef struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        int32_t result;
        uint32_t count;
        uint32_t words[MAX_WORDS + 3];
    } PolicyReply;
    const GuestMemory *memory = task->process->memory;
    const int set = id == THREAD_POLICY_SET;
    const size_t prefix = offsetof(PolicyRequest, info);
    if (sent < prefix || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    PolicyRequest request = {0};
    if (guest_copy_in(memory, address, &request, prefix)) return DARWIN_KERN_INVALID_ADDRESS;
    size_t info_bytes = set ? (uint64_t)request.count * sizeof(uint32_t) : sizeof(uint32_t);
    if (info_bytes != sent - prefix) return DARWIN_KERN_INVALID_ARGUMENT;
    unsigned required = 0;
    switch (request.flavor) {
    case THREAD_EXTENDED_POLICY:
    case THREAD_PRECEDENCE_POLICY:
    case THREAD_AFFINITY_POLICY:
    case THREAD_BACKGROUND_POLICY:
    case THREAD_LATENCY_QOS_POLICY:
    case THREAD_THROUGHPUT_QOS_POLICY:
        required = 1;
        break;
    case THREAD_TIME_CONSTRAINT_POLICY:
        required = 4;
        break;
    default:
        break;
    }
    int result = DARWIN_KERN_SUCCESS;
    if (!required || request.count < required || (set && request.count > MAX_WORDS))
        result = DARWIN_KERN_INVALID_ARGUMENT;
    if (!result && guest_copy_in(memory, address + prefix, request.info,
                                 (set ? required : 1) * sizeof(uint32_t)))
        return DARWIN_KERN_INVALID_ADDRESS;
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = (int32_t)id + 100};
    if (set || result) {
        header.size = offsetof(DarwinMachStatusReply, trailer_type);
        DarwinMachStatusReply reply = {.header = header, .ndr = {[4] = 1}, .result = result, .trailer_size = 8};
        if (guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_INVALID_ADDRESS;
    } else {
        unsigned count = required;
        header.size = offsetof(PolicyReply, words) + (count + 1) * sizeof(uint32_t);
        size_t bytes = header.size + 8;
        if (capacity < bytes) return DARWIN_KERN_INVALID_ARGUMENT;
        PolicyReply reply = {.header = header, .ndr = {[4] = 1}, .count = count};
        if (request.flavor == THREAD_EXTENDED_POLICY) reply.words[0] = 1; // timeshare = TRUE
        reply.words[count] = request.info[0] != 0;
        reply.words[count + 2] = 8;
        if (guest_copy_out(memory, address, &reply, bytes)) return DARWIN_KERN_INVALID_ADDRESS;
    }
    return DARWIN_KERN_SUCCESS;
}


int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size);

// The region that holds addr, or the next one above it. The mappings the kernel owns (the
// commpage) are not in the task's map.
static int darwin_vm_region_find(const GuestMemory *memory, uint64_t addr, GuestRegion *out) {
    while (mm_region_at_or_after(memory, addr, out)) {
        if (!(out->permissions & GUEST_PERMANENT)) return 1;
        addr = out->start.value + out->size;
    }
    return 0;
}

static int darwin_mach_vm_rpc(KernelTask *task, uint64_t send_address,
                              uint64_t receive_address, uint32_t local, uint32_t id, uint32_t sent,
                              uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    uint8_t req[64];
    if (sent < 32 || sent > sizeof(req) || guest_copy_in(memory, send_address, req, sent))
        return MACH_SEND_INVALID_DATA;
    if (id == 4816) { // mach_vm_region
        if (sent != 48) return MACH_SEND_INVALID_DATA;
        uint64_t addr = 0;
        uint32_t flavor = 0, count = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&flavor, req + 40, 4);
        memcpy(&count, req + 44, 4);
        GuestRegion best;
        if (!darwin_vm_region_find(memory, addr, &best)) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply err = {
                .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 4916},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_ADDRESS, .trailer_size = 8,
            };
            return guest_copy_out(memory, receive_address, &err, sizeof(err)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t rstart = best.start.value, rsize = best.size, roff = best.offset;
        unsigned rperms = best.permissions;
        uint32_t prot = (rperms & GUEST_READ ? 1u : 0u) | (rperms & GUEST_WRITE ? 2u : 0u) |
                        (rperms & GUEST_EXEC ? 4u : 0u);
        uint32_t max_prot = (rperms & GUEST_NO_ACCESS) ? 0u :
            (7u & ~(rperms & GUEST_SHARED_NO_WRITE ? 2u : 0u) & ~(rperms & GUEST_NO_EXEC ? 4u : 0u));
        uint32_t info[10] = {0};
        uint32_t out_cnt = 9;
        if (flavor == 13) { // VM_REGION_EXTENDED_INFO
            out_cnt = 8;
            info[0] = prot;
            info[4] = (rperms & GUEST_SHARED) ? 4u : 3u;
            info[6] = (uint32_t)(rsize / memory->page_size);
        } else { // VM_REGION_BASIC_INFO_64 (9)
            out_cnt = 9;
            info[0] = prot;
            info[1] = max_prot;
            info[2] = (rperms & GUEST_SHARED) ? 0u : 1u;
            info[3] = (rperms & GUEST_SHARED) ? 1u : 0u;
            memcpy(&info[5], &roff, 8);
        }
        if (out_cnt > count && count) out_cnt = count;
        if (out_cnt > 10) out_cnt = 10;
        #pragma pack(push, 4)
        struct {
            DarwinMachHeader header;
            uint32_t descriptors;
            DarwinMachPortDescriptor object_name;
            uint8_t ndr[8];
            uint64_t address, size;
            uint32_t info_count;
            uint32_t info[10];
            uint32_t trailer_type, trailer_size;
        } reply = {0};
        #pragma pack(pop)
        uint32_t msg_size = 0x44u + out_cnt * 4u;
        if (capacity < msg_size + 8u) return MACH_RECEIVE_TOO_LARGE;
        reply.header = (DarwinMachHeader){
            .bits = 0x80000000u | (MACH_MOVE_SEND_ONCE << 8), .size = msg_size,
            .local_port = local, .id = 4916,
        };
        reply.descriptors = 1;
        reply.object_name.disposition = MACH_MOVE_SEND;
        reply.ndr[4] = 1;
        reply.address = rstart;
        reply.size = rsize;
        reply.info_count = out_cnt;
        memcpy(reply.info, info, out_cnt * 4u);
        uint8_t out_buf[128] = {0};
        memcpy(out_buf, &reply, msg_size);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + msg_size, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, msg_size + 8u) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4815) { // mach_vm_region_recurse
        if (sent != 48) return MACH_SEND_INVALID_DATA;
        uint64_t addr = 0;
        uint32_t depth = 0, count = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&depth, req + 40, 4);
        memcpy(&count, req + 44, 4);
        GuestRegion best;
        if (!darwin_vm_region_find(memory, addr, &best)) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply err = {
                .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 4915},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_ADDRESS, .trailer_size = 8,
            };
            return guest_copy_out(memory, receive_address, &err, sizeof(err)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t rstart = best.start.value, rsize = best.size, roff = best.offset;
        unsigned rperms = best.permissions;
        uint32_t prot = (rperms & GUEST_READ ? 1u : 0u) | (rperms & GUEST_WRITE ? 2u : 0u) |
                        (rperms & GUEST_EXEC ? 4u : 0u);
        uint32_t max_prot = (rperms & GUEST_NO_ACCESS) ? 0u :
            (7u & ~(rperms & GUEST_SHARED_NO_WRITE ? 2u : 0u) & ~(rperms & GUEST_NO_EXEC ? 4u : 0u));
        uint32_t out_cnt = count >= 19 ? 19u : (count >= 12 ? 12u : count);
        uint32_t info[19] = {0};
        info[0] = prot;
        info[1] = max_prot;
        info[2] = (rperms & GUEST_SHARED) ? 0u : 1u;
        memcpy(&info[3], &roff, 8);
        info[6] = (uint32_t)(rsize / memory->page_size);
        info[10] = 1u;
        info[11] = ((rperms & GUEST_SHARED) ? 4u : 3u) << 24;
        uint32_t msg_size = 0x3cu + out_cnt * 4u;
        if (capacity < msg_size + 8u) return MACH_RECEIVE_TOO_LARGE;
        uint8_t out_buf[160] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = msg_size, .local_port = local, .id = 4915};
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1; // ndr[4]
        memcpy(out_buf + 0x24, &rstart, 8);
        memcpy(out_buf + 0x2c, &rsize, 8);
        memcpy(out_buf + 0x34, &depth, 4);
        memcpy(out_buf + 0x38, &out_cnt, 4);
        if (out_cnt) memcpy(out_buf + 0x3c, info, out_cnt * 4u);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + msg_size, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, msg_size + 8u) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4801 && sent == 48) { // mach_vm_deallocate
        uint64_t addr = 0, sz = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        uint32_t rc = darwin_mach_unmap(task, addr, sz) < 0 ? DARWIN_KERN_INVALID_ARGUMENT : 0;
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = 4901}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4802 && sent == 56) { // mach_vm_protect
        uint64_t addr = 0, sz = 0;
        uint32_t set_max = 0, prot = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&set_max, req + 48, 4);
        memcpy(&prot, req + 52, 4);
        uint32_t rc = 0;
        if (!set_max && sz) {
            GuestSyscall call = {.number = 226, .args = {addr, sz, prot & 7u}};
            int64_t r = kernel_darwin_linux_syscall(task, &call).value;
            if (r < 0) rc = r == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
        }
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = 4902}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4803 || id == 4809 || id == 4810) { // inherit, msync, behavior_set
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = id + 100}, .ndr = {[4] = 1}, .result = 0, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 4807 || id == 4808) && sent == 56) { // mach_vm_copy / mach_vm_read_overwrite
        uint64_t src = 0, sz = 0, dst = 0;
        memcpy(&src, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&dst, req + 48, 8);
        uint32_t rc = 0;
        if (sz) {
            void *tmp = malloc(sz <= (64u << 20) ? (size_t)sz : 0);
            if (!tmp) rc = DARWIN_KERN_NO_SPACE;
            else {
                if (guest_copy_in(memory, src, tmp, (size_t)sz) || guest_copy_out(memory, dst, tmp, (size_t)sz))
                    rc = DARWIN_KERN_INVALID_ADDRESS;
                free(tmp);
            }
        }
        if (id == 4807) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                                  .local_port = local, .id = 4907}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
            return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t out_sz = rc ? 0 : sz;
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = 4908};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &out_sz, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4822 && sent >= 40) { // mach_vm_deferred_reclamation_buffer_allocate
        uint32_t len = 0, max_len = 0;
        memcpy(&len, req + 32, 4);
        memcpy(&max_len, req + 36, 4);
        uint64_t want = max_len > len ? max_len : len;
        uint64_t pmask = memory->page_size ? memory->page_size - 1 : 16383;
        if (!want) want = pmask + 1;
        uint64_t alloc_sz = (want + pmask) & ~pmask;
        uint32_t rc = 0;
        uint64_t addr = 0, period = 0;
        if (alloc_sz > (UINT64_C(64) << 20)) {
            rc = DARWIN_KERN_INVALID_ARGUMENT;
        } else {
            GuestSyscall map = {.number = 222, .args = {0, alloc_sz, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
            if (mapped < 0) rc = DARWIN_KERN_NO_SPACE;
            else addr = (uint64_t)mapped;
        }
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4922};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &addr, 8);
        memcpy(out_buf + 44, &period, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4823 || id == 4826) { // mach_vm_deferred_reclamation_buffer_flush / resize
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100)};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4828) { // mach_vm_deferred_reclamation_buffer_query
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4928};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 4812 || id == 4818) && sent >= 48) { // machine_attribute / purgable_control
        uint32_t val = 0;
        memcpy(&val, req + sent - 4, 4);
        uint8_t out_buf[48] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 40, .local_port = local, .id = id + 100};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 36, &val, 4);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 40, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4820 && sent == 56) { // mach_vm_page_range_query
        uint64_t addr = 0, sz = 0, disp_addr = 0, disp_cnt = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&disp_addr, req + 48, 8);
        uint64_t pages = memory->page_size ? (sz + memory->page_size - 1) / memory->page_size : 0;
        disp_cnt = pages;
        uint32_t rc = 0;
        if (disp_addr && pages && pages <= (1u << 20)) {
            uint32_t *disps = calloc((size_t)pages, sizeof(uint32_t));
            if (!disps) rc = DARWIN_KERN_NO_SPACE;
            else {
                for (uint64_t i = 0; i < pages; ++i) {
                    size_t idx;
                    if (mm_find_region(memory, addr + i * memory->page_size, &idx)) disps[i] = 1u;
                }
                if (guest_copy_out(memory, disp_addr, disps, (size_t)pages * sizeof(uint32_t)))
                    rc = DARWIN_KERN_INVALID_ADDRESS;
                free(disps);
            }
        }
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = 4920};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &disp_cnt, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4822 && sent >= 40) { // mach_vm_deferred_reclamation_buffer_allocate
        uint32_t len = 0, max_len = 0;
        memcpy(&len, req + 32, 4);
        memcpy(&max_len, req + 36, 4);
        uint64_t want = max_len > len ? max_len : len;
        uint64_t pmask = memory->page_size ? memory->page_size - 1 : 16383;
        if (!want) want = pmask + 1;
        uint64_t alloc_sz = (want + pmask) & ~pmask;
        uint32_t rc = 0;
        uint64_t addr = 0, period = 0;
        if (alloc_sz > (UINT64_C(64) << 20)) {
            rc = DARWIN_KERN_INVALID_ARGUMENT;
        } else {
            GuestSyscall map = {.number = 222, .args = {0, alloc_sz, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
            if (mapped < 0) rc = DARWIN_KERN_NO_SPACE;
            else addr = (uint64_t)mapped;
        }
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4922};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &addr, 8);
        memcpy(out_buf + 44, &period, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4823 || id == 4826) { // mach_vm_deferred_reclamation_buffer_flush / resize
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100)};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4828) { // mach_vm_deferred_reclamation_buffer_query
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4928};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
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

static int darwin_task_threads(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachOolDescriptor ports;
        uint8_t ndr[8];
        uint32_t count, trailer_type, trailer_size;
    } ThreadsReply;
    _Static_assert(offsetof(ThreadsReply, trailer_type) == 56, "task_threads MIG reply");
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(ThreadsReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    uint32_t count = 0;
    for (KernelTask *t = task->process->tasks; t; t = t->next_task)
        if (!t->exiting) ++count;
    uint32_t *names = count ? malloc(count * sizeof(*names)) : NULL;
    uint32_t n = 0;
    if (names) {
        for (KernelTask *t = task->process->tasks; t && n < count; t = t->next_task) {
            if (t->exiting) continue;
            names[n++] = kernel_darwin_thread(t)->self_port ? kernel_darwin_thread(t)->self_port : DARWIN_THREAD_SELF;
        }
    }
    kernel_lock_release(task);
    if (!names || n != count) {
        free(names);
        return DARWIN_KERN_NO_SPACE;
    }

    uint64_t bytes = count * sizeof(*names);
    uint64_t size = (bytes + memory->page_size - 1) & ~(uint64_t)(memory->page_size - 1);
    GuestSyscall map = {.number = 222, .args = {0, size, DARWIN_PROT_DEFAULT,
                                               2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
    if (mapped < 0) {
        free(names);
        return DARWIN_KERN_NO_SPACE;
    }
    // Mapping drops the ABI lock. A captured thread may have exited in
    // the interim, in which case its right is delivered as MACH_PORT_DEAD.
    for (uint32_t i = 0; i < count; ++i) {
        DarwinPort *port = darwin_thread_right(state, names[i]);
        if (!port) names[i] = UINT32_MAX;
        else if (port->send_refs == UINT16_MAX) {
            free(names);
            darwin_mach_unmap(task, (uint64_t)mapped, size);
            return DARWIN_KERN_NO_SPACE;
        }
    }
    ThreadsReply reply = {
        .header = {.bits = 0x80000000u | 18u << 8, .size = offsetof(ThreadsReply, trailer_type),
                   .local_port = local, .id = 3502},
        .descriptors = 1,
        .ports = {.address = (uint64_t)mapped, .deallocate = 1, .pad = MACH_MOVE_SEND, .type = 2, .size = count},
        .ndr = {[4] = 1}, .count = count, .trailer_size = 8,
    };
    // The mmap syscall released the MM lock before reacquiring the Mach
    // lock. Keep the region list stable for both copies, including the
    // writable-range checks, while other threads can run BSD mmap/munmap.
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_out(memory, (uint64_t)mapped, names, bytes) ||
                guest_copy_out(memory, address, &reply, sizeof(reply));
    kernel_lock_release(task);
    if (error) {
        darwin_mach_unmap(task, (uint64_t)mapped, size);
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            if (names[i] == UINT32_MAX) continue;
            DarwinPort *port = darwin_port(state, names[i]);
            if (port) ++port->send_refs;
        }
    }
    free(names);
    return error ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

int darwin_iokit_port_mod_refs(KernelTask *task, const DarwinHost *darwin,
                                      const uint64_t args[6]);

int darwin_port_deallocate_name(KernelTask *task, const DarwinHost *darwin,
                                       uint64_t target_task, uint32_t name) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    // XNU treats null, dead and self-task sentinels as successful no-ops for a valid task.
    if (target_task == DARWIN_TASK_SELF &&
        (name == DARWIN_MACH_PORT_NULL || name == UINT32_MAX || name == DARWIN_TASK_SELF))
        return DARWIN_KERN_SUCCESS;
    const DarwinPort *port = darwin_port(state, name);
    unsigned right = 0;
    if (port && port->kind == DARWIN_PORT_DEAD) right = 4;
    else if (port && port->kind == DARWIN_PORT_SET) right = 3;
    else if (port && !port->send_refs && port->send_once_refs) right = 2;
    const uint64_t drop[] = {target_task, name, right, UINT32_MAX, 0, 0};
    return darwin_iokit_port_mod_refs(task, darwin, drop);
}

static void darwin_mach_stats_note(KernelTask *task, const uint64_t args[8], int ret) {
    int64_t period = linux_syscall_stats_period();
    if (!period) return;
    enum { MSTATS_SLOTS = 24 };
    typedef struct {
        uint32_t id, dest, ch;
        uint8_t opt, kind;
        int16_t ret;
        uint32_t count;
    } MachStatEntry;
    typedef struct {
        int32_t pid, tid;
        int64_t since;
        uint64_t total;
        MachStatEntry e[MSTATS_SLOTS];
        unsigned used;
    } MachStats;
    static _Thread_local MachStats s;
    int32_t pid = task && task->process ? task->process->pid : 0;
    int32_t tid = task ? task->tid : 0;
    int64_t now = kernel_clock_monotonic_ns();
    if (s.pid != pid || s.tid != tid || !s.since) {
        memset(&s, 0, sizeof(s));
        s.pid = pid;
        s.tid = tid;
        s.since = now;
    }
    uint32_t options = (uint32_t)args[1];
    uint32_t dest = (options & MACH_SEND) ? (uint32_t)args[3] : (uint32_t)(args[5] >> 32);
    uint32_t id = (uint32_t)(args[4] >> 32);
    uint8_t opt = (uint8_t)(options & 3u);
    DarwinAbiState *st = task && task->process ? kernel_darwin_state(task->process) : NULL;
    const DarwinPort *p = st ? darwin_port(st, dest) : NULL;
    uint8_t kind = p ? (uint8_t)p->kind : 0xffu;
    uint32_t ch = p ? p->channel : 0u;
    int16_t r16 = (ret > 32767) ? 32767 : (ret < -32768 ? -32768 : (int16_t)ret);
    unsigned slot = s.used;
    for (unsigned i = 0; i < s.used; ++i) {
        if (s.e[i].id == id && s.e[i].opt == opt && s.e[i].kind == kind &&
            s.e[i].ch == ch && s.e[i].dest == dest && s.e[i].ret == r16) {
            slot = i;
            break;
        }
    }
    if (slot == s.used) {
        if (s.used < MSTATS_SLOTS) {
            s.e[slot] = (MachStatEntry){.id = id, .dest = dest, .ch = ch, .opt = opt, .kind = kind, .ret = r16, .count = 0};
            ++s.used;
        } else {
            slot = MSTATS_SLOTS - 1;
        }
    }
    ++s.e[slot].count;
    ++s.total;
    if (now - s.since < period) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "darwin-mach: pid %d tid %d in %.2fs (%llu calls):",
                     pid, tid, (double)(now - s.since) / 1e9, (unsigned long long)s.total);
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
            n += snprintf(line + n, sizeof(line) - (size_t)n, " id=0x%x/o=%u/d=0x%x/k=%u/ch=%u/r=%d(%u)",
                          s.e[best].id, s.e[best].opt, s.e[best].dest, s.e[best].kind,
                          s.e[best].ch, (int)s.e[best].ret, s.e[best].count);
    }
    if (n > 0) {
        if ((size_t)n >= sizeof(line) - 1) n = (int)sizeof(line) - 2;
        line[n] = '\n';
        line[n + 1] = 0;
        fputs(line, stderr);
    }
    memset(&s, 0, sizeof(s));
    s.pid = pid;
    s.tid = tid;
    s.since = now;
}

static int darwin_mach_rpc_impl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);

int darwin_mach_rpc(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    int ret = darwin_mach_rpc_impl(task, darwin, args);
    if (linux_syscall_stats_period()) darwin_mach_stats_note(task, args, ret);
    return ret;
}

static int darwin_mach_rpc_impl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    assert(state); // only a Darwin process's calls come here
    const uint32_t local = (uint32_t)(args[3] >> 32), receive = (uint32_t)(args[5] >> 32);
    const uint32_t destination = (uint32_t)args[3], id = (uint32_t)(args[4] >> 32);
    uint32_t sent = (uint32_t)(args[2] >> 32), capacity = (uint32_t)args[6];
    const uint32_t options = (uint32_t)args[1];
    uint64_t send_address = args[0], receive_address = args[0];
    int vector = (args[1] & UINT64_C(0x100000000)) != 0;
    if (vector) {
        struct { uint64_t data, receive; uint32_t sent, capacity; } message;
        if (((options & MACH_SEND) && (sent == 0 || sent > 2)) ||
            ((options & MACH_RECEIVE) && (capacity == 0 || capacity > 2)) ||
            guest_copy_in(memory, args[0], &message, sizeof(message))) return MACH_SEND_INVALID_DATA;
        send_address = message.data;
        receive_address = message.receive ? message.receive : message.data;
        sent = message.sent;
        capacity = message.capacity;
    }
    DarwinAbiThread *dthread = kernel_darwin_thread(task);
    int skip_send = 0;
    if (dthread && dthread->mach_send_done) {
        dthread->mach_send_done = 0;
        skip_send = 1;
    }
    if ((options & 3) == MACH_RECEIVE || (skip_send && (options & MACH_RECEIVE))) {
        int rret = darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
        if (skip_send && rret == -LINUX_ERESTARTNOINTR && dthread) dthread->mach_send_done = 1;
        return rret;
    }
    const uint32_t bits = (uint32_t)args[2] | ((uint32_t)args[5] ? 0x80000000u : 0u);
    DarwinPort *target = kernel_darwin_receive_port(state, destination);
    if ((options & MACH_SEND) && target) {
        DarwinMachHeader header = {.bits = bits, .size = sent, .remote_port = destination,
                                    .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
        int result = header.bits & 0x80000000u ? darwin_mach_send_wait(task, darwin, target, send_address, header,
                                                                      options, (uint32_t)args[7]) :
                                                  darwin_mach_send_local(task, darwin, target, send_address, header,
                                                                         options, (uint32_t)args[7]);
        if (result || !(options & MACH_RECEIVE)) return result;
        int rret = darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
        if (rret == -LINUX_ERESTARTNOINTR && dthread) dthread->mach_send_done = 1;
        return rret;
    }
    DarwinPort *server = darwin_port(state, destination);
    // Resolve the destination before validating the synchronous RPC shape.
    // A destroyed name may already have lost its last dead-name reference.
    // Fixed kernel ports do not occupy a slot in the dynamic name table.
    if ((options & MACH_SEND) && !server && destination != DARWIN_TASK_SELF && destination != DARWIN_THREAD_SELF) {
        const uint32_t *refs = darwin_system_send_refs(state, destination);
        if (!refs || !*refs) {
            state->missing_destination = (DarwinSendFailure){
                args[1], state->missing_destination.count + 1, destination, id, -1,
            };
            return DARWIN_MACH_SEND_INVALID_DEST;
        }
    }
    if ((options & MACH_SEND) && server && server->kind == DARWIN_PORT_DEAD) {
        if (server->dead_name_notify || server->send_possible_notify)
            darwin_deliver_dead_name(task, darwin, server);
        return DARWIN_MACH_SEND_INVALID_DEST;
    }
    if ((options & MACH_SEND) && server && server->kind == DARWIN_PORT_REMOTE) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
            darwin->service_trace_enabled()) {
            unsigned char rmsg[256];
            size_t rcopy = sent < sizeof(rmsg) ? sent : sizeof(rmsg);
            char rtr[360];
            int rtn = snprintf(rtr, sizeof(rtr), "vmia darwin-remote-send pid=%d ch=%u id=0x%x sent=%u opt=0x%x ",
                               task && task->process ? task->process->pid : 0, server->channel, id, sent, options);
            if (!guest_copy_in(memory, send_address, rmsg, rcopy)) {
                for (size_t ri = sizeof(DarwinMachHeader); ri < rcopy && rtn > 0 && (size_t)rtn + 4 < sizeof(rtr); ++ri) {
                    unsigned char ch = rmsg[ri];
                    if (ch >= 0x20 && ch < 0x7f) rtr[rtn++] = (char)ch;
                    else if (ch == 0 && rtn > 0 && rtr[rtn - 1] != ' ') rtr[rtn++] = ' ';
                }
            }
            if (rtn > 0 && (size_t)rtn + 2 < sizeof(rtr)) {
                rtr[rtn++] = '\n';
                darwin->trace_stderr(rtr, (size_t)rtn);
            }
        }
        // Self-learning negative cache for repeated launchd_sim bootstrap_look_up misses
        // (e.g. com.apple.diagnosticd / com.apple.sleepd.sleepserver returning XPC error=3 ESRCH).
        char neg_svc[64] = {0};
        if ((options & 3u) == (MACH_SEND | MACH_RECEIVE) && local && local == receive &&
            (id == DARWIN_BOOTSTRAP_LOOKUP || id == DARWIN_BOOTSTRAP_XPC_LOOKUP) &&
            sent >= sizeof(DarwinMachHeader) + 20 && sent <= DARWIN_BOOTSTRAP_MESSAGE_MAX) {
            unsigned char req_buf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
            if (!guest_copy_in(memory, send_address, req_buf, sent)) {
                DarwinMachHeader req_hdr = {.bits = bits, .size = sent, .remote_port = destination,
                                            .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
                memcpy(req_buf, &req_hdr, sizeof(req_hdr));
                const char *svc_name = NULL;
                uint32_t svc_user = 0;
                if (darwin_bootstrap_request(req_buf, sent, destination, &svc_name, &svc_user) &&
                    svc_name && svc_name[0] && strlen(svc_name) < sizeof(neg_svc)) {
                    memcpy(neg_svc, svc_name, strlen(svc_name) + 1);
                    // Route built-in network configuration & DNS-SD services in-kernel when no
                    // guest daemon is registered (e.g. iOS Simulator on Linux/Android where
                    // Apple's configd_sim requires a macOS host bridge).
                    if ((!strcmp(neg_svc, "com.apple.SystemConfiguration.configd") ||
                         !strcmp(neg_svc, "com.apple.SystemConfiguration.configd_sim") ||
                         !strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation") ||
                         !strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation_sim") ||
                         !strcmp(neg_svc, "com.apple.dnssd.service")) &&
                        (!state->channels || !kernel_channel_lookup(state->channels, neg_svc))) {
                        uint32_t bname = !strcmp(neg_svc, "com.apple.dnssd.service")
                            ? darwin_dnssd_port(state)
                            : (!strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation") ||
                               !strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation_sim"))
                                ? darwin_nwi_port(state)
                                : darwin_configd_port(state);
                        DarwinPort *rp = darwin_port(state, local);
                        if (bname && rp) {
                            unsigned char rbuf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                            size_t rlen = darwin_bootstrap_lookup_reply(rbuf, local, rp->sequence,
                                                                        (uint32_t)kernel_getpid(task), 0,
                                                                        bname, 0);
                            size_t xpc_off = !(bits & 0x80000000u) ? sizeof(DarwinMachHeader) : 40u;
                            if (sent >= xpc_off + 4 && rlen >= 44) {
                                uint32_t req_magic = 0;
                                memcpy(&req_magic, req_buf + xpc_off, 4);
                                if (req_magic == 0x7870633fu) memcpy(rbuf + 40, &req_magic, 4);
                            }
                            if (capacity >= rlen && !guest_copy_out(memory, receive_address, rbuf, rlen)) {
                                ++rp->sequence;
                                return 0;
                            }
                            DarwinPort *bp = darwin_port(state, bname);
                            if (bp) darwin_port_clear(state, bp);
                        }
                    }
                    // Serve com.apple.diagnosticd / com.apple.sleepd.sleepserver via an in-kernel
                    // null-sink port when no real daemon is registered, so libsystem_trace and
                    // Sleep.framework (HKSPSleepStore) keep one quiet connection instead of
                    // retrying bootstrap_look_up and logging errors thousands of times per second.
                    if ((!strcmp(neg_svc, "com.apple.diagnosticd") ||
                         !strcmp(neg_svc, "com.apple.sleepd.sleepserver")) &&
                        (!state->channels || !kernel_channel_lookup(state->channels, neg_svc))) {
                        DarwinPort *sink = NULL;
                        for (uint16_t cur = state->service_port_head; cur;) {
                            DarwinPort *p = darwin_port_at(state, (size_t)(cur - 1u));
                            cur = p->kind_next;
                            if (p->kind == DARWIN_PORT_SERVICE && p->service_flags == DARWIN_SERVICE_FLAG_SINK &&
                                p->endpoint == 0 && p->send_refs < UINT16_MAX) {
                                sink = p;
                                break;
                            }
                        }
                        if (!sink) {
                            uint32_t sname = darwin_receive_port(state, 0, 0, 0);
                            if (sname) {
                                sink = darwin_port(state, sname);
                                darwin_port_set_kind(state, sink, DARWIN_PORT_SERVICE);
                                sink->service_flags = DARWIN_SERVICE_FLAG_SINK;
                                sink->endpoint = 0;
                            }
                        }
                        DarwinPort *rp = darwin_port(state, local);
                        if (sink && rp && sink->send_refs < UINT16_MAX) {
                            unsigned char rbuf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                            size_t rlen = darwin_bootstrap_lookup_reply(rbuf, local, rp->sequence,
                                                                        (uint32_t)kernel_getpid(task), 0,
                                                                        sink->name, 0);
                            size_t xpc_off = !(bits & 0x80000000u) ? sizeof(DarwinMachHeader) : 40u;
                            if (sent >= xpc_off + 4 && rlen >= 44) {
                                uint32_t req_magic = 0;
                                memcpy(&req_magic, req_buf + xpc_off, 4);
                                if (req_magic == 0x7870633fu) memcpy(rbuf + 40, &req_magic, 4);
                            }
                            if (capacity >= rlen && !guest_copy_out(memory, receive_address, rbuf, rlen)) {
                                ++sink->send_refs;
                                ++rp->sequence;
                                return 0;
                            }
                        }
                    }
                    uint64_t now_ns = (uint64_t)kernel_clock_monotonic_ns();
                    for (unsigned ni = 0; ni < 32; ++ni) {
                        if (state->neg_lookups[ni].reply_len &&
                            now_ns < state->neg_lookups[ni].until_ns &&
                            !strcmp(state->neg_lookups[ni].name, neg_svc) &&
                            (!state->channels || !kernel_channel_lookup(state->channels, neg_svc))) {
                            uint32_t rlen = state->neg_lookups[ni].reply_len;
                            if (capacity >= rlen && rlen <= sizeof(state->neg_lookups[0].reply)) {
                                unsigned char rbuf[256];
                                memcpy(rbuf, state->neg_lookups[ni].reply, rlen);
                                DarwinMachHeader rhdr;
                                memcpy(&rhdr, rbuf, sizeof(rhdr));
                                rhdr.local_port = local;
                                memcpy(rbuf, &rhdr, sizeof(rhdr));
                                DarwinPort *rp = darwin_port(state, local);
                                if (rp && rhdr.size + 12 <= rlen) {
                                    uint32_t seq = rp->sequence;
                                    memcpy(rbuf + rhdr.size + 8, &seq, sizeof(seq));
                                }
                                if (!guest_copy_out(memory, receive_address, rbuf, rlen)) {
                                    if (rp) ++rp->sequence;
                                    return 0;
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
        DarwinMachHeader header = {.bits = bits, .size = sent, .remote_port = destination,
                                    .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
        int result = darwin_mach_send_wait(task, darwin, server, send_address, header, options, (uint32_t)args[7]);
        if (result || !(options & MACH_RECEIVE)) return result;
        int rret = darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
        if (rret == -LINUX_ERESTARTNOINTR && dthread) dthread->mach_send_done = 1;
        if (!rret && neg_svc[0]) {
            unsigned char rbuf[256];
            uint32_t peek = capacity < sizeof(rbuf) ? capacity : (uint32_t)sizeof(rbuf);
            if (peek >= sizeof(DarwinMachHeader) + 32 && !guest_copy_in(memory, receive_address, rbuf, peek)) {
                DarwinMachHeader rhdr;
                memcpy(&rhdr, rbuf, sizeof(rhdr));
                // Simple XPC reply { [rec_execcnt, req_pid,] "error": int64(3 /* ESRCH */) } with trailer fits in <= 256 bytes.
                if (!(rhdr.bits & 0x80000000u) && (uint32_t)rhdr.id == 0x20000000u &&
                    rhdr.size >= 56 && rhdr.size <= 160) {
                    // Check for XPC magic ("@XPC" or iOS 26 "?cpx"), "error\0", XPC_INT64 (0x3000), value == 3 (ESRCH) or 113.
                    uint32_t magic = 0;
                    memcpy(&magic, rbuf + sizeof(DarwinMachHeader), 4);
                    if (magic == 0x40585043u || magic == 0x7870633fu) {
                        int is_esrch = 0;
                        for (uint32_t off = (uint32_t)sizeof(DarwinMachHeader) + 20; off + 20 <= rhdr.size; off += 4) {
                            if (!memcmp(rbuf + off, "error\0\0\0", 8)) {
                                uint32_t xtype = 0;
                                uint64_t xval = 0;
                                memcpy(&xtype, rbuf + off + 8, 4);
                                memcpy(&xval, rbuf + off + 12, 8);
                                if (xtype == 0x3000u && (xval == 3u || xval == 113u)) is_esrch = 1;
                                break;
                            }
                        }
                        if (is_esrch) {
                            // Include trailer (usually 52 bytes) if present within capacity.
                            uint32_t tsize = 0;
                            if (rhdr.size + 8 <= peek) memcpy(&tsize, rbuf + rhdr.size + 4, 4);
                            uint32_t total = rhdr.size + (tsize >= 8 && rhdr.size + tsize <= peek ? tsize : 8u);
                            if (total <= sizeof(state->neg_lookups[0].reply)) {
                                unsigned slot = 32;
                                for (unsigned ni = 0; ni < 32; ++ni) {
                                    if (state->neg_lookups[ni].reply_len &&
                                        !strcmp(state->neg_lookups[ni].name, neg_svc)) {
                                        slot = ni;
                                        break;
                                    }
                                }
                                if (slot == 32) slot = state->neg_lookup_next++ & 31u;
                                memcpy(state->neg_lookups[slot].name, neg_svc, strlen(neg_svc) + 1);
                                state->neg_lookups[slot].until_ns =
                                    (uint64_t)kernel_clock_monotonic_ns() + UINT64_C(60000000000);
                                state->neg_lookups[slot].reply_len = total;
                                memcpy(state->neg_lookups[slot].reply, rbuf, total);
                            }
                        }
                    }
                }
            }
        }
        return rret;
    }
    DarwinPort *reply = darwin_port(state, local);
    if ((options & 3) == MACH_SEND && server && server->kind == DARWIN_PORT_SERVICE &&
        (server->send_refs || ((bits & 255) == MACH_MOVE_SEND_ONCE && server->send_once_refs))) {
        if (server->service_flags & DARWIN_SERVICE_FLAG_SINK) {
            if ((bits & 0x80000000u) && sent >= sizeof(DarwinMachHeader) + sizeof(uint32_t)) {
                uint32_t dcount = 0;
                if (!guest_copy_in(memory, send_address + sizeof(DarwinMachHeader), &dcount, sizeof(dcount)) &&
                    dcount <= 4) {
                    size_t off = sizeof(DarwinMachHeader) + sizeof(dcount);
                    for (uint32_t di = 0; di < dcount && off + sizeof(DarwinMachPortDescriptor) <= sent; ++di) {
                        DarwinMachPortDescriptor d;
                        if (guest_copy_in(memory, send_address + off, &d, sizeof(d))) break;
                        off += sizeof(d);
                        if (d.type != 0) continue;
                        DarwinPort *dp = darwin_port(state, d.name);
                        if (!dp) continue;
                        if (d.disposition == MACH_MOVE_RECEIVE && dp->kind == DARWIN_PORT_RECEIVE) {
                            darwin_port_set_kind(state, dp, DARWIN_PORT_SERVICE);
                            dp->service_flags = DARWIN_SERVICE_FLAG_SINK;
                            dp->endpoint = 0;
                        } else if (d.disposition == MACH_MOVE_SEND && dp->send_refs) {
                            --dp->send_refs;
                        } else if (d.disposition == MACH_MOVE_SEND_ONCE && dp->send_once_refs) {
                            --dp->send_once_refs;
                        }
                    }
                }
            }
            if ((bits & 255) == MACH_MOVE_SEND && server->send_refs) --server->send_refs;
            if ((bits & 255) == MACH_MOVE_SEND_ONCE && server->send_once_refs) --server->send_once_refs;
            return DARWIN_KERN_SUCCESS;
        }
        if (local && (!reply || reply->kind != DARWIN_PORT_RECEIVE)) return MACH_SEND_INVALID_RIGHT;
        return darwin_service_rpc(task, darwin, server, reply, send_address, sent, 0, bits, options, id);
    }
    if ((options & 3) == MACH_SEND && server && server->kind == DARWIN_PORT_DNSSD && server->send_refs)
        return darwin_dnssd_send(task, darwin, server, send_address, sent, bits, id, local);
    if ((options & 3) == MACH_SEND && server && server->send_refs &&
        server->kind == DARWIN_PORT_WINDOWSERVER) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ws-notify id=0x%x bits=0x%x sent=%u\n", id, bits, sent);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_windowserver_notify(task, send_address, bits, id, sent);
    }
    if ((options & 3) == MACH_SEND && server && server->send_refs &&
        server->kind == DARWIN_PORT_CARENDERSERVER) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ca-notify id=0x%x bits=0x%x sent=%u surfaces=%d\n",
                             id, bits, sent, kernel_darwin_state(task->process)->surfaces ? 1 : 0);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_carenderserver_notify(task, destination, send_address, bits, id, sent);
    }
    if (server && server->kind == DARWIN_PORT_CFPREFSD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_cfprefsd_rpc(task, darwin, server, send_address, receive_address, sent,
                                   capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_LIBINFO && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_libinfo_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_LSD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_lsd_rpc(task, darwin, server, send_address, receive_address, sent,
                              capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_PASTEBOARD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_pasteboard_rpc(task, darwin, server, send_address, receive_address, sent,
                                     capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_NWI && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_nwi_rpc(task, darwin, server, send_address, receive_address, sent,
                              capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_TRUSTD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_trustd_rpc(task, darwin, server, send_address, receive_address, sent,
                                 capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_RUNNINGBOARD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_runningboard_rpc(task, darwin, server, send_address, receive_address, sent,
                                       capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_SECINITD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_secinitd_rpc(task, darwin, server, send_address, receive_address, sent,
                                   capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_CONTAINERMANAGERD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_containermanagerd_rpc(task, darwin, server, send_address, receive_address, sent,
                                            capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_XPC_STUB && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_xpc_stub_rpc(task, darwin, server, send_address, receive_address, sent,
                                   capacity, bits, options, id, local, (uint32_t)args[7]);
    if ((args[1] & 3) != 3 || !reply || reply->kind != DARWIN_PORT_RECEIVE || local != receive)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (destination == DARWIN_BOOTSTRAP && state->bootstrap_refs) {
        if (((id == DARWIN_BOOTSTRAP_LOOKUP || id == DARWIN_BOOTSTRAP_CHECK_IN) && (uint32_t)args[5] == 1) ||
            ((id == DARWIN_BOOTSTRAP_REGISTER || id == DARWIN_BOOTSTRAP_REGISTER2) && (uint32_t)args[5] == 2) ||
            ((id == DARWIN_BOOTSTRAP_XPC_LOOKUP || id == DARWIN_BOOTSTRAP_XPC_CHECK_IN) && !(uint32_t)args[5]))
            return darwin_bootstrap_rpc(task, darwin, send_address, receive_address, reply, sent, capacity, options);
        if (id == 708 && sent == sizeof(DarwinMachHeader) && capacity >= sizeof(DarwinMachPortReply)) {
            // iOS Simulator launchd_sim bootstrap check-in (MIG 708 -> 808):
            // return a fresh receive right so launchd_sim can register it as its simulator bootstrap port.
            uint32_t sim_port = darwin_receive_port(state, 0, 5, 0);
            if (!sim_port) return DARWIN_KERN_NO_SPACE;
            DarwinMachPortReply response = {
                .header = {.bits = 0x80000000u | (18u << 8),
                           .size = offsetof(DarwinMachPortReply, trailer_type),
                           .local_port = local, .id = 808},
                .descriptors = 1,
                .port = sim_port, .disposition = MACH_MOVE_RECEIVE,
                .trailer_size = 8,
            };
            if (guest_copy_out(memory, receive_address, &response, sizeof(response))) {
                darwin_port_clear(state, darwin_port(state, sim_port));
                return DARWIN_KERN_INVALID_ADDRESS;
            }
            return DARWIN_KERN_SUCCESS;
        }
        if (id == DARWIN_BOOTSTRAP_XPC_SERVICE_INFO && (uint32_t)args[5] <= 1u) {
            if (state->xpc_service_name[0]) {
                unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                darwin_bootstrap_service_info_reply(rmsg, reply->name, reply->sequence,
                                                    state->xpc_service_name);
                return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address,
                                                      capacity, options, rmsg);
            }
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
        }
        if ((id == DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_SERVICES ||
             id == DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_INIT ||
             id == DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_ACTIVATE) &&
            (uint32_t)args[5] <= 1u) {
            unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
            darwin_bootstrap_register_reply(rmsg, reply->name, reply->sequence, 0);
            return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address, capacity, options, rmsg);
        }
        if (id == 0x40000193u /* _xpc_event_publisher_fetch_subscriptions */ && (uint32_t)args[5] <= 1u) {
            unsigned char xpc_body[128];
            DarwinXpcWriter w = {.buf = xpc_body, .cap = sizeof(xpc_body), .pos = 0, .overflow = 0};
            darwin_xpc_write_header(&w);
            size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
            darwin_xpc_write_kv_empty_array(&w, "events");
            darwin_xpc_end_container(&w, root, 1u);
            if (!w.overflow && sizeof(DarwinMachHeader) + w.pos + 52u <= DARWIN_BOOTSTRAP_MESSAGE_MAX) {
                unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                memset(rmsg, 0, sizeof(rmsg));
                DarwinMachHeader hdr = {
                    .bits = 18u << 8,
                    .size = (uint32_t)(sizeof(DarwinMachHeader) + w.pos),
                    .local_port = reply->name,
                    .id = 0x20000000u, /* XPC_REPLY */
                };
                memcpy(rmsg, &hdr, sizeof(hdr));
                memcpy(rmsg + sizeof(hdr), xpc_body, w.pos);
                const uint32_t trailer[13] = {0, 52, reply->sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
                memcpy(rmsg + hdr.size, trailer, sizeof(trailer));
                return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address, capacity, options, rmsg);
            }
        }
        if (id == 0x400002c8u /* _xpc_connection_copy_attrs */) {
            unsigned char xpc_body[128];
            DarwinXpcWriter w = {.buf = xpc_body, .cap = sizeof(xpc_body), .pos = 0, .overflow = 0};
            darwin_xpc_write_header(&w);
            size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
            darwin_xpc_write_key(&w, "attrs");
            size_t attrs = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 0u);
            darwin_xpc_end_container(&w, attrs, 0u);
            darwin_xpc_end_container(&w, root, 1u);
            if (!w.overflow && sizeof(DarwinMachHeader) + w.pos + 52u <= DARWIN_BOOTSTRAP_MESSAGE_MAX) {
                unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                memset(rmsg, 0, sizeof(rmsg));
                DarwinMachHeader hdr = {
                    .bits = 18u << 8,
                    .size = (uint32_t)(sizeof(DarwinMachHeader) + w.pos),
                    .local_port = reply->name,
                    .id = 0x20000000u, /* XPC_REPLY */
                };
                memcpy(rmsg, &hdr, sizeof(hdr));
                memcpy(rmsg + sizeof(hdr), xpc_body, w.pos);
                const uint32_t trailer[13] = {0, 52, reply->sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
                memcpy(rmsg + hdr.size, trailer, sizeof(trailer));
                return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address, capacity, options, rmsg);
            }
        }
        if ((id & 0xf0000000u) == 0x40000000u) {
            if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
                darwin->service_trace_enabled()) {
                unsigned char bmsg[256];
                size_t copy = sent < sizeof(bmsg) ? sent : sizeof(bmsg);
                if (!guest_copy_in(memory, send_address, bmsg, copy)) {
                    char trace[320];
                    int tn = snprintf(trace, sizeof(trace),
                                      "vmia darwin-bootstrap-unknown id=0x%x sent=%u desc=%u",
                                      id, sent, (uint32_t)args[5]);
                    for (size_t i = sizeof(DarwinMachHeader); i < copy && tn > 0 && (size_t)tn + 6 < sizeof(trace); ++i) {
                        unsigned char ch = bmsg[i];
                        if (ch >= 0x20 && ch < 0x7f) trace[tn++] = (char)ch;
                        else if (ch == 0 && (i == sizeof(DarwinMachHeader) || trace[tn - 1] != ' ')) trace[tn++] = ' ';
                    }
                    if (tn > 0 && (size_t)tn + 2 < sizeof(trace)) {
                        trace[tn++] = '\n';
                        darwin->trace_stderr(trace, (size_t)tn);
                    }
                }
            }
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
        }
    }
    if (server && server->kind == DARWIN_PORT_SERVICE && server->send_refs && send_address == receive_address) {
        if (server->service_flags & DARWIN_SERVICE_FLAG_SINK) {
            if ((bits & 255) == MACH_MOVE_SEND && server->send_refs) --server->send_refs;
            if (reply && reply->kind == DARWIN_PORT_RECEIVE) {
                unsigned char rbuf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                size_t rlen = darwin_bootstrap_lookup_reply(rbuf, local, reply->sequence,
                                                            (uint32_t)kernel_getpid(task), 0, 0, 3);
                uint32_t v5 = 0x7870633fu;
                if (rlen >= 28) memcpy(rbuf + sizeof(DarwinMachHeader), &v5, 4);
                if (capacity >= rlen && !guest_copy_out(memory, receive_address, rbuf, rlen)) {
                    ++reply->sequence;
                    return DARWIN_KERN_SUCCESS;
                }
            }
            return MACH_RECEIVE_TIMED_OUT;
        }
        return darwin_service_rpc(task, darwin, server, reply, send_address, sent, capacity, bits, options, id);
    }
    if (server && server->kind == DARWIN_PORT_CONFIGD && server->send_refs)
        return darwin_configd_rpc(task, send_address, receive_address, local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_FSEVENTS && server->send_refs)
        return darwin_fsevents_rpc(task, receive_address, local, id, capacity);
    if (server && server->kind == DARWIN_PORT_DIRHELPER && server->send_refs)
        return darwin_dirhelper_rpc(task, receive_address, local, id, capacity);
    if (server && server->kind == DARWIN_PORT_WINDOWSERVER && server->send_refs) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ws-rpc id=0x%x sent=%u cap=%u\n", id, sent, capacity);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_windowserver_rpc(task, send_address, receive_address, local, id, sent, capacity);
    }
    if (server && server->kind == DARWIN_PORT_CARENDERSERVER && server->send_refs) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ca-rpc id=0x%x sent=%u cap=%u\n", id, sent, capacity);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_carenderserver_rpc(task, send_address, receive_address, local, id, sent, capacity);
    }
    if (vector) return DARWIN_KERN_NOT_SUPPORTED;
    if (server && server->kind == DARWIN_PORT_IOKIT && server->send_refs)
        return darwin_iokit_rpc(task, darwin, server, args[0], local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_TASK_ID_TOKEN && server->send_refs && id == 3458)
        return darwin_task_identity_token_rpc(task, server, args[0], local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_VOUCHER && server->send_refs && id == 5403)
        return darwin_voucher_rpc(memory, args[0], local, sent, capacity);
    if ((id == 3420 || id == 3421) && (destination == DARWIN_TASK_SELF ||
        (server && server->kind == DARWIN_PORT_TASK_NAME && server->send_refs))) {
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int status = darwin_task_policy(task, destination == DARWIN_TASK_SELF ? NULL : server,
                                        args[0], local, sent, capacity, id);
        kernel_lock_narrow(task, held);
        return status;
    }
    if ((id == 3605 || id == 3606) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(DarwinMachStatusReply))
            return DARWIN_KERN_INVALID_ARGUMENT;
        KernelTask *target = NULL;
        for (KernelTask *t = task->process->tasks; t; t = t->next_task) {
            if (t->exiting) continue;
            uint32_t tport = kernel_darwin_thread(t)->self_port ? kernel_darwin_thread(t)->self_port : DARWIN_THREAD_SELF;
            if (tport == destination) { target = t; break; }
        }
        int32_t rc = DARWIN_KERN_INVALID_ARGUMENT;
        if (target) {
            if (id == 3605) { // thread_suspend
                ++kernel_darwin_thread(target)->suspend_count;
                rc = DARWIN_KERN_SUCCESS;
                if (target == task && darwin && darwin->unlock_before_wait && darwin->lock_after_wait) {
                    KernelThreadBlocker blocker;
                    kernel_blocker_init(&blocker);
                    kernel_darwin_thread(task)->suspend_blocker = &blocker;
                    // A signal does not resume the thread. A freeze restarts the call after the thaw.
                    int restart = 0;
                    while (kernel_darwin_thread(task)->suspend_count > 0 && !__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                        restart = atomic_load_explicit(&task->process->freezing, memory_order_acquire) != 0;
                        if (restart) break;
                        kernel_blocker_reset(&blocker);
                        kernel_darwin_wait_unlock(task, darwin);
                        (void)kernel_blocker_wait_control(&blocker, -1);
                        kernel_darwin_wait_lock(task, darwin);
                    }
                    kernel_darwin_thread(task)->suspend_blocker = NULL;
                    kernel_blocker_destroy(&blocker);
                    if (restart) {
                        --kernel_darwin_thread(task)->suspend_count;
                        return -LINUX_ERESTARTNOINTR;
                    }
                }
            } else { // thread_resume
                if (!kernel_darwin_thread(target)->suspend_count) {
                    rc = DARWIN_KERN_FAILURE;
                } else {
                    --kernel_darwin_thread(target)->suspend_count;
                    if (!kernel_darwin_thread(target)->suspend_count && kernel_darwin_thread(target)->suspend_blocker)
                        kernel_blocker_signal((KernelThreadBlocker *)kernel_darwin_thread(target)->suspend_blocker, 0);
                    rc = DARWIN_KERN_SUCCESS;
                }
            }
        }
        DarwinMachStatusReply reply = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = id + 100},
            .ndr = {[4] = 1},
            .result = rc,
            .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 3613 || id == 3614 || id == 3615 || id == 3617 || id == 3618) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        if (id == 3613) return darwin_exception_ports_set(memory, args[0], local, capacity, id);
        if (id == 3614 || id == 3615) return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int status = darwin_thread_policy(task, args[0], local, sent, capacity, id);
        kernel_lock_narrow(task, held);
        return status;
    }
    if (server && server->kind == DARWIN_PORT_TASK_NAME && server->send_refs) {
        if (id == 3206) {
            if (sent != sizeof(DarwinMachHeader) + 12 || capacity < sizeof(DarwinMachStatusReply))
                return DARWIN_KERN_INVALID_ARGUMENT;
            const DarwinMachStatusReply reply_msg = {
                .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 3306},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_TASK, .trailer_size = 8,
            };
            return guest_copy_out(memory, args[0], &reply_msg, sizeof(reply_msg))
                       ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        }
        if (id == 3405) return darwin_task_info(task, server, args[0], local, sent, capacity);
        if (id == 3457 || id == 3458)
            return darwin_task_identity_token_rpc(task, server, args[0], local, id, sent, capacity);
        if (id == 4811)
            return darwin_remote_map_rpc(task, darwin, server, send_address, receive_address, local, sent, capacity);
        if (darwin && darwin->diag_log)
            darwin->diag_log("task_name_unsupported_mig", id, server->watch_pid, sent);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination == DARWIN_TASK_SELF && id == 3206) {
        struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            uint32_t name;
        } req;
        if (sent != sizeof(req) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
        if (guest_copy_in(memory, args[0], &req, sizeof(req))) return DARWIN_KERN_INVALID_ADDRESS;
        const DarwinMachStatusReply reply_msg = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = 3306},
            .ndr = {[4] = 1}, .result = darwin_port_deallocate_name(task, darwin, DARWIN_TASK_SELF, req.name),
            .trailer_size = 8,
        };
        return guest_copy_out(memory, args[0], &reply_msg, sizeof(reply_msg))
                   ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (destination == DARWIN_TASK_SELF && id == 3207)
        return darwin_port_get_refs(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3209)
        return darwin_port_peek(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3215)
        return darwin_port_extract_right(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3218)
        return darwin_port_set_attributes(task, darwin, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3228)
        return darwin_port_context_reply(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3229)
        return darwin_port_set_context(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3240)
        return darwin_port_is_connection_for_service(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3242)
        return darwin_port_assert_guard(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3402)
        return darwin_task_threads(task, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3403)
        return darwin_register_ports(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3404)
        return darwin_lookup_registered_ports(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3405)
        return darwin_task_info(task, NULL, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3409)
        return darwin_task_special_port(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3410)
        return darwin_set_special_port(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3413)
        return darwin_exception_ports_set(memory, args[0], local, capacity, id);
    if (destination == DARWIN_TASK_SELF && (id == 3414 || id == 3415))
        return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
    if (destination == DARWIN_TASK_SELF && id == 3418)
        return darwin_semaphore_create(task, memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3419)
        return darwin_semaphore_destroy(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 3457 || id == 3458))
        return darwin_task_identity_token_rpc(task, NULL, args[0], local, id, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4811)
        return darwin_memory_entry_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4813)
        return darwin_remap_rpc(task, darwin, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4817)
        return darwin_make_entry_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 4801 || id == 4802 || id == 4803 || id == 4807 ||
                                            id == 4808 || id == 4809 || id == 4810 || id == 4812 ||
                                            id == 4815 || id == 4816 || id == 4818 || id == 4820 ||
                                            id == 4822 || id == 4823 || id == 4826 || id == 4828))
        return darwin_mach_vm_rpc(task, send_address, receive_address, local, id, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 8000 || id == 8001))
        return darwin_restartable_rpc(task, darwin, args[0], local, id, sent, capacity);
    if (destination == DARWIN_HOST_SELF && state->host_refs) {
        if (id == DARWIN_IO_MAIN_PORT) return darwin_iokit_rpc(task, darwin, NULL, args[0], local, id, sent, capacity);
        if (id == 200) return darwin_host_info_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
        if (id == 204)
            return darwin_host_processor_info_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
        if (id == 217)
            return darwin_calendar_rpc(task, send_address, receive_address, local, sent, capacity);
        if (id == 216 || id == 219)
            return darwin_host_statistics_rpc(memory, darwin, send_address, receive_address, local, sent, capacity, (int32_t)id);
        if (id == 202) { // host_page_size
            struct {
                DarwinMachHeader header;
                uint8_t ndr[8];
                int32_t ret;
                uint32_t page_size;
                uint32_t trailer_type, trailer_size;
            } reply = {
                .header = {.bits = 18u << 8, .size = 40, .local_port = local, .id = 302},
                .ndr = {[4] = 1}, .page_size = (uint32_t)memory->page_size, .trailer_size = 8,
            };
            if (capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
            return guest_copy_out(memory, args[0], &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        if (id == 206) return darwin_host_clock_rpc(memory, state, args[0], local, sent, capacity);
        if (id == 212) return darwin_host_special_port(task, args[0], local, sent, capacity);
        if (id == 225) { // host_set_atm_diagnostic_flag
            if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
            const DarwinMachStatusReply reply = {
                .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 325},
                .ndr = {[4] = 1}, .trailer_size = 8,
            };
            return guest_copy_out(memory, args[0], &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        if (id == 412) return darwin_host_special_port(task, args[0], local, sent, capacity);
        if (id == 413) return darwin_set_host_special_port(task, args[0], local, sent, capacity);
        if (id == 414) return darwin_exception_ports_set(memory, args[0], local, capacity, id);
        if (id == 415 || id == 416) return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination >= DARWIN_SYSTEM_CLOCK && destination <= DARWIN_CALENDAR_CLOCK &&
        state->clock_refs[destination - DARWIN_SYSTEM_CLOCK]) {
        if (id == 1000) return darwin_clock_time_rpc(memory, args[0], destination, local, sent, capacity);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
}

int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size) {
    if (!size) return 0;
    GuestSyscall call = {.number = 215, .args = {start, size}};
    return kernel_darwin_linux_syscall(task, &call).value;
}

int darwin_iokit_port_mod_refs(KernelTask *task, const DarwinHost *darwin,
                                     const uint64_t args[6]) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const DarwinPort *port = darwin_port(state, (uint32_t)args[1]);
    if (args[0] == DARWIN_TASK_SELF && !args[2] && port && port->send_refs &&
        port->kind == DARWIN_PORT_IOKIT && port->iokit_object == IO_SURFACE_CLIENT &&
        (int32_t)args[3] == -(int32_t)port->send_refs &&
        kernel_darwin_surface_drop(task, port->name, 0)) return DARWIN_KERN_FAILURE;
    return darwin_port_mod_refs(state, darwin, args);
}


// __ulock_wait, __ulock_wake and __ulock_wait2, over the process's private futexes (core/event/futex.h):
// every waiter, with a timeout or without, waits on the word's one queue, where one wake finds it.
int64_t darwin_ulock(KernelTask *task, int64_t number, const uint64_t args[8]) {
    enum { COMPARE_AND_WAIT = 1, UNFAIR_LOCK = 2, WAKE_ALL = 0x100, WAKE_THREAD = 0x200 };
    const int64_t second = 1000000000;
    const unsigned operation = (uint32_t)args[0], opcode = operation & 255u;
    const uint64_t address = args[1];
    if (opcode != COMPARE_AND_WAIT && opcode != UNFAIR_LOCK) return -LINUX_EOPNOTSUPP;
    if (number == 516) {
        // ulock_wait always returns 0 (no remaining-waiter count), so waking only one waiter of an
        // unfair lock can strand the others without the contended bit.
        const int all = opcode == UNFAIR_LOCK || (operation & (WAKE_ALL | WAKE_THREAD));
        const GuestSyscall wake = {.number = 98, .args = {address, KERNEL_FUTEX_WAKE | KERNEL_FUTEX_PRIVATE_FLAG,
                                                          all ? INT32_MAX : 1}};
        int64_t woken = kernel_darwin_linux_syscall(task, &wake).value;
        return woken < 0 ? woken : woken ? 0 : -LINUX_ENOENT;
    }
    const HostTask *tasks = task->process->host ? task->process->host->task : NULL;
    if (!tasks || !tasks->futex_wait_until) return -LINUX_EOPNOTSUPP;
    const uint32_t expected = (uint32_t)args[2];
    int64_t until = INT64_MAX;
    if (args[3]) {
        uint64_t timeout = number == 515 ? (uint64_t)(uint32_t)args[3] * 1000 : args[3];
        int64_t now = kernel_clock_monotonic_ns();
        if (timeout < (uint64_t)(INT64_MAX - now)) until = now + (int64_t)timeout;
    }
    for (;;) {
        int64_t end = until;
        if (opcode == UNFAIR_LOCK) {
            int error = darwin_ulock_owner_error(task, address, expected);
            if (error) return error;
            // A dead owner makes no ulock_wake: an untimed waiter that already slept when its owner's
            // thread ended looks again now and then.
            if (!args[3]) end = kernel_clock_monotonic_ns() + second;
        }
        const KernelTimespec deadline = {.sec = end / second, .nsec = end % second};
        int64_t result = tasks->futex_wait_until(task, address, expected, end == INT64_MAX ? NULL : &deadline);
        if (result == -LINUX_ETIMEDOUT && !args[3]) continue;
        return result == -LINUX_EAGAIN ? 0 : result;
    }
}

int darwin_mach_vm(KernelTask *task, int64_t number, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    const uint64_t mask = memory->page_size - 1;
    GuestSyscall call = {0};
    if (number == -10 || number == -15) { // mach_vm_allocate and anonymous mach_vm_map
        uint32_t flags = (uint32_t)args[number == -10 ? 3 : 4] & ~(uint32_t)DARWIN_VM_ALIAS_MASK;
        uint64_t protection = number == -10 ? DARWIN_PROT_DEFAULT : args[5];
        uint64_t alignment_mask = number == -10 || args[3] < mask ? mask : args[3];
        uint64_t address;
        if ((protection & ~(uint64_t)DARWIN_PROT_ALL) || !args[2] || args[2] > INT64_MAX - mask ||
            alignment_mask > INT64_MAX || ((alignment_mask + 1) & alignment_mask))
            return DARWIN_KERN_INVALID_ARGUMENT;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int addr_bad = guest_copy_in(memory, args[1], &address, sizeof(address)) ||
                       guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(address), GUEST_WRITE) != sizeof(address);
        kernel_lock_release(task);
        if (addr_bad)
            return DARWIN_KERN_INVALID_ADDRESS;
        const uint64_t length = (args[2] + mask) & ~mask;
        const uint32_t allowed_flags = DARWIN_VM_FLAGS_RANDOM_ADDR | DARWIN_VM_FLAGS_PURGABLE |
                                       DARWIN_VM_FLAGS_MTE | 0x10u | 0x20u | 0x40u | 0x80u;
        if (number == -15 && (flags & ~allowed_flags) == DARWIN_VM_FLAGS_OVERWRITE) {
            // A fixed request can replace an existing anonymous guest mapping. Never pass a
            // fixed host address through for a range the guest has not already mapped.
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int anon_ok = !(address & alignment_mask) &&
                          guest_memory_prefix(memory, (GuestAddress){address}, length, GUEST_ANONYMOUS) == length &&
                          !(address < args[1] + sizeof(address) && args[1] < address + length);
            kernel_lock_release(task);
            if (!anon_ok)
                return DARWIN_KERN_INVALID_ADDRESS;
            call = (GuestSyscall){.number = 222, .args = {address, length, protection,
                                  2 | DARWIN_MAP_FIXED | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
            return mapped < 0 ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
        }
        if (!(flags & ~allowed_flags)) {
            // VM_FLAGS_FIXED (0): the address, truncated to a page, and only where nothing is mapped.
            call = (GuestSyscall){.number = 222,
                                  .args = {address & ~alignment_mask, length, protection,
                                           2 | LINUX_MAP_ANONYMOUS | LINUX_MAP_FIXED_NOREPLACE, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
            return mapped < 0 ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
        }
        if ((flags & ~allowed_flags) != DARWIN_VM_FLAGS_ANYWHERE)
            return DARWIN_KERN_NOT_SUPPORTED;
        const uint64_t padding = alignment_mask - mask;
        if (length > INT64_MAX - padding) return DARWIN_KERN_NO_SPACE;
        const uint64_t reservation = length + padding;
        uint64_t hint = flags & DARWIN_VM_FLAGS_RANDOM_ADDR ? 0 : address & ~alignment_mask;
        call = (GuestSyscall){.number = 222,
                              .args = {hint, reservation, protection, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        const uint64_t start = (uint64_t)mapped;
        address = (start + alignment_mask) & ~alignment_mask;
        const uint64_t before = address - start, after = padding - before;
        if (darwin_mach_unmap(task, start, before)) {
            darwin_mach_unmap(task, start, reservation);
            return DARWIN_KERN_NO_SPACE;
        }
        if (darwin_mach_unmap(task, address + length, after)) {
            darwin_mach_unmap(task, address, length + after);
            return DARWIN_KERN_NO_SPACE;
        }
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int out_bad = guest_copy_out(memory, args[1], &address, sizeof(address));
        kernel_lock_release(task);
        if (!out_bad) return DARWIN_KERN_SUCCESS;
        darwin_mach_unmap(task, address, length);
        return DARWIN_KERN_INVALID_ADDRESS;
    }

    if (number == -14) {
        if ((args[3] & ~UINT64_C(1)) || (args[4] & ~(uint64_t)(DARWIN_PROT_ALL | 0x10u)))
            return DARWIN_KERN_NOT_SUPPORTED;
        if (args[3]) return DARWIN_KERN_SUCCESS; // set_maximum
    }
    if (!args[2]) return DARWIN_KERN_SUCCESS;
    uint64_t prefix = args[1] & mask;
    if (args[2] > UINT64_MAX - prefix) return DARWIN_KERN_INVALID_ADDRESS;
    call = (GuestSyscall){.number = number == -12 ? 215 : 226,
                          .args = {args[1] - prefix, args[2] + prefix, args[4] & DARWIN_PROT_ALL}};
    int64_t result = kernel_darwin_linux_syscall(task, &call).value;
    if (result == 0) return DARWIN_KERN_SUCCESS;
    return result == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
}


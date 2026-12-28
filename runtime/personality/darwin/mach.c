// Darwin Mach ports, channel IPC transport, local messaging, semaphores/timers, and Mach VM/Task RPCs.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/mach.h"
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

void darwin_deliver_no_senders(KernelTask *task, const DarwinHost *darwin,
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

void darwin_deliver_send_possible(KernelTask *task, const DarwinHost *darwin, DarwinPort *port) {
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
void darwin_watch_writable(KernelTask *task, DarwinAbiState *state, int enable) {
    Instance *inst = task->process->instance;
    if (!inst || !inst->wake || !inst->events || state->channel_writable_armed == enable) return;
    if (enable) kernel_wake_arm(inst->wake, &inst->events->channel_writable);
    else kernel_wake_disarm(inst->wake, &inst->events->channel_writable);
    state->channel_writable_armed = enable;
}

void darwin_sync_channel_notify_arm(KernelTask *task, DarwinAbiState *state) {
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

void darwin_deliver_dead_name(KernelTask *task, const DarwinHost *darwin, DarwinPort *port) {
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

int64_t darwin_mach_check_timers(KernelTask *task, const DarwinHost *darwin,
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

int darwin_semaphore_create(KernelTask *task, const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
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

int darwin_calendar_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address,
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

int darwin_host_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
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
int darwin_host_processor_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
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
int darwin_host_statistics_rpc(const GuestMemory *memory, const DarwinHost *darwin,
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

int darwin_host_clock_rpc(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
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

uint32_t darwin_host_port_channel(const KernelTask *task, unsigned which) {
    const Instance *instance = task->process->instance;
    return instance && kernel_darwin_shared(instance) ? atomic_load(&kernel_darwin_shared(instance)->host_ports.channels[which]) : 0;
}

int darwin_host_special_port(KernelTask *task, uint64_t address,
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

int darwin_exception_ports_get(const GuestMemory *memory, uint64_t address,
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

int darwin_exception_ports_set(const GuestMemory *memory, uint64_t address,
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

int darwin_voucher_rpc(const GuestMemory *memory, uint64_t address,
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
int darwin_register_ports(KernelTask *task, uint64_t address,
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

int darwin_lookup_registered_ports(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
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

int darwin_task_identity_token_rpc(KernelTask *task, const DarwinPort *server, uint64_t address,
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

int darwin_task_special_port(KernelTask *task, uint64_t address,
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

int darwin_set_host_special_port(KernelTask *task, uint64_t address,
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

int darwin_set_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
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

int darwin_task_info(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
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


int darwin_task_policy(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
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

int darwin_thread_policy(KernelTask *task, uint64_t address, uint32_t local,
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


// The region that holds addr, or the next one above it. The mappings the kernel owns (the
// commpage) are not in the task's map.
static int darwin_vm_region_find(const GuestMemory *memory, uint64_t addr, GuestRegion *out) {
    while (mm_region_at_or_after(memory, addr, out)) {
        if (!(out->permissions & GUEST_PERMANENT)) return 1;
        addr = out->start.value + out->size;
    }
    return 0;
}

int darwin_mach_vm_rpc(KernelTask *task, uint64_t send_address,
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

int darwin_task_threads(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity) {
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
                            size_t xpc_off = (id == DARWIN_BOOTSTRAP_XPC_LOOKUP) ? sizeof(DarwinMachHeader) : 40u;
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

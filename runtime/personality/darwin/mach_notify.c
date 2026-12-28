// Port notifications: no senders, dead name and send possible. Their requests, their delivery, and the
// arming of the channels' notices that they need (DarwinAbiState.channel_writable_armed).

#include "personality/darwin/mach.h"
#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/task/task.h"

#include <assert.h>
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

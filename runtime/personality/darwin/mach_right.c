// What a guest does to the rights it holds: the mach_port traps and mach_port.defs requests that make,
// count, move, guard, inspect and destroy rights and port sets. The names themselves are mach_port.c's.

#include "personality/darwin/mach.h"
#include "personality/darwin/surface.h"
#include "personality/darwin/shared.h"
#include "personality/darwin/workqueue.h"
#include "core/event/waiter.h"
#include "core/instance/instance.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

int darwin_receive_port_create(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                       uint32_t options, uint32_t limit, uint64_t guard, int kind) {
    uint32_t name = darwin_receive_port(state, options, limit, guard);
    if (!name) return DARWIN_KERN_NO_SPACE;
    if (guest_copy_out(memory, address, &name, sizeof(name))) {
        darwin_port_clear(state, darwin_port(state, name));
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    if (kind != DARWIN_PORT_RECEIVE) darwin_port_set_kind(state, darwin_port(state, name), kind);
    return DARWIN_KERN_SUCCESS;
}

int darwin_manages_service_ports(KernelTask *task) {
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
    if (port->messages) {
        darwin_kevent_wake_machport(state, port);
        kernel_darwin_workqueue_mach_mark_pending(state, set->name);
    }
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

int darwin_port_get_refs(KernelTask *task, uint64_t address, uint32_t local,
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

int darwin_port_peek(KernelTask *task, uint64_t address, uint32_t local,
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

int darwin_port_extract_right(KernelTask *task, uint64_t address, uint32_t local,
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

int darwin_port_context_reply(KernelTask *task, uint64_t address, uint32_t local,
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

int darwin_port_set_context(KernelTask *task, uint64_t address, uint32_t local,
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

int darwin_port_set_attributes(KernelTask *task, const DarwinHost *darwin,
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

int darwin_port_is_connection_for_service(const GuestMemory *memory, DarwinAbiState *state,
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

int darwin_port_assert_guard(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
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

// The requests on task and thread ports (task.defs, thread_act.defs): information, policies, threads,
// vouchers, exception ports, and the special and registered ports the process's state holds.

#include "personality/darwin/mach.h"
#include "core/event/kernel_lock.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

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

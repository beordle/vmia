// The host port's requests (mach_host.defs): what the machine is and has done, its clocks and calendar
// notifications, and its special ports. The special ports and the calendar's watches are the instance's
// (KernelDarwinHostPorts, shared.h).

#include "personality/darwin/mach.h"
#include "personality/darwin/shared.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <assert.h>
#include <string.h>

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

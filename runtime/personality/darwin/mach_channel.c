// Messages between processes: a port's rights and memory translated to and from the instance's channels
// (core/instance/channel.h), and the poll that moves what arrived on them into the ports' queues.

#include "personality/darwin/mach.h"
#include "personality/darwin/windowserver.h"
#include "core/linux_errno.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int darwin_mach_descriptor_count(const void *body, size_t size, uint32_t *count);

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
// Bit 62 marks an inline OOL payload appended after the message body inside the channel
// slot (avoiding host_memory_create/map/broker IPC for small OOL payloads).
static const uint64_t DARWIN_OOL_PACKED_BIT = UINT64_C(1) << 63;
static const uint64_t DARWIN_OOL_INLINE_BIT = UINT64_C(1) << 62;
static const uint64_t DARWIN_OOL_OFFSET_MASK = (UINT64_C(1) << 48) - 1u;
enum { DARWIN_OOL_INLINE_MAX = 32 * 1024 };

void darwin_mach_release_objects(DarwinAbiState *state, const KernelChannelObjects *objects) {
    if (!objects->count) return;
    assert(state->channels); // objects arrive only through the channels, set before the first one
    for (uint32_t i = 0; i < objects->count; ++i)
        kernel_object_receipt_drop(state->channels->objects, objects->ids[i]);
    kernel_instance_reap_backings(state->memory_instance);
}

void darwin_mach_send_once_notify_channel(KernelChannels *channels, uint32_t channel) {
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

void darwin_mach_discard_moves(DarwinAbiState *state, uint32_t carrier, const void *body, size_t length) {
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

int darwin_mach_drain_channel_send_once(DarwinAbiState *state, uint32_t channel) {
    if (!state->channels || !channel || !kernel_channel_ready(state->channels, channel)) return 0;
    unsigned char *buffer = malloc(KERNEL_CHANNEL_PAYLOAD);
    if (!buffer) return 0;
    int dropped_objects = 0;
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
                            if (hdr.count) dropped_objects = 1;
                        }
                        host_memory_unmap(view, key.key[1]);
                    }
                    host_memory_close(handle);
                }
            }
        }
        if (objects.count) dropped_objects = 1;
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
    return dropped_objects;
}

static int darwin_mach_descriptor_count(const void *body, size_t size, uint32_t *count) {
    if (size < sizeof(*count)) return 0;
    memcpy(count, body, sizeof(*count));
    return *count <= MACH_DESCRIPTORS_MAX &&
           sizeof(*count) + (size_t)(*count) * sizeof(DarwinMachPortDescriptor) <= size;
}

int darwin_mach_copyout_channel(KernelTask *task, const DarwinHost *darwin, uint32_t carrier, DarwinMachPacket *packet,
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
                if (ool.address & DARWIN_OOL_INLINE_BIT) {
                    uint64_t off = ool.address & DARWIN_OOL_OFFSET_MASK;
                    if (off > packet->ool_inline_size || ool.size > packet->ool_inline_size - off) {
                        result = MACH_RECEIVE_INVALID_DATA;
                        break;
                    }
                    const uint64_t page = task->process->memory->page_size;
                    uint64_t map_size = ((uint64_t)ool.size + page - 1u) & ~(page - 1u);
                    GuestSyscall map = {.number = 222, .args = {0, map_size, DARWIN_PROT_DEFAULT,
                                                                2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
                    int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
                    if (mapped < 0) {
                        result = DARWIN_KERN_NO_SPACE;
                        break;
                    }
                    if (guest_copy_out(task->process->memory, (uint64_t)mapped,
                                       packet->body + packet->ool_inline_offset + off, ool.size)) {
                        darwin_mach_unmap(task, (uint64_t)mapped, map_size);
                        result = MACH_RECEIVE_INVALID_DATA;
                        break;
                    }
                    ool.address = (uint64_t)mapped;
                    ool.deallocate = 1;
                    ool.copy = 0;
                    memcpy(at, &ool, sizeof(ool));
                    offset += sizeof(ool);
                    continue;
                }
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
    size_t ool_inline_size = 0;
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
        size_t avail = length - sizeof(envelope);
        if (envelope.header.size < sizeof(DarwinMachHeader) ||
            (size_t)envelope.header.size - sizeof(DarwinMachHeader) > avail) {
            if (envelope.header.bits & 0x80000000u)
                darwin_mach_discard_moves(state, port->channel, inline_body, avail);
            if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, envelope.reply_channel);
            darwin_mach_release_objects(state, objects);
            return 0;
        }
        body = (size_t)envelope.header.size - sizeof(DarwinMachHeader);
        ool_inline_size = avail - body;
        if (ool_inline_size && !(envelope.header.bits & 0x80000000u)) {
            if (envelope.reply_channel && (envelope.header.bits & 255u) == MACH_MOVE_SEND)
                kernel_channel_sender_drop(state->channels, envelope.reply_channel);
            darwin_mach_release_objects(state, objects);
            return 0;
        }
    }
    size_t padded_body = (body + 3) & ~(size_t)3;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, padded_body + ool_inline_size);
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
    if (ool_inline_size) {
        memcpy(packet->body + padded_body, inline_body + body, ool_inline_size);
        packet->ool_inline_offset = (uint32_t)padded_body;
        packet->ool_inline_size = (uint32_t)ool_inline_size;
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
    if (state->windowserver.event_port)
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
    size_t capacity = KERNEL_CHANNEL_PAYLOAD;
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
                            if (length > 0 && darwin && darwin->trace_stderr) {
                                char dbuf[128];
                                int dn = snprintf(dbuf, sizeof(dbuf), "vmia mach-short-pkt pid=%d ch=%u len=%lld\n",
                                                  (int)self_pid, port->channel, (long long)length);
                                if (dn > 0) darwin->trace_stderr(dbuf, (size_t)dn);
                            }
                            darwin_mach_release_objects(state, &objects);
                            if (length == -LINUX_EINVAL) kernel_instance_reap_backings(state->memory_instance);
                            break;
                        }
                        int dec = darwin_mach_decode_channel_packet(task, darwin, state, port, message,
                                                                    (size_t)length, &objects, sequence);
                        if (dec <= 0 && darwin && darwin->trace_stderr) {
                            DarwinMachEnvelope denv;
                            memcpy(&denv, message, sizeof(denv));
                            char dbuf[160];
                            int dn = snprintf(dbuf, sizeof(dbuf),
                                              "vmia mach-drop-pkt pid=%d port=0x%x ch=%u dec=%d id=%d sz=%u len=%zu\n",
                                              (int)self_pid, saved_name, saved_channel, dec,
                                              denv.header.id, denv.header.size, (size_t)length);
                            if (dn > 0) darwin->trace_stderr(dbuf, (size_t)dn);
                        }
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
                    if (length > 0 && darwin && darwin->trace_stderr) {
                        char dbuf[128];
                        int dn = snprintf(dbuf, sizeof(dbuf), "vmia mach-short-pkt pid=%d ch=%u len=%lld\n",
                                          (int)self_pid, port->channel, (long long)length);
                        if (dn > 0) darwin->trace_stderr(dbuf, (size_t)dn);
                    }
                    darwin_mach_release_objects(state, &objects);
                    if (length == -LINUX_EINVAL) kernel_instance_reap_backings(state->memory_instance);
                    break;
                }
                int dec = darwin_mach_decode_channel_packet(task, darwin, state, port, message,
                                                            (size_t)length, &objects, sequence);
                if (dec <= 0 && darwin && darwin->trace_stderr) {
                    DarwinMachEnvelope denv;
                    memcpy(&denv, message, sizeof(denv));
                    char dbuf[160];
                    int dn = snprintf(dbuf, sizeof(dbuf),
                                      "vmia mach-drop-pkt pid=%d port=0x%x ch=%u dec=%d id=%d sz=%u len=%zu\n",
                                      (int)self_pid, saved_name, saved_channel, dec,
                                      denv.header.id, denv.header.size, (size_t)length);
                    if (dn > 0) darwin->trace_stderr(dbuf, (size_t)dn);
                }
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
            if (port->name == saved_name && port->channel == saved_channel && port->channel_owner == self_pid &&
                port->message_count >= limit && kernel_channel_may_receive(state->channels, port->channel))
                kernel_channels_pid_ready_set(state->channels, self_pid, saved_cidx);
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
    unsigned char *ool_inline_buf;
    uint32_t ool_inline_len;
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
    free(m->ool_inline_buf);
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

    // Pre-scan non-empty OOL descriptors: small total payloads are inlined directly
    // into the channel slot tail (zero host_memory_create/map/broker IPC); larger
    // payloads are coalesced into a single page-aligned shared-memory arena.
    uint64_t total_ool_bytes = 0;
    uint64_t raw_ool_bytes = 0;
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
                    raw_ool_bytes += ool.size;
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
    int ool_inlined = 0;
    uint32_t arena_obj_idx = 0;
    if (ool_descs) {
        if (raw_ool_bytes <= DARWIN_OOL_INLINE_MAX && length <= MACH_INLINE_MAX &&
            sizeof(DarwinMachEnvelope) + length + raw_ool_bytes <= KERNEL_CHANNEL_PAYLOAD) {
            unsigned char *ibuf = malloc((size_t)raw_ool_bytes);
            if (!ibuf) return DARWIN_KERN_NO_SPACE;
            size_t copy_off = sizeof(count);
            uint64_t raw_off = 0;
            for (uint32_t i = 0; i < count; ++i) {
                const unsigned char *at = (const unsigned char *)body + copy_off;
                uint8_t dtype = at[11];
                if (dtype == 1 || dtype == 3) {
                    DarwinMachOolDescriptor ool;
                    memcpy(&ool, at, sizeof(ool));
                    if (ool.size) {
                        if (guest_copy_in(memory, ool.address, ibuf + raw_off, ool.size)) {
                            free(ibuf);
                            return MACH_SEND_INVALID_DATA;
                        }
                        raw_off += ool.size;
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
            moves->ool_inline_buf = ibuf;
            moves->ool_inline_len = (uint32_t)raw_ool_bytes;
            ool_inlined = 1;
        } else {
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
                if (ool_inlined) {
                    ool.address = DARWIN_OOL_INLINE_BIT | arena_off;
                    arena_off += ool.size;
                } else {
                    ool.address = DARWIN_OOL_PACKED_BIT | ((uint64_t)arena_obj_idx << 48) | arena_off;
                    arena_off += ((uint64_t)ool.size + page - 1u) & ~(page - 1u);
                }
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
                          port->kind != DARWIN_PORT_SEMAPHORE && !darwin_object_port(port)))
                return MACH_SEND_INVALID_RIGHT;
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
                if (!port->send_once_refs || port->kind == DARWIN_PORT_SEMAPHORE || darwin_object_port(port) ||
                    moves->send_onces >= moves->cap)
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
            if (port->kind == DARWIN_PORT_SEMAPHORE && !kernel_object_valid(port->object)) {
                int perr = darwin_semaphore_promote_shared(task, state, port);
                if (perr) return perr;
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
    KernelChannelPart parts[3];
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
        size_t pcount = 2;
        if (packet->ool_inline_size) {
            queued->parts[2] = (KernelChannelPart){packet->body + packet->ool_inline_offset, packet->ool_inline_size};
            pcount = 3;
        }
        *messages = (KernelChannelMessage){.parts = queued->parts, .count = pcount, .objects = &packet->objects};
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

int darwin_mach_send_channel(KernelTask *task, const DarwinHost *darwin,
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
    KernelChannelPart parts[3];
    size_t part_count = 0;
    parts[part_count++] = (KernelChannelPart){&envelope, sizeof(envelope)};
    if (inline_length) parts[part_count++] = (KernelChannelPart){body, inline_length};
    if (moves.ool_inline_len) parts[part_count++] = (KernelChannelPart){moves.ool_inline_buf, moves.ool_inline_len};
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

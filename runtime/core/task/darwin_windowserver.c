// Built-in host-independent virtual WindowServer (com.apple.windowserver.active)
// and CARenderServer (com.apple.CARenderServer) in pure core/.
// Used automatically when no macOS host graphics bridge is active (Linux, Win32,
// Wasm, and macOS --debug darwin-portable).

#include "core/task/darwin_windowserver.h"
#include "abi/darwin/wire.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/darwin_internal.h"
#include "core/task/task.h"

#include <stdint.h>
#include <string.h>

enum {
    WS_MIG_CONNECT = 0x7152,           // 29010 -> 29110
    WS_MIG_SESSION = 0x7148,           // 29000 -> 29100
    WS_MIG_DISPLAY_SHMEM = 0x7d06,     // 32006 -> 32106
    WS_MIG_GLOBAL_SHMEM = 0x84d6,      // 34006 -> 34106
    WS_MIG_DISPLAY_LIST = 0x84d3,      // 34003 -> 34103
    WS_VIRTUAL_DISPLAY_GEN = 1,
    WS_VIRTUAL_CID = 0x258,
    MACH_PORT_SEND_DISP = 17,          // MACH_MSG_TYPE_PORT_SEND
};

static uint32_t ws_alloc_port(DarwinAbiState *state, uint8_t kind) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    port->kind = kind;
    port->send_refs = 1;
    return name;
}

uint32_t darwin_windowserver_port(DarwinAbiState *state) {
    return ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
}

uint32_t darwin_carenderserver_port(DarwinAbiState *state) {
    return ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
}

static uint32_t ws_alloc_shmem_port(KernelTask *task, uint64_t size) {
    Instance *instance = task->process->instance;
    if (!instance) return 0;
    int64_t handle = -1;
    if (host_memory_create(size, &handle)) return 0;
    void *view = host_memory_map(handle, size);
    int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
    if (view) host_memory_unmap(view, size);
    KernelObjectKey key = {0};
    KernelObjectId object = {0};
    if (!error)
        error = kernel_instance_register_darwin_backing(
            instance, KERNEL_OBJECT_DARWIN_MEMORY, handle, size, &key, &object);
    host_memory_close(handle);
    if (error) return 0;
    uint32_t name = darwin_receive_port(&task->process->darwin, 0, 0, 0);
    DarwinPort *port = darwin_port(&task->process->darwin, name);
    if (!port) return 0;
    port->kind = DARWIN_PORT_MEMORY_ENTRY;
    port->send_refs = 1;
    port->object = object;
    return name;
}

static void put_ndr(unsigned char dst[8]) {
    static const unsigned char kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy(dst, kNdr, 8);
}

int darwin_windowserver_rpc(KernelTask *task, uint64_t send_address,
                            uint64_t receive_address, uint32_t local, uint32_t id,
                            uint32_t sent, uint32_t capacity) {
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    unsigned char reply[128];
    memset(reply, 0, sizeof(reply));
    size_t msg_size = 0;

    if (id == WS_MIG_CONNECT) {
        // Returns 1 port descriptor (server/connection port).
        uint32_t conn_port = ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
        if (!conn_port) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {
            .name = conn_port,
            .disposition = MACH_PORT_SEND_DISP,
            .type = 0,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        msg_size = 40;
    } else if (id == WS_MIG_SESSION) {
        // Returns 1 port descriptor (session port) + NDR + cid + pad + flag(1).
        uint32_t sess_port = ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
        if (!sess_port) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 60,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {
            .name = sess_port,
            .disposition = MACH_PORT_SEND_DISP,
            .type = 0,
        };
        uint32_t cid = WS_VIRTUAL_CID;
        uint32_t zero = 0;
        uint32_t active = 1;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        put_ndr(reply + 40);
        memcpy(reply + 48, &cid, sizeof(cid));
        memcpy(reply + 52, &zero, sizeof(zero));
        memcpy(reply + 56, &active, sizeof(active));
        msg_size = 60;
    } else if (id == WS_MIG_DISPLAY_SHMEM || id == WS_MIG_GLOBAL_SHMEM) {
        // Returns 2 (display shmem) or 3 (global shmem) memory-entry port descriptors.
        uint32_t desc_count = (id == WS_MIG_DISPLAY_SHMEM) ? 2u : 3u;
        msg_size = 28u + desc_count * sizeof(DarwinMachPortDescriptor);
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = (uint32_t)msg_size,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        for (uint32_t i = 0; i < desc_count; ++i) {
            uint32_t mp = ws_alloc_shmem_port(task, 262144);
            if (!mp) return DARWIN_KERN_NO_SPACE;
            DarwinMachPortDescriptor pd = {
                .name = mp,
                .disposition = MACH_PORT_SEND_DISP,
                .type = 0,
            };
            memcpy(reply + 28 + i * sizeof(pd), &pd, sizeof(pd));
        }
    } else if (id == WS_MIG_DISPLAY_LIST) {
        // Request: header (24) + NDR (8) + uint32_t req_gen + uint32_t flags (40 bytes).
        uint32_t req_gen = 0;
        if (sent >= 36) {
            unsigned char req_buf[40];
            size_t copy_len = sent < sizeof(req_buf) ? sent : sizeof(req_buf);
            if (!guest_copy_in(memory, send_address, req_buf, copy_len) && copy_len >= 36)
                memcpy(&req_gen, req_buf + 32, sizeof(req_gen));
        }
        uint64_t ool_addr = 0;
        uint32_t ool_size = 0;
        if (req_gen != WS_VIRTUAL_DISPLAY_GEN) {
            // Minimal virtual display descriptor header (1 active display, 1920x1080).
            uint32_t blob[16];
            memset(blob, 0, sizeof(blob));
            blob[0] = 0;
            blob[1] = WS_VIRTUAL_DISPLAY_GEN;
            blob[2] = 0;
            blob[3] = 20;
            blob[4] = 8;
            blob[5] = 1; // 1 virtual display
            blob[6] = 1920;
            blob[7] = 1080;
            ool_size = sizeof(blob);
            uint64_t alloc_len = (ool_size + memory->page_size - 1) & ~(memory->page_size - 1);
            GuestSyscall map = {
                .number = 222,
                .args = {0, alloc_len, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, UINT64_MAX, 0},
            };
            int64_t base = kernel_darwin_linux_syscall(task, &map).value;
            if (base < 0) return DARWIN_KERN_NO_SPACE;
            ool_addr = (uint64_t)base;
            if (guest_copy_out(memory, ool_addr, blob, ool_size)) return DARWIN_KERN_INVALID_ADDRESS;
        }
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {
            .address = ool_addr,
            .deallocate = ool_size ? 1u : 0u,
            .copy = 1,
            .pad = 0,
            .type = 1, // MACH_MSG_OOL_DESCRIPTOR
            .size = ool_size,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
        memcpy(reply + 52, &ool_size, sizeof(ool_size));
        msg_size = 56;
    } else {
        // Generic MIG status reply (KERN_SUCCESS = 0) so unknown SkyLight queries degrade cleanly.
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 36,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        msg_size = 36;
    }

    uint32_t trailer[2] = {0, 8};
    memcpy(reply + msg_size, trailer, sizeof(trailer));
    if (capacity < msg_size + sizeof(trailer)) return 0x10004004; // MACH_RCV_TOO_LARGE
    return guest_copy_out(memory, receive_address, reply, msg_size + sizeof(trailer))
               ? DARWIN_KERN_INVALID_ADDRESS
               : DARWIN_KERN_SUCCESS;
}

int darwin_carenderserver_rpc(KernelTask *task, uint64_t send_address,
                              uint64_t receive_address, uint32_t local, uint32_t id,
                              uint32_t sent, uint32_t capacity) {
    (void)send_address;
    (void)sent;
    const GuestMemory *memory = task->process->memory;
    unsigned char reply[64];
    memset(reply, 0, sizeof(reply));
    DarwinMachHeader hdr = {
        .bits = 18u << 8,
        .size = 36,
        .local_port = local,
        .id = (int32_t)(id + 100),
    };
    memcpy(reply, &hdr, sizeof(hdr));
    put_ndr(reply + 24);
    uint32_t trailer[2] = {0, 8};
    memcpy(reply + 36, trailer, sizeof(trailer));
    if (capacity < 44) return 0x10004004;
    return guest_copy_out(memory, receive_address, reply, 44)
               ? DARWIN_KERN_INVALID_ADDRESS
               : DARWIN_KERN_SUCCESS;
}

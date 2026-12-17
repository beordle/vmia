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
#include "core/task/darwin_surface.h"
#include "core/task/task.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WS_MIG_CONNECT = 0x7152,           // 29010 -> 29110
    WS_MIG_SESSION = 0x7148,           // 29000 -> 29100
    WS_MIG_GET_PORT_A = 0x714c,        // 29004 -> 29104
    WS_MIG_GET_PORT_B = 0x7728,        // 30504 -> 30604
    WS_MIG_NEW_CONNECTION = 0x7d00,    // 32000 -> 32100
    WS_MIG_NEW_WINDOW = 0x7637,        // 30263 -> 30363
    WS_MIG_DISPLAY_SHMEM = 0x7d06,     // 32006 -> 32106
    WS_MIG_GLOBAL_SHMEM = 0x84d6,      // 34006 -> 34106
    WS_MIG_DISPLAY_LIST = 0x84d3,      // 34003 -> 34103
    CA_MIG_REGISTER_CLIENT = 0x9d0a,   // 40202 -> 40302
    CA_MIG_CREATE_CONTEXT = 0x9d10,    // 40208 -> 40308
    CA_MIG_GET_CLIENT_INFO = 0x9d11,   // 40209 -> 40309
    CA_MIG_QUERY_LIMITS_A = 0x9d3d,    // 40253 -> 40353
    CA_MIG_QUERY_LIMITS_B = 0x9d50,    // 40272 -> 40372
    WS_VIRTUAL_DISPLAY_GEN = 1,
    WS_VIRTUAL_CID = 0x258,
    MACH_PORT_SEND_DISP = 17,          // MACH_MSG_TYPE_PORT_SEND
};

static uint32_t ws_next_wid = 1000;
static uint32_t ca_next_ctx_id = 0x1001;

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

static size_t ws_build_virtual_display_blob(unsigned char *out, size_t cap,
                                            uint32_t width, uint32_t height) {
    // Minimal SkyLight CGSDisplayState blob: 1 online/active/main virtual display
    // (0x100 header + 1 x 132-byte mode entry + 67-byte display footer = 455 bytes).
    enum { BLOB_SIZE = 0x100 + 132 + 67 };
    if (cap < BLOB_SIZE) return 0;
    memset(out, 0, BLOB_SIZE);

    uint32_t u32;
    double f64;
    float f32;
    // Global header (0x00..0x37)
    u32 = WS_VIRTUAL_DISPLAY_GEN; memcpy(out + 0x04, &u32, 4);
    u32 = 0x14; memcpy(out + 0x0c, &u32, 4);
    u32 = 0x08; memcpy(out + 0x10, &u32, 4);
    u32 = 1;    memcpy(out + 0x14, &u32, 4); // active_display_count = 1
    u32 = 1;    memcpy(out + 0x20, &u32, 4); // total_display_count = 1
    u32 = 6;    memcpy(out + 0x24, &u32, 4);
    u32 = 1;    memcpy(out + 0x28, &u32, 4); // main_display_id = 1

    // Display 0 record (0x38..0xff)
    u32 = 1;      memcpy(out + 0x38, &u32, 4); // display_id = 1
    u32 = 0x14;   memcpy(out + 0x44, &u32, 4);
    u32 = 0x0610; memcpy(out + 0x54, &u32, 4); // vendor (Apple)
    u32 = 0xa04e; memcpy(out + 0x58, &u32, 4); // model
    static const unsigned char kUuid[16] = {
        0x56, 0x4d, 0x49, 0x41, 0x00, 0x01, 0x40, 0x00,
        0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    memcpy(out + 0x5c, kUuid, 16);

    // Bounds, usable bounds, pixel bounds (0x70, 0x90, 0xb0)
    f64 = (double)width;  memcpy(out + 0x80, &f64, 8);
    f64 = (double)height; memcpy(out + 0x88, &f64, 8);
    f64 = (double)width;  memcpy(out + 0xa0, &f64, 8);
    f64 = (double)height; memcpy(out + 0xa8, &f64, 8);
    f64 = (double)width;  memcpy(out + 0xc0, &f64, 8);
    f64 = (double)height; memcpy(out + 0xc8, &f64, 8);
    // Physical size in mm (0xd0)
    f64 = 508.0; memcpy(out + 0xd0, &f64, 8);
    f64 = 286.0; memcpy(out + 0xd8, &f64, 8);

    // Status flags (online, active, main, builtin, etc.)
    static const unsigned char kFlags[17] = {
        0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00,
        0x01, 0x00, 0x01, 0x00, 0x00, 0x01, 0x01, 0x00, 0x01,
    };
    memcpy(out + 0xe0, kFlags, sizeof(kFlags));
    u32 = 1; memcpy(out + 0xfc, &u32, 4); // mode_count = 1

    // Mode 0 (0x100..0x183, 132 bytes)
    unsigned char *m = out + 0x100;
    u32 = 4;            memcpy(m + 0x00, &u32, 4);
    u32 = 0;            memcpy(m + 0x04, &u32, 4); // mode_id = 0
    u32 = 0;            memcpy(m + 0x08, &u32, 4);
    u32 = 1;            memcpy(m + 0x0c, &u32, 4); // usable
    u32 = 3;            memcpy(m + 0x10, &u32, 4);
    f32 = 60.0f;        memcpy(m + 0x14, &f32, 4); // refresh = 60 Hz
    u32 = width;        memcpy(m + 0x18, &u32, 4); // pixel width
    u32 = height;       memcpy(m + 0x1c, &u32, 4); // pixel height
    u32 = width;        memcpy(m + 0x20, &u32, 4); // point width
    u32 = height;       memcpy(m + 0x24, &u32, 4); // point height
    u32 = width * 4u;   memcpy(m + 0x28, &u32, 4); // bytes_per_row
    f32 = 1.0f;         memcpy(m + 0x34, &f32, 4); // scale = 1.0
    memcpy(m + 0x38, "--------RRRRRRRRGGGGGGGGBBBBBBBB", 32);
    m[0x59] = 8;
    m[0x5d] = 32;
    m[0x61] = 8;
    m[0x65] = 3;
    m[0x6a] = 1;
    m[0x6e] = 8;
    m[0x72] = 1;
    m[0x7e] = 1;
    f32 = 60.0f;        memcpy(m + 0x7f, &f32, 4);

    // 67-byte display footer (0x184..0x1c6)
    unsigned char *f = out + 0x100 + 132;
    u32 = 0;      memcpy(f + 0x00, &u32, 4); // current_mode_index = 0
    u32 = 8;      memcpy(f + 0x04, &u32, 4);
    u32 = 1;      memcpy(f + 0x08, &u32, 4);
    f64 = 100.0;  memcpy(f + 0x18, &f64, 8);
    f64 = 100.0;  memcpy(f + 0x28, &f64, 8);
    f32 = 1.0f;   memcpy(f + 0x30, &f32, 4);
    u32 = 0x21;   memcpy(f + 0x34, &u32, 4);
    return BLOB_SIZE;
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
    } else if (id == WS_MIG_GET_PORT_A || id == WS_MIG_GET_PORT_B) {
        // Returns 1 memory-entry port descriptor (e.g. SLSPackagesSessionShmem).
        uint32_t mp = ws_alloc_shmem_port(task, 262144);
        if (!mp) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {
            .name = mp,
            .disposition = MACH_PORT_SEND_DISP,
            .type = 0,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        msg_size = 40;
    } else if (id == WS_MIG_NEW_CONNECTION) {
        // SLSNewConnection (32000 -> 32100, 64 bytes): 1 conn port + 1 shmem port + NDR + cid.
        uint32_t p0 = ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
        uint32_t p1 = ws_alloc_shmem_port(task, 262144);
        if (!p0 || !p1) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 64,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 2;
        DarwinMachPortDescriptor pd0 = {.name = p0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        DarwinMachPortDescriptor pd1 = {.name = p1, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        uint32_t cid = WS_VIRTUAL_CID;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd0, sizeof(pd0));
        memcpy(reply + 40, &pd1, sizeof(pd1));
        put_ndr(reply + 52);
        memcpy(reply + 60, &cid, sizeof(cid));
        msg_size = 64;
    } else if (id == WS_MIG_NEW_WINDOW) {
        // SLSNewWindowWithOpaqueShapeAndContext (30263 -> 30363, 68 bytes):
        // 1 window shmem port + NDR + wid + cid + flags(0x00030007, 1, token).
        uint32_t win_port = ws_alloc_shmem_port(task, 65536);
        if (!win_port) return DARWIN_KERN_NO_SPACE;
        uint32_t wid = ws_next_wid++;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 68,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {.name = win_port, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        uint32_t cid = WS_VIRTUAL_CID;
        uint32_t f0 = 0x00030007u, f1 = 1u, token = 0xdf7d28d9u ^ wid;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        put_ndr(reply + 40);
        memcpy(reply + 48, &wid, sizeof(wid));
        memcpy(reply + 52, &cid, sizeof(cid));
        memcpy(reply + 56, &f0, sizeof(f0));
        memcpy(reply + 60, &f1, sizeof(f1));
        memcpy(reply + 64, &token, sizeof(token));
        msg_size = 68;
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
            unsigned char blob[512];
            ool_size = (uint32_t)ws_build_virtual_display_blob(blob, sizeof(blob), 1920, 1080);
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
    } else if (id == 0x76f8 || id == 0x7d36 || id == 0x7158 || id == 0x75e6 ||
               id == 0x7675 || id == 0x75a5 || id == 0x7758) {
        // Complex replies returning an empty OOL buffer (56 bytes, or 64 bytes for 30552).
        msg_size = (id == 0x7758) ? 64u : 56u;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = (uint32_t)msg_size,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {.copy = 1, .type = 1};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
    } else if (id == 0x7627) {
        // 30247 -> 30347 (60 bytes): menu bar height (24.0f) + virtual screen dims.
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 60, .local_port = local, .id = (int32_t)(id + 100),
        };
        float f0 = 24.0f, f1 = 1080.0f, f2 = 1920.0f;
        uint32_t u0 = 0, u1 = 1, u2 = 2;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &f0, 4);
        memcpy(reply + 40, &f1, 4);
        memcpy(reply + 44, &f2, 4);
        memcpy(reply + 48, &u0, 4);
        memcpy(reply + 52, &u1, 4);
        memcpy(reply + 56, &u2, 4);
        msg_size = 60;
    } else if (id == 0x76a2) {
        // 30370 -> 30470 (52 bytes): 16-byte virtual display UUID.
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 52, .local_port = local, .id = (int32_t)(id + 100),
        };
        static const unsigned char kUuid[16] = {
            0x56, 0x4d, 0x49, 0x41, 0x00, 0x01, 0x40, 0x00,
            0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, kUuid, 16);
        msg_size = 52;
    } else if (id == 0x7640 || id == 0x76a5 || id == 0x75a7 || id == 0x763e ||
               id == 0x75e0 || id == 0x76e9 || id == 0x7759 || id == 0x776d ||
               id == 0x7667 || id == 0x7d03) {
        // 40-byte simple MIG replies (NDR + rc=0 + uint32_t value).
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 40, .local_port = local, .id = (int32_t)(id + 100),
        };
        uint32_t val = (id == 0x7640 || id == 0x76a5) ? 1u : 0u;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &val, 4);
        msg_size = 40;
    } else if (id == 0x76ed || id == 0x7d3f) {
        // 44-byte simple MIG replies.
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        msg_size = 44;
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
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    unsigned char reply[160];
    memset(reply, 0, sizeof(reply));
    size_t msg_size = 0;

    if (id == CA_MIG_REGISTER_CLIENT) {
        // _XRegisterClientV2 (40202 -> 40302, 120 bytes):
        // 2 port descriptors (client port + shmem port) + NDR + client_id + flags + 0 + uuid_len(37) + UUID.
        uint32_t p0 = ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
        uint32_t p1 = ws_alloc_shmem_port(task, 65536);
        if (!p0 || !p1) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 120,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 2;
        DarwinMachPortDescriptor pd0 = {.name = p0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        DarwinMachPortDescriptor pd1 = {.name = p1, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        uint32_t client_id = 0x20ec1d97u;
        uint32_t flags = 0x019du;
        uint32_t zero = 0;
        uint32_t uuid_len = 37;
        static const char kUuid[37] = "564D4941-0001-4000-8000-000000000001";
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd0, sizeof(pd0));
        memcpy(reply + 40, &pd1, sizeof(pd1));
        put_ndr(reply + 52);
        memcpy(reply + 60, &client_id, 4);
        memcpy(reply + 64, &flags, 4);
        memcpy(reply + 68, &zero, 4);
        memcpy(reply + 72, &uuid_len, 4);
        memcpy(reply + 76, kUuid, sizeof(kUuid));
        msg_size = 120;
    } else if (id == CA_MIG_CREATE_CONTEXT) {
        // _XCreateContext (40208 -> 40308, 56 bytes): 1 context port + NDR + context_id + flags.
        uint32_t ctx_port = ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
        if (!ctx_port) return DARWIN_KERN_NO_SPACE;
        uint32_t ctx_id = ca_next_ctx_id++;
        uint32_t flags = 0x019du;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {.name = ctx_port, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        put_ndr(reply + 40);
        memcpy(reply + 48, &ctx_id, 4);
        memcpy(reply + 52, &flags, 4);
        msg_size = 56;
    } else if (id == CA_MIG_GET_CLIENT_INFO) {
        // 40209 -> 40309 (112 bytes): 4 descriptors (2 empty OOL + 2 ports) + NDR + counts.
        uint32_t p0 = ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
        if (!p0) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 112,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 4;
        DarwinMachOolDescriptor ool = {.copy = 1, .type = 1};
        DarwinMachPortDescriptor pd0 = {.name = p0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        DarwinMachPortDescriptor pd1 = {.name = 0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, 4);
        memcpy(reply + 28, &ool, sizeof(ool));
        memcpy(reply + 44, &ool, sizeof(ool));
        memcpy(reply + 60, &pd0, sizeof(pd0));
        memcpy(reply + 72, &pd1, sizeof(pd1));
        put_ndr(reply + 84);
        msg_size = 112;
    } else if (id == CA_MIG_QUERY_LIMITS_A) {
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 40, .local_port = local, .id = (int32_t)(id + 100),
        };
        uint32_t v = 16;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &v, 4);
        msg_size = 40;
    } else if (id == CA_MIG_QUERY_LIMITS_B) {
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 48, .local_port = local, .id = (int32_t)(id + 100),
        };
        uint32_t v0 = 0x4000, v1 = 0x4000, v2 = 0x8000;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &v0, 4);
        memcpy(reply + 40, &v1, 4);
        memcpy(reply + 44, &v2, 4);
        msg_size = 48;
    } else {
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
    if (capacity < msg_size + sizeof(trailer)) return 0x10004004;
    return guest_copy_out(memory, receive_address, reply, msg_size + sizeof(trailer))
               ? DARWIN_KERN_INVALID_ADDRESS
               : DARWIN_KERN_SUCCESS;
}

int darwin_carenderserver_notify(KernelTask *task, uint64_t send_address,
                                 uint32_t bits, uint32_t id, uint32_t sent) {
    (void)id;
    if (!(bits & 0x80000000u) || sent < 28) return DARWIN_KERN_SUCCESS;
    DarwinAbiState *state = &task->process->darwin;
    const GuestMemory *memory = task->process->memory;
    uint32_t desc_count = 0;
    if (guest_copy_in(memory, send_address + 24, &desc_count, sizeof(desc_count)))
        return DARWIN_KERN_SUCCESS;
    if (desc_count > 64) desc_count = 64;
    uint64_t off = 28;
    for (uint32_t i = 0; i < desc_count && off + 12 <= sent; ++i) {
        unsigned char desc[16];
        size_t avail = (sent - off) >= 16 ? 16 : 12;
        if (guest_copy_in(memory, send_address + off, desc, avail)) break;
        uint8_t dtype = desc[11];
        if (dtype == 0) {
            // MACH_MSG_PORT_DESCRIPTOR (12 bytes): present any attached IOSurface port.
            uint32_t pname = 0;
            memcpy(&pname, desc, 4);
            DarwinPort *p = darwin_port(state, pname);
            if (p && p->kind == DARWIN_PORT_SURFACE)
                (void)kernel_darwin_surface_present_object(task, p->object);
            off += 12;
        } else if (dtype == 2) {
            // MACH_MSG_OOL_PORTS_DESCRIPTOR (16 bytes): array of port names in guest memory.
            uint64_t arr_va = 0;
            uint32_t cnt = 0;
            memcpy(&arr_va, desc, 8);
            memcpy(&cnt, desc + 12, 4);
            if (cnt > 64) cnt = 64;
            for (uint32_t j = 0; j < cnt; ++j) {
                uint32_t pname = 0;
                if (guest_copy_in(memory, arr_va + (uint64_t)j * 4u, &pname, 4)) break;
                DarwinPort *p = darwin_port(state, pname);
                if (p && p->kind == DARWIN_PORT_SURFACE)
                    (void)kernel_darwin_surface_present_object(task, p->object);
            }
            off += 16;
        } else {
            // OOL / OOL_VOLATILE / GUARDED_PORT descriptors are 16 bytes on LP64.
            off += 16;
        }
    }
    return DARWIN_KERN_SUCCESS;
}

static DarwinVirtualFrameSink ws_frame_sink = NULL;
static void *ws_frame_sink_ctx = NULL;
static char ws_frame_dump_path[512];

void kernel_darwin_windowserver_set_sink(DarwinVirtualFrameSink sink, void *ctx) {
    ws_frame_sink = sink;
    ws_frame_sink_ctx = ctx;
}

void kernel_darwin_windowserver_set_dump_path(const char *path) {
    if (!path || !*path) {
        ws_frame_dump_path[0] = '\0';
        return;
    }
    snprintf(ws_frame_dump_path, sizeof(ws_frame_dump_path), "%s", path);
}

void kernel_darwin_windowserver_present(const GuestMemory *memory, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t bytes_per_row, uint32_t pixel_format,
                                        uint64_t guest_pixels_va, size_t size) {
    if (!ws_frame_sink && !ws_frame_dump_path[0]) return;
    uint32_t row_bytes = bytes_per_row ? bytes_per_row : width * 4u;
    if (!memory || !width || !height || !size || size > (64u << 20)) return;
    unsigned char *buf = malloc(size);
    if (!buf) return;
    if (guest_copy_in(memory, guest_pixels_va, buf, size)) {
        if (ws_frame_dump_path[0])
            fprintf(stderr, "vmia: darwin-virtual-frame: guest_copy_in failed va=%#llx size=%zu\n",
                    (unsigned long long)guest_pixels_va, size);
        free(buf);
        return;
    }
    if (ws_frame_sink)
        ws_frame_sink(ws_frame_sink_ctx, surface_id, width, height, row_bytes, pixel_format, buf, size);
    if (ws_frame_dump_path[0] && row_bytes >= width * 4u && (size_t)height * row_bytes <= size) {
        FILE *fp = fopen(ws_frame_dump_path, "wb");
        if (!fp) {
            fprintf(stderr, "vmia: darwin-virtual-frame: cannot open %s\n", ws_frame_dump_path);
        } else {
            fprintf(fp, "P6\n%u %u\n255\n", width, height);
            unsigned char *row = malloc((size_t)width * 3u);
            if (row) {
                for (uint32_t y = 0; y < height; ++y) {
                    const unsigned char *src = buf + (size_t)y * row_bytes;
                    for (uint32_t x = 0; x < width; ++x) {
                        // BGRA ('BGRA' = 0x42475241) -> RGB
                        row[x * 3 + 0] = src[x * 4 + 2];
                        row[x * 3 + 1] = src[x * 4 + 1];
                        row[x * 3 + 2] = src[x * 4 + 0];
                    }
                    (void)fwrite(row, 1, (size_t)width * 3u, fp);
                }
                free(row);
            }
            fclose(fp);
        }
    }
    free(buf);
}

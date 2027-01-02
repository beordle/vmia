// Darwin bootstrap, built-in XPC service routing, host service RPC, and memory-entry RPCs.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "abi/darwin/bootstrap.h"
#include "personality/darwin/cfprefsd.h"
#include "personality/darwin/configd.h"
#include "personality/darwin/dnssd.h"
#include "personality/darwin/libinfo.h"
#include "personality/darwin/lsd.h"
#include "personality/darwin/necp.h"
#include "personality/darwin/pasteboard.h"
#include "personality/darwin/surface.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/runningboard.h"
#include "personality/darwin/trustd.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/xpc_launch.h"
#include "personality/darwin/ptable.h"
#include "core/linux_errno.h"
#include "core/event/waiter.h"
#include "core/fd/sys_file.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void darwin_finish_import(DarwinAbiState *state, DarwinPort *port, const DarwinHost *darwin, int result) {
    if (!result) {
        ++port->send_refs;
    } else if (!port->send_refs) {
        darwin->service_release(port->endpoint);
        darwin_port_clear(state, port);
    }
}


int64_t darwin_necp_client_action(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[8]) {
    int fd = (int)args[0];
    uint32_t action = (uint32_t)args[1];
    uint64_t client_id_addr = args[2];
    size_t client_id_len = (size_t)args[3];
    uint64_t buffer_addr = args[4];
    size_t buffer_size = (size_t)args[5];

    int err = darwin_necp_check_fd(task->process->files, fd);
    if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
        darwin->service_trace_enabled()) {
        char tr[160];
        int tn = snprintf(tr, sizeof(tr),
                          "vmia necp_action fd=%d act=%u cid_len=%zu buf_sz=%zu chk=%d\n",
                          fd, action, client_id_len, buffer_size, err);
        if (tn > 0) darwin->trace_stderr(tr, (size_t)tn);
    }
    if (err) return err;

    switch (action) {
    case DARWIN_NECP_ACTION_ADD: {
        uint8_t client_id[16] = {0};
        if (client_id_addr && client_id_len >= sizeof(client_id)) {
            darwin_necp_add_client(task->process->files, fd, client_id);
            if (guest_copy_out(memory, client_id_addr, client_id, sizeof(client_id)))
                return -LINUX_EFAULT;
        }
        return 0;
    }
    case DARWIN_NECP_ACTION_REMOVE:
    case DARWIN_NECP_ACTION_COPY_PARAMETERS:
    case DARWIN_NECP_ACTION_COPY_LIST:
    case DARWIN_NECP_ACTION_COPY_CLIENT_UPDATE:
    case DARWIN_NECP_ACTION_AGENT_USE:
    case DARWIN_NECP_ACTION_ADD_FLOW:
    case DARWIN_NECP_ACTION_REMOVE_FLOW:
    case DARWIN_NECP_ACTION_ADD_FLOW_V2:
    case DARWIN_NECP_ACTION_CLAIM:
    case DARWIN_NECP_ACTION_SIGN:
    case DARWIN_NECP_ACTION_UPDATE_CACHE:
    case DARWIN_NECP_ACTION_COPY_CLIENT_UPDATE_V2:
    case DARWIN_NECP_ACTION_COPY_TRAFFIC_CLASS:
        return 0;
    case DARWIN_NECP_ACTION_COPY_AGENT: {
        uint8_t agent_uuid[16] = {0};
        if (!client_id_addr || client_id_len < sizeof(agent_uuid)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, client_id_addr, agent_uuid, sizeof(agent_uuid)))
            return -LINUX_EFAULT;
        uint8_t out[512];
        size_t n = darwin_necp_build_dns_agent(agent_uuid, out, sizeof(out));
        if (!n) return -LINUX_ENOENT;
        if (!buffer_addr || buffer_size < n) return -LINUX_ENOBUFS;
        if (guest_copy_out(memory, buffer_addr, out, n)) return -LINUX_EFAULT;
        return 0;
    }
    case DARWIN_NECP_ACTION_COPY_RESULT: {
        uint8_t client_id[16] = {0};
        if (client_id_addr && client_id_len >= sizeof(client_id)) {
            if (guest_copy_in(memory, client_id_addr, client_id, sizeof(client_id)))
                return -LINUX_EFAULT;
        }
        unsigned char out[256];
        size_t n = darwin_necp_build_result(client_id, 1, out, sizeof(out));
        if (!n) return -LINUX_EINVAL;
        if (!buffer_addr || buffer_size < n) return -LINUX_ENOBUFS;
        if (guest_copy_out(memory, buffer_addr, out, n)) return -LINUX_EFAULT;
        return (int64_t)n;
    }
    case DARWIN_NECP_ACTION_COPY_UPDATED_RESULT: {
        uint8_t client_id[16] = {0};
        if (!darwin_necp_pop_update(task->process->files, fd, client_id))
            return -LINUX_ENOENT;
        if (client_id_addr && client_id_len >= sizeof(client_id)) {
            if (guest_copy_out(memory, client_id_addr, client_id, sizeof(client_id)))
                return -LINUX_EFAULT;
        }
        unsigned char out[256];
        size_t n = darwin_necp_build_result(client_id, 1, out, sizeof(out));
        if (!n) return -LINUX_EINVAL;
        if (!buffer_addr || buffer_size < n) return -LINUX_ENOBUFS;
        if (guest_copy_out(memory, buffer_addr, out, n)) return -LINUX_EFAULT;
        return (int64_t)n;
    }
    case DARWIN_NECP_ACTION_COPY_INTERFACE: {
        uint32_t if_index = 0;
        if (client_id_addr && client_id_len >= sizeof(if_index)) {
            if (guest_copy_in(memory, client_id_addr, &if_index, sizeof(if_index)))
                return -LINUX_EFAULT;
        }
        unsigned char out[128];
        size_t n = darwin_necp_build_interface(if_index, out, sizeof(out));
        if (!n) return -LINUX_EINVAL;
        if (!buffer_addr || buffer_size < n) return -LINUX_ENOBUFS;
        if (guest_copy_out(memory, buffer_addr, out, n)) return -LINUX_EFAULT;
        return 0;
    }
    default:
        return -LINUX_ENOTSUP;
    }
}

static int darwin_xpc_parse_descriptors_ex(const unsigned char *buf, uint32_t sent, uint32_t bits,
                                           size_t *pos_out, uint32_t desc_ports[4], uint32_t *desc_count,
                                           uint64_t *ool_addr, uint32_t *ool_size) {
    size_t pos = sizeof(DarwinMachHeader);
    *desc_count = 0;
    if (ool_addr) *ool_addr = 0;
    if (ool_size) *ool_size = 0;
    if (bits & 0x80000000u) {
        if (pos + 4 > sent) return MACH_SEND_INVALID_DATA;
        uint32_t dcount = 0;
        memcpy(&dcount, buf + pos, 4);
        pos += 4;
        for (uint32_t i = 0; i < dcount; ++i) {
            if (pos + 12 > sent) return MACH_SEND_INVALID_DATA;
            uint8_t dtype = buf[pos + 11];
            if (dtype == 0) { // MACH_MSG_PORT_DESCRIPTOR (12 bytes)
                uint32_t pname = 0;
                memcpy(&pname, buf + pos, 4);
                if (*desc_count < 4) desc_ports[(*desc_count)++] = pname;
                pos += 12;
            } else if (dtype == 4) { // MACH_MSG_GUARDED_PORT_DESCRIPTOR (16 bytes)
                if (pos + 16 > sent) return MACH_SEND_INVALID_DATA;
                uint32_t pname = 0;
                memcpy(&pname, buf + pos + 12, 4);
                if (*desc_count < 4) desc_ports[(*desc_count)++] = pname;
                pos += 16;
            } else { // OOL / OOL_PORTS (16 bytes)
                if (pos + 16 > sent) return MACH_SEND_INVALID_DATA;
                if (dtype == 1 && ool_addr && ool_size && !*ool_size) {
                    uint64_t addr = 0;
                    uint32_t sz = 0;
                    memcpy(&addr, buf + pos, 8);
                    memcpy(&sz, buf + pos + 12, 4);
                    *ool_addr = addr;
                    *ool_size = sz;
                }
                pos += 16;
            }
        }
    }
    *pos_out = pos;
    return 0;
}

static int darwin_xpc_parse_descriptors(const unsigned char *buf, uint32_t sent, uint32_t bits,
                                        size_t *pos_out, uint32_t desc_ports[4], uint32_t *desc_count) {
    return darwin_xpc_parse_descriptors_ex(buf, sent, bits, pos_out, desc_ports, desc_count, NULL, NULL);
}

uint32_t darwin_dnssd_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    port->kind = DARWIN_PORT_DNSSD;
    port->send_refs = 1;
    return name;
}

static uint32_t darwin_xpc_service_port(DarwinAbiState *state, uint32_t kind, uint8_t variant) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    darwin_port_set_kind(state, port, kind);
    port->send_refs = 1;
    port->cfprefsd_daemon = variant;
    return name;
}

int darwin_dnssd_send(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                             uint64_t send_address, uint32_t sent, uint32_t bits,
                             uint32_t id, uint32_t local) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (sent < sizeof(DarwinMachHeader) || sent > 8192) return MACH_SEND_INVALID_DATA;
    unsigned char buf[8192];
    if (guest_copy_in(memory, send_address, buf, sent)) return MACH_SEND_INVALID_DATA;

    size_t pos = 0;
    uint32_t desc_ports[4] = {0, 0, 0, 0};
    uint32_t desc_port_count = 0;
    int derr = darwin_xpc_parse_descriptors(buf, sent, bits, &pos, desc_ports, &desc_port_count);
    if (derr) return derr;

    // XPC connection handshake ("w00t", 0x77303074):
    // Descriptor 0 = server's receive port (client keeps send right, moves receive right here).
    // Descriptor 1 = client's receive port for async XPC events.
    if (id == 0x77303074u) {
        if (desc_port_count >= 2) {
            DarwinPort *conn_port = darwin_port(state, desc_ports[0]);
            if (conn_port) {
                conn_port->kind = DARWIN_PORT_DNSSD;
                if (!conn_port->send_refs) conn_port->send_refs = 1;
                conn_port->dnssd_reply_port = desc_ports[1];
            }
        }
        return DARWIN_KERN_SUCCESS;
    }

    // Standard XPC data message carrying an @XPC v5 binary dictionary.
    if (pos >= sent) return DARWIN_KERN_SUCCESS;
    DarwinDnssdRequest req;
    if (!darwin_dnssd_parse_request(buf + pos, sent - pos, &req))
        return DARWIN_KERN_SUCCESS;
    if (req.command != DARWIN_DNSSD_CMD_GETADDRINFO || !req.hostname[0])
        return DARWIN_KERN_SUCCESS;

    uint32_t reply_name = server->dnssd_reply_port ? server->dnssd_reply_port : local;
    if (!reply_name) return DARWIN_KERN_SUCCESS;

    // Resolve A and/or AAAA records via portable core/ DNS (unlocking ABI lock around UDP I/O).
    DarwinDnsRecord recs[16];
    size_t rec_count = 0;
    int unlocked = 0;
    if (darwin && darwin->unlock_before_wait && darwin->lock_after_wait) {
        kernel_darwin_wait_unlock(task, darwin);
        unlocked = 1;
    }
    if (req.protocols == 0 || req.protocols == 2) {
        size_t n6 = darwin_mdns_resolve(task->process, req.hostname, 28 /* AAAA */,
                                        recs + rec_count, 8);
        rec_count += n6;
    }
    if (req.protocols == 0 || req.protocols == 1) {
        size_t n4 = darwin_mdns_resolve(task->process, req.hostname, 1 /* A */,
                                        recs + rec_count, 16 - rec_count);
        rec_count += n4;
    }
    if (unlocked) kernel_darwin_wait_lock(task, darwin);

    DarwinPort *reply_port = kernel_darwin_receive_port(state, reply_name);
    if (!reply_port) return DARWIN_KERN_SUCCESS;

    unsigned char xpc_out[4096];
    size_t xpc_len = darwin_dnssd_build_response(&req, recs, rec_count, xpc_out, sizeof(xpc_out));
    if (!xpc_len) return DARWIN_KERN_SUCCESS;
    if (sent - pos >= 4 && xpc_len >= 4) {
        uint32_t req_magic = 0;
        memcpy(&req_magic, buf + pos, 4);
        if (req_magic == 0x7870633fu) memcpy(xpc_out, &req_magic, 4);
    }

    size_t padded = (xpc_len + 3u) & ~(size_t)3u;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, padded);
    if (!packet) return DARWIN_KERN_NO_SPACE;
    packet->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND << 8,
        .size = (uint32_t)(sizeof(DarwinMachHeader) + xpc_len),
        .remote_port = 0,
        .local_port = reply_port->name,
        .id = 0x10000000,
    };
    memcpy(packet->body, xpc_out, xpc_len);
    if (padded > xpc_len) memset(packet->body + xpc_len, 0, padded - xpc_len);
    darwin_audit_token(task, packet->audit);
    darwin_mach_enqueue(task, darwin, reply_port, packet);
    return DARWIN_KERN_SUCCESS;
}

typedef size_t (*DarwinBuiltinXpcHandler)(KernelTask *task, void *handler_ctx,
                                          uint8_t variant, const char *home,
                                          const void *xpc_in, size_t xpc_len,
                                          void *out_buf, size_t out_cap);

static int darwin_builtin_xpc_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                                  uint64_t send_address, uint64_t receive_address,
                                  uint32_t sent, uint32_t capacity, uint32_t bits,
                                  uint32_t options, uint32_t id, uint32_t local,
                                  uint32_t timeout_arg, DarwinBuiltinXpcHandler handler,
                                  void *handler_ctx) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (sent < sizeof(DarwinMachHeader) || sent > MACH_INLINE_MAX) return MACH_SEND_INVALID_DATA;
    unsigned char stack_buf[4096];
    unsigned char *heap_buf = sent <= sizeof(stack_buf) ? NULL : malloc(sent);
    if (sent > sizeof(stack_buf) && !heap_buf) return DARWIN_KERN_NO_SPACE;
    unsigned char *buf = heap_buf ? heap_buf : stack_buf;
    if (guest_copy_in(memory, send_address, buf, sent)) {
        free(heap_buf);
        return MACH_SEND_INVALID_DATA;
    }

    size_t pos = 0;
    uint32_t desc_ports[4] = {0, 0, 0, 0};
    uint32_t desc_port_count = 0;
    uint64_t ool_addr = 0;
    uint32_t ool_size = 0;
    int derr = darwin_xpc_parse_descriptors_ex(buf, sent, bits, &pos, desc_ports, &desc_port_count,
                                               &ool_addr, &ool_size);
    if (derr) {
        free(heap_buf);
        return derr;
    }

    if (id == 0x77303074u) {
        if (desc_port_count >= 2) {
            DarwinPort *conn_port = darwin_port(state, desc_ports[0]);
            if (conn_port) {
                conn_port->kind = server->kind;
                if (!conn_port->send_refs) conn_port->send_refs = 1;
                conn_port->dnssd_reply_port = desc_ports[1];
                conn_port->cfprefsd_daemon = server->cfprefsd_daemon;
            }
        }
        free(heap_buf);
        return DARWIN_KERN_SUCCESS;
    }

    unsigned char *ool_buf = NULL;
    const unsigned char *xpc_in_ptr = (pos < sent) ? (buf + pos) : NULL;
    size_t xpc_in_len = (pos < sent) ? (sent - pos) : 0;
    if (xpc_in_len < 20 && ool_addr && ool_size >= 20 && ool_size <= 512u * 1024u) {
        ool_buf = malloc(ool_size);
        if (!ool_buf) {
            free(heap_buf);
            return DARWIN_KERN_NO_SPACE;
        }
        if (guest_copy_in(memory, ool_addr, ool_buf, ool_size)) {
            free(ool_buf);
            free(heap_buf);
            return MACH_SEND_INVALID_DATA;
        }
        xpc_in_ptr = ool_buf;
        xpc_in_len = ool_size;
    }
    if (!xpc_in_ptr || xpc_in_len == 0) {
        free(ool_buf);
        free(heap_buf);
        return DARWIN_KERN_SUCCESS;
    }

    uint8_t variant = server->cfprefsd_daemon;
    uint32_t reply_name = local ? local : (server->kind == DARWIN_PORT_PASTEBOARD ? 0u : server->dnssd_reply_port);
    if (!reply_name && server->kind != DARWIN_PORT_PASTEBOARD) {
        free(ool_buf);
        free(heap_buf);
        return DARWIN_KERN_SUCCESS;
    }

    char home[256];
    memcpy(home, state->home, sizeof(home));

    int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
    unsigned char *xpc_out = NULL;
    if (relock && state->xpc_out_buf) {
        xpc_out = state->xpc_out_buf;
        state->xpc_out_buf = NULL;
    } else {
        xpc_out = malloc(MACH_INLINE_MAX - sizeof(DarwinMachHeader));
    }
    if (!xpc_out) {
        free(ool_buf);
        free(heap_buf);
        return DARWIN_KERN_NO_SPACE;
    }

    uint32_t req_magic = 0;
    if (xpc_in_len >= 4) memcpy(&req_magic, xpc_in_ptr, 4);
    if (relock) kernel_darwin_abi_unlock(task->process);
    unsigned held = task->locks_held;
    kernel_lock_acquire(task, KSYS_LOCK_PATH);
    size_t xpc_len = handler(task, handler_ctx, variant, home, xpc_in_ptr, xpc_in_len,
                             xpc_out, MACH_INLINE_MAX - sizeof(DarwinMachHeader));
    kernel_lock_narrow(task, held);
    if (relock) kernel_darwin_abi_lock(task->process);
    if (req_magic == 0x7870633fu && xpc_len >= 4) memcpy(xpc_out, &req_magic, 4);
    free(ool_buf);
    free(heap_buf);

    if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
        darwin->service_trace_enabled()) {
        char trace[160];
        int tn = snprintf(trace, sizeof(trace),
                          "vmia darwin-builtin-xpc kind=%u variant=%u id=0x%x opt=0x%x sent=%u out=%zu\n",
                          server->kind, variant, id, options, sent, xpc_len);
        if (tn > 0) darwin->trace_stderr(trace, (size_t)tn);
    }

    if (!xpc_len || !reply_name) {
        if (relock && !state->xpc_out_buf) state->xpc_out_buf = xpc_out;
        else free(xpc_out);
        return DARWIN_KERN_SUCCESS;
    }

    DarwinPort *reply_port = kernel_darwin_receive_port(state, reply_name);
    if (!reply_port) {
        if (relock && !state->xpc_out_buf) state->xpc_out_buf = xpc_out;
        else free(xpc_out);
        return DARWIN_KERN_SUCCESS;
    }

    unsigned reply_disp = (bits >> 8) & 255u;
    int sync_reply = local && (reply_disp == MACH_MAKE_SEND_ONCE || reply_disp == MACH_MOVE_SEND_ONCE);
    size_t padded = (xpc_len + 3u) & ~(size_t)3u;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, padded);
    if (!packet) {
        if (relock && !state->xpc_out_buf) state->xpc_out_buf = xpc_out;
        else free(xpc_out);
        return DARWIN_KERN_NO_SPACE;
    }
    packet->header = (DarwinMachHeader){
        .bits = (sync_reply ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND) << 8,
        .size = (uint32_t)(sizeof(DarwinMachHeader) + xpc_len),
        .remote_port = 0,
        .local_port = reply_port->name,
        .id = sync_reply ? 0x20000000 : 0x10000000,
    };
    memcpy(packet->body, xpc_out, xpc_len);
    if (padded > xpc_len) memset(packet->body + xpc_len, 0, padded - xpc_len);
    if (relock && !state->xpc_out_buf) state->xpc_out_buf = xpc_out;
    else free(xpc_out);
    if (server->kind == DARWIN_PORT_LIBINFO || server->kind == DARWIN_PORT_LSD ||
        server->kind == DARWIN_PORT_RUNNINGBOARD ||
        server->kind == DARWIN_PORT_SECINITD ||
        server->kind == DARWIN_PORT_CONTAINERMANAGERD ||
        server->kind == DARWIN_PORT_NWI ||
        ((server->kind == DARWIN_PORT_CFPREFSD || server->kind == DARWIN_PORT_TRUSTD) && variant)) {
        // System daemons run as root (uid=0, euid=0, pid=1), checked by privileged XPC pipes.
        uint32_t root_audit[8] = {UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
        memcpy(packet->audit, root_audit, sizeof(packet->audit));
    } else {
        darwin_audit_token(task, packet->audit);
    }
    darwin_mach_enqueue(task, darwin, reply_port, packet);
    if (options & MACH_RECEIVE)
        return darwin_mach_receive_wait(task, darwin, reply_name, receive_address, capacity, options, timeout_arg);
    return DARWIN_KERN_SUCCESS;
}

static size_t darwin_cfprefsd_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                          const char *home, const void *xpc_in, size_t xpc_len,
                                          void *out_buf, size_t out_cap) {
    return darwin_cfprefsd_handle_xpc(handler_ctx, task, home, variant, xpc_in, xpc_len, out_buf, out_cap);
}

uint32_t darwin_nwi_port(DarwinAbiState *state) {
    return darwin_xpc_service_port(state, DARWIN_PORT_NWI, 0u);
}

static size_t darwin_nwi_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                     const char *home, const void *xpc_in, size_t xpc_len,
                                     void *out_buf, size_t out_cap) {
    (void)task;
    (void)handler_ctx;
    (void)variant;
    (void)home;
    return darwin_nwi_handle_xpc(xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_nwi_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                   uint64_t send_address, uint64_t receive_address,
                   uint32_t sent, uint32_t capacity, uint32_t bits,
                   uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_nwi_xpc_adapter, NULL);
}

static size_t darwin_trustd_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                        const char *home, const void *xpc_in, size_t xpc_len,
                                        void *out_buf, size_t out_cap) {
    (void)variant;
    (void)home;
    return darwin_trustd_handle_xpc(handler_ctx, task, xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_trustd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                             uint64_t send_address, uint64_t receive_address,
                             uint32_t sent, uint32_t capacity, uint32_t bits,
                             uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (id != 0x77303074u && !state->trustd) {
        state->trustd = darwin_trustd_create();
        if (!state->trustd) return DARWIN_KERN_NO_SPACE;
    }
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_trustd_xpc_adapter, state->trustd);
}

static size_t darwin_runningboard_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                              const char *home, const void *xpc_in, size_t xpc_len,
                                              void *out_buf, size_t out_cap) {
    (void)variant;
    (void)home;
    return darwin_runningboard_handle_xpc(task, (const DarwinHost *)handler_ctx,
                                          xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_runningboard_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                            uint64_t send_address, uint64_t receive_address,
                            uint32_t sent, uint32_t capacity, uint32_t bits,
                            uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_runningboard_xpc_adapter, (void *)darwin);
}

static size_t darwin_secinitd_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                          const char *home, const void *xpc_in, size_t xpc_len,
                                          void *out_buf, size_t out_cap) {
    (void)variant;
    return darwin_secinitd_handle_xpc(task, (const DarwinHost *)handler_ctx, home,
                                      xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_secinitd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                        uint64_t send_address, uint64_t receive_address,
                        uint32_t sent, uint32_t capacity, uint32_t bits,
                        uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_secinitd_xpc_adapter, (void *)darwin);
}

static size_t darwin_containermanagerd_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                                   const char *home, const void *xpc_in, size_t xpc_len,
                                                   void *out_buf, size_t out_cap) {
    (void)variant;
    return darwin_containermanagerd_handle_xpc(task, (const DarwinHost *)handler_ctx, home,
                                               xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_containermanagerd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                                 uint64_t send_address, uint64_t receive_address,
                                 uint32_t sent, uint32_t capacity, uint32_t bits,
                                 uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_containermanagerd_xpc_adapter, (void *)darwin);
}

static size_t darwin_pasteboard_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                            const char *home, const void *xpc_in, size_t xpc_len,
                                            void *out_buf, size_t out_cap) {
    (void)variant;
    (void)home;
    return darwin_pasteboard_handle_xpc(handler_ctx, task, xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_pasteboard_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                                 uint64_t send_address, uint64_t receive_address,
                                 uint32_t sent, uint32_t capacity, uint32_t bits,
                                 uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (id != 0x77303074u && !state->pasteboard) {
        state->pasteboard = darwin_pasteboard_create();
        if (!state->pasteboard) return DARWIN_KERN_NO_SPACE;
    }
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_pasteboard_xpc_adapter, state->pasteboard);
}

static size_t darwin_xpc_stub_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                      const char *home, const void *xpc_in, size_t xpc_len,
                                      void *out_buf, size_t out_cap) {
    (void)task;
    (void)handler_ctx;
    (void)variant;
    (void)home;
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end)) return 0;
    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 0u);
    darwin_xpc_end_container(&xw, root, 0u);
    return xw.overflow ? 0 : xw.pos;
}

int darwin_xpc_stub_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                               uint64_t send_address, uint64_t receive_address,
                               uint32_t sent, uint32_t capacity, uint32_t bits,
                               uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_xpc_stub_adapter, NULL);
}

static size_t darwin_libinfo_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                         const char *home, const void *xpc_in, size_t xpc_len,
                                         void *out_buf, size_t out_cap) {
    (void)handler_ctx;
    (void)variant;
    return darwin_libinfo_handle_xpc(task, home, xpc_in, xpc_len, out_buf, out_cap);
}

int darwin_cfprefsd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                               uint64_t send_address, uint64_t receive_address,
                               uint32_t sent, uint32_t capacity, uint32_t bits,
                               uint32_t options, uint32_t id, uint32_t local,
                               uint32_t timeout_arg) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (id != 0x77303074u && !state->cfprefsd) {
        state->cfprefsd = darwin_cfprefsd_create();
        if (!state->cfprefsd) return DARWIN_KERN_NO_SPACE;
    }
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_cfprefsd_xpc_adapter, state->cfprefsd);
}

int darwin_libinfo_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                              uint64_t send_address, uint64_t receive_address,
                              uint32_t sent, uint32_t capacity, uint32_t bits,
                              uint32_t options, uint32_t id, uint32_t local,
                              uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_libinfo_xpc_adapter, NULL);
}

static size_t darwin_lsd_xpc_adapter(KernelTask *task, void *handler_ctx, uint8_t variant,
                                     const char *home, const void *xpc_in, size_t xpc_len,
                                     void *out_buf, size_t out_cap) {
    (void)home;
    const DarwinHost *darwin = handler_ctx;
    void (*trace_cb)(const char *, size_t) =
        (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
         darwin->service_trace_enabled())
            ? darwin->trace_stderr
            : NULL;
    DarwinLsdDbInfo db_info;
    memset(&db_info, 0, sizeof(db_info));
    if (darwin && darwin->sysctl_read) {
        size_t len = sizeof(db_info.osversion);
        if (darwin->sysctl_read("kern.osversion", db_info.osversion, &len))
            db_info.osversion[0] = '\0';
        db_info.osversion[sizeof(db_info.osversion) - 1] = '\0';

        len = sizeof(db_info.osproductversion);
        if (darwin->sysctl_read("kern.osproductversion", db_info.osproductversion, &len))
            db_info.osproductversion[0] = '\0';
        db_info.osproductversion[sizeof(db_info.osproductversion) - 1] = '\0';

        len = sizeof(db_info.hw_model);
        if (darwin->sysctl_read("hw.model", db_info.hw_model, &len))
            db_info.hw_model[0] = '\0';
        db_info.hw_model[sizeof(db_info.hw_model) - 1] = '\0';
    }
    return darwin_lsd_handle_xpc_ex(task, variant, xpc_in, xpc_len, out_buf, out_cap,
                                    &db_info, trace_cb);
}

int darwin_lsd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server,
                          uint64_t send_address, uint64_t receive_address,
                          uint32_t sent, uint32_t capacity, uint32_t bits,
                          uint32_t options, uint32_t id, uint32_t local,
                          uint32_t timeout_arg) {
    return darwin_builtin_xpc_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, timeout_arg,
                                  darwin_lsd_xpc_adapter, (void *)(uintptr_t)darwin);
}

uint32_t darwin_configd_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    port->kind = DARWIN_PORT_CONFIGD;
    port->send_refs = 1;
    return name;
}

static int darwin_configd_map_ool(KernelTask *task, const char *data, size_t len, uint64_t *out_addr) {
    *out_addr = 0;
    if (!data || !len) return 0;
    const GuestMemory *memory = task->process->memory;
    uint64_t size = ((uint64_t)len + memory->page_size - 1) & ~(uint64_t)(memory->page_size - 1);
    GuestSyscall map = {.number = 222, .args = {0, size, DARWIN_PROT_DEFAULT,
                                               2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
    if (mapped < 0) return DARWIN_KERN_NO_SPACE;
    if (guest_copy_out(memory, (uint64_t)mapped, data, len)) {
        darwin_mach_unmap(task, (uint64_t)mapped, size);
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    *out_addr = (uint64_t)mapped;
    return 0;
}

static uint32_t darwin_dirhelper_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    port->kind = DARWIN_PORT_DIRHELPER;
    port->send_refs = 1;
    return name;
}

int darwin_dirhelper_rpc(KernelTask *task, uint64_t receive_address,
                         uint32_t local, uint32_t id, uint32_t capacity) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    if (task && task->process && task->process->files) {
        kernel_darwin_abi_unlock(task->process);
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_PATH);
        (void)kernel_files_mkdir_path(task->process->files,
                                      "/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/0", 0700u);
        (void)kernel_files_mkdir_path(task->process->files,
                                      "/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/C", 0700u);
        (void)kernel_files_mkdir_path(task->process->files,
                                      "/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T", 0700u);
        kernel_lock_narrow(task, held);
        kernel_darwin_abi_lock(task->process);
    }
    unsigned char reply[256];
    memset(reply, 0, sizeof(reply));
    uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    uint32_t trailer[2] = {0, 8};
    size_t msg_size = 36u;
    if (id != 47213u && capacity >= 128u) {
        // __dirhelper_internal_server: NDR(8) + RetCode(4) + offset(4) + count(4) + path(aligned) + err(4)
        static const char kDirPath[] = "/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/C/";
        uint32_t plen = (uint32_t)sizeof(kDirPath);
        uint32_t aligned = (plen + 3u) & ~3u;
        msg_size = 0x30u + aligned;
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = (uint32_t)msg_size,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, ndr, sizeof(ndr));
        // offset 32: RetCode = 0, offset 36: path_offset = 0
        memcpy(reply + 40, &plen, 4);
        memcpy(reply + 44, kDirPath, plen);
        // offset 44 + aligned: err = 0
    } else {
        // __dirhelper_create_user_local (47213 -> 47313): 36-byte MIG reply
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 36u,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, ndr, sizeof(ndr));
    }
    memcpy(reply + msg_size, trailer, sizeof(trailer));
    if (capacity < msg_size + sizeof(trailer)) return MACH_RECEIVE_TOO_LARGE;
    (void)state;
    return guest_copy_out(memory, receive_address, reply, msg_size + sizeof(trailer))
               ? MACH_RECEIVE_INVALID_DATA
               : DARWIN_KERN_SUCCESS;
}

static uint32_t darwin_fsevents_port(DarwinAbiState *state) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    port->kind = DARWIN_PORT_FSEVENTS;
    port->send_refs = 1;
    return name;
}

int darwin_fsevents_rpc(KernelTask *task, uint64_t receive_address,
                               uint32_t local, uint32_t id, uint32_t capacity) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    unsigned char reply[96];
    memset(reply, 0, sizeof(reply));
    size_t msg_size = 0;

    if (id == 66000) { // f2d_register_rpc -> reply 66100 (complex, 1 send right)
        uint32_t stream_port = darwin_fsevents_port(state);
        if (!stream_port) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {.bits = 0x80000000u | (18u << 8), .size = 40, .local_port = local, .id = 66100};
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {.name = stream_port, .disposition = 17 /* MACH_MSG_TYPE_PORT_SEND */, .type = 0};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        msg_size = 40;
    } else if (id == 66001 || id == 66003 || id == 66004) {
        // f2d_flush_rpc (66001->66101), f2d_get_current_event_id_rpc (66003->66103),
        // f2d_get_last_event_for_device_before_time_rpc (66004->66104)
        DarwinMachHeader hdr = {.bits = 18u << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100)};
        uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        uint64_t ev_id = 1;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, ndr, sizeof(ndr));
        memcpy(reply + 36, &ev_id, sizeof(ev_id));
        msg_size = 44;
    } else if (id == 66002) { // f2d_get_server_uuid_rpc (66002->66102)
        DarwinMachHeader hdr = {.bits = 18u << 8, .size = 72, .local_port = local, .id = 66102};
        uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        const char uuid[36] = "00000000-0000-4000-8000-000000000001";
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, ndr, sizeof(ndr));
        memcpy(reply + 36, uuid, sizeof(uuid));
        msg_size = 72;
    } else if (id == 66005 || id == 66006) {
        // f2d_purge_events_for_device_up_to_event_id_rpc (66005->66105), f2d_unregister_rpc (66006->66106)
        DarwinMachHeader hdr = {.bits = 18u << 8, .size = 36, .local_port = local, .id = (int32_t)(id + 100)};
        uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, ndr, sizeof(ndr));
        msg_size = 36;
    } else {
        return DARWIN_KERN_NOT_SUPPORTED;
    }

    uint32_t trailer[2] = {0, 8};
    memcpy(reply + msg_size, trailer, sizeof(trailer));
    if (capacity < msg_size + sizeof(trailer)) return MACH_RECEIVE_TOO_LARGE;
    return guest_copy_out(memory, receive_address, reply, msg_size + sizeof(trailer))
               ? MACH_RECEIVE_INVALID_DATA
               : DARWIN_KERN_SUCCESS;
}

int darwin_configd_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address,
                              uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    unsigned char reply_buf[72];
    size_t reply_size = 0;

    if (id == DARWIN_CONFIGD_OPEN) {
        uint32_t session = darwin_configd_port(state);
        if (!session) return DARWIN_KERN_NO_SPACE;
        reply_size = darwin_configd_open_reply(reply_buf, local, session, DARWIN_SC_STATUS_OK);
        if (capacity < reply_size || guest_copy_out(memory, receive_address, reply_buf, reply_size)) {
            darwin_port_clear(state, darwin_port(state, session));
            return capacity < reply_size ? MACH_RECEIVE_TOO_LARGE : MACH_RECEIVE_INVALID_DATA;
        }
        return DARWIN_KERN_SUCCESS;
    }

    if (id == DARWIN_CONFIGD_GET || id == DARWIN_CONFIGD_LIST ||
        id == DARWIN_CONFIGD_GET_M || id == DARWIN_CONFIGD_NOTIFY_CHANGES) {
        const char *val = NULL;
        size_t val_len = 0;
        int32_t sc_status = DARWIN_SC_STATUS_OK;
        int with_instance = (id == DARWIN_CONFIGD_GET);

        if (id == DARWIN_CONFIGD_GET) {
            sc_status = DARWIN_SC_STATUS_NO_KEY;
            if (sent >= sizeof(DarwinMachHeader) + 4 + sizeof(DarwinMachOolDescriptor)) {
                unsigned char req_head[sizeof(DarwinMachHeader) + 4 + sizeof(DarwinMachOolDescriptor)];
                if (!guest_copy_in(memory, send_address, req_head, sizeof(req_head))) {
                    uint32_t dcount = 0;
                    memcpy(&dcount, req_head + sizeof(DarwinMachHeader), sizeof(dcount));
                    DarwinMachOolDescriptor ool;
                    memcpy(&ool, req_head + sizeof(DarwinMachHeader) + 4, sizeof(ool));
                    if (dcount >= 1 && ool.type == 1 && ool.size > 0 && ool.size <= 512) {
                        char key[512];
                        if (!guest_copy_in(memory, ool.address, key, ool.size)) {
                            val = darwin_configd_lookup_key(key, ool.size, &val_len);
                            if (val) sc_status = DARWIN_SC_STATUS_OK;
                        }
                    }
                }
            }
        } else if (id == DARWIN_CONFIGD_GET_M) {
            val = darwin_configd_empty_dict_plist(&val_len);
        } else {
            val = darwin_configd_empty_array_plist(&val_len);
        }

        uint64_t mapped = 0;
        if (val && val_len) {
            int merr = darwin_configd_map_ool(task, val, val_len, &mapped);
            if (merr) return merr;
        }
        reply_size = darwin_configd_ool_reply(reply_buf, local, (int32_t)id, with_instance,
                                              mapped, (uint32_t)val_len, sc_status);
        if (capacity < reply_size || guest_copy_out(memory, receive_address, reply_buf, reply_size)) {
            if (mapped) {
                uint64_t msize = ((uint64_t)val_len + memory->page_size - 1) &
                                 ~(uint64_t)(memory->page_size - 1);
                darwin_mach_unmap(task, mapped, msize);
            }
            return capacity < reply_size ? MACH_RECEIVE_TOO_LARGE : MACH_RECEIVE_INVALID_DATA;
        }
        return DARWIN_KERN_SUCCESS;
    }

    int with_instance = (id == DARWIN_CONFIGD_ADD || id == DARWIN_CONFIGD_SET || id == DARWIN_CONFIGD_ADD_S);
    if (with_instance || id == DARWIN_CONFIGD_REMOVE || id == DARWIN_CONFIGD_SET_M ||
        id == DARWIN_CONFIGD_NOTIFY_ADD || id == DARWIN_CONFIGD_NOTIFY_REMOVE ||
        id == DARWIN_CONFIGD_NOTIFY_VIA_PORT || id == DARWIN_CONFIGD_NOTIFY_CANCEL ||
        id == DARWIN_CONFIGD_NOTIFY_SET || id == DARWIN_CONFIGD_NOTIFY_VIA_FD) {
        reply_size = darwin_configd_simple_reply(reply_buf, local, (int32_t)id, with_instance, DARWIN_SC_STATUS_OK);
        if (capacity < reply_size) return MACH_RECEIVE_TOO_LARGE;
        if (guest_copy_out(memory, receive_address, reply_buf, reply_size)) return MACH_RECEIVE_INVALID_DATA;
        return DARWIN_KERN_SUCCESS;
    }
    return DARWIN_KERN_NOT_SUPPORTED;
}

int darwin_bootstrap_deliver_reply(KernelTask *task, const DarwinHost *darwin,
                                          DarwinPort *reply, uint64_t address,
                                          uint32_t capacity, uint32_t options,
                                          const unsigned char *message) {
    DarwinMachHeader header;
    memcpy(&header, message, sizeof(header));
    if (header.size < sizeof(header)) return DARWIN_KERN_INVALID_ARGUMENT;
    size_t body = header.size - sizeof(header);
    DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), body);
    if (!packet) return DARWIN_KERN_NO_SPACE;
    packet->header = header;
    memcpy(packet->body, message + sizeof(header), body);
    memcpy(packet->audit, message + header.size + 5 * sizeof(uint32_t), sizeof(packet->audit));
    darwin_mach_enqueue(task, darwin, reply, packet);
    uint32_t size;
    return kernel_darwin_receive_message(task, darwin, reply, address, capacity, options, &size);
}

// libxpc retries a short MACH_RCV_LARGE buffer with a receive-only call. Keep
// the inline error on the reply port so the retry can consume it exactly once.
int darwin_bootstrap_error(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                                  DarwinPort *reply, uint32_t capacity, uint32_t options, int status) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    uint32_t pid = (uint32_t)kernel_getpid(task);
    uint32_t version = darwin_process_version(table, task->process->pid);
    unsigned char message[DARWIN_BOOTSTRAP_MESSAGE_MAX];
    darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version,
                                  DARWIN_MACH_PORT_NULL, status);
    return darwin_bootstrap_deliver_reply(task, darwin, reply, address, capacity, options, message);
}

static void copy_env_val(char *const *envp, size_t envc, const char *prefix,
                         char *out, size_t cap) {
    if (!out || cap < 2) return;
    out[0] = '\0';
    if (!envp) return;
    size_t plen = strlen(prefix);
    for (size_t i = 0; i < envc && envp[i]; ++i) {
        if (strncmp(envp[i], prefix, plen) == 0) {
            const char *val = envp[i] + plen;
            size_t len = strlen(val);
            if (len >= cap) len = cap - 1;
            memcpy(out, val, len);
            out[len] = '\0';
            return;
        }
    }
}

void kernel_darwin_set_env_meta(DarwinAbiState *state, char *const *envp, size_t envc) {
    if (!state) return;
    copy_env_val(envp, envc, "XPC_SERVICE_NAME=", state->xpc_service_name, sizeof(state->xpc_service_name));
    copy_env_val(envp, envc, "USER=", state->env_user, sizeof(state->env_user));
    copy_env_val(envp, envc, "TMPDIR=", state->env_tmpdir, sizeof(state->env_tmpdir));
}

// Spawn a guest rootfs Mach daemon or embedded bundle .xpc service on demand when
// bootstrap lookup misses active channels. Must be called with abi_lock held; unlocks
// while spawning/waiting and re-locks before returning the bound channel ID (or 0).
static uint32_t darwin_service_spawn_and_wait(KernelTask *task, const DarwinHost *darwin,
                                              KernelChannels *channels, const char *name,
                                              const char *exec_path, const char *extra_arg,
                                              const char *extra_env, int detach_stdio) {
    if (!task || !darwin || !darwin->spawn || !channels || !name || !name[0] || !exec_path || !exec_path[0])
        return 0;
    DarwinAbiState *state = kernel_darwin_state(task->process);

    // Deduplicate concurrent launch attempts for the same service within 5 seconds
    // (per-process), plus cross-process via an instance-wide "@launch:<name>" channel lock.
    int64_t now_i = kernel_clock_monotonic_ns();
    uint64_t now_ns = now_i > 0 ? (uint64_t)now_i : 0;
    int already_launching = 0;
    size_t slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < sizeof(state->xpc_launched) / sizeof(state->xpc_launched[0]); ++i) {
        if (state->xpc_launched[i].name[0] && strcmp(state->xpc_launched[i].name, name) == 0) {
            if (now_ns >= state->xpc_launched[i].launched_ns &&
                now_ns - state->xpc_launched[i].launched_ns < UINT64_C(120000000000)) {
                already_launching = 1;
            }
            slot = i;
            break;
        }
        if (state->xpc_launched[i].launched_ns < oldest) {
            oldest = state->xpc_launched[i].launched_ns;
            slot = i;
        }
    }
    char home_copy[256], user_copy[64], tmpdir_copy[256];
    memcpy(home_copy, state->home, sizeof(home_copy));
    memcpy(user_copy, state->env_user, sizeof(user_copy));
    memcpy(tmpdir_copy, state->env_tmpdir, sizeof(tmpdir_copy));
    if (!already_launching) {
        snprintf(state->xpc_launched[slot].name, sizeof(state->xpc_launched[slot].name), "%s", name);
        state->xpc_launched[slot].launched_ns = now_ns;
    }

    int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
    if (relock) kernel_darwin_abi_unlock(task->process);

    uint32_t lock_ch = 0;
    if (!already_launching) {
        char launch_key[128];
        snprintf(launch_key, sizeof(launch_key), "@launch:%.118s", name);
        KernelPidRecord pid_rec = {0};
        if (channels->table &&
            kernel_ptable_get(channels->table, task->process->pid, &pid_rec) == 0) {
            int64_t ch = kernel_channel_open_message(channels, task->process->pid, pid_rec.host);
            if (ch > 0) {
                if (kernel_channel_bind(channels, (uint32_t)ch, launch_key) == 0) {
                    lock_ch = (uint32_t)ch;
                } else {
                    kernel_channel_release(channels, (uint32_t)ch, task->process->pid);
                    already_launching = 1;
                }
            }
        }
        if (!already_launching && kernel_channel_lookup(channels, name)) {
            already_launching = 1;
        }
    }

    if (!already_launching) {
        GuestMemory *memory = task->process->memory;
        size_t page_sz = memory->page_size ? memory->page_size : 4096;
        if (page_sz < 4096) page_sz = 4096;
        GuestSyscall map_call = {.number = 222, .args = {0, page_sz, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t scratch = kernel_darwin_linux_syscall(task, &map_call).value;
        if (scratch > 0) {
            uint64_t base = (uint64_t)scratch;
            unsigned char page[4096];
            memset(page, 0, sizeof(page));
            size_t str_off = 256; // leave first 256 bytes for argv/envp pointer tables

            size_t path_len = strlen(exec_path) + 1;
            uint64_t path_va = base + str_off;
            if (str_off + path_len < sizeof(page)) {
                memcpy(page + str_off, exec_path, path_len);
                str_off += (path_len + 7u) & ~(size_t)7u;
            }

            char env_bufs[8][384];
            size_t env_count = 0;
            snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "XPC_SERVICE_NAME=%s", name);
            snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "XPC_FLAGS=0x1");
            snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "PATH=/usr/bin:/bin:/usr/sbin:/sbin");
            if (extra_env && extra_env[0])
                snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "%s", extra_env);
            if (home_copy[0])
                snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "HOME=%s", home_copy);
            if (user_copy[0])
                snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "USER=%s", user_copy);
            if (tmpdir_copy[0])
                snprintf(env_bufs[env_count++], sizeof(env_bufs[0]), "TMPDIR=%s", tmpdir_copy);

            uint64_t arg1_va = 0;
            if (extra_arg && extra_arg[0]) {
                size_t arg1_len = strlen(extra_arg) + 1;
                if (str_off + arg1_len < sizeof(page)) {
                    arg1_va = base + str_off;
                    memcpy(page + str_off, extra_arg, arg1_len);
                    str_off += (arg1_len + 7u) & ~(size_t)7u;
                }
            }

            uint64_t argv_ptrs[3] = {path_va, arg1_va, 0};
            uint64_t envp_ptrs[9] = {0};
            for (size_t i = 0; i < env_count; ++i) {
                size_t elen = strlen(env_bufs[i]) + 1;
                if (str_off + elen < sizeof(page)) {
                    envp_ptrs[i] = base + str_off;
                    memcpy(page + str_off, env_bufs[i], elen);
                    str_off += (elen + 7u) & ~(size_t)7u;
                }
            }
            memcpy(page + 0, argv_ptrs, sizeof(argv_ptrs));
            memcpy(page + 32, envp_ptrs, sizeof(envp_ptrs));
            if (!guest_copy_out(memory, base, page, sizeof(page))) {
                DarwinSpawnFileAction actions[3] = {
                    {.type = 0 /* DARWIN_SPAWN_OPEN */, .fd = 0, .flags_or_target = 0, .mode = 0, .path = "/dev/null"},
                    {.type = 3 /* DARWIN_SPAWN_INHERIT */, .fd = 1},
                    {.type = 3 /* DARWIN_SPAWN_INHERIT */, .fd = 2},
                };
                if (detach_stdio) {
                    actions[1] = (DarwinSpawnFileAction){
                        .type = 0, .fd = 1, .flags_or_target = 2, .mode = 0, .path = "/dev/null"};
                    actions[2] = (DarwinSpawnFileAction){
                        .type = 0, .fd = 2, .flags_or_target = 2, .mode = 0, .path = "/dev/null"};
                }
                DarwinSpawnRequest req = {
                    .exec = {path_va, base, base + 32, 0, 0, 0},
                    .flags = 0x4000, // POSIX_SPAWN_CLOEXEC_DEFAULT
                    .file_count = 3,
                    .files = actions,
                };
                int32_t parent_pid = task->process->pid;
                int64_t spawn_rc = darwin->spawn(task, &req);
                if (task->process->pid != parent_pid) {
                    // Newly-exec'd child process: do not unmap parent's scratch page,
                    // wait on parent's check-in loop, or release parent's launch lock.
                    return 0;
                }
                if (spawn_rc != 0 && darwin->trace_stderr && darwin->service_trace_enabled &&
                    darwin->service_trace_enabled()) {
                    char sb[256];
                    int sn = snprintf(sb, sizeof(sb), "vmia darwin-service-spawn name=%s path=%s rc=%lld\n",
                                      name, exec_path, (long long)spawn_rc);
                    if (sn > 0) darwin->trace_stderr(sb, (size_t)sn);
                }
            }
            GuestSyscall unmap_call = {.number = 215, .args = {base, page_sz, 0, 0, 0, 0}};
            (void)kernel_darwin_linux_syscall(task, &unmap_call);
        }
    }

    // Wait up to 90 seconds for the spawned service to check in (returns immediately once ready).
    uint32_t channel = 0;
    KernelThreadBlocker wait;
    kernel_blocker_init(&wait);
    for (int attempt = 0; attempt < 9000; ++attempt) {
        channel = kernel_channel_lookup(channels, name);
        if (channel) break;
        int64_t t = kernel_clock_monotonic_ns();
        if (t < 0) break;
        (void)kernel_blocker_wait_interruptible(&wait, t + INT64_C(10000000));
    }
    kernel_blocker_destroy(&wait);

    if (lock_ch) kernel_channel_release(channels, lock_ch, task->process->pid);
    if (relock) kernel_darwin_abi_lock(task->process);
    return channel;
}

static uint32_t darwin_xpc_bundle_try_launch(KernelTask *task, const DarwinHost *darwin,
                                             KernelProcessTable *table, KernelChannels *channels,
                                             uint32_t pid, const char *name) {
    if (!task || !darwin || !darwin->spawn || !table || !channels || !name || !name[0]) return 0;

    char caller_exe[DARWIN_PATH_MAX] = {0};
    if (kernel_ptable_darwin_pidpath(table, task->process->pid, (int32_t)pid,
                                     caller_exe, sizeof(caller_exe)) != 0 || !caller_exe[0])
        return 0;

    char exec_path[1024] = {0};
    if (!darwin_xpc_find_service_exec(task->process->files, caller_exe, name,
                                      exec_path, sizeof(exec_path)))
        return 0;

    return darwin_service_spawn_and_wait(task, darwin, channels, name, exec_path, NULL, NULL, 0);
}

static uint32_t darwin_rootfs_daemon_try_launch(KernelTask *task, const DarwinHost *darwin,
                                                KernelChannels *channels, const char *name) {
    if (!task || !darwin || !darwin->spawn || !channels || !name || !name[0]) return 0;
    static const struct {
        const char *service;
        const char *exec_path;
        const char *extra_arg;
        const char *extra_env;
    } kRootfsDaemons[] = {
        {"com.apple.system.notification_center", "/usr/sbin/notifyd", NULL, "ASL_DISABLE=1"},
        {"com.apple.frontboard.systemappservices",
         "/System/Library/CoreServices/UIKitSystem.app/Contents/MacOS/UIKitSystem",
         "system_app_start", NULL},
    };
    const char *exec_path = NULL;
    const char *extra_arg = NULL;
    const char *extra_env = NULL;
    for (size_t i = 0; i < sizeof(kRootfsDaemons) / sizeof(kRootfsDaemons[0]); ++i) {
        if (!strcmp(name, kRootfsDaemons[i].service)) {
            exec_path = kRootfsDaemons[i].exec_path;
            extra_arg = kRootfsDaemons[i].extra_arg;
            extra_env = kRootfsDaemons[i].extra_env;
            break;
        }
    }
    if (!exec_path || !task->process->files) return 0;
    // Never wait for or spawn a daemon from inside that same daemon executable
    // (e.g. UIKitSystem probing com.apple.frontboard.systemappservices before check_in).
    KernelProcessTable *ptable = kernel_cred_table(task->process);
    char caller_exe[DARWIN_PATH_MAX] = {0};
    if (ptable &&
        kernel_ptable_darwin_pidpath(ptable, task->process->pid, task->process->pid,
                                     caller_exe, sizeof(caller_exe)) == 0 &&
        strcmp(caller_exe, exec_path) == 0) {
        return 0;
    }
    char stat_path[KERNEL_PATH_MAX];
    if (snprintf(stat_path, sizeof(stat_path), "%s", exec_path) >= (int)sizeof(stat_path))
        return 0;
    KernelStat st = {0};
    if (kernel_files_stat_named(task->process->files, KERNEL_AT_FDCWD, stat_path, 0, &st, NULL, NULL, 0) != 0)
        return 0;
    return darwin_service_spawn_and_wait(task, darwin, channels, name, exec_path, extra_arg, extra_env, 1);
}

int darwin_bootstrap_rpc(KernelTask *task, const DarwinHost *darwin,
                               uint64_t send_address, uint64_t receive_address,
                               DarwinPort *reply, uint32_t sent, uint32_t capacity, uint32_t options) {
    assert(darwin); // the host's table: kernel_darwin_syscall's caller always passes one
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    unsigned char message[DARWIN_BOOTSTRAP_MESSAGE_MAX];
    if (sent > sizeof(message)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, send_address, message, sent)) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinMachHeader request;
    memcpy(&request, message, sizeof(request));
    if (request.id == DARWIN_BOOTSTRAP_REGISTER || request.id == DARWIN_BOOTSTRAP_REGISTER2) {
        const char *rname = NULL;
        uint32_t reg_port = 0;
        if (!darwin_bootstrap_register_request(message, sent, DARWIN_BOOTSTRAP, &rname, &reg_port))
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
        KernelProcessTable *rtable = kernel_cred_table(task->process);
        uint32_t rpid = (uint32_t)kernel_getpid(task);
        int rdec = kernel_ptable_check_darwin_sandbox(rtable, task->process->pid, (int32_t)rpid, -1,
                                                      DARWIN_SANDBOX_MACH_REGISTER,
                                                      DARWIN_SANDBOX_NAME_GLOBAL, rname, NULL);
        if (rdec && rdec != -LINUX_ENOSYS)
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_NOT_PRIVILEGED);
        Instance *rinst = task->process->instance;
        KernelChannels *rchan = rinst ? rinst->channels : NULL;
        DarwinPort *rport = darwin_port(state, reg_port);
        if (!rchan || !rname[0] || !rport || rport->kind != DARWIN_PORT_RECEIVE || !rport->send_refs)
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
        int rerr = darwin_mach_export(task, rport);
        if (!rerr) rerr = kernel_channel_bind(rchan, rport->channel, rname);
        int bstatus = 0;
        if (rerr == -LINUX_EEXIST) bstatus = DARWIN_BOOTSTRAP_SERVICE_ACTIVE;
        else if (rerr < 0) bstatus = DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
        size_t rsize = darwin_bootstrap_register_reply(message, reply->name, reply->sequence, bstatus);
        if (capacity < rsize) return MACH_RECEIVE_TOO_LARGE;
        if (guest_copy_out(memory, receive_address, message, rsize)) return MACH_RECEIVE_INVALID_DATA;
        ++reply->sequence;
        return 0;
    }
    const char *name;
    uint32_t user;
    if (!darwin_bootstrap_request(message, sent, DARWIN_BOOTSTRAP, &name, &user))
        return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                      DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);

    KernelProcessTable *table = kernel_cred_table(task->process);
    uint32_t pid = (uint32_t)kernel_getpid(task);
    int check_in = request.id == DARWIN_BOOTSTRAP_CHECK_IN || request.id == DARWIN_BOOTSTRAP_XPC_CHECK_IN;
    if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
        darwin->service_trace_enabled()) {
        char btr[256];
        int btn = snprintf(btr, sizeof(btr), "vmia darwin-bootstrap pid=%d op=%s id=0x%x name=%s\n",
                           task->process->pid, check_in ? "check_in" : "lookup", request.id, name);
        if (btn > 0) darwin->trace_stderr(btr, (size_t)btn);
    }
    // On macOS, launchd allows bootstrap_check_in for a daemon's own service without
    // requiring mach-register in its sandbox profile (e.g. com.apple.securityd.sb).
    if (!check_in) {
        int decision = kernel_ptable_check_darwin_sandbox(table, task->process->pid, (int32_t)pid, -1,
                                                          DARWIN_SANDBOX_MACH_LOOKUP,
                                                          DARWIN_SANDBOX_NAME_GLOBAL, name, NULL);
        if (decision && decision != -LINUX_ENOSYS)
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_NOT_PRIVILEGED);
    }
    Instance *instance = task->process->instance;
    KernelChannels *channels = instance ? instance->channels : NULL;
    if (check_in) {
        if (!channels || !name[0]) return DARWIN_KERN_INVALID_ARGUMENT;
        uint32_t right = darwin_receive_port(state, 0, 5, 0);
        if (!right) return DARWIN_KERN_NO_SPACE;
        DarwinPort *port = darwin_port(state, right);
        int error = darwin_mach_export(task, port);
        if (!error) error = kernel_channel_bind(channels, port->channel, name);
        if (!error) {
            size_t size = darwin_bootstrap_check_in_reply(message, reply->name, reply->sequence, right);
            if (capacity < size) error = MACH_RECEIVE_TOO_LARGE;
            else if (guest_copy_out(memory, receive_address, message, size)) error = MACH_RECEIVE_INVALID_DATA;
        }
        if (!error) {
            ++reply->sequence;
            return 0;
        }
        darwin_mach_clear(state, darwin, port);
        darwin_port_clear(state, port);
        if (error == -LINUX_EEXIST)
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_SERVICE_ACTIVE);
        return error < 0 ? DARWIN_KERN_NO_SPACE : error;
    }
    uint32_t channel = channels && (request.id == DARWIN_BOOTSTRAP_LOOKUP ||
                                    request.id == DARWIN_BOOTSTRAP_XPC_LOOKUP)
                           ? kernel_channel_lookup(channels, name) : 0;
    if (channel) {
        state->channels = channels;
        state->memory_instance = instance;
        uint32_t right = darwin_mach_import_send(state, channel);
        if (!right) return DARWIN_KERN_NO_SPACE;
        uint32_t version = darwin_process_version(table, task->process->pid);
        size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version, right, 0);
        if (capacity < size || guest_copy_out(memory, receive_address, message, size)) {
            DarwinPort *port = darwin_port(state, right);
            --port->send_refs;
            darwin_mach_forget_unreferenced(state, port);
            return capacity < size ? MACH_RECEIVE_TOO_LARGE : MACH_RECEIVE_INVALID_DATA;
        }
        ++reply->sequence;
        return 0;
    }
    enum {
        ROUTE_MACH = 1u << 0,
        ROUTE_XPC = 1u << 1,
        ROUTE_BOTH = ROUTE_MACH | ROUTE_XPC,
        ROUTE_FALLBACK_NO_HOST_GFX = 1u << 2,
    };
    typedef struct {
        const char *name;
        uint32_t flags;
        uint8_t port_kind;
        uint32_t variant;
        uint32_t (*open)(DarwinAbiState *state);
    } DarwinBuiltinRoute;
    static const DarwinBuiltinRoute kBuiltinRoutes[] = {
        {"com.apple.SystemConfiguration.configd", ROUTE_MACH, 0, 0, darwin_configd_port},
        {"com.apple.SystemConfiguration.configd_sim", ROUTE_MACH, 0, 0, darwin_configd_port},
        {"com.apple.SystemConfiguration.NetworkInformation", ROUTE_BOTH, DARWIN_PORT_NWI, 0u, NULL},
        {"com.apple.SystemConfiguration.NetworkInformation_sim", ROUTE_BOTH, DARWIN_PORT_NWI, 0u, NULL},
        {"com.apple.FSEvents", ROUTE_MACH, 0, 0, darwin_fsevents_port},
        {"com.apple.dnssd.service", ROUTE_BOTH, 0, 0, darwin_dnssd_port},
        {"com.apple.cfprefsd.daemon", ROUTE_BOTH, DARWIN_PORT_CFPREFSD, 1u, NULL},
        {"com.apple.cfprefsd.agent", ROUTE_BOTH, DARWIN_PORT_CFPREFSD, 0u, NULL},
        {"com.apple.system.opendirectoryd.libinfo", ROUTE_BOTH, DARWIN_PORT_LIBINFO, 0u, NULL},
        {"com.apple.lsd.modifydb", ROUTE_BOTH, DARWIN_PORT_LSD, DARWIN_LSD_MODIFYDB, NULL},
        {"com.apple.lsd.open", ROUTE_BOTH, DARWIN_PORT_LSD, DARWIN_LSD_OPEN, NULL},
        {"com.apple.lsd.mapdb", ROUTE_BOTH, DARWIN_PORT_LSD, DARWIN_LSD_MAPDB, NULL},
        {"com.apple.coreservices.quarantine-resolver", ROUTE_BOTH, DARWIN_PORT_LSD, DARWIN_LSD_QRES, NULL},
        {"com.apple.pasteboard.1", ROUTE_BOTH, DARWIN_PORT_PASTEBOARD, 0u, NULL},
        {"com.apple.trustd", ROUTE_BOTH, DARWIN_PORT_TRUSTD, 1u, NULL},
        {"com.apple.trustd.agent", ROUTE_BOTH, DARWIN_PORT_TRUSTD, 0u, NULL},
        {"com.apple.runningboard", ROUTE_BOTH, DARWIN_PORT_RUNNINGBOARD, 1u, NULL},
        {"com.apple.secinitd", ROUTE_BOTH, DARWIN_PORT_SECINITD, 1u, NULL},
        {"com.apple.containermanagerd", ROUTE_BOTH, DARWIN_PORT_CONTAINERMANAGERD, 1u, NULL},
        {"com.apple.containermanagerd.system", ROUTE_BOTH, DARWIN_PORT_CONTAINERMANAGERD, 1u, NULL},
        {"com.apple.bsd.dirhelper", ROUTE_MACH, 0, 0, darwin_dirhelper_port},
        {"com.apple.hiservices-xpcservice", ROUTE_XPC, DARWIN_PORT_XPC_STUB, 0u, NULL},
        {"com.apple.coreservices.launchservicesd", ROUTE_BOTH | ROUTE_FALLBACK_NO_HOST_GFX, DARWIN_PORT_LSD, DARWIN_LSD_LAUNCHSERVICESD, NULL},
        {"com.apple.windowserver.active", ROUTE_MACH | ROUTE_FALLBACK_NO_HOST_GFX, 0, 0, darwin_windowserver_port},
        {"com.apple.CARenderServer", ROUTE_MACH | ROUTE_FALLBACK_NO_HOST_GFX, 0, 0, darwin_carenderserver_port},
    };
    uint32_t req_kind = (request.id == DARWIN_BOOTSTRAP_LOOKUP) ? ROUTE_MACH
                        : (request.id == DARWIN_BOOTSTRAP_XPC_LOOKUP) ? ROUTE_XPC : 0u;
    int host_gfx = darwin && darwin->service_has_graphics && darwin->service_has_graphics();
    uint32_t builtin_right = 0;
    for (size_t i = 0; i < sizeof(kBuiltinRoutes) / sizeof(kBuiltinRoutes[0]); ++i) {
        const DarwinBuiltinRoute *r = &kBuiltinRoutes[i];
        if (!(r->flags & req_kind)) continue;
        if ((r->flags & ROUTE_FALLBACK_NO_HOST_GFX) && host_gfx) continue;
        if (strcmp(name, r->name) != 0) continue;
        builtin_right = r->open ? r->open(state)
                                : darwin_xpc_service_port(state, r->port_kind, r->variant);
        if (!builtin_right) return DARWIN_KERN_NO_SPACE;
        break;
    }
    if (builtin_right) {
        uint32_t version = darwin_process_version(table, task->process->pid);
        size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version, builtin_right, 0);
        if (capacity < size || guest_copy_out(memory, receive_address, message, size)) {
            DarwinPort *port = darwin_port(state, builtin_right);
            if (port) darwin_port_clear(state, port);
            return capacity < size ? MACH_RECEIVE_TOO_LARGE : MACH_RECEIVE_INVALID_DATA;
        }
        ++reply->sequence;
        return 0;
    }
    uint32_t endpoint = 0, service_flags = 0;
    int status = DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
    if ((request.id == DARWIN_BOOTSTRAP_LOOKUP || request.id == DARWIN_BOOTSTRAP_XPC_LOOKUP) &&
        channels && darwin && darwin->spawn) {
        uint32_t reply_name = reply->name;
        int32_t caller_pid = task->process->pid;
        uint32_t launched_ch = 0;
        if (request.id == DARWIN_BOOTSTRAP_XPC_LOOKUP)
            launched_ch = darwin_xpc_bundle_try_launch(task, darwin, table, channels, pid, name);
        if (!launched_ch && task->process->pid == caller_pid)
            launched_ch = darwin_rootfs_daemon_try_launch(task, darwin, channels, name);
        if (task->process->pid != caller_pid) return 0;
        reply = darwin_port(state, reply_name);
        if (!reply || reply->kind != DARWIN_PORT_RECEIVE) return DARWIN_KERN_INVALID_RIGHT;
        if (launched_ch) {
            state->channels = channels;
            state->memory_instance = instance;
            uint32_t right = darwin_mach_import_send(state, launched_ch);
            if (!right) return DARWIN_KERN_NO_SPACE;
            uint32_t version = darwin_process_version(table, task->process->pid);
            size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version, right, 0);
            if (capacity < size || guest_copy_out(memory, receive_address, message, size)) {
                DarwinPort *port = darwin_port(state, right);
                --port->send_refs;
                darwin_mach_forget_unreferenced(state, port);
                return capacity < size ? MACH_RECEIVE_TOO_LARGE : MACH_RECEIVE_INVALID_DATA;
            }
            ++reply->sequence;
            return 0;
        }
    }
    if (darwin_external_service_allowed(task) && darwin->service_lookup && darwin->service_release)
        status = darwin->service_lookup(name, user, &endpoint, &service_flags);
    // An XPC-domain lookup (0x40000324) expects an XPC connection-capable service;
    // returning a legacy non-connection Mach port (e.g. com.apple.fonts) hangs libxpc.
    if (!status && request.id == DARWIN_BOOTSTRAP_XPC_LOOKUP &&
        !(service_flags & DARWIN_SERVICE_FLAG_CONNECTIONS)) {
        darwin->service_release(endpoint);
        endpoint = 0;
        status = DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
    }
    if (status) return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options, status);
    DarwinPort *port = darwin_import_service(state, darwin, service_flags, endpoint);
    if (!port) return DARWIN_KERN_NO_SPACE;
    uint32_t version = darwin_process_version(table, task->process->pid);
    size_t size = darwin_bootstrap_lookup_reply(message, reply->name, reply->sequence, pid, version,
                                               port->name, 0);
    int result = capacity < size ? 0x10004004 : // MACH_RCV_TOO_LARGE
                 guest_copy_out(memory, receive_address, message, size) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    if (!result) ++reply->sequence;
    darwin_finish_import(state, port, darwin, result);
    return result;
}

int darwin_clock_time_rpc(const GuestMemory *memory, uint64_t address, uint32_t clock,
                                 uint32_t local, uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(DarwinClockTimeReply))
        return DARWIN_KERN_INVALID_ARGUMENT;
    int64_t now = clock == DARWIN_SYSTEM_CLOCK ? kernel_clock_monotonic_ns() : kernel_clock_realtime_ns();
    if (now < 0 || now / 1000000000 > UINT32_MAX) return DARWIN_KERN_NOT_SUPPORTED;
    DarwinClockTimeReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinClockTimeReply, trailer_type),
                   .local_port = local, .id = 1100},
        .ndr = {[4] = 1}, .seconds = (uint32_t)(now / 1000000000),
        .nanoseconds = (int32_t)(now % 1000000000), .trailer_size = 8,
    };
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

uint64_t kernel_darwin_recover_pc(KernelTask *task, uint64_t pc) {
    if (!__atomic_exchange_n(&kernel_darwin_thread(task)->restart_pending, 0, __ATOMIC_ACQ_REL)) return pc;
    const DarwinAbiState *state = kernel_darwin_state(task->process);
    uint32_t count = __atomic_load_n(&state->restartable_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; ++i) {
        DarwinRestartableRange range = state->restartable[i];
        if (pc > range.location && pc < range.location + range.length)
            return range.location + range.recovery_offset;
    }
    return pc;
}

static int darwin_restartable_sync(KernelTask *task, const DarwinHost *darwin) {
    KernelProcess *process = task->process;
    DarwinAbiState *state = kernel_darwin_state(process);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (!state->restartable_count || (process->tasks == task && !task->next_task)) {
        kernel_lock_release(task);
        return DARWIN_KERN_SUCCESS;
    }
    if (!darwin->thread_rendezvous) {
        kernel_lock_release(task);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (state->restartable_sync) {
        kernel_lock_release(task);
        return DARWIN_KERN_ALREADY_WAITING;
    }
    state->restartable_sync = 1;
    for (KernelTask *thread = process->tasks; thread; thread = thread->next_task)
        if (thread != task) __atomic_store_n(&kernel_darwin_thread(thread)->restart_pending, 1, __ATOMIC_RELEASE);
    kernel_lock_release(task);

    int result = darwin->thread_rendezvous(task);

    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (result != DARWIN_KERN_SUCCESS) {
        for (KernelTask *thread = process->tasks; thread; thread = thread->next_task)
            if (thread != task) __atomic_store_n(&kernel_darwin_thread(thread)->restart_pending, 0, __ATOMIC_RELEASE);
    }
    state->restartable_sync = 0;
    kernel_lock_release(task);
    return result;
}

int darwin_restartable_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t local, uint32_t id,
                                  uint32_t sent, uint32_t capacity) {
    const KernelProcess *process = task->process;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    DarwinRestartableRange ranges[sizeof(state->restartable) / sizeof(state->restartable[0])];
    uint32_t count = 0;
    if (id == 8000) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        int single_and_empty = (process->tasks == task && !task->next_task) && !state->restartable_count;
        kernel_lock_release(task);
        if (!single_and_empty) return DARWIN_KERN_NOT_SUPPORTED;
        if (sent < sizeof(DarwinRestartableRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
        DarwinRestartableRequest request;
        if (guest_copy_in(process->memory, address, &request, sizeof(request)))
            return DARWIN_KERN_INVALID_ADDRESS;
        count = request.count;
        if (!count || count > sizeof(ranges) / sizeof(ranges[0]) ||
            sent != sizeof(request) + count * sizeof(ranges[0]))
            return DARWIN_KERN_INVALID_ARGUMENT;
        if (guest_copy_in(process->memory, address + sizeof(request), ranges, count * sizeof(ranges[0])))
            return DARWIN_KERN_INVALID_ADDRESS;
        for (uint32_t i = 0; i < count; ++i) {
            DarwinRestartableRange range = ranges[i];
            if (range.flags || range.length > 4096 || range.recovery_offset > 4096 ||
                ((range.location | range.recovery_offset) & 3) ||
                !guest_user_range((GuestAddress){range.location}, 4097))
                return DARWIN_KERN_INVALID_ARGUMENT;
            for (uint32_t j = 0; j < i; ++j)
                if (range.location < ranges[j].location + ranges[j].length &&
                    ranges[j].location < range.location + range.length)
                    return DARWIN_KERN_INVALID_ARGUMENT;
        }
    } else if (sent != sizeof(DarwinMachHeader)) {
        return DARWIN_KERN_INVALID_ARGUMENT;
    }
    DarwinMachStatusReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                   .local_port = local, .id = (int32_t)id + 100},
        .ndr = {[4] = 1}, .trailer_size = 8,
    };
    if (id == 8001) reply.result = darwin_restartable_sync(task, darwin);
    if (count) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (process->tasks != task || task->next_task || state->restartable_count) {
            kernel_lock_release(task);
            return DARWIN_KERN_NOT_SUPPORTED;
        }
        memcpy(state->restartable, ranges, count * sizeof(ranges[0]));
        __atomic_store_n(&state->restartable_count, count, __ATOMIC_RELEASE);
        kernel_lock_release(task);
    }
    if (guest_copy_out(process->memory, address, &reply, sizeof(reply)))
        return DARWIN_KERN_INVALID_ADDRESS;
    return DARWIN_KERN_SUCCESS;
}


#pragma pack(push, 4)
typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor entry;
    uint8_t ndr[8];
    uint64_t address, size, mask;
    uint32_t flags;
    uint64_t offset;
    uint32_t copy, protection, maximum, inheritance;
} DarwinMemoryEntryRequest;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor task;
    uint8_t ndr[8];
    uint64_t target, size, mask;
    uint32_t flags;
    uint64_t source;
    uint32_t copy, inheritance;
} DarwinRemapRequest;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint64_t address;
    uint32_t protection, maximum, trailer_type, trailer_size;
} DarwinRemapReply;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint64_t address;
    uint32_t trailer_type, trailer_size;
} DarwinMemoryEntryReply;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor parent;
    uint8_t ndr[8];
    uint64_t size, address;
    uint32_t permission;
} DarwinMakeEntryRequest;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachPortDescriptor entry;
    uint8_t ndr[8];
    uint64_t size;
    uint32_t trailer_type, trailer_size;
} DarwinMakeEntryReply;
#pragma pack(pop)

_Static_assert(sizeof(DarwinMemoryEntryRequest) == 100, "Darwin mach_vm_map request");
_Static_assert(sizeof(DarwinMemoryEntryReply) == 52, "Darwin mach_vm_map reply");
_Static_assert(sizeof(DarwinRemapRequest) == 92, "Darwin mach_vm_remap request");
_Static_assert(sizeof(DarwinRemapReply) == 60, "Darwin mach_vm_remap reply");
_Static_assert(sizeof(DarwinMakeEntryRequest) == 68, "Darwin mach_make_memory_entry_64 request");
_Static_assert(sizeof(DarwinMakeEntryReply) == 64, "Darwin mach_make_memory_entry_64 reply");

enum { VM_INHERIT_COPY = 1, VM_INHERIT_NONE = 2, LINUX_MADV_DONTFORK = 10 };

static int darwin_vm_status(const GuestMemory *memory, uint64_t address, DarwinMachHeader header, int status) {
    header.size = offsetof(DarwinMachStatusReply, trailer_type);
    DarwinMachStatusReply reply = {.header = header, .ndr = {[4] = 1}, .result = status, .trailer_size = 8};
    return guest_copy_out(memory, address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

static int darwin_vm_no_inherit(KernelTask *task, uint64_t address, uint64_t size,
                               unsigned restrictions) {
    GuestSyscall advice = {.number = 233, .args = {address, size, LINUX_MADV_DONTFORK}};
    if (kernel_darwin_linux_syscall(task, &advice).value) return DARWIN_KERN_NOT_SUPPORTED;
    // The syscall dropped its MM lock before returning. Mach's ABI lock does
    // not serialize region replacement against a sibling's BSD mmap/munmap.
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int error = mm_record_restrict(task->process->memory, address, size, GUEST_DONTFORK | restrictions);
    kernel_lock_narrow(task, held);
    return error ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
}

int64_t darwin_map_shareable(KernelTask *task, const DarwinHost *darwin, uint64_t size) {
    Instance *instance = task->process->instance;
    kernel_instance_reap_backings(instance);
    int64_t handle;
    if (host_memory_create(size, &handle)) return -LINUX_ENOMEM;
    void *view = host_memory_map(handle, size);
    int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
    host_memory_unmap(view, size);
    MmSource source = {.host_file = handle, .writable = 1};
    KernelObjectId object = {0};
    if (!error) error = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                               size, &source.object, &object);
    int64_t address = error ? error : darwin->map_shared_object(&source, 0, size, DARWIN_PROT_DEFAULT);
    host_memory_close(handle);
    if (address < 0) {
        kernel_objects_unlisted(task->process->memory, object);
        kernel_instance_reap_backings(instance);
    }
    return address;
}

static int darwin_map_anonymous(KernelTask *task, const DarwinHost *darwin,
                                const DarwinMemoryEntryRequest *request, DarwinMemoryEntryReply *reply) {
    GuestMemory *memory = task->process->memory;
    const uint64_t mask = memory->page_size - 1;
    const uint32_t flags = request->flags & ~(uint32_t)(DARWIN_VM_ALIAS_MASK | DARWIN_VM_FLAGS_MTE);
    const int anywhere_flags = flags == DARWIN_VM_FLAGS_ANYWHERE ||
                               flags == (DARWIN_VM_FLAGS_ANYWHERE | DARWIN_VM_FLAGS_PURGABLE);
    const int no_inherit_rw = anywhere_flags &&
        request->protection == DARWIN_PROT_DEFAULT &&
        (request->maximum == DARWIN_PROT_DEFAULT || request->maximum == DARWIN_PROT_ALL) &&
        request->inheritance == VM_INHERIT_NONE;
    const int valid_prot = !(request->protection & ~DARWIN_PROT_DEFAULT) &&
        !(request->maximum & ~DARWIN_PROT_ALL) && (request->protection & ~request->maximum) == 0;
    const int copy_anywhere = anywhere_flags && valid_prot && request->maximum &&
        request->inheritance == VM_INHERIT_COPY;
    // An alignment mask above the page size, up to 16 GiB: map more than asked and trim.
    const int align_mask = copy_anywhere && (request->mask & ~mask) && (request->mask & mask) == mask &&
        request->mask < (1ULL << 34) && (request->mask & (request->mask + 1ULL)) == 0;
    const int overwrite = (flags == DARWIN_VM_FLAGS_OVERWRITE ||
                           flags == (DARWIN_VM_FLAGS_OVERWRITE | DARWIN_VM_FLAGS_PURGABLE)) &&
        valid_prot &&
        (request->inheritance == VM_INHERIT_COPY || request->inheritance == VM_INHERIT_NONE);
    const int guard = (!flags || flags == DARWIN_VM_FLAGS_ANYWHERE) && !request->protection &&
        !request->maximum && request->inheritance == VM_INHERIT_COPY;
    if (((request->mask & ~mask) && !align_mask) || request->offset || request->copy ||
        (!guard && !no_inherit_rw && !copy_anywhere && !overwrite))
        return DARWIN_KERN_NOT_SUPPORTED;
    if (!request->size || request->size > INT64_MAX - mask) return DARWIN_KERN_INVALID_ARGUMENT;
    const uint64_t size = (request->size + mask) & ~mask;
    if (overwrite || copy_anywhere) {
        if (overwrite && (!request->address || (request->address & mask) ||
                          !guest_user_range((GuestAddress){request->address}, size)))
            return DARWIN_KERN_INVALID_ADDRESS;
        uint64_t map_addr = overwrite ? request->address : 0;
        uint64_t map_flags = 2 | LINUX_MAP_ANONYMOUS | (overwrite ? DARWIN_MAP_FIXED : 0);
        const uint64_t slack = align_mask ? request->mask + 1ULL : 0;
        if (size > (uint64_t)INT64_MAX - slack) return DARWIN_KERN_NO_SPACE;
        int64_t mapped = -LINUX_ENOSYS;
        if (slack && !overwrite) {
            const uint64_t map_args[6] = {map_addr, size, request->protection, map_flags, UINT64_MAX, 0};
            mapped = kernel_mem_map_aligned(task, map_args, slack);
        }
        if (mapped == -LINUX_ENOSYS) {
            GuestSyscall map = {.number = 222, .args = {map_addr, size + slack, request->protection,
                                        map_flags, UINT64_MAX, 0}};
            mapped = kernel_darwin_linux_syscall(task, &map).value;
            if (mapped >= 0 && slack) {
                const uint64_t base = (uint64_t)mapped, aligned = (base + slack - 1ULL) & ~(slack - 1ULL);
                if (aligned > base) darwin_mach_unmap(task, base, aligned - base);
                if (base + slack > aligned) darwin_mach_unmap(task, aligned + size, base + slack - aligned);
                mapped = (int64_t)aligned;
            }
        }
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        unsigned restrictions = (request->maximum & 4u) ? 0 : GUEST_NO_EXEC;
        if (!request->maximum) restrictions |= GUEST_NO_ACCESS;
        if (request->inheritance == VM_INHERIT_NONE) {
            int result = darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions);
            if (result) {
                darwin_mach_unmap(task, (uint64_t)mapped, size);
                return result;
            }
        }
        reply->address = (uint64_t)mapped;
        return DARWIN_KERN_SUCCESS;
    }
    if (no_inherit_rw) {
        // Fresh anonymous non-inherited RW mappings use a shareable backing so a named entry
        // can expose the same pages later, with independent receive-side protection.
        Instance *instance = task->process->instance;
        int64_t mapped;
        if (memory->objects && instance && instance->hold_handle && instance->release_handle &&
            darwin->map_shared_object) {
            mapped = darwin_map_shareable(task, darwin, size);
        } else {
            GuestSyscall map = {.number = 222, .args = {request->address, size, request->protection,
                                        2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            mapped = kernel_darwin_linux_syscall(task, &map).value;
        }
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        unsigned restrictions = request->maximum == DARWIN_PROT_DEFAULT ? GUEST_NO_EXEC : 0;
        int result = darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions);
        if (result) darwin_mach_unmap(task, (uint64_t)mapped, size);
        else reply->address = (uint64_t)mapped;
        kernel_instance_reap_backings(instance);
        return result;
    }
    if (!flags && (!request->address || (request->address & mask) ||
                   !guest_user_range((GuestAddress){request->address}, size)))
        return DARWIN_KERN_INVALID_ADDRESS;
    uint64_t address = request->address;
    const int exact = !flags && !memory->window && darwin->reserve_guard_at && darwin->release_guard_at;
    if (exact) {
        kernel_lock_acquire(task, KSYS_LOCK_MM_WRITE);
        int result = mm_range_free(memory, address, size) ? darwin->reserve_guard_at(memory, address, size)
                                                          : DARWIN_KERN_NO_SPACE;
        if (result) {
            kernel_lock_release(task);
            return result;
        }
    } else {
        if (!flags) {
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int available = mm_range_free(memory, address, size);
            kernel_lock_release(task);
            if (!available) return DARWIN_KERN_NO_SPACE;
        }
        // With a hint, a host can return a different address without replacing any mapping.
        uint64_t map_flags = 2 | LINUX_MAP_ANONYMOUS | (!flags && memory->window ? DARWIN_MAP_FIXED : 0);
        GuestSyscall map = {.number = 222, .args = {address, size, 0, map_flags, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        if (!flags && (uint64_t)mapped != address) {
            darwin_mach_unmap(task, (uint64_t)mapped, size);
            return DARWIN_KERN_NO_SPACE;
        }
        address = (uint64_t)mapped;
        kernel_lock_acquire(task, KSYS_LOCK_MM_WRITE);
    }
    int error = mm_record_map(memory, address, size, GUEST_ANONYMOUS | GUEST_NO_ACCESS);
    if (error && exact) darwin->release_guard_at(memory, address, size);
    kernel_lock_release(task);
    if (error) {
        if (!exact) darwin_mach_unmap(task, address, size);
        return DARWIN_KERN_NO_SPACE;
    }
    reply->address = address;
    return DARWIN_KERN_SUCCESS;
}

// KERNEL_OBJECT_BACKED_MEMORY key[1] layout:
//   bit   0     : read-only ceiling (1 = RO, 0 = RW)
//   bits  1..47 : page-aligned backing size
//   bits 48..63 : sub-page data_offset from MAP_MEM_USE_DATA_ADDR (0..65535)
enum { DARWIN_BACKED_MEM_DATA_OFF_SHIFT = 48 };
static const uint64_t DARWIN_BACKED_MEM_SIZE_MASK = ((UINT64_C(1) << 48) - UINT64_C(2));

static int darwin_map_named(KernelTask *task, const DarwinHost *darwin,
                            KernelObjectId object, const DarwinMemoryEntryRequest *request, uint64_t *address) {
    enum { VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_IS_MASK = 0x40, VM_INHERIT_SHARE = 0, VM_INHERIT_COPY = 1,
           VM_FLAGS_RETURN_DATA_ADDR = 0x100000 };
    const uint64_t mask = task->process->memory->page_size - 1;
    uint32_t prot = request->protection & ~(uint32_t)VM_PROT_IS_MASK;
    uint32_t max_prot = request->maximum & ~(uint32_t)VM_PROT_IS_MASK;
    if ((prot | max_prot) & ~(VM_PROT_READ | VM_PROT_WRITE)) return DARWIN_KERN_INVALID_RIGHT;
    if (prot & ~max_prot) return DARWIN_KERN_PROTECTION_FAILURE;
    if ((request->mask & ~mask) ||
        (request->inheritance != VM_INHERIT_NONE && request->inheritance != VM_INHERIT_SHARE &&
         request->inheritance != VM_INHERIT_COPY) ||
        (request->flags & ~((uint32_t)DARWIN_VM_ALIAS_MASK | VM_FLAGS_RETURN_DATA_ADDR)) != DARWIN_VM_FLAGS_ANYWHERE)
        return DARWIN_KERN_NOT_SUPPORTED;
    Instance *instance = task->process->instance;
    KernelObjectKey key;
    if (!instance || !instance->fetch_handle || !darwin || !darwin->map_shared_object ||
        kernel_object_key(instance->objects, object, &key) || key.kind != KERNEL_OBJECT_BACKED_MEMORY)
        return DARWIN_KERN_INVALID_RIGHT;
    uint64_t backing_size = key.key[1] & DARWIN_BACKED_MEM_SIZE_MASK;
    int entry_ro = (key.key[1] & 1ULL) != 0;
    uint64_t data_offset = (key.key[1] >> DARWIN_BACKED_MEM_DATA_OFF_SHIFT) & 0xFFFFULL;
    uint64_t eff_off = (request->flags & VM_FLAGS_RETURN_DATA_ADDR) ? data_offset : 0ULL;
    if (!request->size || request->size > UINT64_MAX - mask - eff_off || (request->offset & mask))
        return DARWIN_KERN_INVALID_ARGUMENT;
    uint64_t size = (eff_off + request->size + mask) & ~mask;
    int is_mask = ((request->protection | request->maximum) & VM_PROT_IS_MASK) != 0;
    if (request->offset > backing_size || size > backing_size - request->offset) return DARWIN_KERN_INVALID_ARGUMENT;
    if (entry_ro) {
        if (!is_mask && (prot & VM_PROT_WRITE)) return DARWIN_KERN_INVALID_RIGHT;
        prot &= ~(uint32_t)VM_PROT_WRITE;
        max_prot &= ~(uint32_t)VM_PROT_WRITE;
    }
    int want_write = !entry_ro && (max_prot & VM_PROT_WRITE) != 0;
    int64_t handle;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return DARWIN_KERN_INVALID_RIGHT;
    int64_t mapped = -1;
    if (request->copy) {
        GuestSyscall call = {.number = 222, .args = {0, size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        mapped = kernel_darwin_linux_syscall(task, &call).value;
        if (mapped >= 0) {
            void *view = host_memory_map(handle, request->offset + size);
            int cerr = !view || guest_copy_out(task->process->memory, (uint64_t)mapped,
                                               (const uint8_t *)view + request->offset, size);
            if (view) host_memory_unmap(view, request->offset + size);
            if (!cerr && prot != 3) {
                GuestSyscall mprot = {.number = 226, .args = {(uint64_t)mapped, size, prot}};
                if (kernel_darwin_linux_syscall(task, &mprot).value < 0) cerr = 1;
            }
            if (cerr) {
                darwin_mach_unmap(task, (uint64_t)mapped, size);
                mapped = -1;
            }
        }
    } else {
        const MmSource source = {.host_file = handle, .writable = (unsigned)want_write,
                                 .shared_no_write = !want_write, .object = key};
        mapped = darwin->map_shared_object(&source, request->offset, size, prot);
    }
    host_memory_close(handle);
    if (mapped < 0) return DARWIN_KERN_NO_SPACE;
    unsigned restrictions = GUEST_NO_EXEC | (max_prot ? 0 : GUEST_NO_ACCESS);
    int result = request->inheritance == VM_INHERIT_NONE ?
                 darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions) : 0;
    if (result) darwin_mach_unmap(task, (uint64_t)mapped, size);
    else *address = (uint64_t)mapped + eff_off;
    return result;
}

typedef struct {
    const DarwinHost *host;
    GuestMemory *memory;
    uint64_t destination, source, size;
} DarwinSharedEntryMapping;

static int darwin_remap_entry_backing(void *context) {
    const DarwinSharedEntryMapping *mapping = context;
    uint32_t maximum;
    return mapping->host->remap_shared(mapping->memory, mapping->destination, mapping->source,
                                       mapping->size, &maximum);
}

// Copies `size` guest bytes to `view`, a sparse backing that reads as zeros: a block of zeros is not
// written, so that the backing takes no page for it.
static int darwin_copy_in_sparse(const GuestMemory *memory, uint64_t address, void *view, uint64_t size) {
    static const unsigned char zeros[4096];
    unsigned char block[sizeof(zeros)];
    for (uint64_t at = 0; at < size;) {
        size_t chunk = size - at < sizeof(block) ? (size_t)(size - at) : sizeof(block);
        if (guest_copy_in(memory, address + at, block, chunk)) return -1;
        if (memcmp(block, zeros, chunk)) memcpy((unsigned char *)view + at, block, chunk);
        at += chunk;
    }
    return 0;
}

static int darwin_make_entry_locked(KernelTask *task, const DarwinHost *darwin,
                                    uint64_t request_address, uint64_t response_address, uint32_t local,
                                    uint32_t sent, uint32_t capacity, DarwinSharedEntryMapping *mapping) {
    enum {
        VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_COPY = 0x10, VM_PROT_IS_MASK = 0x40,
        MAP_MEM_NAMED_CREATE = 0x020000, MAP_MEM_PURGABLE = 0x040000,
        MAP_MEM_USE_DATA_ADDR = 0x100000, MAP_MEM_VM_COPY = 0x200000, MAP_MEM_VM_SHARE = 0x400000,
        MAP_MEM_LEDGER_TAGGED = 0x002000,
    };
    GuestMemory *memory = task->process->memory;
    DarwinMakeEntryRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinMakeEntryReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, request_address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){response_address}, sizeof(DarwinMakeEntryReply), GUEST_WRITE) !=
            sizeof(DarwinMakeEntryReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.parent.type || request.parent.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    DarwinMachHeader header = {.bits = MACH_MOVE_SEND_ONCE << 8, .local_port = local, .id = request.header.id + 100};
    const uint32_t allowed_perm = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY | VM_PROT_IS_MASK |
                                  MAP_MEM_NAMED_CREATE | MAP_MEM_PURGABLE |
                                  MAP_MEM_USE_DATA_ADDR | MAP_MEM_VM_COPY | MAP_MEM_VM_SHARE | MAP_MEM_LEDGER_TAGGED;
    if (request.parent.name || (request.permission & ~allowed_perm)) {
        if (darwin && darwin->diag_log)
            darwin->diag_log("make_entry_unsup", request.permission, request.parent.name, (int64_t)request.size);
        return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NOT_SUPPORTED);
    }
    const uint64_t mask = memory->page_size - 1;
    Instance *instance = task->process->instance;
    if (!instance || !request.size || request.size > UINT64_MAX - mask)
        return darwin_vm_status(memory, response_address, header, DARWIN_KERN_INVALID_ARGUMENT);
    uint64_t page_offset = (request.permission & MAP_MEM_USE_DATA_ADDR) ? (request.address & mask) : 0;
    uint64_t base_address = request.address - page_offset;
    uint64_t aligned_size = (page_offset + request.size + mask) & ~mask;
    uint64_t ro_bit = (request.permission & VM_PROT_WRITE) ? 0ULL : 1ULL;
    uint64_t data_off_bits = (page_offset <= 0xFFFFULL) ? (page_offset << DARWIN_BACKED_MEM_DATA_OFF_SHIFT) : 0ULL;
    KernelObjectId entry_object = {0};
    int drop_created = 0;
    if (request.permission & MAP_MEM_NAMED_CREATE) {
        int64_t handle = -1;
        if (host_memory_create(aligned_size, &handle))
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
        void *view = host_memory_map(handle, aligned_size);
        int err = view ? host_memory_grow(handle, view, 0, aligned_size) : -LINUX_ENOMEM;
        if (view) host_memory_unmap(view, aligned_size);
        KernelObjectKey source_obj;
        if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                                aligned_size | ro_bit, &source_obj, &entry_object);
        host_memory_close(handle);
        if (err) {
            if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
        }
        drop_created = 1;
    } else {
        size_t index;
        if ((base_address & mask) || !mm_find_region(memory, base_address, &index))
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_INVALID_ADDRESS);
        const GuestRegion *region = guest_region_at(memory, index);
        KernelObjectKey key;
        if (memory->objects && !kernel_object_key(memory->objects, region->object, &key) &&
            key.kind == KERNEL_OBJECT_BACKED_MEMORY && base_address == region->start.value &&
            aligned_size <= (key.key[1] & DARWIN_BACKED_MEM_SIZE_MASK) && !region->offset && region->size >= aligned_size &&
            (region->permissions & GUEST_READ)) {
            uint64_t existing_off = (key.key[1] >> DARWIN_BACKED_MEM_DATA_OFF_SHIFT) & 0xFFFFULL;
            if (((ro_bit && !(key.key[1] & 1ULL)) || page_offset != existing_off) && instance->fetch_handle) {
                int64_t handle = -1;
                KernelObjectKey ro_key;
                int err = instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle);
                if (!err) {
                    uint64_t new_ro = ro_bit ? 1ULL : (key.key[1] & 1ULL);
                    err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                           (key.key[1] & DARWIN_BACKED_MEM_SIZE_MASK) | new_ro | data_off_bits,
                                                           &ro_key, &entry_object);
                    host_memory_close(handle);
                }
                if (err) {
                    if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
                    return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
                }
                drop_created = 1;
            } else {
                entry_object = region->object;
            }
        } else if (region->permissions & GUEST_READ) {
            int64_t handle = -1;
            if (host_memory_create(aligned_size, &handle))
                return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
            void *view = host_memory_map(handle, aligned_size);
            int err = view ? host_memory_grow(handle, view, 0, aligned_size) : -LINUX_ENOMEM;
            if (!err && darwin_copy_in_sparse(memory, base_address, view, aligned_size)) err = -LINUX_EFAULT;
            if (view) host_memory_unmap(view, aligned_size);
            KernelObjectKey source_obj;
            if (!err) err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle,
                                                                    aligned_size | ro_bit | data_off_bits, &source_obj, &entry_object);
            int mapped_in_process = 0;
            if (!err && !(request.permission & MAP_MEM_VM_COPY) && !(region->permissions & GUEST_SHARED) &&
                darwin && darwin->map_shared_object && darwin->remap_shared &&
                base_address >= region->start.value &&
                aligned_size <= region->size - (base_address - region->start.value)) {
                // A live entry and its original address must see writes to the same pages.
                unsigned permissions = region->permissions;
                const MmSource src = {.host_file = handle, .writable = 1, .object = source_obj};
                int64_t tmp = darwin->map_shared_object(&src, 0, aligned_size, mm_linux_prot_from_perms(permissions));
                if (tmp >= 0) {
                    *mapping = (DarwinSharedEntryMapping){darwin, memory, base_address, (uint64_t)tmp, aligned_size};
                    err = mm_replace_shared_object(memory, base_address, aligned_size, permissions, entry_object,
                                                   darwin_remap_entry_backing, mapping);
                    if (!err) mapped_in_process = 1;
                } else {
                    err = (int)tmp;
                }
            }
            host_memory_close(handle);
            if (err) {
                if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
                return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
            }
            drop_created = !mapped_in_process;
        } else {
            return darwin_vm_status(memory, response_address, header, DARWIN_KERN_INVALID_RIGHT);
        }
    }
    DarwinAbiState *state = kernel_darwin_state(task->process);
    uint32_t name = darwin_import_object_port(state, instance, entry_object);
    if (drop_created) kernel_object_put(instance->objects, entry_object);
    if (!name) return darwin_vm_status(memory, response_address, header, DARWIN_KERN_NO_SPACE);
    header.bits |= 0x80000000u;
    header.size = offsetof(DarwinMakeEntryReply, trailer_type);
    DarwinMakeEntryReply reply = {
        .header = header, .descriptors = 1, .entry = {.name = name, .disposition = MACH_MOVE_SEND},
        .ndr = {[4] = 1}, .size = aligned_size - page_offset, .trailer_size = 8,
    };
    if (!guest_copy_out(memory, response_address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    DarwinPort *port = darwin_port(state, name);
    if (!--port->send_refs) darwin_object_port_drop(state, port);
    return DARWIN_KERN_INVALID_ADDRESS;
}

int darwin_make_entry_rpc(KernelTask *task, const DarwinHost *darwin,
                                 uint64_t request_address, uint64_t response_address, uint32_t local,
                                 uint32_t sent, uint32_t capacity) {
    // Keep the source mapping stable from lookup through the backing
    // replacement. Unmap the temporary alias after dropping the lock:
    // darwin_mach_unmap goes back through the normal syscall dispatcher.
    DarwinSharedEntryMapping mapping = {0};
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int result = darwin_make_entry_locked(task, darwin, request_address, response_address, local,
                                          sent, capacity, &mapping);
    kernel_lock_narrow(task, held);
    if (mapping.size) darwin_mach_unmap(task, mapping.source, mapping.size);
    return result;
}

int darwin_memory_entry_rpc(KernelTask *task, const DarwinHost *darwin,
                                    uint64_t request_address, uint64_t response_address, uint32_t local,
                                    uint32_t sent, uint32_t capacity) {
    if (sent != sizeof(DarwinMemoryEntryRequest) || capacity < sizeof(DarwinMemoryEntryReply))
        return DARWIN_KERN_NOT_SUPPORTED;
    const GuestMemory *memory = task->process->memory;
    DarwinMemoryEntryRequest request;
    if (guest_copy_in(memory, request_address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){response_address}, sizeof(DarwinMemoryEntryReply), GUEST_WRITE) !=
            sizeof(DarwinMemoryEntryReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.entry.type || request.entry.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    const uint64_t page = memory->page_size;
    DarwinMemoryEntryReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMemoryEntryReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .result = DARWIN_KERN_NO_SPACE, .trailer_size = 8,
    };
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *entry = darwin_port(state, request.entry.name);
    if (!request.entry.name || (entry && entry->send_refs && entry->kind == DARWIN_PORT_MEMORY_ENTRY)) {
        int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
        if (entry) {
            Instance *instance = task->process->instance;
            KernelObjectId obj = entry->object;
            int held_receipt = instance && instance->objects && kernel_object_valid(obj) &&
                               !kernel_object_receipt_take(instance->objects, obj);
            if (relock && held_receipt) kernel_darwin_abi_unlock(task->process);
            uint64_t address = 0;
            reply.result = darwin_map_named(task, darwin, obj, &request, &address);
            reply.address = address;
            if (held_receipt && kernel_object_receipt_drop(instance->objects, obj))
                kernel_instance_reap_backings(instance);
            if (relock && held_receipt) kernel_darwin_abi_lock(task->process);
        } else {
            if (relock) kernel_darwin_abi_unlock(task->process);
            reply.result = darwin_map_anonymous(task, darwin, &request, &reply);
            if (relock) kernel_darwin_abi_lock(task->process);
        }
        if (reply.result) return darwin_vm_status(memory, response_address, reply.header, reply.result);
        if (!guest_copy_out(memory, response_address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
        if (relock) kernel_darwin_abi_unlock(task->process);
        uint64_t uprefix = reply.address & (page - 1);
        darwin_mach_unmap(task, reply.address - uprefix, request.size + uprefix);
        if (relock) kernel_darwin_abi_lock(task->process);
        return DARWIN_KERN_INVALID_ADDRESS;
    }
    if (!darwin->map_memory_entry) return DARWIN_KERN_NOT_SUPPORTED;
    if (!entry || !entry->send_refs || entry->kind != DARWIN_PORT_SERVICE) return MACH_SEND_INVALID_RIGHT;
    const uint32_t allowed = (entry->service_flags & DARWIN_SERVICE_FLAG_WRITABLE_MEM) ? DARWIN_PROT_DEFAULT : 1u;
    // xpc_shmem_map asks for a mask of the available permissions. Keep the
    // bridge's read-only ceiling, including on a later mprotect or fork.
    enum { VM_PROT_IS_MASK = 0x40, VM_FLAGS_RETURN_DATA_ADDR = 0x100000 };
    if (request.maximum & VM_PROT_IS_MASK) request.maximum &= allowed;
    if (request.protection & VM_PROT_IS_MASK) request.protection &= request.maximum;
    // A page-aligned map already satisfies sub-page alignment masks. The
    // allocation tag does not alter access rights or placement.
    uint32_t flags = request.flags & ~((uint32_t)DARWIN_VM_ALIAS_MASK | VM_FLAGS_RETURN_DATA_ADDR);
    if (!request.size || request.size > 64 * 1024 * 1024 || (request.mask & ~(page - 1)) ||
        flags != DARWIN_VM_FLAGS_ANYWHERE || request.copy || (request.maximum & ~allowed) ||
        (request.protection & ~request.maximum) ||
        (request.inheritance && request.inheritance != VM_INHERIT_NONE) || (request.offset & (page - 1)))
        return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t endpoint = entry->endpoint;
    uint64_t size = (request.size + page - 1) & ~(page - 1);
    GuestSyscall call = {.number = 222, .args = {request.address, size, request.protection,
                                                1 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
    if (mapped >= 0) {
        reply.result = darwin->map_memory_entry(endpoint, (uint64_t)mapped, size, request.offset,
                                                request.protection, request.maximum);
        if (!reply.result && request.inheritance == VM_INHERIT_NONE) {
            unsigned restrictions = GUEST_NO_EXEC | ((request.maximum & 2) ? 0 : GUEST_SHARED_NO_WRITE) |
                                    (request.maximum ? 0 : GUEST_NO_ACCESS);
            reply.result = darwin_vm_no_inherit(task, (uint64_t)mapped, size, restrictions);
        }
        if (!reply.result) reply.address = (uint64_t)mapped;
        else darwin_mach_unmap(task, (uint64_t)mapped, size);
    }
    if (!guest_copy_out(memory, response_address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    if (!reply.result) darwin_mach_unmap(task, reply.address, size);
    return DARWIN_KERN_INVALID_ADDRESS;
}

void darwin_process_remote_maps(KernelTask *task, const DarwinHost *darwin) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    Instance *instance = task->process->instance;
    if (!table || !instance ||
        !atomic_load_explicit(&kernel_ptable_darwin_area(table->records)->remote_map_pending, memory_order_relaxed))
        return;
    int32_t my_pid = kernel_getpid(task);
    for (unsigned i = 0; i < KERNEL_DARWIN_REMOTE_MAPS; ++i) {
        KernelDarwinRemoteMap *slot = &kernel_ptable_darwin_area(table->records)->remote_maps[i];
        if (atomic_load(&slot->state) != 1u || slot->target_pid != my_pid) continue;
        uint32_t expected = 1u;
        if (!atomic_compare_exchange_strong(&slot->state, &expected, 3u)) continue;
        DarwinMemoryEntryRequest req = {
            .address = slot->address, .size = slot->size, .mask = slot->mask,
            .flags = slot->flags, .offset = slot->offset, .copy = (uint8_t)slot->copy,
            .protection = slot->protection, .maximum = slot->maximum, .inheritance = slot->inheritance,
        };
        uint64_t mapped = 0;
        int err = DARWIN_KERN_INVALID_RIGHT;
        if (!kernel_object_receipt_take(instance->objects, slot->object)) {
            kernel_object_inflight_drop(instance->objects, slot->object);
            err = darwin_map_named(task, darwin, slot->object, &req, &mapped);
            kernel_object_receipt_drop(instance->objects, slot->object);
        } else {
            kernel_object_inflight_drop(instance->objects, slot->object);
        }
        if (darwin && darwin->diag_log && err)
            darwin->diag_log("process_remote_map_err", my_pid, err, (int64_t)slot->size);
        slot->address = mapped;
        slot->result = err;
        atomic_store(&slot->state, 2u);
    }
}

int darwin_remote_map_rpc(KernelTask *task, const DarwinHost *darwin, const DarwinPort *server,
                                 uint64_t request_address, uint64_t response_address, uint32_t local,
                                 uint32_t sent, uint32_t capacity) {
    if (server->watch_pid == kernel_getpid(task))
        return darwin_memory_entry_rpc(task, darwin, request_address, response_address, local, sent, capacity);
    if (sent != sizeof(DarwinMemoryEntryRequest) || capacity < sizeof(DarwinMemoryEntryReply))
        return DARWIN_KERN_NOT_SUPPORTED;
    const GuestMemory *memory = task->process->memory;
    DarwinMemoryEntryRequest request;
    if (guest_copy_in(memory, request_address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){response_address}, sizeof(DarwinMemoryEntryReply), GUEST_WRITE) !=
            sizeof(DarwinMemoryEntryReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.entry.type || request.entry.disposition != MACH_COPY_SEND)
        return MACH_SEND_INVALID_RIGHT;
    DarwinPort *entry = darwin_port(kernel_darwin_state(task->process), request.entry.name);
    Instance *instance = task->process->instance;
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!entry || !entry->send_refs || entry->kind != DARWIN_PORT_MEMORY_ENTRY ||
        !kernel_object_valid(entry->object) || !instance || !table ||
        !darwin->unlock_before_wait || !darwin->lock_after_wait)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (kernel_object_inflight_take(instance->objects, entry->object))
        return DARWIN_KERN_INVALID_RIGHT;
    KernelDarwinRemoteMap *slot = NULL;
    for (unsigned i = 0; i < KERNEL_DARWIN_REMOTE_MAPS; ++i) {
        uint32_t expected = 0u;
        if (atomic_compare_exchange_strong(&kernel_ptable_darwin_area(table->records)->remote_maps[i].state, &expected, 4u)) {
            slot = &kernel_ptable_darwin_area(table->records)->remote_maps[i];
            break;
        }
    }
    if (!slot) {
        kernel_object_inflight_drop(instance->objects, entry->object);
        return DARWIN_KERN_NO_SPACE;
    }
    slot->target_pid = server->watch_pid;
    slot->object = entry->object;
    slot->address = request.address;
    slot->size = request.size;
    slot->mask = request.mask;
    slot->offset = request.offset;
    slot->flags = request.flags;
    slot->copy = request.copy;
    slot->protection = request.protection;
    slot->maximum = request.maximum;
    slot->inheritance = request.inheritance;
    slot->result = DARWIN_KERN_FAILURE;
    atomic_fetch_add(&kernel_ptable_darwin_area(table->records)->remote_map_pending, 1u);
    atomic_store(&slot->state, 1u);
    if (instance->wake) kernel_wake_ring_pid(instance->wake, server->watch_pid);

    KernelThreadBlocker wait;
    kernel_blocker_init(&wait);
    int64_t deadline = kernel_clock_monotonic_ns() + 5000000000LL;
    kernel_darwin_wait_unlock(task, darwin);
    while (atomic_load(&slot->state) != 2u && kernel_clock_monotonic_ns() < deadline) {
        kernel_blocker_reset(&wait);
        kernel_blocker_wait_until(&wait, kernel_clock_monotonic_ns() + 2000000LL);
    }
    kernel_darwin_wait_lock(task, darwin);
    kernel_blocker_destroy(&wait);

    atomic_fetch_sub(&kernel_ptable_darwin_area(table->records)->remote_map_pending, 1u);
    uint32_t st = atomic_load(&slot->state);
    int32_t res = DARWIN_KERN_FAILURE;
    uint64_t mapped = 0;
    if (st == 2u) {
        res = slot->result;
        mapped = slot->address;
        atomic_store(&slot->state, 0u);
    } else {
        uint32_t expected = 1u;
        if (atomic_compare_exchange_strong(&slot->state, &expected, 0u))
            kernel_object_inflight_drop(instance->objects, entry->object);
    }
    DarwinMemoryEntryReply reply = {
        .header = {.bits = 18u << 8, .size = offsetof(DarwinMemoryEntryReply, trailer_type),
                   .local_port = local, .id = request.header.id + 100},
        .ndr = {[4] = 1}, .result = res, .address = mapped, .trailer_size = 8,
    };
    if (res) {
        if (darwin && darwin->diag_log)
            darwin->diag_log("remote_map_err", server->watch_pid, res, st);
        return darwin_vm_status(memory, response_address, reply.header, res);
    }
    return guest_copy_out(memory, response_address, &reply, sizeof(reply)) ?
           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
}

typedef struct {
    GuestMemory *memory;
    const DarwinHost *darwin;
    const DarwinRemapRequest *request;
    DarwinRemapReply *reply;
    int from_code;
} DarwinFixedEdit;

static int commit_fixed_remap(void *context) {
    DarwinFixedEdit *edit = context;
    const DarwinRemapRequest *r = edit->request;
    if (r->copy) return edit->darwin->remap_private(edit->memory, r->target, r->source, r->size);
    if (edit->from_code) return edit->darwin->remap_shared(edit->memory, r->target, r->source, r->size, NULL);
    edit->reply->protection = DARWIN_PROT_DEFAULT;
    return edit->darwin->remap_shared(edit->memory, r->target, r->source, r->size, &edit->reply->maximum);
}

static int darwin_fixed_remap(GuestMemory *memory, const DarwinHost *darwin, const DarwinRemapRequest *request,
                              uint64_t reply_address, DarwinRemapReply *reply) {
    enum { RETURN_DATA_ADDR = 0x100000, ANON_RW = GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS };
    const uint64_t mask = memory->page_size - 1;
    if (request->mask || (request->flags & ~RETURN_DATA_ADDR) != DARWIN_VM_FLAGS_OVERWRITE)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (request->copy) {
        if (!darwin->remap_private || request->copy != 1 || request->inheritance) return DARWIN_KERN_NOT_SUPPORTED;
    } else if (!darwin->remap_shared || (request->inheritance && request->inheritance != VM_INHERIT_NONE)) {
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    uint64_t size = request->size, source = request->source, target = request->target;
    if (!size || ((source | target | size) & mask) || !guest_user_range((GuestAddress){source}, size) ||
        !guest_user_range((GuestAddress){target}, size) ||
        (target < reply_address + sizeof(DarwinRemapReply) && reply_address < target + size))
        return DARWIN_KERN_INVALID_ADDRESS;
    size_t source_index, target_index;
    if (!mm_find_region(memory, source, &source_index) || !mm_find_region(memory, target, &target_index))
        return DARWIN_KERN_INVALID_ADDRESS;
    GuestRegion from = *guest_region_at(memory, source_index), to = *guest_region_at(memory, target_index);
    if (target + size > to.start.value + to.size || to.permissions != ANON_RW || kernel_object_valid(to.object))
        return DARWIN_KERN_PROTECTION_FAILURE;
    int from_code = (from.permissions & (GUEST_READ | GUEST_EXEC | GUEST_WRITE)) == (GUEST_READ | GUEST_EXEC);
    if (!request->copy && !request->inheritance && !from_code) return DARWIN_KERN_NOT_SUPPORTED;
    if (request->copy || from_code) {
        if (source + size > from.start.value + from.size || !from_code)
            return DARWIN_KERN_PROTECTION_FAILURE;
    } else {
        // A growing arena can contain a previous non-inherited alias followed
        // by fresh anonymous pages. Only replace a disjoint, single host span
        // so a failed host remap cannot leave a partially overwritten target.
        if ((source < target + size && target < source + size) ||
            guest_memory_piece(memory, source, size) != size || guest_memory_piece(memory, target, size) != size)
            return DARWIN_KERN_INVALID_ADDRESS;
        uint64_t at = source;
        while (at < source + size) {
            if (!mm_find_region(memory, at, &source_index)) return DARWIN_KERN_INVALID_ADDRESS;
            const GuestRegion *part = guest_region_at(memory, source_index);
            if ((part->permissions & ~GUEST_DONTFORK) != ANON_RW || kernel_object_valid(part->object))
                return DARWIN_KERN_PROTECTION_FAILURE;
            at = part->start.value + part->size;
        }
    }

    DarwinFixedEdit edit = {memory, darwin, request, reply, from_code};
    unsigned permissions = (request->copy || from_code)
                               ? (GUEST_READ | GUEST_EXEC | (request->inheritance == VM_INHERIT_NONE ? GUEST_DONTFORK : 0))
                               : (ANON_RW | GUEST_DONTFORK);
    int result = mm_replace_private(memory, target, size, permissions, commit_fixed_remap, &edit);
    return result < 0 ? DARWIN_KERN_NO_SPACE : result;
}

static int darwin_shared_remap(KernelTask *task, const DarwinHost *darwin,
                                const DarwinRemapRequest *request, DarwinRemapReply *reply) {
    GuestMemory *memory = task->process->memory;
    const uint64_t page_mask = memory->page_size - 1;
    const uint64_t size = request->size, source = request->source;
    if (!darwin->remap_shared || request->inheritance || request->mask ||
        request->flags != DARWIN_VM_FLAGS_ANYWHERE) return DARWIN_KERN_NOT_SUPPORTED;
    if (!size || ((source | size) & page_mask) || !guest_user_range((GuestAddress){source}, size))
        return DARWIN_KERN_INVALID_ADDRESS;
    size_t index;
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_READ);
    int found = mm_find_region(memory, source, &index);
    GuestRegion from = found ? *guest_region_at(memory, index) : (GuestRegion){0};
    kernel_lock_narrow(task, held);
    if (!found) return DARWIN_KERN_INVALID_ADDRESS;
    uint64_t offset = source - from.start.value;
    if (size > from.size - offset || from.offset > UINT64_MAX - offset) return DARWIN_KERN_INVALID_ADDRESS;
    if (!(from.permissions & GUEST_READ) || (from.permissions & GUEST_EXEC))
        return DARWIN_KERN_PROTECTION_FAILURE;
    if (!(from.permissions & GUEST_SHARED)) {
        Instance *instance = task->process->instance;
        if (!instance || !darwin->map_shared_object) return DARWIN_KERN_PROTECTION_FAILURE;
        int64_t handle = -1;
        if (host_memory_create(size, &handle)) return DARWIN_KERN_NO_SPACE;
        void *view = host_memory_map(handle, size);
        int err = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
        if (!err && darwin_copy_in_sparse(memory, source, view, size)) err = -LINUX_EFAULT;
        if (view) host_memory_unmap(view, size);
        KernelObjectKey source_obj;
        KernelObjectId entry_object = {0};
        if (!err)
            err = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_MEMORY, handle, size,
                                                          &source_obj, &entry_object);
        uint64_t tmp_va = 0;
        int promoted = 0;
        if (!err) {
            const MmSource src = {.host_file = handle, .writable = 1, .object = source_obj};
            int64_t tmp = darwin->map_shared_object(&src, 0, size, mm_linux_prot_from_perms(from.permissions));
            if (tmp >= 0) {
                tmp_va = (uint64_t)tmp;
                held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
                if (mm_find_region(memory, source, &index)) {
                    const GuestRegion *cur = guest_region_at(memory, index);
                    uint64_t cur_off = source - cur->start.value;
                    if (!(cur->permissions & GUEST_SHARED) && (cur->permissions & GUEST_READ) &&
                        !(cur->permissions & GUEST_EXEC) && size <= cur->size - cur_off) {
                        DarwinSharedEntryMapping mapping = {darwin, memory, source, tmp_va, size};
                        err = mm_replace_shared_object(memory, source, size, cur->permissions, entry_object,
                                                       darwin_remap_entry_backing, &mapping);
                        if (!err) promoted = 1;
                    } else {
                        err = -LINUX_EAGAIN;
                    }
                } else {
                    err = -LINUX_EFAULT;
                }
                kernel_lock_narrow(task, held);
            } else {
                err = (int)tmp;
            }
        }
        host_memory_close(handle);
        if (tmp_va) darwin_mach_unmap(task, tmp_va, size);
        if (err || !promoted) {
            if (kernel_object_valid(entry_object)) kernel_object_put(instance->objects, entry_object);
            return err == -LINUX_EFAULT ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_NO_SPACE;
        }
        held = kernel_lock_widen(task, KSYS_LOCK_MM_READ);
        found = mm_find_region(memory, source, &index);
        from = found ? *guest_region_at(memory, index) : (GuestRegion){0};
        kernel_lock_narrow(task, held);
        if (!found || !(from.permissions & GUEST_SHARED)) return DARWIN_KERN_INVALID_ADDRESS;
        offset = source - from.start.value;
        if (size > from.size - offset || from.offset > UINT64_MAX - offset) return DARWIN_KERN_INVALID_ADDRESS;
    }
    uint32_t protection = 1u | (from.permissions & GUEST_WRITE ? 2u : 0u);

    // Reserve an address through the VMIA allocator, then record the alias with the same object and offset.
    GuestSyscall map = {.number = 222, .args = {request->target, size, protection,
                                              2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t target = kernel_darwin_linux_syscall(task, &map).value;
    if (target < 0) return DARWIN_KERN_NO_SPACE;
    unsigned permissions = from.permissions & (GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS | GUEST_SHARED |
                                                GUEST_SHARED_NO_WRITE | GUEST_NO_EXEC);
    uint32_t maximum;
    // Allocating the destination temporarily released the locks. Revalidate
    // the source before publishing an alias of the original object.
    held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
    int result = DARWIN_KERN_INVALID_ADDRESS;
    if (mm_find_region(memory, source, &index)) {
        const GuestRegion *current = guest_region_at(memory, index);
        uint64_t delta = source - current->start.value;
        if (kernel_object_same(current->object, from.object) && current->permissions == from.permissions &&
            size <= current->size - delta && current->offset <= UINT64_MAX - delta &&
            current->offset + delta == from.offset + offset)
            result = mm_record_map_object(memory, (uint64_t)target, size, permissions, from.object, from.offset + offset)
                     ? DARWIN_KERN_NO_SPACE : darwin->remap_shared(memory, (uint64_t)target, source, size, &maximum);
    }
    kernel_lock_narrow(task, held);
    if (result) {
        darwin_mach_unmap(task, (uint64_t)target, size);
    } else {
        reply->address = (uint64_t)target;
        reply->protection = protection;
        reply->maximum = permissions & GUEST_SHARED_NO_WRITE ? maximum & ~2u : maximum;
        if (permissions & GUEST_NO_EXEC) reply->maximum &= ~4u;
    }
    return result;
}

int darwin_remap_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address,
                             uint32_t local, uint32_t sent, uint32_t capacity) {
    GuestMemory *memory = task->process->memory;
    DarwinRemapRequest request;
    if (sent != sizeof(request) || capacity < sizeof(DarwinRemapReply)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, &request, sizeof(request)) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinRemapReply), GUEST_WRITE) !=
            sizeof(DarwinRemapReply)) return DARWIN_KERN_INVALID_ADDRESS;
    if (request.descriptors != 1 || request.task.type || request.task.disposition != MACH_COPY_SEND ||
        request.task.name != DARWIN_TASK_SELF) return MACH_SEND_INVALID_RIGHT;
    DarwinMachHeader reply_header = {.bits = 18u << 8, .local_port = local, .id = request.header.id + 100};
    DarwinRemapReply reply = {.ndr = {[4] = 1}, .address = request.target, .protection = 5, .maximum = 5,
                              .trailer_size = 8};
    int result;
    int fixed = (request.flags & DARWIN_VM_FLAGS_OVERWRITE) != 0;
    if (fixed || request.copy) {
        unsigned held = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
        result = darwin_fixed_remap(memory, darwin, &request, address, &reply);
        kernel_lock_narrow(task, held);
    } else {
        result = darwin_shared_remap(task, darwin, &request, &reply);
    }
    if (result) {
        reply_header.size = offsetof(DarwinMachStatusReply, trailer_type);
        DarwinMachStatusReply error = {.header = reply_header, .ndr = {[4] = 1}, .result = result, .trailer_size = 8};
        return guest_copy_out(memory, address, &error, sizeof(error)) ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    reply_header.size = offsetof(DarwinRemapReply, trailer_type);
    reply.header = reply_header;
    if (!guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    if (!fixed && !request.copy) darwin_mach_unmap(task, reply.address, request.size);
    return DARWIN_KERN_INVALID_ADDRESS;
}

int darwin_service_reply(KernelTask *task, const DarwinHost *darwin,
                                uint32_t service_flags, unsigned char *native, uint32_t local,
                                uint64_t address, uint32_t capacity) {
    DarwinMachHeader header;
    memcpy(&header, native, sizeof(header));
    unsigned rdisp = header.bits & 255u;
    if (header.size < sizeof(header) || header.size > MACH_INLINE_MAX)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (header.remote_port && rdisp != MACH_MOVE_SEND && rdisp != MACH_MOVE_SEND_ONCE)
        return DARWIN_KERN_NOT_SUPPORTED;
    size_t aligned = (header.size + 3) & ~(size_t)3;
    uint32_t trailer;
    memcpy(&trailer, native + aligned + 4, sizeof(trailer));
    if (trailer < 8 || trailer > 128) return MACH_RECEIVE_INVALID_DATA;
    size_t full = aligned + trailer;
    const GuestMemory *memory = task->process->memory;
    if (full > capacity) return MACH_RECEIVE_TOO_LARGE;
    if (guest_memory_prefix(memory, (GuestAddress){address}, full, GUEST_WRITE) != full)
        return MACH_RECEIVE_INVALID_DATA;

    unsigned char stack_output[4096];
    unsigned char *output = full <= sizeof(stack_output) ? stack_output : malloc(full);
    if (!output) return DARWIN_KERN_NO_SPACE;
    memcpy(output, native, full);
    struct { uint32_t name, right; } imported[17];
    uint32_t imports = 0;
    struct { uint64_t address, size; } mappings[16];
    uint32_t mapped = 0;
    int result = DARWIN_KERN_SUCCESS;
    if (header.remote_port) {
        DarwinPort *rport = darwin_import_service(kernel_darwin_state(task->process), darwin, service_flags, header.remote_port);
        if (!rport) {
            if (output != stack_output) free(output);
            return DARWIN_KERN_NO_SPACE;
        }
        if (rdisp == MACH_MOVE_SEND_ONCE) {
            ++rport->send_once_refs;
            imported[imports].name = rport->name;
            imported[imports++].right = 2; // MACH_PORT_RIGHT_SEND_ONCE
        } else {
            ++rport->send_refs;
            imported[imports].name = rport->name;
            imported[imports++].right = 0; // MACH_PORT_RIGHT_SEND
        }
        // Transfer ownership out of `native` so service_discard() will not release it.
        DarwinMachHeader nhdr = header;
        nhdr.remote_port = 0;
        nhdr.bits &= ~255u;
        memcpy(native, &nhdr, sizeof(nhdr));
        header.remote_port = rport->name;
    }
    header.local_port = local;
    header.voucher = 0;
    header.bits &= ~(0xffu << 16);
    memcpy(output, &header, sizeof(header));
    if (header.bits & 0x80000000u) {
        uint32_t descriptors = 0;
        size_t offset = sizeof(header);
        if (header.size - offset < sizeof(descriptors)) result = MACH_RECEIVE_INVALID_DATA;
        else memcpy(&descriptors, native + offset, sizeof(descriptors));
        offset += sizeof(descriptors);
        if (descriptors > 16) result = DARWIN_KERN_NOT_SUPPORTED;
        for (uint32_t i = 0; !result && i < descriptors; ++i) {
            if (offset > header.size || header.size - offset < sizeof(DarwinMachPortDescriptor)) {
                result = MACH_RECEIVE_INVALID_DATA;
                break;
            }
            unsigned type = native[offset + offsetof(DarwinMachPortDescriptor, type)];
            if (type == 0) {
                DarwinMachPortDescriptor descriptor;
                memcpy(&descriptor, native + offset, sizeof(descriptor));
                if (descriptor.name && (descriptor.disposition == MACH_MOVE_SEND ||
                                        descriptor.disposition == MACH_MOVE_SEND_ONCE)) {
                    DarwinPort *port = darwin_import_service(kernel_darwin_state(task->process), darwin, service_flags, descriptor.name);
                    memset(native + offset, 0, sizeof(descriptor.name));
                    if (!port) { result = DARWIN_KERN_NO_SPACE; break; }
                    if (descriptor.disposition == MACH_MOVE_SEND_ONCE) {
                        ++port->send_once_refs;
                        imported[imports].name = port->name;
                        imported[imports++].right = 2;
                    } else {
                        ++port->send_refs;
                        imported[imports].name = port->name;
                        imported[imports++].right = 0;
                    }
                    descriptor.name = port->name;
                } else if (descriptor.name && descriptor.disposition == MACH_MOVE_RECEIVE && darwin->service_receiver_adopt) {
                    DarwinAbiState *state = kernel_darwin_state(task->process);
                    uint32_t name = darwin_receive_port(state, 0, 16, 0);
                    if (!name) { result = DARWIN_KERN_NO_SPACE; break; }
                    DarwinPort *port = darwin_port(state, name);
                    result = darwin->service_receiver_adopt(name, descriptor.name, &port->receiver);
                    if (result) { darwin_port_clear(state, port); break; }
                    port->endpoint = descriptor.name;
                    port->service_flags = service_flags;
                    memset(native + offset, 0, sizeof(descriptor.name));
                    imported[imports].name = name;
                    imported[imports++].right = 1;
                    descriptor.name = name;
                } else if (descriptor.name) {
                    result = DARWIN_KERN_NOT_SUPPORTED;
                    break;
                }
                memcpy(output + offset, &descriptor, sizeof(descriptor));
                offset += sizeof(descriptor);
            } else if (type == 4 && header.size - offset >= sizeof(DarwinMachGuardedPortDescriptor)) {
                DarwinMachGuardedPortDescriptor guarded;
                memcpy(&guarded, native + offset, sizeof(guarded));
                size_t name_off = offset + offsetof(DarwinMachGuardedPortDescriptor, name);
                if (guarded.name && (guarded.disposition == MACH_MOVE_SEND ||
                                     guarded.disposition == MACH_MOVE_SEND_ONCE)) {
                    DarwinPort *port = darwin_import_service(kernel_darwin_state(task->process), darwin, service_flags, guarded.name);
                    memset(native + name_off, 0, sizeof(guarded.name));
                    if (!port) { result = DARWIN_KERN_NO_SPACE; break; }
                    if (guarded.disposition == MACH_MOVE_SEND_ONCE) {
                        ++port->send_once_refs;
                        imported[imports].name = port->name;
                        imported[imports++].right = 2;
                    } else {
                        ++port->send_refs;
                        imported[imports].name = port->name;
                        imported[imports++].right = 0;
                    }
                    guarded.name = port->name;
                } else if (guarded.name && guarded.disposition == MACH_MOVE_RECEIVE && darwin->service_receiver_adopt) {
                    DarwinAbiState *state = kernel_darwin_state(task->process);
                    uint32_t gopts = (guarded.flags & 1u) ? DARWIN_MPO_CONTEXT_AS_GUARD : 0;
                    uint32_t name = darwin_receive_port(state, gopts, 16, guarded.context);
                    if (!name) { result = DARWIN_KERN_NO_SPACE; break; }
                    DarwinPort *port = darwin_port(state, name);
                    result = darwin->service_receiver_adopt(name, guarded.name, &port->receiver);
                    if (result) { darwin_port_clear(state, port); break; }
                    port->endpoint = guarded.name;
                    port->service_flags = service_flags;
                    memset(native + name_off, 0, sizeof(guarded.name));
                    imported[imports].name = name;
                    imported[imports++].right = 1;
                    guarded.name = name;
                } else if (guarded.name) {
                    result = DARWIN_KERN_NOT_SUPPORTED;
                    break;
                }
                memcpy(output + offset, &guarded, sizeof(guarded));
                offset += sizeof(guarded);
            } else if ((type == 1 || type == 3) && header.size - offset >= sizeof(DarwinMachOolDescriptor)) {
                DarwinMachOolDescriptor descriptor;
                memcpy(&descriptor, native + offset, sizeof(descriptor));
                if (descriptor.size > 8 * 1024 * 1024 || (descriptor.size && !descriptor.address)) {
                    result = DARWIN_KERN_NOT_SUPPORTED;
                    break;
                }
                if (descriptor.size) {
                    size_t length = (descriptor.size + memory->page_size - 1) & ~(memory->page_size - 1);
                    GuestSyscall map = {.number = 222, .args = {0, length, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
                    int64_t base = kernel_darwin_linux_syscall(task, &map).value;
                    if (base < 0) { result = DARWIN_KERN_NO_SPACE; break; }
                    mappings[mapped].address = (uint64_t)base;
                    mappings[mapped++].size = length;
                    if (guest_copy_out(memory, base, (const void *)(uintptr_t)descriptor.address, descriptor.size)) {
                        result = MACH_RECEIVE_INVALID_DATA;
                        break;
                    }
                    descriptor.address = (uint64_t)base;
                } else {
                    descriptor.address = 0;
                }
                descriptor.deallocate = 1;
                memcpy(output + offset, &descriptor, sizeof(descriptor));
                offset += sizeof(descriptor);
            } else {
                result = DARWIN_KERN_NOT_SUPPORTED;
            }
        }
    }
    if (!result && guest_copy_out(memory, address, output, full)) result = MACH_RECEIVE_INVALID_DATA;
    if (result) {
        while (mapped) {
            --mapped;
            darwin_mach_unmap(task, mappings[mapped].address, mappings[mapped].size);
        }
        while (imports) {
            --imports;
            const uint64_t drop[] = {DARWIN_TASK_SELF, imported[imports].name, imported[imports].right, UINT32_MAX, 0, 0};
            darwin_port_mod_refs(kernel_darwin_state(task->process), darwin, drop);
        }
    }
    if (output != stack_output) free(output);
    return result;
}

typedef struct {
    void *bytes;
    uint64_t guest_address;
    uint32_t guest_size, temporary_right;
    uint32_t move_name, move_send_name, connection;
    uint32_t *array_rights, array_count;
} DarwinDisplayCopy;

// Share only the backing named by the memory entry. Never export the worker's
// address space or widen a read-only entry to a writable memory object.
static int darwin_service_memory_entry(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                                       uint32_t *right) {
    Instance *instance = task->process->instance;
    KernelObjectKey key;
    if (!instance || !instance->fetch_handle || !darwin->service_memory_entry ||
        kernel_object_key(instance->objects, port->object, &key) || key.kind != KERNEL_OBJECT_BACKED_MEMORY)
        return MACH_SEND_INVALID_RIGHT;
    uint64_t size = key.key[1] & ~UINT64_C(1);
    if (!size || size > 64 * 1024 * 1024 || size % task->process->memory->page_size)
        return MACH_SEND_INVALID_DATA;
    int64_t handle;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return MACH_SEND_INVALID_RIGHT;
    void *view = host_memory_map(handle, size);
    host_memory_close(handle);
    if (!view) return DARWIN_KERN_NO_SPACE;
    int result = darwin->service_memory_entry(view, size, !(key.key[1] & 1), right);
    host_memory_unmap(view, size);
    return result;
}

enum { DARWIN_SERVICE_COPIES_MAX = 64 };

static int darwin_service_descriptors(KernelTask *task, const DarwinHost *darwin, const DarwinPort *server,
                                      unsigned char *message, uint32_t sent,
                                      DarwinDisplayCopy copies[DARWIN_SERVICE_COPIES_MAX]) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    size_t offset = sizeof(DarwinMachHeader);
    size_t remaining_ool = 8 * 1024 * 1024;
    uint32_t service_flags = server->service_flags;
    uint32_t count;
    if (sent - offset < sizeof(count)) return MACH_SEND_INVALID_DATA;
    memcpy(&count, message + offset, sizeof(count));
    offset += sizeof(count);
    if (count > DARWIN_SERVICE_COPIES_MAX || count > (sent - offset) / sizeof(DarwinMachPortDescriptor))
        return MACH_SEND_INVALID_DATA;
    for (uint32_t i = 0; i < count; ++i) {
        if (sent - offset < sizeof(DarwinMachPortDescriptor)) return MACH_SEND_INVALID_DATA;
        DarwinMachPortDescriptor descriptor;
        memcpy(&descriptor, message + offset, sizeof(descriptor));
        if (descriptor.type == 1 || descriptor.type == 2 || descriptor.type == 3) {
            DarwinMachOolDescriptor data;
            if (sent - offset < sizeof(data)) return MACH_SEND_INVALID_DATA;
            memcpy(&data, message + offset, sizeof(data));
            uint32_t bytes = data.size;
            if (descriptor.type == 2) {
                if (!(service_flags & DARWIN_SERVICE_FLAG_GRAPHICS) || data.pad != MACH_COPY_SEND ||
                    data.size > 4096) return DARWIN_KERN_NOT_SUPPORTED;
                bytes *= sizeof(uint32_t);
            }
            if (data.copy > 1 || bytes > remaining_ool) return DARWIN_KERN_NOT_SUPPORTED;
            if (bytes) {
                copies[i].bytes = malloc(bytes);
                if (!copies[i].bytes) return DARWIN_KERN_NO_SPACE;
                if (guest_copy_in(task->process->memory, data.address, copies[i].bytes, bytes))
                    return MACH_SEND_INVALID_DATA;
                if (descriptor.type == 2) {
                    uint32_t *names = copies[i].bytes;
                    copies[i].array_rights = calloc(data.size, sizeof(*names));
                    if (!copies[i].array_rights) return DARWIN_KERN_NO_SPACE;
                    copies[i].array_count = data.size;
                    for (uint32_t n = 0; n < data.size; ++n) {
                        if (!names[n] || names[n] == UINT32_MAX) continue;
                        DarwinPort *port = darwin_port(state, names[n]);
                        if (!port || !port->send_refs) return MACH_SEND_INVALID_RIGHT;
                        if (port->kind == DARWIN_PORT_SERVICE) {
                            if (!port->endpoint) {
                                names[n] = 0;
                            } else {
                                if (port->service_flags & DARWIN_SERVICE_FLAG_IMMOVABLE_SEND)
                                    return MACH_SEND_INVALID_RIGHT;
                                names[n] = port->endpoint;
                            }
                        } else if (port->kind == DARWIN_PORT_SURFACE) {
                            int error = kernel_darwin_surface_send(task, darwin, port->object, &copies[i].array_rights[n]);
                            if (error) return error;
                            names[n] = copies[i].array_rights[n];
                        } else if (port->kind == DARWIN_PORT_MEMORY_ENTRY) {
                            int error = darwin_service_memory_entry(task, darwin, port, &copies[i].array_rights[n]);
                            if (error) return error;
                            names[n] = copies[i].array_rights[n];
                        } else return MACH_SEND_INVALID_RIGHT;
                    }
                }
                if (data.deallocate) {
                    copies[i].guest_address = data.address;
                    copies[i].guest_size = bytes;
                }
            }
            remaining_ool -= bytes;
            data.address = (uintptr_t)copies[i].bytes;
            data.deallocate = 0;
            memcpy(message + offset, &data, sizeof(data));
            offset += sizeof(data);
            continue;
        }
        if (descriptor.type != 0) return DARWIN_KERN_NOT_SUPPORTED;
        if (descriptor.name == DARWIN_TASK_SELF && darwin->host_task_port &&
            descriptor.disposition == MACH_COPY_SEND) {
            descriptor.name = darwin->host_task_port();
        } else if (descriptor.name) {
            DarwinPort *port = darwin_port(state, descriptor.name);
            if (!port) return MACH_SEND_INVALID_RIGHT;
            if (descriptor.disposition == MACH_MOVE_RECEIVE && (service_flags & DARWIN_SERVICE_FLAG_CONNECTIONS) &&
                darwin->service_connection_create && darwin->service_connection_cancel) {
                // Only an unused connection can be represented by a fresh host port.
                uint32_t type = port->options & DARWIN_MPO_PORT_TYPE;
                if (port->kind != DARWIN_PORT_RECEIVE || !port->send_refs || port->send_once_refs ||
                    port->messages || port->receivers || port->senders || port->sets || port->channel ||
                    port->receiver || port->timer || (port->options & DARWIN_MPO_IMMOVABLE_RECEIVE) ||
                    (type && type != DARWIN_MPO_CONNECTION_PORT && type != DARWIN_MPO_CONNECTION_PORT_WITH_PORT_ARRAY))
                    return MACH_SEND_INVALID_RIGHT;
                for (uint32_t j = 0; j < i; ++j)
                    if (copies[j].move_name == port->name) return MACH_SEND_INVALID_RIGHT;
                int result = darwin->service_connection_create(server->endpoint, &copies[i].connection);
                if (result) return result;
                copies[i].move_name = port->name;
                descriptor.name = copies[i].connection;
            } else if (port->kind == DARWIN_PORT_SURFACE && port->send_refs &&
                       (descriptor.disposition == MACH_COPY_SEND || descriptor.disposition == MACH_MOVE_SEND) &&
                       (service_flags & DARWIN_SERVICE_FLAG_GRAPHICS)) {
                int error = kernel_darwin_surface_send(task, darwin, port->object, &copies[i].temporary_right);
                if (error) return error;
                if (descriptor.disposition == MACH_MOVE_SEND) {
                    copies[i].move_send_name = port->name;
                    descriptor.disposition = MACH_COPY_SEND;
                }
                descriptor.name = copies[i].temporary_right;
            } else if (port->kind == DARWIN_PORT_MEMORY_ENTRY && port->send_refs &&
                       (descriptor.disposition == MACH_COPY_SEND || descriptor.disposition == MACH_MOVE_SEND) &&
                       (service_flags & DARWIN_SERVICE_FLAG_GRAPHICS)) {
                int error = darwin_service_memory_entry(task, darwin, port, &copies[i].temporary_right);
                if (error) return error;
                if (descriptor.disposition == MACH_MOVE_SEND) {
                    copies[i].move_send_name = port->name;
                    descriptor.disposition = MACH_COPY_SEND;
                }
                descriptor.name = copies[i].temporary_right;
            } else if (port->kind == DARWIN_PORT_TASK_ID_TOKEN && port->send_refs && descriptor.disposition == MACH_COPY_SEND &&
                (service_flags & DARWIN_SERVICE_FLAG_GRAPHICS) && darwin->service_self_identity) {
                KernelProcessTable *table = kernel_cred_table(task->process);
                KernelPidRecord self;
                if (port->watch_pid != kernel_getpid(task) || !table || !port->watch_identity ||
                    kernel_ptable_get(table, task->process->pid, &self) || self.identity != port->watch_identity)
                    return MACH_SEND_INVALID_RIGHT;
                int result = darwin->service_self_identity(&copies[i].temporary_right);
                if (result) return result;
                descriptor.name = copies[i].temporary_right;
            } else if (port->kind == DARWIN_PORT_SERVICE && port->send_refs &&
                       (descriptor.disposition == MACH_COPY_SEND || descriptor.disposition == MACH_MOVE_SEND)) {
                if (!port->endpoint) {
                    if (descriptor.disposition == MACH_MOVE_SEND) {
                        copies[i].move_send_name = port->name;
                        descriptor.disposition = MACH_COPY_SEND;
                    }
                    descriptor.name = 0;
                } else {
                    if (descriptor.disposition != MACH_COPY_SEND ||
                        (port->service_flags & DARWIN_SERVICE_FLAG_IMMOVABLE_SEND))
                        return MACH_SEND_INVALID_RIGHT;
                    descriptor.name = port->endpoint;
                }
            } else if (port->kind == DARWIN_PORT_RECEIVE && darwin->service_receiver_open &&
                       (descriptor.disposition == MACH_MAKE_SEND ||
                        (descriptor.disposition == MACH_COPY_SEND && port->send_refs))) {
                if (!port->receiver) {
                    int result = darwin->service_receiver_open(port->name, 0, &port->endpoint, &port->receiver);
                    if (result) return result;
                    port->service_flags = service_flags;
                }
                descriptor.name = port->endpoint;
                descriptor.disposition = MACH_MAKE_SEND;
            } else {
                return MACH_SEND_INVALID_RIGHT;
            }
        }
        memcpy(message + offset, &descriptor, sizeof(descriptor));
        offset += sizeof(descriptor);
    }
    return 0;
}

static uint64_t darwin_remap_host_pointer(KernelTask *task, const DarwinHost *darwin,
                                          uint64_t host_addr) {
    GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (!darwin->remap_host_into_guest || !darwin->query_host_iokit_region) return host_addr;
    size_t existing_region;
    if (mm_find_region(memory, host_addr, &existing_region)) return host_addr;
    for (uint32_t i = 0; i < state->host_remap_count; ++i) {
        uint64_t hb = state->host_remaps[i].host_base;
        uint64_t sz = state->host_remaps[i].size;
        if (host_addr >= hb && host_addr < hb + sz)
            return state->host_remaps[i].guest_base + (host_addr - hb);
    }
    uint64_t region_base = 0, region_size = 0;
    if (!darwin->query_host_iokit_region(host_addr, &region_base, &region_size)) return host_addr;
    uint64_t page_mask = memory->page_size - 1;
    uint64_t aligned_size = (region_size + page_mask) & ~page_mask;
    GuestSyscall map = {.number = 222, .args = {0, aligned_size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
    int64_t target = kernel_darwin_linux_syscall(task, &map).value;
    if (target < 0) return host_addr;
    uint32_t max_prot = 0;
    if (darwin->remap_host_into_guest(memory, (uint64_t)target, region_base, aligned_size, &max_prot)) {
        darwin_mach_unmap(task, (uint64_t)target, aligned_size);
        return host_addr;
    }
    if (state->host_remap_count < sizeof(state->host_remaps) / sizeof(state->host_remaps[0])) {
        uint32_t idx = state->host_remap_count++;
        state->host_remaps[idx].host_base = region_base;
        state->host_remaps[idx].guest_base = (uint64_t)target;
        state->host_remaps[idx].size = aligned_size;
    }
    return (uint64_t)target + (host_addr - region_base);
}

int darwin_service_rpc(KernelTask *task, const DarwinHost *darwin,
                              DarwinPort *server, DarwinPort *reply, uint64_t address, uint32_t sent,
                              uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id) {
    unsigned remote_disp = bits & 255u;
    int send_once = remote_disp == MACH_MOVE_SEND_ONCE;
    if (!darwin->service_exchange || !darwin->service_discard || !darwin->service_release ||
        sent < sizeof(DarwinMachHeader) || sent > MACH_INLINE_MAX ||
        (remote_disp != MACH_COPY_SEND && !send_once) ||
        (send_once && !server->send_once_refs) ||
        (!send_once && !server->send_refs) ||
        ((bits >> 8) & 255) != (reply ? MACH_MAKE_SEND_ONCE : 0u))
        return DARWIN_KERN_NOT_SUPPORTED;
    // A send with a reply right need not receive on the same trap. Route the
    // later reply through the receive queue used by external notifications.
    int split = reply && !(options & MACH_RECEIVE);
    if (split && !reply->receiver) {
        if (!darwin->service_receiver_open) return DARWIN_KERN_NOT_SUPPORTED;
        int error = darwin->service_receiver_open(reply->name, 1, &reply->endpoint, &reply->receiver);
        if (error) return error;
        reply->service_flags = server->service_flags;
    }
    int want_reply = (reply && !split);
    unsigned char stack_native[4096 + 128];
    unsigned char *heap_native = NULL;
    unsigned char *native;
    uint32_t recv_cap;
    if (sent <= 4096 && (!want_reply || capacity <= 4096)) {
        native = stack_native;
        recv_cap = (uint32_t)sizeof(stack_native);
        memset(native + sent, 0, 128);
    } else {
        heap_native = malloc(MACH_INLINE_MAX + 128);
        if (!heap_native) return DARWIN_KERN_NO_SPACE;
        native = heap_native;
        recv_cap = MACH_INLINE_MAX + 128;
        size_t zlen = sent + 128 <= MACH_INLINE_MAX + 128 ? 128 : (MACH_INLINE_MAX + 128 - sent);
        memset(native + sent, 0, zlen);
    }
    DarwinDisplayCopy copies[DARWIN_SERVICE_COPIES_MAX] = {0};
    int result = guest_copy_in(task->process->memory, address, native, sent) ? MACH_SEND_INVALID_DATA : 0;
    if (!result && bits & 0x80000000u)
        result = darwin_service_descriptors(task, darwin, server, native, sent, copies);
    uint64_t ool_out_guest = 0, ool_out_size = 0;
    if (!result && id == 2865 && sent >= 40 && !(bits & 0x80000000u)) {
        GuestMemory *memory = task->process->memory;
        uint32_t scalar_cnt = 0;
        memcpy(&scalar_cnt, native + 36, 4);
        size_t pos = 40 + (size_t)scalar_cnt * 8;
        if (scalar_cnt <= 16 && pos + 4 <= sent) {
            uint32_t in_sz = 0;
            memcpy(&in_sz, native + pos, 4);
            pos += 4;
            size_t in_padded = (in_sz + 3u) & ~3u;
            if (in_sz <= DARWIN_IO_INBAND_MAX && pos + in_padded <= sent) {
                for (uint32_t off = 0; off + 8 <= in_sz; off += 8) {
                    uint64_t val = 0;
                    memcpy(&val, native + pos + off, 8);
                    if (val >= UINT64_C(0x100000000)) {
                        DarwinAbiState *st = kernel_darwin_state(task->process);
                        int matched_remap = 0;
                        for (uint32_t ri = 0; ri < st->host_remap_count; ++ri) {
                            uint64_t gb = st->host_remaps[ri].guest_base;
                            uint64_t sz = st->host_remaps[ri].size;
                            if (val >= gb && val < gb + sz) {
                                uint64_t host_va = st->host_remaps[ri].host_base + (val - gb);
                                memcpy(native + pos + off, &host_va, 8);
                                matched_remap = 1;
                                break;
                            }
                        }
                        size_t ridx;
                        if (!matched_remap && !(val & (memory->page_size - 1)) &&
                            mm_find_region(memory, val, &ridx)) {
                            uint64_t host_va = (uint64_t)(uintptr_t)guest_memory_data(memory, val);
                            memcpy(native + pos + off, &host_va, 8);
                        }
                    }
                }
                pos += in_padded;
                if (pos + 40 <= sent) {
                    uint64_t ool_in = 0, ool_in_sz = 0, ool_out = 0, ool_out_sz = 0;
                    memcpy(&ool_in, native + pos, 8);
                    memcpy(&ool_in_sz, native + pos + 8, 8);
                    memcpy(&ool_out, native + pos + 24, 8);
                    memcpy(&ool_out_sz, native + pos + 32, 8);
                    size_t ridx;
                    if (ool_in && ool_in_sz && mm_find_region(memory, ool_in, &ridx)) {
                        uint64_t host_in = (uint64_t)(uintptr_t)guest_memory_data(memory, ool_in);
                        memcpy(native + pos, &host_in, 8);
                    }
                    if (ool_out && ool_out_sz && mm_find_region(memory, ool_out, &ridx)) {
                        ool_out_guest = ool_out;
                        ool_out_size = ool_out_sz;
                        uint64_t host_out = (uint64_t)(uintptr_t)guest_memory_data(memory, ool_out);
                        memcpy(native + pos + 24, &host_out, 8);
                    }
                }
            }
        }
    }
    if (!result) {
        if (!server->endpoint) {
            free(heap_native);
            return (options & MACH_RECEIVE) ? MACH_SEND_INVALID_DEST : DARWIN_KERN_SUCCESS;
        }
        DarwinMachHeader header = {.bits = bits, .size = sent, .id = (int32_t)id,
                                   .local_port = split ? reply->endpoint : 0};
        memcpy(native, &header, sizeof(header));
        uint32_t endpoint = server->endpoint;
        uint32_t server_name = server->name;
        uint32_t service_flags = server->service_flags;
        uint32_t reply_name = reply && !split ? reply->name : 0;
        kernel_darwin_wait_unlock(task, darwin);
        result = darwin->service_exchange(endpoint, service_flags, native, sent,
                                          reply_name ? recv_cap : 0, options);
        kernel_darwin_wait_lock(task, darwin);
        if (send_once && (!result || ((uint32_t)result & 0xffffc000u) == 0x10004000u)) {
            DarwinPort *sp = darwin_port(kernel_darwin_state(task->process), server_name);
            if (sp && sp->kind == DARWIN_PORT_SERVICE && sp->send_once_refs) {
                --sp->send_once_refs;
                if (!sp->send_once_refs && !sp->send_refs) sp->endpoint = 0;
                darwin_mach_forget_unreferenced(kernel_darwin_state(task->process), sp);
            }
        }
        // A receive-side error can follow a successful send. In both cases the sender
        // transferred ownership of any guest ranges marked for deallocation.
        if (!result || ((uint32_t)result & 0xffffc000u) == 0x10004000u) {
            uint64_t mask = task->process->memory->page_size - 1;
            for (size_t i = 0; i < sizeof(copies) / sizeof(copies[0]); ++i) {
                if (copies[i].move_name) {
                    DarwinPort *port = kernel_darwin_receive_port(kernel_darwin_state(task->process), copies[i].move_name);
                    if (port && port->send_refs) {
                        darwin_mach_clear(kernel_darwin_state(task->process), darwin, port);
                        darwin_port_set_kind(kernel_darwin_state(task->process), port, DARWIN_PORT_SERVICE);
                        port->endpoint = copies[i].connection;
                        port->service_flags = (service_flags & ~DARWIN_SERVICE_FLAG_CONNECTIONS) |
                                              DARWIN_SERVICE_FLAG_IMMOVABLE_SEND;
                    } else {
                        darwin->service_release(copies[i].connection);
                    }
                    copies[i].connection = 0;
                }
                if (copies[i].move_send_name) {
                    const uint64_t mod_args[6] = {
                        DARWIN_TASK_SELF, copies[i].move_send_name, 0, (uint64_t)(int64_t)-1, 0, 0
                    };
                    (void)darwin_port_mod_refs(kernel_darwin_state(task->process), darwin, mod_args);
                    copies[i].move_send_name = 0;
                }
                if (!copies[i].guest_size) continue;
                uint64_t prefix = copies[i].guest_address & mask;
                darwin_mach_unmap(task, copies[i].guest_address - prefix, prefix + copies[i].guest_size);
            }
        }
        if (!result && reply_name) {
            if (id == 2863 && darwin->remap_host_into_guest) {
#pragma pack(push, 4)
                typedef struct {
                    DarwinMachHeader header;
                    uint8_t ndr[8];
                    int32_t ret_code;
                    uint64_t address;
                    uint64_t size;
                } IoMapMemoryReply;
#pragma pack(pop)
                IoMapMemoryReply map_reply;
                memcpy(&map_reply, native, sizeof(map_reply));
                GuestMemory *memory = task->process->memory;
                if (!(map_reply.header.bits & 0x80000000u) &&
                    map_reply.header.size >= sizeof(map_reply) &&
                    !map_reply.ret_code && map_reply.size &&
                    (map_reply.address < memory->fixed_start ||
                     map_reply.address > memory->fixed_end ||
                     map_reply.size > memory->fixed_end - map_reply.address)) {
                    uint64_t page_mask = memory->page_size - 1;
                    uint64_t page_off = map_reply.address & page_mask;
                    uint64_t host_base = map_reply.address - page_off;
                    uint64_t aligned_size = (page_off + map_reply.size + page_mask) & ~page_mask;
                    GuestSyscall map = {.number = 222, .args = {0, aligned_size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
                    int64_t target = kernel_darwin_linux_syscall(task, &map).value;
                    uint32_t max_prot = 0;
                    if (target >= 0 &&
                        !darwin->remap_host_into_guest(memory, (uint64_t)target, host_base, aligned_size, &max_prot)) {
                        map_reply.address = (uint64_t)target + page_off;
                        memcpy(native, &map_reply, sizeof(map_reply));
                    } else if (target >= 0) {
                        darwin_mach_unmap(task, (uint64_t)target, aligned_size);
                    }
                }
            }
            if (id == 2865 && darwin->remap_host_into_guest && darwin->query_host_iokit_region) {
                DarwinMachHeader rhdr;
                memcpy(&rhdr, native, sizeof(rhdr));
                if (!(rhdr.bits & 0x80000000u) && rhdr.size >= 40) {
                    int32_t retcode = 0;
                    uint32_t out_sz = 0;
                    memcpy(&retcode, native + 32, 4);
                    memcpy(&out_sz, native + 36, 4);
                    if (!retcode && out_sz >= 8 && 40u + out_sz <= rhdr.size) {
                        for (uint32_t off = 0; off + 8 <= out_sz; off += 8) {
                            uint64_t val = 0;
                            memcpy(&val, native + 40 + off, 8);
                            if (val >= UINT64_C(0x100000000) && val < UINT64_C(0x7000000000)) {
                                uint64_t mapped = darwin_remap_host_pointer(task, darwin, val);
                                if (mapped != val) memcpy(native + 40 + off, &mapped, 8);
                            }
                        }
                    }
                    if (!retcode && ool_out_guest && ool_out_size >= 8 && ool_out_size <= 65536) {
                        uint8_t *host_out = guest_memory_data(task->process->memory, ool_out_guest);
                        for (uint64_t off = 0; off + 8 <= ool_out_size; off += 8) {
                            uint64_t val = 0;
                            memcpy(&val, host_out + off, 8);
                            if (val >= UINT64_C(0x100000000) && val < UINT64_C(0x7000000000)) {
                                uint64_t mapped = darwin_remap_host_pointer(task, darwin, val);
                                if (mapped != val) memcpy(host_out + off, &mapped, 8);
                            }
                        }
                    }
                }
            }
            // The host notification table is outside the guest's POSIX shm
            // namespace. Keep the live server token and use libnotify's
            // plain check path, without mapping any host-wide state.
            if ((service_flags & DARWIN_SERVICE_FLAG_NOTIFY) && id == 1012) {
                DarwinNotifyCheckReply check;
                memcpy(&check, native, sizeof(check));
                if (check.header.id == 1112 && check.header.size == sizeof(check) &&
                    !(check.header.bits & 0x80000000u) && !check.result && !check.status && check.shm_size > 0) {
                    check.shm_size = check.slot = -1;
                    memcpy(native, &check, sizeof(check));
                }
            }
            result = darwin_service_reply(task, darwin, service_flags, native, reply_name, address, capacity);
            darwin->service_discard(native);
            if (!result) {
                DarwinPort *rp = darwin_port(kernel_darwin_state(task->process), reply_name);
                if (rp) ++rp->sequence;
            }
        }
    }
    for (size_t i = 0; i < sizeof(copies) / sizeof(copies[0]); ++i) {
        if (copies[i].connection) darwin->service_connection_cancel(copies[i].connection);
        if (copies[i].temporary_right) darwin->service_release(copies[i].temporary_right);
        for (uint32_t n = 0; n < copies[i].array_count; ++n)
            if (copies[i].array_rights[n]) darwin->service_release(copies[i].array_rights[n]);
        free(copies[i].array_rights);
        free(copies[i].bytes);
    }
    free(heap_native);
    return result;
}

// NETLINK_SOCK_DIAG (refactor/10-network.md, "Socket diagnostics"): inet_diag's answers about the
// instance's TCP and UDP sockets, from core/net's own state of them, as Linux's
// net/ipv4/inet_diag.c, tcp_diag.c and udp_diag.c give them: SOCK_DIAG_BY_FAMILY dumps (filtered by
// state, ports and inet_diag's filter bytecode) and lookups of one socket, and the older
// TCPDIAG_GETSOCK. SOCK_DESTROY is EOPNOTSUPP, as a kernel without CONFIG_INET_DIAG_DESTROY says.
// The other families' diagnostics (unix_diag, netlink_diag, packet_diag) are ENOENT, as for a
// kernel built without them.

#include "core/net/netlink_message.h"
#include "core/net/socket.h"
#include "core/net/socket_state.h"
#include "core/net/host_net.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    TCPDIAG_GETSOCK = 18, DCCPDIAG_GETSOCK = 19, SOCK_DIAG_BY_FAMILY = 20, SOCK_DESTROY = 21,
    LINUX_AF_MAX = 46, PROTO_TCP = 6, PROTO_UDP = 17, PROTO_DCCP = 33, PROTO_UDPLITE = 136,
    INET_DIAG_REQ_BYTECODE = 1,
    INET_DIAG_MEMINFO = 1, INET_DIAG_TOS = 5, INET_DIAG_TCLASS = 6, INET_DIAG_SKMEMINFO = 7,
    INET_DIAG_SHUTDOWN = 8, INET_DIAG_SKV6ONLY = 11, INET_DIAG_MARK = 15, INET_DIAG_CLASS_ID = 17,
    BC_NOP = 0, BC_JMP = 1, BC_S_GE = 2, BC_S_LE = 3, BC_D_GE = 4, BC_D_LE = 5, BC_AUTO = 6, BC_S_COND = 7,
    BC_D_COND = 8, BC_DEV_COND = 9, BC_MARK_COND = 10, BC_S_EQ = 11, BC_D_EQ = 12, BC_CGROUP_COND = 13,
    TCP_LISTEN = 10, SOCK_BINDPORT_LOCK = 8,
};

typedef struct {
    uint16_t sport, dport; // network byte order
    uint32_t src[4], dst[4];
    uint32_t ifindex;
    uint32_t cookie[2];
} DiagSockId;
_Static_assert(sizeof(DiagSockId) == 48, "Linux inet_diag_sockid");

typedef struct {
    uint8_t family, protocol, ext, pad;
    uint32_t states;
    DiagSockId id;
} DiagRequest;
_Static_assert(sizeof(DiagRequest) == 56, "Linux inet_diag_req_v2");

typedef struct {
    uint8_t family, src_len, dst_len, ext;
    DiagSockId id;
    uint32_t states, dbs;
} DiagRequestOld;
_Static_assert(sizeof(DiagRequestOld) == 60, "Linux inet_diag_req");

typedef struct {
    uint8_t family, state, timer, retrans;
    DiagSockId id;
    uint32_t expires, rqueue, wqueue, uid, inode;
} DiagMessage;
_Static_assert(sizeof(DiagMessage) == 72, "Linux inet_diag_msg");

typedef struct {
    uint8_t code, yes;
    uint16_t no;
} BcOp;

static uint16_t big16(uint16_t value) { return (uint16_t)(value >> 8 | value << 8); }

// The address as inet_diag carries it: an IPv4 socket's in its first word, an IPv6 socket's whole
// (an IPv4 one v4-mapped).
static void diag_address(const KernelSocketDiag *socket, const KernelNetAddress *address, uint32_t out[4]) {
    memset(out, 0, 16);
    if (socket->family == LINUX_AF_INET) memcpy(out, address->bytes + 12, 4);
    else memcpy(out, address->bytes, 16);
}

// Linux's bitstring_match: the first `bits` bits of two addresses in network order.
static int prefix_match(const uint8_t *a, const uint8_t *b, unsigned bits) {
    unsigned bytes = bits / 8, rest = bits % 8;
    if (memcmp(a, b, bytes)) return 0;
    if (!rest) return 1;
    uint8_t mask = (uint8_t)(0xffu << (8 - rest));
    return ((a[bytes] ^ b[bytes]) & mask) == 0;
}

// inet_diag_bc_run over the socket: 1 when the filter takes it.
static int bc_run(const uint8_t *code, int length, const KernelSocketDiag *socket) {
    uint32_t src[4], dst[4];
    diag_address(socket, &socket->local.address, src);
    diag_address(socket, &socket->peer.address, dst);
    while (length > 0) {
        BcOp op;
        memcpy(&op, code, sizeof(op));
        int yes = 1;
        BcOp arg = {0};
        if (length >= 8) memcpy(&arg, code + 4, sizeof(arg));
        switch (op.code) {
        case BC_NOP: break;
        case BC_JMP: yes = 0; break;
        case BC_S_EQ: yes = socket->local.port == arg.no; break;
        case BC_S_GE: yes = socket->local.port >= arg.no; break;
        case BC_S_LE: yes = socket->local.port <= arg.no; break;
        case BC_D_EQ: yes = socket->peer.port == arg.no; break;
        case BC_D_GE: yes = socket->peer.port >= arg.no; break;
        case BC_D_LE: yes = socket->peer.port <= arg.no; break;
        case BC_AUTO: yes = !(socket->userlocks & SOCK_BINDPORT_LOCK); break;
        case BC_S_COND: case BC_D_COND: {
            uint8_t family = code[4], prefix = code[5];
            int32_t port;
            memcpy(&port, code + 8, 4);
            int source = op.code == BC_S_COND;
            if (port != -1 && port != (source ? socket->local.port : socket->peer.port)) {
                yes = 0;
                break;
            }
            const uint8_t *address = (const uint8_t *)(source ? src : dst), *want = code + 12;
            if (family && family != socket->family) {
                static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
                if (socket->family == LINUX_AF_INET6 && family == LINUX_AF_INET && !memcmp(address, mapped, 12) &&
                    prefix_match(address + 12, want, prefix))
                    break;
                yes = 0;
                break;
            }
            if (prefix && !prefix_match(address, want, prefix)) yes = 0;
            break;
        }
        case BC_DEV_COND: {
            uint32_t ifindex;
            memcpy(&ifindex, code + 4, 4);
            yes = ifindex == socket->ifindex;
            break;
        }
        case BC_MARK_COND: {
            uint32_t mark[2];
            memcpy(mark, code + 4, 8);
            yes = (socket->mark & mark[1]) == mark[0];
            break;
        }
        case BC_CGROUP_COND: {
            uint64_t id;
            memcpy(&id, code + 4, 8);
            yes = id == 0; // no socket of the instance is in a cgroup of its own
            break;
        }
        }
        unsigned step = yes ? op.yes : op.no;
        code += step;
        length -= (int)step;
    }
    return length == 0;
}

// valid_cc: `cc` bytes before the end is where an operation starts.
static int bc_valid_target(const uint8_t *code, int length, int cc) {
    while (length >= 0) {
        if (cc > length) return 0;
        if (cc == length) return 1;
        BcOp op;
        memcpy(&op, code, sizeof(op));
        if (op.yes < 4 || (op.yes & 3)) return 0;
        length -= op.yes;
        code += op.yes;
    }
    return 0;
}

// inet_diag_bc_audit: every operation whole and known, every jump to an operation or the end.
static int bc_audit(const uint8_t *bytecode, int size, int net_admin) {
    const uint8_t *code = bytecode;
    int length = size;
    while (length > 0) {
        if (length < 4) return -LINUX_EINVAL;
        BcOp op;
        memcpy(&op, code, sizeof(op));
        int min = 4;
        switch (op.code) {
        case BC_S_COND: case BC_D_COND: {
            if (length < 4 + 8) return -LINUX_EINVAL;
            int bytes = code[4] == 0 ? 0 : code[4] == LINUX_AF_INET ? 4 : code[4] == LINUX_AF_INET6 ? 16 : -1;
            if (bytes < 0) return -LINUX_EINVAL;
            min += 8 + bytes;
            if (length < min || code[5] > 8 * bytes) return -LINUX_EINVAL;
            break;
        }
        case BC_DEV_COND: min += 4; if (length < min) return -LINUX_EINVAL; break;
        case BC_S_EQ: case BC_S_GE: case BC_S_LE: case BC_D_EQ: case BC_D_GE: case BC_D_LE:
            min += 4;
            if (length < min) return -LINUX_EINVAL;
            break;
        case BC_MARK_COND:
            if (!net_admin) return -LINUX_EPERM;
            min += 8;
            if (length < min) return -LINUX_EINVAL;
            break;
        case BC_CGROUP_COND: min += 8; if (length < min) return -LINUX_EINVAL; break;
        case BC_AUTO: case BC_JMP: case BC_NOP: break;
        default: return -LINUX_EINVAL;
        }
        if (op.code != BC_NOP) {
            if (op.no < min || op.no > length + 4 || (op.no & 3)) return -LINUX_EINVAL;
            if (op.no < length && !bc_valid_target(bytecode, size, length - op.no)) return -LINUX_EINVAL;
        }
        if (op.yes < min || op.yes > length + 4 || (op.yes & 3)) return -LINUX_EINVAL;
        code += op.yes;
        length -= op.yes;
    }
    return length == 0 ? 0 : -LINUX_EINVAL;
}

typedef struct {
    KernelNlOutput *out;
    const KernelNlHeader *header;
    DiagRequest request;
    const uint8_t *bytecode;
    int bytecode_size, net_admin, exact, found;
    uint16_t reply_type;
    uint64_t *seen; // the inodes already answered
    unsigned seen_count, seen_capacity;
} Dump;

static void fill(Dump *dump, const KernelSocketDiag *socket) {
    DiagMessage message = {
        .family = socket->family, .state = socket->state, .uid = socket->uid, .inode = (uint32_t)socket->inode,
        .rqueue = socket->rqueue, .wqueue = socket->wqueue,
        .id = {.sport = big16(socket->local.port), .dport = big16(socket->peer.port), .ifindex = socket->ifindex,
               .cookie = {(uint32_t)socket->inode, (uint32_t)(socket->inode >> 32)}},
    };
    diag_address(socket, &socket->local.address, message.id.src);
    diag_address(socket, &socket->peer.address, message.id.dst);
    KernelNlOutput *out = dump->out;
    unsigned ext = dump->request.ext;
    size_t start = knl_begin(out, dump->reply_type, dump->exact ? 0 : KNL_F_MULTI, dump->header->seq, &message,
                             sizeof(message));
    knl_u8(out, INET_DIAG_SHUTDOWN, socket->shutdown);
    if (socket->family == LINUX_AF_INET && (ext & (1u << (INET_DIAG_TOS - 1)))) knl_u8(out, INET_DIAG_TOS, 0);
    if (socket->family == LINUX_AF_INET6) {
        if (ext & (1u << (INET_DIAG_TCLASS - 1))) knl_u8(out, INET_DIAG_TCLASS, 0);
        if (socket->state == TCP_LISTEN || socket->state == 7) knl_u8(out, INET_DIAG_SKV6ONLY, socket->v6only);
    }
    if (dump->net_admin) knl_u32(out, INET_DIAG_MARK, socket->mark);
    if (ext & ((1u << (INET_DIAG_CLASS_ID - 1)) | (1u << (INET_DIAG_TCLASS - 1)))) knl_u32(out, INET_DIAG_CLASS_ID, 0);
    if (ext & (1u << (INET_DIAG_MEMINFO - 1))) knl_attr(out, INET_DIAG_MEMINFO, (uint32_t[4]){0}, 16);
    if (ext & (1u << (INET_DIAG_SKMEMINFO - 1))) knl_attr(out, INET_DIAG_SKMEMINFO, (uint32_t[9]){0}, 36);
    knl_end(out, start);
}

static int already(Dump *dump, uint64_t inode) {
    for (unsigned i = 0; i < dump->seen_count; i++)
        if (dump->seen[i] == inode) return 1;
    if (dump->seen_count == dump->seen_capacity) {
        unsigned capacity = dump->seen_capacity ? 2 * dump->seen_capacity : 64;
        uint64_t *grown = realloc(dump->seen, capacity * sizeof(*grown));
        if (!grown) return 0;
        dump->seen = grown;
        dump->seen_capacity = capacity;
    }
    dump->seen[dump->seen_count++] = inode;
    return 0;
}

static int address_equal(const KernelSocketDiag *socket, const KernelNetAddress *address, const uint32_t want[4]) {
    uint32_t have[4];
    diag_address(socket, address, have);
    return !memcmp(have, want, 16);
}

// One socket against the request: a dump's state, port and bytecode filters (inet_diag_dump_icsk,
// udp_dump), or a lookup's exact names.
static void consider(Dump *dump, const KernelSocketDiag *socket) {
    const DiagRequest *r = &dump->request;
    if (socket->protocol != r->protocol || socket->family != r->family) return;
    if (dump->exact) {
        if (dump->found || big16(socket->local.port) != r->id.sport || big16(socket->peer.port) != r->id.dport ||
            !address_equal(socket, &socket->local.address, r->id.src) ||
            !address_equal(socket, &socket->peer.address, r->id.dst) ||
            (r->id.ifindex && r->id.ifindex != socket->ifindex))
            return;
        if (already(dump, socket->inode)) return;
        dump->found = 1;
        fill(dump, socket);
        return;
    }
    if (!(r->states & (1u << socket->state))) return;
    if (r->id.sport && r->id.sport != big16(socket->local.port)) return;
    if (r->id.dport && (socket->state == TCP_LISTEN || r->id.dport != big16(socket->peer.port))) return;
    if (dump->bytecode && !bc_run(dump->bytecode, dump->bytecode_size, socket)) return;
    if (already(dump, socket->inode)) return;
    fill(dump, socket);
}

static int visit_state(void *context, Instance *instance, const KernelSocketState *state) {
    KernelSocketDiag socket;
    if (!kernel_socket_state_diag(instance, state, 0, &socket)) consider(context, &socket);
    return 0;
}

// The sockets: the calling process's own first (their names are what it would read of them),
// then every other the instance's table holds.
static void walk(Dump *dump, Instance *instance) {
    KernelTask *task = kernel_current;
    GuestFdTable *table = task && task->process && task->process->files ? task->process->files->table : NULL;
    for (int fd = table ? guest_fd_next(table, 0) : -1; fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        const GuestFdResource *resource = guest_fd_get(table, fd);
        KernelSocketDiag socket;
        if (resource && !guest_socket_diag(*resource, &socket)) consider(dump, &socket);
    }
    kernel_socket_state_each(instance, visit_state, dump);
}

static int inet_request(Instance *instance, KernelNlOutput *out, const KernelNlHeader *header,
                        const DiagRequest *request, const uint8_t *attrs, size_t size, uint16_t reply_type) {
    int known = request->protocol == PROTO_TCP || request->protocol == PROTO_UDP || request->protocol == PROTO_UDPLITE;
    int net_admin = kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_ADMIN);
    if (header->type == SOCK_DESTROY) return known ? -LINUX_EOPNOTSUPP : -LINUX_ENOENT;
    Dump dump = {.out = out, .header = header, .request = *request, .net_admin = net_admin, .reply_type = reply_type};
    if ((header->flags & KNL_F_DUMP) != KNL_F_DUMP) {
        if (!known) return -LINUX_ENOENT;
        dump.exact = 1;
        walk(&dump, instance);
        free(dump.seen);
        return dump.found ? 0 : -LINUX_ENOENT;
    }
    // __inet_diag_dump_start: the filter's bytecode, audited.
    size_t pos = 0;
    while (size - pos >= KNL_ATTR) {
        uint16_t attr[2];
        memcpy(attr, attrs + pos, sizeof(attr));
        if (attr[0] < KNL_ATTR || attr[0] > size - pos) break;
        if ((attr[1] & 0x3fffu) == INET_DIAG_REQ_BYTECODE) {
            dump.bytecode = attrs + pos + KNL_ATTR;
            dump.bytecode_size = attr[0] - KNL_ATTR;
            int error = bc_audit(dump.bytecode, dump.bytecode_size, net_admin);
            if (error) return error;
        }
        pos += knl_align(attr[0]);
    }
    int error = 0;
    if (!known) error = -LINUX_ENOENT;
    else if (request->protocol != PROTO_UDPLITE) walk(&dump, instance);
    free(dump.seen);
    knl_done(out, header->seq, error);
    return KNL_DUMPED;
}

int kernel_sock_diag_request(Instance *instance, KernelNlOutput *out, const KernelNlHeader *header,
                             const uint8_t *payload, size_t size) {
    if (header->type == TCPDIAG_GETSOCK || header->type == DCCPDIAG_GETSOCK) {
        // inet_diag_rcv_msg_compat: the older request, for TCP (or DCCP, which no kernel of the
        // instance's has), answered with messages of its own type.
        if (size < sizeof(DiagRequestOld)) return -LINUX_EINVAL;
        DiagRequestOld old;
        memcpy(&old, payload, sizeof(old));
        DiagRequest request = {.family = old.family, .ext = old.ext, .states = old.states, .id = old.id,
                               .protocol = header->type == TCPDIAG_GETSOCK ? PROTO_TCP : PROTO_DCCP};
        return inet_request(instance, out, header, &request, payload + sizeof(old), size - sizeof(old),
                            header->type);
    }
    if (header->type != SOCK_DIAG_BY_FAMILY && header->type != SOCK_DESTROY) return -LINUX_EINVAL;
    if (size < 2) return -LINUX_EINVAL;
    if (payload[0] >= LINUX_AF_MAX) return -LINUX_EINVAL;
    if (payload[0] != LINUX_AF_INET && payload[0] != LINUX_AF_INET6) return -LINUX_ENOENT;
    if (size < sizeof(DiagRequest)) return -LINUX_EINVAL;
    DiagRequest request;
    memcpy(&request, payload, sizeof(request));
    return inet_request(instance, out, header, &request, payload + sizeof(request), size - sizeof(request),
                        SOCK_DIAG_BY_FAMILY);
}

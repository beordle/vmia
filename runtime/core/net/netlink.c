#include "core/net/netlink.h"
#include "core/fd/shared_status.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/net/identity.h"
#include "core/event/waiter.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    NLMSG_NOOP    = 1,
    NLMSG_ERROR   = 2,
    NLMSG_DONE    = 3,
    NLM_F_REQUEST = 1,
    NLM_F_MULTI   = 2,
    NLM_F_ACK     = 4,
    NLM_F_CAPPED  = 0x100,
    NFLOG_CONFIG  = 0x0401,
    NFLOG_CMD     = 1,
    NFLOG_MODE    = 2,
    NFLOG_BIND    = 1,
    NFLOG_UNBIND  = 2,
    NFLOG_PF_BIND = 3,
    NFLOG_PF_UNBIND = 4,
    NFPROTO_COUNT = 13,
    RTM_NEWLINK   = 16,
    RTM_GETLINK   = 18,
    RTM_NEWADDR   = 20,
    RTM_DELADDR   = 21,
    RTMGRP_IPV4_IFADDR = 0x10,
    NLM_F_EXCL    = 0x200,
    RTM_GETADDR   = 22,
    RTM_NEWROUTE  = 24,
    RTM_GETROUTE  = 26,
    IFLA_ADDRESS   = 1,
    IFLA_BROADCAST = 2,
    IFLA_IFNAME    = 3,
    IFLA_MTU       = 4,
    IFLA_TXQLEN    = 13,
    IFLA_OPERSTATE = 16,
    IFA_ADDRESS    = 1,
    IFA_LOCAL     = 2,
    IFA_LABEL     = 3,
    IFA_BROADCAST = 4,
    RTA_DST       = 1,
    RTA_OIF       = 4,
    RTA_GATEWAY   = 5,
    RTA_PREFSRC   = 7,
    RTA_TABLE     = 15,
    LINUX_AF_INET_NL  = 2,
    LINUX_AF_INET6_NL = 10,
};

typedef struct {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
} LinuxSockaddrNl;
_Static_assert(sizeof(LinuxSockaddrNl) == 12, "Linux sockaddr_nl size");

typedef struct {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
} LinuxNlMsgHdr;
_Static_assert(sizeof(LinuxNlMsgHdr) == 16, "Linux nlmsghdr size");

typedef struct {
    uint8_t  ifi_family;
    uint8_t  pad;
    uint16_t ifi_type;
    int32_t  ifi_index;
    uint32_t ifi_flags;
    uint32_t ifi_change;
} LinuxIfInfoMsg;
_Static_assert(sizeof(LinuxIfInfoMsg) == 16, "Linux ifinfomsg size");

typedef struct {
    uint8_t  ifa_family;
    uint8_t  ifa_prefixlen;
    uint8_t  ifa_flags;
    uint8_t  ifa_scope;
    uint32_t ifa_index;
} LinuxIfAddrMsg;
_Static_assert(sizeof(LinuxIfAddrMsg) == 8, "Linux ifaddrmsg size");

typedef struct {
    uint8_t  rtm_family;
    uint8_t  rtm_dst_len;
    uint8_t  rtm_src_len;
    uint8_t  rtm_tos;
    uint8_t  rtm_table;
    uint8_t  rtm_protocol;
    uint8_t  rtm_scope;
    uint8_t  rtm_type;
    uint32_t rtm_flags;
} LinuxRtMsg;
_Static_assert(sizeof(LinuxRtMsg) == 12, "Linux rtmsg size");

typedef struct {
    uint16_t rta_len;
    uint16_t rta_type;
} LinuxRtAttr;
_Static_assert(sizeof(LinuxRtAttr) == 4, "Linux rtattr size");

// A netlink socket (core/net/uevent.h): its record, in the instance's table, which every holder of
// its open description shares (fork, SCM_RIGHTS, exec: the record's object). Its replies wait in
// the record; hotplug events are the instance's queues (KernelUevents, the camera's), which the
// record's cursors read.
typedef struct {
    Instance *instance;
    KernelNetlinkShared *table;
    KernelObjectId id;
    KernelNetlinkRecord *record;
    KernelWakeWatch watch; // what wakes its readers
    GuestFileDescription *wrapper;
    int overflow; // during a request: the pool had no packet left
} NetlinkSocket;

static void table_lock(const NetlinkSocket *nl) { kernel_ptable_lock_word(nl->instance->processes, &nl->table->lock); }
static void table_unlock(const NetlinkSocket *nl) { kernel_ptable_unlock_word(&nl->table->lock); }

static uint32_t *packet_next(KernelNetlinkShared *table, uint32_t index) { return &table->packets[index - 1].next; }

// Under the table's lock.
static void free_replies(KernelNetlinkShared *table, KernelNetlinkRecord *record) {
    while (record->head) {
        uint32_t index = record->head;
        record->head = *packet_next(table, index);
        *packet_next(table, index) = table->free_packet;
        table->free_packet = index;
    }
    record->tail = 0;
}

static int port_taken(const KernelNetlinkShared *table, uint32_t protocol, uint32_t port, const KernelNetlinkRecord *self) {
    for (uint32_t index = table->used; index; index = table->records[index - 1].next_used) {
        const KernelNetlinkRecord *record = &table->records[index - 1];
        if (record != self && record->protocol == protocol && record->port == port) return 1;
    }
    return 0;
}

// Linux's autobind: the process's pid when no socket of the protocol has it, else a port of its own.
static uint32_t autobind(KernelNetlinkShared *table, uint32_t protocol, uint32_t preferred,
                         const KernelNetlinkRecord *self) {
    if (preferred && !port_taken(table, protocol, preferred, self)) return preferred;
    uint32_t port;
    do port = UINT32_C(0x80000000) | (++table->next_port & INT32_MAX);
    while (port_taken(table, protocol, port, self));
    return port;
}

// Under the lock: a socket that has no port gets one (autobind), as Linux binds one at its first
// bind with port 0, send or connect: the calling process's pid when free.
static void bind_locked(NetlinkSocket *nl) {
    KernelNetlinkRecord *record = nl->record;
    if (record->port) return;
    uint32_t pid = kernel_current && kernel_current->process ? (uint32_t)kernel_current->process->pid : 0;
    record->port = autobind(nl->table, record->protocol, pid, record);
}

// Under the lock: the records whose object is gone (the last holder closed it, or its process
// ended) let go of their replies and their ports.
static void reap_locked(NetlinkSocket *nl) {
    KernelNetlinkShared *table = nl->table;
    uint32_t *link = &table->used;
    while (*link) {
        uint32_t slot = *link;
        KernelNetlinkRecord *record = &table->records[slot - 1u];
        if (kernel_object_live(nl->instance->objects, record->id)) {
            link = &record->next_used;
            continue;
        }
        *link = record->next_used;
        free_replies(table, record);
        *record = (KernelNetlinkRecord){0};
        KERNEL_SLOT_POOL_FREE(table, record_pool, slot);
    }
}

static inline size_t nl_align4(size_t n) { return (n + 3u) & ~(size_t)3u; }

typedef struct {
    uint8_t buf[4096];
    size_t len;
} NlBuilder;

static void nlb_append(NlBuilder *b, const void *src, size_t n) {
    if (b->len + n <= sizeof(b->buf)) {
        memcpy(b->buf + b->len, src, n);
        b->len += n;
    }
}

static void nlb_pad4(NlBuilder *b) {
    size_t aligned = nl_align4(b->len);
    if (aligned <= sizeof(b->buf)) {
        memset(b->buf + b->len, 0, aligned - b->len);
        b->len = aligned;
    }
}

static void nlb_add_attr(NlBuilder *b, uint16_t type, const void *val, size_t vlen) {
    LinuxRtAttr attr = {.rta_len = (uint16_t)(sizeof(LinuxRtAttr) + vlen), .rta_type = type};
    nlb_append(b, &attr, sizeof(attr));
    nlb_append(b, val, vlen);
    nlb_pad4(b);
}

// Under the lock: one reply on the socket's queue. A pool with no packet left marks the request
// (overflow), which then fails with ENOBUFS as a full receive buffer does.
static void nl_enqueue(NetlinkSocket *nl, const void *data, size_t len) {
    KernelNetlinkShared *table = nl->table;
    if (nl->overflow || len > KERNEL_NETLINK_PACKET) {
        nl->overflow = 1;
        return;
    }
    uint32_t index = table->free_packet;
    if (index) table->free_packet = *packet_next(table, index);
    else if (table->packets_used < KERNEL_NETLINK_PACKETS) index = ++table->packets_used;
    if (!index) {
        nl->overflow = 1;
        return;
    }
    KernelNetlinkPacket *packet = &table->packets[index - 1];
    packet->next = 0;
    packet->length = (uint32_t)len;
    packet->groups = 0;
    memcpy(packet->bytes, data, len);
    KernelNetlinkRecord *record = nl->record;
    if (record->tail) *packet_next(table, record->tail) = index;
    else record->head = index;
    record->tail = index;
}

// The guest's interfaces, addresses and routes are its network identity's (core/net/identity.h).

static void emit_begin(NlBuilder *b, uint16_t type, uint32_t seq, uint32_t pid, const void *body, size_t size) {
    LinuxNlMsgHdr hdr = {.nlmsg_type = type, .nlmsg_flags = NLM_F_MULTI, .nlmsg_seq = seq, .nlmsg_pid = pid};
    b->len = 0;
    nlb_append(b, &hdr, sizeof(hdr));
    nlb_append(b, body, size);
}

static void emit_end(NetlinkSocket *nl, NlBuilder *b) {
    uint32_t total = (uint32_t)b->len;
    memcpy(b->buf, &total, sizeof(total));
    nl_enqueue(nl, b->buf, b->len);
}

static int is_loopback(const KernelNetInterface *device) { return device->type == 772; }

static void emit_newlink(NetlinkSocket *nl, uint32_t seq, uint32_t pid, const KernelNetInterface *device,
                         int hide_link_address) {
    NlBuilder b;
    LinuxIfInfoMsg ifi = {.ifi_type = device->type, .ifi_index = device->index, .ifi_flags = device->flags};
    emit_begin(&b, RTM_NEWLINK, seq, pid, &ifi, sizeof(ifi));
    static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint32_t mtu = device->mtu, queue = 1000;
    uint8_t oper_up = 6; // IF_OPER_UP
    nlb_add_attr(&b, IFLA_IFNAME, device->name, strlen(device->name) + 1);
    nlb_add_attr(&b, IFLA_MTU, &mtu, sizeof(mtu));
    nlb_add_attr(&b, IFLA_TXQLEN, &queue, sizeof(queue));
    nlb_add_attr(&b, IFLA_ADDRESS, kernel_net_link_address(device, hide_link_address), 6);
    nlb_add_attr(&b, IFLA_BROADCAST, is_loopback(device) ? device->mac : broadcast, 6);
    nlb_add_attr(&b, IFLA_OPERSTATE, &oper_up, sizeof(oper_up));
    emit_end(nl, &b);
}

static void emit_addr4(NetlinkSocket *nl, uint32_t seq, uint32_t pid, const KernelNetInterface *device,
                       unsigned type, unsigned groups) {
    NlBuilder b;
    LinuxIfAddrMsg ifa = {.ifa_family = LINUX_AF_INET_NL, .ifa_prefixlen = device->ipv4_prefix,
                          .ifa_flags = 0x80, // IFA_F_PERMANENT
                          .ifa_scope = is_loopback(device) ? 254 : 0, .ifa_index = (uint32_t)device->index};
    emit_begin(&b, type, seq, pid, &ifa, sizeof(ifa));
    if (groups) memset(b.buf + offsetof(LinuxNlMsgHdr, nlmsg_flags), 0, 2);
    nlb_add_attr(&b, IFA_ADDRESS, device->ipv4, 4);
    nlb_add_attr(&b, IFA_LOCAL, device->ipv4, 4);
    if (!is_loopback(device)) {
        uint32_t address, mask = device->ipv4_prefix ? 0xffffffffu << (32 - device->ipv4_prefix) : 0;
        uint8_t broadcast[4];
        address = (uint32_t)device->ipv4[0] << 24 | (uint32_t)device->ipv4[1] << 16 |
                  (uint32_t)device->ipv4[2] << 8 | device->ipv4[3];
        address |= ~mask;
        for (int i = 0; i < 4; ++i) broadcast[i] = (uint8_t)(address >> (24 - 8 * i));
        nlb_add_attr(&b, IFA_BROADCAST, broadcast, 4);
    }
    nlb_add_attr(&b, IFA_LABEL, device->name, strlen(device->name) + 1);
    emit_end(nl, &b);
    if (groups && !nl->overflow) nl->table->packets[nl->record->tail - 1].groups = groups;
}

static void emit_newaddr6(NetlinkSocket *nl, uint32_t seq, uint32_t pid, const KernelNetInterface *device) {
    NlBuilder b;
    LinuxIfAddrMsg ifa = {.ifa_family = LINUX_AF_INET6_NL, .ifa_prefixlen = device->ipv6_prefix, .ifa_flags = 0x80,
                          .ifa_scope = device->ipv6_scope, .ifa_index = (uint32_t)device->index};
    emit_begin(&b, RTM_NEWADDR, seq, pid, &ifa, sizeof(ifa));
    nlb_add_attr(&b, IFA_ADDRESS, device->ipv6, 16);
    emit_end(nl, &b);
}

// The uplink's routes: the default one through the gateway, and the one of its own subnet.
static void emit_routes(NetlinkSocket *nl, uint32_t seq, uint32_t pid) {
    const KernelNetIdentity *identity = &kernel_net_identity;
    const KernelNetInterface *uplink = identity->uplink;
    uint32_t oif = (uint32_t)uplink->index, table = 254; // RT_TABLE_MAIN
    for (int subnet = 0; subnet < 2; ++subnet) {
        NlBuilder b;
        LinuxRtMsg rtm = {
            .rtm_family = LINUX_AF_INET_NL,
            .rtm_dst_len = subnet ? uplink->ipv4_prefix : 0,
            .rtm_table = 254,
            .rtm_protocol = subnet ? 2 : 3, // RTPROT_KERNEL, RTPROT_BOOT
            .rtm_scope = subnet ? 253 : 0,  // RT_SCOPE_LINK, RT_SCOPE_UNIVERSE
            .rtm_type = 1,                  // RTN_UNICAST
        };
        emit_begin(&b, RTM_NEWROUTE, seq, pid, &rtm, sizeof(rtm));
        nlb_add_attr(&b, RTA_TABLE, &table, sizeof(table));
        if (subnet) {
            uint8_t network[4];
            for (int i = 0; i < 4; ++i) {
                int bits = uplink->ipv4_prefix > 8 * i ? uplink->ipv4_prefix - 8 * i : 0;
                network[i] = uplink->ipv4[i] & (bits >= 8 ? 0xff : (uint8_t)(0xff00 >> bits));
            }
            nlb_add_attr(&b, RTA_DST, network, 4);
            nlb_add_attr(&b, RTA_PREFSRC, uplink->ipv4, 4);
        } else {
            nlb_add_attr(&b, RTA_GATEWAY, identity->gateway, 4);
        }
        nlb_add_attr(&b, RTA_OIF, &oif, sizeof(oif));
        emit_end(nl, &b);
    }
}

static void emit_done(NetlinkSocket *nl, uint32_t seq, uint32_t pid) {
    struct {
        LinuxNlMsgHdr hdr;
        int32_t err;
    } done = {
        .hdr = {
            .nlmsg_len = sizeof(done),
            .nlmsg_type = NLMSG_DONE,
            .nlmsg_flags = NLM_F_MULTI,
            .nlmsg_seq = seq,
            .nlmsg_pid = pid,
        },
        .err = 0,
    };
    nl_enqueue(nl, &done, sizeof(done));
}

static void notify_readers(NetlinkSocket *nl) {
    kernel_wake_notify(nl->instance->wake, &nl->record->readable, GUEST_EVENT_IN);
}

int kernel_net_uplink_assigned(const Instance *instance) {
    return !instance || !instance->netlink || !atomic_load(&instance->netlink->uplink_unassigned);
}

// Serialize address changes, dumps and multicast delivery under the same instance lock.
static void uplink_locked(Instance *instance, int present) {
    if (kernel_net_uplink_assigned(instance) == present) return;
    NetlinkSocket nl = {.instance = instance, .table = instance->netlink};
    atomic_store(&nl.table->uplink_unassigned, !present);
    for (uint32_t index = nl.table->used; index; index = nl.record->next_used) {
        nl.record = &nl.table->records[index - 1];
        if (nl.record->protocol != LINUX_NETLINK_ROUTE || !(nl.record->groups & RTMGRP_IPV4_IFADDR)) continue;
        nl.overflow = 0;
        emit_addr4(&nl, 0, 0, kernel_net_identity.uplink, present ? RTM_NEWADDR : RTM_DELADDR, RTMGRP_IPV4_IFADDR);
        if (!nl.overflow) notify_readers(&nl);
    }
}

int kernel_net_uplink_set(Instance *instance, int present) {
    if (!instance || !instance->netlink) return present ? 0 : -LINUX_EOPNOTSUPP;
    NetlinkSocket nl = {.instance = instance, .table = instance->netlink};
    table_lock(&nl);
    uplink_locked(instance, present);
    table_unlock(&nl);
    return 0;
}

// Android quota2 uses the legacy ULOG format on NETLINK_NFLOG group 1.
// Only transitions to zero generate events. Do not hold the accounting lock here.
void kernel_netlink_quota(Instance *instance, unsigned hook, const char *in, const char *out, const char *name) {
    if (!instance->netlink) return;
    struct {
        LinuxNlMsgHdr header;
        uint64_t mark, sec, usec;
        uint32_t hook;
        char input[16], output[16];
        uint64_t length;
        char prefix[32];
        uint8_t mac_len, mac[80];
    } message = {.header = {.nlmsg_len = sizeof(message), .nlmsg_type = 112}, .hook = hook};
    _Static_assert(sizeof(message) == 208, "64-bit ulog_packet_msg");
    snprintf(message.input, sizeof(message.input), "%s", in);
    snprintf(message.output, sizeof(message.output), "%s", out);
    snprintf(message.prefix, sizeof(message.prefix), "%s", name);
    NetlinkSocket nl = {.instance = instance, .table = instance->netlink};
    table_lock(&nl);
    for (uint32_t slot = nl.table->used; slot; slot = nl.record->next_used) {
        nl.record = &nl.table->records[slot - 1];
        if (nl.record->protocol != LINUX_NETLINK_NFLOG || !(nl.record->groups & 1)) continue;
        nl.overflow = 0;
        nl_enqueue(&nl, &message, sizeof(message));
        if (!nl.overflow) notify_readers(&nl);
    }
    table_unlock(&nl);
}

// NFLOG group assignments belong to the shared socket. The instance currently
// has no packet-filter rules that produce log records.
static int nflog_config(NetlinkSocket *nl, const unsigned char *bytes, size_t length) {
    if (length < 4 || bytes[1] != 0) return -LINUX_EINVAL;
    unsigned family = bytes[0];
    uint32_t group = (uint32_t)((bytes[2] << 8) | bytes[3]) + 1;
    unsigned command = 0, mode = 0;
    uint32_t range = 0;
    bool set_mode = false;

    size_t offset = 4;
    while (offset < length) {
        LinuxRtAttr attr;
        size_t left = length - offset;
        if (left < sizeof(attr)) return -LINUX_EINVAL;
        memcpy(&attr, bytes + offset, sizeof(attr));
        if (attr.rta_len < sizeof(attr) || attr.rta_len > left) return -LINUX_EINVAL;
        const unsigned char *value = bytes + offset + sizeof(attr);
        size_t size = attr.rta_len - sizeof(attr);
        if (attr.rta_type == NFLOG_CMD && size == 1) command = value[0];
        else if (attr.rta_type == NFLOG_MODE && size >= 5) {
            range = (uint32_t)value[0] << 24 | (uint32_t)value[1] << 16 | (uint32_t)value[2] << 8 | value[3];
            mode = value[4];
            if (mode > 2) return -LINUX_EINVAL;
            set_mode = true;
        } else if (attr.rta_type == NFLOG_CMD || attr.rta_type == NFLOG_MODE) {
            return -LINUX_EINVAL;
        } else {
            return -LINUX_EOPNOTSUPP;
        }
        offset += nl_align4(attr.rta_len);
    }

    if (command == NFLOG_PF_BIND || command == NFLOG_PF_UNBIND) {
        if (family >= NFPROTO_COUNT) return command == NFLOG_PF_BIND ? -LINUX_EINVAL : 0;
        uint32_t bit = UINT32_C(1) << family;
        if (command == NFLOG_PF_BIND) nl->table->nflog_families |= bit;
        else nl->table->nflog_families &= ~bit;
        return 0;
    }
    KernelNflogGroup *binding = NULL, *available = NULL;
    for (uint32_t slot = nl->table->used; slot; slot = nl->table->records[slot - 1].next_used) {
        KernelNetlinkRecord *record = &nl->table->records[slot - 1];
        if (record->protocol != LINUX_NETLINK_NETFILTER) continue;
        for (unsigned i = 0; i < KERNEL_NFLOG_GROUPS_PER_SOCKET; ++i) {
            KernelNflogGroup *candidate = &record->nflog[i];
            if (candidate->number == group) {
                if (record != nl->record) return -LINUX_EPERM;
                binding = candidate;
            }
            if (record == nl->record && !candidate->number && !available) available = candidate;
        }
    }
    switch (command) {
        case NFLOG_BIND:
            if (binding) return -LINUX_EBUSY;
            if (!available) return -LINUX_ENOBUFS;
            binding = available;
            *binding = (KernelNflogGroup){.number = group, .copy_mode = 2, .copy_range = UINT16_MAX};
            break;
        case NFLOG_UNBIND:
            if (!binding) return -LINUX_ENODEV;
            *binding = (KernelNflogGroup){0};
            return 0;
        case 0:
            if (!binding) return -LINUX_ENODEV;
            break;
        default: return -LINUX_EOPNOTSUPP;
    }
    if (set_mode) {
        binding->copy_range = range;
        binding->copy_mode = (uint8_t)mode;
    }
    return 0;
}

static void nl_ack(NetlinkSocket *nl, const LinuxNlMsgHdr *request, int result) {
    if (!result && !(request->nlmsg_flags & NLM_F_ACK)) return;
    struct {
        LinuxNlMsgHdr header;
        int32_t error;
        LinuxNlMsgHdr request;
    } ack = {
        .header = {.nlmsg_len = sizeof(ack), .nlmsg_type = NLMSG_ERROR, .nlmsg_flags = NLM_F_CAPPED,
                   .nlmsg_seq = request->nlmsg_seq, .nlmsg_pid = nl->record->port},
        .error = result,
        .request = *request,
    };
    nl_enqueue(nl, &ack, sizeof(ack));
}

// Address mutations are restricted to the IPv4 lease backed by this transport. Validate
// all attributes before changing visibility, including the broadcast address if supplied.
static int route_address(NetlinkSocket *nl, const LinuxNlMsgHdr *request, const uint8_t *buf) {
    if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_ADMIN)) return -LINUX_EPERM;
    LinuxIfAddrMsg m;
    unsigned pos = sizeof(*request) + sizeof(m);
    if (request->nlmsg_len < pos) return -LINUX_EINVAL;
    memcpy(&m, buf + sizeof(*request), sizeof(m));
    if (m.ifa_family != LINUX_AF_INET_NL) return -LINUX_EAFNOSUPPORT;
    const KernelNetInterface *device = kernel_net_interface(NULL, (int32_t)m.ifa_index);
    if (!device) return -LINUX_ENODEV;
    if (m.ifa_prefixlen > 32) return -LINUX_EINVAL;
    if (device != kernel_net_identity.uplink || m.ifa_prefixlen != device->ipv4_prefix ||
        m.ifa_scope || (m.ifa_flags & ~0x80u)) return -LINUX_EOPNOTSUPP;
    int address = 0, add = request->nlmsg_type == RTM_NEWADDR;
    while (pos < request->nlmsg_len) {
        LinuxRtAttr attr;
        unsigned left = request->nlmsg_len - pos;
        if (left < sizeof(attr)) return -LINUX_EINVAL;
        memcpy(&attr, buf + pos, sizeof(attr));
        if (attr.rta_len < sizeof(attr) || attr.rta_len > left) return -LINUX_EINVAL;
        const uint8_t *data = buf + pos + sizeof(attr);
        if (attr.rta_type != IFA_LOCAL && attr.rta_type != IFA_ADDRESS && attr.rta_type != IFA_BROADCAST)
            return -LINUX_EOPNOTSUPP;
        if (attr.rta_len != sizeof(attr) + 4) return -LINUX_EINVAL;
        if (attr.rta_type == IFA_BROADCAST) {
            uint32_t mask = m.ifa_prefixlen ? UINT32_MAX << (32 - m.ifa_prefixlen) : 0;
            for (unsigned j = 0; j < 4; j++)
                if (data[j] != (uint8_t)(device->ipv4[j] | (~mask >> (24 - j * 8)))) return -LINUX_EOPNOTSUPP;
        } else {
            if (memcmp(device->ipv4, data, 4)) return add ? -LINUX_EOPNOTSUPP : -LINUX_EADDRNOTAVAIL;
            address = 1;
        }
        pos += nl_align4(attr.rta_len);
    }
    if (!address) return -LINUX_EINVAL;
    int present = kernel_net_uplink_assigned(nl->instance);
    if (!add && !present) return -LINUX_EADDRNOTAVAIL;
    if (add && present && (request->nlmsg_flags & NLM_F_EXCL)) return -LINUX_EEXIST;
    uplink_locked(nl->instance, add);
    return 0;
}

static void nfnetlink_request(NetlinkSocket *nl, const LinuxNlMsgHdr *request, const void *buf, size_t len) {
    if (!(request->nlmsg_flags & NLM_F_REQUEST)) return;
    if (request->nlmsg_len < sizeof(*request) || request->nlmsg_len > len) return;
    int result = -LINUX_EPERM;
    if (kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_ADMIN)) {
        result = request->nlmsg_type == NFLOG_CONFIG
            ? nflog_config(nl, (const unsigned char *)buf + sizeof(*request), request->nlmsg_len - sizeof(*request))
            : -LINUX_EOPNOTSUPP;
    }
    nl_ack(nl, request, result);
}

static int nl_handle_request(NetlinkSocket *nl, const void *buf, size_t len) {
    if (nl->record->protocol == LINUX_NETLINK_NFLOG) return -LINUX_ECONNREFUSED;
    if (len < sizeof(LinuxNlMsgHdr)) return -LINUX_EINVAL;
    LinuxNlMsgHdr req;
    memcpy(&req, buf, sizeof(req));
    uint32_t seq = req.nlmsg_seq;
    int hide_link_address = req.nlmsg_type == RTM_GETLINK &&
                            kernel_cred_darwin_system_info(kernel_current, "net.link.addr");

    table_lock(nl);
    bind_locked(nl);
    KernelNetlinkRecord *record = nl->record;
    uint32_t pid = record->port, tail = record->tail;
    nl->overflow = 0;
    if (record->protocol == LINUX_NETLINK_NETFILTER) {
        nfnetlink_request(nl, &req, buf, len);
    } else if (record->protocol == LINUX_NETLINK_ROUTE) {
        // The family a dump asks for (struct rtgen_family, or the first byte of the message
        // that takes its place); AF_UNSPEC is every family.
        uint8_t family = len > sizeof(req) ? ((const uint8_t *)buf)[sizeof(req)] : 0;
        const KernelNetIdentity *identity = &kernel_net_identity;
        if (req.nlmsg_type == RTM_NEWADDR || req.nlmsg_type == RTM_DELADDR) {
            if ((req.nlmsg_flags & NLM_F_REQUEST) && req.nlmsg_len >= sizeof(req) && req.nlmsg_len <= len)
                nl_ack(nl, &req, route_address(nl, &req, buf));
        } else if (req.nlmsg_type == RTM_GETLINK) {
            for (size_t i = 0; i < identity->interface_count; ++i)
                emit_newlink(nl, seq, pid, &identity->interfaces[i], hide_link_address);
            emit_done(nl, seq, pid);
        } else if (req.nlmsg_type == RTM_GETADDR) {
            for (size_t i = 0; i < identity->interface_count; ++i) {
                const KernelNetInterface *device = &identity->interfaces[i];
                if (family != LINUX_AF_INET6_NL && (device != identity->uplink || kernel_net_uplink_assigned(nl->instance)))
                    emit_addr4(nl, seq, pid, device, RTM_NEWADDR, 0);
                if (family != LINUX_AF_INET_NL && device->ipv6_prefix) emit_newaddr6(nl, seq, pid, device);
            }
            emit_done(nl, seq, pid);
        } else if (req.nlmsg_type == RTM_GETROUTE) {
            if (family != LINUX_AF_INET6_NL && kernel_net_uplink_assigned(nl->instance)) emit_routes(nl, seq, pid);
            emit_done(nl, seq, pid);
        } else {
            emit_done(nl, seq, pid);
        }
    }
    int overflow = nl->overflow;
    if (overflow) {
        // What this request queued goes again: the replies before it stay.
        KernelNetlinkShared *table = nl->table;
        uint32_t first = tail ? *packet_next(table, tail) : record->head;
        if (tail) *packet_next(table, tail) = 0;
        else record->head = 0;
        record->tail = tail;
        while (first) {
            uint32_t next = *packet_next(table, first);
            *packet_next(table, first) = table->free_packet;
            table->free_packet = first;
            first = next;
        }
    }
    table_unlock(nl);
    if (overflow) return -LINUX_ENOBUFS;
    notify_readers(nl);
    return (int)len;
}

static uint64_t udev_head(Instance *instance) {
    KernelUevents *queue = instance->uevents;
    kernel_ptable_lock_word(instance->processes, &queue->lock);
    uint64_t head = queue->head;
    kernel_ptable_unlock_word(&queue->lock);
    return head;
}

static int hotplug(const NetlinkSocket *nl) {
    return nl->record->protocol == LINUX_NETLINK_KOBJECT_UEVENT;
}

static int udev_publish(NetlinkSocket *nl, const void *data, size_t len, const void *addr, uint32_t addrlen) {
    if (!hotplug(nl) || !addr || addrlen < sizeof(LinuxSockaddrNl)) return -LINUX_EOPNOTSUPP;
    LinuxSockaddrNl address;
    memcpy(&address, addr, sizeof(address));
    if (address.nl_family != LINUX_AF_NETLINK ||
        !(address.nl_pid ? address.nl_groups == 0 : address.nl_groups == 2))
        return -LINUX_EOPNOTSUPP;
    if (!kernel_current || !kernel_current->process || kernel_current->process->instance != nl->instance ||
        kernel_current->cred.uid || kernel_current->cred.euid || kernel_current->cred.gid)
        return -LINUX_EPERM;
    if (len < 40 || len > KERNEL_UDEV_MESSAGE_MAX || memcmp(data, "libudev", 8))
        return -LINUX_EINVAL;
    table_lock(nl);
    bind_locked(nl);
    uint32_t port = nl->record->port;
    table_unlock(nl);
    Instance *instance = nl->instance;
    KernelUevents *queue = instance->uevents;
    kernel_ptable_lock_word(instance->processes, &queue->lock);
    KernelUdevPacket *packet = &queue->packets[queue->head % KERNEL_UDEV_PACKETS];
    packet->port = port;
    packet->pid = (uint32_t)kernel_current->process->pid;
    packet->destination = address.nl_pid;
    packet->length = (uint32_t)len;
    memcpy(packet->bytes, data, len);
    ++queue->head;
    kernel_ptable_unlock_word(&queue->lock);
    kernel_wake_notify(instance->wake, &queue->changed, GUEST_EVENT_IN);
    return (int)len;
}

// Under the socket's lock and queue->lock. A private daemon-to-worker message is invisible to
// other sockets.
static int udev_next_locked(KernelNetlinkRecord *record, const KernelUevents *queue) {
    if (queue->head - record->udev_cursor > KERNEL_UDEV_PACKETS) {
        record->udev_cursor = queue->head - KERNEL_UDEV_PACKETS;
        return -LINUX_ENOBUFS;
    }
    while (record->udev_cursor < queue->head) {
        const KernelUdevPacket *packet = &queue->packets[record->udev_cursor % KERNEL_UDEV_PACKETS];
        if (packet->destination ? packet->destination == record->port : (record->groups & 2) != 0) return 0;
        ++record->udev_cursor;
    }
    return -LINUX_EAGAIN;
}

// Under the socket's lock.
static bool udev_pending(NetlinkSocket *nl) {
    Instance *instance = nl->instance;
    KernelUevents *queue = instance->uevents;
    KernelNetlinkRecord *record = nl->record;
    kernel_ptable_lock_word(instance->processes, &queue->lock);
    uint64_t cursor = record->udev_cursor;
    bool pending = udev_next_locked(record, queue) != -LINUX_EAGAIN;
    if (queue->head - cursor > KERNEL_UDEV_PACKETS) record->udev_cursor = cursor;
    kernel_ptable_unlock_word(&queue->lock);
    return pending;
}

// Under the socket's lock.
static int udev_receive(NetlinkSocket *nl, void *buf, size_t len, bool peek, size_t *full_len,
                        uint32_t *sender, uint32_t *groups, uint32_t *credential_pid) {
    Instance *instance = nl->instance;
    KernelUevents *queue = instance->uevents;
    KernelNetlinkRecord *record = nl->record;
    kernel_ptable_lock_word(instance->processes, &queue->lock);
    int error = udev_next_locked(record, queue);
    if (!error) {
        const KernelUdevPacket *packet = &queue->packets[record->udev_cursor % KERNEL_UDEV_PACKETS];
        *full_len = packet->length;
        *sender = packet->port;
        *groups = packet->destination ? 0 : 2;
        if (credential_pid) *credential_pid = packet->pid;
        if (len) memcpy(buf, packet->bytes, *full_len < len ? *full_len : len);
        if (!peek) ++record->udev_cursor;
    }
    kernel_ptable_unlock_word(&queue->lock);
    return error;
}

static int64_t nl_read_pkt(NetlinkSocket *nl, void *buf, size_t len, uint32_t flags,
                           void *addr, uint32_t *addrlen, uint32_t *credential_pid) {
    table_lock(nl);
    KernelNetlinkRecord *record = nl->record;
    KernelNetlinkShared *table = nl->table;
    uint32_t index = record->head;
    size_t full_len = 0, copy = 0;
    uint32_t groups = 0, sender = 0;
    if (!index && hotplug(nl) &&
        (!(record->groups & 1) || !kernel_camera_event_pending(nl->instance, record->camera_cursor))) {
        int error = udev_receive(nl, buf, len, (flags & 2u) != 0, &full_len, &sender, &groups, credential_pid);
        if (error) {
            table_unlock(nl);
            return error;
        }
        copy = full_len < len ? full_len : len;
    } else if (!index) {
        uint64_t sequence;
        bool present;
        int error = hotplug(nl) && (record->groups & 1)
            ? kernel_camera_event_read(nl->instance, &record->camera_cursor, &sequence, &present, (flags & 2u) != 0)
            : -LINUX_EAGAIN;
        if (error) {
            table_unlock(nl);
            return error;
        }
        static const char device[] = "/" KERNEL_CAMERA_SYSFS_PATH;
        const char *action = present ? "add" : "remove";
        char frame[256];
        int size = snprintf(frame, sizeof(frame),
            "%s@%s%cACTION=%s%cDEVPATH=%s%cSUBSYSTEM=video4linux%cDEVNAME=video0%c"
            "MAJOR=81%cMINOR=0%cDRIVER=uvcvideo%cSEQNUM=%" PRIu64,
            action, device, 0, action, 0, device, 0, 0, 0, 0, 0, 0, sequence);
        if (size < 0 || (size_t)size >= sizeof(frame)) {
            table_unlock(nl);
            return -LINUX_EOVERFLOW;
        }
        full_len = (size_t)size + 1;
        copy = full_len < len ? full_len : len;
        if (copy) memcpy(buf, frame, copy);
        groups = 1;
    } else {
        KernelNetlinkPacket *packet = &table->packets[index - 1];
        groups = record->protocol == LINUX_NETLINK_NFLOG ? 1 : packet->groups;
        full_len = packet->length;
        copy = full_len < len ? full_len : len;
        if (copy) memcpy(buf, packet->bytes, copy);
        if (!(flags & 2u)) { // !MSG_PEEK
            record->head = packet->next;
            if (!record->head) record->tail = 0;
            packet->next = table->free_packet;
            table->free_packet = index;
        }
    }
    table_unlock(nl);
    if (addr && addrlen) {
        LinuxSockaddrNl src = {.nl_family = LINUX_AF_NETLINK, .nl_pid = sender, .nl_groups = groups};
        uint32_t cap = *addrlen < sizeof(src) ? *addrlen : (uint32_t)sizeof(src);
        if (cap) memcpy(addr, &src, cap);
        *addrlen = sizeof(src);
    }
    return (int64_t)((flags & 0x20u) ? full_len : copy); // MSG_TRUNC
}

static int64_t nl_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    return nl_read_pkt(obj, buf, len, 0, NULL, NULL, NULL);
}

static int64_t nl_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    return nl_handle_request(obj, buf, len);
}

static int nl_sendto(void *obj, const void *buf, size_t len, uint32_t flags,
                     const void *addr, uint32_t addrlen) {
    (void)flags;
    NetlinkSocket *nl = obj;
    if (nl->record->protocol == LINUX_NETLINK_NETFILTER && addr) {
        LinuxSockaddrNl target;
        if (addrlen < sizeof(target)) return -LINUX_EINVAL;
        memcpy(&target, addr, sizeof(target));
        if (target.nl_family != LINUX_AF_NETLINK) return -LINUX_EAFNOSUPPORT;
        if (target.nl_pid || target.nl_groups) return -LINUX_ECONNREFUSED;
    }
    return nl->record->protocol == LINUX_NETLINK_KOBJECT_UEVENT ? udev_publish(nl, buf, len, addr, addrlen)
                                                               : nl_handle_request(nl, buf, len);
}

static int64_t nl_recvfrom(void *obj, void *buf, size_t len, uint32_t flags,
                           void *addr, uint32_t *addrlen) {
    return nl_read_pkt(obj, buf, len, flags, addr, addrlen, NULL);
}

static int nl_bind(void *obj, const void *addr, uint32_t addrlen) {
    if (!addr || addrlen < sizeof(LinuxSockaddrNl)) return -LINUX_EINVAL;
    LinuxSockaddrNl sa;
    memcpy(&sa, addr, sizeof(sa));
    if (sa.nl_family != LINUX_AF_NETLINK) return -LINUX_EAFNOSUPPORT;
    NetlinkSocket *nl = obj;
    if (nl->record->protocol == LINUX_NETLINK_NFLOG && sa.nl_groups &&
        !kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_ADMIN)) return -LINUX_EPERM;
    uint64_t camera = hotplug(nl) ? kernel_camera_event_head(nl->instance) : 0;
    uint64_t udev = hotplug(nl) ? udev_head(nl->instance) : 0;
    table_lock(nl);
    KernelNetlinkRecord *record = nl->record;
    int error = 0;
    // A port of the instance's is one socket's (Linux's port ids are unique per protocol).
    if (!sa.nl_pid) bind_locked(nl);
    else if (sa.nl_pid != record->port) {
        if (record->port) error = -LINUX_EINVAL; // bound already, to another port
        else if (port_taken(nl->table, record->protocol, sa.nl_pid, record)) error = -LINUX_EADDRINUSE;
        else record->port = sa.nl_pid;
    }
    if (!error) {
        if (hotplug(nl) && (sa.nl_groups & 1) && !(record->groups & 1)) record->camera_cursor = camera;
        if (hotplug(nl) && (sa.nl_groups & 2) && !(record->groups & 2)) record->udev_cursor = udev;
        record->groups = sa.nl_groups;
    }
    table_unlock(nl);
    return error;
}

static int nl_getsockname(void *obj, void *addr, uint32_t *addrlen) {
    if (!addr || !addrlen) return -LINUX_EFAULT;
    NetlinkSocket *nl = obj;
    table_lock(nl);
    LinuxSockaddrNl sa = {.nl_family = LINUX_AF_NETLINK, .nl_pid = nl->record->port, .nl_groups = nl->record->groups};
    table_unlock(nl);
    uint32_t copy = *addrlen < sizeof(sa) ? *addrlen : (uint32_t)sizeof(sa);
    if (copy) memcpy(addr, &sa, copy);
    *addrlen = sizeof(sa);
    return 0;
}

static uint32_t nl_poll_mask(void *obj) {
    NetlinkSocket *nl = obj;
    kernel_wake_arm(nl->instance->wake, nl->watch.point);
    table_lock(nl);
    KernelNetlinkRecord *record = nl->record;
    bool camera = hotplug(nl) && (record->groups & 1) &&
                  kernel_camera_event_pending(nl->instance, record->camera_cursor);
    bool udev = hotplug(nl) && udev_pending(nl);
    uint32_t mask = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    if (record->head || camera || udev) mask |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    table_unlock(nl);
    return mask;
}

static KernelWaiterQueue *nl_wait_queue(void *obj, int for_write) {
    (void)for_write;
    NetlinkSocket *nl = obj;
    return &nl->watch.queue;
}

static int nl_get_flags(void *obj) {
    NetlinkSocket *nl = obj;
    table_lock(nl);
    int flags = (int)nl->record->flags;
    table_unlock(nl);
    return flags;
}

static int nl_set_flags(void *obj, unsigned flags) {
    NetlinkSocket *nl = obj;
    table_lock(nl);
    nl->record->flags = KOPEN_RDWR | (flags & KOPEN_NONBLOCK);
    table_unlock(nl);
    return 0;
}

static int nl_stat(void *obj, KernelStat *out) {
    NetlinkSocket *nl = obj;
    memset(out, 0, sizeof(*out));
    // One inode per socket, whichever process looks: its object's.
    out->ino = (uint64_t)nl->id.index << 32 | nl->id.generation;
    out->mode = 0140777u;
    out->nlink = 1;
    out->blksize = 4096;
    return 0;
}

static void nl_description_created(void *obj, GuestFileDescription *wrapper) {
    NetlinkSocket *nl = obj;
    nl->wrapper = wrapper;
    if (nl->instance->description_files)
        guest_description_publish(nl->instance->description_files, nl->id.index, wrapper);
}

static int nl_fork_prepare(void *obj, int32_t child, int undo) {
    NetlinkSocket *nl = obj;
    return kernel_object_hold(nl->instance->objects, nl->id, child, undo);
}

// A process of the instance's: the socket's description is the instance's from the start
// (KernelFileOps.share, KERNEL_REMADE_BY_NETLINK).
static int nl_share(void *obj, int create, KernelObjectId *id, uint64_t *identity) {
    (void)create;
    NetlinkSocket *nl = obj;
    *id = nl->id;
    *identity = 0;
    return 1;
}

static void nl_close(void *obj) {
    NetlinkSocket *nl = obj;
    kernel_wake_unwatch(nl->instance->wake, &nl->watch);
    guest_description_put(nl->wrapper ? nl->instance->description_files : NULL, nl->instance->objects, nl->id,
                          nl->wrapper);
    table_lock(nl);
    reap_locked(nl);
    table_unlock(nl);
    free(nl);
}

static int nl_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(nl_stat, obj, out, cap);
}

static int nl_snapshot(void *obj, SnapshotWriter *out) {
    NetlinkSocket *nl = obj;
    table_lock(nl);
    KernelNetlinkRecord record = *nl->record;
    table_unlock(nl);
    if (record.protocol == LINUX_NETLINK_KOBJECT_UEVENT) {
        snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_UEVENT);
        snapshot_put_u32(out, record.port);
        snapshot_put_u32(out, record.groups);
        snapshot_put_u8(out, (uint8_t)record.passcred);
    } else snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_CLOSED);
    snapshot_put_u32(out, record.flags);
    return out->error;
}

static const KernelFileOps netlink_ops = {
    .scope = KSCOPE_INSTANCE,
    .read = nl_read,
    .write = nl_write,
    .poll_mask = nl_poll_mask,
    .wait_queue = nl_wait_queue,
    .get_flags = nl_get_flags,
    .set_flags = nl_set_flags,
    .stat = nl_stat,
    .sendto = nl_sendto,
    .recvfrom = nl_recvfrom,
    .bind = nl_bind,
    .getsockname = nl_getsockname,
    .describe = nl_describe,
    .snapshot = nl_snapshot,
    .description_created = nl_description_created,
    .fork_prepare = nl_fork_prepare,
    .share = nl_share,
    .remade_by = KERNEL_REMADE_BY_NETLINK,
    .close = nl_close,
};

int kernel_netlink_protocol(const GuestFdResource *file) {
    if (file->ops != &netlink_ops) return -LINUX_ENOPROTOOPT;
    const NetlinkSocket *nl = file->metadata;
    return (int)nl->record->protocol; // set once, when the socket is made
}

int kernel_netlink_passcred(const GuestFdResource *file, int value) {
    if (file->ops != &netlink_ops) return -LINUX_ENOPROTOOPT;
    NetlinkSocket *nl = file->metadata;
    table_lock(nl);
    if (value >= 0) nl->record->passcred = value != 0;
    int enabled = (int)nl->record->passcred;
    table_unlock(nl);
    return enabled;
}

int64_t kernel_netlink_recvmsg(const GuestFdResource *file, void *buf, size_t len, unsigned flags,
                               void *addr, uint32_t *addrlen, uint32_t *pid) {
    *pid = 0;
    return nl_read_pkt(file->metadata, buf, len, flags, addr, addrlen, pid);
}

// This process's socket of record `slot` of `table`, which it holds; what wakes its readers.
static NetlinkSocket *nl_wrap(Instance *instance, KernelNetlinkShared *table, KernelObjectId id, uint32_t slot) {
    NetlinkSocket *nl = calloc(1, sizeof(*nl));
    if (!nl) return NULL;
    *nl = (NetlinkSocket){.instance = instance, .table = table, .id = id, .record = &table->records[slot - 1u]};
    KernelWakePoint *point = hotplug(nl) ? &instance->uevents->changed : &nl->record->readable;
    kernel_wake_watch(instance->wake, &nl->watch, point);
    return nl;
}

// A new socket: its record, its port (`port`, a restored one, or 0: none until it binds), its
// cursors at the queues' heads.
static int nl_open(Instance *instance, int protocol, unsigned open_flags, uint32_t port, uint32_t groups,
                   uint32_t passcred, GuestFdResource *out) {
    KernelNetlinkShared *table = instance->netlink;
    KernelObjectId id;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_NETLINK};
    int error = kernel_object_get(instance->objects, &key, &id);
    if (error) return error;
    int hotplug_events = protocol == LINUX_NETLINK_KOBJECT_UEVENT;
    uint64_t camera = hotplug_events ? kernel_camera_event_head(instance) : 0;
    uint64_t udev = hotplug_events ? udev_head(instance) : 0;
    NetlinkSocket probe = {.instance = instance, .table = table};
    table_lock(&probe);
    reap_locked(&probe);
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(table, record_pool, KERNEL_NETLINK_SOCKETS);
    if (slot) {
        KernelNetlinkRecord *record = &table->records[slot - 1u];
        *record = (KernelNetlinkRecord){.id = id, .protocol = (uint32_t)protocol, .groups = groups,
                                        .flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK), .passcred = passcred,
                                        .udev_cursor = udev, .camera_cursor = camera, .next_used = table->used};
        record->port = port && !port_taken(table, (uint32_t)protocol, port, record) ? port : 0;
        table->used = slot;
        kernel_object_set_slot(instance->objects, id, slot);
    }
    table_unlock(&probe);
    if (!slot) {
        kernel_object_put(instance->objects, id);
        return -LINUX_ENFILE;
    }
    NetlinkSocket *nl = nl_wrap(instance, table, id, slot);
    if (!nl) {
        kernel_object_put(instance->objects, id);
        return -LINUX_ENOMEM;
    }
    *out = (GuestFdResource){.metadata = nl, .kind = GUEST_FILE_KERNEL, .ops = &netlink_ops};
    return 0;
}

int kernel_netlink_adopt(Instance *instance, KernelObjectId id, GuestFdResource *out) {
    if (!id.index || id.index >= KERNEL_OBJECTS || !kernel_object_held(instance->objects, id, instance->processes->self))
        return -LINUX_ESTALE;
    KernelNetlinkShared *table = instance->netlink;
    NetlinkSocket probe = {.instance = instance, .table = table};
    table_lock(&probe);
    uint32_t slot = kernel_object_slot(instance->objects, id);
    int same = slot && slot <= KERNEL_NETLINK_SOCKETS && kernel_object_same(table->records[slot - 1u].id, id);
    table_unlock(&probe);
    NetlinkSocket *nl = same ? nl_wrap(instance, table, id, slot) : NULL;
    if (!nl) return same ? -LINUX_ENOMEM : -LINUX_ESTALE;
    *out = (GuestFdResource){.metadata = nl, .kind = GUEST_FILE_KERNEL, .ops = &netlink_ops};
    return 0;
}

void kernel_netlink_reap(Instance *instance) {
    NetlinkSocket probe = {.instance = instance, .table = instance->netlink};
    table_lock(&probe);
    reap_locked(&probe);
    table_unlock(&probe);
}

static int uevent_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version;
    uint32_t pid = snapshot_get_u32(in), groups = snapshot_get_u32(in);
    uint8_t passcred = snapshot_get_u8(in);
    uint32_t flags = snapshot_get_u32(in);
    if (in->error || passcred > 1 || (flags & ~(KOPEN_RDWR | KOPEN_NONBLOCK))) return -LINUX_EINVAL;
    return nl_open(restore->process->instance, LINUX_NETLINK_KOBJECT_UEVENT, flags, pid, groups, passcred, out);
}

const KernelSnapshotFileKind kernel_uevent_snapshot_kind = {KERNEL_SNAPSHOT_FILE_UEVENT, 0, uevent_restore, NULL};

int kernel_netlink_create(GuestFdTable *table, int protocol, unsigned open_flags) {
    if (protocol != LINUX_NETLINK_ROUTE && protocol != LINUX_NETLINK_KOBJECT_UEVENT &&
        protocol != LINUX_NETLINK_NETFILTER && protocol != LINUX_NETLINK_NFLOG)
        return -LINUX_EPROTONOSUPPORT;
    GuestFdResource resource;
    int error = nl_open(kernel_current->process->instance, protocol, open_flags, 0, 0, 0, &resource);
    return error ? error : guest_fd_add(table, resource, (open_flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

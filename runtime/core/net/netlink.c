#include "core/net/netlink.h"
#include "core/net/netlink_message.h"
#include "core/fd/shared_status.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/net/identity.h"
#include "core/event/point_sleep.h"
#include "core/event/waiter.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/task/policy.h"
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
    kernel_routing_address(&nl.table->routing, present);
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

enum {
    RTM_DELROUTE = 25, RTM_NEWRULE = 32, RTM_DELRULE = 33, RTM_GETRULE = 34,
    FRA_DST = 1, FRA_SRC = 2, FRA_IIFNAME = 3, FRA_PRIORITY = 6, FRA_FWMARK = 10, FRA_TABLE = 15,
    FRA_FWMASK = 16, FRA_OIFNAME = 17, FRA_UID_RANGE = 20, FRA_PROTOCOL = 21,
    RTA_SRC = 2, RTA_IIF = 3, RTA_PRIORITY = 6, RTA_MARK = 16, RTA_UID = 25,
};

static KernelRouting *routing(NetlinkSocket *nl) {
    KernelRouting *rt = &nl->table->routing;
    kernel_routing_init(rt, kernel_net_uplink_assigned(nl->instance));
    return rt;
}

static int visible(const KernelNetlinkShared *table, const KernelRoute *r) {
    if (r->oif != (unsigned)kernel_net_identity.uplink->index) return 1;
    return r->family == KRT_V4 ? !atomic_load(&table->uplink_unassigned) : !atomic_load(&table->uplink_disable_ipv6);
}

static int lookup(NetlinkSocket *nl, const KernelFlow *flow, KernelRoute *out) {
    int error = kernel_routing_lookup(routing(nl), flow, out);
    if (error) return error;
    return visible(nl->table, out) ? 0 : -LINUX_ENETUNREACH;
}

int kernel_route_output(Instance *instance, const KernelFlow *flow) {
    if (!instance || !instance->netlink) return 0;
    NetlinkSocket nl = {.instance = instance, .table = instance->netlink};
    KernelRoute result;
    table_lock(&nl);
    int error = lookup(&nl, flow, &result);
    table_unlock(&nl);
    return error;
}

unsigned kernel_route_main(const Instance *instance, KernelRoute *out) {
    unsigned count = 0;
    if (!instance || !instance->netlink) {
        KernelRouting *rt = calloc(1, sizeof(*rt));
        if (!rt) return 0;
        kernel_routing_init(rt, 1);
        for (unsigned i = 0; i < rt->routes; ++i)
            if (rt->route[i].family == KRT_V4 && rt->route[i].table == KRT_MAIN) out[count++] = rt->route[i];
        free(rt);
        return count;
    }
    NetlinkSocket nl = {.instance = (Instance *)instance, .table = instance->netlink};
    table_lock(&nl);
    KernelRouting *rt = routing(&nl);
    for (unsigned i = 0; i < rt->routes; ++i) {
        KernelRoute *r = rt->route + i;
        if (r->family == KRT_V4 && r->table == KRT_MAIN && visible(nl.table, r)) out[count++] = *r;
    }
    table_unlock(&nl);
    return count;
}

static void emit_policy(NetlinkSocket *nl, uint32_t seq, unsigned type, const KernelRule *rule,
                        const KernelRoute *r, int multi, uint32_t group) {
    NlBuilder b;
    uint32_t table = rule ? rule->table : r->table;
    unsigned family = rule ? rule->family : r->family;
    unsigned bytes = family == KRT_V4 ? 4 : 16;
    LinuxRtMsg m = {.rtm_family = family, .rtm_table = table <= 255 ? table : (rule ? 0 : 252),
                    .rtm_type = rule ? rule->action : r->type, .rtm_dst_len = rule ? rule->dst_len : r->prefix,
                    .rtm_src_len = rule ? rule->src_len : 0, .rtm_flags = rule && rule->invert ? 2u : 0,
                    .rtm_protocol = rule ? 0 : r->protocol, .rtm_scope = rule ? 0 : r->scope};
    emit_begin(&b, type, seq, group ? 0 : nl->record->port, &m, sizeof(m));
    if (!multi) memset(b.buf + offsetof(LinuxNlMsgHdr, nlmsg_flags), 0, 2);
    nlb_add_attr(&b, RTA_TABLE, &table, 4);
    if (m.rtm_dst_len) nlb_add_attr(&b, RTA_DST, rule ? rule->dst : r->dst, bytes);
    if (rule) {
        if (rule->src_len) nlb_add_attr(&b, FRA_SRC, rule->src, bytes);
        if (rule->priority) nlb_add_attr(&b, FRA_PRIORITY, &rule->priority, 4);
        if (rule->input[0]) nlb_add_attr(&b, FRA_IIFNAME, rule->input, strlen(rule->input) + 1);
        if (rule->output[0]) nlb_add_attr(&b, FRA_OIFNAME, rule->output, strlen(rule->output) + 1);
        if (rule->mask || rule->mark) {
            nlb_add_attr(&b, FRA_FWMARK, &rule->mark, 4);
            nlb_add_attr(&b, FRA_FWMASK, &rule->mask, 4);
        }
        if (rule->first || rule->last != UINT32_MAX) {
            uint32_t range[] = {rule->first, rule->last};
            nlb_add_attr(&b, FRA_UID_RANGE, range, sizeof(range));
        }
        if (rule->protocol) nlb_add_attr(&b, FRA_PROTOCOL, &rule->protocol, 1);
    } else {
        if (r->oif) nlb_add_attr(&b, RTA_OIF, &r->oif, 4);
        if (r->metric) nlb_add_attr(&b, RTA_PRIORITY, &r->metric, 4);
        if (memcmp(r->gateway, (uint8_t[16]){0}, bytes)) nlb_add_attr(&b, RTA_GATEWAY, r->gateway, bytes);
        if (memcmp(r->source, (uint8_t[16]){0}, bytes)) nlb_add_attr(&b, RTA_PREFSRC, r->source, bytes);
    }
    emit_end(nl, &b);
    if (group && !nl->overflow) nl->table->packets[nl->record->tail - 1].groups = group;
}

static void policy_event(NetlinkSocket *nl, unsigned type, const KernelRule *rule, const KernelRoute *route) {
    int v4 = (rule ? rule->family : route->family) == KRT_V4;
    uint32_t group = rule ? (v4 ? 0x80u : 0x40000u) : (v4 ? 0x40u : 0x400u);
    NetlinkSocket listener = {.table = nl->table, .instance = nl->instance};
    for (uint32_t i = nl->table->used; i; i = listener.record->next_used) {
        listener.record = &nl->table->records[i - 1];
        if (listener.record->protocol != LINUX_NETLINK_ROUTE || !(listener.record->groups & group)) continue;
        listener.overflow = 0;
        emit_policy(&listener, 0, type, rule, route, 0, group);
        if (!listener.overflow) notify_readers(&listener);
    }
}

static int policy_request(NetlinkSocket *nl, const LinuxNlMsgHdr *h, const uint8_t *buf) {
    unsigned type = h->nlmsg_type;
    int rule = type >= RTM_NEWRULE, add = type == RTM_NEWRULE || type == RTM_NEWROUTE;
    int get = type == RTM_GETRULE || type == RTM_GETROUTE;
    if (!get && !kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_ADMIN)) return -LINUX_EPERM;
    unsigned pos = sizeof(*h);
    if (h->nlmsg_len <= pos) return -LINUX_EINVAL;
    unsigned family = buf[pos], bytes = family == KRT_V4 ? 4 : 16;
    KernelRouting *rt = routing(nl);
    if (get && (h->nlmsg_flags & 0x300)) {
        if (rule) {
            for (unsigned i = 0; i < rt->rules; ++i)
                if (!family || rt->rule[i].family == family)
                    emit_policy(nl, h->nlmsg_seq, RTM_NEWRULE, rt->rule + i, NULL, 1, 0);
        } else {
            for (unsigned i = 0; i < rt->routes; ++i) {
                KernelRoute *r = rt->route + i;
                if ((!family || r->family == family) && visible(nl->table, r))
                    emit_policy(nl, h->nlmsg_seq, RTM_NEWROUTE, NULL, r, 1, 0);
            }
        }
        emit_done(nl, h->nlmsg_seq, nl->record->port);
        return 0;
    }
    if (rule && get) return -LINUX_EOPNOTSUPP;
    if (family != KRT_V4 && family != KRT_V6) return -LINUX_EAFNOSUPPORT;
    LinuxRtMsg m;
    if (h->nlmsg_len < pos + sizeof(m)) return -LINUX_EINVAL;
    memcpy(&m, buf + pos, sizeof(m));
    pos += sizeof(m);
    if (m.rtm_tos || (rule && (m.rtm_flags & ~2u)) || (!get && !rule && (m.rtm_flags || m.rtm_src_len)))
        return -LINUX_EOPNOTSUPP;
    KernelRule q = {.family = family, .action = m.rtm_type, .last = UINT32_MAX, .invert = !!(m.rtm_flags & 2),
                    .dst_len = m.rtm_dst_len, .src_len = m.rtm_src_len};
    KernelRoute r = {.family = family, .type = m.rtm_type, .protocol = m.rtm_protocol, .scope = m.rtm_scope,
                     .prefix = m.rtm_dst_len};
    KernelFlow flow = {.family = family, .iif = 1, .uid = kernel_cred_current()->fsuid};
    uint32_t table = m.rtm_table, attrs = 0;
    while (pos < h->nlmsg_len) {
        LinuxRtAttr a;
        unsigned left = h->nlmsg_len - pos;
        if (left < sizeof(a)) return -LINUX_EINVAL;
        memcpy(&a, buf + pos, sizeof(a));
        if (a.rta_len < sizeof(a) || a.rta_len > left) return -LINUX_EINVAL;
        unsigned t = a.rta_type, len = a.rta_len - sizeof(a);
        const uint8_t *data = buf + pos + sizeof(a);
        pos += nl_align4(a.rta_len);
        if (t >= 32) return -LINUX_EOPNOTSUPP;
        attrs |= 1u << t;
        if (t == RTA_DST || (t == RTA_SRC && (get || rule)) || (!rule && (t == RTA_GATEWAY || t == RTA_PREFSRC))) {
            if (len != bytes) return -LINUX_EINVAL;
            memcpy(t == RTA_DST ? q.dst : t == RTA_SRC ? q.src : t == RTA_GATEWAY ? r.gateway : r.source, data, bytes);
        } else if (rule && (t == FRA_OIFNAME || t == FRA_IIFNAME)) {
            if (!len || len > 16 || data[len - 1]) return -LINUX_EINVAL;
            memcpy(t == FRA_OIFNAME ? q.output : q.input, data, len);
        } else if (rule && t == FRA_UID_RANGE) {
            if (len != 8) return -LINUX_EINVAL;
            memcpy(&q.first, data, 4);
            memcpy(&q.last, data + 4, 4);
            if (q.first > q.last || q.last == UINT32_MAX) return -LINUX_EINVAL;
        } else if (rule && t == FRA_PROTOCOL) {
            if (len != 1) return -LINUX_EINVAL;
            q.protocol = *data;
        } else {
            if (len != 4) return -LINUX_EINVAL;
            uint32_t value;
            memcpy(&value, data, 4);
            if (t == RTA_TABLE) table = value;
            else if (t == RTA_PRIORITY) q.priority = r.metric = value;
            else if (rule && t == FRA_FWMARK) q.mark = value;
            else if (rule && t == FRA_FWMASK) q.mask = value;
            else if (!rule && t == RTA_OIF) r.oif = flow.oif = value;
            else if (get && t == RTA_IIF) flow.iif = value;
            else if (get && t == RTA_MARK) flow.mark = value;
            else if (get && t == RTA_UID) flow.uid = value;
            else return -LINUX_EOPNOTSUPP;
        }
    }
    if (get) {
        if (m.rtm_dst_len > bytes * 8 || m.rtm_src_len > bytes * 8) return -LINUX_EINVAL;
        if ((flow.oif && !kernel_net_interface(NULL, flow.oif)) ||
            (flow.iif && !kernel_net_interface(NULL, flow.iif))) return -LINUX_ENODEV;
        memcpy(flow.dst, q.dst, bytes);
        memcpy(flow.src, q.src, bytes);
        int error = lookup(nl, &flow, &r);
        if (error) return error;
        if (!(m.rtm_flags & 0x2000)) { // RTM_F_FIB_MATCH returns the actual prefix
            memcpy(r.dst, flow.dst, bytes);
            r.prefix = bytes * 8;
            if (r.type == KRT_HOST) r.oif = 1;
            if (family == KRT_V4 && !memcmp(r.source, (uint8_t[4]){0}, 4))
                memcpy(r.source, kernel_net_interface(NULL, r.oif)->ipv4, 4);
        }
        emit_policy(nl, h->nlmsg_seq, RTM_NEWROUTE, NULL, &r, 0, 0);
        return 0;
    }
    if ((q.dst_len && !(attrs & (1u << RTA_DST))) || (q.src_len && !(attrs & (1u << RTA_SRC))))
        return -LINUX_EINVAL;
    if (!kernel_route_prefix_valid(q.dst, q.dst_len, bytes) || !kernel_route_prefix_valid(q.src, q.src_len, bytes))
        return -LINUX_EINVAL;
    if (rule) {
        q.table = table;
        if (q.mark && !(attrs & (1u << FRA_FWMASK))) q.mask = UINT32_MAX;
        if (add && q.action == KRT_LOOKUP && !table) return -LINUX_EINVAL;
        if (add && q.action != KRT_LOOKUP && (q.action < KRT_BLACKHOLE || q.action > KRT_PROHIBIT))
            return -LINUX_EOPNOTSUPP;
        int error = kernel_rule_change(rt, &q, add, h->nlmsg_flags, attrs);
        if (!error) policy_event(nl, type, &q, NULL);
        return error;
    }
    memcpy(r.dst, q.dst, bytes);
    r.table = table ? table : KRT_MAIN;
    const KernelNetInterface *dev = kernel_net_identity.uplink;
    if (add && r.type == KRT_LOOKUP) {
        if (r.oif && !kernel_net_interface(NULL, r.oif)) return -LINUX_ENODEV;
        if (attrs & (1u << RTA_GATEWAY)) {
            if (family != KRT_V4 || memcmp(r.gateway, kernel_net_identity.gateway, 4)) return -LINUX_ENETUNREACH;
            if (!r.oif) r.oif = dev->index;
        }
        if (r.oif != (unsigned)dev->index) return -LINUX_EOPNOTSUPP;
        if ((attrs & (1u << RTA_PREFSRC)) && (family != KRT_V4 || memcmp(r.source, dev->ipv4, 4)))
            return -LINUX_EINVAL;
    } else if (add) {
        if (r.type < KRT_BLACKHOLE || r.type > KRT_THROW) return -LINUX_EOPNOTSUPP;
        if (r.oif || (attrs & (1u << RTA_GATEWAY))) return -LINUX_EINVAL;
    }
    int error = kernel_route_change(rt, &r, add, h->nlmsg_flags, attrs);
    if (!error) policy_event(nl, type, NULL, &r);
    return error;
}

// Under the lock: what `out` holds, a datagram for each message but a dump's, whose messages
// (NLM_F_MULTI, to its NLMSG_DONE) go as many to a datagram as fit, as Linux packs them.
static void enqueue_messages(NetlinkSocket *nl, const KernelNlOutput *out) {
    size_t pos = 0;
    while (pos < out->length && !nl->overflow) {
        size_t end = pos;
        while (end < out->length) {
            KernelNlHeader header;
            memcpy(&header, out->bytes + end, sizeof(header));
            if (end > pos && (!(header.flags & KNL_F_MULTI) || end - pos + header.len > KERNEL_NETLINK_PACKET)) break;
            end += nl_align4(header.len);
            if (!(header.flags & KNL_F_MULTI) || header.type == KNL_DONE) break;
        }
        nl_enqueue(nl, out->bytes + pos, end - pos);
        pos = end;
    }
}

// NETLINK_GENERIC and NETLINK_SOCK_DIAG: every message of the datagram, as Linux's netlink_rcv_skb
// takes them, answered without the table's lock (a dump of the instance's sockets takes theirs),
// then queued at once. A message that is not a request is skipped; a control message (a type below
// NLMSG_MIN_TYPE) only acknowledged; a malformed length ends the datagram.
static int nl_answer_messages(NetlinkSocket *nl, const uint8_t *buf, size_t len) {
    table_lock(nl);
    bind_locked(nl);
    KernelNlOutput out = {.port = nl->record->port};
    unsigned protocol = nl->record->protocol;
    table_unlock(nl);
    size_t pos = 0;
    while (len - pos >= KNL_HEADER) {
        KernelNlHeader header;
        memcpy(&header, buf + pos, sizeof(header));
        if (header.len < KNL_HEADER || header.len > len - pos) break;
        if (header.flags & KNL_F_REQUEST) {
            int result = 0;
            if (header.type >= KNL_MIN_TYPE) {
                const uint8_t *payload = buf + pos + KNL_HEADER;
                size_t size = header.len - KNL_HEADER;
                result = protocol == LINUX_NETLINK_GENERIC
                    ? kernel_genl_request(nl->instance, &out, &header, payload, size)
                    : kernel_sock_diag_request(nl->instance, &out, &header, payload, size);
            }
            if (result != KNL_DUMPED && (result || (header.flags & KNL_F_ACK))) knl_ack(&out, &header, result);
        }
        pos += nl_align4(header.len);
        if (pos > len) break;
    }
    if (out.failed) {
        free(out.bytes);
        return -LINUX_ENOBUFS;
    }
    table_lock(nl);
    KernelNetlinkRecord *record = nl->record;
    uint32_t tail = record->tail;
    nl->overflow = 0;
    enqueue_messages(nl, &out);
    int overflow = nl->overflow;
    if (overflow) {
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
    free(out.bytes);
    if (overflow) return -LINUX_ENOBUFS;
    notify_readers(nl);
    return (int)len;
}

static int nl_handle_request(NetlinkSocket *nl, const void *buf, size_t len) {
    if (nl->record->protocol == LINUX_NETLINK_NFLOG) return -LINUX_ECONNREFUSED;
    if (nl->record->protocol == LINUX_NETLINK_GENERIC || nl->record->protocol == LINUX_NETLINK_SOCK_DIAG)
        return nl_answer_messages(nl, buf, len);
    if (len < sizeof(LinuxNlMsgHdr)) return -LINUX_EINVAL;
    LinuxNlMsgHdr req;
    memcpy(&req, buf, sizeof(req));
    uint32_t seq = req.nlmsg_seq;
    int hide_link_address = req.nlmsg_type == RTM_GETLINK &&
                            kernel_policy_operation(KERNEL_POLICY_LINK_ADDRESS);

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
        } else if ((req.nlmsg_flags & NLM_F_REQUEST) && req.nlmsg_len >= sizeof(req) && req.nlmsg_len <= len) {
            if ((req.nlmsg_type >= RTM_NEWROUTE && req.nlmsg_type <= RTM_GETROUTE) ||
                (req.nlmsg_type >= RTM_NEWRULE && req.nlmsg_type <= RTM_GETRULE)) {
                int result = policy_request(nl, &req, buf);
                if (result || !(req.nlmsg_flags & 0x300) ||
                    (req.nlmsg_type != RTM_GETROUTE && req.nlmsg_type != RTM_GETRULE)) nl_ack(nl, &req, result);
            } else nl_ack(nl, &req, -LINUX_EOPNOTSUPP);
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

static int64_t nl_take_pkt(NetlinkSocket *nl, void *buf, size_t len, uint32_t flags,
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

// A receive on an empty socket sleeps until a message comes, as Linux's skb_recv_datagram, unless
// the socket is nonblocking or the call says MSG_DONTWAIT (`nonblock`). It sleeps on the socket's
// wake point (its record's `readable`, a hotplug socket's queue's), which every delivery notifies
// after it let go of the table's lock; a call that may park parks there (core/event/point_sleep.h)
// and takes its message when it runs again. SO_RCVTIMEO is not taken.
static int64_t nl_read_pkt(NetlinkSocket *nl, void *buf, size_t len, uint32_t flags, int nonblock,
                           void *addr, uint32_t *addrlen, uint32_t *credential_pid) {
    int64_t result = nl_take_pkt(nl, buf, len, flags, addr, addrlen, credential_pid);
    if (result != -LINUX_EAGAIN || nonblock || (flags & 0x40u)) return result; // MSG_DONTWAIT
    table_lock(nl);
    int blocking = !(nl->record->flags & KOPEN_NONBLOCK);
    table_unlock(nl);
    if (!blocking) return result;
    KernelTask *task = kernel_current;
    KernelPointSleep stack, *sleep =
        kernel_point_sleep_begin(nl->instance->wake, nl->watch.point, task, &stack, sizeof(stack));
    for (;;) {
        kernel_point_sleep_arm(sleep);
        result = nl_take_pkt(nl, buf, len, flags, addr, addrlen, credential_pid);
        if (result != -LINUX_EAGAIN) break;
        int64_t slept = kernel_point_sleep_wait(sleep, task, -1);
        if (slept) {
            result = slept;
            break;
        }
    }
    kernel_point_sleep_end(sleep, &stack);
    return result;
}

static int64_t nl_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    return nl_read_pkt(obj, buf, len, 0, (open_flags & KOPEN_NONBLOCK) != 0, NULL, NULL, NULL);
}

static int64_t nl_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    return nl_handle_request(obj, buf, len);
}

static int nl_sendto(void *obj, const void *buf, size_t len, uint32_t flags,
                     const void *addr, uint32_t addrlen) {
    (void)flags;
    NetlinkSocket *nl = obj;
    unsigned protocol = nl->record->protocol;
    if ((protocol == LINUX_NETLINK_NETFILTER || protocol == LINUX_NETLINK_ROUTE || protocol == LINUX_NETLINK_GENERIC ||
         protocol == LINUX_NETLINK_SOCK_DIAG) && addr) {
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
    return nl_read_pkt(obj, buf, len, flags, 0, addr, addrlen, NULL);
}

// The only peer implemented by this subsystem is the kernel, port zero.
static int nl_connect(void *obj, const void *addr, uint32_t addrlen) {
    NetlinkSocket *nl = obj;
    LinuxSockaddrNl sa = {0};
    if (!addr || addrlen < sizeof(sa.nl_family)) return -LINUX_EINVAL;
    memcpy(&sa, addr, addrlen < sizeof(sa) ? addrlen : sizeof(sa));
    if (!sa.nl_family) return 0;
    if (sa.nl_family != LINUX_AF_NETLINK) return -LINUX_EAFNOSUPPORT;
    if (addrlen < sizeof(sa)) return -LINUX_EINVAL;
    if (sa.nl_pid || sa.nl_groups) return -LINUX_ECONNREFUSED;
    table_lock(nl);
    bind_locked(nl);
    table_unlock(nl);
    return 0;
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
    .connect = nl_connect,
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
    return nl_read_pkt(file->metadata, buf, len, flags, 0, addr, addrlen, pid);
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

int kernel_netlink_description(const GuestFdResource *file, KernelObjectId *id) {
    if (file->ops != &netlink_ops) return -LINUX_EINVAL;
    *id = ((const NetlinkSocket *)file->metadata)->id;
    return 0;
}

int kernel_netlink_post(Instance *instance, KernelObjectId id, const void *bytes, size_t length) {
    KernelNetlinkShared *table = instance && instance->netlink ? instance->netlink : NULL;
    if (!table || length > KERNEL_NETLINK_PACKET) return -LINUX_ENOBUFS;
    NetlinkSocket probe = {.instance = instance, .table = table};
    table_lock(&probe);
    uint32_t slot = kernel_object_slot(instance->objects, id);
    KernelNetlinkRecord *record = slot && slot <= KERNEL_NETLINK_SOCKETS ? &table->records[slot - 1u] : NULL;
    int error = record && kernel_object_same(record->id, id) ? 0 : -LINUX_ESTALE;
    if (!error) {
        probe.record = record;
        nl_enqueue(&probe, bytes, length);
        if (probe.overflow) error = -LINUX_ENOBUFS;
    }
    table_unlock(&probe);
    if (!error) notify_readers(&probe);
    return error;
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
        protocol != LINUX_NETLINK_NETFILTER && protocol != LINUX_NETLINK_NFLOG &&
        protocol != LINUX_NETLINK_GENERIC && protocol != LINUX_NETLINK_SOCK_DIAG)
        return -LINUX_EPROTONOSUPPORT;
    GuestFdResource resource;
    int error = nl_open(kernel_current->process->instance, protocol, open_flags, 0, 0, 0, &resource);
    return error ? error : guest_fd_add(table, resource, (open_flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

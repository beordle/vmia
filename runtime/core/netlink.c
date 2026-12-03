#include "netlink.h"
#include "errno_map.h"
#include "fd_events.h"
#include "waiter.h"

#include <stdlib.h>
#include <string.h>

enum {
    NLMSG_NOOP    = 1,
    NLMSG_ERROR   = 2,
    NLMSG_DONE    = 3,
    NLM_F_MULTI   = 2,
    RTM_NEWLINK   = 16,
    RTM_GETLINK   = 18,
    RTM_NEWADDR   = 20,
    RTM_GETADDR   = 22,
    RTM_NEWROUTE  = 24,
    RTM_GETROUTE  = 26,
    IFLA_ADDRESS   = 1,
    IFLA_IFNAME    = 3,
    IFLA_MTU       = 4,
    IFLA_OPERSTATE = 16,
    IFA_ADDRESS    = 1,
    IFA_LOCAL     = 2,
    IFA_LABEL     = 3,
    RTA_DST       = 1,
    RTA_OIF       = 4,
    RTA_GATEWAY   = 5,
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

typedef struct NlPacket {
    struct NlPacket *next;
    size_t len;
    uint8_t data[];
} NlPacket;

typedef struct {
    KernelMutex lock;
    KernelWaiterQueue waiters;
    int protocol;
    uint32_t pid;
    uint32_t groups;
    unsigned open_flags;
    NlPacket *head;
    NlPacket *tail;
} NetlinkSocket;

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

static void nl_enqueue(NetlinkSocket *nl, const void *data, size_t len) {
    NlPacket *pkt = malloc(sizeof(*pkt) + len);
    if (!pkt) return;
    pkt->next = NULL;
    pkt->len = len;
    memcpy(pkt->data, data, len);
    if (nl->tail) nl->tail->next = pkt;
    else nl->head = pkt;
    nl->tail = pkt;
}

static void emit_newlink(NetlinkSocket *nl, uint32_t seq, uint32_t pid,
                         int32_t idx, uint16_t iftype, uint32_t flags,
                         const char *name, uint32_t mtu, const uint8_t mac[6]) {
    NlBuilder b = {.len = 0};
    LinuxNlMsgHdr hdr = {
        .nlmsg_type = RTM_NEWLINK,
        .nlmsg_flags = NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    LinuxIfInfoMsg ifi = {
        .ifi_family = 0,
        .ifi_type = iftype,
        .ifi_index = idx,
        .ifi_flags = flags,
        .ifi_change = 0,
    };
    nlb_append(&b, &hdr, sizeof(hdr));
    nlb_append(&b, &ifi, sizeof(ifi));
    nlb_add_attr(&b, IFLA_IFNAME, name, strlen(name) + 1);
    nlb_add_attr(&b, IFLA_MTU, &mtu, sizeof(mtu));
    nlb_add_attr(&b, IFLA_ADDRESS, mac, 6);
    uint8_t oper_up = 6; // IF_OPER_UP
    nlb_add_attr(&b, IFLA_OPERSTATE, &oper_up, sizeof(oper_up));
    uint32_t total = (uint32_t)b.len;
    memcpy(b.buf, &total, sizeof(total));
    nl_enqueue(nl, b.buf, b.len);
}

static void emit_newaddr4(NetlinkSocket *nl, uint32_t seq, uint32_t pid,
                          uint32_t idx, uint8_t prefixlen, uint8_t scope,
                          const uint8_t ip4[4], const char *label) {
    NlBuilder b = {.len = 0};
    LinuxNlMsgHdr hdr = {
        .nlmsg_type = RTM_NEWADDR,
        .nlmsg_flags = NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    LinuxIfAddrMsg ifa = {
        .ifa_family = LINUX_AF_INET_NL,
        .ifa_prefixlen = prefixlen,
        .ifa_flags = 0x80, // IFA_F_PERMANENT
        .ifa_scope = scope,
        .ifa_index = idx,
    };
    nlb_append(&b, &hdr, sizeof(hdr));
    nlb_append(&b, &ifa, sizeof(ifa));
    nlb_add_attr(&b, IFA_ADDRESS, ip4, 4);
    nlb_add_attr(&b, IFA_LOCAL, ip4, 4);
    nlb_add_attr(&b, IFA_LABEL, label, strlen(label) + 1);
    uint32_t total = (uint32_t)b.len;
    memcpy(b.buf, &total, sizeof(total));
    nl_enqueue(nl, b.buf, b.len);
}

static void emit_newaddr6(NetlinkSocket *nl, uint32_t seq, uint32_t pid,
                          uint32_t idx, uint8_t prefixlen, uint8_t scope,
                          const uint8_t ip6[16]) {
    NlBuilder b = {.len = 0};
    LinuxNlMsgHdr hdr = {
        .nlmsg_type = RTM_NEWADDR,
        .nlmsg_flags = NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    LinuxIfAddrMsg ifa = {
        .ifa_family = LINUX_AF_INET6_NL,
        .ifa_prefixlen = prefixlen,
        .ifa_flags = 0x80,
        .ifa_scope = scope,
        .ifa_index = idx,
    };
    nlb_append(&b, &hdr, sizeof(hdr));
    nlb_append(&b, &ifa, sizeof(ifa));
    nlb_add_attr(&b, IFA_ADDRESS, ip6, 16);
    uint32_t total = (uint32_t)b.len;
    memcpy(b.buf, &total, sizeof(total));
    nl_enqueue(nl, b.buf, b.len);
}

static void emit_default_route(NetlinkSocket *nl, uint32_t seq, uint32_t pid) {
    NlBuilder b = {.len = 0};
    LinuxNlMsgHdr hdr = {
        .nlmsg_type = RTM_NEWROUTE,
        .nlmsg_flags = NLM_F_MULTI,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    LinuxRtMsg rtm = {
        .rtm_family = LINUX_AF_INET_NL,
        .rtm_table = 254,    // RT_TABLE_MAIN
        .rtm_protocol = 3,   // RTPROT_BOOT
        .rtm_scope = 0,      // RT_SCOPE_UNIVERSE
        .rtm_type = 1,       // RTN_UNICAST
    };
    uint32_t oif = 2;
    uint32_t table = 254;
    const uint8_t gw[4] = {10, 0, 2, 2};
    nlb_append(&b, &hdr, sizeof(hdr));
    nlb_append(&b, &rtm, sizeof(rtm));
    nlb_add_attr(&b, RTA_TABLE, &table, sizeof(table));
    nlb_add_attr(&b, RTA_GATEWAY, gw, 4);
    nlb_add_attr(&b, RTA_OIF, &oif, sizeof(oif));
    uint32_t total = (uint32_t)b.len;
    memcpy(b.buf, &total, sizeof(total));
    nl_enqueue(nl, b.buf, b.len);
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

static int nl_handle_request(NetlinkSocket *nl, const void *buf, size_t len) {
    if (len < sizeof(LinuxNlMsgHdr)) return -LINUX_EINVAL;
    LinuxNlMsgHdr req;
    memcpy(&req, buf, sizeof(req));
    uint32_t seq = req.nlmsg_seq;
    uint32_t pid = nl->pid;

    kernel_mutex_lock(&nl->lock);
    if (nl->protocol == LINUX_NETLINK_ROUTE) {
        if (req.nlmsg_type == RTM_GETLINK) {
            const uint8_t lo_mac[6] = {0, 0, 0, 0, 0, 0};
            const uint8_t eth_mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
            // IFF_UP=1, IFF_BROADCAST=2, IFF_LOOPBACK=8, IFF_RUNNING=0x40,
            // IFF_MULTICAST=0x1000, IFF_LOWER_UP=0x10000 (required by Chromium AddressTrackerLinux)
            emit_newlink(nl, seq, pid, 1, 772, 0x10049u, "lo", 65536, lo_mac);
            emit_newlink(nl, seq, pid, 2, 1, 0x11043u, "eth0", 1500, eth_mac);
            emit_done(nl, seq, pid);
        } else if (req.nlmsg_type == RTM_GETADDR) {
            const uint8_t lo4[4] = {127, 0, 0, 1};
            const uint8_t lo6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
            const uint8_t eth4[4] = {10, 0, 2, 15};
            // RT_SCOPE_HOST = 254, RT_SCOPE_UNIVERSE = 0
            emit_newaddr4(nl, seq, pid, 1, 8, 254, lo4, "lo");
            emit_newaddr6(nl, seq, pid, 1, 128, 254, lo6);
            emit_newaddr4(nl, seq, pid, 2, 24, 0, eth4, "eth0");
            emit_done(nl, seq, pid);
        } else if (req.nlmsg_type == RTM_GETROUTE) {
            emit_default_route(nl, seq, pid);
            emit_done(nl, seq, pid);
        } else {
            emit_done(nl, seq, pid);
        }
    }
    kernel_mutex_unlock(&nl->lock);
    kernel_wq_notify(&nl->waiters, GUEST_EVENT_IN);
    return (int)len;
}

static int64_t nl_read_pkt(NetlinkSocket *nl, void *buf, size_t len, uint32_t flags,
                           void *addr, uint32_t *addrlen) {
    kernel_mutex_lock(&nl->lock);
    NlPacket *pkt = nl->head;
    if (!pkt) {
        kernel_mutex_unlock(&nl->lock);
        return -LINUX_EAGAIN;
    }
    size_t copy = pkt->len < len ? pkt->len : len;
    if (copy) memcpy(buf, pkt->data, copy);
    size_t full_len = pkt->len;
    if (!(flags & 2u)) { // !MSG_PEEK
        nl->head = pkt->next;
        if (!nl->head) nl->tail = NULL;
        free(pkt);
    }
    kernel_mutex_unlock(&nl->lock);
    if (addr && addrlen) {
        LinuxSockaddrNl src = {.nl_family = LINUX_AF_NETLINK, .nl_pid = 0, .nl_groups = 0};
        uint32_t cap = *addrlen < sizeof(src) ? *addrlen : (uint32_t)sizeof(src);
        if (cap) memcpy(addr, &src, cap);
        *addrlen = sizeof(src);
    }
    return (int64_t)((flags & 0x20u) ? full_len : copy); // MSG_TRUNC
}

static int64_t nl_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    return nl_read_pkt(obj, buf, len, 0, NULL, NULL);
}

static int64_t nl_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    return nl_handle_request(obj, buf, len);
}

static int nl_sendto(void *obj, const void *buf, size_t len, uint32_t flags,
                     const void *addr, uint32_t addrlen) {
    (void)flags; (void)addr; (void)addrlen;
    return nl_handle_request(obj, buf, len);
}

static int64_t nl_recvfrom(void *obj, void *buf, size_t len, uint32_t flags,
                           void *addr, uint32_t *addrlen) {
    return nl_read_pkt(obj, buf, len, flags, addr, addrlen);
}

static int nl_bind(void *obj, const void *addr, uint32_t addrlen) {
    if (!addr || addrlen < sizeof(LinuxSockaddrNl)) return -LINUX_EINVAL;
    LinuxSockaddrNl sa;
    memcpy(&sa, addr, sizeof(sa));
    if (sa.nl_family != LINUX_AF_NETLINK) return -LINUX_EAFNOSUPPORT;
    NetlinkSocket *nl = obj;
    kernel_mutex_lock(&nl->lock);
    if (sa.nl_pid) nl->pid = sa.nl_pid;
    nl->groups = sa.nl_groups;
    kernel_mutex_unlock(&nl->lock);
    return 0;
}

static int nl_getsockname(void *obj, void *addr, uint32_t *addrlen) {
    if (!addr || !addrlen) return -LINUX_EFAULT;
    NetlinkSocket *nl = obj;
    LinuxSockaddrNl sa = {.nl_family = LINUX_AF_NETLINK, .nl_pid = nl->pid, .nl_groups = nl->groups};
    uint32_t copy = *addrlen < sizeof(sa) ? *addrlen : (uint32_t)sizeof(sa);
    if (copy) memcpy(addr, &sa, copy);
    *addrlen = sizeof(sa);
    return 0;
}

static uint32_t nl_poll_mask(void *obj) {
    NetlinkSocket *nl = obj;
    kernel_mutex_lock(&nl->lock);
    uint32_t mask = GUEST_EVENT_OUT | (nl->head ? GUEST_EVENT_IN : 0);
    kernel_mutex_unlock(&nl->lock);
    return mask;
}

static KernelWaiterQueue *nl_wait_queue(void *obj, int for_write) {
    (void)for_write;
    return &((NetlinkSocket *)obj)->waiters;
}

static int nl_get_flags(void *obj) { return (int)((NetlinkSocket *)obj)->open_flags; }
static int nl_set_flags(void *obj, unsigned flags) {
    NetlinkSocket *nl = obj;
    nl->open_flags = KOPEN_RDWR | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int nl_stat(void *obj, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = (uint64_t)(uintptr_t)obj;
    out->mode = 0140777u;
    out->nlink = 1;
    out->blksize = 4096;
    return 0;
}

static void nl_close(void *obj) {
    NetlinkSocket *nl = obj;
    NlPacket *p = nl->head;
    while (p) {
        NlPacket *next = p->next;
        free(p);
        p = next;
    }
    kernel_wq_destroy(&nl->waiters);
    kernel_mutex_destroy(&nl->lock);
    free(nl);
}

static int nl_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(nl_stat, obj, out, cap);
}

static const KernelFileOps netlink_ops = {
    .scope = KSCOPE_PROCESS,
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
    .close = nl_close,
};

int kernel_netlink_create(GuestFdTable *table, int protocol, unsigned open_flags, uint32_t default_pid) {
    if (protocol != LINUX_NETLINK_ROUTE && protocol != LINUX_NETLINK_KOBJECT_UEVENT)
        return -LINUX_EPROTONOSUPPORT;
    NetlinkSocket *nl = calloc(1, sizeof(*nl));
    if (!nl) return -LINUX_ENOMEM;
    kernel_mutex_init(&nl->lock);
    kernel_wq_init(&nl->waiters);
    nl->protocol = protocol;
    nl->pid = default_pid ? default_pid : 1;
    nl->open_flags = KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK);
    return guest_fd_add(table,
                        (GuestFdResource){.metadata = nl, .kind = GUEST_FILE_KERNEL, .ops = &netlink_ops},
                        (open_flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

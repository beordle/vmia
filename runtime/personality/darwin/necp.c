#include "personality/darwin/necp.h"

#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t magic;
    uint32_t next_seq;
    int update_pending;
    uint8_t last_client_id[16];
} DarwinNecpFd;

enum {
    DARWIN_NECP_MAGIC = 0x4e454350u, // "NECP"
    NECP_IF_DETAILS_SIZE = 116,
    // Match macOS 26 necp_client_result flags: SATISFIED | ALLOW_IPV4 | HAS_DNS.
    NECP_FLAGS_SATISFIED = 0x0012002cu,
    NECP_FLAGS_UNSATISFIED = 0x00000000u,
    NECP_DEFAULT_IFINDEX = 2, // en0 in darwin_devices.c / NET_RT_IFLIST
    NECP_DEFAULT_MTU = 1500,
};

static int64_t necp_read(void *obj, void *buf, size_t count, unsigned flags) {
    (void)obj;
    (void)buf;
    (void)count;
    return flags ? -LINUX_EAGAIN : 0;
}

static int64_t necp_write(void *obj, const void *buf, size_t count, unsigned flags) {
    (void)obj;
    (void)buf;
    (void)count;
    (void)flags;
    return -LINUX_EOPNOTSUPP;
}

static uint32_t necp_poll_mask(void *obj) {
    const DarwinNecpFd *necp = obj;
    return (necp && necp->update_pending) ? GUEST_EVENT_IN : 0u;
}

static void necp_close(void *obj) {
    free(obj);
}

static const KernelFileOps darwin_necp_ops = {
    .scope = KSCOPE_PROCESS,
    .read = necp_read,
    .write = necp_write,
    .poll_mask = necp_poll_mask,
    .close = necp_close,
};

int darwin_necp_open(KernelFiles *files, int cloexec) {
    if (!files || !files->table) return -LINUX_EBADF;
    DarwinNecpFd *necp = calloc(1, sizeof(*necp));
    if (!necp) return -LINUX_ENOMEM;
    necp->magic = DARWIN_NECP_MAGIC;
    GuestFdResource res = {.ops = &darwin_necp_ops, .metadata = necp};
    // guest_fd_add takes ownership of `res` (and invokes necp_close on error).
    return guest_fd_add(files->table, res, cloexec ? GUEST_FD_CLOEXEC : 0);
}

int darwin_necp_check_fd(KernelFiles *files, int fd) {
    if (!files || !files->table || fd < 0) return -LINUX_EBADF;
    const GuestFdResource *res = guest_fd_get(files->table, fd);
    if (!res || res->ops != &darwin_necp_ops) return -LINUX_EBADF;
    return 0;
}

void darwin_necp_add_client(KernelFiles *files, int fd, uint8_t out_id[16]) {
    if (!files || !files->table || fd < 0 || !out_id) return;
    const GuestFdResource *res = guest_fd_get(files->table, fd);
    if (!res || res->ops != &darwin_necp_ops || !res->metadata) return;
    DarwinNecpFd *necp = res->metadata;
    uint32_t seq = ++necp->next_seq;
    uint8_t id[16] = {
        0x56, 0x4d, 0x49, 0x41, 0x4e, 0x45, 0x43, 0x50,
        0x80, 0x01, 0x00, 0x00,
        (uint8_t)(seq >> 24), (uint8_t)(seq >> 16), (uint8_t)(seq >> 8), (uint8_t)seq,
    };
    memcpy(necp->last_client_id, id, sizeof(id));
    memcpy(out_id, id, sizeof(id));
    necp->update_pending = 1;
}

int darwin_necp_pop_update(KernelFiles *files, int fd, uint8_t out_id[16]) {
    if (!files || !files->table || fd < 0 || !out_id) return 0;
    const GuestFdResource *res = guest_fd_get(files->table, fd);
    if (!res || res->ops != &darwin_necp_ops || !res->metadata) return 0;
    DarwinNecpFd *necp = res->metadata;
    if (!necp->update_pending) return 0;
    necp->update_pending = 0;
    memcpy(out_id, necp->last_client_id, sizeof(necp->last_client_id));
    return 1;
}

static unsigned char *put_tlv(unsigned char *p, uint8_t type, const void *val, uint32_t len) {
    *p++ = type;
    memcpy(p, &len, sizeof(len));
    p += sizeof(len);
    if (len) memcpy(p, val, len);
    return p + len;
}

static const uint8_t necp_dns_agent_uuid[16] = {
    0x56, 0x4d, 0x49, 0x41, 0x44, 0x4e, 0x53, 0x41, // "VMIADNSA"
    0x80, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
};

// Binary plist (bplist00): { "Class": 0, "NameServers": ["1.1.1.1"], "Protocol": 0 }
static const uint8_t necp_dns_agent_bplist[93] = {
    0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd3, 0x01, 0x02, 0x03, 0x04, 0x05, 0x04, 0x55,
    0x43, 0x6c, 0x61, 0x73, 0x73, 0x5b, 0x4e, 0x61, 0x6d, 0x65, 0x53, 0x65, 0x72, 0x76, 0x65, 0x72,
    0x73, 0x58, 0x50, 0x72, 0x6f, 0x74, 0x6f, 0x63, 0x6f, 0x6c, 0x10, 0x00, 0xa1, 0x06, 0x57, 0x31,
    0x2e, 0x31, 0x2e, 0x31, 0x2e, 0x31, 0x08, 0x0f, 0x15, 0x21, 0x2a, 0x2c, 0x2e, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36,
};

size_t darwin_necp_build_result(const uint8_t client_id[16], int satisfied, void *out, size_t cap) {
    // 6 base TLVs (66 bytes) + optional 0x06 netagent TLV (25 bytes when satisfied):
    //   0x07 flags (4)        = 9 bytes
    //   0x01 client_id (16)   = 21 bytes
    //   0x02 policy_res (4)   = 9 bytes
    //   0x03 routing_res (4)  = 9 bytes
    //   0x05 if_index (4)     = 9 bytes
    //   0x0a mtu (4)          = 9 bytes
    //   0x06 netagent (20)    = 25 bytes (4B generation + 16B DNSAgent UUID)
    size_t total = satisfied ? 91u : 66u;
    if (!out || cap < total) return 0;
    unsigned char *p = out;
    uint32_t flags = satisfied ? NECP_FLAGS_SATISFIED : NECP_FLAGS_UNSATISFIED;
    uint32_t pass = satisfied ? 1u : 0u;
    uint32_t if_index = satisfied ? NECP_DEFAULT_IFINDEX : 0u;
    uint32_t mtu = satisfied ? NECP_DEFAULT_MTU : 0u;
    uint8_t zero_id[16] = {0};

    p = put_tlv(p, 0x07, &flags, sizeof(flags));
    p = put_tlv(p, 0x01, client_id ? client_id : zero_id, 16);
    p = put_tlv(p, 0x02, &pass, sizeof(pass));
    p = put_tlv(p, 0x03, &pass, sizeof(pass));
    p = put_tlv(p, 0x05, &if_index, sizeof(if_index));
    p = put_tlv(p, 0x0a, &mtu, sizeof(mtu));
    if (satisfied) {
        uint8_t agent_tlv[20];
        uint32_t gen = 1u;
        memcpy(agent_tlv, &gen, sizeof(gen));
        memcpy(agent_tlv + 4, necp_dns_agent_uuid, sizeof(necp_dns_agent_uuid));
        p = put_tlv(p, 0x06, agent_tlv, sizeof(agent_tlv));
    }
    return (size_t)(p - (unsigned char *)out);
}

size_t darwin_necp_build_dns_agent(const uint8_t agent_uuid[16], void *out, size_t cap) {
    enum { HEADER_SIZE = 216, TOTAL_SIZE = HEADER_SIZE + sizeof(necp_dns_agent_bplist) };
    if (!agent_uuid || !out || cap < TOTAL_SIZE) return 0;
    if (memcmp(agent_uuid, necp_dns_agent_uuid, sizeof(necp_dns_agent_uuid)) != 0) return 0;
    unsigned char *buf = out;
    memset(buf, 0, HEADER_SIZE);
    memcpy(buf + 0, necp_dns_agent_uuid, sizeof(necp_dns_agent_uuid));
    memcpy(buf + 16, "SystemConfig", 12);
    memcpy(buf + 48, "DNSAgent", 8);
    memcpy(buf + 80, "DNSAgent-_defaultDNS", 20);
    uint32_t flags = 0x0000000bu; // REGISTERED | ACTIVE | SPECIFIC_USE_ONLY
    uint32_t dsz = (uint32_t)sizeof(necp_dns_agent_bplist);
    memcpy(buf + 208, &flags, sizeof(flags));
    memcpy(buf + 212, &dsz, sizeof(dsz));
    memcpy(buf + HEADER_SIZE, necp_dns_agent_bplist, sizeof(necp_dns_agent_bplist));
    return TOTAL_SIZE;
}

size_t darwin_necp_build_interface(uint32_t if_index, void *out, size_t cap) {
    if (!out || cap < NECP_IF_DETAILS_SIZE) return 0;
    unsigned char *buf = out;
    memset(buf, 0, NECP_IF_DETAILS_SIZE);
    const char *name = (if_index == 1) ? "lo0" : "en0";
    memcpy(buf, name, strlen(name));
    uint32_t idx = if_index ? if_index : NECP_DEFAULT_IFINDEX;
    uint32_t gen = 1;
    uint32_t flags = 0x0eu; // SUPPORTS_IPV4 | ...
    uint32_t func_type = (if_index == 1) ? 0u : 2u; // WIRED / WIFI
    uint32_t mtu = (if_index == 1) ? 16384u : NECP_DEFAULT_MTU;
    memcpy(buf + 0x18, &idx, sizeof(idx));
    memcpy(buf + 0x1c, &gen, sizeof(gen));
    memcpy(buf + 0x24, &flags, sizeof(flags));
    memcpy(buf + 0x28, &func_type, sizeof(func_type));
    memcpy(buf + 0x2c, &mtu, sizeof(mtu));
    return NECP_IF_DETAILS_SIZE;
}

// --- In-kernel Darwin PF_ROUTE (RTM_GET) socket responder ---

typedef struct {
    uint32_t owner_pid;
    uint8_t reply[512];
    size_t reply_len;
    size_t reply_off;
} DarwinPfRouteFd;

enum {
    DARWIN_RTM_VERSION = 5,
    DARWIN_RTM_GET = 4,
    DARWIN_RTM_GET_SILENT = 0x11,
    DARWIN_RTM_GET2 = 0x14,
    DARWIN_RT_MSGHDR_SIZE = 92,
    DARWIN_RTF_UP = 0x1,
    DARWIN_RTF_GATEWAY = 0x2,
    DARWIN_RTF_HOST = 0x4,
    DARWIN_RTF_DONE = 0x40,
    DARWIN_RTF_STATIC = 0x800,
    DARWIN_RTA_DST = 0x1,
    DARWIN_RTA_GATEWAY = 0x2,
    DARWIN_RTA_NETMASK = 0x4,
    DARWIN_RTA_IFP = 0x10,
    DARWIN_RTA_IFA = 0x20,
};

static int64_t pf_route_read(void *obj, void *buf, size_t count, unsigned flags) {
    (void)flags;
    DarwinPfRouteFd *rt = obj;
    if (!rt || rt->reply_off >= rt->reply_len) return -LINUX_EAGAIN;
    size_t avail = rt->reply_len - rt->reply_off;
    size_t n = avail < count ? avail : count;
    memcpy(buf, rt->reply + rt->reply_off, n);
    rt->reply_off += n;
    if (rt->reply_off >= rt->reply_len) {
        rt->reply_len = 0;
        rt->reply_off = 0;
    }
    return (int64_t)n;
}

static int64_t pf_route_write(void *obj, const void *buf, size_t count, unsigned flags) {
    (void)flags;
    DarwinPfRouteFd *rt = obj;
    if (!rt || !buf || count < DARWIN_RT_MSGHDR_SIZE) return -LINUX_EINVAL;
    const uint8_t *in = buf;
    uint8_t rtm_ver = in[2];
    uint8_t rtm_type = in[3];
    if (rtm_ver != DARWIN_RTM_VERSION ||
        (rtm_type != DARWIN_RTM_GET && rtm_type != DARWIN_RTM_GET_SILENT && rtm_type != DARWIN_RTM_GET2))
        return (int64_t)count;

    uint32_t req_addrs = 0, req_pid = 0, req_seq = 0;
    memcpy(&req_addrs, in + 12, 4);
    memcpy(&req_pid, in + 16, 4);
    memcpy(&req_seq, in + 20, 4);

    // Inspect RTA_DST (first sockaddr after the 92-byte rt_msghdr) if present.
    uint8_t dst_fam = 2; // AF_INET
    int is_loopback = 0;
    if ((req_addrs & DARWIN_RTA_DST) && count >= DARWIN_RT_MSGHDR_SIZE + 8) {
        dst_fam = in[DARWIN_RT_MSGHDR_SIZE + 1];
        if (dst_fam == 2 && count >= DARWIN_RT_MSGHDR_SIZE + 8) {
            if (in[DARWIN_RT_MSGHDR_SIZE + 4] == 127) is_loopback = 1;
        } else if (dst_fam == 30 && count >= DARWIN_RT_MSGHDR_SIZE + 24) {
            // Only ::1 is routed on IPv6; global IPv6 returns ESRCH (no IPv6 default route).
            static const uint8_t lo6[16] = {[15] = 1};
            if (memcmp(in + DARWIN_RT_MSGHDR_SIZE + 8, lo6, 16) == 0) {
                is_loopback = 1;
            } else {
                return -LINUX_ESRCH;
            }
        } else if (dst_fam != 2) {
            return -LINUX_ESRCH;
        }
    }

    uint8_t *out = rt->reply;
    memset(out, 0, sizeof(rt->reply));
    uint16_t if_index = is_loopback ? 1u : (uint16_t)NECP_DEFAULT_IFINDEX;
    uint32_t rtm_flags = is_loopback
        ? (DARWIN_RTF_UP | DARWIN_RTF_HOST | DARWIN_RTF_DONE)
        : (DARWIN_RTF_UP | DARWIN_RTF_GATEWAY | DARWIN_RTF_DONE | DARWIN_RTF_STATIC);
    uint32_t out_addrs = DARWIN_RTA_DST | DARWIN_RTA_GATEWAY | DARWIN_RTA_NETMASK |
                         DARWIN_RTA_IFP | DARWIN_RTA_IFA;
    uint32_t mtu = is_loopback ? 16384u : NECP_DEFAULT_MTU;

    uint32_t reply_pid = req_pid ? req_pid : rt->owner_pid;
    out[2] = DARWIN_RTM_VERSION;
    out[3] = (rtm_type == DARWIN_RTM_GET2) ? DARWIN_RTM_GET2 : DARWIN_RTM_GET;
    memcpy(out + 4, &if_index, 2);
    memcpy(out + 8, &rtm_flags, 4);
    memcpy(out + 12, &out_addrs, 4);
    memcpy(out + 16, &reply_pid, 4);
    memcpy(out + 20, &req_seq, 4);
    memcpy(out + 36, &mtu, 4); // rtm_rmx.rmx_mtu

    size_t pos = DARWIN_RT_MSGHDR_SIZE;
    if (dst_fam == 30) {
        // IPv6 ::1 loopback route
        uint8_t sa6[28];
        memset(sa6, 0, sizeof(sa6));
        sa6[0] = 28; sa6[1] = 30; sa6[23] = 1;
        memcpy(out + pos, sa6, 28); pos += 28; // RTA_DST
        memcpy(out + pos, sa6, 28); pos += 28; // RTA_GATEWAY
        pos += 4;                              // RTA_NETMASK (0)
    } else {
        // IPv4: RTA_DST (0.0.0.0 or 127.0.0.1)
        uint8_t dst4[16] = {16, 2, 0, 0, 0, 0, 0, 0};
        if (is_loopback) { dst4[4] = 127; dst4[7] = 1; }
        memcpy(out + pos, dst4, 16); pos += 16;
        // RTA_GATEWAY (10.0.2.2 for en0, 127.0.0.1 for lo0)
        uint8_t gw4[16] = {16, 2, 0, 0, 10, 0, 2, 2};
        if (is_loopback) { gw4[4] = 127; gw4[5] = 0; gw4[6] = 0; gw4[7] = 1; }
        memcpy(out + pos, gw4, 16); pos += 16;
        // RTA_NETMASK (4 zero bytes = /0 default mask)
        pos += 4;
    }
    // RTA_IFP: sockaddr_dl (20 bytes: AF_LINK=18, en0 or lo0)
    uint8_t sdl[20];
    memset(sdl, 0, sizeof(sdl));
    sdl[0] = 20;
    sdl[1] = 18; // AF_LINK
    memcpy(sdl + 2, &if_index, 2);
    sdl[4] = is_loopback ? 24 : 6; // IFT_LOOP : IFT_ETHER
    sdl[5] = 3;                    // sdl_nlen
    sdl[6] = is_loopback ? 0 : 6;  // sdl_alen
    memcpy(sdl + 8, is_loopback ? "lo0" : "en0", 3);
    if (!is_loopback) {
        static const uint8_t mac[6] = {0x02, 0x76, 0x6d, 0x69, 0x61, 0x01};
        memcpy(sdl + 11, mac, 6);
    }
    memcpy(out + pos, sdl, 20); pos += 20;
    // RTA_IFA: interface address (10.0.2.15 for en0, 127.0.0.1 / ::1 for lo0)
    if (dst_fam == 30) {
        uint8_t ifa6[28];
        memset(ifa6, 0, sizeof(ifa6));
        ifa6[0] = 28; ifa6[1] = 30; ifa6[23] = 1;
        memcpy(out + pos, ifa6, 28); pos += 28;
    } else {
        uint8_t ifa4[16] = {16, 2, 0, 0, 10, 0, 2, 15};
        if (is_loopback) { ifa4[4] = 127; ifa4[5] = 0; ifa4[6] = 0; ifa4[7] = 1; }
        memcpy(out + pos, ifa4, 16); pos += 16;
    }

    uint16_t msglen = (uint16_t)pos;
    memcpy(out + 0, &msglen, 2);
    rt->reply_len = pos;
    rt->reply_off = 0;
    return (int64_t)count;
}

static uint32_t pf_route_poll_mask(void *obj) {
    const DarwinPfRouteFd *rt = obj;
    uint32_t m = GUEST_EVENT_OUT;
    if (rt && rt->reply_off < rt->reply_len) m |= GUEST_EVENT_IN;
    return m;
}

static void pf_route_close(void *obj) {
    free(obj);
}

static const KernelFileOps darwin_pf_route_ops = {
    .scope = KSCOPE_PROCESS,
    .read = pf_route_read,
    .write = pf_route_write,
    .poll_mask = pf_route_poll_mask,
    .close = pf_route_close,
};

int darwin_pf_route_open(KernelFiles *files, int cloexec, uint32_t pid) {
    if (!files || !files->table) return -LINUX_EBADF;
    DarwinPfRouteFd *rt = calloc(1, sizeof(*rt));
    if (!rt) return -LINUX_ENOMEM;
    rt->owner_pid = pid;
    GuestFdResource res = {.ops = &darwin_pf_route_ops, .metadata = rt};
    return guest_fd_add(files->table, res, cloexec ? GUEST_FD_CLOEXEC : 0);
}

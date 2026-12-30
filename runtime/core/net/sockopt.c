// Socket options as Linux has them (sockopt.h). The rules are Linux's: net/core/sock.c
// (sk_setsockopt, sk_getsockopt), net/ipv4/tcp.c (do_tcp_setsockopt,
// do_tcp_getsockopt), net/ipv4/ip_sockglue.c and net/ipv6/ipv6_sockglue.c, with the sysctl
// defaults of a fresh Linux system.

#include "sockopt.h"
#include "core/net/socket.h"
#include "identity.h"
#include "core/task/clock.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/linux_errno.h"
#include "core/snapshot/record_walk.h"

#include <string.h>

// The option names (asm-generic, x86-64 and AArch64 alike); the rest are core/net/socket.h's.
enum {
    LINUX_SOL_IP = 0, LINUX_SOL_SOCKET = 1, LINUX_SOL_TCP = 6, LINUX_SOL_UDP = 17, LINUX_SOL_IPV6 = 41,
    // SOL_SOCKET (asm-generic, x86-64 and AArch64 alike)
    LINUX_SO_DEBUG = 1, LINUX_SO_REUSEADDR = 2, LINUX_SO_TYPE = 3, LINUX_SO_ERROR = 4, LINUX_SO_DONTROUTE = 5,
    LINUX_SO_BROADCAST = 6, LINUX_SO_SNDBUF = 7, LINUX_SO_RCVBUF = 8, LINUX_SO_KEEPALIVE = 9,
    LINUX_SO_OOBINLINE = 10, LINUX_SO_NO_CHECK = 11, LINUX_SO_PRIORITY = 12,
    LINUX_SO_REUSEPORT = 15, // and core/net/socket.h's
    // SOL_TCP
    LINUX_TCP_NODELAY = 1, LINUX_TCP_MAXSEG = 2, LINUX_TCP_CORK = 3, LINUX_TCP_KEEPIDLE = 4,
    LINUX_TCP_KEEPINTVL = 5, LINUX_TCP_KEEPCNT = 6, LINUX_TCP_SYNCNT = 7, LINUX_TCP_LINGER2 = 8,
    LINUX_TCP_INFO = 11, LINUX_TCP_QUICKACK = 12, LINUX_TCP_USER_TIMEOUT = 18,
    // SOL_IP
    LINUX_IP_TOS = 1, LINUX_IP_TTL = 2, LINUX_IP_RECVERR = 11, LINUX_IP_MULTICAST_IF = 32, LINUX_IP_MULTICAST_TTL = 33,
    LINUX_IP_MULTICAST_LOOP = 34, LINUX_IP_ADD_MEMBERSHIP = 35, LINUX_IP_DROP_MEMBERSHIP = 36,
    LINUX_MCAST_JOIN_GROUP = 42, LINUX_MCAST_LEAVE_GROUP = 45,
    // SOL_IPV6
    LINUX_IPV6_RECVERR = 25, LINUX_IPV6_V6ONLY = 26, LINUX_IPV6_TCLASS = 67,
};

enum {
    LINUX_AF_INET = 2, LINUX_AF_INET6 = 10, LINUX_SOCK_STREAM = 1, LINUX_IPPROTO_TCP = 6, LINUX_IPPROTO_UDP = 17,
    CAP_NET_ADMIN = 12,
    // The sysctl defaults: net.ipv4.ip_default_ttl, tcp_keepalive_time, _intvl, _probes,
    // tcp_syn_retries, tcp_fin_timeout.
    DEFAULT_TTL = 64, DEFAULT_KEEPIDLE = 7200, DEFAULT_KEEPINTVL = 75, DEFAULT_KEEPCNT = 9, DEFAULT_SYNCNT = 6,
    DEFAULT_FIN_TIMEOUT = 60,
    // include/net/tcp.h
    MAX_TCP_KEEPIDLE = 32767, MAX_TCP_KEEPINTVL = 32767, MAX_TCP_KEEPCNT = 127, MAX_TCP_SYNCNT = 127,
    TCP_FIN_TIMEOUT_MAX = 120,
    INET_ECN_MASK = 3,
    // What getsockopt(SO_LINGER) reads for a linger time too long for a jiffies count (a negative
    // one): Linux's MAX_SCHEDULE_TIMEOUT / HZ cut to an int, for HZ 1000.
    LINGER_FOREVER = (int32_t)(uint32_t)(INT64_MAX / 1000),
};

#define FLAG(option) (UINT32_C(1) << (option))

void kernel_inet_options_init(KernelInetOptions *options) {
    *options = (KernelInetOptions){.rcvlowat = 1, .keepidle = DEFAULT_KEEPIDLE, .keepintvl = DEFAULT_KEEPINTVL,
                                   .keepcnt = DEFAULT_KEEPCNT, .syncnt = DEFAULT_SYNCNT, .quickack = 1,
                                   .multicast_loop = 1, .ttl = -1, .multicast_ttl = 1};
}

void kernel_inet_options_clone(KernelInetOptions *connection, const KernelInetOptions *listener) {
    *connection = *listener;
    connection->group_count = 0;
}

// ---- The values ---------------------------------------------------------------------------------

// The length getsockopt is given: -EFAULT, or -EINVAL for a negative one.
static int length_of(const GuestMemory *memory, uint64_t length, int32_t *out) {
    if (guest_copy_in(memory, length, out, sizeof(*out))) return -LINUX_EFAULT;
    return *out < 0 ? -LINUX_EINVAL : 0;
}

int kernel_sockopt_get_bytes(const GuestMemory *memory, uint64_t value, uint64_t length, const void *data,
                             uint32_t size) {
    int32_t capacity;
    int error = length_of(memory, length, &capacity);
    if (error) return error;
    uint32_t count = (uint32_t)capacity < size ? (uint32_t)capacity : size;
    if (count && guest_copy_out(memory, value, data, count)) return -LINUX_EFAULT;
    return guest_copy_out(memory, length, &count, sizeof(count)) ? -LINUX_EFAULT : 0;
}

int kernel_sockopt_get_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t data) {
    return kernel_sockopt_get_bytes(memory, value, length, &data, sizeof(data));
}

int kernel_sockopt_set_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t *out) {
    if ((uint32_t)length < sizeof(*out)) return -LINUX_EINVAL;
    return guest_copy_in(memory, value, out, sizeof(*out)) ? -LINUX_EFAULT : 0;
}

// An IP-level value: an int, or a single byte when that is all the caller gives (ip_setsockopt).
// Nothing at all reads as 0.
static int set_ip_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t *out) {
    *out = 0;
    if ((uint32_t)length >= sizeof(*out)) return guest_copy_in(memory, value, out, sizeof(*out)) ? -LINUX_EFAULT : 0;
    if ((uint32_t)length >= 1) {
        uint8_t byte;
        if (guest_copy_in(memory, value, &byte, 1)) return -LINUX_EFAULT;
        *out = byte;
    }
    return 0;
}

// And read back: a byte to a caller that asks for less than an int, when the value fits in one
// (do_ip_getsockopt).
static int get_ip_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t data) {
    int32_t capacity;
    int error = length_of(memory, length, &capacity);
    if (error) return error;
    if (capacity > 0 && capacity < (int32_t)sizeof(data) && data >= 0 && data <= 255) {
        uint8_t byte = (uint8_t)data;
        uint32_t one = 1;
        if (guest_copy_out(memory, value, &byte, 1)) return -LINUX_EFAULT;
        return guest_copy_out(memory, length, &one, sizeof(one)) ? -LINUX_EFAULT : 0;
    }
    return kernel_sockopt_get_bytes(memory, value, length, &data, sizeof(data));
}

// ---- SOL_SOCKET ---------------------------------------------------------------------------------

static int socket_level(KernelInetOptions *options, const GuestMemory *memory, unsigned family, unsigned type,
                        int reading, int option, uint64_t value, uint64_t length, int64_t *result,
                        KernelSockApply *apply) {
    int32_t number = 0;
    switch (option) {
    case LINUX_SO_DONTROUTE: case LINUX_SO_KEEPALIVE: case LINUX_SO_OOBINLINE: case LINUX_SO_NO_CHECK:
        if (reading) {
            *result = kernel_sockopt_get_int(memory, value, length, (options->flags & FLAG(option)) != 0);
            return 1;
        }
        if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
        options->flags = number ? options->flags | FLAG(option) : options->flags & ~FLAG(option);
        apply->value = number != 0;
        apply->what = option == LINUX_SO_DONTROUTE ? KERNEL_SOCKOPT_APPLY_DONTROUTE
                    : option == LINUX_SO_OOBINLINE ? KERNEL_SOCKOPT_APPLY_OOBINLINE
                    : option == LINUX_SO_KEEPALIVE && type == LINUX_SOCK_STREAM ? KERNEL_SOCKOPT_APPLY_KEEPALIVE
                                                                                 : KERNEL_SOCKOPT_APPLY_NONE;
        return 1;
    case LINUX_SO_LINGER: {
        int32_t linger[2];
        if (reading) {
            linger[0] = (options->flags & FLAG(LINUX_SO_LINGER)) != 0;
            linger[1] = options->linger;
            *result = kernel_sockopt_get_bytes(memory, value, length, linger, sizeof(linger));
            return 1;
        }
        if ((uint32_t)length < sizeof(linger)) *result = -LINUX_EINVAL;
        else if (guest_copy_in(memory, value, linger, sizeof(linger))) *result = -LINUX_EFAULT;
        else {
            *result = 0;
            // Turning it off keeps the time.
            if (!linger[0]) options->flags &= ~FLAG(LINUX_SO_LINGER);
            else {
                options->flags |= FLAG(LINUX_SO_LINGER);
                options->linger = linger[1] < 0 ? LINGER_FOREVER : linger[1];
            }
            *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_LINGER, .value = linger[0] != 0,
                                       .value2 = options->linger};
        }
        return 1;
    }
    case LINUX_SO_RCVLOWAT:
        if (reading) {
            *result = kernel_sockopt_get_int(memory, value, length, options->rcvlowat);
            return 1;
        }
        if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
        options->rcvlowat = number < 0 ? INT32_MAX : number ? number : 1;
        *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_RCVLOWAT, .value = options->rcvlowat};
        return 1;
    case LINUX_SO_SNDLOWAT:
        *result = reading ? kernel_sockopt_get_int(memory, value, length, 1) : -LINUX_ENOPROTOOPT;
        return 1;
    case LINUX_SO_PRIORITY:
        if (reading) {
            *result = kernel_sockopt_get_int(memory, value, length, options->priority);
            return 1;
        }
        if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
        if ((number < 0 || number > 6) && !kernel_cred_capable(kernel_cred_current(), CAP_NET_ADMIN)) {
            *result = -LINUX_EPERM;
            return 1;
        }
        options->priority = number;
        *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_PRIORITY, .value = number};
        return 1;
    case LINUX_SO_PROTOCOL: case LINUX_SO_DOMAIN:
        *result = !reading ? -LINUX_ENOPROTOOPT
                  : kernel_sockopt_get_int(memory, value, length,
                                           option == LINUX_SO_DOMAIN ? (int32_t)family
                                           : type == LINUX_SOCK_STREAM ? LINUX_IPPROTO_TCP : LINUX_IPPROTO_UDP);
        return 1;
    default: return 0;
    }
}

// ---- SOL_TCP ------------------------------------------------------------------------------------

static int tcp_level(KernelInetOptions *options, const GuestMemory *memory, int reading, int option,
                     uint64_t value, uint64_t length, int64_t *result, KernelSockApply *apply) {
    int32_t number = 0, *field = NULL, low = 1, high = 0;
    KernelSockApplyWhat what = KERNEL_SOCKOPT_APPLY_NONE;
    switch (option) {
    case LINUX_TCP_KEEPIDLE:
        field = &options->keepidle, high = MAX_TCP_KEEPIDLE, what = KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE;
        break;
    case LINUX_TCP_KEEPINTVL:
        field = &options->keepintvl, high = MAX_TCP_KEEPINTVL, what = KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL;
        break;
    case LINUX_TCP_KEEPCNT: field = &options->keepcnt, high = MAX_TCP_KEEPCNT, what = KERNEL_SOCKOPT_APPLY_TCP_KEEPCNT; break;
    case LINUX_TCP_SYNCNT: field = &options->syncnt, high = MAX_TCP_SYNCNT, what = KERNEL_SOCKOPT_APPLY_TCP_SYNCNT; break;
    case LINUX_TCP_USER_TIMEOUT:
        field = &options->user_timeout, low = 0, high = INT32_MAX, what = KERNEL_SOCKOPT_APPLY_TCP_USER_TIMEOUT;
        break;
    case LINUX_TCP_LINGER2:
        if (reading) {
            number = options->linger2 < 0 ? -1 : options->linger2 ? options->linger2 : DEFAULT_FIN_TIMEOUT;
            *result = kernel_sockopt_get_int(memory, value, length, number);
            return 1;
        }
        if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
        options->linger2 = number < 0 ? -1 : number > TCP_FIN_TIMEOUT_MAX ? TCP_FIN_TIMEOUT_MAX : number;
        *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_TCP_LINGER2, .value = options->linger2};
        return 1;
    case LINUX_TCP_NODELAY: case LINUX_TCP_CORK: case LINUX_TCP_QUICKACK: {
        uint8_t *flag = option == LINUX_TCP_NODELAY ? &options->nodelay
                        : option == LINUX_TCP_CORK  ? &options->cork
                                                    : &options->quickack;
        if (reading) {
            *result = kernel_sockopt_get_int(memory, value, length, *flag);
            return 1;
        }
        if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
        *flag = option == LINUX_TCP_QUICKACK ? (number & 1) != 0 : number != 0;
        *apply = (KernelSockApply){.what = option == LINUX_TCP_NODELAY ? KERNEL_SOCKOPT_APPLY_TCP_NODELAY
                                           : option == LINUX_TCP_CORK  ? KERNEL_SOCKOPT_APPLY_TCP_CORK
                                                                       : KERNEL_SOCKOPT_APPLY_TCP_QUICKACK,
                                   .value = *flag};
        return 1;
    }
    default: return 0;
    }
    if (reading) {
        *result = kernel_sockopt_get_int(memory, value, length, *field);
        return 1;
    }
    if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
    if (number < low || number > high) {
        *result = -LINUX_EINVAL;
        return 1;
    }
    *field = number;
    *apply = (KernelSockApply){.what = what, .value = number};
    return 1;
}

// ---- SOL_IP and SOL_IPV6 ------------------------------------------------------------------------

// The guest's interface of a struct ip_mreqn's `address` and `ifindex` (ip_mc_find_dev and
// ip_dev_find): its index, 0 for none.
static int32_t interface_of(const uint8_t address[4], int32_t ifindex) {
    if (ifindex) return kernel_net_interface(NULL, ifindex) ? ifindex : 0;
    if (address[0] == 127) return 1; // lo has 127.0.0.0/8
    for (size_t index = 0; index < kernel_net_identity.interface_count; ++index) {
        const KernelNetInterface *interface = &kernel_net_identity.interfaces[index];
        if (!memcmp(interface->ipv4, address, 4)) return interface->index;
    }
    return 0;
}

// The struct ip_mreqn, ip_mreq or in_addr at `value` (ip_setsockopt reads as much as it is
// given, `shortest` bytes at least): group, interface address, interface index.
static int read_request(const GuestMemory *memory, uint64_t value, uint64_t length, uint32_t shortest,
                        uint8_t group[4], uint8_t address[4], int32_t *ifindex) {
    uint8_t bytes[12] = {0};
    if ((uint32_t)length < shortest) return -LINUX_EINVAL;
    uint32_t size = (uint32_t)length >= 12 ? 12 : (uint32_t)length >= 8 ? 8 : 4;
    if (guest_copy_in(memory, value, bytes, size)) return -LINUX_EFAULT;
    if (size == 4) { // IP_MULTICAST_IF's in_addr: the interface's address
        memset(group, 0, 4);
        memcpy(address, bytes, 4);
    } else {
        memcpy(group, bytes, 4);
        memcpy(address, bytes + 4, 4);
    }
    memcpy(ifindex, bytes + 8, 4);
    return 0;
}

// Joining (`join`) or leaving `group` on the interface of `address` or `ifindex` (any: the host
// routes): 0 with what the host is to do in *apply, or EINVAL for a group that is not a multicast
// address, ENODEV for an interface the guest does not have (ip_mc_join_group).
static int membership(int join, const uint8_t group[4], const uint8_t address[4], int32_t ifindex,
                      KernelSockApply *apply) {
    static const uint8_t any[4];
    if ((group[0] & 0xf0) != 0xe0) return -LINUX_EINVAL;
    int32_t interface = !ifindex && !memcmp(address, any, 4) ? -1 : interface_of(address, ifindex);
    if (!interface) return -LINUX_ENODEV;
    *apply = (KernelSockApply){.what = join ? KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP
                                            : KERNEL_SOCKOPT_APPLY_IP_DROP_MEMBERSHIP,
                               .ifindex = interface < 0 ? 0 : interface, .strict = 1};
    memcpy(apply->group, group, 4);
    memcpy(apply->local, address, 4);
    return 0;
}

// A TCP socket's membership, which only core keeps (its host socket refuses one, and it never
// receives a datagram): EADDRINUSE for one it has, EADDRNOTAVAIL for leaving one it has not
// (any interface, ifindex 0, matches every one), ENOBUFS past the limit (ip_mc_join_group,
// ip_mc_leave_group).
static int stream_group(KernelInetOptions *options, int join, KernelSockApply *apply) {
    int32_t ifindex = apply->ifindex;
    apply->what = KERNEL_SOCKOPT_APPLY_NONE;
    for (unsigned index = 0; index < options->group_count; ++index) {
        if (memcmp(options->groups[index].group, apply->group, 4)) continue;
        if (join && options->groups[index].ifindex != ifindex) continue;
        if (!join && ifindex && options->groups[index].ifindex != ifindex) continue;
        if (join) return -LINUX_EADDRINUSE;
        options->groups[index] = options->groups[--options->group_count];
        return 0;
    }
    if (!join) return -LINUX_EADDRNOTAVAIL;
    if (options->group_count == KERNEL_SOCKOPT_MAX_GROUPS) return -LINUX_ENOBUFS;
    memcpy(options->groups[options->group_count].group, apply->group, 4);
    options->groups[options->group_count++].ifindex = ifindex;
    return 0;
}

static int ip_level(KernelInetOptions *options, const GuestMemory *memory, unsigned type, int reading, int option,
                    uint64_t value, uint64_t length, int64_t *result, KernelSockApply *apply) {
    int32_t number = 0;
    int stream = type == LINUX_SOCK_STREAM;
    switch (option) {
    case LINUX_IP_TOS:
        if (reading) {
            *result = get_ip_int(memory, value, length, options->tos);
            return 1;
        }
        if ((*result = set_ip_int(memory, value, length, &number))) return 1;
        // A TCP socket's ECN bits are TCP's own.
        if (stream) number = (number & ~INET_ECN_MASK) | (options->tos & INET_ECN_MASK);
        options->tos = (uint8_t)number;
        *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_IP_TOS, .value = options->tos};
        return 1;
    case LINUX_IP_RECVERR:
        // Kept and read back; the error queue it asks for stays empty (core/net/socket.c,
        // MSG_ERRQUEUE): no host reports its ICMP errors that way. glibc's resolver sets it on
        // each name server socket and gives the query up when the option is refused.
        if (reading) {
            *result = get_ip_int(memory, value, length, options->recverr);
            return 1;
        }
        if (!(*result = set_ip_int(memory, value, length, &number))) options->recverr = number != 0;
        return 1;
    case LINUX_IP_TTL:
        if (reading) {
            *result = get_ip_int(memory, value, length, options->ttl < 0 ? DEFAULT_TTL : options->ttl);
            return 1;
        }
        if ((*result = set_ip_int(memory, value, length, &number))) return 1;
        if (number != -1 && (number < 1 || number > 255)) {
            *result = -LINUX_EINVAL;
            return 1;
        }
        options->ttl = (int16_t)number;
        *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_IP_TTL,
                                   .value = number < 0 ? DEFAULT_TTL : number};
        return 1;
    case LINUX_IP_MULTICAST_TTL: case LINUX_IP_MULTICAST_LOOP: {
        int ttl = option == LINUX_IP_MULTICAST_TTL;
        if (reading) {
            *result = get_ip_int(memory, value, length, ttl ? options->multicast_ttl : options->multicast_loop);
            return 1;
        }
        if ((*result = set_ip_int(memory, value, length, &number))) return 1;
        if ((ttl && stream) || (uint32_t)length < 1) {
            *result = -LINUX_EINVAL;
            return 1;
        }
        if (ttl) {
            if (number == -1) number = 1;
            if (number < 0 || number > 255) {
                *result = -LINUX_EINVAL;
                return 1;
            }
            options->multicast_ttl = (int16_t)number;
        } else {
            options->multicast_loop = number != 0;
        }
        *apply = (KernelSockApply){.what = ttl ? KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL
                                               : KERNEL_SOCKOPT_APPLY_IP_MULTICAST_LOOP,
                                   .value = ttl ? options->multicast_ttl : options->multicast_loop};
        return 1;
    }
    case LINUX_IP_MULTICAST_IF: {
        if (reading) {
            *result = kernel_sockopt_get_bytes(memory, value, length, options->multicast_if, 4);
            return 1;
        }
        if (stream) {
            *result = -LINUX_EINVAL;
            return 1;
        }
        uint8_t group[4], address[4];
        int32_t ifindex = 0;
        if ((*result = read_request(memory, value, length, 4, group, address, &ifindex))) return 1;
        if ((uint32_t)length < 12) ifindex = 0;
        static const uint8_t any[4];
        if (!ifindex && !memcmp(address, any, 4)) {
            memset(options->multicast_if, 0, 4);
            options->multicast_ifindex = 0;
        } else {
            int32_t interface = interface_of(address, ifindex);
            if (!interface) {
                *result = -LINUX_EADDRNOTAVAIL;
                return 1;
            }
            memcpy(options->multicast_if, address, 4);
            options->multicast_ifindex = interface;
        }
        *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_IP_MULTICAST_IF, .ifindex = options->multicast_ifindex};
        memcpy(apply->local, options->multicast_if, 4);
        return 1;
    }
    case LINUX_IP_ADD_MEMBERSHIP: case LINUX_IP_DROP_MEMBERSHIP: {
        // Memberships are the host socket's: it says whether one is there (EADDRINUSE,
        // EADDRNOTAVAIL), and getsockopt has none to read.
        if (reading) {
            *result = -LINUX_ENOPROTOOPT;
            return 1;
        }
        if (stream) {
            *result = -LINUX_EPROTO;
            return 1;
        }
        uint8_t group[4], address[4];
        int32_t ifindex = 0;
        if ((*result = read_request(memory, value, length, 8, group, address, &ifindex))) return 1;
        if ((uint32_t)length < 12) ifindex = 0;
        *result = membership(option == LINUX_IP_ADD_MEMBERSHIP, group, address, ifindex, apply);
        return 1;
    }
    case LINUX_MCAST_JOIN_GROUP: case LINUX_MCAST_LEAVE_GROUP: {
        // struct group_req: the interface's index, then the group as a struct sockaddr_storage
        // (ip_mcast_join_leave). A TCP socket may join too: only the ip_mreqn ones refuse it.
        if (reading) {
            *result = -LINUX_ENOPROTOOPT;
            return 1;
        }
        enum { GROUP_REQ = 136, GROUP = 8 };
        uint8_t request[GROUP + 8];
        static const uint8_t any[4];
        uint16_t family;
        int32_t ifindex;
        if ((uint32_t)length < GROUP_REQ) *result = -LINUX_EINVAL;
        else if (guest_copy_in(memory, value, request, sizeof(request))) *result = -LINUX_EFAULT;
        else if (memcpy(&family, request + GROUP, 2), family != LINUX_AF_INET) *result = -LINUX_EINVAL;
        else {
            memcpy(&ifindex, request, 4);
            *result = membership(option == LINUX_MCAST_JOIN_GROUP, request + GROUP + 4, any, ifindex, apply);
            if (!*result && stream) *result = stream_group(options, option == LINUX_MCAST_JOIN_GROUP, apply);
        }
        return 1;
    }
    default: return 0;
    }
}

static int ipv6_level(KernelInetOptions *options, const GuestMemory *memory, unsigned type, int reading,
                      int option, uint64_t value, uint64_t length, int64_t *result, KernelSockApply *apply) {
    int32_t number;
    if (option == LINUX_IPV6_RECVERR) { // as IP_RECVERR: kept and read back, its queue empty
        if (reading) *result = kernel_sockopt_get_int(memory, value, length, options->recverr6);
        else if (!(*result = kernel_sockopt_set_int(memory, value, length, &number))) options->recverr6 = number != 0;
        return 1;
    }
    if (option != LINUX_IPV6_TCLASS) return 0;
    if (reading) {
        *result = kernel_sockopt_get_int(memory, value, length, options->tclass);
        return 1;
    }
    if ((*result = kernel_sockopt_set_int(memory, value, length, &number))) return 1;
    if (number < -1 || number > 0xff) {
        *result = -LINUX_EINVAL;
        return 1;
    }
    if (number == -1) number = 0;
    if (type == LINUX_SOCK_STREAM) number = (number & ~INET_ECN_MASK) | (options->tclass & INET_ECN_MASK);
    options->tclass = (int16_t)number;
    *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_IPV6_TCLASS, .value = number};
    return 1;
}

int kernel_inet_option(KernelInetOptions *options, const GuestMemory *memory, unsigned family, unsigned type,
                       int reading, const uint64_t args[6], int64_t *result, KernelSockApply *apply) {
    int level = (int)args[1], option = (int)args[2];
    uint64_t value = args[3], length = args[4];
    *apply = (KernelSockApply){.what = KERNEL_SOCKOPT_APPLY_NONE};
    // A level that is not the socket's own protocol's goes down to IP (ip_getsockopt,
    // ip_setsockopt) or IPv6, which know only theirs: IPv4's getsockopt says EOPNOTSUPP, the
    // others ENOPROTOOPT.
    int foreign = reading && family == LINUX_AF_INET ? -LINUX_EOPNOTSUPP : -LINUX_ENOPROTOOPT;
    switch (level) {
    case LINUX_SOL_SOCKET:
        return socket_level(options, memory, family, type, reading, option, value, length, result, apply);
    case LINUX_SOL_TCP:
        if (type != LINUX_SOCK_STREAM) break;
        return tcp_level(options, memory, reading, option, value, length, result, apply);
    case LINUX_SOL_IP: return ip_level(options, memory, type, reading, option, value, length, result, apply);
    case LINUX_SOL_IPV6:
        if (family != LINUX_AF_INET6) break;
        return ipv6_level(options, memory, type, reading, option, value, length, result, apply);
    case LINUX_SOL_UDP:
        if (type == LINUX_SOCK_STREAM) break;
        return 0;
    }
    *result = foreign;
    return 1;
}

// ---- On another host socket ---------------------------------------------------------------------

void kernel_inet_options_reapply(const KernelInetOptions *options, void (*apply)(void *context, const KernelSockApply *apply),
                                 void *context) {
    KernelInetOptions fresh;
    kernel_inet_options_init(&fresh);
    int on = (options->flags & FLAG(LINUX_SO_LINGER)) != 0;
    const struct { KernelSockApplyWhat what; int32_t value, usual, value2; } all[] = {
        {KERNEL_SOCKOPT_APPLY_KEEPALIVE, (options->flags & FLAG(LINUX_SO_KEEPALIVE)) != 0, 0, 0},
        {KERNEL_SOCKOPT_APPLY_OOBINLINE, (options->flags & FLAG(LINUX_SO_OOBINLINE)) != 0, 0, 0},
        {KERNEL_SOCKOPT_APPLY_DONTROUTE, (options->flags & FLAG(LINUX_SO_DONTROUTE)) != 0, 0, 0},
        {KERNEL_SOCKOPT_APPLY_LINGER, on, 0, options->linger},
        {KERNEL_SOCKOPT_APPLY_RCVLOWAT, options->rcvlowat, fresh.rcvlowat, 0},
        {KERNEL_SOCKOPT_APPLY_PRIORITY, options->priority, fresh.priority, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_NODELAY, options->nodelay, fresh.nodelay, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_CORK, options->cork, fresh.cork, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_QUICKACK, options->quickack, fresh.quickack, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE, options->keepidle, fresh.keepidle, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL, options->keepintvl, fresh.keepintvl, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_KEEPCNT, options->keepcnt, fresh.keepcnt, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_SYNCNT, options->syncnt, fresh.syncnt, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_LINGER2, options->linger2, fresh.linger2, 0},
        {KERNEL_SOCKOPT_APPLY_TCP_USER_TIMEOUT, options->user_timeout, fresh.user_timeout, 0},
        {KERNEL_SOCKOPT_APPLY_IP_TOS, options->tos, fresh.tos, 0},
        {KERNEL_SOCKOPT_APPLY_IP_TTL, options->ttl, fresh.ttl, 0},
        {KERNEL_SOCKOPT_APPLY_IPV6_TCLASS, options->tclass, fresh.tclass, 0},
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i)
        if (all[i].value != all[i].usual)
            apply(context, &(KernelSockApply){.what = all[i].what, .value = all[i].value, .value2 = all[i].value2});
}

// ---- In a snapshot ------------------------------------------------------------------------------

void kernel_inet_options_walk(KernelInetOptions *options, SnapshotWalk *walk) {
    snapshot_walk_u32(walk, &options->flags);
    snapshot_walk_i32(walk, &options->linger);
    snapshot_walk_i32(walk, &options->rcvlowat);
    snapshot_walk_i32(walk, &options->priority);
    snapshot_walk_i32(walk, &options->keepidle);
    snapshot_walk_i32(walk, &options->keepintvl);
    snapshot_walk_i32(walk, &options->keepcnt);
    snapshot_walk_i32(walk, &options->syncnt);
    snapshot_walk_i32(walk, &options->linger2);
    snapshot_walk_i32(walk, &options->user_timeout);
    snapshot_walk_u8(walk, &options->nodelay);
    snapshot_walk_u8(walk, &options->cork);
    snapshot_walk_u8(walk, &options->quickack);
    snapshot_walk_u8(walk, &options->tos);
    snapshot_walk_u8(walk, &options->multicast_loop);
    snapshot_walk_u8(walk, &options->recverr);
    snapshot_walk_u8(walk, &options->recverr6);
    snapshot_walk_i16(walk, &options->ttl);
    snapshot_walk_i16(walk, &options->multicast_ttl);
    snapshot_walk_i16(walk, &options->tclass);
    snapshot_walk_bytes(walk, options->multicast_if, sizeof(options->multicast_if));
    snapshot_walk_i32(walk, &options->multicast_ifindex);
    snapshot_walk_u8(walk, &options->group_count);
    if (options->group_count > KERNEL_SOCKOPT_MAX_GROUPS) { // only a damaged record says more
        options->group_count = 0;
        if (walk->in) walk->in->error = -LINUX_EINVAL;
    }
    for (unsigned i = 0; i < options->group_count; ++i) {
        snapshot_walk_bytes(walk, options->groups[i].group, sizeof(options->groups[i].group));
        snapshot_walk_i32(walk, &options->groups[i].ifindex);
    }
}

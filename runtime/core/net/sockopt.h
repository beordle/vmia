#ifndef ELF_RUNTIME_CORE_NET_SOCKOPT_H
#define ELF_RUNTIME_CORE_NET_SOCKOPT_H

// Socket options as Linux has them (refactor/90-known-defects.md, "Socket options"): which values
// setsockopt takes, what getsockopt reads back, the defaults, the errors, for the options an
// internet socket keeps whatever its host socket can do. core/net/socket.c keeps a KernelInetOptions
// in each of its sockets and asks kernel_inet_option first; core/net/unix_socket.c shares the
// value helpers (timeouts, the int copies).
//
// A value the host socket must follow too comes back as a KernelSockApply: core/net/socket.c turns it
// into the host's own option in one place (host_apply), and the host does only what it is told.
// A value no host option carries stays here and acts where core/ acts (the timeouts, in the waits
// of core/net/socket.c), or is only read back; the known-defects list says which.

#include "core/guest.h"

#include <stdint.h>

enum {
    LINUX_SOL_IP = 0, LINUX_SOL_SOCKET = 1, LINUX_SOL_TCP = 6, LINUX_SOL_UDP = 17, LINUX_SOL_IPV6 = 41,
    // SOL_SOCKET (asm-generic, x86-64 and AArch64 alike)
    LINUX_SO_DEBUG = 1, LINUX_SO_REUSEADDR = 2, LINUX_SO_TYPE = 3, LINUX_SO_ERROR = 4, LINUX_SO_DONTROUTE = 5,
    LINUX_SO_BROADCAST = 6, LINUX_SO_SNDBUF = 7, LINUX_SO_RCVBUF = 8, LINUX_SO_KEEPALIVE = 9,
    LINUX_SO_OOBINLINE = 10, LINUX_SO_NO_CHECK = 11, LINUX_SO_PRIORITY = 12, LINUX_SO_LINGER = 13,
    LINUX_SO_REUSEPORT = 15, LINUX_SO_RCVLOWAT = 18, LINUX_SO_SNDLOWAT = 19, LINUX_SO_RCVTIMEO_OLD = 20,
    LINUX_SO_SNDTIMEO_OLD = 21, LINUX_SO_PROTOCOL = 38, LINUX_SO_DOMAIN = 39, LINUX_SO_RCVTIMEO_NEW = 66,
    LINUX_SO_SNDTIMEO_NEW = 67,
    // SOL_TCP
    LINUX_TCP_NODELAY = 1, LINUX_TCP_MAXSEG = 2, LINUX_TCP_CORK = 3, LINUX_TCP_KEEPIDLE = 4,
    LINUX_TCP_KEEPINTVL = 5, LINUX_TCP_KEEPCNT = 6, LINUX_TCP_SYNCNT = 7, LINUX_TCP_LINGER2 = 8,
    LINUX_TCP_INFO = 11, LINUX_TCP_QUICKACK = 12, LINUX_TCP_USER_TIMEOUT = 18,
    // SOL_IP
    LINUX_IP_TOS = 1, LINUX_IP_TTL = 2, LINUX_IP_MULTICAST_IF = 32, LINUX_IP_MULTICAST_TTL = 33,
    LINUX_IP_MULTICAST_LOOP = 34, LINUX_IP_ADD_MEMBERSHIP = 35, LINUX_IP_DROP_MEMBERSHIP = 36,
    LINUX_MCAST_JOIN_GROUP = 42, LINUX_MCAST_LEAVE_GROUP = 45,
    // SOL_IPV6
    LINUX_IPV6_V6ONLY = 26, LINUX_IPV6_TCLASS = 67,
};

// SO_RCVTIMEO and SO_SNDTIMEO as kept: 0 waits for ever (Linux's MAX_SCHEDULE_TIMEOUT, which reads
// back as 0), a positive value is nanoseconds, and KERNEL_SOCKOPT_NO_WAIT is what a negative time
// sets: a blocking call that would wait fails at once with EAGAIN.
enum { KERNEL_SOCKOPT_NO_WAIT = -1 };

// net.ipv4.igmp_max_memberships: a socket's groups at most (ENOBUFS).
enum { KERNEL_SOCKOPT_MAX_GROUPS = 20 };

// What the host socket must follow (core/net/socket.c, host_apply): the option, and its value as Linux
// has it (`value`, or for the memberships and IP_MULTICAST_IF the addresses, network order).
typedef enum {
    KERNEL_SOCKOPT_APPLY_NONE,
    KERNEL_SOCKOPT_APPLY_KEEPALIVE, KERNEL_SOCKOPT_APPLY_OOBINLINE, KERNEL_SOCKOPT_APPLY_DONTROUTE,
    KERNEL_SOCKOPT_APPLY_LINGER,       // value: on, value2: seconds
    KERNEL_SOCKOPT_APPLY_RCVLOWAT, KERNEL_SOCKOPT_APPLY_PRIORITY,
    KERNEL_SOCKOPT_APPLY_TCP_CORK, KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE, KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL,
    KERNEL_SOCKOPT_APPLY_TCP_KEEPCNT, KERNEL_SOCKOPT_APPLY_TCP_SYNCNT, KERNEL_SOCKOPT_APPLY_TCP_LINGER2,
    KERNEL_SOCKOPT_APPLY_TCP_QUICKACK, KERNEL_SOCKOPT_APPLY_TCP_USER_TIMEOUT, // milliseconds
    KERNEL_SOCKOPT_APPLY_IP_TOS, KERNEL_SOCKOPT_APPLY_IP_TTL, KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL,
    KERNEL_SOCKOPT_APPLY_IP_MULTICAST_LOOP,
    KERNEL_SOCKOPT_APPLY_IP_MULTICAST_IF,   // local: the address, ifindex (any: the routing table's choice)
    KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP, // group, local, ifindex
    KERNEL_SOCKOPT_APPLY_IP_DROP_MEMBERSHIP,
    KERNEL_SOCKOPT_APPLY_IPV6_TCLASS,
} KernelSockApplyWhat;

typedef struct {
    KernelSockApplyWhat what;
    int32_t value, value2;
    uint8_t group[4], local[4]; // local: the interface's address
    int32_t ifindex;
    // The host's refusal is the call's result (a membership the host has, or lacks; an interface
    // it does not have), and the value is not kept. Otherwise the value stands whatever the host
    // made of it.
    int strict;
} KernelSockApply;

typedef struct {
    uint32_t flags;           // the boolean options that are on: bit 1 << the SOL_SOCKET option
    int32_t linger;           // SO_LINGER's seconds
    int32_t rcvlowat;         // SO_RCVLOWAT
    int32_t priority;         // SO_PRIORITY
    int64_t rcvtimeo, sndtimeo; // as above
    // SOL_TCP
    int32_t keepidle, keepintvl, keepcnt, syncnt; // seconds, probes
    int32_t linger2;          // TCP_LINGER2: seconds; 0 the system's (60), -1 none
    int32_t user_timeout;     // TCP_USER_TIMEOUT, milliseconds
    uint8_t cork, quickack;
    // SOL_IP and SOL_IPV6
    uint8_t tos, multicast_loop;
    int16_t ttl;              // -1: the system's (64)
    int16_t multicast_ttl;
    int16_t tclass;
    uint8_t multicast_if[4];  // IP_MULTICAST_IF's address
    int32_t multicast_ifindex;
    // The groups a TCP socket joined (MCAST_JOIN_GROUP): kept here, the host's TCP socket
    // having none. A UDP socket's are its host socket's.
    uint8_t group_count;
    struct { uint8_t group[4]; int32_t ifindex; } groups[KERNEL_SOCKOPT_MAX_GROUPS];
} KernelInetOptions;

// Linux's defaults for a new internet socket.
void kernel_inet_options_init(KernelInetOptions *options);

// The options of a connection `listener` accepts (sk_clone_lock): the same, but for the groups
// (inet_csk_clone_lock leaves them behind).
void kernel_inet_options_clone(KernelInetOptions *connection, const KernelInetOptions *listener);

// setsockopt (reading 0) or getsockopt of an internet socket, `args` the call's (fd, level,
// option, value, length). Returns 1 when this is an option kept here, with the call's result in
// *result and in *apply what the host socket is to follow (KERNEL_SOCKOPT_APPLY_NONE: nothing);
// 0 for one the caller handles (the host's own, or one Linux has no such option of:
// ENOPROTOOPT is the caller's to say).
int kernel_inet_option(KernelInetOptions *options, const GuestMemory *memory, unsigned family, unsigned type,
                       int reading, const uint64_t args[6], int64_t *result, KernelSockApply *apply);

// The deadline of a call that would wait on a socket with timeout `timeout` (as kept above):
// 0 when it may not wait (`nonblocking`, or KERNEL_SOCKOPT_NO_WAIT), INT64_MAX for no limit, else
// the kernel_clock_monotonic_ns it gives up at, with EAGAIN.
int64_t kernel_sockopt_deadline(int64_t timeout, int nonblocking);

// The values themselves, as Linux copies them. An int: setsockopt takes at least four bytes
// (EINVAL), getsockopt gives at most four and says how many. A timeout (struct timeval of a
// 64-bit guest, which SO_*TIMEO_OLD and _NEW share there): EINVAL for less than 16 bytes, EDOM for
// microseconds out of range; read back rounded to microseconds. Each returns 0 or -errno.
int kernel_sockopt_get_bytes(const GuestMemory *memory, uint64_t value, uint64_t length, const void *data,
                             uint32_t size);
int kernel_sockopt_get_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t data);
int kernel_sockopt_set_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t *out);
int kernel_sockopt_get_timeout(const GuestMemory *memory, uint64_t value, uint64_t length, int64_t timeout);
int kernel_sockopt_set_timeout(const GuestMemory *memory, uint64_t value, uint64_t length, int64_t *out);

#endif

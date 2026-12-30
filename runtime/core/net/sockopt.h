#ifndef ELF_RUNTIME_CORE_NET_SOCKOPT_H
#define ELF_RUNTIME_CORE_NET_SOCKOPT_H

// Socket options as Linux has them (refactor/90-known-defects.md, "Socket options"): which values
// setsockopt takes, what getsockopt reads back, the defaults, the errors, for the options an
// internet socket keeps whatever its host socket can do. core/net/socket.c keeps a KernelInetOptions
// in each socket's KernelSocketState and asks kernel_inet_option for the options it does not keep
// itself (SO_RCVTIMEO, SO_SNDTIMEO, SO_SNDLOWAT and a datagram socket's SO_RCVLOWAT are its own).
//
// A value the host socket must follow too comes back as a KernelSockApply: core/net/socket.c turns it
// into the host's own option in one place (host_apply), and the host does only what it is told.
// A value no host option carries stays here and is only read back; the known-defects list says
// which.

#include "core/guest.h"

#include <stdint.h>

// net.ipv4.igmp_max_memberships: a socket's groups at most (ENOBUFS).
enum { KERNEL_SOCKOPT_MAX_GROUPS = 20 };

// What the host socket must follow (core/net/socket.c, host_apply): the option, and its value as Linux
// has it (`value`, or for the memberships and IP_MULTICAST_IF the addresses, network order).
typedef enum {
    KERNEL_SOCKOPT_APPLY_NONE,
    KERNEL_SOCKOPT_APPLY_KEEPALIVE, KERNEL_SOCKOPT_APPLY_OOBINLINE, KERNEL_SOCKOPT_APPLY_DONTROUTE,
    KERNEL_SOCKOPT_APPLY_LINGER,       // value: on, value2: seconds
    KERNEL_SOCKOPT_APPLY_RCVLOWAT, KERNEL_SOCKOPT_APPLY_PRIORITY,
    KERNEL_SOCKOPT_APPLY_TCP_NODELAY, KERNEL_SOCKOPT_APPLY_TCP_CORK, KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE, KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL,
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
    // SOL_TCP
    int32_t keepidle, keepintvl, keepcnt, syncnt; // seconds, probes
    int32_t linger2;          // TCP_LINGER2: seconds; 0 the system's (60), -1 none
    int32_t user_timeout;     // TCP_USER_TIMEOUT, milliseconds
    uint8_t nodelay, cork, quickack;
    // SOL_IP and SOL_IPV6
    uint8_t tos, multicast_loop;
    uint8_t recverr, recverr6; // IP_RECVERR, IPV6_RECVERR: read back only (their error queue stays empty)
    int16_t ttl;              // -1: the system's (64)
    int16_t multicast_ttl;
    int16_t tclass;
    uint8_t multicast_if[4];  // IP_MULTICAST_IF's address
    int32_t multicast_ifindex;
    // The groups a TCP socket joined (MCAST_JOIN_GROUP): kept here, the host's TCP socket
    // having none. A UDP socket's are its host socket's.
    uint8_t group_count;
    struct { uint8_t group[4]; int32_t ifindex; } groups[KERNEL_SOCKOPT_MAX_GROUPS];
    uint32_t mcast_groups[8]; // joined IPv4 multicast groups for in-instance loopback (network byte order)
    uint8_t mcast_count;
} KernelInetOptions;

// Linux's defaults for a new internet socket.
void kernel_inet_options_init(KernelInetOptions *options);

// The options of a connection `listener` accepts (sk_clone_lock): the same, but for the groups
// (inet_csk_clone_lock leaves them behind).
void kernel_inet_options_clone(KernelInetOptions *connection, const KernelInetOptions *listener);

// Their fields in a socket's snapshot record, both ways (core/snapshot/record_walk.h).
struct SnapshotWalk;
void kernel_inet_options_walk(KernelInetOptions *options, struct SnapshotWalk *walk);
// Has a new host socket of a TCP one follow its options: `apply` for each that is not as Linux's
// default. What the host makes of it is its own matter, as when the guest set it.
void kernel_inet_options_reapply(const KernelInetOptions *options, void (*apply)(void *context, const KernelSockApply *apply),
                                 void *context);

// setsockopt (reading 0) or getsockopt of an internet socket, `args` the call's (fd, level,
// option, value, length). Returns 1 when this is an option kept here, with the call's result in
// *result and in *apply what the host socket is to follow (KERNEL_SOCKOPT_APPLY_NONE: nothing);
// 0 for one the caller handles (the host's own, or one Linux has no such option of:
// ENOPROTOOPT is the caller's to say).
int kernel_inet_option(KernelInetOptions *options, const GuestMemory *memory, unsigned family, unsigned type,
                       int reading, const uint64_t args[6], int64_t *result, KernelSockApply *apply);

// The values themselves, as Linux copies them. An int: setsockopt takes at least four bytes
// (EINVAL), getsockopt gives at most four and says how many. Each returns 0 or -errno.
int kernel_sockopt_get_bytes(const GuestMemory *memory, uint64_t value, uint64_t length, const void *data,
                             uint32_t size);
int kernel_sockopt_get_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t data);
int kernel_sockopt_set_int(const GuestMemory *memory, uint64_t value, uint64_t length, int32_t *out);

#endif

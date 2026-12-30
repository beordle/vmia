#ifndef ELF_RUNTIME_CORE_NET_LOOPBACK_H
#define ELF_RUNTIME_CORE_NET_LOOPBACK_H

// The instance's loopback network (refactor/10-network.md, "Loopback"; refactor/38-loopback.md): the
// names its TCP and UDP sockets hold on the guest's own addresses (127.0.0.0/8, ::1, the wildcard,
// eth0's address). What moves between them is the instance's own transport (core/net/transport.h):
// a TCP name that listens records its listener's endpoint, a UDP name its open file description,
// whose endpoint takes the datagrams. No host socket is involved but a published port's
// (KERNEL_LOOPBACK_PUBLISH), which the host's clients reach at its host address; its listener takes
// the instance's own connections on its endpoint as well. Two instances have two tables, and each
// can bind any guest port.
//
// The table is plain memory without pointers: an instance whose processes are host processes puts
// it in memory they all share, beside the process table (core/instance/instance.h, KernelInstanceShared).
// Its operations are not locked here;
// the instance serializes them.

#include "identity.h"
#include "core/types.h"

#include <stddef.h>
#include <stdint.h>

// IP protocol numbers.
enum { KERNEL_LOOPBACK_TCP = 6, KERNEL_LOOPBACK_UDP = 17, KERNEL_LOOPBACK_MCAST_MAX = 8 };

enum { // KernelLoopbackName.flags
    KERNEL_LOOPBACK_REUSEADDR = 1u << 0, // SO_REUSEADDR
    KERNEL_LOOPBACK_REUSEPORT = 1u << 1, // SO_REUSEPORT
    KERNEL_LOOPBACK_V6ONLY = 1u << 2,    // IPV6_V6ONLY: the IPv6 wildcard does not cover IPv4
    KERNEL_LOOPBACK_LISTENING = 1u << 3, // set by LISTEN
    KERNEL_LOOPBACK_PUBLISHED = 1u << 4, // set by BIND: `host` is a published host address
    KERNEL_LOOPBACK_CLOSED = 1u << 5, // set by TIME_WAIT: a closed connection's name, until `expires`
};

// How long a connection that closed first holds its name (Linux's TCP_TIMEWAIT_LEN).
#define KERNEL_LOOPBACK_TIME_WAIT_NS (INT64_C(60) * 1000000000)

typedef struct {
    uint32_t id;       // 0: none
    uint8_t protocol;  // KERNEL_LOOPBACK_TCP or _UDP
    uint8_t flags;
    uint8_t family;    // guest socket family, including v4-mapped addresses on AF_INET6
    KernelNetSockaddr guest; // the guest's name for it
    KernelNetSockaddr host;  // a published name's: the host address its host socket is bound at
    KernelObjectId description; // lifetime of a guest binding, and the receive queue owner for UDP
    uint32_t endpoint; // a TCP listener's transport endpoint (core/net/transport.h), set by LISTEN
    int64_t expires;   // TIME_WAIT: when the name is free again (monotonic nanoseconds)
    uint32_t mcast_groups[KERNEL_LOOPBACK_MCAST_MAX]; // joined IPv4 multicast groups (network byte order)
    uint8_t mcast_count;
} KernelLoopbackName;

typedef enum {
    // name: protocol, flags (the REUSE and V6ONLY ones) and guest; a guest port of 0 takes a free
    // ephemeral one. 0: name->id and name->guest.port are set, and name->host is the published
    // host address the socket must bind (with KERNEL_LOOPBACK_PUBLISHED) or zero. -EADDRINUSE:
    // *other is the name in the way (other->id 0 when no ephemeral port is free).
    KERNEL_LOOPBACK_BIND,
    // name: id and endpoint. The name listens, on `endpoint` when it is not 0: -EADDRINUSE (and
    // *other) when another listener holds it.
    KERNEL_LOOPBACK_LISTEN,
    // name: protocol and guest, the destination. 0 with *other the name a connection or datagram
    // to it reaches (a listener for TCP), -ECONNREFUSED for none.
    KERNEL_LOOPBACK_CONNECT,
    // name: id. Frees it.
    KERNEL_LOOPBACK_UNBIND,
    // name: protocol, guest.port, optional guest.address, and host. A guest bind of guest.port
    // matching guest.address (when non-zero, otherwise the guest's own address or the wildcard)
    // binds the host socket at `host`, which the host can reach.
    // 0, -EEXIST for a port already published, -ENOSPC.
    KERNEL_LOOPBACK_PUBLISH,
    // name: id, 0 to start. 0 with *other the next name after it in id order, -ENOENT at the end.
    KERNEL_LOOPBACK_NEXT,
    // name: id (0: a connection with no name of its own, an accepted one), guest, the REUSEADDR
    // flag and expires. The name of a TCP connection that closed first stays taken until it
    // expires, but to a bind that has SO_REUSEADDR as it had (Linux's TIME_WAIT); a connect does
    // not reach it. 0, or -ENOBUFS with the table full of names that are not in TIME_WAIT.
    KERNEL_LOOPBACK_TIME_WAIT,
    // name: id and mcast_groups[0] (IPv4 group in network byte order). Adds/removes membership.
    KERNEL_LOOPBACK_MCAST_JOIN,
    KERNEL_LOOPBACK_MCAST_LEAVE,
    // name: as for BIND, with a port. A name a snapshot had (core/net/socket.c, socket_snapshot_restore):
    // taken again whatever the names there are, which it shared the table with before.
    KERNEL_LOOPBACK_REBIND,
} KernelLoopbackOperation;

enum { KERNEL_LOOPBACK_NAMES = 1024, KERNEL_LOOPBACK_PUBLISHED_PORTS = 32 };

typedef struct {
    uint32_t next_id;
    uint16_t next_ephemeral;
    KernelLoopbackName names[KERNEL_LOOPBACK_NAMES]; // id 0: free
    KernelLoopbackName published[KERNEL_LOOPBACK_PUBLISHED_PORTS];
} KernelLoopbackTable;

// Linux's default ip_local_port_range.
enum { KERNEL_LOOPBACK_EPHEMERAL_LOW = 32768, KERNEL_LOOPBACK_EPHEMERAL_HIGH = 60999 };

// Makes zeroed memory an empty table: writes its counters only (core/instance/instance.h, "Zeroed is empty").
void kernel_loopback_init(KernelLoopbackTable *table);
// One operation on the table; the caller holds the instance's lock. 0 or a negative Linux errno.
int64_t kernel_loopback_apply(KernelLoopbackTable *table, KernelLoopbackOperation operation, KernelLoopbackName *name,
                              KernelLoopbackName *other);

// A port to publish, as -p takes it: "[ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]", the
// address an IPv4 one (default 0.0.0.0). Fills name->protocol, guest.port and host. 0 or -EINVAL.
int kernel_loopback_parse_publish(const char *text, KernelLoopbackName *name);

// /proc/net/tcp, tcp6, udp or udp6: the instance's names of `protocol` in the guest's terms (the
// IPv4 ones for ipv6 0, the others for 1), read through `next` (KERNEL_LOOPBACK_NEXT). Returns the
// contents (malloc'd), or NULL without memory.
char *kernel_loopback_render_proc(int protocol, int ipv6,
                                  int64_t (*next)(void *context, KernelLoopbackName *cursor, KernelLoopbackName *out),
                                  void *context, size_t *length);

#endif

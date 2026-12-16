#ifndef ELF_RUNTIME_CORE_NET_HOST_NET_H
#define ELF_RUNTIME_CORE_NET_HOST_NET_H

// The host's sockets, as core/net/socket.c uses them (refactor/06-hosts.md, section 6.1).
//
// core/net/socket.c has Linux's semantics of TCP and UDP sockets once: the options, the flags,
// MSG_* behaviour, what a reset or a peer's FIN reports and when, partial progress and the waits
// (which park, core/event/park.h). A host supplies the primitives below and nothing else. Its
// backend speaks Linux's language at this boundary: addresses in Linux's layout (KernelSockaddr),
// options by Linux's level and number, flags as LINUX_MSG_*, readiness as GUEST_EVENT_* and every
// error as a negative Linux errno; it turns them into its own and back. Three backends:
//   - host/posix/host_net.c: BSD sockets, for Linux and macOS; when the instance's egress reaches
//     nothing outside (--egress deny), the sockets of a host with no network instead
//     (host/common/offline_net.h; refactor/10-network.md, "No network on the host"), whose
//     handles are numbers no descriptor is;
//   - host/win32/host_net.c: Winsock;
//   - host/wasm/host_net.c: the WebAssembly host's, whose only way out is a Wisp relay's streams
//     (refactor/40-wisp.md), which its embedder opens (connect_relay), over the sockets of a host
//     with no network. Its handles are numbers of its own, its waits the scheduler's natives, and
//     what it lacks it refuses (-ENOPROTOOPT, -EOPNOTSUPP), as a host without an option does.
// The backend is chosen when the worker is linked: each defines kernel_host_net.
//
// A host's sockets differ from Linux's in what they report and when (a reset that a receive takes,
// a hangup only read interest shows). Where core makes up for it, the backend says so in `quirks`
// (KERNEL_NET_*), or supplies an optional primitive that only such a host has (NULL elsewhere).

#include "core/event/epoll.h"
#include "core/event/park.h"
#include "core/net/egress.h"
#include "core/net/socket_options.h"
#include "core/net/sockopt.h"
#include "core/task/clock.h"

#include <stddef.h>
#include <stdint.h>

// A host socket: a descriptor, a SOCKET, a relay's number. KERNEL_HOST_SOCKET_NONE is none.
typedef uintptr_t KernelHostSocket;
#define KERNEL_HOST_SOCKET_NONE ((KernelHostSocket)~(uintptr_t)0)

// Linux's numbers at this boundary.
enum {
    LINUX_AF_UNIX = 1, LINUX_AF_INET = 2, LINUX_AF_INET6 = 10,
    LINUX_STREAM = 1, LINUX_DGRAM = 2,
    LINUX_SOL_SOCKET = 1, LINUX_IP = 0, LINUX_TCP = 6, LINUX_IPV6 = 41,
    LINUX_SO_REUSEADDR = 2, LINUX_SO_TYPE = 3, LINUX_SO_ERROR = 4, LINUX_SO_BROADCAST = 6,
    LINUX_SO_SNDBUF = 7, LINUX_SO_RCVBUF = 8, LINUX_SO_KEEPALIVE = 9, LINUX_SO_REUSEPORT = 15,
    LINUX_SO_ACCEPTCONN = 30,
    LINUX_TCP_NODELAY = 1, LINUX_TCP_MAXSEG = 2, LINUX_TCP_CORK = 3, LINUX_TCP_NOTSENT_LOWAT = 25,
    LINUX_IPV6_V6ONLY = 26,
    LINUX_MSG_OOB = 1, LINUX_MSG_PEEK = 2,
    LINUX_SHUT_RDWR = 2,
};

// A socket address in Linux's layout, as the guest passes it (sockaddr_in, sockaddr_in6,
// sockaddr_un): the family in host order, the port and the addresses in network order.
typedef union KernelSockaddr {
    uint16_t family;
    struct {
        uint16_t family;
        uint8_t port[2];
        uint8_t address[4];
        uint8_t zero[8];
    } in;
    struct {
        uint16_t family;
        uint8_t port[2];
        uint32_t flowinfo;
        uint8_t address[16];
        uint32_t scope_id;
    } in6;
    struct {
        uint16_t family;
        char path[108];
    } un;
    uint8_t bytes[128];
    uint64_t align;
} KernelSockaddr;

enum { KERNEL_SOCKADDR_IN_SIZE = 16, KERNEL_SOCKADDR_IN6_SIZE = 28, KERNEL_SOCKADDR_UN_SIZE = 110 };
_Static_assert(sizeof(KernelSockaddr) == 128, "Linux sockaddr_storage");

static inline uint16_t kernel_sockaddr_port(const KernelSockaddr *address) {
    return (uint16_t)(address->in.port[0] << 8 | address->in.port[1]);
}

static inline void kernel_sockaddr_set_port(KernelSockaddr *address, uint16_t port) {
    address->in.port[0] = (uint8_t)(port >> 8);
    address->in.port[1] = (uint8_t)port;
}

// What the host's poll says besides GUEST_EVENT_*: the handle is not a socket (POLLNVAL).
enum { KERNEL_NET_POLL_NVAL = 0x020 };

// How a host's sockets behave otherwise than Linux's, where core makes up for it.
enum {
    // Poll reports a read hangup on its own (Linux's POLLRDHUP); otherwise core probes for a FIN.
    KERNEL_NET_POLL_RDHUP = 1u << 0,
    // A peer's reset is reported once, by the receive or SO_ERROR that takes it, and a receive's
    // 0 after one may hide it; core keeps the reset as Linux does (KERNEL_TCP_RESET_*). Darwin,
    // Winsock.
    KERNEL_NET_RESET_TAKEN = 1u << 1,
    // SO_ERROR does not report a reset at all: core probes the stream (stream_end). Winsock.
    KERNEL_NET_RESET_NOT_IN_ERROR = 1u << 2,
    // SO_ERROR reports a failed connect's error again after it was read. Some Winsock providers.
    KERNEL_NET_ERROR_STICKY = 1u << 3,
    // A send or a receive can take the socket's pending error (EPIPE in place of a reset; a UDP
    // ICMP error kept past a send): the description stays locked across the call. Darwin.
    KERNEL_NET_IO_TAKES_ERROR = 1u << 4,
    // A hangup, and a UDP socket's error, show only with read interest. Darwin.
    KERNEL_NET_HANGUP_NEEDS_READ = 1u << 5,
    // SO_REUSEADDR is Linux's (a port in TIME_WAIT may be bound again), not Winsock's (any port).
    KERNEL_NET_REUSEADDR_LINUX = 1u << 6,
    // A fork of the process copies its host sockets (POSIX): a description needs no handoff then.
    KERNEL_NET_FORK_COPIES = 1u << 7,
};

struct KernelHostWait;
struct KernelThreadBlocker;

typedef struct KernelHostNet {
    unsigned quirks;

    // A new socket of Linux family and type (LINUX_AF_INET, _INET6, _UNIX; LINUX_STREAM, _DGRAM),
    // configured: nonblocking, not inherited by child processes, no SIGPIPE; an AF_INET6 one is
    // dual-stack (IPV6_V6ONLY 0) as Linux's.
    int (*open)(unsigned family, unsigned type, KernelHostSocket *out);
    // Configures a socket the host made otherwise (accepted, fetched from the broker) as open does.
    int (*configure)(KernelHostSocket socket);
    void (*close)(KernelHostSocket socket);
    // Two connected stream sockets, configured.
    int (*pair)(KernelHostSocket out[2]);
    // Optional: makes `target` the socket `fresh` is (POSIX dup2: the guest's handle stays the
    // same), configured; `fresh` stays open. NULL: a host whose handles cannot be moved.
    int (*move)(KernelHostSocket fresh, KernelHostSocket target);

    int (*bind)(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size);
    // 0, -EINPROGRESS (the connection goes on), -EALREADY (one goes on already), or the error.
    int (*connect)(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size);
    // Optional: connects a stream socket through the relay `proxy` (KERNEL_PROXY_WISP) to
    // `destination`, an address or a name, which the relay resolves: the host opens a stream of
    // the relay's to it, and the socket is that stream from then on (send, receive, poll and the
    // rest as for a connection). As connect: 0, -EINPROGRESS (the socket is writable once the
    // relay made the connection, SO_ERROR then saying how it went), or the error. NULL: a host
    // without relay streams (the egress setting is refused there, RunHost.relay_egress).
    int (*connect_relay)(KernelHostSocket socket, const KernelEgressProxy *proxy, const KernelNetEndpoint *destination);
    // Undoes a datagram socket's connect (AF_UNSPEC).
    int (*disconnect)(KernelHostSocket socket);
    int (*listen)(KernelHostSocket socket, int backlog);
    // A connection, not configured yet, and its peer's address (if `peer`).
    int (*accept)(KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out);
    // The socket's own address, or its peer's (`peer`). A UDP socket not bound yet has the wildcard
    // of its family and port 0, as Linux's.
    int (*name)(KernelHostSocket socket, int peer, unsigned family, KernelSockaddr *out, uint32_t *size);
    int (*shutdown)(KernelHostSocket socket, int how); // Linux's SHUT_*

    // Sends: LINUX_MSG_OOB, never a signal; `to` NULL for the connected peer. The count or an error.
    int64_t (*send)(KernelHostSocket socket, const void *data, size_t size, unsigned flags, const KernelSockaddr *to,
                    uint32_t to_size);
    // Receives: LINUX_MSG_PEEK, LINUX_MSG_OOB (none waiting is EINVAL, as Linux's). The sender
    // (if `from`) and, when `timestamp` is not NULL and the socket has them on, the arrival time on
    // the realtime clock (nsec stays -1 without one).
    int64_t (*receive)(KernelHostSocket socket, void *data, size_t size, unsigned flags, KernelSockaddr *from,
                       uint32_t *from_size, KernelTimespec *timestamp);

    // An integer option by Linux's level and number (LINUX_SOL_*, LINUX_SO_*, LINUX_TCP_*,
    // LINUX_IPV6_*), in Linux's units: SO_SNDBUF and SO_RCVBUF read back what was asked for, not
    // twice that. -ENOPROTOOPT for one the host does not have.
    int (*get_option)(KernelHostSocket socket, int level, int name, int *value);
    int (*set_option)(KernelHostSocket socket, int level, int name, int value);
    // An option core/net/sockopt.c keeps that the host socket follows too. 0 when the host has none.
    int (*apply)(KernelHostSocket socket, const KernelSockApply *apply);
    // SO_ERROR, taken: 0, or a positive Linux errno; a negative one when it cannot be read.
    int (*take_error)(KernelHostSocket socket);
    // Optional: Linux's struct tcp_info, a Linux host's own (at most *size bytes; *size set).
    int (*tcp_info)(KernelHostSocket socket, void *info, uint32_t *size);
    // A socket the host had before (inherited): its Linux family, type and SO_LINGER.
    int (*describe)(KernelHostSocket socket, unsigned *family, unsigned *type, KernelSocketLinger *linger);

    // Readiness now: GUEST_EVENT_IN, _OUT, _ERR, _HUP, _RDHUP (with KERNEL_NET_POLL_RDHUP) and
    // KERNEL_NET_POLL_NVAL, for `events` (GUEST_EVENT_*). Negative: the poll failed.
    int64_t (*poll)(KernelHostSocket socket, uint32_t events);
    // The wait of a parked call (KernelParkNativeWait, core/event/park.h): until one of `count`
    // sockets is ready for its events (waits[i].resource.handle is the host socket,
    // waits[i].events GUEST_EVENT_*), `blocker` is signalled, the thread can take a signal, or the
    // monotonic `deadline_ns` (< 0: none). Also what a wait out of the park window sleeps in.
    KernelParkNativeWait wait;

    // Queue facts. Bytes a stream holds (FIONREAD); the payload of the first datagram, 0 when none.
    int64_t (*stream_queued)(KernelHostSocket socket);
    int64_t (*datagram_queued)(KernelHostSocket socket);
    // Whether the peer's FIN came, from the connection's state (0 where the host cannot say).
    int (*stream_fin)(KernelHostSocket socket);
    int (*stream_received_fin)(KernelHostSocket socket);
    // A nonblocking probe that consumes nothing: 1 for the peer's FIN, -ECONNRESET for a reset, 0
    // otherwise (KERNEL_NET_RESET_TAKEN).
    int (*stream_end)(KernelHostSocket socket);
    // Optional, Darwin: the error behind a hangup poll reports alone (0: none), and whether the
    // connection is in CLOSE_WAIT.
    int (*stream_hangup_error)(KernelHostSocket socket);
    int (*stream_close_wait)(KernelHostSocket socket);
    // Optional, Darwin: corrects a UDP socket's readiness `*ready` (read readiness without a
    // datagram) and takes its error when `take_error`; returns that error (positive), or 0. And
    // whether a datagram, or an empty one, is queued.
    int (*udp_poll)(KernelHostSocket socket, uint32_t *ready, int take_error);
    int (*udp_has_input)(KernelHostSocket socket);
    // The receive capacity the host grants a stream (what SO_RCVBUF asked for, as Linux reads it
    // halved), 0 when unknown.
    int (*receive_capacity)(KernelHostSocket socket);
    int (*set_linger)(KernelHostSocket socket, KernelSocketLinger linger);
    // Sets a UDP socket's receive queue for the guest's SO_RCVBUF `requested`, whose Linux budget
    // is *budget; a host that reports its own effective budget sets *budget.
    int (*set_udp_receive_buffer)(KernelHostSocket socket, int requested, int *budget);
    // -ENOPROTOOPT where the host has no arrival times for this transport.
    int (*set_receive_timestamp)(KernelHostSocket socket, int enabled, int datagram);
} KernelHostNet;

// The backend this worker is linked with.
extern const KernelHostNet kernel_host_net;

#endif

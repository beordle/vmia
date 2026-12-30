#ifndef ELF_RUNTIME_CORE_NET_SOCKET_STATE_H
#define ELF_RUNTIME_CORE_NET_SOCKET_STATE_H

#include "core/net/identity.h"
#include "core/net/accounting.h"
#include "core/net/xtables.h"
#include "core/net/sockopt.h"
#include "core/net/socket_options.h"
#include "core/instance/instance_limits.h"
#include "core/instance/slot_pool.h"
#include "core/event/wake.h"
#include "core/task/clock.h"

typedef struct {
    uint32_t id;       // name in the instance's loopback table, 0 for none
    uint8_t options;   // KERNEL_LOOPBACK_REUSEADDR | _REUSEPORT | _V6ONLY
    uint8_t published;
    uint8_t bound;
    uint8_t connected;
    uint8_t host_peers;
    uint8_t explicit_bind;
    uint8_t bound_flags; // options when this guest name was reserved
    // What bind(2) asked for, which a UDP disconnect keeps (Linux's SOCK_BINDADDR_LOCK and
    // SOCK_BINDPORT_LOCK): KERNEL_INET_BIND_ADDRESS, _PORT.
    uint8_t bind_locks;
    // A UDP socket that a disconnect took its port from: unbound, `local` its address with port 0.
    uint8_t unhashed;
    KernelNetSockaddr local, peer, host;
} KernelInetNames;

enum { KERNEL_INET_BIND_ADDRESS = 1, KERNEL_INET_BIND_PORT = 2 };

typedef struct {
    KernelNetSockaddr server, asked;
    uint8_t used;
} KernelDnsStandIn;

#ifndef HOST_UDP_DNS_SLOTS
#define HOST_UDP_DNS_SLOTS 64
#endif
#ifndef HOST_DNS_MESSAGE_MAX
#define HOST_DNS_MESSAGE_MAX 65535
#endif
enum { KERNEL_UDP_DNS_ALIASES = 4, KERNEL_UDP_DNS_SLOTS = HOST_UDP_DNS_SLOTS, KERNEL_DNS_MESSAGE_MAX = HOST_DNS_MESSAGE_MAX };
enum { KERNEL_TCP_PEER_FIN = 1, KERNEL_TCP_RESET_REPORTED = 2, KERNEL_TCP_RESET_PENDING = 4 };
enum { KERNEL_UDP_SHUT_READ = 1, KERNEL_UDP_SHUT_WRITE = 2 };

// A TCP connection the broker makes through the proxy for the description (core/net/dialer.h,
// refactor/10-network.md, "Who makes a proxied connection"): Linux's sk_state and sk_err for it.
// The holder that connects starts an attempt (a new serial, PENDING) and asks the broker; the
// broker ends it (kernel_socket_dial_publish): READY, the connection waiting at the broker as the
// description's data socket, which each holder takes in place of its host socket; or FAILED with
// `error`, which the guest learns once.
enum {
    KERNEL_SOCKET_DIAL_NONE,
    KERNEL_SOCKET_DIAL_PENDING,
    KERNEL_SOCKET_DIAL_READY,
    KERNEL_SOCKET_DIAL_FAILED,
};

typedef struct {
    _Atomic uint32_t serial; // the attempt's
    _Atomic uint8_t state;   // KERNEL_SOCKET_DIAL_*
    _Atomic int32_t error;   // FAILED: a positive Linux errno, 0 once the guest learned it
    KernelNetSockaddr relay; // READY, a UDP association's: where the datagrams go
    // READY, where the broker keeps the connection as a hold (KERNEL_BROKER_HOLD; macOS) rather
    // than as the description's socket (KERNEL_BROKER_FETCH_SOCKET): its id, which the holders
    // fetch and the last of them releases. 0 otherwise.
    _Atomic int64_t hold;
} KernelSocketDial;

typedef struct {
    KernelInetNames net;
    KernelSocketAccount account;
    _Atomic uint32_t bound_if, group;
    uint64_t inode;
    unsigned family, type; // immutable after the description is published
    KernelSocketPeer routed_peer;
    _Atomic int listening; // the readiness relay can sample a shared socket as it starts listening
    int connecting; // connect has not returned success for a pending stream connection
    int connected_stream; // the transport is established or has been accepted
    int reuseport, sndbuf, rcvbuf, v6only;
    uint32_t tcp_initial_send, tcp_initial_receive; // sampled at socket(), before first bind or listen
    int32_t tcp_maxseg; // TCP_MAXSEG asked for; 0: none
    uint32_t tcp_notsent_lowat; // TCP_NOTSENT_LOWAT asked for; 0: unset
    KernelSocketLinger linger;
    _Atomic int32_t receive_low_water; // readiness readers need no description lock
    int passcred, reported_error;
    int pending_error; // guest errno deferred by a receive batch or a datagram queue query
    // Both fields are zero for an unbounded wait. A negative second means no wait.
    KernelTimeval receive_timeout, send_timeout;
    KernelInetOptions options; // core/net/sockopt.h: the internet options the host socket cannot keep
    int32_t association_owner; // process performing UDP ASSOCIATE while the lock is dropped
    _Atomic uint32_t association_ready;
    uint8_t pin_attempted, data_pinned;
    // A TCP socket on the instance's loopback: the transport endpoint its bytes move on
    // (core/net/transport.h, refactor/38-loopback.md), held by this description; 0 for a host one.
    // A UDP socket with a name: its receive queue (core/net/inet_local_udp.c).
    _Atomic uint32_t lo;
    // A published port's listener: `lo` is its endpoint, which takes the instance's connections,
    // and its host socket takes the host's (kernel_listener_queued).
    uint8_t dual_listener;
    _Atomic uint8_t tcp_close; // peer FIN and deferred or consumed reset, visible to the readiness relay
    _Atomic uint8_t udp_shutdown; // guest direction bits, visible to the readiness relay
    uint8_t udp_native_connected; // a native UDP association can exist with a peer port of zero
    uint8_t receive_inq;
    uint8_t receive_timestamp;
    uint8_t packet_stamp_valid;
    _Atomic int udp_error; // asynchronous error owned by the open description once observed
    KernelTimespec packet_stamp;
    KernelSocketPeer relay;
    // What a waiter of another process is woken by: a datagram's reply, shutdown or asynchronous
    // error; a dial's end.
    KernelWakePoint changed;
    KernelSocketDial dial;
    KernelDnsStandIn dns_aliases[KERNEL_UDP_DNS_ALIASES];
} KernelSocketState;

typedef struct {
    _Atomic uint64_t destination; // packed description ID, published last and cleared on dequeue
    KernelSocketPeer sender; // the guest source as it was admitted, independent of its socket
    uint64_t sequence;
    KernelTimespec arrival;
    uint32_t size;
} KernelUdpDatagram;

typedef struct {
    KernelObjectId description;
    KernelNetSockaddr peer;
    uint32_t receive_limit;
    uint8_t connected;
    uint8_t input_published;
} KernelUdpIngress;

// Receive queues use the instance lock and the destination's description generation. The rest
// of each socket's state uses its description lock. Publication and reuse of a description
// synchronize with the queue lock, so a sender needs no second description lock or reference.
typedef struct {
    KernelNetAccounting accounting;
    KernelXtState xt;
    _Atomic uint32_t udp_lock;
    uint64_t udp_sequence;
    uint16_t dns_used;
    KERNEL_SLOT_POOL_STORAGE(pool, KERNEL_INET_SOCKETS);
    KernelSocketState records[KERNEL_INET_SOCKETS];
    KernelUdpIngress ingress[KERNEL_INET_SOCKETS];
    // The DNS stand-in's replies; other datagrams queue on the transport (core/net/inet_local_udp.c).
    KernelUdpDatagram dns[KERNEL_UDP_DNS_SLOTS];
    uint8_t dns_data[KERNEL_UDP_DNS_SLOTS][KERNEL_DNS_MESSAGE_MAX];
} KernelSharedSockets;

// What sock_diag (core/net/sock_diag.c) reports of an internet socket: Linux's sk_family, the
// transport (6 TCP, 17 UDP), sk_state (TCP_ESTABLISHED 1, TCP_SYN_SENT 2, TCP_CLOSE 7,
// TCP_CLOSE_WAIT 8, TCP_LISTEN 10), sk_shutdown, its names, owner, bound device, mark and inode.
typedef struct KernelSocketDiag {
    uint8_t family, protocol, state, shutdown, v6only, userlocks;
    KernelNetSockaddr local, peer;
    uint32_t uid, ifindex, mark, rqueue, wqueue;
    uint64_t inode;
} KernelSocketDiag;

struct Instance;
// From the socket's state, and its endpoint's on the instance's transport: 0, or -ENOENT for a socket Linux's tables do not hold (a TCP
// socket that neither listens nor connects, a UDP socket without a port, unless `has_port`).
int kernel_socket_state_diag(struct Instance *instance, const KernelSocketState *state, int has_port,
                             KernelSocketDiag *out);
// Every published socket of the instance (one whose state is in its table) that some process
// still holds, in turn: `visit` returns nonzero to stop.
void kernel_socket_state_each(struct Instance *instance,
                              int (*visit)(void *context, struct Instance *instance, const KernelSocketState *state),
                              void *context);
KernelSocketState *kernel_socket_state_init(struct Instance *instance, KernelObjectId id,
                                            const KernelSocketState *initial);
KernelSocketState *kernel_socket_state_of(struct Instance *instance, KernelObjectId id);
// What a snapshot keeps of a TCP socket's state, both ways (core/snapshot/record_walk.h): its names in
// the guest's terms, its options and what its calls left to say. What belongs to the instance it is in
// (its name's id, its endpoint, its host addresses, its egress) is made again. *named: it has a name
// of its own in the loopback table (an accepted connection has its listener's).
struct SnapshotWalk;
void kernel_socket_state_walk(KernelSocketState *state, uint8_t *named, struct SnapshotWalk *walk);
void kernel_udp_ingress_set(struct Instance *instance, KernelObjectId id, KernelNetSockaddr peer, int connected,
                            size_t receive_limit);
int kernel_udp_loopback_enqueue(struct Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                                const void *bytes, size_t size, KernelTimespec arrival);
int kernel_udp_dns_enqueue(struct Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                           const void *bytes, size_t size, KernelTimespec arrival);
// Returns the original packet size, or -EAGAIN. Peek and a size query keep the packet queued.
int64_t kernel_udp_read(struct Instance *instance, KernelObjectId id, KernelSocketPeer *sender,
                        void *bytes, size_t capacity, int peek, KernelTimespec *arrival);
int kernel_udp_pending(struct Instance *instance, KernelObjectId id);
void kernel_udp_reap(struct Instance *instance);
// Reap a single dead socket state slot in O(1) when its open description closes.
void kernel_socket_state_reap_one(struct Instance *instance, KernelObjectId id);

// A published port's listener has two sources (refactor/38-loopback.md, section 6): its host socket,
// which the readiness relay watches, and its endpoint of the instance's transport. A connection of
// the instance queued on the endpoint makes it readable as a datagram does a UDP socket
// (kernel_host_ready_input, and its `changed` wake point); an accept that emptied the queue
// (`endpoint` no longer readable) takes that back.
void kernel_listener_queued(struct Instance *instance, KernelObjectId listener);
void kernel_listener_drained(struct Instance *instance, KernelObjectId listener, uint32_t endpoint);

// The broker ends a dial (core/net/dialer.h): its result goes to the description's state, unless
// the description or the attempt is not that one any more, and its waiters are woken.
struct KernelDialEnd;
// 1 when it went to the description; 0 when the attempt is over (what it made is nobody's).
int kernel_socket_dial_publish(struct Instance *instance, const struct KernelDialEnd *end);

#endif

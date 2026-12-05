#ifndef ELF_RUNTIME_CORE_NET_SOCKET_STATE_H
#define ELF_RUNTIME_CORE_NET_SOCKET_STATE_H

#include "core/net/identity.h"
#include "core/net/socket_options.h"
#include "core/instance/instance_limits.h"
#include "core/event/wake.h"
#include "core/task/clock.h"

typedef struct {
    uint32_t id;       // name in the instance's loopback table, 0 for none
    uint8_t options;   // KERNEL_LOOPBACK_REUSEADDR | _REUSEPORT | _V6ONLY
    uint8_t published;
    uint8_t bound;
    uint8_t connected;
    uint8_t host_peers;
    KernelNetSockaddr local, peer, host;
} KernelInetNames;

// A guest peer reached through egress. It can differ from the native socket's peer.
typedef struct {
    KernelNetSockaddr address;
    uint32_t flow, scope;
    uint8_t family; // guest AF_INET or AF_INET6, 0 while disconnected
    uint8_t direct; // a datagram's native socket is connected to this peer
} KernelSocketPeer;

typedef struct {
    KernelNetSockaddr server, asked;
    uint8_t used;
} KernelDnsStandIn;

enum { KERNEL_UDP_DNS_ALIASES = 4, KERNEL_UDP_DNS_SLOTS = 64, KERNEL_DNS_MESSAGE_MAX = 65535 };
enum { KERNEL_TCP_PEER_FIN = 1, KERNEL_TCP_RESET_REPORTED = 2, KERNEL_TCP_RESET_PENDING = 4 };

typedef struct {
    KernelInetNames net;
    uint64_t inode;
    unsigned family, type; // immutable after the description is published
    KernelSocketPeer routed_peer;
    int listening, connecting, connected_stream;
    int reuseport, sndbuf, rcvbuf, v6only;
    KernelSocketLinger linger;
    _Atomic int32_t receive_low_water; // readiness readers need no description lock
    int passcred, reported_error;
    int pending_error; // guest errno deferred by a partially successful receive batch
    // Both fields are zero for an unbounded wait. A negative second means no wait.
    KernelTimeval receive_timeout, send_timeout;
    int32_t association_owner; // process performing UDP ASSOCIATE while the lock is dropped
    _Atomic uint32_t association_ready;
    uint8_t pin_attempted, data_pinned;
    _Atomic uint8_t tcp_close; // peer FIN and deferred or consumed reset, visible to the readiness relay
    uint8_t receive_inq;
    uint8_t receive_timestamp;
    uint8_t packet_stamp_valid;
    KernelTimespec packet_stamp;
    KernelSocketPeer relay;
    KernelWakePoint dns_changed;
    KernelDnsStandIn dns_aliases[KERNEL_UDP_DNS_ALIASES];
} KernelSocketState;

// Indexed by the open description's object ID. The hold keeps the slot live, and the
// description's lock protects the state. A new description initializes the whole slot.
typedef struct {
    _Atomic uint32_t dns_lock;
    uint64_t dns_sequence;
    KernelSocketState records[KERNEL_OBJECTS];
    struct {
        KernelObjectId description; // generation tags each committed answer
        KernelSocketPeer sender;
        uint64_t sequence;
        KernelTimespec arrival;
        uint32_t size;
        uint8_t bytes[KERNEL_DNS_MESSAGE_MAX];
    } dns[KERNEL_UDP_DNS_SLOTS];
} KernelSharedSockets;

struct Instance;
// These run under the socket description's lock, in enqueue order. A read returns the original
// datagram length so callers retain MSG_TRUNC semantics, or -EAGAIN when the queue is empty.
int kernel_udp_dns_enqueue(struct Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                           const void *bytes, size_t size, KernelTimespec arrival);
int64_t kernel_udp_dns_read(struct Instance *instance, KernelObjectId id, KernelSocketPeer *sender,
                            void *bytes, size_t capacity, int peek, KernelTimespec *arrival);
int kernel_udp_dns_pending(struct Instance *instance, KernelObjectId id);
void kernel_udp_dns_reap(struct Instance *instance);

#endif

#ifndef ELF_RUNTIME_HOST_COMMON_OFFLINE_NET_H
#define ELF_RUNTIME_HOST_COMMON_OFFLINE_NET_H

// The sockets of a host with no network: the primitives of core/net/host_net.h for a socket that
// never leaves the worker (refactor/10-network.md, "No network on the host"). Two hosts use them:
//   - the WebAssembly host (host/wasm/host_net.c), which has no sockets of its own, for every
//     socket but a Wisp relay's streams, which it keeps on top of these;
//   - the POSIX host (host/posix/host_net.c) while the instance's egress reaches nothing outside
//     (--egress deny, kernel_egress_reaches_outside), when the worker's sandbox forbids host
//     sockets (refactor/45-sandbox.md): its sockets are these then, not descriptors.
//
// Nothing goes through them: a connection or a datagram to another address is -ENETUNREACH, and
// bind to one is -EADDRNOTAVAIL, as on a machine whose only interface is loopback. A socket binds
// to loopback or the wildcard and listens there, but nothing connects to it through the host (a
// connection to loopback is -ECONNREFUSED): the guest's loopback is core's own, in memory
// (core/net/loopback.h), and core takes a socket there before it asks the host. Each socket keeps
// its options, which read back as they were set.
//
// A table's sockets are numbers from its `base` on: the WebAssembly host's from 0 (a number also
// names a relayed stream to the embedder), the POSIX host's from HOST_OFFLINE_NET_POSIX_BASE, which
// no descriptor is (host_offline_net_owns tells them apart). Allocation is safe across threads;
// what is done to one socket core serializes, as for any host socket. A table is the host
// process's, as its descriptors are: a fork copies it, so a child's sockets are copies, as its
// descriptors would be.

#include "core/net/host_net.h"

#include <stddef.h>
#include <stdint.h>

enum { HOST_OFFLINE_SOCKETS = 1024, HOST_OFFLINE_OPTIONS = 16 };

// The POSIX host's first number: a value whose low 32 bits read as a negative int, so that a
// descriptor's cast of it is never a descriptor (poll(2) skips it, any other call fails EBADF).
#define HOST_OFFLINE_NET_POSIX_BASE ((KernelHostSocket)0x80000000u)

typedef struct HostOfflineSocket {
    int used;
    unsigned family, type;
    struct { int level, name, value; } options[HOST_OFFLINE_OPTIONS];
    unsigned option_count;
    int bound, listening;
    KernelSockaddr address; // what it is bound to
} HostOfflineSocket;

typedef struct HostOfflineNet {
    KernelHostSocket base;
    HostOfflineSocket sockets[HOST_OFFLINE_SOCKETS];
} HostOfflineNet;

// Whether `socket` is a number of the table's, open or not.
static inline int host_offline_net_owns(const HostOfflineNet *net, KernelHostSocket socket) {
    return socket >= net->base && socket - net->base < HOST_OFFLINE_SOCKETS;
}

// Its index in the table, for a host's own state beside it (host_offline_net_owns first).
static inline size_t host_offline_net_index(const HostOfflineNet *net, KernelHostSocket socket) {
    return (size_t)(socket - net->base);
}

// The open socket `socket` names, or NULL.
HostOfflineSocket *host_offline_net_socket(HostOfflineNet *net, KernelHostSocket socket);

// Whether `address` (of `size` bytes) is loopback (127.0.0.0/8, ::1, ::ffff:127.0.0.0/104) or,
// with `any`, also the wildcard of its family.
int host_offline_net_local(const KernelSockaddr *address, uint32_t size, int any);

// KernelHostNet's primitives, as host_net.h says, on the table's sockets; a number that names no
// open socket is -EBADF (poll: KERNEL_NET_POLL_NVAL). A host's backend calls them for the numbers
// it owns.
int host_offline_net_open(HostOfflineNet *net, unsigned family, unsigned type, KernelHostSocket *out);
int host_offline_net_configure(HostOfflineNet *net, KernelHostSocket socket);
void host_offline_net_close(HostOfflineNet *net, KernelHostSocket socket);
int host_offline_net_bind(HostOfflineNet *net, KernelHostSocket socket, const KernelSockaddr *address, uint32_t size);
int host_offline_net_connect(HostOfflineNet *net, KernelHostSocket socket, const KernelSockaddr *address,
                             uint32_t size);
int host_offline_net_disconnect(HostOfflineNet *net, KernelHostSocket socket);
int host_offline_net_listen(HostOfflineNet *net, KernelHostSocket socket, int backlog);
int host_offline_net_accept(HostOfflineNet *net, KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size,
                            KernelHostSocket *out);
int host_offline_net_name(HostOfflineNet *net, KernelHostSocket socket, int peer, unsigned family,
                          KernelSockaddr *out, uint32_t *size);
int host_offline_net_shutdown(HostOfflineNet *net, KernelHostSocket socket, int how);
int64_t host_offline_net_send(HostOfflineNet *net, KernelHostSocket socket, const void *data, size_t size,
                              unsigned flags, const KernelSockaddr *to, uint32_t to_size);
int64_t host_offline_net_receive(HostOfflineNet *net, KernelHostSocket socket, void *data, size_t size,
                                 unsigned flags, KernelSockaddr *from, uint32_t *from_size, KernelTimespec *timestamp);
int host_offline_net_get_option(HostOfflineNet *net, KernelHostSocket socket, int level, int name, int *value);
int host_offline_net_set_option(HostOfflineNet *net, KernelHostSocket socket, int level, int name, int value);
int host_offline_net_apply(HostOfflineNet *net, KernelHostSocket socket, const KernelSockApply *apply);
int host_offline_net_take_error(HostOfflineNet *net, KernelHostSocket socket);
int host_offline_net_describe(HostOfflineNet *net, KernelHostSocket socket, unsigned *family, unsigned *type,
                              KernelSocketLinger *linger);
// Nothing ever arrives, and a listener has no connection waiting; any other socket may be written
// to (and fails then), as Linux's.
int64_t host_offline_net_poll(HostOfflineNet *net, KernelHostSocket socket, uint32_t events);
int64_t host_offline_net_stream_queued(HostOfflineNet *net, KernelHostSocket socket);
int64_t host_offline_net_datagram_queued(HostOfflineNet *net, KernelHostSocket socket);
int host_offline_net_set_linger(HostOfflineNet *net, KernelHostSocket socket, KernelSocketLinger linger);
int host_offline_net_set_udp_receive_buffer(HostOfflineNet *net, KernelHostSocket socket, int requested, int *budget);

#endif

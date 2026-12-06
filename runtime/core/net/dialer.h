#ifndef ELF_RUNTIME_CORE_NET_DIALER_H
#define ELF_RUNTIME_CORE_NET_DIALER_H

// The connections the instance's broker makes through the proxy for open socket descriptions
// (refactor/10-network.md, "Who makes a proxied connection: the broker"). A TCP connection is the
// description's, as Linux's struct sock holds it: a holder hands the descriptor on in any state,
// and the connection is made whether or not any guest call waits for it. The broker, the one host
// process of the instance that is no guest process, makes it: it opens a host socket, connects it
// to the proxy of its own configuration, and runs the handshake (core/net/tunnel.h) as its host
// events come; done, it gives the connected socket to the description (KernelDialerHost.done).
// A UDP socket's association with a SOCKS5 server (UDP ASSOCIATE) is made the same way: its
// connection to the server is the description's control socket, and the relay it names is where
// the description's datagrams go.
//
// Pure: the host brings the socket calls and the waiting (its broker's event loop asks
// kernel_dialer_waits what to wait for, and calls kernel_dialer_step when one is ready).

#include "core/net/tunnel.h"
#include "core/types.h"

#include <stddef.h>
#include <stdint.h>

struct KernelDialEnd;

// What the host does. `context` is its own; each call returns 0 (or a count) or a negative Linux
// errno.
typedef struct {
    // A new nonblocking stream socket of guest family `family` (LINUX_AF_INET or LINUX_AF_INET6)
    // for a connection to `server`.
    int (*open)(void *context, unsigned family, uintptr_t *socket);
    // Starts the connection to `server`: 0 when it is made, -EINPROGRESS when it goes on.
    int (*connect)(void *context, uintptr_t socket, unsigned family, const KernelNetEndpoint *server);
    // Where a connection in progress is, without waiting: -EINPROGRESS while it goes on, then 0
    // when it is made or the negative errno it failed with (SO_ERROR).
    int (*error)(void *context, uintptr_t socket);
    // Sends or receives without waiting: a count (0 from recv: the peer ended), -EAGAIN, or an error.
    int64_t (*send)(void *context, uintptr_t socket, const void *bytes, size_t size);
    int64_t (*recv)(void *context, uintptr_t socket, void *bytes, size_t size);
    void (*close)(void *context, uintptr_t socket);
    // A dial ended (KernelDialEnd).
    void (*done)(void *context, const struct KernelDialEnd *end);
} KernelDialerHost;

// How a dial ended: made (error 0), and then `socket` is the host's to keep; or failed with the
// negative errno `error` (the dialer has closed the socket).
typedef struct KernelDialEnd {
    KernelObjectId description;
    uint32_t serial;
    uint8_t command; // KernelSocks5Command: CONNECT, or UDP_ASSOCIATE
    uintptr_t socket;
    int error;
    // UDP_ASSOCIATE: the relay, where the datagrams go (the server's BND.ADDR and BND.PORT; the
    // server's own address when it names none, as RFC 1928 servers do).
    KernelNetEndpoint relay;
    // Set by a host that keeps the connection as a hold (KernelSocketDial.hold): its id.
    int64_t hold;
} KernelDialEnd;

enum { KERNEL_DIALS = 256 }; // dials in progress at once; one more is refused (-EAGAIN)

typedef struct {
    KernelObjectId description;
    uint32_t serial;
    uint8_t command;
    uint8_t used;
    uint8_t connecting; // the connection to the proxy is not made yet
    uintptr_t socket;
    KernelTunnel tunnel;
} KernelDial;

typedef struct {
    const KernelDialerHost *host;
    void *context;
    // The broker's own configuration. NULL: it has no proxy (the launcher did not give it the
    // setting), and does not dial: kernel_dialer_start says -ENOSYS, and the member makes the
    // handshake itself.
    const KernelEgressProxy *proxy;
    KernelDial dials[KERNEL_DIALS];
} KernelDialer;

// What the host waits for (kernel_dialer_waits).
enum { KERNEL_DIAL_WAIT_IN = 1, KERNEL_DIAL_WAIT_OUT = 2 };
typedef struct {
    uintptr_t socket;
    unsigned events; // KERNEL_DIAL_WAIT_*
} KernelDialerWait;

void kernel_dialer_init(KernelDialer *dialer, const KernelDialerHost *host, void *context,
                        const KernelEgressProxy *proxy);

// Starts the dial of `description` (attempt `serial`) for `command` (KernelSocks5Command) to
// `destination`, on a socket of guest family `family`. A dial of the same description already in
// progress is given up first (a new connect after a failure). 0 when it started (its end comes by
// `done`, possibly before this returns), or a negative errno when it could not start (no `done`
// then): -ENOSYS when this broker does not dial, -ENETUNREACH for UDP through an HTTP proxy.
int kernel_dialer_start(KernelDialer *dialer, KernelObjectId description, uint32_t serial, unsigned command,
                        unsigned family, const KernelNetEndpoint *destination);

// The host sockets the dials in progress wait on, and for what. Returns how many (at most
// `capacity`).
size_t kernel_dialer_waits(const KernelDialer *dialer, KernelDialerWait *out, size_t capacity);

// Moves the dial on `socket` along as far as it goes without waiting (after the host saw it ready).
void kernel_dialer_step(KernelDialer *dialer, uintptr_t socket);

// Gives up the dial of `description` (no process holds it any more): its socket is closed, and no
// `done` comes.
void kernel_dialer_cancel(KernelDialer *dialer, KernelObjectId description);
// Gives up the dials of the descriptions that `live` says no process holds.
void kernel_dialer_reap(KernelDialer *dialer, int (*live)(void *context, KernelObjectId description), void *context);

// The end of a dial on the trace (ELFRUN_TRACE=net, core/net/egress_trace.c), as the broker
// published it or not.
void kernel_egress_trace_dial(const KernelDialEnd *end, int published);

// ---- The request (KERNEL_BROKER_DIAL, core/instance/broker.h) --------------------------------------

// What follows the KernelBrokerRequest, whose `handle` names the description
// (kernel_broker_socket_key) and `process` the requester. Little-endian, as it travels.
typedef struct {
    uint32_t serial;
    uint16_t family;  // LINUX_AF_INET or LINUX_AF_INET6
    uint16_t command; // KernelSocks5Command: CONNECT, or UDP_ASSOCIATE (`destination` unused)
    KernelNetEndpoint destination;
} KernelDialRequest;

// The message a member sends.
void kernel_dial_request(KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                         const KernelNetEndpoint *destination, int64_t requester, void *message, size_t *size);
// Reads a DIAL message of `size` bytes from `requester`: 1 with *description and *dial, 0 when it
// is another operation, or a negative errno for a malformed one.
int kernel_dial_request_parse(const void *message, size_t size, int64_t requester, KernelObjectId *description,
                              KernelDialRequest *dial);

#endif

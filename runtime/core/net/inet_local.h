#ifndef ELF_RUNTIME_CORE_NET_INET_LOCAL_H
#define ELF_RUNTIME_CORE_NET_INET_LOCAL_H

// TCP on the instance's loopback network (refactor/38-loopback.md): the connections between the
// instance's own sockets, as Linux's TCP shows them to its sockets, over the instance's local
// transport (core/net/transport.h: endpoints, queues, holds, the lock and the wakes). This is the
// instance's side: the state machine (listen, the queue of connections waiting for room and the
// accept queue, established, the half-closes, reset), the byte stream with its receive window and
// its urgent byte, readiness, and the options that are the connection's. Names are the loopback
// table's (core/net/loopback.h); the guest's side, with its memory, its waits and its signals, is
// core/net/inet_local_socket.c.
//
// Every operation returns 0, a count, or a negative Linux errno. -EAGAIN asks the caller to wait
// (or to fail, when it does not block) for the wake point *wait names: its own endpoint's, a
// listener's, or the transport's pool (KERNEL_TRANSPORT_POOL_REF).

#include "core/net/transport.h"

// KernelTransportInet.flags.
enum {
    KERNEL_INET_FIN_SENT = 1 << 0,     // it shut its sending side: its FIN follows its bytes
    KERNEL_INET_FIN_PENDING = 1 << 1,  // its peer's FIN came, behind bytes not yet in its window
    KERNEL_INET_FIN_RECEIVED = 1 << 2, // its peer's FIN came, and all before it (Linux's SOCK_DONE)
    KERNEL_INET_ACTIVE_CLOSE = 1 << 3, // its FIN went before its peer's: its name waits (TIME_WAIT)
    KERNEL_INET_RESET = 1 << 4,        // the connection was reset (an RST either way)
    KERNEL_INET_DONE = 1 << 5,         // closed (tcp_close): what is left only waits to go
    KERNEL_INET_FAILED = 1 << 6,       // its connect failed: the next connect says so
    KERNEL_INET_REPORTED = 1 << 7,     // connect said it is connected (EISCONN from then on)
    KERNEL_INET_NOSPACE = 1 << 8,      // a send found no room: POLL_OUT once there is
    KERNEL_INET_TIMESTAMP = 1 << 12,  // record receive timestamps
    KERNEL_INET_OOBINLINE = 1 << 9,    // SO_OOBINLINE
    KERNEL_INET_SNDBUF_LOCK = 1 << 10, // SO_SNDBUF was set: no autotuning
    KERNEL_INET_RCVBUF_LOCK = 1 << 11, // SO_RCVBUF was set
};

// KernelTransportInet.urgent: Linux's urg_data.
enum {
    KERNEL_INET_URGENT_NONE = 0,
    KERNEL_INET_URGENT_NOTYET, // its mark came, its byte is not in the window yet
    KERNEL_INET_URGENT_VALID,  // its byte waits to be read with MSG_OOB
    KERNEL_INET_URGENT_READ,   // read
};

// Linux's MSG_* that the stream acts on.
enum {
    KERNEL_INET_MSG_OOB = 0x1,
    KERNEL_INET_MSG_PEEK = 0x2,
    KERNEL_INET_MSG_TRUNC = 0x20,
    KERNEL_INET_MSG_DONTWAIT = 0x40, // a send that will not wait for the rest: its urgent mark is now
};

// The options a connection keeps (getsockopt and ioctl), for kernel_inet_local_get and _set.
typedef enum {
    KERNEL_INET_OPTION_ERROR,     // SO_ERROR: taken; set: a pending error (a receive batch's)
    KERNEL_INET_OPTION_ACCEPTCONN,
    KERNEL_INET_OPTION_SNDBUF,    // set: the value asked for; get: what Linux reports
    KERNEL_INET_OPTION_RCVBUF,
    KERNEL_INET_OPTION_SNDBUF_FORCE, // SO_SNDBUFFORCE, SO_RCVBUFFORCE: past the maximum
    KERNEL_INET_OPTION_RCVBUF_FORCE,
    KERNEL_INET_OPTION_TIMESTAMP,
    KERNEL_INET_OPTION_OOBINLINE,
    KERNEL_INET_OPTION_RCVLOWAT,
    KERNEL_INET_OPTION_MAXSEG,    // TCP_MAXSEG
    KERNEL_INET_OPTION_INQ,       // FIONREAD, SIOCINQ: EINVAL on a listener
    KERNEL_INET_OPTION_OUTQ,      // SIOCOUTQ: bytes its peer has not taken in yet
    KERNEL_INET_OPTION_ATMARK,    // SIOCATMARK
    KERNEL_INET_OPTION_STATE,     // Linux's TCP state (TCP_ESTABLISHED 1 .. TCP_CLOSING 11)
    KERNEL_INET_OPTION_BACKLOG,   // get: what listen(2) asked for, somaxconn at most
    KERNEL_INET_OPTION_LINGER,    // set: SO_LINGER's on (value) with 0 seconds, an abortive close
} KernelInetOption;

// What the transport keeps of an endpoint's buffers, as Linux has them: SO_SNDBUF and SO_RCVBUF
// read back twice what was asked for, between these.
enum {
    KERNEL_INET_SNDBUF_MIN = 4608,      // SOCK_MIN_SNDBUF
    KERNEL_INET_RCVBUF_MIN = 2304,      // SOCK_MIN_RCVBUF
    KERNEL_INET_BUFFER_MAX = 212992,    // net.core.wmem_max, rmem_max
    KERNEL_INET_SNDBUF_DEFAULT = 16384, // net.ipv4.tcp_wmem[1]
    KERNEL_INET_RCVBUF_DEFAULT = 131072, // net.ipv4.tcp_rmem[1]
    KERNEL_INET_MSS_DEFAULT = 536,      // TCP_MSS_DEFAULT: an unconnected socket's TCP_MAXSEG
    KERNEL_INET_MSS_LOOPBACK = 65483,   // the loopback's MTU less the headers and timestamps
};

// What SO_SNDBUF (`sending`) or SO_RCVBUF reads back after a set of `asked` bytes: twice it, at
// most twice net.core.wmem_max or rmem_max (but with SO_SNDBUFFORCE, SO_RCVBUFFORCE: `force`), at
// least the minimum.
uint32_t kernel_inet_buffer_size(int64_t asked, int force, int sending);

// A new TCP endpoint, held once by this process (kernel_transport_own moves it to its open file
// description), with the buffers, SO_OOBINLINE and TCP_MAXSEG `from` says (a socket's options
// before it has an endpoint: fields 0 for Linux's defaults).
typedef struct {
    uint32_t initial_send, initial_receive; // defaults captured before endpoint creation
    int32_t sndbuf, rcvbuf;  // what SO_SNDBUF and SO_RCVBUF read back; 0: not set
    int32_t receive_low_water;
    uint32_t maxseg;
    int timestamp;
    int oobinline;
    int abortive; // SO_LINGER on with 0 seconds
    GuestFileAsync async;
} KernelInetLocalOptions;
int kernel_inet_local_open(KernelTransport *view, const KernelInetLocalOptions *from, uint32_t *ref);

// listen(2): the endpoint takes connections, `backlog` of them waiting for accept (somaxconn at
// most); again on a listener, a new backlog, which may let connections waiting for room in.
int kernel_inet_local_listen(KernelTransport *view, uint32_t ref, int backlog);
// connect(2) to listener `listener`, the endpoint named `local` connecting to `peer`: 0 when the
// connection is made (the listener's accept queue takes it), -EINPROGRESS while it waits for room
// on it, -ECONNREFUSED when `listener` does not listen (the connect failed: as for an RST, the
// error stays for kernel_inet_local_connected, SO_ERROR or the next connect). -EALREADY while it
// waits; -EISCONN once connect said it is connected; after a connection that failed, its error
// once, then ECONNABORTED. With `listener` 0 it only answers for a socket that connected or tries
// to: 1 for one that has a connect to make.
// A listener reference no endpoint answers to: a connect to a name nothing listens at.
#define KERNEL_INET_NO_LISTENER UINT32_C(0xffff)
int kernel_inet_local_connect(KernelTransport *view, uint32_t ref, uint32_t listener, const KernelNetSockaddr *local,
                              const KernelNetSockaddr *peer, int nonblock);
// connect(2) with AF_UNSPEC: cancels a refused or active connection while preserving unread SO_ERROR.
int kernel_inet_local_disconnect(KernelTransport *view, uint32_t ref);
// What became of a connect that waits: 0 connected, -EAGAIN (*wait) still waiting, or its error.
int kernel_inet_local_connected(KernelTransport *view, uint32_t ref, uint32_t *wait);
// accept(2): the first connection on the accept queue, held once by this process, with its names
// (its own, and its peer's); -EAGAIN while there is none, -EINVAL when it does not listen.
int kernel_inet_local_accept(KernelTransport *view, uint32_t ref, uint32_t *accepted, KernelNetSockaddr *local,
                             KernelNetSockaddr *peer);
// shutdown(2), `how` SHUT_RD 0, SHUT_WR 1, SHUT_RDWR 2: as inet_shutdown and tcp_shutdown.
int kernel_inet_local_shutdown(KernelTransport *view, uint32_t ref, int how);

// send: as much of `total` as fits, and with MSG_OOB the last byte sent the urgent one. -EPIPE
// once its sending side is shut (the caller sends SIGPIPE), the connection's error once.
int64_t kernel_inet_local_send(KernelTransport *view, uint32_t ref, const KernelTransportIovec *vectors, size_t count,
                               size_t total, unsigned flags, uint32_t *wait);
// Where a receive is: bytes a peek looked at already (it goes on from there), and bytes the call
// took already in earlier tries (a call that took some stops at the urgent mark, at the end, at an
// error: 0, the error left for the next call).
typedef struct {
    uint32_t peeked;
    uint32_t copied;
    int64_t arrival_ns; // last segment copied
    int32_t inq;        // TCP_CM_INQ, including an arrived FIN
} KernelInetReading;
// receive: up to `total` bytes from where the reader is, stopping at the urgent mark; MSG_OOB the
// urgent byte; MSG_TRUNC discards. 0 at the end of the stream; -EAGAIN while there is nothing.
int64_t kernel_inet_local_receive(KernelTransport *view, uint32_t ref, const KernelTransportIovec *vectors,
                                  size_t count, size_t total, unsigned flags, KernelInetReading *reading);

// The last close of the endpoint's open file description (tcp_close): a FIN after its bytes, or an
// RST (SO_LINGER with 0 seconds, or bytes it left unread), and the description's hold goes. 1 when
// its name waits in TIME_WAIT (it closed first).
int kernel_inet_local_close(KernelTransport *view, uint32_t ref);

int kernel_inet_local_get(KernelTransport *view, uint32_t ref, KernelInetOption option, int64_t *value);
int kernel_inet_local_set(KernelTransport *view, uint32_t ref, KernelInetOption option, int64_t value);

// TCP_INFO: Linux's struct tcp_info, `size` bytes of it at most. Returns how many it wrote.
enum { KERNEL_INET_TCP_INFO_BYTES = 232 };
int kernel_inet_local_info(KernelTransport *view, uint32_t ref, void *out, size_t size);

// ---- Snapshots ------------------------------------------------------------------------------------

struct SnapshotWriter;
struct SnapshotReader;
// The endpoint in a snapshot: its state, the bytes its reader has not read, and, of a listener, the
// connections on its accept queue. 0 or the writer's error.
int kernel_inet_local_snapshot(KernelTransport *view, uint32_t ref, struct SnapshotWriter *out);
// Makes the endpoint a record is of again, held by open file description `owner`, and joins it to
// the endpoint it was with (its peer, its listener) as soon as both are here, whoever restores the
// other. Returns 0, or 1 when another member of the session made it: *owner is then the
// description that has it. -EINVAL for a damaged record, -ENOBUFS for a transport without room.
int kernel_inet_local_restore(KernelTransport *view, struct SnapshotReader *in, KernelObjectId *owner, uint32_t *ref);
// Every process of the snapshot is restored: a connection whose other end is not among them was
// reset, a connect whose listener is not, refused.
void kernel_inet_local_restored(KernelTransport *view);

// ---- UDP (core/net/inet_local_udp.c) --------------------------------------------------------------

// A UDP socket's receive queue on the instance's loopback: an endpoint held once by this process
// (kernel_transport_own moves it to its open file description), which datagrams of its own
// sockets go to (refactor/38-loopback.md, section 5).
int kernel_inet_udp_open(KernelTransport *view, uint32_t *ref);
// A datagram from `source` for it: 0 queued; -ENOBUFS dropped, as Linux drops it, for a receive
// buffer over `rcvbuf` (SO_RCVBUF as it reads back) or a transport without room; -ECONNREFUSED
// when the endpoint is gone.
int kernel_inet_udp_deliver(KernelTransport *view, uint32_t ref, uint32_t rcvbuf, const KernelSocketPeer *source,
                            const void *bytes, size_t size, KernelTimespec arrival);
// The first datagram: its size (what MSG_TRUNC reports), its first `capacity` bytes, its source and
// its arrival; it stays with `peek`. -EAGAIN when there is none.
int64_t kernel_inet_udp_take(KernelTransport *view, uint32_t ref, KernelSocketPeer *source, void *bytes,
                             size_t capacity, int peek, KernelTimespec *arrival);
// The size of the first datagram (FIONREAD), or -EAGAIN.
int64_t kernel_inet_udp_first(KernelTransport *view, uint32_t ref);
// What a datagram of `size` bytes costs its receiver's buffer: Linux's truesize on the loopback.
uint32_t kernel_inet_udp_truesize(size_t size);
// Its readiness, the lock held.
uint32_t kernel_inet_udp_ready(const KernelTransportEndpoint *self);

#endif

#ifndef ELF_RUNTIME_CORE_NET_UNIX_H
#define ELF_RUNTIME_CORE_NET_UNIX_H

// AF_UNIX sockets in the instance's shared memory (refactor/14-unix-sockets.md): names, listeners,
// credentials and the files in flight, for all the processes of the instance, over the instance's
// local transport (core/net/transport.h: endpoints, queues, holds, the lock and the wakes). This is
// the instance's side; core/net/unix_socket.c is the guest's (descriptors, guest memory, control
// messages, blocking).
//
// Every operation returns 0, a count, or a negative Linux errno. -EAGAIN asks the caller to wait
// (or to fail, when it does not block) for the wake point the operation names.

#include "core/net/transport.h"

// AF_UNIX's names for the transport's records.
typedef KernelTransport KernelUnix;
typedef KernelTransportIovec KernelUnixIovec;
typedef KernelTransportArea KernelUnixArea;
typedef KernelTransportData KernelUnixData;
typedef KernelTransportEndpoint KernelUnixEndpoint;
typedef KernelTransportMessage KernelUnixMessage;
typedef KernelTransportHold KernelUnixHold;

typedef struct {
    KernelUnixCredentials sender; // actual caller, including the user charged for files in flight
    const KernelUnixCredentials *claimed; // validated explicit SCM_CREDENTIALS, or NULL
} KernelUnixSendIdentity;

// Formats zeroed memory (zeroed is already empty but for its magic; core/instance/instance.h, "Zeroed is
// empty"), and checks another's.
static inline void kernel_unix_format(KernelUnixArea *area) { kernel_transport_format(area); }
static inline int kernel_unix_check(const KernelUnixArea *area) { return kernel_transport_check(area); }
static inline void kernel_unix_attach(KernelUnix *unix_view, KernelUnixArea *area, KernelUnixData *data,
                                      KernelProcessTable *table, KernelWake *wake) {
    kernel_transport_attach(unix_view, area, data, table, wake);
}

// Who the calling thread is (refactor/15-credentials.md): the one place that knows. Its guest pid,
// and its effective ids (`SO_PEERCRED`, captured at socketpair, listen and connect) or, with
// `real`, its real ids (what a message carries as SCM_CREDENTIALS, as Linux's scm_send stamps).
void kernel_unix_credentials(KernelUnixCredentials *out, int real);
// Whether the caller may send `given` as its SCM_CREDENTIALS: its own pid (or CAP_SYS_ADMIN), one
// of its real, effective or saved uids (or CAP_SETUID) and gids (or CAP_SETGID). 0 or -EPERM.
int kernel_unix_credentials_allowed(const KernelUnixCredentials *given);

// A new endpoint of `type`, held once by this process. ENFILE when the table is full.
int kernel_unix_open(KernelUnix *unix_view, unsigned type, uint32_t *ref);
// Two connected endpoints, each with the caller's credentials as its peer's.
int kernel_unix_pair(KernelUnix *unix_view, unsigned type, const KernelUnixCredentials *credentials,
                     uint32_t refs[2]);
// One more open file description of `ref` in process `pid` (fork: the child's, before it runs),
// and one fewer: the last one closes the endpoint unless files in flight still name it.
static inline int kernel_unix_hold(KernelUnix *unix_view, uint32_t ref, int32_t pid) {
    return kernel_transport_hold(unix_view, ref, pid);
}
static inline void kernel_unix_drop(KernelUnix *unix_view, uint32_t ref, int32_t pid) {
    kernel_transport_drop(unix_view, ref, pid);
}
// Whether process `pid` holds `ref`.
static inline int kernel_unix_held(KernelUnix *unix_view, uint32_t ref, int32_t pid) {
    return kernel_transport_held(unix_view, ref, pid);
}
// Its wake point, for as long as the caller holds it; NULL for a stale reference.
static inline KernelWakePoint *kernel_unix_point(KernelUnix *unix_view, uint32_t ref) {
    return kernel_transport_point(unix_view, ref);
}
static inline unsigned kernel_unix_type(KernelUnix *unix_view, uint32_t ref) {
    return kernel_transport_type(unix_view, ref);
}
static inline KernelObjectId kernel_unix_description_id(uint32_t ref) {
    return (KernelObjectId){.index = ref & 0xffffu, .generation = ref >> 16};
}
static inline int kernel_unix_description_live(KernelUnix *view, KernelObjectId id) {
    return kernel_transport_live(view, id);
}

// bind(2): a name, or (kind NONE) an autobind name. EINVAL when it has one, EADDRINUSE.
int kernel_unix_bind(KernelUnix *unix_view, uint32_t ref, const KernelUnixName *name);
// listen(2), with the caller's credentials.
int kernel_unix_listen(KernelUnix *unix_view, uint32_t ref, int backlog, const KernelUnixCredentials *credentials);
// connect(2) to `name` (NULL: AF_UNSPEC, a datagram socket's disconnect). A stream or seqpacket
// socket gets an embryo on the listener's queue, or -EAGAIN with *wait the listener's reference
// while that is full. A datagram socket's peer becomes the socket bound to `name`.
int kernel_unix_connect(KernelUnix *unix_view, uint32_t ref, const KernelUnixName *name,
                        const KernelUnixCredentials *credentials, uint32_t *wait);
// accept(2): the first embryo, held once by this process; -EAGAIN while there is none.
int kernel_unix_accept(KernelUnix *unix_view, uint32_t ref, uint32_t *accepted);
int kernel_unix_shutdown(KernelUnix *unix_view, uint32_t ref, int how);

// The names: the socket's own, or its peer's (ENOTCONN without one).
int kernel_unix_name(KernelUnix *unix_view, uint32_t ref, int peer, KernelUnixName *out);

// The endpoint a reference names: its index in KernelUnixArea.endpoints and the generation of that
// slot it is of (what KernelUnix.epoll_changed reports by the index alone).
static inline uint32_t kernel_unix_ref_endpoint(uint32_t ref, uint32_t *generation) {
    if (generation) *generation = ref >> 16;
    return (ref & 0xffff) - 1;
}

// Readiness (GUEST_EVENT_*), as Linux's unix_poll and unix_dgram_poll.
uint32_t kernel_unix_poll(KernelUnix *unix_view, uint32_t ref);
int kernel_unix_poll_state(KernelUnix *unix_view, uint32_t ref, uint32_t *ready,
                           uint32_t *read_generation, uint32_t *write_generation);

// Socket options kept in the endpoint. The _FORCE buffers are SO_SNDBUFFORCE's and
// SO_RCVBUFFORCE's, past net.core.wmem_max and rmem_max (the caller checks CAP_NET_ADMIN).
enum {
    KERNEL_UNIX_OPTION_SNDBUF, KERNEL_UNIX_OPTION_RCVBUF, KERNEL_UNIX_OPTION_PASSCRED, KERNEL_UNIX_OPTION_ERROR,
    KERNEL_UNIX_OPTION_ACCEPTCONN, KERNEL_UNIX_OPTION_OUTQ, KERNEL_UNIX_OPTION_INQ, KERNEL_UNIX_OPTION_RCVLOWAT,
    KERNEL_UNIX_OPTION_SNDBUF_FORCE, KERNEL_UNIX_OPTION_RCVBUF_FORCE,
};
int kernel_unix_get_option(KernelUnix *unix_view, uint32_t ref, unsigned option, int64_t *value);
int kernel_unix_set_option(KernelUnix *unix_view, uint32_t ref, unsigned option, int64_t value);
// The SOL_SOCKET options that are only a flag of the socket's (Linux's sock_valbool_flag and
// sk_reuse), bit n for option n: SO_DEBUG, SO_REUSEADDR, SO_DONTROUTE, SO_BROADCAST, SO_KEEPALIVE,
// SO_OOBINLINE, SO_NO_CHECK. AF_UNIX keeps them and does nothing else with them.
enum { KERNEL_UNIX_SOCK_FLAGS = 1u << 1 | 1u << 2 | 1u << 5 | 1u << 6 | 1u << 9 | 1u << 10 | 1u << 11 };
// Option `option`'s flag (one of KERNEL_UNIX_SOCK_FLAGS): what it was, then `value` set unless
// negative. A negative errno for a closed endpoint.
int kernel_unix_sock_flag(KernelUnix *unix_view, uint32_t ref, unsigned option, int value);
// A non-null replacement sets the endpoint's timeout. A non-null previous reads the old one.
int kernel_unix_timeout(KernelUnix *view, uint32_t ref, int writing, const KernelTimeval *replacement,
                        KernelTimeval *previous);
int kernel_unix_linger(KernelUnix *view, uint32_t ref, const KernelSocketLinger *replacement,
                       KernelSocketLinger *previous);
// SO_PEERCRED.
int kernel_unix_peer_credentials(KernelUnix *unix_view, uint32_t ref, KernelUnixCredentials *out);

// sendmsg(2): `total` bytes from `vectors` and `right_count` files, to `to` (NULL: the peer), as
// `identity`. `limit` is the sender's RLIMIT_NOFILE, which its user's files in flight may not
// pass. Returns the bytes sent: a stream may send part (the rest waits for room), and takes the
// files with its first part; otherwise the caller still owns them. -EAGAIN: *wait is the
// reference whose wake point tells of room (its own, or a full receiver's).
int64_t kernel_unix_send(KernelUnix *unix_view, uint32_t ref, const KernelUnixName *to, const KernelUnixIovec *vectors,
                         size_t count, size_t total, const KernelUnixRight *rights, unsigned right_count,
                         const KernelUnixSendIdentity *identity, unsigned limit, uint32_t *wait);

// What a receive found besides the bytes.
typedef struct {
    KernelUnixCredentials credentials; // the first message's credentials or their guest fallback
    unsigned has_credentials; // whether the first message carried credentials at send time
    KernelUnixName from;      // the sender's name (datagrams and seqpackets)
    uint32_t length;          // the whole message's length (datagrams and seqpackets)
    unsigned flags;           // KERNEL_UNIX_MSG_TRUNC, KERNEL_UNIX_MSG_CTRUNC
    unsigned right_count;     // files given to the caller in `rights`
    unsigned stream_boundary; // a credential change or SCM_RIGHTS ends the read, even with MSG_WAITALL
    uint32_t low_water;       // a stream's SO_RCVLOWAT, as it was when it read (at least 1)
} KernelUnixReceived;

// recvmsg(2) into `vectors` (`total` bytes): with SO_PASSCRED a stream gathers messages while
// their credentials match; `previous` is the first message of a continued stream read or NULL.
// A stream stops after a message with files; other types take one message. Files beyond `capacity`
// are dropped (KERNEL_UNIX_MSG_CTRUNC); those given are the caller's: an endpoint held once by
// this process, a broker hold (to fetch; with MSG_PEEK, still the queue's too). Returns the
// bytes, 0 at the end, or -EAGAIN (wait for its own point), or the pending error.
int64_t kernel_unix_receive(KernelUnix *unix_view, uint32_t ref, const KernelUnixIovec *vectors, size_t count,
                            size_t total, unsigned flags, KernelUnixRight *rights, unsigned capacity,
                            const KernelUnixReceived *previous, KernelUnixReceived *out);

// Drops a file the caller got from a receive and cannot install, or that it installed: the receipt
// of its description goes, and a HANDLE's broker hold unless `hold_taken` (a peek leaves it to the
// message; a fetch that took it, to the caller).
void kernel_unix_right_drop(KernelUnix *unix_view, const KernelUnixRight *right, int hold_taken);

// Process `pid` is gone: its holds go, and what only it held closes.
static inline void kernel_unix_process_gone(KernelUnix *unix_view, int32_t pid) {
    kernel_transport_process_gone(unix_view, pid);
}

// How many endpoints are in use (for tests and /proc).
static inline unsigned kernel_unix_count(KernelUnix *unix_view) { return kernel_transport_count(unix_view); }

#endif

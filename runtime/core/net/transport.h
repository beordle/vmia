#ifndef ELF_RUNTIME_CORE_NET_TRANSPORT_H
#define ELF_RUNTIME_CORE_NET_TRANSPORT_H

// The instance's local transport (refactor/38-loopback.md): the endpoints of its own sockets in its
// shared memory, their receive and accept queues, what their senders are charged for what they
// queued, and the wake points their waiters sleep on (core/event/wake.h). The naming front ends sit
// on top: AF_UNIX (core/net/unix.c: names, credentials, files in flight) and, for the instance's
// loopback network, AF_INET (refactor/38-loopback.md). A front end decides what a send or a receive
// means; the transport keeps the records, their lifetimes and the bytes.
//
// The area is pointer-free: an endpoint is named by a reference (`index + 1 | generation << 16`)
// that a reused slot does not answer to, and every other record by its index plus one (0 is
// none).
//
// Locks (kernel_ptable_lock_word words, so a holder that died is taken over), outermost first,
// never held across a sleep or a host call; waking the waiters of a change (core/event/wake.h)
// comes after they are released:
//   - the area's `lock`: the structure. Endpoints made and freed, names, connections, holds, files
//     in flight, the collector; every operation but the data path below takes it
//     (kernel_transport_begin).
//   - an endpoint's `lock`: what a send or a receive on a connected AF_UNIX stream reads or changes
//     (Linux's unix_state_lock and the receive queue's lock): its receive queue and the messages
//     and chunks on it, its pending error, and what such a call checks (type and generation,
//     state, shutdown, peer, buffer sizes, SO_PASSCRED, owner for SIGIO). That data path
//     (kernel_transport_begin_one) takes no area lock and holds one endpoint lock at a time. An
//     operation under the area's lock takes the lock of each endpoint whose queue or error it
//     touches or whose checked fields it changes (kernel_transport_grab; kernel_transport_open
//     grabs), in any order: the area's lock makes it the only operation grabbing, and the data
//     path waits for nothing while it holds one. Its lock is let go at the operation's end.
//   - the area's `pool_lock`, innermost: the free lists of messages and chunks. The data path takes
//     and gives back an AF_UNIX chunk or message through the spares of the endpoint whose lock it
//     holds first (KernelTransportEndpoint.spare_*), so that a stream's ping-pong takes no shared
//     lock at all.
// An endpoint's `sent` and `charged` change with atomics: the receiver of its message uncharges it
// under the receiver's lock.

#include "core/instance/instance_limits.h"
#include "core/fd/fd_table.h"
#include "core/net/identity.h"
#include "core/net/socket_options.h"
#include "core/instance/process_table.h"
#include "core/event/wake.h"
#include "core/task/clock.h"
#include "core/types.h"

#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_UNIX_STREAM = 1,
    KERNEL_UNIX_DGRAM = 2,
    KERNEL_UNIX_SEQPACKET = 5,
    KERNEL_UNIX_PATH = 108,          // sun_path
    KERNEL_UNIX_SCM_MAX = 253,       // SCM_MAX_FD: files in one message
    KERNEL_UNIX_AREA_MAGIC = 0x58554b45, // "EKUX"
    KERNEL_UNIX_AREA_VERSION = 10,
};

// Which front end an endpoint is of: AF_UNIX (core/net/unix.c) or the instance's TCP
// (core/net/inet_local.c). Each has a pool of chunks of its own.
enum { KERNEL_TRANSPORT_UNIX = 0, KERNEL_TRANSPORT_INET = 1, KERNEL_TRANSPORT_POOLS = 2 };

// The reference a waiter for room in the INET pool waits on (kernel_transport_point): it is woken
// as chunks of that pool are freed.
#define KERNEL_TRANSPORT_POOL_REF UINT32_C(0xffffffff)

// shutdown(2)'s bits, as Linux keeps them (RCV_SHUTDOWN, SEND_SHUTDOWN).
enum { KERNEL_UNIX_SHUT_RD = 1, KERNEL_UNIX_SHUT_WR = 2, KERNEL_UNIX_SHUT_BOTH = 3 };

// Flags of send and receive, Linux's values.
enum {
    KERNEL_UNIX_MSG_PEEK = 0x2,
    KERNEL_UNIX_MSG_TRUNC = 0x20,
    KERNEL_UNIX_MSG_CTRUNC = 0x8,
};

// An endpoint's state.
typedef enum {
    KERNEL_TRANSPORT_UNCONNECTED = 0,
    KERNEL_TRANSPORT_LISTENING,
    KERNEL_TRANSPORT_CONNECTED,
    KERNEL_TRANSPORT_EMBRYO,  // on a listener's accept queue
    KERNEL_TRANSPORT_CLOSED,  // released: kept only while messages it sent are queued (charged)
    KERNEL_TRANSPORT_CONNECTING, // INET: on a listener's queue of connections waiting for room
} KernelTransportState;

// What a TCP endpoint of the instance's loopback keeps (core/net/inet_local.c), besides the
// transport's: its names, how far its byte stream is, its urgent mark, and its signal-driven I/O.
// The positions count bytes the way TCP's sequence numbers do, modulo 2^32.
typedef struct {
    KernelNetSockaddr local, peer;
    uint32_t flags;      // KERNEL_INET_* (inet_local.h)
    uint8_t urgent;      // KERNEL_INET_URGENT_*
    uint8_t urgent_byte;
    uint16_t reserved;
    uint32_t received;   // bytes its peer queued for it (the peer's write_seq)
    uint32_t visible;    // of those, the ones in its window (rcv_nxt); the rest are still the sender's
    uint32_t copied;     // read, urgent bytes skipped included (copied_seq)
    uint32_t urgent_seq; // where the urgent byte is
    uint32_t maxseg;     // TCP_MAXSEG asked for, 0: the default
    uint32_t syn_head, syn_tail, syn_count; // a listener's connecting endpoints (index + 1)
} KernelTransportInet;

// ---- What AF_UNIX's messages carry (core/net/unix.c) ------------------------------------------

typedef struct {
    int32_t pid;
    uint32_t uid, gid;
} KernelUnixCredentials;

enum { KERNEL_UNIX_NAME_NONE, KERNEL_UNIX_NAME_PATH, KERNEL_UNIX_NAME_ABSTRACT };

// A socket's name, as sockaddr_un holds it after the family: `length` bytes of `bytes` (an
// abstract name starts with its NUL; a path name ends with one, as getsockname shows it).
typedef struct {
    uint8_t kind;
    uint8_t length;
    uint16_t reserved;
    uint32_t reserved2;
    uint64_t device, inode; // PATH: the node it is bound to, what connect finds it by
    char bytes[KERNEL_UNIX_PATH + 1];
} KernelUnixName;

// A file in flight.
enum {
    KERNEL_UNIX_RIGHT_ENDPOINT = 1,
    KERNEL_UNIX_RIGHT_HANDLE = 2,
    KERNEL_UNIX_RIGHT_SOCKET = 3,
    KERNEL_UNIX_RIGHT_TMPFS = 4,
    KERNEL_UNIX_RIGHT_EVENT = 5,
    KERNEL_UNIX_RIGHT_FIFO = 6,
    // A file that is nothing but what it is and its status flags (core/fd/shared_status.h).
    KERNEL_UNIX_RIGHT_STATUS = 7,
    // A virtio-gpu PRIME dma-buf fd (core/gpu/virtgpu.h): endpoint holds the GPU resource id.
    KERNEL_UNIX_RIGHT_DMABUF = 8,
    // A retained GuestFileDescription* in a single-host-process instance (no cross-process handle).
    KERNEL_UNIX_RIGHT_LOCAL_DESC = 9,
};
typedef struct {
    uint8_t kind;
    uint8_t maker;       // STATUS: what makes the file again (KERNEL_REMADE_BY_*)
    uint8_t inet;        // HANDLE: adopt the shared INET state together with the broker handle
    uint8_t reserved;
    uint32_t open_flags; // the open file's status flags (O_ACCMODE, O_APPEND, O_NONBLOCK)
    uint32_t endpoint;   // ENDPOINT: the socket
    // HANDLE, STATUS: the mount whose file system opened it (kernel_files_mount_key), or 0
    uint32_t mount;
    int64_t hold;               // HANDLE: the broker's hold (core/instance/broker.h)
    // The open file description the file is, which the queue holds a reference to while the right
    // is in flight: every instance-backed object's, and a host file's (HANDLE) whose description is
    // the instance's (KernelFileOps.description); {0, 0} for none.
    KernelObjectId description;
    uint64_t identity; // STATUS: what the file is, where its description does not say (KernelFileOps.share)
} KernelUnixRight;

// ---- The shared records -----------------------------------------------------------------------

typedef struct {
    _Atomic uint32_t lock; // see the top of this file; kept when the slot is reused
    uint16_t generation;
    uint8_t type;      // KERNEL_UNIX_STREAM ...; 0: a free slot
    uint8_t state;     // KernelTransportState
    uint8_t shutdown;  // KERNEL_UNIX_SHUT_*
    uint8_t passcred;  // SO_PASSCRED
    uint8_t queued;    // an embryo on its listener's accept queue
    uint8_t gc;        // AF_UNIX's collector's marks
    uint8_t domain;    // KERNEL_TRANSPORT_UNIX or _INET
    uint8_t reserved_domain;
    uint16_t sock_flags; // AF_UNIX: the SOL_SOCKET flags set (bit n: option n, KERNEL_UNIX_SOCK_FLAGS)
    int32_t error;     // a pending error (positive errno): SO_ERROR, the next read's ECONNRESET
    uint32_t peer;     // a reference, 0 for none
    uint32_t listener; // EMBRYO, CONNECTING: the listener it waits on
    uint32_t peercred; // peer_credentials are set
    KernelUnixCredentials peer_credentials; // SO_PEERCRED
    KernelUnixCredentials credentials;      // its own, captured at socketpair, listen and connect
    uint32_t sndbuf, rcvbuf;
    int32_t receive_low_water;
    KernelSocketLinger linger;
    KernelTimeval receive_timeout, send_timeout;
    uint32_t sent;     // bytes charged to it for its messages still queued somewhere (atomic)
    uint32_t charged;  // how many of those messages (atomic)
    uint32_t head, tail; // its receive queue (message index + 1)
    uint32_t queue_bytes, queue_count;
    uint32_t accept_head, accept_tail, accept_count, backlog; // embryos (endpoint index + 1)
    uint32_t next_embryo; // the next on its listener's accept queue, or (CONNECTING) connecting queue
    uint32_t holds;    // its first hold (index + 1)
    uint32_t holders;  // the sum of its holds' counts: open file descriptions of it
    uint32_t inflight; // rights in flight that name it
    uint32_t gc_count;
    uint32_t name_next; // the next endpoint (index + 1) in its name bucket
    uint32_t next_free;
    // Records its data path keeps for its queue's next messages, under its lock (spares_put): a
    // receive frees into them and the peer's send takes from them, without the pool's lock. Message
    // and chunk indexes + 1, chained through their `next`; given back when it is freed.
    uint32_t spare_messages, spare_chunks;
    uint8_t spare_message_count, spare_chunk_count;
    uint16_t reserved_spares;
    // An AF_INET endpoint's: the open file description that holds it (kernel_transport_own), whose
    // end releases it; {0, 0} for an AF_UNIX one, which its processes hold.
    KernelObjectId owner;
    // Its open file description's owner and signal (fcntl F_SETOWN, O_ASYNC; core/fd/fasync.h),
    // which kernel_transport_signal sends to: the endpoint's file signals for itself.
    GuestFileAsync async;
    union {
        KernelUnixName name;        // AF_UNIX
        KernelTransportInet inet;   // INET
    };
    KernelWakePoint wake;
} KernelTransportEndpoint;

typedef struct {
    uint32_t next;
    uint32_t length;   // data bytes
    uint32_t offset;   // bytes a stream reader took already
    uint32_t first, last; // chunks (index + 1)
    uint32_t sender;   // a reference, kept alive while the message is (KernelTransportEndpoint.charged)
    uint32_t charge;   // what it costs its sender's buffer
    uint32_t rights;   // AF_UNIX: its first right (index + 1)
    uint32_t right_count;
    uint32_t has_credentials;
    union {
        int64_t stream_arrival_ns;        // TCP stream segment
        KernelUnixCredentials credentials; // AF_UNIX
        struct {                           // a UDP datagram (core/net/inet_local_udp.c)
            KernelSocketPeer source;
            KernelTimespec arrival;
        } datagram;
    };
} KernelTransportMessage;

typedef struct {
    uint32_t next;
    uint32_t uid; // whose in-flight count it is on
    KernelUnixRight right;
} KernelUnixRightRecord;

typedef struct {
    uint32_t next;   // the endpoint's next hold, or the next free one
    uint32_t endpoint; // index + 1
    int32_t pid;
    uint32_t count;
} KernelTransportHold;

typedef struct {
    uint32_t uid;
    uint32_t inflight;
} KernelUnixUser;

typedef struct {
    uint32_t magic, version;
    _Atomic uint32_t lock;
    _Atomic uint32_t pool_lock; // messages' and chunks' free lists (the top of this file)
    // Linux tcp_{r,w}mem in bytes: pressure minimum, new socket default, autotuning limit.
    _Atomic uint32_t tcp_rmem[3], tcp_wmem[3];
    uint32_t autobind;     // the last autobind name handed out
    uint32_t endpoints_used, messages_used, rights_used, holds_used; // never used beyond
    uint32_t free_endpoint, free_message, free_right, free_hold;
    // The chunks of each pool (KERNEL_TRANSPORT_UNIX, _INET): the AF_UNIX one's are 1 ..
    // KERNEL_UNIX_CHUNKS, the INET one's the KERNEL_INET_CHUNKS after them.
    uint32_t chunks_used[KERNEL_TRANSPORT_POOLS], free_chunk[KERNEL_TRANSPORT_POOLS];
    uint32_t pool_waiting; // a sender waits for chunks of the INET pool (pool_wake)
    uint32_t endpoint_rights; // rights in flight that are endpoints: when the collector may help
    uint32_t release;      // broker holds to let go of, chained through their records (index + 1)
    uint32_t reserved;
    uint32_t names[KERNEL_UNIX_NAME_BUCKETS];
    KernelUnixUser users[KERNEL_UNIX_USERS];
    KernelTransportEndpoint endpoints[KERNEL_UNIX_ENDPOINTS];
    KernelTransportMessage messages[KERNEL_UNIX_MESSAGES];
    uint32_t chunk_next[KERNEL_UNIX_CHUNKS + KERNEL_INET_CHUNKS];
    KernelUnixRightRecord rights[KERNEL_UNIX_RIGHTS];
    KernelTransportHold hold_records[KERNEL_UNIX_HOLDS];
    KernelWakePoint pool_wake;
} KernelTransportArea;

// The queued bytes, in chunks.
typedef struct {
    unsigned char chunks[KERNEL_UNIX_CHUNKS + KERNEL_INET_CHUNKS][KERNEL_UNIX_CHUNK];
} KernelTransportData;

// ---- A process's view -------------------------------------------------------------------------

typedef struct KernelTransport {
    KernelTransportArea *area;
    KernelTransportData *data;
    KernelProcessTable *table; // who holds the lock (its `self`), and who is alive
    KernelWake *wake;
    const KernelBlockHooks *block; // optional host-owned syscall lock
    // What epolls hear of an endpoint's change, after the area's lock is let go: each changed
    // endpoint with its events (`epoll_changed`, the shared epolls that watch it), and once any
    // change at all (`epoll_wake`, for what still waits on every change in the instance).
    KernelWakePoint *epoll_wake;
    void (*epoll_changed)(void *context, uint32_t endpoint, uint32_t events);
    struct KernelObjects *objects;
    void (*reap_descriptions)(void *context, unsigned retired_rights);
    // Lets go of a broker hold whose right is dropped (a queue emptied unread, a dead process's
    // sockets); NULL where no host file travels.
    int (*release_hold)(void *context, int64_t hold);
    void *context;
    // AF_UNIX's guest side's process-local state (core/net/unix_socket.c): one entry for each
    // endpoint this process has open files of, under its own lock.
    struct KernelUnixLocal *locals;
    KernelMutex locals_lock;
} KernelTransport;

// Memory the caller's bytes are in, or go to: host addresses, valid while the call runs.
typedef struct {
    void *base;
    size_t length;
} KernelTransportIovec;

// Formats zeroed memory (zeroed is already empty but for its magic; core/instance/instance.h,
// "Zeroed is empty"), and checks another's.
void kernel_transport_format(KernelTransportArea *area);
int kernel_transport_check(const KernelTransportArea *area);
void kernel_transport_attach(KernelTransport *view, KernelTransportArea *area, KernelTransportData *data,
                             KernelProcessTable *table, KernelWake *wake);

// Holds of an endpoint by process: one more open file description of `ref` in process `pid` (fork:
// the child's, before it runs), and one fewer: the last one closes the endpoint unless files in
// flight still name it. Whether process `pid` holds `ref`.
int kernel_transport_hold(KernelTransport *view, uint32_t ref, int32_t pid);
void kernel_transport_drop(KernelTransport *view, uint32_t ref, int32_t pid);
int kernel_transport_held(KernelTransport *view, uint32_t ref, int32_t pid);
// Its wake point, for as long as the caller holds it; NULL for a stale reference. That of the INET
// pool for KERNEL_TRANSPORT_POOL_REF.
KernelWakePoint *kernel_transport_point(KernelTransport *view, uint32_t ref);
// Readiness (GUEST_EVENT_*) as its front end says, and the counts of its wake point: 0 when the
// endpoint is gone (ready is then ERR | HUP).
// The endpoint's SO_SNDTIMEO (`writing`) or SO_RCVTIMEO; zero (no timeout) when it is gone.
KernelTimeval kernel_transport_timeout(KernelTransport *view, uint32_t ref, int writing);
int kernel_transport_poll_state(KernelTransport *view, uint32_t ref, uint32_t *ready, uint32_t *read_generation,
                                uint32_t *write_generation);
unsigned kernel_transport_type(KernelTransport *view, uint32_t ref);
// Whether the endpoint `id` names (a reference as an object id) is open.
int kernel_transport_live(KernelTransport *view, KernelObjectId id);
// Process `pid` is gone: its holds go, and what only it held closes.
void kernel_transport_process_gone(KernelTransport *view, int32_t pid);
// How many endpoints are in use (for tests and /proc).
unsigned kernel_transport_count(KernelTransport *view);

// An AF_INET endpoint (refactor/38-loopback.md, section 3) is held by its open file description,
// not by processes: kernel_transport_own moves the hold of process `pid` (the one that made it) to
// `owner`; kernel_transport_disown lets the description's hold go (its last close); and
// kernel_transport_sweep_owners lets go of every endpoint whose description ended without a close
// (its processes died), as view->objects says.
enum { KERNEL_TRANSPORT_OWNER_PID = -1 };
int kernel_transport_own(KernelTransport *view, uint32_t ref, int32_t pid, KernelObjectId owner);
void kernel_transport_disown(KernelTransport *view, uint32_t ref);
void kernel_transport_sweep_owners(KernelTransport *view);

// ---- For the front ends: one operation under the lock -------------------------------------------

// A signal an operation sends once it has let go of the lock (KernelTransportOp.signals): SIGIO or
// the F_SETSIG signal with si_code `code` and si_band `band`, or (`urgent`) SIGURG.
typedef struct {
    GuestFileAsync async;
    int32_t code;
    uint32_t band;
    int urgent;
} KernelTransportSignal;

enum { KERNEL_TRANSPORT_SIGNALS = 8 };

typedef struct {
    KernelTransport *view;
    KernelTransportArea *area;
    uint64_t in[KERNEL_UNIX_ENDPOINTS / 64], out[KERNEL_UNIX_ENDPOINTS / 64];
    KernelTransportSignal signals[KERNEL_TRANSPORT_SIGNALS];
    unsigned signal_count;
    int pool_freed; // chunks of the INET pool went while a sender waits for them
    uint16_t closing[KERNEL_UNIX_ENDPOINTS]; // endpoints whose last reference went
    unsigned closing_count;
    int collect; // an endpoint closed while endpoints are in flight (AF_UNIX's collector)
    unsigned retired_rights;
    // Under the area's lock: the endpoints whose locks it grabbed. On the data path
    // (kernel_transport_begin_one): the one endpoint whose lock it holds, and a closed sender whose
    // last message it freed, which its end frees under the area's lock.
    uint64_t held[KERNEL_UNIX_ENDPOINTS / 64];
    int data_path;
    KernelTransportEndpoint *one; // NULL once a switch found its endpoint gone
    uint32_t reap;
} KernelTransportOp;

// Takes the area's lock. kernel_transport_end finishes what closed, lets the locks go, then lets go
// of the broker holds that were dropped and wakes whoever waits for what changed.
void kernel_transport_begin(KernelTransportOp *op, KernelTransport *view);
void kernel_transport_end(KernelTransportOp *op);
// The data path: takes `ref`'s lock alone, and returns it, or NULL (the lock not held) when `ref` is
// stale. kernel_transport_switch lets it go and takes another's the same way. Ends with
// kernel_transport_end.
KernelTransportEndpoint *kernel_transport_begin_one(KernelTransportOp *op, KernelTransport *view, uint32_t ref);
KernelTransportEndpoint *kernel_transport_switch(KernelTransportOp *op, uint32_t ref);
// Under the area's lock: takes `endpoint`'s lock until the operation's end, unless it has it.
void kernel_transport_grab(KernelTransportOp *op, KernelTransportEndpoint *endpoint);

static inline unsigned kernel_transport_index(const KernelTransportOp *op, const KernelTransportEndpoint *endpoint) {
    return (unsigned)(endpoint - op->area->endpoints);
}
static inline uint32_t kernel_transport_ref(const KernelTransportOp *op, const KernelTransportEndpoint *endpoint) {
    return (uint32_t)endpoint->generation << 16 | (kernel_transport_index(op, endpoint) + 1);
}
// The endpoint `ref` names, released or not; NULL for a stale reference. Its lock is not taken.
KernelTransportEndpoint *kernel_transport_lookup(KernelTransportArea *area, uint32_t ref);
// A live endpoint: not released. Under the area's lock, its lock is grabbed.
static inline KernelTransportEndpoint *kernel_transport_open(KernelTransportOp *op, uint32_t ref) {
    KernelTransportEndpoint *endpoint = kernel_transport_lookup(op->area, ref);
    if (!endpoint || endpoint->state == KERNEL_TRANSPORT_CLOSED) return NULL;
    if (!op->data_path) kernel_transport_grab(op, endpoint);
    return endpoint;
}
// What an endpoint is charged, read without its receiver's lock.
static inline uint32_t kernel_transport_sent(const KernelTransportEndpoint *endpoint) {
    return __atomic_load_n(&endpoint->sent, __ATOMIC_RELAXED);
}
// The endpoint's readers (`in`) or writers (`out`) are woken at the operation's end.
static inline void kernel_transport_wake_in(KernelTransportOp *op, const KernelTransportEndpoint *endpoint) {
    unsigned index = kernel_transport_index(op, endpoint);
    op->in[index / 64] |= (uint64_t)1 << (index % 64);
}
static inline void kernel_transport_wake_out(KernelTransportOp *op, const KernelTransportEndpoint *endpoint) {
    unsigned index = kernel_transport_index(op, endpoint);
    op->out[index / 64] |= (uint64_t)1 << (index % 64);
}

// The si_code of a signal-driven I/O signal (Linux's POLL_*), kernel_transport_signal's `code`.
enum { KERNEL_POLL_IN = 1, KERNEL_POLL_OUT = 2, KERNEL_POLL_ERR = 4, KERNEL_POLL_HUP = 6 };
// The owner of `endpoint`'s open file description gets a signal once the operation ends (for an
// endpoint with an owner): `code` (LINUX_POLL_*) for signal-driven I/O, or SIGURG.
void kernel_transport_signal(KernelTransportOp *op, const KernelTransportEndpoint *endpoint, int32_t code, int urgent);
// Its open file's owner, signal and O_ASYNC as fcntl set them: all of them (an INET socket's
// KernelFileOps.async_changed), or the `fields` of `state` (GUEST_ASYNC_*), which then holds what the
// endpoint has (an AF_UNIX socket's KernelFileOps.async_state). A closed endpoint keeps nothing.
void kernel_transport_set_async(KernelTransport *view, uint32_t ref, const GuestFileAsync *async);
void kernel_transport_async_state(KernelTransport *view, uint32_t ref, GuestFileAsync *state, unsigned fields);

// Takes a record from its free list, or one never used. 0 when there is none.
uint32_t kernel_transport_take(uint32_t *free_list, uint32_t *used, uint32_t capacity,
                               uint32_t *(*next)(KernelTransportArea *, uint32_t), KernelTransportArea *area);

KernelTransportEndpoint *kernel_transport_new_endpoint(KernelTransportOp *op, unsigned type);
void kernel_transport_free_endpoint(KernelTransportOp *op, KernelTransportEndpoint *endpoint);

KernelTransportHold *kernel_transport_find_hold(KernelTransportOp *op, KernelTransportEndpoint *endpoint, int32_t pid,
                                                uint32_t **link_out);
int kernel_transport_add_hold(KernelTransportOp *op, KernelTransportEndpoint *endpoint, int32_t pid);
// Takes `count` of process `pid`'s holds (all of them when `count` is 0).
void kernel_transport_drop_hold(KernelTransportOp *op, KernelTransportEndpoint *endpoint, int32_t pid, uint32_t count);
// Closes `endpoint` at the operation's end when nothing refers to it any more.
void kernel_transport_release_later(KernelTransportOp *op, KernelTransportEndpoint *endpoint);
// Closes what was released meanwhile (the operation's end does too).
void kernel_transport_finish_closing(KernelTransportOp *op);

// A new message from `sender`, charged to it, not in any queue yet; NULL when there is none left.
KernelTransportMessage *kernel_transport_new_message(KernelTransportOp *op, KernelTransportEndpoint *sender,
                                                     uint32_t *index_out);
// Frees a message that is in no queue any more, with what it still holds.
void kernel_transport_free_message(KernelTransportOp *op, uint32_t index);
void kernel_transport_enqueue(KernelTransportOp *op, KernelTransportEndpoint *receiver, uint32_t index);
// Takes the head message off `self`'s queue and frees it.
void kernel_transport_unlink_head(KernelTransportOp *op, KernelTransportEndpoint *self);
// Frees every message of `endpoint`'s queue.
void kernel_transport_drop_queue(KernelTransportOp *op, KernelTransportEndpoint *endpoint);

// Where a copy is in the caller's vectors.
typedef struct {
    size_t vector, offset;
} KernelTransportCursor;
// Appends the bytes of `vectors` from *cursor on to `message`, `size` of them, charged to `sender`.
// Returns how many fit before the chunks ran out.
size_t kernel_transport_append(KernelTransportOp *op, KernelTransportEndpoint *sender, KernelTransportMessage *message,
                               const KernelTransportIovec *vectors, size_t count, KernelTransportCursor *cursor,
                               size_t size);
// Copies up to `size` bytes of `message` from byte `skip` of what is unread into `vectors` at
// *cursor. With `consume`, the bytes go, and whole chunks with them.
size_t kernel_transport_copy_out(KernelTransportOp *op, KernelTransportMessage *message, size_t skip,
                                 const KernelTransportIovec *vectors, size_t count, KernelTransportCursor *cursor,
                                 size_t size, int consume);

// ---- What the transport asks of AF_UNIX (core/net/unix.c) ------------------------------------

// A message is freed: the files in flight it still holds go.
void kernel_unix_message_freed(KernelTransportOp *op, KernelTransportMessage *message);
// The last reference to `endpoint` went, and it closes: its name leaves the index.
void kernel_unix_endpoint_released(KernelTransportOp *op, KernelTransportEndpoint *endpoint);
// Endpoints that only files in flight refer to are collected (Linux's unix_gc).
void kernel_unix_collect(KernelTransportOp *op);
// Its readiness, the lock held (kernel_transport_poll_state).
uint32_t kernel_unix_ready(KernelTransportArea *area, const KernelTransportEndpoint *endpoint);

// ---- What the transport asks of the instance's TCP (core/net/inet_local.c) ------------------

// The last reference to an INET endpoint went: what Linux's tcp_close does, unless its owner
// closed it already (kernel_inet_close).
void kernel_inet_local_released(KernelTransportOp *op, KernelTransportEndpoint *endpoint);
uint32_t kernel_inet_local_ready(KernelTransportArea *area, const KernelTransportEndpoint *endpoint);

#endif

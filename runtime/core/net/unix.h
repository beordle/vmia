#ifndef ELF_RUNTIME_CORE_NET_UNIX_H
#define ELF_RUNTIME_CORE_NET_UNIX_H

// AF_UNIX endpoints in the instance's shared memory (refactor/14-unix-sockets.md): every socket,
// its queues, its names, its peer and the files in flight in it, for all the processes of the
// instance. This is the instance's side; core/net/unix_socket.c is the guest's (descriptors,
// guest memory, control messages, blocking).
//
// The area is pointer-free: an endpoint is named by a reference (`index + 1 | generation << 16`)
// that a reused slot does not answer to, and every other record by its index plus one (0 is
// none). One lock word guards it all (kernel_ptable_lock_word), held while records change and
// while bytes move between a queue and the caller's memory, never across a sleep or a host call;
// waking the waiters of a change (core/event/wake.h) comes after it is released.
//
// Every operation returns 0, a count, or a negative Linux errno. -EAGAIN asks the caller to wait
// (or to fail, when it does not block) for the wake point the operation names.

#include "core/instance/instance_limits.h"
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
    KERNEL_UNIX_AREA_VERSION = 5,
};

// shutdown(2)'s bits, as Linux keeps them (RCV_SHUTDOWN, SEND_SHUTDOWN).
enum { KERNEL_UNIX_SHUT_RD = 1, KERNEL_UNIX_SHUT_WR = 2, KERNEL_UNIX_SHUT_BOTH = 3 };

// Flags of send and receive, Linux's values.
enum {
    KERNEL_UNIX_MSG_PEEK = 0x2,
    KERNEL_UNIX_MSG_TRUNC = 0x20,
    KERNEL_UNIX_MSG_CTRUNC = 0x8,
};

typedef struct {
    int32_t pid;
    uint32_t uid, gid;
} KernelUnixCredentials;

typedef struct {
    KernelUnixCredentials sender; // actual caller, including the user charged for files in flight
    const KernelUnixCredentials *claimed; // validated explicit SCM_CREDENTIALS, or NULL
} KernelUnixSendIdentity;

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
};
typedef struct {
    uint8_t kind;
    uint8_t maker;       // STATUS: what makes the file again (KERNEL_REMADE_BY_*)
    uint8_t reserved[2];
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
    uint16_t generation;
    uint8_t type;      // KERNEL_UNIX_STREAM ...; 0: a free slot
    uint8_t state;     // UnixState (unix.c)
    uint8_t shutdown;  // KERNEL_UNIX_SHUT_*
    uint8_t passcred;  // SO_PASSCRED
    uint8_t queued;    // an embryo on its listener's accept queue
    uint8_t gc;        // the collector's marks
    int32_t error;     // a pending error (positive errno): SO_ERROR, the next read's ECONNRESET
    uint32_t peer;     // a reference, 0 for none
    uint32_t listener; // EMBRYO: the listener it waits on
    uint32_t peercred; // peer_credentials are set
    KernelUnixCredentials peer_credentials; // SO_PEERCRED
    KernelUnixCredentials credentials;      // its own, captured at socketpair, listen and connect
    uint32_t sndbuf, rcvbuf;
    int32_t receive_low_water;
    KernelSocketLinger linger;
    KernelTimeval receive_timeout, send_timeout;
    uint32_t sent;     // bytes charged to it for its messages still queued somewhere
    uint32_t charged;  // how many of those messages
    uint32_t head, tail; // its receive queue (message index + 1)
    uint32_t queue_bytes, queue_count;
    uint32_t accept_head, accept_tail, accept_count, backlog; // embryos (endpoint index + 1)
    uint32_t next_embryo;
    uint32_t holds;    // its first hold (index + 1)
    uint32_t holders;  // the sum of its holds' counts: open file descriptions of it
    uint32_t inflight; // rights in flight that name it
    uint32_t gc_count;
    uint32_t name_next; // the next endpoint (index + 1) in its name bucket
    uint32_t next_free;
    KernelUnixName name;
    KernelWakePoint wake;
} KernelUnixEndpoint;

typedef struct {
    uint32_t next;
    uint32_t length;   // data bytes
    uint32_t offset;   // bytes a stream reader took already
    uint32_t first, last; // chunks (index + 1)
    uint32_t sender;   // a reference, kept alive while the message is (KernelUnixEndpoint.charged)
    uint32_t charge;   // what it costs its sender's buffer
    uint32_t rights;   // its first right (index + 1)
    uint32_t right_count;
    uint32_t has_credentials;
    KernelUnixCredentials credentials;
} KernelUnixMessage;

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
} KernelUnixHold;

typedef struct {
    uint32_t uid;
    uint32_t inflight;
} KernelUnixUser;

typedef struct {
    uint32_t magic, version;
    _Atomic uint32_t lock;
    uint32_t autobind;     // the last autobind name handed out
    uint32_t endpoints_used, messages_used, chunks_used, rights_used, holds_used; // never used beyond
    uint32_t free_endpoint, free_message, free_chunk, free_right, free_hold;
    uint32_t endpoint_rights; // rights in flight that are endpoints: when the collector may help
    uint32_t release;      // broker holds to let go of, chained through their records (index + 1)
    uint32_t reserved;
    uint32_t names[KERNEL_UNIX_NAME_BUCKETS];
    KernelUnixUser users[KERNEL_UNIX_USERS];
    KernelUnixEndpoint endpoints[KERNEL_UNIX_ENDPOINTS];
    KernelUnixMessage messages[KERNEL_UNIX_MESSAGES];
    uint32_t chunk_next[KERNEL_UNIX_CHUNKS];
    KernelUnixRightRecord rights[KERNEL_UNIX_RIGHTS];
    KernelUnixHold hold_records[KERNEL_UNIX_HOLDS];
} KernelUnixArea;

// The queued bytes, in chunks.
typedef struct {
    unsigned char chunks[KERNEL_UNIX_CHUNKS][KERNEL_UNIX_CHUNK];
} KernelUnixData;

// ---- A process's view -------------------------------------------------------------------------

typedef struct KernelUnix {
    KernelUnixArea *area;
    KernelUnixData *data;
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
    // The guest's side's process-local state (core/net/unix_socket.c): one entry for each
    // endpoint this process has open files of, under its own lock.
    struct KernelUnixLocal *locals;
    KernelMutex locals_lock;
} KernelUnix;

// Memory the caller's bytes are in, or go to: host addresses, valid while the call runs.
typedef struct {
    void *base;
    size_t length;
} KernelUnixIovec;

// Formats zeroed memory (zeroed is already empty but for its magic; core/instance/instance.h, "Zeroed is
// empty"), and checks another's.
void kernel_unix_format(KernelUnixArea *area);
int kernel_unix_check(const KernelUnixArea *area);
void kernel_unix_attach(KernelUnix *unix_view, KernelUnixArea *area, KernelUnixData *data, KernelProcessTable *table,
                        KernelWake *wake);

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
int kernel_unix_hold(KernelUnix *unix_view, uint32_t ref, int32_t pid);
void kernel_unix_drop(KernelUnix *unix_view, uint32_t ref, int32_t pid);
// Whether process `pid` holds `ref`.
int kernel_unix_held(KernelUnix *unix_view, uint32_t ref, int32_t pid);
// Its wake point, for as long as the caller holds it; NULL for a stale reference.
KernelWakePoint *kernel_unix_point(KernelUnix *unix_view, uint32_t ref);
unsigned kernel_unix_type(KernelUnix *unix_view, uint32_t ref);
static inline KernelObjectId kernel_unix_description_id(uint32_t ref) {
    return (KernelObjectId){.index = ref & 0xffffu, .generation = ref >> 16};
}
int kernel_unix_description_live(KernelUnix *view, KernelObjectId id);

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

// Socket options kept in the endpoint.
enum {
    KERNEL_UNIX_OPTION_SNDBUF, KERNEL_UNIX_OPTION_RCVBUF, KERNEL_UNIX_OPTION_PASSCRED, KERNEL_UNIX_OPTION_ERROR,
    KERNEL_UNIX_OPTION_ACCEPTCONN, KERNEL_UNIX_OPTION_OUTQ, KERNEL_UNIX_OPTION_INQ, KERNEL_UNIX_OPTION_RCVLOWAT,
};
int kernel_unix_get_option(KernelUnix *unix_view, uint32_t ref, unsigned option, int64_t *value);
int kernel_unix_set_option(KernelUnix *unix_view, uint32_t ref, unsigned option, int64_t value);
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
void kernel_unix_process_gone(KernelUnix *unix_view, int32_t pid);

// How many endpoints are in use (for tests and /proc).
unsigned kernel_unix_count(KernelUnix *unix_view);

#endif

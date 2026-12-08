#ifndef ELF_RUNTIME_CORE_BROKER_H
#define ELF_RUNTIME_CORE_BROKER_H

// The instance broker's requests (refactor/13-broker.md): the one host process of an instance
// that is not a guest process, which knows from the host kernel which host processes belong to
// the instance, and does for a member what one host process cannot do to another. Here is what
// every broker shares: the messages on its channel, and the checks every request goes through.
// Each host brings the transport, its test of membership and its primitives (KernelBrokerHost).
//
// The broker holds no guest state and trusts no memory the members share: every member can write
// the instance's tables. A request names host processes, and each one is checked against the
// membership the host attests, so a request never reaches a process outside the instance.

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include "core/instance/instance_limits.h"
#include "core/types.h"

enum {
    KERNEL_BROKER_MAGIC = 0x52424d56, // "VMBR"
    KERNEL_BROKER_VERSION = 1,
};

// Operations. A number is never reused; a broker answers one it does not know with -ENOSYS.
enum {
    // Opens in the requester the handle `handle` of member `process`.
    KERNEL_BROKER_IMPORT = 1,
    // The broker keeps a copy of the requester's handle `handle` (on Linux the descriptor that
    // travels with the request) until a FETCH that releases it or a RELEASE: a file in flight in
    // an AF_UNIX socket (refactor/14-unix-sockets.md), a FUSE passthrough backing file
    // (refactor/12-fuse.md). Replies with the hold's id in `handle`. `process` is the requester.
    KERNEL_BROKER_HOLD = 2,
    // Opens in the requester the held handle `handle` (a hold's id); `reserved` bit 0 releases
    // the hold too (KERNEL_BROKER_FETCH_RELEASE). Any member may fetch any hold of its instance.
    KERNEL_BROKER_FETCH = 3,
    // Closes the broker's copy of hold `handle`.
    KERNEL_BROKER_RELEASE = 4,
    // Keep a native socket until nobody holds the open description identified by `handle`.
    // The socket itself arrives through the host transport.
    KERNEL_BROKER_PIN_SOCKET = 5,
    KERNEL_BROKER_REAP_SOCKETS = 6,
    // The description's data socket, held and fetched separately from its UDP control socket.
    KERNEL_BROKER_EXPORT_SOCKET = 7,
    KERNEL_BROKER_FETCH_SOCKET = 8,
    // Enumerate the instance's authorized guest serial slots, or open one slot in the requester.
    KERNEL_BROKER_SERIAL_LIST = 9,
    KERNEL_BROKER_SERIAL_OPEN = 10,
    // Set whether the instance's host audio endpoints are attached (handle is 0 or 1).
    KERNEL_BROKER_AUDIO_ROUTE = 11,
    // Select an endpoint. The host transport carries its ID after the request.
    KERNEL_BROKER_AUDIO_SELECT = 12,
    // HOLD with a second reply handle, whose last close also retires the hold.
    KERNEL_BROKER_HOLD_GUARDED = 13,
    // Replace the transport of a guarded hold. The new native handle travels with the request.
    KERNEL_BROKER_REPLACE_GUARDED = 14,
    // Connect the description `handle` (kernel_broker_socket_key) through the instance's proxy:
    // a KernelDialRequest (core/net/dialer.h) follows the request. The reply says the dial
    // started; its end comes in the description's shared socket state.
    KERNEL_BROKER_DIAL = 15,
};

enum { KERNEL_BROKER_FETCH_RELEASE = 1 };

// KernelBrokerReply.flags
enum {
    // IMPORT: the handle is a new open of the same file, not the same open file description (its
    // own offset and status flags).
    KERNEL_BROKER_REOPENED = 1,
};

// Little-endian, fixed size, as it travels.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t operation;
    int64_t process;   // the host process the operation is about (Linux pid, Windows process id)
    int64_t handle;    // IMPORT, HOLD: the handle in `process` (a file descriptor, a HANDLE value);
                       // FETCH, RELEASE: the hold's id
    uint64_t reserved; // 0, but FETCH's KERNEL_BROKER_FETCH_RELEASE
} KernelBrokerRequest;

typedef struct {
    int32_t error;     // 0 or a negative Linux errno
    uint32_t flags;    // KERNEL_BROKER_REOPENED
    int64_t handle;    // IMPORT, FETCH: the new handle in the requester where the host puts it there
                       // itself (Windows); -1 where the handle travels with the reply (SCM_RIGHTS).
                       // HOLD: the hold's id.
} KernelBrokerReply;

_Static_assert(sizeof(KernelBrokerRequest) == 32, "the request is part of the wire format");
_Static_assert(sizeof(KernelBrokerReply) == 16, "the reply is part of the wire format");

// What a host's broker brings. `context` is its own.
typedef struct {
    // 0 when host process `process` belongs to the instance, else a negative errno (-ESRCH).
    int (*member)(void *context, int64_t process);
    // IMPORT: opens `handle` of member `source` for member `requester`. Sets *handle (the
    // broker's own copy, or the value in the requester) and *flags. 0 or a negative errno.
    int (*import)(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out, uint32_t *flags);
    // HOLD: the broker's own copy (*own) of member `requester`'s `handle`, or of `received`, the
    // handle that came with the request (>= 0 where the transport carries one).
    int (*take)(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own);
    // FETCH: a copy of the broker's `own` for `requester` (*out, as IMPORT's).
    int (*give)(void *context, int64_t requester, int64_t own, int64_t *out);
    // Closes the broker's `own`.
    void (*drop)(void *context, int64_t own);
} KernelBrokerHost;

// The broker's held handles. Ids are never reused: a stale id finds nothing (-EBADF). Exhausted,
// HOLD fails with -ENOBUFS. Zeroed is empty.
enum { KERNEL_BROKER_HOLDS = 32768 }; // every tmpfs file with bytes holds one (core/fs/tmpfs.h)
typedef struct {
    _Atomic uint32_t lock;
    uint32_t reserved;
    uint64_t sequence;
    struct {
        uint64_t id; // 0: free
        int64_t own;
    } slots[KERNEL_BROKER_HOLDS];
} KernelBrokerHolds;

typedef enum { KERNEL_BROKER_SOCKET_CONTROL, KERNEL_BROKER_SOCKET_DATA } KernelBrokerSocketRole;

typedef struct {
    KernelObjectId description;
    uintptr_t socket;
} KernelBrokerSocket;

typedef struct {
    _Atomic uint32_t lock;
    KernelBrokerSocket slots[2][KERNEL_OBJECTS];
} KernelBrokerSockets;

struct KernelObjects;
int64_t kernel_broker_socket_key(KernelObjectId description);
// Returns 0 for a regular request, 1 for a validated socket request, or a negative errno.
int kernel_broker_socket_request(const void *message, size_t size, int64_t requester, KernelBrokerRequest *out);
int kernel_broker_socket_pin(KernelBrokerSockets *pins, struct KernelObjects *objects, int64_t key, int32_t pid,
                             KernelBrokerSocketRole role, uintptr_t socket, void (*close_socket)(uintptr_t));
int kernel_broker_socket_copy(KernelBrokerSockets *pins, struct KernelObjects *objects, int64_t key, int32_t pid,
                              int (*copy)(uintptr_t socket, void *context), void *context);
void kernel_broker_socket_reap(KernelBrokerSockets *pins, struct KernelObjects *objects,
                               void (*close_socket)(uintptr_t));
// The broker's own socket for description `description` in `role`: its data socket, which its
// holders fetch (a dial's connection, core/net/dialer.h), or its control socket (a UDP
// association's connection to the server, which lives as long as the description): -ESTALE, and nothing kept, when no process holds
// the description any more.
int kernel_broker_socket_install(KernelBrokerSockets *pins, struct KernelObjects *objects, KernelObjectId description,
                                 KernelBrokerSocketRole role, uintptr_t socket, void (*close_socket)(uintptr_t));

// HOLD served in the broker's own process: it keeps its own handle `own` (a connection it made,
// core/net/dialer.h) for the members to fetch. *id, or -ENOBUFS.
int kernel_broker_hold_add(KernelBrokerHolds *holds, int64_t own, int64_t *id);
// RELEASE served in the broker's own process: what it lets go of when its copy of the instance's
// state drops a message that carried a hold (a dead process's queue).
int kernel_broker_hold_release(KernelBrokerHolds *holds, const KernelBrokerHost *host, void *context, int64_t id);
// Fetch a descriptor from inside the broker after authorizing the caller.
int kernel_broker_hold_fetch(KernelBrokerHolds *holds, const KernelBrokerHost *host, void *context,
                             int64_t requester, int64_t id, int release, int64_t *handle);
// Takes ownership of replacement on success and closes the previous handle.
int kernel_broker_hold_replace(KernelBrokerHolds *holds, const KernelBrokerHost *host, void *context,
                               int64_t id, int64_t replacement);

// A request as the requester sends it.
KernelBrokerRequest kernel_broker_request(unsigned operation, int64_t process, int64_t handle);

// Serves one request of `size` bytes that member `requester` sent, as the host attests the
// sender, with `received` the handle that came with it (-1 for none; the transport closes it
// afterwards, HOLD's take having made its own copy): checks the message, the requester's and the
// named process's membership, and calls the host. Fills *reply; for IMPORT and FETCH, *handle is
// what the host returned (-1 otherwise), for the transport to pass on. `holds` NULL: HOLD,
// FETCH and RELEASE are -ENOSYS.
void kernel_broker_serve(const KernelBrokerHost *host, void *context, KernelBrokerHolds *holds, int64_t requester,
                         const void *message, size_t size, int64_t received, KernelBrokerReply *reply,
                         int64_t *handle);

#endif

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

#include "host_sync.h"

#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_BROKER_MAGIC = 0x52424d56, // "VMBR"
    KERNEL_BROKER_VERSION = 1,
};

// Operations. A number is never reused; a broker answers one it does not know with -ENOSYS.
enum {
    // Opens in the requester the handle `handle` of member `process`.
    KERNEL_BROKER_IMPORT = 1,
    // The instance's memory objects (core/host_memory.h), which hold its tmpfs files' bytes: the
    // broker makes and keeps them, so that they outlive the processes that use them, until a member
    // drops them. `process` is 0, `handle` is the object's key (the instance's own name for it,
    // never 0), `reserved` is OBJECT_NEW's capacity. NEW makes the object and opens it in the
    // requester (-EEXIST for a key in use), OPEN opens the kept one in the requester (-ENOENT for an
    // unknown key), DROP lets go of it (the processes that have it open keep it).
    KERNEL_BROKER_OBJECT_NEW = 2,
    KERNEL_BROKER_OBJECT_OPEN = 3,
    KERNEL_BROKER_OBJECT_DROP = 4,
};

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
    int64_t handle;    // IMPORT: the handle in `process` (a file descriptor, a HANDLE value); OBJECT_*: the key
    uint64_t reserved; // 0; OBJECT_NEW: the capacity
} KernelBrokerRequest;

typedef struct {
    int32_t error;     // 0 or a negative Linux errno
    uint32_t flags;    // KERNEL_BROKER_REOPENED
    int64_t handle;    // IMPORT, OBJECT_NEW, OBJECT_OPEN: the new handle in the requester where the host
                       // puts it there itself (Windows); -1 where the handle travels with the reply
                       // (SCM_RIGHTS)
} KernelBrokerReply;

_Static_assert(sizeof(KernelBrokerRequest) == 32, "the request is part of the wire format");
_Static_assert(sizeof(KernelBrokerReply) == 16, "the reply is part of the wire format");

// The memory objects a broker keeps (KERNEL_BROKER_OBJECT_*): each key with the broker's own
// handle. Set up with kernel_broker_objects_init; the requests take its lock.
typedef struct {
    KernelMutex lock;
    struct {
        uint64_t key;
        int64_t handle;
    } *kept;
    size_t count, capacity;
} KernelBrokerObjects;

void kernel_broker_objects_init(KernelBrokerObjects *objects);

// What a host's broker brings. `context` is its own.
typedef struct {
    // 0 when host process `process` belongs to the instance, else a negative errno (-ESRCH).
    int (*member)(void *context, int64_t process);
    // IMPORT: opens `handle` of member `source` for member `requester`. Sets *handle (the
    // broker's own copy, or the value in the requester) and *flags. 0 or a negative errno.
    int (*import)(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out, uint32_t *flags);
    // OBJECT_NEW and OBJECT_OPEN: opens `kept`, a handle of the broker's own, for member `requester`,
    // as IMPORT does a member's. Optional, with `objects`: without them the broker answers -ENOSYS.
    int (*give)(void *context, int64_t requester, int64_t kept, int64_t *out);
    KernelBrokerObjects *objects;
} KernelBrokerHost;

// A request as the requester sends it.
KernelBrokerRequest kernel_broker_request(unsigned operation, int64_t process, int64_t handle);

// Serves one request of `size` bytes that member `requester` sent, as the host attests the
// sender: checks the message, the requester's and the named process's membership, and calls the
// host. Fills *reply; for IMPORT, *handle is what the host returned (-1 otherwise), for the
// transport to pass on.
void kernel_broker_serve(const KernelBrokerHost *host, void *context, int64_t requester, const void *message,
                         size_t size, KernelBrokerReply *reply, int64_t *handle);

#endif

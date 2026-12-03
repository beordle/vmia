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
    // Member `process`, which the requester has just started and still holds a handle of, is the
    // broker's to watch: it reports its end (kernel_instance_process_gone). For hosts where the
    // broker is not the new process's parent (Windows).
    KERNEL_BROKER_ADOPT = 2,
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
    int64_t handle;    // IMPORT: the handle in `process` (a file descriptor, a HANDLE value)
    uint64_t reserved; // 0
} KernelBrokerRequest;

typedef struct {
    int32_t error;     // 0 or a negative Linux errno
    uint32_t flags;    // KERNEL_BROKER_REOPENED
    int64_t handle;    // IMPORT: the new handle in the requester where the host puts it there itself
                       // (Windows); -1 where the handle travels with the reply (SCM_RIGHTS)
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
    // ADOPT: watch member `process`. NULL where the broker learns its members otherwise (Linux).
    int (*adopt)(void *context, int64_t requester, int64_t process);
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

// The broker's requests (broker.h): their form, the membership of every process they name, and
// the handles the broker holds.

#include "broker.h"
#include "../errno_map.h"

#include <string.h>

KernelBrokerRequest kernel_broker_request(unsigned operation, int64_t process, int64_t handle) {
    return (KernelBrokerRequest){.magic = KERNEL_BROKER_MAGIC, .version = KERNEL_BROKER_VERSION,
                                 .operation = (uint16_t)operation, .process = process, .handle = handle};
}

// ---- Held handles -------------------------------------------------------------------------------

// A spin lock: the Windows broker serves each member on a thread of its own.
static void lock_holds(KernelBrokerHolds *holds) {
    uint32_t free_word = 0;
    while (!atomic_compare_exchange_weak(&holds->lock, &free_word, 1)) free_word = 0;
}

static void unlock_holds(KernelBrokerHolds *holds) { atomic_store(&holds->lock, 0); }

// An id names its slot in its low bits.
static unsigned slot_of(uint64_t id) { return (unsigned)(id % KERNEL_BROKER_HOLDS); }

static int hold_add(KernelBrokerHolds *holds, int64_t own, int64_t *id) {
    lock_holds(holds);
    int error = -LINUX_ENOBUFS;
    for (unsigned tries = 0; tries < KERNEL_BROKER_HOLDS; ++tries) {
        uint64_t candidate = ++holds->sequence;
        if (!slot_of(candidate) && !(candidate / KERNEL_BROKER_HOLDS)) continue; // id 0 is none
        unsigned slot = slot_of(candidate);
        if (holds->slots[slot].id) continue;
        holds->slots[slot].id = candidate;
        holds->slots[slot].own = own;
        *id = (int64_t)candidate;
        error = 0;
        break;
    }
    unlock_holds(holds);
    return error;
}

// The broker's handle of hold `id`, taken out of the table when `remove`.
static int hold_find(KernelBrokerHolds *holds, int64_t id, int remove, int64_t *own) {
    if (id <= 0) return -LINUX_EBADF;
    lock_holds(holds);
    unsigned slot = slot_of((uint64_t)id);
    int error = holds->slots[slot].id == (uint64_t)id ? 0 : -LINUX_EBADF;
    if (!error) {
        *own = holds->slots[slot].own;
        if (remove) holds->slots[slot].id = 0;
    }
    unlock_holds(holds);
    return error;
}

int kernel_broker_hold_release(KernelBrokerHolds *holds, const KernelBrokerHost *host, void *context, int64_t id) {
    int64_t own;
    int error = hold_find(holds, id, 1, &own);
    if (!error) host->drop(context, own);
    return error;
}

// ---- Serving ------------------------------------------------------------------------------------

static int32_t serve(const KernelBrokerHost *host, void *context, KernelBrokerHolds *holds, int64_t requester,
                     const void *message, size_t size, int64_t received, uint32_t *flags, int64_t *handle,
                     int64_t *id) {
    KernelBrokerRequest request;
    if (size != sizeof(request)) return -LINUX_EINVAL;
    memcpy(&request, message, sizeof(request));
    if (request.magic != KERNEL_BROKER_MAGIC || request.version != KERNEL_BROKER_VERSION) return -LINUX_EINVAL;
    unsigned operation = request.operation;
    if (request.reserved & ~(uint64_t)(operation == KERNEL_BROKER_FETCH ? KERNEL_BROKER_FETCH_RELEASE : 0))
        return -LINUX_EINVAL;
    if (operation < KERNEL_BROKER_IMPORT || operation > KERNEL_BROKER_RELEASE) return -LINUX_ENOSYS;
    if (operation != KERNEL_BROKER_IMPORT && (!holds || !host->take || !host->give || !host->drop))
        return -LINUX_ENOSYS;
    // The sender first: a process outside the instance learns nothing about the one it names.
    int error = requester > 0 ? host->member(context, requester) : -LINUX_EPERM;
    if (error) return error == -LINUX_ESRCH ? -LINUX_EPERM : error;
    int64_t own;
    switch (operation) {
    case KERNEL_BROKER_IMPORT:
        if (request.process <= 0) return -LINUX_ESRCH;
        if ((error = host->member(context, request.process))) return error;
        if (request.handle < 0) return -LINUX_EBADF;
        return host->import(context, requester, request.process, request.handle, handle, flags);
    case KERNEL_BROKER_HOLD:
        // Only the requester's own handles: `process` names it again.
        if (request.process != requester) return -LINUX_EPERM;
        if (request.handle < 0 && received < 0) return -LINUX_EBADF;
        if ((error = host->take(context, requester, request.handle, received, &own))) return error;
        if ((error = hold_add(holds, own, id))) host->drop(context, own);
        return error;
    case KERNEL_BROKER_FETCH: {
        int release = (request.reserved & KERNEL_BROKER_FETCH_RELEASE) != 0;
        if ((error = hold_find(holds, request.handle, release, &own))) return error;
        error = host->give(context, requester, own, handle);
        if (release) host->drop(context, own);
        return error;
    }
    default: // KERNEL_BROKER_RELEASE
        return kernel_broker_hold_release(holds, host, context, request.handle);
    }
}

void kernel_broker_serve(const KernelBrokerHost *host, void *context, KernelBrokerHolds *holds, int64_t requester,
                         const void *message, size_t size, int64_t received, KernelBrokerReply *reply,
                         int64_t *handle) {
    *handle = -1;
    *reply = (KernelBrokerReply){.handle = -1};
    int64_t id = -1;
    reply->error = serve(host, context, holds, requester, message, size, received, &reply->flags, handle, &id);
    if (reply->error) *handle = -1;
    else reply->handle = id >= 0 ? id : *handle;
}

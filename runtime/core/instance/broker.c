// The broker's requests (broker.h): their form, the membership of every process they name, and
// the handles the broker holds.

#include "core/instance/broker.h"
#include "core/instance/object.h"
#include "core/linux_errno.h"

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

int64_t kernel_broker_socket_key(KernelObjectId description) {
    return (int64_t)((uint64_t)description.generation << 32 | description.index);
}

int kernel_broker_socket_request(const void *message, size_t size, int64_t requester, KernelBrokerRequest *out) {
    if (size < sizeof(*out)) return 0;
    memcpy(out, message, sizeof(*out));
    if (out->operation < KERNEL_BROKER_PIN_SOCKET || out->operation > KERNEL_BROKER_FETCH_SOCKET) return 0;
    if (out->magic != KERNEL_BROKER_MAGIC || out->version != KERNEL_BROKER_VERSION || out->reserved)
        return -LINUX_EINVAL;
    return requester > 0 && out->process == requester ? 1 : -LINUX_EPERM;
}

static uint32_t broker_slot_find(KernelBrokerSockets *pins, KernelObjects *objects, KernelObjectId description) {
    uint32_t slot = kernel_object_aux_slot(objects, description);
    if (!slot || slot > KERNEL_BROKER_SOCKETS) return 0;
    if (kernel_object_same(pins->slots[0][slot - 1u].description, description) ||
        kernel_object_same(pins->slots[1][slot - 1u].description, description))
        return slot;
    return 0;
}

static uint32_t broker_slot_ensure(KernelBrokerSockets *pins, KernelObjects *objects, KernelObjectId description) {
    uint32_t slot = broker_slot_find(pins, objects, description);
    if (slot) return slot;
    slot = KERNEL_SLOT_POOL_ALLOC(pins, pool, KERNEL_BROKER_SOCKETS);
    if (!slot) return 0;
    pins->slots[0][slot - 1u] = (KernelBrokerSocket){0};
    pins->slots[1][slot - 1u] = (KernelBrokerSocket){0};
    kernel_object_set_aux_slot(objects, description, slot);
    return slot;
}

int kernel_broker_socket_pin(KernelBrokerSockets *pins, KernelObjects *objects, int64_t key, int32_t pid,
                             KernelBrokerSocketRole role, uintptr_t socket, void (*drop)(uintptr_t)) {
    KernelObjectId description = {(uint32_t)key, (uint32_t)((uint64_t)key >> 32)};
    if (!description.index || description.index >= KERNEL_OBJECTS || pid <= 0) return -LINUX_EINVAL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        kernel_ptable_lock_word(objects->processes, &pins->lock);
        if (!kernel_object_held(objects, description, pid)) {
            kernel_ptable_unlock_word(&pins->lock);
            return -LINUX_ESTALE;
        }
        uint32_t idx = broker_slot_ensure(pins, objects, description);
        if (idx) {
            KernelBrokerSocket *slot = &pins->slots[role][idx - 1u];
            KernelBrokerSocket replaced = *slot;
            *slot = (KernelBrokerSocket){.description = description, .socket = socket};
            kernel_ptable_unlock_word(&pins->lock);
            if (kernel_object_valid(replaced.description)) drop(replaced.socket);
            return 0;
        }
        kernel_ptable_unlock_word(&pins->lock);
        if (attempt) return -LINUX_ENFILE;
        kernel_broker_socket_reap(pins, objects, drop);
    }
    return -LINUX_ENFILE;
}

int kernel_broker_socket_install(KernelBrokerSockets *pins, KernelObjects *objects, KernelObjectId description,
                                 KernelBrokerSocketRole role, uintptr_t socket, void (*drop)(uintptr_t)) {
    if (!description.index || description.index >= KERNEL_OBJECTS) return -LINUX_EINVAL;
    for (int attempt = 0; attempt < 2; ++attempt) {
        kernel_ptable_lock_word(objects->processes, &pins->lock);
        if (!kernel_object_live(objects, description)) {
            kernel_ptable_unlock_word(&pins->lock);
            return -LINUX_ESTALE;
        }
        uint32_t idx = broker_slot_ensure(pins, objects, description);
        if (idx) {
            KernelBrokerSocket *slot = &pins->slots[role][idx - 1u];
            KernelBrokerSocket replaced = *slot;
            *slot = (KernelBrokerSocket){.description = description, .socket = socket};
            kernel_ptable_unlock_word(&pins->lock);
            if (kernel_object_valid(replaced.description)) drop(replaced.socket);
            return 0;
        }
        kernel_ptable_unlock_word(&pins->lock);
        if (attempt) return -LINUX_ENFILE;
        kernel_broker_socket_reap(pins, objects, drop);
    }
    return -LINUX_ENFILE;
}

int kernel_broker_socket_copy(KernelBrokerSockets *pins, KernelObjects *objects, int64_t key, int32_t pid,
                              int (*copy)(uintptr_t socket, void *context), void *context) {
    KernelObjectId description = {(uint32_t)key, (uint32_t)((uint64_t)key >> 32)};
    if (!description.index || description.index >= KERNEL_OBJECTS || pid <= 0) return -LINUX_EINVAL;
    kernel_ptable_lock_word(objects->processes, &pins->lock);
    uint32_t idx = broker_slot_find(pins, objects, description);
    const KernelBrokerSocket *slot = idx ? &pins->slots[KERNEL_BROKER_SOCKET_DATA][idx - 1u] : NULL;
    int error = -LINUX_ESTALE;
    if (slot && kernel_object_same(slot->description, description) && kernel_object_held(objects, description, pid))
        error = copy(slot->socket, context);
    kernel_ptable_unlock_word(&pins->lock);
    return error;
}

void kernel_broker_socket_reap(KernelBrokerSockets *pins, KernelObjects *objects, void (*drop)(uintptr_t)) {
    for (;;) {
        uintptr_t retired[64];
        unsigned count = 0;
        int more = 0;
        kernel_ptable_lock_word(objects->processes, &pins->lock);
        KERNEL_SLOT_POOL_FOR_EACH(pins, pool, idx) {
            int any_live = 0;
            for (unsigned role = 0; role < 2; ++role) {
                KernelBrokerSocket *slot = &pins->slots[role][idx - 1u];
                if (!kernel_object_valid(slot->description)) continue;
                if (kernel_object_live(objects, slot->description)) {
                    any_live = 1;
                    continue;
                }
                if (count == sizeof(retired) / sizeof(*retired)) {
                    more = 1;
                    any_live = 1;
                    break;
                }
                retired[count++] = slot->socket;
                *slot = (KernelBrokerSocket){0};
            }
            if (!any_live) KERNEL_SLOT_POOL_FREE(pins, pool, idx);
            if (more) break;
        }
        kernel_ptable_unlock_word(&pins->lock);
        for (unsigned index = 0; index < count; ++index) drop(retired[index]);
        if (!more) break;
    }
}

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

int kernel_broker_hold_add(KernelBrokerHolds *holds, int64_t own, int64_t *id) { return hold_add(holds, own, id); }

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

int kernel_broker_hold_fetch(KernelBrokerHolds *holds, const KernelBrokerHost *host, void *context,
                             int64_t requester, int64_t id, int release, int64_t *handle) {
    int64_t own;
    int error = hold_find(holds, id, release, &own);
    if (error) return error;
    error = host->give(context, requester, own, handle);
    if (release) host->drop(context, own);
    return error;
}

int kernel_broker_hold_replace(KernelBrokerHolds *holds, const KernelBrokerHost *host, void *context,
                               int64_t id, int64_t replacement) {
    if (id <= 0) return -LINUX_EBADF;
    lock_holds(holds);
    unsigned slot = slot_of((uint64_t)id);
    int error = holds->slots[slot].id == (uint64_t)id ? 0 : -LINUX_EBADF;
    int64_t previous = -1;
    if (!error) {
        previous = holds->slots[slot].own;
        holds->slots[slot].own = replacement;
    }
    unlock_holds(holds);
    if (!error) host->drop(context, previous);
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
    case KERNEL_BROKER_FETCH:
        return kernel_broker_hold_fetch(holds, host, context, requester, request.handle,
                                        (request.reserved & KERNEL_BROKER_FETCH_RELEASE) != 0, handle);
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

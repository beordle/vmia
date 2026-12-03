// The broker's requests (broker.h): their form, and the membership of every process they name.

#include "broker.h"
#include "errno_map.h"
#include "host_memory.h"

#include <stdlib.h>
#include <string.h>

KernelBrokerRequest kernel_broker_request(unsigned operation, int64_t process, int64_t handle) {
    return (KernelBrokerRequest){.magic = KERNEL_BROKER_MAGIC, .version = KERNEL_BROKER_VERSION,
                                 .operation = (uint16_t)operation, .process = process, .handle = handle};
}

void kernel_broker_objects_init(KernelBrokerObjects *objects) {
    *objects = (KernelBrokerObjects){0};
    kernel_mutex_init(&objects->lock);
}

// Where the kept object of `key` is, or objects->count. Under the table's lock.
static size_t find_object(const KernelBrokerObjects *objects, uint64_t key) {
    for (size_t index = 0; index < objects->count; ++index)
        if (objects->kept[index].key == key) return index;
    return objects->count;
}

// OBJECT_NEW, OBJECT_OPEN and OBJECT_DROP for a member (checked already).
static int32_t serve_object(const KernelBrokerHost *host, void *context, int64_t requester,
                            const KernelBrokerRequest *request, int64_t *handle) {
    KernelBrokerObjects *objects = host->objects;
    uint64_t key = (uint64_t)request->handle;
    if (!objects || !host->give) return -LINUX_ENOSYS;
    if (!key || request->process || (request->operation != KERNEL_BROKER_OBJECT_NEW && request->reserved))
        return -LINUX_EINVAL;
    kernel_mutex_lock(&objects->lock);
    size_t index = find_object(objects, key);
    int found = index < objects->count, error = 0;
    int64_t made;
    switch (request->operation) {
    case KERNEL_BROKER_OBJECT_NEW:
        if (found) {
            error = -LINUX_EEXIST;
            break;
        }
        if (objects->count == objects->capacity) {
            size_t capacity = objects->capacity ? 2 * objects->capacity : 64;
            void *kept = realloc(objects->kept, capacity * sizeof(*objects->kept));
            if (!kept) {
                error = -LINUX_ENOMEM;
                break;
            }
            objects->kept = kept;
            objects->capacity = capacity;
        }
        if ((error = host_memory_create(request->reserved, &made))) break;
        if ((error = host->give(context, requester, made, handle))) {
            host_memory_close(made);
            break;
        }
        objects->kept[objects->count].key = key;
        objects->kept[objects->count++].handle = made;
        break;
    case KERNEL_BROKER_OBJECT_OPEN:
        error = found ? host->give(context, requester, objects->kept[index].handle, handle) : -LINUX_ENOENT;
        break;
    default: // KERNEL_BROKER_OBJECT_DROP
        if (!found) {
            error = -LINUX_ENOENT;
            break;
        }
        host_memory_close(objects->kept[index].handle);
        objects->kept[index] = objects->kept[--objects->count];
        break;
    }
    kernel_mutex_unlock(&objects->lock);
    return error;
}

static int32_t serve(const KernelBrokerHost *host, void *context, int64_t requester, const void *message, size_t size,
                     uint32_t *flags, int64_t *handle) {
    KernelBrokerRequest request;
    if (size != sizeof(request)) return -LINUX_EINVAL;
    memcpy(&request, message, sizeof(request));
    if (request.magic != KERNEL_BROKER_MAGIC || request.version != KERNEL_BROKER_VERSION) return -LINUX_EINVAL;
    int object = request.operation >= KERNEL_BROKER_OBJECT_NEW && request.operation <= KERNEL_BROKER_OBJECT_DROP;
    if (request.operation != KERNEL_BROKER_IMPORT && !object) return -LINUX_ENOSYS;
    if (!object && request.reserved) return -LINUX_EINVAL;
    // The sender first: a process outside the instance learns nothing about the one it names.
    int error = requester > 0 ? host->member(context, requester) : -LINUX_EPERM;
    if (error) return error == -LINUX_ESRCH ? -LINUX_EPERM : error;
    if (object) return serve_object(host, context, requester, &request, handle);
    if (request.process <= 0) return -LINUX_ESRCH;
    if ((error = host->member(context, request.process))) return error;
    if (request.handle < 0) return -LINUX_EBADF;
    return host->import(context, requester, request.process, request.handle, handle, flags);
}

void kernel_broker_serve(const KernelBrokerHost *host, void *context, int64_t requester, const void *message,
                         size_t size, KernelBrokerReply *reply, int64_t *handle) {
    *handle = -1;
    *reply = (KernelBrokerReply){.handle = -1};
    reply->error = serve(host, context, requester, message, size, &reply->flags, handle);
    if (reply->error) *handle = -1;
    else reply->handle = *handle;
}

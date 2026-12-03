// The broker's requests (broker.h): their form, and the membership of every process they name.

#include "broker.h"
#include "errno_map.h"

#include <string.h>

KernelBrokerRequest kernel_broker_request(unsigned operation, int64_t process, int64_t handle) {
    return (KernelBrokerRequest){.magic = KERNEL_BROKER_MAGIC, .version = KERNEL_BROKER_VERSION,
                                 .operation = (uint16_t)operation, .process = process, .handle = handle};
}

static int32_t serve(const KernelBrokerHost *host, void *context, int64_t requester, const void *message, size_t size,
                     uint32_t *flags, int64_t *handle) {
    KernelBrokerRequest request;
    if (size != sizeof(request)) return -LINUX_EINVAL;
    memcpy(&request, message, sizeof(request));
    if (request.magic != KERNEL_BROKER_MAGIC || request.version != KERNEL_BROKER_VERSION || request.reserved)
        return -LINUX_EINVAL;
    if (request.operation != KERNEL_BROKER_IMPORT && request.operation != KERNEL_BROKER_ADOPT) return -LINUX_ENOSYS;
    if (request.operation == KERNEL_BROKER_ADOPT && !host->adopt) return -LINUX_ENOSYS;
    // The sender first: a process outside the instance learns nothing about the one it names.
    int error = requester > 0 ? host->member(context, requester) : -LINUX_EPERM;
    if (error) return error == -LINUX_ESRCH ? -LINUX_EPERM : error;
    if (request.process <= 0) return -LINUX_ESRCH;
    if ((error = host->member(context, request.process))) return error;
    if (request.operation == KERNEL_BROKER_ADOPT) return host->adopt(context, requester, request.process);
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

// The instance broker's requests (core/broker.h): every request is checked before the host sees
// it, the requester's membership first, then the process it names. A fake host: members are host
// processes 100..199.

#include "broker.h"
#include "check.h"
#include "errno_map.h"

#include <string.h>

typedef struct {
    int imports, adopts;
    int64_t requester, source, handle;
} Calls;

static int member(void *context, int64_t process) {
    (void)context;
    return process >= 100 && process < 200 ? 0 : -LINUX_ESRCH;
}

static int import(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out, uint32_t *flags) {
    Calls *calls = context;
    ++calls->imports;
    calls->requester = requester, calls->source = source, calls->handle = handle;
    if (handle == 99) return -LINUX_EBADF;
    *out = 1000 + handle;
    *flags = KERNEL_BROKER_REOPENED;
    return 0;
}

static int adopt(void *context, int64_t requester, int64_t process) {
    Calls *calls = context;
    ++calls->adopts;
    calls->requester = requester, calls->source = process;
    return 0;
}

static const KernelBrokerHost host = {.member = member, .import = import, .adopt = adopt};
static const KernelBrokerHost host_without_adopt = {.member = member, .import = import};

static int32_t serve(const KernelBrokerHost *with, Calls *calls, int64_t requester, const void *message, size_t size,
                     KernelBrokerReply *reply, int64_t *handle) {
    kernel_broker_serve(with, calls, requester, message, size, reply, handle);
    if (reply->error) {
        CHECK_EQ(*handle, -1);
        CHECK_EQ(reply->handle, -1);
    }
    return reply->error;
}

// A request that is not one: refused before anything is looked at.
static void check_form(void) {
    Calls calls = {0};
    KernelBrokerReply reply;
    int64_t handle;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_IMPORT, 101, 3);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request) - 1, &reply, &handle), -LINUX_EINVAL);
    KernelBrokerRequest bad = request;
    bad.magic ^= 1;
    CHECK_EQ(serve(&host, &calls, 100, &bad, sizeof(bad), &reply, &handle), -LINUX_EINVAL);
    bad = request, bad.version = KERNEL_BROKER_VERSION + 1;
    CHECK_EQ(serve(&host, &calls, 100, &bad, sizeof(bad), &reply, &handle), -LINUX_EINVAL);
    bad = request, bad.reserved = 1;
    CHECK_EQ(serve(&host, &calls, 100, &bad, sizeof(bad), &reply, &handle), -LINUX_EINVAL);
    bad = request, bad.operation = 77;
    CHECK_EQ(serve(&host, &calls, 100, &bad, sizeof(bad), &reply, &handle), -LINUX_ENOSYS);
    bad = kernel_broker_request(KERNEL_BROKER_ADOPT, 101, 0);
    CHECK_EQ(serve(&host_without_adopt, &calls, 100, &bad, sizeof(bad), &reply, &handle), -LINUX_ENOSYS);
    CHECK_EQ(calls.imports + calls.adopts, 0);
}

// Membership: a sender outside the instance is refused whatever it names; a process outside it is
// as good as unknown.
static void check_membership(void) {
    Calls calls = {0};
    KernelBrokerReply reply;
    int64_t handle;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_IMPORT, 101, 3);
    CHECK_EQ(serve(&host, &calls, 7, &request, sizeof(request), &reply, &handle), -LINUX_EPERM);
    CHECK_EQ(serve(&host, &calls, 0, &request, sizeof(request), &reply, &handle), -LINUX_EPERM);
    CHECK_EQ(serve(&host, &calls, -1, &request, sizeof(request), &reply, &handle), -LINUX_EPERM);
    request.process = 0;
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_ESRCH);
    request.process = 250;
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_ESRCH);
    request = kernel_broker_request(KERNEL_BROKER_ADOPT, 250, 0);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_ESRCH);
    request = kernel_broker_request(KERNEL_BROKER_IMPORT, 101, -1);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_EBADF);
    CHECK_EQ(calls.imports + calls.adopts, 0);
}

// What passes reaches the host as sent, and the host's answer travels back.
static void check_served(void) {
    Calls calls = {0};
    KernelBrokerReply reply;
    int64_t handle;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_IMPORT, 101, 3);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(calls.imports, 1);
    CHECK_EQ(calls.requester, 100);
    CHECK_EQ(calls.source, 101);
    CHECK_EQ(calls.handle, 3);
    CHECK_EQ(handle, 1003);
    CHECK_EQ(reply.handle, 1003);
    CHECK_EQ(reply.flags, KERNEL_BROKER_REOPENED);
    request.handle = 99;
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_EBADF);
    request = kernel_broker_request(KERNEL_BROKER_ADOPT, 150, 0);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(calls.adopts, 1);
    CHECK_EQ(calls.source, 150);
    CHECK_EQ(handle, -1);
}

int main(void) {
    check_form();
    check_membership();
    check_served();
    return check_result();
}

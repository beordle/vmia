// The instance broker's requests (core/instance/broker.h): every request is checked before the host sees
// it, the requester's membership first, then the process it names; held handles are kept until a
// fetch that releases them or a release. A fake host: members are host processes 100..199.

#include "core/instance/broker.h"
#include "check.h"
#include "linux_errno.h"

#include <string.h>

typedef struct {
    int imports;
    int64_t requester, source, handle;
    int takes, gives, drops;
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

// The broker's copy of a handle h is 5000 + h (of a received one, the received value); a member's
// copy of the broker's c is c + 10000.
static int take(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own) {
    Calls *calls = context;
    (void)requester;
    if (handle == 99) return -LINUX_EBADF;
    ++calls->takes;
    *own = received >= 0 ? received : 5000 + handle;
    return 0;
}

static int give(void *context, int64_t requester, int64_t own, int64_t *out) {
    Calls *calls = context;
    (void)requester;
    ++calls->gives;
    *out = own + 10000;
    return 0;
}

static void drop(void *context, int64_t own) {
    (void)own;
    ++((Calls *)context)->drops;
}

static const KernelBrokerHost host = {.member = member, .import = import, .take = take, .give = give, .drop = drop};
static KernelBrokerHolds holds;

static int32_t serve(const KernelBrokerHost *with, Calls *calls, int64_t requester, const void *message, size_t size,
                     KernelBrokerReply *reply, int64_t *handle) {
    kernel_broker_serve(with, calls, &holds, requester, message, size, -1, reply, handle);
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
    CHECK_EQ(calls.imports, 0);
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
    request = kernel_broker_request(KERNEL_BROKER_IMPORT, 101, -1);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_EBADF);
    CHECK_EQ(calls.imports, 0);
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
    CHECK_EQ(handle, -1);
    CHECK_EQ(reply.handle, -1);
}

// HOLD, FETCH and RELEASE: only the requester's own handles are held; any member fetches; a
// release or a releasing fetch closes the broker's copy, after which the id finds nothing.
static void check_holds(void) {
    Calls calls = {0};
    KernelBrokerReply reply;
    int64_t handle;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_HOLD, 101, 3);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), -LINUX_EPERM); // not its own
    request.process = 100;
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(handle, -1); // the id is no handle
    int64_t id = reply.handle;
    CHECK(id > 0);
    CHECK_EQ(calls.takes, 1);
    // A handle that travels with the request.
    kernel_broker_serve(&host, &calls, &holds, 100, &request, sizeof(request), 42, &reply, &handle);
    CHECK_EQ(reply.error, 0);
    int64_t second = reply.handle;
    CHECK(second > 0 && second != id);

    request = kernel_broker_request(KERNEL_BROKER_FETCH, 0, id);
    CHECK_EQ(serve(&host, &calls, 150, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(handle, 15003);
    CHECK_EQ(calls.drops, 0); // still held
    request.reserved = KERNEL_BROKER_FETCH_RELEASE;
    CHECK_EQ(serve(&host, &calls, 150, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(calls.drops, 1);
    CHECK_EQ(serve(&host, &calls, 150, &request, sizeof(request), &reply, &handle), -LINUX_EBADF);
    request.reserved = 2;
    CHECK_EQ(serve(&host, &calls, 150, &request, sizeof(request), &reply, &handle), -LINUX_EINVAL);

    request = kernel_broker_request(KERNEL_BROKER_RELEASE, 0, second);
    CHECK_EQ(serve(&host, &calls, 7, &request, sizeof(request), &reply, &handle), -LINUX_EPERM); // not a member
    CHECK_EQ(serve(&host, &calls, 120, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(calls.drops, 2);
    CHECK_EQ(serve(&host, &calls, 120, &request, sizeof(request), &reply, &handle), -LINUX_EBADF);
    request = kernel_broker_request(KERNEL_BROKER_FETCH, 0, second);
    CHECK_EQ(serve(&host, &calls, 120, &request, sizeof(request), &reply, &handle), -LINUX_EBADF);

    // The broker's own process lets go of a hold directly.
    request = kernel_broker_request(KERNEL_BROKER_HOLD, 100, 4);
    CHECK_EQ(serve(&host, &calls, 100, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(kernel_broker_hold_release(&holds, &host, &calls, reply.handle), 0);
    CHECK_EQ(kernel_broker_hold_release(&holds, &host, &calls, reply.handle), -LINUX_EBADF);
    CHECK_EQ(calls.drops, 3);

    // Full: ENOBUFS, and the copy taken for it is closed again.
    Calls filling = {0};
    request = kernel_broker_request(KERNEL_BROKER_HOLD, 100, 5);
    for (int index = 0; index < KERNEL_BROKER_HOLDS; ++index)
        CHECK_EQ(serve(&host, &filling, 100, &request, sizeof(request), &reply, &handle), 0);
    CHECK_EQ(serve(&host, &filling, 100, &request, sizeof(request), &reply, &handle), -LINUX_ENOBUFS);
    CHECK_EQ(filling.drops, 1);

    // Without holds, the operations are unknown.
    KernelBrokerHost bare = {.member = member, .import = import};
    kernel_broker_serve(&bare, &calls, NULL, 100, &request, sizeof(request), -1, &reply, &handle);
    CHECK_EQ(reply.error, -LINUX_ENOSYS);
}

int main(void) {
    check_form();
    check_membership();
    check_served();
    check_holds();
    return check_result();
}

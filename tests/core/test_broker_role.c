// The broker as a role (core/instance/broker_role.h), over a fake host: the in-process transport
// serves the members' calls with the checks of the wire (an import names a live process of the
// instance, holds are kept and fetched, a socket is only pinned for a description its sender
// holds), the instance's lifetime follows pid 1's host process, and pid 1's terminal stops are
// followed once each.
//
// The broker's own host process is 100, which runs guest pids 1 and 2 (one host process for every
// guest process, as in window mode); 200 runs pid 3, which an in-process broker does not count as
// a member.

#include "core/instance/broker_role.h"
#include "core/instance/instance.h"
#include "check.h"
#include "errno_map.h"

#include <string.h>

static KernelInstanceShared shared;
static KernelLocalInstance local;
static KernelBroker role;

typedef struct {
    int gives, drops, closed;
} Calls;
static Calls calls;

static int member(void *context, int64_t process) {
    (void)context;
    return process == 100 ? 0 : -LINUX_ESRCH;
}

// A duplicate of handle h is h + 1000.
static int import(void *context, int64_t requester, int64_t source, int64_t handle, int64_t *out, uint32_t *flags) {
    (void)context, (void)requester, (void)source, (void)flags;
    *out = handle + 1000;
    return 0;
}

static int take(void *context, int64_t requester, int64_t handle, int64_t received, int64_t *own) {
    (void)context, (void)requester, (void)received;
    *own = handle + 1000;
    return 0;
}

static int give(void *context, int64_t requester, int64_t own, int64_t *out) {
    (void)context, (void)requester;
    ++calls.gives;
    *out = own + 1000;
    return 0;
}

static void drop(void *context, int64_t own) {
    (void)context, (void)own;
    ++calls.drops;
}

static void close_socket(uintptr_t socket) {
    (void)socket;
    ++calls.closed;
}

static const KernelBrokerHost host = {.member = member, .import = import, .take = take, .give = give, .drop = drop};

static void setup(void) {
    memset(&shared, 0, sizeof(shared));
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, NULL, NULL, NULL), 0);
    KernelProcessTable *table = local.instance.processes;
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, 17, 100, 100, "init"), 1);
    CHECK_EQ(kernel_ptable_add_child(table, 0, 1, 17, 100, 0), 2);
    CHECK_EQ(kernel_ptable_add_child(table, 0, 1, 17, 200, 0), 3);
    local.processes.self = 1;
    kernel_broker_init(&role, &local.instance, &host, NULL, close_socket, 100);
    role.first = 100;
    kernel_broker_inprocess_install(&role, &local.instance);
    calls = (Calls){0};
}

// The members are the role's, and reach it with the broker's own host process as the sender.
static void check_handles(void) {
    Instance *instance = &local.instance;
    CHECK(instance->broker == &role);
    int64_t out;
    CHECK_EQ(instance->import_handle(instance, 2, 5, &out), 0);
    CHECK_EQ(out, 1005);
    // A process of the instance that runs in another host process is not a member here.
    CHECK_EQ(instance->import_handle(instance, 3, 5, &out), -LINUX_ESRCH);
    CHECK_EQ(out, -1);
    CHECK_EQ(instance->import_handle(instance, 9, 5, &out), -LINUX_ESRCH);

    int64_t id;
    CHECK_EQ(instance->hold_handle(instance, 7, &id), 0);
    CHECK(id > 0);
    CHECK_EQ(instance->fetch_handle(instance, id, 0, &out), 0);
    CHECK_EQ(out, 2007); // a copy of the broker's own copy
    CHECK_EQ(calls.drops, 0);
    CHECK_EQ(instance->fetch_handle(instance, id, 1, &out), 0);
    CHECK_EQ(calls.drops, 1);
    CHECK_EQ(instance->fetch_handle(instance, id, 0, &out), -LINUX_EBADF);
    CHECK_EQ(out, -1);
    CHECK_EQ(instance->hold_handle(instance, 8, &id), 0);
    CHECK_EQ(instance->release_handle(instance, id), 0);
    CHECK_EQ(instance->release_handle(instance, id), -LINUX_EBADF);
    CHECK_EQ(calls.drops, 2);
    CHECK_EQ(kernel_broker_release_own(&role, id), -LINUX_EBADF);
}

// A socket is pinned only for a description its sender's process holds: the broker's copy is
// closed again otherwise, and nothing is there to fetch.
static void check_sockets(void) {
    Instance *instance = &local.instance;
    KernelObjectId nobody = {.index = 5, .generation = 1};
    int closed = calls.closed;
    CHECK_EQ(instance->pin_socket(instance, nobody, 40), -LINUX_ESTALE);
    CHECK_EQ(instance->export_socket(instance, nobody, 41), -LINUX_ESTALE);
    CHECK_EQ(calls.closed, closed + 2);
    uintptr_t socket;
    CHECK_EQ(instance->fetch_socket(instance, nobody, &socket), -LINUX_ESTALE);
    CHECK_EQ(socket, (uintptr_t)-1);
    instance->reap_sockets(instance);
    // Without a proxy the broker does not dial: the member makes the handshake itself.
    KernelNetEndpoint destination = {0};
    CHECK_EQ(instance->dial(instance, nobody, 1, KERNEL_SOCKS5_CONNECT, 2 /* AF_INET */, &destination), -LINUX_ESTALE);
}

// The instance's lifetime: pid 1's host process ending ends it; the others are ended by the host,
// but for the broker's own.
static int64_t ended[8];
static unsigned ends;
static void end(void *context, int64_t member) {
    (void)context;
    if (ends < 8) ended[ends++] = member;
}

static void check_lifetime(void) {
    ends = 0;
    kernel_broker_end_members(&role, end, NULL);
    CHECK_EQ(ends, 1);
    CHECK_EQ(ended[0], 200);
    int member = 9, first = 7 << 8;
    CHECK_EQ(kernel_broker_gone(&role, 200, &member, 0, 0), 0);
    CHECK_EQ(member, 9);
    CHECK_EQ(kernel_broker_gone(&role, 100, &first, 0, 0), 1);
    CHECK_EQ(first, 7 << 8); // no reboot: pid 1's own status
}

// A terminal stop of pid 1 is followed once; another kind of stop is not; a continue resets it.
static void check_follow(void) {
    setup();
    KernelProcessTable *table = local.instance.processes;
    CHECK_EQ(kernel_broker_follow(&role), 0);
    kernel_ptable_stopped(table, 1, 20); // SIGTSTP
    CHECK_EQ(kernel_broker_follow(&role), 20);
    CHECK_EQ(kernel_broker_follow(&role), 0);
    kernel_ptable_stopped(table, 1, 0);
    CHECK_EQ(kernel_broker_follow(&role), 0);
    kernel_ptable_stopped(table, 1, 19); // SIGSTOP: the caller's shell is not told
    CHECK_EQ(kernel_broker_follow(&role), 0);
    kernel_ptable_stopped(table, 1, 0);
    kernel_ptable_stopped(table, 1, 22); // SIGTTOU
    CHECK_EQ(kernel_broker_follow(&role), 22);
    kernel_local_instance_destroy(&local);
}

int main(void) {
    setup();
    check_handles();
    check_sockets();
    check_lifetime();
    kernel_local_instance_destroy(&local);
    check_follow();
    return check_result();
}

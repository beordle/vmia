// The instance broker as a role (broker_role.h): what every broker holds and does, once.

#include "core/instance/broker_role.h"
#include "core/instance/instance.h"
#include "core/instance/object.h"
#include "core/net/socket_state.h"
#include "core/linux_errno.h"

#include <string.h>

// Linux's numbers, which the process table records.
enum { SIGTSTP_ = 20, SIGTTIN_ = 21, SIGTTOU_ = 22 };

void kernel_broker_init(KernelBroker *broker, Instance *instance, const KernelBrokerHost *host, void *context,
                        void (*close_socket)(uintptr_t socket), int64_t self) {
    memset(broker, 0, sizeof(*broker));
    broker->instance = instance;
    broker->host = host;
    broker->context = context;
    broker->close_socket = close_socket;
    broker->self = self;
}

// The dialer's lock: requests start dials on their threads, the host's loop steps them. Each hold
// is a few nonblocking socket calls.
static void lock_dials(KernelBroker *broker) {
    uint32_t free_word = 0;
    while (!atomic_compare_exchange_weak(&broker->dial_lock, &free_word, 1)) free_word = 0;
}

static void unlock_dials(KernelBroker *broker) { atomic_store(&broker->dial_lock, 0); }

const char *kernel_broker_set_egress(KernelBroker *broker, const char *setting, const KernelDialerHost *dial_host) {
    const char *message = kernel_egress_parse(setting, &broker->egress);
    if (message) broker->egress.action = KERNEL_EGRESS_REFUSE;
    broker->dial_host = *dial_host;
    broker->dial_host.done = kernel_broker_dial_done;
    broker->dials = broker->egress.action == KERNEL_EGRESS_PROXY;
    kernel_dialer_init(&broker->dialer, &broker->dial_host, broker, broker->dials ? &broker->egress.proxy : NULL);
    return message;
}

// With the dial lock held: the dialer calls it from a step or a start.
void kernel_broker_dial_done(void *context, const KernelDialEnd *end) {
    KernelBroker *broker = context;
    KernelDialEnd ended = *end;
    // A connection is the description's data socket; a UDP association's, its control socket.
    KernelBrokerSocketRole role =
        end->command == KERNEL_SOCKS5_UDP_ASSOCIATE ? KERNEL_BROKER_SOCKET_CONTROL : KERNEL_BROKER_SOCKET_DATA;
    if (!ended.error && (ended.error = kernel_broker_socket_install(&broker->sockets, broker->instance->objects,
                                                                   end->description, role, end->socket,
                                                                   broker->close_socket)))
        broker->close_socket(end->socket);
    kernel_socket_dial_publish(broker->instance, &ended);
}

// The guest process that holds what host process `sender` holds: the lowest pid it runs, which is
// the one its holds are recorded under (a vfork child's parent; in-process, the root).
static int32_t holder_of(KernelBroker *broker, int64_t sender) {
    return kernel_ptable_pid_of_host(broker->instance->processes, sender);
}

int kernel_broker_dial(KernelBroker *broker, int64_t sender, KernelObjectId description, const KernelDialRequest *dial) {
    int error = sender > 0 ? broker->host->member(broker->context, sender) : -LINUX_EPERM;
    if (error) return error == -LINUX_ESRCH ? -LINUX_EPERM : error;
    int32_t pid = holder_of(broker, sender);
    if (pid <= 0 || !kernel_object_held(broker->instance->objects, description, pid)) return -LINUX_ESTALE;
    lock_dials(broker);
    error = kernel_dialer_start(&broker->dialer, description, dial->serial, dial->command, dial->family,
                                &dial->destination);
    unlock_dials(broker);
    if (!error && broker->wake) broker->wake(broker);
    return error;
}

size_t kernel_broker_dial_waits(KernelBroker *broker, KernelDialerWait *out, size_t capacity) {
    lock_dials(broker);
    size_t count = kernel_dialer_waits(&broker->dialer, out, capacity);
    unlock_dials(broker);
    return count;
}

void kernel_broker_dial_step(KernelBroker *broker, uintptr_t socket) {
    lock_dials(broker);
    kernel_dialer_step(&broker->dialer, socket);
    unlock_dials(broker);
}

static int description_live(void *context, KernelObjectId description) { return kernel_object_live(context, description); }

void kernel_broker_reap(KernelBroker *broker) {
    kernel_broker_socket_reap(&broker->sockets, broker->instance->objects, broker->close_socket);
    lock_dials(broker);
    kernel_dialer_reap(&broker->dialer, description_live, broker->instance->objects);
    unlock_dials(broker);
}

int kernel_broker_socket(KernelBroker *broker, int64_t sender, const KernelBrokerRequest *request, uintptr_t received,
                         int *kept, int (*copy)(uintptr_t socket, void *context), void *copy_context) {
    *kept = 0;
    int error = sender > 0 ? broker->host->member(broker->context, sender) : -LINUX_EPERM;
    if (error) return error;
    int32_t pid = holder_of(broker, sender);
    switch (request->operation) {
    case KERNEL_BROKER_PIN_SOCKET:
    case KERNEL_BROKER_EXPORT_SOCKET: {
        if (received == (uintptr_t)-1) return -LINUX_EBADF;
        KernelBrokerSocketRole role =
            request->operation == KERNEL_BROKER_PIN_SOCKET ? KERNEL_BROKER_SOCKET_CONTROL : KERNEL_BROKER_SOCKET_DATA;
        error = kernel_broker_socket_pin(&broker->sockets, broker->instance->objects, request->handle, pid, role,
                                         received, broker->close_socket);
        *kept = !error;
        return error;
    }
    case KERNEL_BROKER_FETCH_SOCKET:
        return kernel_broker_socket_copy(&broker->sockets, broker->instance->objects, request->handle, pid, copy,
                                         copy_context);
    case KERNEL_BROKER_REAP_SOCKETS: kernel_broker_reap(broker); return 0;
    default: return -LINUX_EOPNOTSUPP;
    }
}

int kernel_broker_release_own(KernelBroker *broker, int64_t id) {
    return kernel_broker_hold_release(&broker->holds, broker->host, broker->context, id);
}

int kernel_broker_gone(KernelBroker *broker, int64_t host, int *status, uint64_t user_ns, uint64_t system_ns) {
    kernel_instance_process_gone(broker->instance, host, *status, user_ns, system_ns);
    if (host != broker->first) return 0;
    int reboot = broker->instance->processes ? kernel_ptable_rebooted(broker->instance->processes) : 0;
    if (reboot) *status = reboot; // a wait status: killed by that signal, without a core
    return 1;
}

void kernel_broker_end_members(KernelBroker *broker, void (*end)(void *context, int64_t host), void *context) {
    KernelProcessTable *table = broker->instance->processes;
    enum { BATCH = 256 };
    int32_t ids[BATCH];
    for (int32_t after = 0;;) {
        int count = kernel_ptable_list(table, after, 0, ids, BATCH);
        for (int index = 0; index < count; ++index) {
            KernelPidRecord record;
            if (!kernel_ptable_get(table, ids[index], &record) && record.host && record.host != broker->self)
                end(context, record.host);
        }
        if (count < BATCH) break;
        after = ids[count - 1] + 1;
    }
}

int kernel_broker_follow(KernelBroker *broker) {
    KernelProcessTable *table = broker->instance->processes;
    int32_t first = kernel_ptable_pid_of_host(table, broker->first);
    int stop = first > 0 ? kernel_ptable_stop_signal(table, first) : 0;
    if (stop != SIGTSTP_ && stop != SIGTTIN_ && stop != SIGTTOU_) {
        broker->followed = 0;
        return 0;
    }
    if (broker->followed) return 0;
    broker->followed = 1;
    return stop;
}

// ---- The in-process transport -------------------------------------------------------------------

static KernelBroker *broker_of(Instance *instance) { return instance->broker; }

// One request served as the broker serves a message: the same checks, with the broker's own host
// process as the sender. *handle: what IMPORT and FETCH made.
static int serve(KernelBroker *broker, const KernelBrokerRequest *request, int64_t *value, int64_t *handle) {
    KernelBrokerReply reply;
    int64_t made = -1;
    kernel_broker_serve(broker->host, broker->context, &broker->holds, broker->self, request, sizeof(*request), -1,
                        &reply, &made);
    if (value) *value = reply.handle;
    if (handle) *handle = made;
    else if (made >= 0) broker->host->drop(broker->context, made);
    return reply.error;
}

static int inprocess_import(Instance *instance, int32_t from, int64_t handle, int64_t *out) {
    *out = -1;
    int64_t source;
    int error = kernel_instance_process_host(instance, from, &source);
    if (error) return error;
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_IMPORT, source, handle);
    error = serve(broker_of(instance), &request, NULL, out);
    if (error) *out = -1;
    return error;
}

static int inprocess_hold(Instance *instance, int64_t handle, int64_t *id) {
    KernelBroker *broker = broker_of(instance);
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_HOLD, broker->self, handle);
    int64_t value;
    int error = serve(broker, &request, &value, NULL);
    if (!error) *id = value;
    return error;
}

static int inprocess_fetch(Instance *instance, int64_t id, int release, int64_t *out) {
    KernelBroker *broker = broker_of(instance);
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_FETCH, broker->self, id);
    request.reserved = release ? KERNEL_BROKER_FETCH_RELEASE : 0;
    int error = serve(broker, &request, NULL, out);
    if (error) *out = -1;
    return error;
}

static int inprocess_release(Instance *instance, int64_t id) {
    KernelBroker *broker = broker_of(instance);
    KernelBrokerRequest request = kernel_broker_request(KERNEL_BROKER_RELEASE, broker->self, id);
    return serve(broker, &request, NULL, NULL);
}

// PIN and EXPORT: the broker keeps a copy of the member's socket, as the one that travels in a
// process transport's message; the member keeps its own.
static int give_socket(Instance *instance, unsigned operation, KernelObjectId description, uintptr_t socket) {
    KernelBroker *broker = broker_of(instance);
    KernelBrokerRequest request = kernel_broker_request(operation, broker->self, kernel_broker_socket_key(description));
    int64_t copy;
    int error = broker->host->give(broker->context, broker->self, (int64_t)socket, &copy);
    if (error) return error;
    int kept;
    error = kernel_broker_socket(broker, broker->self, &request, (uintptr_t)copy, &kept, NULL, NULL);
    if (!kept) broker->close_socket((uintptr_t)copy);
    return error;
}

static int inprocess_pin_socket(Instance *instance, KernelObjectId description, uintptr_t socket) {
    return give_socket(instance, KERNEL_BROKER_PIN_SOCKET, description, socket);
}

static int inprocess_export_socket(Instance *instance, KernelObjectId description, uintptr_t socket) {
    return give_socket(instance, KERNEL_BROKER_EXPORT_SOCKET, description, socket);
}

typedef struct {
    KernelBroker *broker;
    int64_t copy;
} SocketCopy;

static int copy_socket(uintptr_t socket, void *context) {
    SocketCopy *copy = context;
    return copy->broker->host->give(copy->broker->context, copy->broker->self, (int64_t)socket, &copy->copy);
}

static int inprocess_fetch_socket(Instance *instance, KernelObjectId description, uintptr_t *socket) {
    KernelBroker *broker = broker_of(instance);
    KernelBrokerRequest request =
        kernel_broker_request(KERNEL_BROKER_FETCH_SOCKET, broker->self, kernel_broker_socket_key(description));
    SocketCopy copy = {broker, -1};
    int kept;
    int error = kernel_broker_socket(broker, broker->self, &request, (uintptr_t)-1, &kept, copy_socket, &copy);
    *socket = error ? (uintptr_t)-1 : (uintptr_t)copy.copy;
    return error;
}

static int inprocess_dial(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command,
                          unsigned family, const KernelNetEndpoint *destination) {
    KernelBroker *broker = broker_of(instance);
    KernelDialRequest dial = {.serial = serial, .family = (uint16_t)family, .command = (uint16_t)command};
    if (destination) dial.destination = *destination;
    return kernel_broker_dial(broker, broker->self, description, &dial);
}

static void inprocess_reap_sockets(Instance *instance) { kernel_broker_reap(broker_of(instance)); }

void kernel_broker_inprocess_install(KernelBroker *broker, Instance *instance) {
    instance->broker = broker;
    instance->import_handle = inprocess_import;
    instance->hold_handle = inprocess_hold;
    instance->fetch_handle = inprocess_fetch;
    instance->release_handle = inprocess_release;
    instance->pin_socket = inprocess_pin_socket;
    instance->export_socket = inprocess_export_socket;
    instance->fetch_socket = inprocess_fetch_socket;
    instance->dial = inprocess_dial;
    instance->reap_sockets = inprocess_reap_sockets;
}

#ifndef ELF_RUNTIME_DARWIN_INSTANCE_SERVICE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_SERVICE_H

// An instance's service on a Darwin host (refactor/06-hosts.md, section 6.4): what its workers ask
// on their broker channel (process.h, WORKER_BROKER_FD) because they do not do it themselves: the
// guest's host directories (rootfs.h), the names of its Unix sockets (local_namespace.h), and its
// jobs (instance_jobs.h): the instance's shared records, its terminals and serial ports, the
// handles it holds, the connections it makes through the proxy.
//
// Two transports, one service. On macOS the supervisor (instance.c) serves it in its own process,
// beside the workers it spawns, which the App Sandbox keeps from the host's files. A worker on a
// host that creates no process (host_abilities.h; iOS) runs it in a thread of its own host process
// (instance_service_start), and talks to it on the same channel with the same messages: the worker's
// code is the same either way.

#include "instance_jobs.h"
#include "local_namespace.h"
#include "rootfs.h"
#include "serial.h"

#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct InstanceService {
    Rootfs root;
    LocalNamespace local;
    int local_ready; // the guest's Unix sockets have their host directory
    InstanceJobs jobs;
    // The broker channel: [0] the service's end, [1] its members' (the workers'), which a supervisor
    // hands each worker it spawns and an in-process worker uses itself.
    int broker[2];
    // What the dials wait for, from instance_service_waits to instance_service_step.
    KernelDialerWait dials[KERNEL_DIALS];
    size_t dialing;
    // The thread transport (instance_service_start): the thread, and the pipe that stops it.
    pthread_t thread;
    int thread_started;
    int stop[2];
} InstanceService;

// What the service holds: the guest's root and the other host directories `rootfs` names, with
// /tmp in `scratch` (NULL: a private directory the service makes and removes), the guest's Unix
// socket names below a private directory in `sockets` (NULL: /tmp), the serial ports `serial`
// authorized (NULL: none), and the proxy of egress setting `egress` (core/net/egress.h; NULL: no
// proxy, the service dials nothing). Without the sockets' directory the guest binds no Unix
// socket to a path, when `sockets_optional`; else it fails. 0, or a host errno.
int instance_service_init(InstanceService *service, const RootfsConfig *rootfs, const char *scratch,
                          const char *sockets, int sockets_optional, const DarwinSerialConfig *serial,
                          const char *egress);
void instance_service_destroy(InstanceService *service);

// One round of the service's waiting loop, for a loop that also waits on more: the descriptors
// it waits on now, into `out` (at most `capacity`, which must hold 1 + KERNEL_DIALS); then, once
// the poll returned, what came, in the same entries.
size_t instance_service_waits(InstanceService *service, struct pollfd *out, size_t capacity);
void instance_service_step(InstanceService *service, const struct pollfd *ready, size_t count);

// The thread transport: host process `member` (this one) is the instance's first member, and a
// thread of it serves the channel from now on, with every host signal blocked. 0, or a host errno.
int instance_service_start(InstanceService *service, pid_t member);
// Stops the thread and waits for it; the service can then be destroyed.
void instance_service_stop(InstanceService *service);

#endif
